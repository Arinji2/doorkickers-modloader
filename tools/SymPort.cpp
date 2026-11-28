// symport: carries a symbol pack from one game build to the next, for builds that ship without their PDB.
// usage: symport.exe <old exe> <old pack> <new exe> <new pack> [--used <file>] [--report <file>]
//                    [--fixes <file>]
//   old pack: symtest <old game dir> --write-pack (from the old build's PDB), or an earlier symport output
//   --used: DK2ML_TRACE_LOOKUPS output (the names the loader and plugins look up); the report checks each one
//   --report: what moved, what didn't match, and displacement changes that hint at changed layouts (default:
//             <new pack>.report.txt)
//   --fixes: corrections checked by hand, one per line (tab-separated):
//             rva <old rva> <new rva>         place a function or global the matcher could not
//             <type> <field> <offset>         a member's new offset (also brings back one the port dropped)
//             <type> @size <bytes>            the type's new size
//             <type> @shift <from> <delta>    members at offset >= from move by delta, and the size grows by delta
//             verified <type> <field|@size>   checked by hand in both builds: the report says so (no change)
//
// Functions are matched by code: first identical code (call targets, RIP-relative addresses and absolute addresses
// masked; MSVC's chunked functions decoded whole), then through the calls and data references of matched functions,
// what they call, call order, RTTI vtable slots, unique string references and address order. Globals follow the
// references of matched functions, neighbours that moved alike, and the addresses pointer globals hold.
// Layouts: per class, this->field displacements of its matched methods give a delta function over its offsets.
// Enums: the game's name tables (const char* arrays indexed by value) give the new values.
// Anything without evidence is left out (a missing name or field, a type size of 0): the loader then reports it as
// missing instead of handing a plugin a wrong address. The report lists what the --used names got and why; check the
// matches it marks before trusting them. The report is game-derived: keep it local (R25). The pack goes in symbols\
// once it's checked, for the release.
//
// Diagnostics (environment variables; rvas in hex, of the old build unless said otherwise):
//   SYMPORT_SHOW=<rva>[:<new rva>][,...]  a matched (or candidate) pair side by side: the strings it uses and what it
//                                         calls, new callees named through their matches. Checks a match by meaning.
//   SYMPORT_DEBUG=<rva>                   who references it, whether they matched, and candidates by shared callees
//   SYMPORT_DEBUG_VOTES=<rva>             every round's votes for that function, with similarity and sizes
//   SYMPORT_DEBUG_CLASS=<class>           the layout evidence per offset (votes per delta, which points are reliable)
//   SYMPORT_DEBUG_ENUMS=1                 enums whose values changed or were dropped, value by value
#include "../loader/core/SymbolPack.h"

extern "C" {
#include "hde/hde64.h"
}

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

using symbolpack::Pack;

// --- the image, mapped from the file ---

struct Section {
    uint32_t rva, size;
    bool code;
};

struct Image {
    std::wstring path;
    std::vector<uint8_t> mem;
    uint64_t imageBase = 0;
    uint32_t sizeOfImage = 0;
    std::vector<Section> sections;
    std::vector<RUNTIME_FUNCTION> pdata;
    // chained unwind entries by their root function: the rest of its code (MSVC splits functions into chunks)
    std::unordered_map<uint32_t, std::vector<std::pair<uint32_t, uint32_t>>> chunks;

    bool InImage(uint64_t rva, uint32_t len = 1) const { return rva + len <= sizeOfImage; }

    const Section* SectionAt(uint32_t rva) const
    {
        for (const auto& s : sections) {
            if (rva >= s.rva && rva < s.rva + s.size) {
                return &s;
            }
        }
        return nullptr;
    }

    bool IsCode(uint32_t rva) const
    {
        const Section* s = SectionAt(rva);
        return s && s->code;
    }

    bool IsData(uint32_t rva) const
    {
        const Section* s = SectionAt(rva);
        return s && !s->code;
    }

    template <typename T> T Read(uint32_t rva) const
    {
        T v{};
        if (InImage(rva, sizeof(T))) {
            memcpy(&v, mem.data() + rva, sizeof(T));
        }
        return v;
    }
};

bool LoadImage(const std::wstring& path, Image* img, std::string* error)
{
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        *error = "cannot open";
        return false;
    }
    std::vector<uint8_t> file((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (file.size() < sizeof(IMAGE_DOS_HEADER)) {
        *error = "not a PE file";
        return false;
    }
    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(file.data());
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew + sizeof(IMAGE_NT_HEADERS64) > file.size()) {
        *error = "not a PE file";
        return false;
    }
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(file.data() + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        *error = "not a 64-bit PE file";
        return false;
    }

    img->path = path;
    img->imageBase = nt->OptionalHeader.ImageBase;
    img->sizeOfImage = nt->OptionalHeader.SizeOfImage;
    img->mem.assign(img->sizeOfImage, 0);
    memcpy(img->mem.data(), file.data(), std::min<size_t>(nt->OptionalHeader.SizeOfHeaders, file.size()));

    auto* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        const IMAGE_SECTION_HEADER& s = sec[i];
        uint32_t size = std::max(s.Misc.VirtualSize, s.SizeOfRawData);
        uint32_t raw = std::min(s.SizeOfRawData, s.Misc.VirtualSize ? s.Misc.VirtualSize : s.SizeOfRawData);
        if (s.VirtualAddress + size > img->sizeOfImage || s.PointerToRawData + raw > file.size()) {
            *error = "bad section";
            return false;
        }
        memcpy(img->mem.data() + s.VirtualAddress, file.data() + s.PointerToRawData, raw);
        img->sections.push_back({s.VirtualAddress, size, (s.Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0});
    }

    const IMAGE_DATA_DIRECTORY& ex = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    if (ex.VirtualAddress && img->InImage(ex.VirtualAddress, ex.Size)) {
        size_t n = ex.Size / sizeof(RUNTIME_FUNCTION);
        img->pdata.resize(n);
        memcpy(img->pdata.data(), img->mem.data() + ex.VirtualAddress, n * sizeof(RUNTIME_FUNCTION));
    }

    // UNWIND_INFO: flags, prolog size, code count, frame; codes (even count); then the parent RUNTIME_FUNCTION when
    // chained
    for (const auto& r : img->pdata) {
        RUNTIME_FUNCTION root = r;
        bool chained = false;
        for (int depth = 0; depth < 32; ++depth) {
            uint8_t flags = img->Read<uint8_t>(root.UnwindData) >> 3;
            if (!(flags & UNW_FLAG_CHAININFO)) {
                break;
            }
            uint8_t codes = img->Read<uint8_t>(root.UnwindData + 2);
            root = img->Read<RUNTIME_FUNCTION>(root.UnwindData + 4 + 2 * ((codes + 1u) & ~1u));
            chained = true;
        }
        if (chained && root.BeginAddress != r.BeginAddress && r.EndAddress > r.BeginAddress) {
            img->chunks[root.BeginAddress].push_back({r.BeginAddress, r.EndAddress});
        }
    }
    for (auto& [root, ranges] : img->chunks) {
        std::sort(ranges.begin(), ranges.end());
    }
    return true;
}

// --- functions, decoded and normalized ---

uint64_t Fnv(const void* data, size_t n, uint64_t h = 1469598103934665603ull)
{
    auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; ++i) {
        h = (h ^ p[i]) * 1099511628211ull;
    }
    return h;
}

enum RefKind : uint8_t { Call, Jump, RipRel, Absolute };

struct Ref {
    uint32_t target;
    RefKind kind;
    uint32_t insn; // index into insns
};

struct Insn {
    uint64_t full; // normalized bytes
    uint64_t shape; // without displacement and immediate values
    int64_t disp; // memory displacement (not RIP-relative)
    bool hasDisp;
    uint8_t base; // the memory operand's base register (4: rsp, a stack slot)
    bool thisRel; // the base register holds `this` (rcx at entry, followed through moves)
};

// Registers known to hold `this` (rcx at entry), updated by one instruction. Linear and approximate: register moves
// copy it; writes, pops and calls (volatile registers) end it. Good enough to tell this->field from other memory.
void TrackThis(const hde64s& hs, uint16_t& regs)
{
    bool modrm = (hs.flags & F_MODRM) != 0;
    uint8_t op = hs.opcode;
    uint8_t reg = static_cast<uint8_t>(hs.modrm_reg | (hs.rex_r << 3));
    uint8_t rm = static_cast<uint8_t>(hs.modrm_rm | (hs.rex_b << 3));
    bool regToReg = modrm && hs.modrm_mod == 3;
    auto clear = [&](unsigned r) { regs &= static_cast<uint16_t>(~(1u << r)); };
    auto copy = [&](unsigned dst, unsigned src) {
        if (regs >> src & 1) {
            regs |= static_cast<uint16_t>(1u << dst);
        } else {
            clear(dst);
        }
    };

    if (op == 0x8B && regToReg && hs.rex_w) {
        copy(reg, rm);
        return;
    }
    if (op == 0x89 && regToReg && hs.rex_w) {
        copy(rm, reg);
        return;
    }
    if (op == 0x0F) {
        uint8_t op2 = hs.opcode2;
        bool regDest =
            op2 == 0xB6 || op2 == 0xB7 || op2 == 0xBE || op2 == 0xBF || op2 == 0xAF || (op2 >= 0x40 && op2 <= 0x4F);
        if (modrm && regDest) {
            clear(reg);
        }
        return;
    }
    switch (op) {
    case 0x8B:
    case 0x8D:
    case 0x03:
    case 0x0B:
    case 0x13:
    case 0x1B:
    case 0x23:
    case 0x2B:
    case 0x33:
    case 0x63:
    case 0x69:
    case 0x6B:
        if (modrm) {
            clear(reg);
        }
        break;
    case 0x89:
    case 0x01:
    case 0x09:
    case 0x11:
    case 0x19:
    case 0x21:
    case 0x29:
    case 0x31:
    case 0xC7:
    case 0x81:
    case 0x83:
    case 0xC1:
    case 0xD1:
    case 0xD3:
        if (regToReg) {
            clear(rm);
        }
        break;
    case 0x87:
        if (modrm) {
            clear(reg);
            if (regToReg) {
                clear(rm);
            }
        }
        break;
    case 0xF7:
        if (hs.modrm_reg >= 4) { // mul, imul, div, idiv
            clear(0);
            clear(2);
        } else if (regToReg && hs.modrm_reg >= 2) { // not, neg
            clear(rm);
        }
        break;
    case 0x99: clear(2); break;
    case 0xE8: regs &= static_cast<uint16_t>(~0x0F07u); break; // rax, rcx, rdx, r8-r11
    case 0xFF:
        if (hs.modrm_reg == 2) {
            regs &= static_cast<uint16_t>(~0x0F07u);
        } else if (regToReg && hs.modrm_reg <= 1) {
            clear(rm);
        }
        break;
    default:
        if (op >= 0xB8 && op <= 0xBF) {
            clear((op - 0xB8) | (hs.rex_b << 3));
        } else if (op >= 0x58 && op <= 0x5F) {
            clear((op - 0x58) | (hs.rex_b << 3));
        } else if (op >= 0x91 && op <= 0x97) {
            clear(0);
            clear((op - 0x90) | (hs.rex_b << 3));
        }
    }
}

struct Func {
    uint32_t rva = 0, size = 0; // the first chunk
    std::vector<std::pair<uint32_t, uint32_t>> chunks; // the other chunks (chained unwind entries)
    std::vector<Insn> insns;
    std::vector<Ref> refs;
    uint64_t hash = 0;
    int match = -1;
    bool exact = false; // same normalized code as its match
    bool decoded = false;
    std::vector<uint64_t> grams; // shape bigrams, sorted (similarity)
};

// one chunk's instructions, normalized: addresses that move between builds are zeroed
template <typename ChunkOf>
void DecodeRange(const Image& img, Func& f, uint32_t begin, uint32_t end, int chunk, const ChunkOf& chunkOf,
                 uint64_t& h, uint16_t& thisRegs)
{
    uint32_t off = 0;
    while (begin + off < end && img.InImage(begin + off, 1)) {
        uint32_t at = begin + off;
        uint8_t bytes[16] = {};
        memcpy(bytes, img.mem.data() + at, std::min<size_t>(16, img.sizeOfImage - at));

        hde64s hs = {};
        unsigned len = hde64_disasm(bytes, &hs);
        Insn insn{};
        if ((hs.flags & F_ERROR) || len == 0 || len > 15) {
            insn.full = insn.shape = 0xBADull ^ bytes[0];
            f.insns.push_back(insn);
            h = Fnv(&insn.full, sizeof(insn.full), h);
            off += 1;
            continue;
        }

        unsigned immSize = (hs.flags & F_IMM64)   ? 8
                           : (hs.flags & F_IMM32) ? 4
                           : (hs.flags & F_IMM16) ? 2
                           : (hs.flags & F_IMM8)  ? 1
                                                  : 0;
        unsigned dispSize = (hs.flags & F_DISP32) ? 4 : (hs.flags & F_DISP16) ? 2 : (hs.flags & F_DISP8) ? 1 : 0;
        unsigned immPos = len - immSize;
        unsigned dispPos = immPos - dispSize;
        uint32_t next = at + len;
        uint32_t index = static_cast<uint32_t>(f.insns.size());

        if (hs.flags & F_RELATIVE) {
            int64_t rel = immSize == 1 ? static_cast<int8_t>(hs.imm.imm8) : static_cast<int32_t>(hs.imm.imm32);
            uint32_t target = static_cast<uint32_t>(next + rel);
            int targetChunk = chunkOf(target);
            if (targetChunk != chunk) {
                memset(bytes + immPos, 0, immSize); // chunks can move apart
            }
            if (targetChunk < 0) {
                f.refs.push_back({target, hs.opcode == 0xE8 ? Call : Jump, index});
            }
        }
        bool ripRel = (hs.flags & F_MODRM) && hs.modrm_mod == 0 && hs.modrm_rm == 5;
        if (ripRel && dispSize == 4) {
            uint32_t target = static_cast<uint32_t>(next + static_cast<int32_t>(hs.disp.disp32));
            memset(bytes + dispPos, 0, dispSize);
            f.refs.push_back({target, RipRel, index});
        } else if (dispSize) {
            insn.hasDisp = true;
            insn.disp = dispSize == 1 ? static_cast<int8_t>(hs.disp.disp8) : static_cast<int32_t>(hs.disp.disp32);
            uint8_t reg = (hs.flags & F_SIB) ? hs.sib_base : hs.modrm_rm;
            insn.base = static_cast<uint8_t>(reg | (hs.rex_b << 3));
            insn.thisRel = (thisRegs >> insn.base & 1) != 0;
        } else if ((hs.flags & F_MODRM) && hs.modrm_mod == 0 && !ripRel) {
            // [reg] with no displacement and no index: offset 0 (the first member, or the vtable pointer)
            bool sib = (hs.flags & F_SIB) != 0;
            bool noIndex = !sib || (hs.sib_index | (hs.rex_x << 3)) == 4;
            uint8_t reg = sib ? hs.sib_base : hs.modrm_rm;
            if (noIndex && !(sib && hs.sib_base == 5)) {
                insn.hasDisp = true;
                insn.disp = 0;
                insn.base = static_cast<uint8_t>(reg | (hs.rex_b << 3));
                insn.thisRel = (thisRegs >> insn.base & 1) != 0;
            }
        }
        TrackThis(hs, thisRegs);
        if (immSize == 8 && hs.imm.imm64 >= img.imageBase && hs.imm.imm64 - img.imageBase < img.sizeOfImage) {
            memset(bytes + immPos, 0, 8);
            f.refs.push_back({static_cast<uint32_t>(hs.imm.imm64 - img.imageBase), Absolute, index});
        }

        insn.full = Fnv(bytes, len);
        uint8_t shapeBytes[18] = {};
        memcpy(shapeBytes, bytes, dispPos);
        shapeBytes[16] = static_cast<uint8_t>(dispSize);
        shapeBytes[17] = static_cast<uint8_t>(immSize);
        insn.shape = Fnv(shapeBytes, sizeof(shapeBytes));
        f.insns.push_back(insn);
        h = Fnv(&insn.full, sizeof(insn.full), h);
        off += len;
    }
}

void Decode(const Image& img, Func& f)
{
    f.decoded = true;
    uint64_t h = 1469598103934665603ull;
    std::vector<std::pair<uint32_t, uint32_t>> ranges = {{f.rva, f.rva + f.size}};
    ranges.insert(ranges.end(), f.chunks.begin(), f.chunks.end());
    auto chunkOf = [&](uint32_t rva) -> int {
        for (size_t i = 0; i < ranges.size(); ++i) {
            if (rva >= ranges[i].first && rva < ranges[i].second) {
                return static_cast<int>(i);
            }
        }
        return -1;
    };

    uint16_t thisRegs = 1u << 1; // rcx
    for (size_t chunk = 0; chunk < ranges.size(); ++chunk) {
        DecodeRange(img, f, ranges[chunk].first, ranges[chunk].second, static_cast<int>(chunk), chunkOf, h, thisRegs);
    }
    uint32_t total = 0;
    for (const auto& [b, e] : ranges) {
        total += e - b;
    }
    f.hash = Fnv(&total, sizeof(total), h);

    for (size_t i = 0; i + 1 < f.insns.size(); ++i) {
        f.grams.push_back(f.insns[i].shape * 31 + f.insns[i + 1].shape);
    }
    std::sort(f.grams.begin(), f.grams.end());
}

double Similarity(const Func& a, const Func& b)
{
    if (a.grams.empty() || b.grams.empty()) {
        return a.insns.size() == b.insns.size() ? 1.0 : 0.0;
    }
    size_t i = 0, j = 0, common = 0;
    while (i < a.grams.size() && j < b.grams.size()) {
        if (a.grams[i] == b.grams[j]) {
            ++common;
            ++i;
            ++j;
        } else if (a.grams[i] < b.grams[j]) {
            ++i;
        } else {
            ++j;
        }
    }
    return 2.0 * common / (a.grams.size() + b.grams.size());
}

// pairs of instruction indices with the same shape, in order (LCS); empty past the size limit
std::vector<std::pair<uint32_t, uint32_t>> Align(const Func& a, const Func& b)
{
    std::vector<std::pair<uint32_t, uint32_t>> pairs;
    size_t n = a.insns.size(), m = b.insns.size();
    if (n == 0 || m == 0 || n * m > 9'000'000) {
        return pairs;
    }
    std::vector<uint16_t> len((n + 1) * (m + 1), 0);
    auto at = [&](size_t i, size_t j) -> uint16_t& { return len[i * (m + 1) + j]; };
    for (size_t i = n; i-- > 0;) {
        for (size_t j = m; j-- > 0;) {
            at(i, j) = a.insns[i].shape == b.insns[j].shape
                           ? static_cast<uint16_t>(std::min<int>(at(i + 1, j + 1) + 1, 65535))
                           : std::max(at(i + 1, j), at(i, j + 1));
        }
    }
    size_t i = 0, j = 0;
    while (i < n && j < m) {
        if (a.insns[i].shape == b.insns[j].shape) {
            pairs.push_back({static_cast<uint32_t>(i), static_cast<uint32_t>(j)});
            ++i;
            ++j;
        } else if (at(i + 1, j) >= at(i, j + 1)) {
            ++i;
        } else {
            ++j;
        }
    }
    return pairs;
}

struct Program {
    const Image* img = nullptr;
    std::vector<Func> funcs;
    std::unordered_map<uint32_t, uint32_t> byRva; // function start -> index
    std::vector<uint32_t> starts; // sorted

    int At(uint32_t rva) const
    {
        auto it = byRva.find(rva);
        return it == byRva.end() ? -1 : static_cast<int>(it->second);
    }

    // the function containing rva (by extent)
    int Containing(uint32_t rva) const
    {
        auto it = std::upper_bound(starts.begin(), starts.end(), rva);
        if (it == starts.begin()) {
            return -1;
        }
        int i = At(*(it - 1));
        if (i >= 0 && rva < funcs[i].rva + funcs[i].size) {
            return i;
        }
        auto chunk = chunkAt.upper_bound(rva);
        if (chunk != chunkAt.begin() && rva < std::prev(chunk)->second.first) {
            return static_cast<int>(std::prev(chunk)->second.second);
        }
        return -1;
    }

    int Add(uint32_t rva, uint32_t size)
    {
        if (int i = At(rva); i >= 0) {
            return i;
        }
        Func f;
        f.rva = rva;
        f.size = size;
        if (auto c = img->chunks.find(rva); c != img->chunks.end()) {
            f.chunks = c->second;
        }
        funcs.push_back(std::move(f));
        uint32_t index = static_cast<uint32_t>(funcs.size() - 1);
        byRva[rva] = index;
        starts.insert(std::upper_bound(starts.begin(), starts.end(), rva), rva);
        for (const auto& [b, e] : funcs[index].chunks) {
            chunkAt[b] = {e, index};
        }
        return static_cast<int>(index);
    }

    std::map<uint32_t, std::pair<uint32_t, uint32_t>> chunkAt; // chunk start -> end, function
};

const RUNTIME_FUNCTION* PdataAt(const Image& img, uint32_t rva)
{
    auto it = std::lower_bound(img.pdata.begin(), img.pdata.end(), rva,
                               [](const RUNTIME_FUNCTION& r, uint32_t v) { return r.BeginAddress < v; });
    return it != img.pdata.end() && it->BeginAddress == rva ? &*it : nullptr;
}

bool IsChained(const Image& img, const RUNTIME_FUNCTION& r)
{
    uint8_t versionFlags = img.Read<uint8_t>(r.UnwindData);
    return ((versionFlags >> 3) & UNW_FLAG_CHAININFO) != 0;
}

// a function without unwind data (leaf): up to the first return or tail jump past every internal branch target
uint32_t LeafExtent(const Image& img, uint32_t rva, uint32_t limit)
{
    uint32_t off = 0, furthest = 0;
    while (off < limit && img.InImage(rva + off, 1)) {
        hde64s hs = {};
        unsigned len = hde64_disasm(img.mem.data() + rva + off, &hs);
        if ((hs.flags & F_ERROR) || len == 0) {
            return off ? off : 1;
        }
        uint32_t next = off + len;
        if (hs.flags & F_RELATIVE) {
            unsigned immSize = (hs.flags & F_IMM32) ? 4 : 1;
            int64_t rel = immSize == 1 ? static_cast<int8_t>(hs.imm.imm8) : static_cast<int32_t>(hs.imm.imm32);
            int64_t target = static_cast<int64_t>(next) + rel;
            if (hs.opcode != 0xE8 && target > 0 && target < limit) {
                furthest = std::max(furthest, static_cast<uint32_t>(target));
            }
        }
        bool ret = hs.opcode == 0xC3 || hs.opcode == 0xC2;
        bool jmp = hs.opcode == 0xE9 || hs.opcode == 0xEB || (hs.opcode == 0xFF && hs.modrm_reg == 4);
        bool trap = hs.opcode == 0xCC;
        if ((ret || jmp || trap) && next > furthest) {
            return trap ? off : next;
        }
        off = next;
    }
    return off;
}

// a function's extent: its unwind entry's, else up to the return (limited by the next known start)
uint32_t Extent(const Image& img, uint32_t rva, uint32_t nextStart)
{
    if (const RUNTIME_FUNCTION* r = PdataAt(img, rva); r && r->EndAddress > r->BeginAddress) {
        return r->EndAddress - r->BeginAddress;
    }
    uint32_t limit = nextStart > rva ? std::min<uint32_t>(nextStart - rva, 0x4000) : 0x4000;
    return LeafExtent(img, rva, limit);
}

// the new build's functions: unwind data, then call targets
void FindFunctions(const Image& img, Program& prog)
{
    for (const auto& r : img.pdata) {
        if (r.EndAddress > r.BeginAddress && !IsChained(img, r) && img.IsCode(r.BeginAddress)) {
            prog.Add(r.BeginAddress, r.EndAddress - r.BeginAddress);
        }
    }
    for (size_t i = 0; i < prog.funcs.size(); ++i) {
        if (!prog.funcs[i].decoded) {
            Decode(img, prog.funcs[i]);
        }
        std::vector<uint32_t> targets;
        for (const auto& ref : prog.funcs[i].refs) {
            if ((ref.kind == Call || ref.kind == Jump) && img.IsCode(ref.target) && prog.At(ref.target) < 0 &&
                prog.Containing(ref.target) < 0) {
                targets.push_back(ref.target);
            }
        }
        for (uint32_t t : targets) {
            if (prog.At(t) >= 0) {
                continue;
            }
            auto next = std::upper_bound(prog.starts.begin(), prog.starts.end(), t);
            prog.Add(t, Extent(img, t, next != prog.starts.end() ? *next : t + 0x4000));
        }
    }

    // code of chained unwind entries belongs to another function
    std::vector<std::pair<uint32_t, uint32_t>> chained;
    for (const auto& r : img.pdata) {
        if (r.EndAddress > r.BeginAddress && IsChained(img, r)) {
            chained.push_back({r.BeginAddress, r.EndAddress});
        }
    }
    std::sort(chained.begin(), chained.end());
    auto inChained = [&](uint32_t rva) {
        auto it = std::upper_bound(chained.begin(), chained.end(), std::make_pair(rva, UINT32_MAX));
        return it != chained.begin() && rva < (it - 1)->second;
    };

    // leaf functions nothing calls directly (vtables, function pointers, plugins): code after a function's end and
    // its int3 padding starts another one. Functions start 4-aligned (16 for most).
    for (bool added = true; added;) {
        added = false;
        std::vector<uint32_t> found;
        for (size_t k = 0; k < prog.starts.size(); ++k) {
            const Func& f = prog.funcs[prog.At(prog.starts[k])];
            uint32_t next = k + 1 < prog.starts.size() ? prog.starts[k + 1] : 0;
            uint32_t at = f.rva + f.size;
            const Section* sec = img.SectionAt(f.rva);
            if (!sec || !next || at >= next) {
                continue;
            }
            while (at < next && img.mem[at] == 0xCC) {
                ++at;
            }
            if (at < next && (at & 3) == 0 && img.IsCode(at) && img.SectionAt(at) == sec && !inChained(at)) {
                found.push_back(at);
            }
        }
        for (uint32_t at : found) {
            if (prog.At(at) < 0 && prog.Containing(at) < 0) {
                auto next = std::upper_bound(prog.starts.begin(), prog.starts.end(), at);
                int i = prog.Add(at, Extent(img, at, next != prog.starts.end() ? *next : at + 0x4000));
                Decode(img, prog.funcs[i]);
                added = true;
            }
        }
    }
}

// --- RTTI: vtables by class name ---

struct VTable {
    uint32_t rva; // first slot
    std::vector<uint32_t> slots; // function rvas
};

std::map<std::string, VTable> FindVTables(const Image& img)
{
    // complete object locators: signature 1, then pSelf == own rva
    std::unordered_map<uint32_t, std::string> locators; // COL rva -> key
    std::map<std::string, int> keyCount;
    for (const auto& s : img.sections) {
        if (s.code) {
            continue;
        }
        for (uint32_t at = s.rva; at + 24 <= s.rva + s.size; at += 4) {
            if (img.Read<uint32_t>(at) != 1 || img.Read<uint32_t>(at + 20) != at) {
                continue;
            }
            uint32_t offset = img.Read<uint32_t>(at + 4);
            uint32_t cdOffset = img.Read<uint32_t>(at + 8);
            uint32_t td = img.Read<uint32_t>(at + 12);
            if (!img.InImage(td + 16, 4)) {
                continue;
            }
            const char* name = reinterpret_cast<const char*>(img.mem.data() + td + 16);
            size_t len = strnlen(name, std::min<size_t>(1024, img.sizeOfImage - td - 16));
            std::string key = std::string(name, len) + "/" + std::to_string(offset) + "/" + std::to_string(cdOffset);
            locators[at] = key;
        }
    }

    std::map<std::string, VTable> tables;
    for (const auto& s : img.sections) {
        if (s.code) {
            continue;
        }
        for (uint32_t at = s.rva & ~7u; at + 16 <= s.rva + s.size; at += 8) {
            uint64_t va = img.Read<uint64_t>(at);
            if (va < img.imageBase || va - img.imageBase >= img.sizeOfImage) {
                continue;
            }
            auto col = locators.find(static_cast<uint32_t>(va - img.imageBase));
            if (col == locators.end()) {
                continue;
            }
            VTable t{at + 8, {}};
            for (uint32_t slot = at + 8; img.InImage(slot, 8); slot += 8) {
                uint64_t fn = img.Read<uint64_t>(slot);
                if (fn < img.imageBase || fn - img.imageBase >= img.sizeOfImage ||
                    !img.IsCode(static_cast<uint32_t>(fn - img.imageBase))) {
                    break;
                }
                t.slots.push_back(static_cast<uint32_t>(fn - img.imageBase));
            }
            ++keyCount[col->second];
            tables[col->second] = std::move(t);
        }
    }
    for (const auto& [key, n] : keyCount) {
        if (n > 1) {
            tables.erase(key); // ambiguous
        }
    }
    return tables;
}

// --- strings referenced by code ---

std::string StringAt(const Image& img, uint32_t rva)
{
    if (!img.IsData(rva)) {
        return {};
    }
    std::string s;
    for (uint32_t i = rva; img.InImage(i, 1) && s.size() < 256; ++i) {
        char c = static_cast<char>(img.mem[i]);
        if (c == 0) {
            return s.size() >= 5 ? s : std::string();
        }
        if (c < 0x20 || c > 0x7E) {
            return {};
        }
        s += c;
    }
    return {};
}

// --- matching ---

struct Votes {
    std::map<uint32_t, int> strong; // new function index -> votes
    std::map<uint32_t, int> weak;
};

struct DataVote {
    std::map<uint32_t, int> strong; // new rva -> votes
    std::map<uint32_t, int> weak;
};

struct Matcher {
    const Image& oldImg;
    const Image& newImg;
    Program& oldP;
    Program& newP;
    std::unordered_map<uint32_t, DataVote> data; // old data rva -> votes
    std::unordered_map<uint32_t, uint32_t> anchors; // old data rva -> new (RTTI vtables)
    std::unordered_map<uint64_t, std::vector<std::pair<uint32_t, uint32_t>>> alignCache;
    std::set<uint64_t> propagated; // pairs already voted from
    // displacement changes on aligned instructions of changed functions, per old function
    std::map<uint32_t, std::map<std::pair<int64_t, int64_t>, int>> dispChanges;

    void Link(int o, int n, bool exact)
    {
        oldP.funcs[o].match = n;
        oldP.funcs[o].exact = exact;
        newP.funcs[n].match = o;
        newP.funcs[n].exact = exact;
    }

    const std::vector<std::pair<uint32_t, uint32_t>>& Aligned(int o, int n)
    {
        uint64_t key = (static_cast<uint64_t>(o) << 32) | static_cast<uint32_t>(n);
        auto it = alignCache.find(key);
        if (it == alignCache.end()) {
            it = alignCache.emplace(key, Align(oldP.funcs[o], newP.funcs[n])).first;
        }
        return it->second;
    }

    int NewFunctionAt(uint32_t rva)
    {
        int n = newP.At(rva);
        if (n < 0 && newImg.IsCode(rva) && newP.Containing(rva) < 0) {
            auto next = std::upper_bound(newP.starts.begin(), newP.starts.end(), rva);
            n = newP.Add(rva, Extent(newImg, rva, next != newP.starts.end() ? *next : rva + 0x4000));
            Decode(newImg, newP.funcs[n]);
        }
        return n;
    }

    void VoteRef(const Ref& a, const Ref& b, bool strong, std::map<int, Votes>& votes)
    {
        if (a.kind != b.kind) {
            return;
        }
        int o = oldP.At(a.target);
        if (o >= 0 && oldImg.IsCode(a.target)) {
            int n = NewFunctionAt(b.target);
            if (n >= 0) {
                (strong ? votes[o].strong : votes[o].weak)[n]++;
            }
            return;
        }
        if (oldImg.IsData(a.target) && newImg.IsData(b.target)) {
            (strong ? data[a.target].strong : data[a.target].weak)[b.target]++;
        }
    }

    // votes from every matched pair not voted from yet
    void Propagate(std::map<int, Votes>& votes)
    {
        for (size_t o = 0; o < oldP.funcs.size(); ++o) {
            int n = oldP.funcs[o].match;
            if (n < 0) {
                continue;
            }
            uint64_t key = (static_cast<uint64_t>(o) << 32) | static_cast<uint32_t>(n);
            if (!propagated.insert(key).second) {
                continue;
            }
            const Func& a = oldP.funcs[o];
            const Func& b = newP.funcs[n];
            if (a.exact && a.refs.size() == b.refs.size()) {
                for (size_t i = 0; i < a.refs.size(); ++i) {
                    VoteRef(a.refs[i], b.refs[i], true, votes);
                }
                continue;
            }

            // changed code: refs of aligned instructions
            const auto& pairs = Aligned(static_cast<int>(o), n);
            std::unordered_map<uint32_t, uint32_t> newOf;
            for (const auto& [i, j] : pairs) {
                newOf[i] = j;
                const Insn& x = a.insns[i];
                const Insn& y = b.insns[j];
                if (x.hasDisp && y.hasDisp && x.disp != y.disp) {
                    dispChanges[a.rva][{x.disp, y.disp}]++;
                }
            }
            std::unordered_map<uint32_t, std::vector<const Ref*>> refsAt;
            for (const auto& r : b.refs) {
                refsAt[r.insn].push_back(&r);
            }
            for (const auto& r : a.refs) {
                auto j = newOf.find(r.insn);
                if (j == newOf.end()) {
                    continue;
                }
                auto at = refsAt.find(j->second);
                if (at == refsAt.end()) {
                    continue;
                }
                for (const Ref* nr : at->second) {
                    if (nr->kind == r.kind) {
                        VoteRef(r, *nr, false, votes);
                        break;
                    }
                }
            }
        }
    }

    // Unmatched callees by call order: in a matched pair of callers, the calls aligned on the callees already matched;
    // one unmatched callee on each side between the same two anchors is the same function. Code may change around
    // the calls; their order rarely does.
    void CallOrderVotes(std::map<int, Votes>& votes)
    {
        for (size_t o = 0; o < oldP.funcs.size(); ++o) {
            const Func& a = oldP.funcs[o];
            if (a.match < 0 || a.exact) {
                continue;
            }
            const Func& b = newP.funcs[a.match];
            // calls as function indices; -1 for targets that aren't known functions
            std::vector<int> oc, nc;
            for (const auto& r : a.refs) {
                if (r.kind == Call) {
                    oc.push_back(oldP.At(r.target));
                }
            }
            for (const auto& r : b.refs) {
                if (r.kind == Call) {
                    nc.push_back(newP.At(r.target));
                }
            }
            if (oc.empty() || nc.empty() || oc.size() * nc.size() > 4'000'000) {
                continue;
            }

            // LCS on matched callees
            size_t n = oc.size(), mm = nc.size();
            std::vector<uint16_t> len((n + 1) * (mm + 1), 0);
            auto at = [&](size_t i, size_t j) -> uint16_t& { return len[i * (mm + 1) + j]; };
            auto same = [&](size_t i, size_t j) {
                return oc[i] >= 0 && nc[j] >= 0 && oldP.funcs[oc[i]].match == nc[j];
            };
            for (size_t i = n; i-- > 0;) {
                for (size_t j = mm; j-- > 0;) {
                    at(i, j) = same(i, j) ? static_cast<uint16_t>(std::min<int>(at(i + 1, j + 1) + 1, 65535))
                                          : std::max(at(i + 1, j), at(i, j + 1));
                }
            }
            std::vector<std::pair<size_t, size_t>> anchors = {{SIZE_MAX, SIZE_MAX}};
            for (size_t i = 0, j = 0; i < n && j < mm;) {
                if (same(i, j)) {
                    anchors.push_back({i, j});
                    ++i;
                    ++j;
                } else if (at(i + 1, j) >= at(i, j + 1)) {
                    ++i;
                } else {
                    ++j;
                }
            }
            anchors.push_back({n, mm});

            for (size_t k = 0; k + 1 < anchors.size(); ++k) {
                size_t i0 = anchors[k].first == SIZE_MAX ? 0 : anchors[k].first + 1;
                size_t j0 = anchors[k].second == SIZE_MAX ? 0 : anchors[k].second + 1;
                size_t i1 = anchors[k + 1].first, j1 = anchors[k + 1].second;
                std::set<int> olds, news;
                for (size_t i = i0; i < i1; ++i) {
                    if (oc[i] >= 0 && oldP.funcs[oc[i]].match < 0) {
                        olds.insert(oc[i]);
                    }
                }
                for (size_t j = j0; j < j1; ++j) {
                    if (nc[j] >= 0 && newP.funcs[nc[j]].match < 0) {
                        news.insert(nc[j]);
                    }
                }
                if (olds.size() == 1 && news.size() == 1) {
                    votes[*olds.begin()].weak[static_cast<uint32_t>(*news.begin())] += 2;
                }
            }
        }
    }

    // Unmatched functions by what they call: the matched callees of an old function, mapped to the new build, against
    // what each new function calls. Big functions that changed keep most of their calls.
    void FeatureVotes(std::map<int, Votes>& votes)
    {
        std::vector<std::vector<uint32_t>> callees(newP.funcs.size());
        std::unordered_map<uint32_t, std::vector<uint32_t>> callersOf;
        for (size_t g = 0; g < newP.funcs.size(); ++g) {
            for (const auto& r : newP.funcs[g].refs) {
                if (r.kind != Call && r.kind != Jump) {
                    continue;
                }
                int t = newP.At(r.target);
                if (t >= 0 && newP.funcs[t].match >= 0) {
                    callees[g].push_back(static_cast<uint32_t>(t));
                }
            }
            std::sort(callees[g].begin(), callees[g].end());
            callees[g].erase(std::unique(callees[g].begin(), callees[g].end()), callees[g].end());
            for (uint32_t t : callees[g]) {
                callersOf[t].push_back(static_cast<uint32_t>(g));
            }
        }

        for (size_t o = 0; o < oldP.funcs.size(); ++o) {
            const Func& f = oldP.funcs[o];
            if (f.match >= 0) {
                continue;
            }
            std::vector<uint32_t> wanted;
            for (const auto& r : f.refs) {
                if (r.kind != Call && r.kind != Jump) {
                    continue;
                }
                int t = oldP.At(r.target);
                if (t >= 0 && oldP.funcs[t].match >= 0) {
                    wanted.push_back(static_cast<uint32_t>(oldP.funcs[t].match));
                }
            }
            std::sort(wanted.begin(), wanted.end());
            wanted.erase(std::unique(wanted.begin(), wanted.end()), wanted.end());
            if (wanted.size() < 3) {
                continue;
            }

            std::unordered_map<uint32_t, int> common;
            for (uint32_t t : wanted) {
                for (uint32_t g : callersOf[t]) {
                    if (newP.funcs[g].match < 0) {
                        common[g]++;
                    }
                }
            }
            uint32_t best = 0;
            int bestCount = 0, second = 0;
            for (const auto& [g, c] : common) {
                if (c > bestCount) {
                    second = bestCount;
                    bestCount = c;
                    best = g;
                } else if (c > second) {
                    second = c;
                }
            }
            if (bestCount < 3 || second * 5 > bestCount * 4) {
                continue;
            }
            double jaccard = static_cast<double>(bestCount) / (wanted.size() + callees[best].size() - bestCount);
            const Func& g = newP.funcs[best];
            double ratio = static_cast<double>(std::max<size_t>(1, f.insns.size())) /
                           static_cast<double>(std::max<size_t>(1, g.insns.size()));
            bool sameSize = ratio >= 0.75 && ratio <= 1.33;
            bool clearWinner = bestCount >= 5 && second * 10 <= bestCount * 6;
            if (jaccard >= 0.7 || (clearWinner && sameSize && Similarity(f, g) >= 0.4)) {
                votes[static_cast<int>(o)].strong[best] += 2;
            } else if (jaccard >= 0.5) {
                votes[static_cast<int>(o)].weak[best] += 3;
            }
        }
    }

    // Unmatched functions between two matched neighbours, paired in address order (the linker keeps object order
    // between builds). Pairs need identical code, or similar code when the gap holds as many functions on both sides.
    int FillGaps()
    {
        // old functions in address order, without publics inside another function's extent
        std::vector<int> order;
        uint32_t end = 0;
        for (uint32_t rva : oldP.starts) {
            int o = oldP.At(rva);
            if (rva < end) {
                continue;
            }
            order.push_back(o);
            end = rva + oldP.funcs[o].size;
        }

        int filled = 0;
        int prev = -1; // index into order of the last matched function
        for (size_t k = 0; k <= order.size(); ++k) {
            bool matched = k < order.size() && oldP.funcs[order[k]].match >= 0;
            if (k < order.size() && !matched) {
                continue;
            }
            size_t first = prev < 0 ? 0 : prev + 1;
            if (k > first) {
                uint32_t lo = prev < 0 ? 0 : newP.funcs[oldP.funcs[order[prev]].match].rva;
                uint32_t hi = k < order.size() ? newP.funcs[oldP.funcs[order[k]].match].rva : newImg.sizeOfImage;
                if (lo < hi) {
                    filled += FillGap(order, first, k, lo, hi);
                }
            }
            prev = static_cast<int>(k);
        }
        return filled;
    }

    int FillGap(const std::vector<int>& order, size_t first, size_t last, uint32_t lo, uint32_t hi)
    {
        std::vector<int> olds(order.begin() + first, order.begin() + last);
        std::vector<int> news;
        uint32_t end = 0;
        for (auto it = std::upper_bound(newP.starts.begin(), newP.starts.end(), lo);
             it != newP.starts.end() && *it < hi; ++it) {
            int n = newP.At(*it);
            if (*it < end) {
                continue;
            }
            end = *it + newP.funcs[n].size;
            if (newP.funcs[n].match < 0) {
                news.push_back(n);
            }
        }
        if (olds.empty() || news.empty()) {
            return 0;
        }

        int filled = 0;
        if (olds.size() == news.size()) {
            for (size_t i = 0; i < olds.size(); ++i) {
                Func& a = oldP.funcs[olds[i]];
                Func& b = newP.funcs[news[i]];
                if (!b.decoded) {
                    Decode(newImg, b);
                }
                bool exact = a.hash == b.hash;
                if (exact || Similarity(a, b) >= 0.5) {
                    Link(olds[i], news[i], exact);
                    ++filled;
                }
            }
            return filled;
        }

        // different counts: identical code that is unique within the gap
        std::unordered_map<uint64_t, std::vector<int>> oldByHash, newByHash;
        for (int o : olds) {
            oldByHash[oldP.funcs[o].hash].push_back(o);
        }
        for (int n : news) {
            if (!newP.funcs[n].decoded) {
                Decode(newImg, newP.funcs[n]);
            }
            newByHash[newP.funcs[n].hash].push_back(n);
        }
        for (const auto& [h, os] : oldByHash) {
            auto it = newByHash.find(h);
            if (os.size() == 1 && it != newByHash.end() && it->second.size() == 1) {
                Link(os[0], it->second[0], true);
                ++filled;
            }
        }
        return filled;
    }

    // The new-build address range an old function should fall in: between the matches of its nearest matched
    // neighbours in address order. false if they don't bracket a range.
    bool Window(int o, uint32_t* lo, uint32_t* hi) const
    {
        uint32_t rva = oldP.funcs[o].rva;
        auto it = std::lower_bound(oldP.starts.begin(), oldP.starts.end(), rva);
        int prev = -1, next = -1;
        for (auto p = it; p != oldP.starts.begin();) {
            --p;
            int i = oldP.At(*p);
            if (i >= 0 && oldP.funcs[i].match >= 0) {
                prev = i;
                break;
            }
        }
        for (auto p = it; p != oldP.starts.end(); ++p) {
            int i = oldP.At(*p);
            if (i >= 0 && i != o && oldP.funcs[i].match >= 0) {
                next = i;
                break;
            }
        }
        if (prev < 0 || next < 0) {
            return false;
        }
        *lo = newP.funcs[oldP.funcs[prev].match].rva;
        *hi = newP.funcs[oldP.funcs[next].match].rva;
        // a window spanning a large part of the binary says nothing
        return *lo < *hi && *hi - *lo < 0x10000;
    }

    // takes the votes' winners; returns how many were matched
    int Accept(const std::map<int, Votes>& votes)
    {
        int accepted = 0;
        const char* dbg = getenv("SYMPORT_DEBUG_VOTES");
        uint32_t dbgRva = dbg ? static_cast<uint32_t>(strtoul(dbg, nullptr, 16)) : 0;
        for (const auto& [o, v] : votes) {
            if (oldP.funcs[o].match >= 0) {
                continue;
            }
            if (dbg && oldP.funcs[o].rva == dbgRva) {
                for (const auto* kind : {&v.strong, &v.weak}) {
                    for (const auto& [n, c] : *kind) {
                        Func& b = newP.funcs[n];
                        if (!b.decoded) {
                            Decode(newImg, b);
                        }
                        printf("votes 0x%X: %s %d for 0x%X (match %d, similarity %.2f, insns %zu vs %zu)\n", dbgRva,
                               kind == &v.strong ? "strong" : "weak", c, b.rva, b.match, Similarity(oldP.funcs[o], b),
                               oldP.funcs[o].insns.size(), b.insns.size());
                    }
                }
            }
            // votes weighted by code similarity: noisy votes for unlike code lose to fewer for near-identical code
            std::map<uint32_t, double> total;
            for (const auto& [n, c] : v.strong) {
                total[n] += c * 4;
            }
            for (const auto& [n, c] : v.weak) {
                total[n] += c;
            }
            // where address order expects it: between the new places of its matched old neighbours
            uint32_t lo = 0, hi = 0;
            bool window = Window(o, &lo, &hi);
            for (auto& [n, s] : total) {
                Func& cand = newP.funcs[n];
                if (!cand.decoded) {
                    Decode(newImg, cand);
                }
                s *= 0.1 + Similarity(oldP.funcs[o], cand);
                if (window && cand.rva > lo && cand.rva < hi) {
                    s *= 4; // votes and address order agree
                }
            }
            uint32_t best = 0;
            double bestScore = 0, second = 0;
            for (const auto& [n, s] : total) {
                if (s > bestScore) {
                    second = bestScore;
                    bestScore = s;
                    best = n;
                } else if (s > second) {
                    second = s;
                }
            }
            if (!bestScore || second * 3 > bestScore || newP.funcs[best].match >= 0) {
                continue;
            }

            Func& a = oldP.funcs[o];
            Func& b = newP.funcs[best];
            if (!b.decoded) {
                Decode(newImg, b);
            }
            bool exact = a.hash == b.hash;
            int strongVotes = v.strong.count(best) ? v.strong.at(best) : 0;
            int weakVotes = v.weak.count(best) ? v.weak.at(best) : 0;
            if (window && b.rva > lo && b.rva < hi) {
                strongVotes += 2; // address order is independent evidence
            }
            double sim = exact ? 1.0 : Similarity(a, b);
            // more agreeing evidence, less code similarity needed (register allocation alone changes the shapes);
            // the size must stay comparable when the bar is low
            // a dozen agreeing call sites outweigh rewritten code
            double bar = weakVotes >= 12    ? 0.0
                         : weakVotes >= 6   ? 0.1
                         : strongVotes >= 2 ? 0.15
                         : strongVotes      ? 0.35
                         : weakVotes >= 4   ? 0.2
                         : weakVotes >= 2   ? 0.4
                                            : 0.6;
            double ratio = static_cast<double>(std::max<size_t>(1, a.insns.size())) /
                           static_cast<double>(std::max<size_t>(1, b.insns.size()));
            bool comparable = ratio >= 0.5 && ratio <= 2.0;
            if (!exact && (sim < bar || (bar < 0.6 && !comparable))) {
                continue;
            }
            Link(o, static_cast<int>(best), exact);
            ++accepted;
        }
        return accepted;
    }
};

// --- enums: name tables (const char* arrays indexed by value) ---

struct Strings {
    std::unordered_map<std::string, std::vector<uint32_t>> at; // content -> rvas
    std::unordered_map<uint32_t, std::vector<uint32_t>> pointersTo; // string rva -> qword locations
};

// printable C string at rva, or empty
std::string CString(const Image& img, uint32_t rva)
{
    std::string s;
    for (uint32_t i = rva; img.InImage(i, 1) && s.size() < 512; ++i) {
        char c = static_cast<char>(img.mem[i]);
        if (c == 0) {
            return s;
        }
        if (c < 0x20 || c > 0x7E) {
            return {};
        }
        s += c;
    }
    return {};
}

Strings IndexStrings(const Image& img)
{
    Strings st;
    for (const auto& s : img.sections) {
        if (s.code) {
            continue;
        }
        for (uint32_t at = s.rva & ~7u; at + 8 <= s.rva + s.size; at += 8) {
            uint64_t va = img.Read<uint64_t>(at);
            if (va < img.imageBase || va - img.imageBase >= img.sizeOfImage) {
                continue;
            }
            uint32_t target = static_cast<uint32_t>(va - img.imageBase);
            if (!img.IsData(target)) {
                continue;
            }
            std::string str = CString(img, target);
            if (str.size() >= 2) {
                st.pointersTo[target].push_back(at);
                auto& list = st.at[str];
                if (std::find(list.begin(), list.end(), target) == list.end()) {
                    list.push_back(target);
                }
            }
        }
    }
    return st;
}

// the qword locations pointing at a string with this content
std::vector<uint32_t> PointersToContent(const Strings& st, const std::string& content)
{
    std::vector<uint32_t> locations;
    auto it = st.at.find(content);
    if (it == st.at.end()) {
        return locations;
    }
    for (uint32_t rva : it->second) {
        auto p = st.pointersTo.find(rva);
        if (p != st.pointersTo.end()) {
            locations.insert(locations.end(), p->second.begin(), p->second.end());
        }
    }
    return locations;
}

// the content of the table entry for value v (base: the virtual address of value 0's entry); empty if none
std::string TableEntry(const Image& img, int64_t base, int64_t v)
{
    int64_t at = base + 8 * v;
    if (at < 0 || !img.InImage(static_cast<uint32_t>(at), 8)) {
        return {};
    }
    uint64_t va = img.Read<uint64_t>(static_cast<uint32_t>(at));
    if (va < img.imageBase || va - img.imageBase >= img.sizeOfImage) {
        return {};
    }
    return CString(img, static_cast<uint32_t>(va - img.imageBase));
}

struct EnumPort {
    bool table = false; // a name table was found in both builds
    std::vector<std::pair<uint32_t, int64_t>> values; // the new values (dropped enumerators left out)
    int changed = 0, dropped = 0;
};

// Values from the name tables: the enumerators' names, pointed to from consecutive qwords at base + 8 * value.
EnumPort PortEnum(const Pack& pack, const symbolpack::Enum& e, const Image& oldImg, const Strings& oldStr,
                  const Image& newImg, const Strings& newStr)
{
    EnumPort port;
    port.values = e.values;

    // the old table: the base most enumerators agree on
    std::map<int64_t, int> bases;
    int named = 0;
    for (const auto& [name, value] : e.values) {
        auto locations = PointersToContent(oldStr, pack.strings[name]);
        named += !locations.empty();
        for (uint32_t l : locations) {
            bases[static_cast<int64_t>(l) - 8 * value]++;
        }
    }
    auto oldBase =
        std::max_element(bases.begin(), bases.end(), [](const auto& a, const auto& b) { return a.second < b.second; });
    if (oldBase == bases.end() || oldBase->second < 3 || oldBase->second * 10 < named * 6) {
        return port;
    }
    int64_t ob = oldBase->first;
    int64_t minValue = INT64_MAX, maxNamed = INT64_MIN;
    for (const auto& [name, value] : e.values) {
        if (TableEntry(oldImg, ob, value) == pack.strings[name]) {
            minValue = std::min(minValue, value);
            maxNamed = std::max(maxNamed, value);
        }
    }
    // where the old table's entries run out (tables can sit back to back: only bounds the search below)
    int64_t oldEnd = maxNamed + 1;
    while (!TableEntry(oldImg, ob, oldEnd).empty()) {
        ++oldEnd;
    }

    // the new table: starts with the same first entry, and holds the most of the old names
    std::string first = TableEntry(oldImg, ob, minValue);
    int64_t nb = 0;
    int bestHits = 0;
    for (uint32_t l : PointersToContent(newStr, first)) {
        int64_t base = static_cast<int64_t>(l) - 8 * minValue;
        std::unordered_set<std::string> entries;
        for (int64_t v = minValue; v < minValue + (oldEnd - minValue) * 2 + 64; ++v) {
            std::string s = TableEntry(newImg, base, v);
            if (s.empty()) {
                break;
            }
            entries.insert(s);
        }
        int hits = 0;
        for (const auto& [name, value] : e.values) {
            hits += entries.count(pack.strings[name]) > 0;
        }
        if (hits > bestHits) {
            bestHits = hits;
            nb = base;
        }
    }
    if (bestHits * 10 < named * 6) {
        return port;
    }
    std::unordered_map<std::string, int64_t> newIndex; // entry -> new value
    for (int64_t v = minValue;; ++v) {
        std::string s = TableEntry(newImg, nb, v);
        if (s.empty()) {
            break;
        }
        newIndex.emplace(s, v);
    }

    port.table = true;
    port.values.clear();
    std::unordered_map<int64_t, int64_t> moved; // old value -> new, for aliases
    for (const auto& [name, value] : e.values) {
        auto it = newIndex.find(pack.strings[name]);
        if (TableEntry(oldImg, ob, value) == pack.strings[name] && it != newIndex.end()) {
            moved[value] = it->second;
        }
    }
    for (const auto& [name, value] : e.values) {
        int64_t v = 0;
        auto it = newIndex.find(pack.strings[name]);
        bool inOldTable = TableEntry(oldImg, ob, value) == pack.strings[name];
        if (inOldTable && it != newIndex.end()) {
            v = it->second;
        } else if (inOldTable) {
            ++port.dropped; // gone from the game
            continue;
        } else if (value == maxNamed + 1 && moved.count(maxNamed)) {
            v = moved[maxNamed] + 1; // NUM_VALUES and friends, right after the last named value
        } else if (moved.count(value)) {
            v = moved[value]; // an alias of a named value
        } else if (value < minValue && value >= 0) {
            v = value; // before the table (NONE = 0 and the like)
        } else {
            ++port.dropped;
            continue;
        }
        port.changed += v != value;
        port.values.push_back({name, v});
    }
    return port;
}

// --- reading the inputs ---

std::wstring Widen(const std::string& s)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, L'\0');
    if (n > 1) {
        MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
    }
    return w;
}

std::string Narrow(const std::wstring& w)
{
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n - 1 : 0, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), n, nullptr, nullptr);
    return s;
}

std::vector<std::vector<std::string>> ReadTabLines(const std::wstring& path)
{
    std::vector<std::vector<std::string>> lines;
    std::ifstream f(path);
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.size() >= 3 && static_cast<uint8_t>(line[0]) == 0xEF) {
            line = line.substr(3); // BOM
        }
        if (line.empty() || line[0] == '#') {
            continue;
        }
        std::vector<std::string> cols;
        std::stringstream ss(line);
        std::string col;
        while (std::getline(ss, col, '\t')) {
            cols.push_back(col);
        }
        lines.push_back(cols);
    }
    return lines;
}

// --- the port, phase by phase ---

struct Placed {
    uint32_t rva;
    symbolpack::Status status;
};

struct DeltaVotes {
    std::map<int64_t, int> strong, weak;
};

struct Point {
    int64_t delta;
    int votes, total;
    bool fromIdentical;
};

struct ClassLayout {
    std::map<int64_t, std::map<int64_t, int>> votes; // old offset -> delta -> votes
    std::map<int64_t, int> identical; // old offset -> votes from identical code
    std::map<int64_t, Point> points; // reliable ones
    bool changed = false; // some reliable point moved
};

// how far evidence reaches past the last reliable point (the rest of that member, about)
constexpr int64_t kEvidenceReach = 16;

// why DeltaAt answered what it did
enum class Why {
    Unknown, // no answer (dropped in a changed class)
    NoEvidence, // the class has no reliable points: carried over
    AtPoint, // a reliable point at this offset
    Between, // between two reliable points that agree
    BeforeUnmoved, // before the first point, which didn't move (an insertion there would have moved it)
    NearLast, // just past the last point
    BeyondUnchanged, // past the evidence of a class that shows no change: carried over, unverified
    Loose, // Between or BeforeUnmoved, but the next point is far: padding there could have absorbed an insertion
};

// a member this close to the next reliable point after it can't have moved without moving that point
constexpr int64_t kTightBracket = 32;

const char* WhyText(Why why)
{
    switch (why) {
    case Why::Unknown: return "no determinable offset";
    case Why::NoEvidence: return "no evidence: carried over unverified";
    case Why::AtPoint: return "at a reliable point";
    case Why::Between: return "between reliable points that agree";
    case Why::BeforeUnmoved: return "before the first reliable point, which didn't move";
    case Why::NearLast: return "just past the last reliable point";
    case Why::BeyondUnchanged: return "beyond the evidence: carried over unverified";
    case Why::Loose: return "far from the next reliable point: carried over unverified";
    }
    return "?";
}

bool Verified(Why why)
{
    return why == Why::AtPoint || why == Why::Between || why == Why::BeforeUnmoved || why == Why::NearLast;
}

// a class's delta at an offset; false if it can't be told
bool DeltaAt(const ClassLayout& L, int64_t offset, int64_t* delta, Why* why)
{
    *why = Why::Unknown;
    if (L.points.empty()) {
        *delta = 0;
        *why = Why::NoEvidence;
        return true;
    }
    auto exact = L.points.find(offset);
    if (exact != L.points.end()) {
        *delta = exact->second.delta;
        *why = Why::AtPoint;
        return true;
    }
    auto upper = L.points.upper_bound(offset);
    if (upper != L.points.begin() && upper != L.points.end()) {
        auto lower = std::prev(upper);
        if (lower->second.delta == upper->second.delta) {
            *delta = lower->second.delta;
            *why = upper->first - offset <= kTightBracket ? Why::Between : Why::Loose;
            return true;
        }
        return false;
    }
    if (upper == L.points.begin()) {
        if (upper->second.delta != 0) {
            return false; // where before it the insertion was is unknown
        }
        *delta = 0;
        *why = upper->first - offset <= kTightBracket ? Why::BeforeUnmoved : Why::Loose;
        return true;
    }
    auto last = std::prev(L.points.end());
    if (offset - last->first <= kEvidenceReach) {
        *delta = last->second.delta;
        *why = Why::NearLast;
        return true;
    }
    if (!L.changed) {
        *delta = 0;
        *why = Why::BeyondUnchanged;
        return true;
    }
    return false;
}

// the evidence reaches the end of a type of this size
bool ReachesEnd(const ClassLayout& L, uint64_t size)
{
    return !L.points.empty() && static_cast<int64_t>(size) - std::prev(L.points.end())->first <= kEvidenceReach;
}

// the member's class and offset there (base classes included); -1 if not found, -2 if no such type
int32_t FindMember(const Pack& pack, const std::string& typeName, const std::string& field, std::string* owner,
                   int32_t* inOwner)
{
    const symbolpack::TypeChoice* choice = nullptr;
    for (const auto& c : pack.choices) {
        if (pack.strings[c.name] == typeName) {
            choice = &c;
            break;
        }
    }
    if (!choice) {
        return -2;
    }
    std::function<int32_t(uint32_t, int)> find = [&](uint32_t type, int depth) -> int32_t {
        if (depth > 16) {
            return -1;
        }
        for (const auto& mem : pack.types[type].members) {
            if (mem.tag == symbolpack::Data && pack.strings[mem.name] == field) {
                *owner = pack.strings[pack.types[type].name];
                *inOwner = mem.offset;
                return mem.offset;
            }
            if (mem.tag == symbolpack::Base && mem.baseType >= 0) {
                int32_t inner = find(static_cast<uint32_t>(mem.baseType), depth + 1);
                if (inner >= 0) {
                    return mem.offset + inner;
                }
            }
        }
        return -1;
    };
    return find(choice->chosen, 0);
}

bool EnumValue(const Pack& pack, const std::string& enumName, const std::string& name, int64_t* out)
{
    for (const auto& e : pack.enums) {
        if (pack.strings[e.name] != enumName) {
            continue;
        }
        for (const auto& [n, v] : e.values) {
            if (pack.strings[n] == name) {
                *out = v;
                return true;
            }
        }
    }
    return false;
}

struct Port {
    std::wstring oldExePath, oldPackPath, newExePath, newPackPath, usedPath, reportPath, fixesPath;

    Image oldImg, newImg;
    Pack oldPack, newPack;
    GUID newGuid = {};
    uint32_t newAge = 0, newStamp = 0, newSize = 0;

    Program oldP, newP;
    std::unique_ptr<Matcher> matcher;
    std::map<std::string, VTable> oldTables, newTables;
    std::vector<std::pair<uint32_t, uint32_t>> handPlaced; // fixes file: rva <old> <new>
    size_t matchedFuncs = 0, exactFuncs = 0;

    std::vector<uint32_t> oldDataStarts;
    std::unordered_map<uint32_t, DeltaVotes> deltas; // old data symbol start -> votes
    std::unordered_map<uint32_t, Placed> dataPlaced;
    std::unordered_map<uint32_t, Placed> placedCache;
    std::unordered_set<uint32_t> unplaced;

    std::unordered_map<std::string, std::vector<int>> methodsOf; // class -> old functions
    std::unordered_map<std::string, ClassLayout> layouts;
    std::unordered_map<std::string, EnumPort> enumPorts;
    std::vector<std::string> fixLog;
    std::set<std::string> handVerified; // "Type::field" and "Type::@size" from the fixes file

    int usedMissing = 0, usedMatched = 0, usedTotal = 0;

    // 0 ok, 1 error, 2 usage, 3 some --used names didn't make it
    int Run(int argc, wchar_t** argv);

  private:
    bool ParseArgs(int argc, wchar_t** argv);
    bool Load();
    void FindAllFunctions();
    void MatchFunctions();
    void DebugHooks();
    void ApplyHandPlacedFunctions();
    void PlaceGlobals();
    bool PlaceDataByVotes(uint32_t oldRva, Placed* out);
    bool Place(uint32_t oldRva, Placed* out);
    bool PlaceCached(uint32_t rva, Placed* out);
    void CarrySymbols();
    void PortLayouts();
    void PortEnums();
    void ApplyLayoutFixes();
    void UpdateEmbeddedSizes();
    bool WriteReport();
    void ReportUsed(FILE* report);
};

bool Port::ParseArgs(int argc, wchar_t** argv)
{
    if (argc < 5) {
        printf("usage: symport <old exe> <old pack> <new exe> <new pack> [--used <file>] [--report <file>] "
               "[--fixes <file>]\n");
        return false;
    }
    oldExePath = argv[1];
    oldPackPath = argv[2];
    newExePath = argv[3];
    newPackPath = argv[4];
    reportPath = newPackPath + L".report.txt";
    for (int i = 5; i + 1 < argc; i += 2) {
        if (wcscmp(argv[i], L"--used") == 0) {
            usedPath = argv[i + 1];
        } else if (wcscmp(argv[i], L"--report") == 0) {
            reportPath = argv[i + 1];
        } else if (wcscmp(argv[i], L"--fixes") == 0 || wcscmp(argv[i], L"--layout-fixes") == 0) {
            fixesPath = argv[i + 1];
        } else {
            printf("unknown option %ls\n", argv[i]);
            return false;
        }
    }
    return true;
}

bool Port::Load()
{
    std::string error;
    if (!LoadImage(oldExePath, &oldImg, &error)) {
        printf("old exe: %s\n", error.c_str());
        return false;
    }
    if (!LoadImage(newExePath, &newImg, &error)) {
        printf("new exe: %s\n", error.c_str());
        return false;
    }
    if (!symbolpack::Read(oldPackPath, &oldPack, &error)) {
        printf("old pack: %s\n", error.c_str());
        return false;
    }
    GUID guid = {};
    uint32_t age = 0, stamp = 0, sizeOfImage = 0;
    if (!symbolpack::ImageIdentity(oldImg.mem.data(), &guid, &age, &stamp, &sizeOfImage) ||
        memcmp(&guid, &oldPack.guid, sizeof(GUID)) != 0 || age != oldPack.age) {
        printf("the old pack (%s) isn't for the old exe\n",
               symbolpack::IdentityString(oldPack.guid, oldPack.age).c_str());
        return false;
    }
    if (!symbolpack::ImageIdentity(newImg.mem.data(), &newGuid, &newAge, &newStamp, &newSize)) {
        printf("the new exe has no CodeView record\n");
        return false;
    }
    return true;
}

// old functions: the pack's function records and code publics. Extents as for the new build (unwind data, else up to
// the return), never the PDB's sizes: identical code must decode identically on both sides.
void Port::FindAllFunctions()
{
    oldP.img = &oldImg;
    newP.img = &newImg;
    std::vector<uint32_t> starts;
    for (const auto& s : oldPack.symbols) {
        if (s.kind != symbolpack::Global && oldImg.IsCode(s.rva)) {
            starts.push_back(s.rva);
        }
    }
    std::sort(starts.begin(), starts.end());
    starts.erase(std::unique(starts.begin(), starts.end()), starts.end());
    for (size_t i = 0; i < starts.size(); ++i) {
        uint32_t next = i + 1 < starts.size() ? starts[i + 1] : starts[i] + 0x4000;
        oldP.Add(starts[i], Extent(oldImg, starts[i], next));
    }
    for (auto& f : oldP.funcs) {
        Decode(oldImg, f);
    }
    FindFunctions(newImg, newP);
    // matching discovers more functions (tail calls, leaves): Func references must stay valid while it does
    newP.funcs.reserve(newP.funcs.size() * 4 + 100000);
    printf("functions: %zu in the old build (pack), %zu found in the new one\n", oldP.funcs.size(), newP.funcs.size());
    matcher.reset(new Matcher{oldImg, newImg, oldP, newP});
}

void Port::MatchFunctions()
{
    Matcher& m = *matcher;

    // 1. identical code, unique on both sides
    {
        std::unordered_map<uint64_t, std::vector<int>> oldByHash, newByHash;
        for (size_t i = 0; i < oldP.funcs.size(); ++i) {
            oldByHash[oldP.funcs[i].hash].push_back(static_cast<int>(i));
        }
        for (size_t i = 0; i < newP.funcs.size(); ++i) {
            newByHash[newP.funcs[i].hash].push_back(static_cast<int>(i));
        }
        int n = 0;
        for (const auto& [h, olds] : oldByHash) {
            auto it = newByHash.find(h);
            if (olds.size() == 1 && it != newByHash.end() && it->second.size() == 1) {
                m.Link(olds[0], it->second[0], true);
                ++n;
            }
        }
        printf("pass 1 (identical, unique): %d\n", n);
    }

    // 2. RTTI vtables: anchors for the vftables, votes for their slots
    oldTables = FindVTables(oldImg);
    newTables = FindVTables(newImg);
    std::map<int, Votes> rttiVotes;
    int pairedTables = 0;
    for (const auto& [key, ot] : oldTables) {
        auto nt = newTables.find(key);
        if (nt == newTables.end()) {
            continue;
        }
        ++pairedTables;
        m.anchors[ot.rva] = nt->second.rva;
        // a changed slot count: the common prefix (new virtuals usually go last); Accept checks the code
        for (size_t i = 0; i < std::min(ot.slots.size(), nt->second.slots.size()); ++i) {
            int o = oldP.At(ot.slots[i]);
            int n = m.NewFunctionAt(nt->second.slots[i]);
            if (o >= 0 && n >= 0) {
                rttiVotes[o].weak[n] += 2;
            }
        }
    }
    printf("vtables: %zu old, %zu new, %d paired by class\n", oldTables.size(), newTables.size(), pairedTables);

    // 3. strings referenced by exactly one function on each side
    std::map<int, Votes> stringVotes;
    {
        std::unordered_map<std::string, std::set<int>> oldStrings, newStrings;
        for (size_t i = 0; i < oldP.funcs.size(); ++i) {
            for (const auto& r : oldP.funcs[i].refs) {
                if (r.kind == RipRel) {
                    std::string s = StringAt(oldImg, r.target);
                    if (!s.empty()) {
                        oldStrings[s].insert(static_cast<int>(i));
                    }
                }
            }
        }
        for (size_t i = 0; i < newP.funcs.size(); ++i) {
            for (const auto& r : newP.funcs[i].refs) {
                if (r.kind == RipRel) {
                    std::string s = StringAt(newImg, r.target);
                    if (!s.empty()) {
                        newStrings[s].insert(static_cast<int>(i));
                    }
                }
            }
        }
        for (const auto& [s, olds] : oldStrings) {
            auto it = newStrings.find(s);
            if (olds.size() == 1 && it != newStrings.end() && it->second.size() == 1) {
                stringVotes[*olds.begin()].weak[*it->second.begin()] += 2;
            }
        }
    }

    // 4. propagate until nothing moves; RTTI and string votes join each round
    for (int round = 1;; ++round) {
        std::map<int, Votes> votes;
        m.Propagate(votes);
        for (const auto* extra : {&rttiVotes, &stringVotes}) {
            for (const auto& [o, v] : *extra) {
                for (const auto& [n, c] : v.weak) {
                    votes[o].weak[n] += c;
                }
            }
        }
        m.FeatureVotes(votes);
        m.CallOrderVotes(votes);
        int accepted = m.Accept(votes);
        int filled = accepted ? 0 : m.FillGaps();
        // vtables of the same shape whose slots mostly match index for index: the rest match too (a destructor that
        // stopped being inlined looks nothing like its old self)
        if (!accepted && !filled) {
            for (const auto& [key, ot] : oldTables) {
                auto nt = newTables.find(key);
                if (nt == newTables.end() || ot.slots.size() != nt->second.slots.size() || ot.slots.size() < 3) {
                    continue;
                }
                size_t agree = 0;
                std::vector<std::pair<int, int>> open;
                for (size_t i = 0; i < ot.slots.size(); ++i) {
                    int o = oldP.At(ot.slots[i]);
                    int n = m.NewFunctionAt(nt->second.slots[i]);
                    if (o < 0 || n < 0) {
                        continue;
                    }
                    if (oldP.funcs[o].match == n) {
                        ++agree;
                    } else if (oldP.funcs[o].match < 0 && newP.funcs[n].match < 0) {
                        open.push_back({o, n});
                    }
                }
                if (agree * 10 >= ot.slots.size() * 8) {
                    for (const auto& [o, n] : open) {
                        if (oldP.funcs[o].match < 0 && newP.funcs[n].match < 0) {
                            m.Link(o, n, oldP.funcs[o].hash == newP.funcs[n].hash);
                            ++filled;
                        }
                    }
                }
            }
        }
        printf("round %d: %d matched by references, %d by address order\n", round, accepted, filled);
        if ((!accepted && !filled) || round > 100) {
            break;
        }
    }
}

// SYMPORT_DEBUG and SYMPORT_SHOW (see the top of the file)
void Port::DebugHooks()
{
    Matcher& m = *matcher;
    if (const char* dbg = getenv("SYMPORT_DEBUG")) {
        uint32_t want = static_cast<uint32_t>(strtoul(dbg, nullptr, 16));
        for (const auto& f : oldP.funcs) {
            for (const auto& r : f.refs) {
                if (r.target >= want && r.target < want + 64) {
                    printf("debug: 0x%X refs 0x%X (kind %d): match %d exact %d\n", f.rva, r.target, r.kind, f.match,
                           f.exact);
                }
            }
        }
        auto describe = [&](const char* side, Program& p, uint32_t rva) {
            int i = p.At(rva);
            int c = p.Containing(rva);
            if (i < 0) {
                printf("debug: %s: no function starts at 0x%X (inside %d)\n", side, rva, c);
                return;
            }
            const Func& f = p.funcs[i];
            printf("debug: %s: 0x%X size %u insns %zu refs %zu hash %016llX match %d exact %d pdata %d\n", side, f.rva,
                   f.size, f.insns.size(), f.refs.size(), static_cast<unsigned long long>(f.hash), f.match, f.exact,
                   PdataAt(*p.img, rva) != nullptr);
        };
        describe("old", oldP, want);
        describe("new", newP, want);
        if (int o = oldP.At(want); o >= 0) {
            std::map<uint32_t, int> callers; // new function -> matched callees in common
            for (const auto& r : oldP.funcs[o].refs) {
                int t = oldP.At(r.target);
                printf("debug:   ref kind %d -> 0x%X %s%s\n", r.kind, r.target,
                       t >= 0 ? (oldP.funcs[t].match >= 0 ? "matched" : "unmatched") : "",
                       oldImg.IsData(r.target) ? "data" : "");
                if (t >= 0 && oldP.funcs[t].match >= 0 && (r.kind == Call || r.kind == Jump)) {
                    uint32_t nt = newP.funcs[oldP.funcs[t].match].rva;
                    for (size_t g = 0; g < newP.funcs.size(); ++g) {
                        for (const auto& nr : newP.funcs[g].refs) {
                            if (nr.target == nt) {
                                callers[static_cast<uint32_t>(g)]++;
                                break;
                            }
                        }
                    }
                }
            }
            std::vector<std::pair<int, uint32_t>> ranked;
            for (const auto& [g, c] : callers) {
                ranked.push_back({c, g});
            }
            std::sort(ranked.rbegin(), ranked.rend());
            for (size_t i = 0; i < ranked.size() && i < 5; ++i) {
                const Func& g = newP.funcs[ranked[i].second];
                printf("debug:   candidate 0x%X: %d common callees, match %d, similarity %.2f, insns %zu vs %zu\n",
                       g.rva, ranked[i].first, g.match, Similarity(oldP.funcs[o], g), oldP.funcs[o].insns.size(),
                       g.insns.size());
            }
        }
        auto it = m.data.find(want);
        printf("debug: data votes for 0x%X: %zu strong, %zu weak\n", want,
               it == m.data.end() ? 0 : it->second.strong.size(), it == m.data.end() ? 0 : it->second.weak.size());
    }

    if (const char* show = getenv("SYMPORT_SHOW")) {
        std::unordered_map<uint32_t, std::string> oldNames;
        for (const auto& s : oldPack.symbols) {
            oldNames.emplace(s.rva, oldPack.strings[s.name]);
        }
        auto describeRefs = [&](const Image& img, const Func& f, bool isNew) {
            std::vector<std::string> out;
            for (const auto& r : f.refs) {
                std::string s = StringAt(img, r.target);
                if (!s.empty()) {
                    out.push_back("\"" + s.substr(0, 60) + "\"");
                    continue;
                }
                if (r.kind != Call && r.kind != Jump) {
                    continue;
                }
                uint32_t oldTarget = r.target;
                if (isNew) {
                    int n = newP.At(r.target);
                    if (n < 0 || newP.funcs[n].match < 0) {
                        out.push_back("?");
                        continue;
                    }
                    oldTarget = oldP.funcs[newP.funcs[n].match].rva;
                }
                auto name = oldNames.find(oldTarget);
                out.push_back(name != oldNames.end() ? name->second : "?");
            }
            return out;
        };
        for (const char* p = show; *p;) {
            uint32_t rva = static_cast<uint32_t>(strtoul(p, const_cast<char**>(&p), 16));
            int o = oldP.At(rva);
            int forced = -1; // <old>:<new> shows a candidate pair
            if (*p == ':') {
                ++p;
                forced = m.NewFunctionAt(static_cast<uint32_t>(strtoul(p, const_cast<char**>(&p), 16)));
                if (forced >= 0 && !newP.funcs[forced].decoded) {
                    Decode(newImg, newP.funcs[forced]);
                }
            }
            if (o >= 0 && (oldP.funcs[o].match >= 0 || forced >= 0)) {
                const Func& b = newP.funcs[forced >= 0 ? forced : oldP.funcs[o].match];
                printf("show 0x%X -> 0x%X (%s)\n", rva, b.rva, oldNames.count(rva) ? oldNames[rva].c_str() : "?");
                auto a = describeRefs(oldImg, oldP.funcs[o], false);
                auto n = describeRefs(newImg, b, true);
                for (size_t i = 0; i < std::max(a.size(), n.size()); ++i) {
                    printf("  %-60s | %s\n", i < a.size() ? a[i].c_str() : "", i < n.size() ? n[i].c_str() : "");
                }
            } else {
                printf("show 0x%X: not matched\n", rva);
            }
            while (*p == ',' || *p == ' ') {
                ++p;
            }
        }
    }
}

// hand placements from the fixes file (rva <old> <new>), checked by a human: they win over the matcher
void Port::ApplyHandPlacedFunctions()
{
    if (!fixesPath.empty()) {
        for (const auto& cols : ReadTabLines(fixesPath)) {
            if (cols.size() >= 3 && cols[0] == "rva") {
                handPlaced.push_back({static_cast<uint32_t>(std::stoul(cols[1], nullptr, 16)),
                                      static_cast<uint32_t>(std::stoul(cols[2], nullptr, 16))});
            }
        }
    }
    for (const auto& [oldRva, newRva] : handPlaced) {
        int o = oldP.At(oldRva);
        if (o < 0 || !oldImg.IsCode(oldRva)) {
            continue; // data: PlaceGlobals
        }
        int n = matcher->NewFunctionAt(newRva);
        if (n < 0) {
            printf("fixes: no function at new 0x%X\n", newRva);
            continue;
        }
        if (!newP.funcs[n].decoded) {
            Decode(newImg, newP.funcs[n]);
        }
        if (oldP.funcs[o].match >= 0) {
            newP.funcs[oldP.funcs[o].match].match = -1;
        }
        if (newP.funcs[n].match >= 0) {
            oldP.funcs[newP.funcs[n].match].match = -1;
        }
        matcher->Link(o, n, oldP.funcs[o].hash == newP.funcs[n].hash);
    }

    for (const auto& f : oldP.funcs) {
        matchedFuncs += f.match >= 0;
        exactFuncs += f.match >= 0 && f.exact;
    }
    printf("functions matched: %zu of %zu (%zu identical code)\n", matchedFuncs, oldP.funcs.size(), exactFuncs);
}

bool Port::PlaceDataByVotes(uint32_t oldRva, Placed* out)
{
    if (auto a = matcher->anchors.find(oldRva); a != matcher->anchors.end()) {
        *out = {a->second, symbolpack::Exact};
        return true;
    }
    auto d = deltas.find(oldRva);
    if (d == deltas.end()) {
        return false;
    }
    std::map<int64_t, int> total;
    int all = 0;
    for (const auto& [delta, c] : d->second.strong) {
        total[delta] += c * 4;
        all += c * 4;
    }
    for (const auto& [delta, c] : d->second.weak) {
        total[delta] += c;
        all += c;
    }
    auto best =
        std::max_element(total.begin(), total.end(), [](const auto& x, const auto& y) { return x.second < y.second; });
    if (best == total.end() || best->second * 10 < all * 8) {
        return false; // references disagree
    }
    int64_t rva = static_cast<int64_t>(oldRva) + best->first;
    if (rva < 0 || !newImg.IsData(static_cast<uint32_t>(rva))) {
        return false;
    }
    bool strongOnly = d->second.weak.empty() || d->second.strong.count(best->first);
    *out = {static_cast<uint32_t>(rva), strongOnly ? symbolpack::Exact : symbolpack::Matched};
    return true;
}

void Port::PlaceGlobals()
{
    // data: votes per old symbol, by the delta between old and new addresses of references into it
    for (const auto& s : oldPack.symbols) {
        if (oldImg.IsData(s.rva)) {
            oldDataStarts.push_back(s.rva);
        }
    }
    std::sort(oldDataStarts.begin(), oldDataStarts.end());
    oldDataStarts.erase(std::unique(oldDataStarts.begin(), oldDataStarts.end()), oldDataStarts.end());

    for (const auto& [target, v] : matcher->data) {
        auto it = std::upper_bound(oldDataStarts.begin(), oldDataStarts.end(), target);
        if (it == oldDataStarts.begin()) {
            continue;
        }
        uint32_t start = *(it - 1);
        if (target - start > 0x10000) {
            continue;
        }
        for (const auto& [n, c] : v.strong) {
            deltas[start].strong[static_cast<int64_t>(n) - target] += c;
        }
        for (const auto& [n, c] : v.weak) {
            deltas[start].weak[static_cast<int64_t>(n) - target] += c;
        }
    }

    // Globals no matched code references: between two placed neighbours of the same section that moved by the same
    // delta, they moved by it too (the linker keeps the order of objects within a section).
    {
        std::vector<std::pair<uint32_t, int64_t>> known; // old rva, delta, sorted
        for (uint32_t s : oldDataStarts) {
            Placed p;
            if (PlaceDataByVotes(s, &p)) {
                dataPlaced[s] = p;
                known.push_back({s, static_cast<int64_t>(p.rva) - s});
            }
        }
        size_t interpolated = 0;
        for (uint32_t s : oldDataStarts) {
            if (dataPlaced.count(s)) {
                continue;
            }
            auto next = std::upper_bound(known.begin(), known.end(), std::make_pair(s, INT64_MIN));
            if (next == known.begin() || next == known.end()) {
                continue;
            }
            auto prev = next - 1;
            if (prev->second != next->second || oldImg.SectionAt(prev->first) != oldImg.SectionAt(s) ||
                oldImg.SectionAt(next->first) != oldImg.SectionAt(s)) {
                continue;
            }
            int64_t rva = static_cast<int64_t>(s) + prev->second;
            if (rva >= 0 && newImg.IsData(static_cast<uint32_t>(rva))) {
                dataPlaced[s] = {static_cast<uint32_t>(rva), symbolpack::Matched};
                ++interpolated;
            }
        }
        printf("globals: %zu placed by references, %zu between neighbours that moved alike\n", known.size(),
               interpolated);
    }

    // Pointer globals (constant-initialized, often in .rdata): one that holds the address of something placed is the
    // one place in the new build holding the new address.
    {
        std::unordered_map<uint64_t, std::vector<uint32_t>> newQwords; // value -> locations
        for (const auto& s : newImg.sections) {
            if (s.code) {
                continue;
            }
            for (uint32_t at = s.rva & ~7u; at + 8 <= s.rva + s.size; at += 8) {
                uint64_t v = newImg.Read<uint64_t>(at);
                if (v >= newImg.imageBase && v - newImg.imageBase < newImg.sizeOfImage) {
                    newQwords[v].push_back(at);
                }
            }
        }
        size_t byPointer = 0;
        for (int pass = 0; pass < 2; ++pass) {
            for (uint32_t s : oldDataStarts) {
                if (dataPlaced.count(s) || (s & 7)) {
                    continue;
                }
                uint64_t v = oldImg.Read<uint64_t>(s);
                if (v < oldImg.imageBase || v - oldImg.imageBase >= oldImg.sizeOfImage) {
                    continue;
                }
                uint32_t target = static_cast<uint32_t>(v - oldImg.imageBase);
                uint32_t newTarget = 0;
                if (oldImg.IsCode(target)) {
                    int o = oldP.At(target);
                    if (o < 0 || oldP.funcs[o].match < 0) {
                        continue;
                    }
                    newTarget = newP.funcs[oldP.funcs[o].match].rva;
                } else if (auto d = dataPlaced.find(target); d != dataPlaced.end()) {
                    newTarget = d->second.rva;
                } else {
                    continue;
                }
                auto it = newQwords.find(newImg.imageBase + newTarget);
                if (it != newQwords.end() && it->second.size() == 1 && oldImg.SectionAt(s) &&
                    newImg.IsData(it->second[0])) {
                    dataPlaced[s] = {it->second[0], symbolpack::Matched};
                    ++byPointer;
                }
            }
        }
        printf("globals: %zu more by the address they hold\n", byPointer);
    }

    for (const auto& [oldRva, newRva] : handPlaced) {
        if (oldImg.IsData(oldRva)) {
            dataPlaced[oldRva] = {newRva, symbolpack::Matched};
        }
    }
}

bool Port::Place(uint32_t oldRva, Placed* out)
{
    if (oldImg.IsCode(oldRva)) {
        int o = oldP.At(oldRva);
        if (o >= 0 && oldP.funcs[o].match >= 0) {
            const Func& n = newP.funcs[oldP.funcs[o].match];
            *out = {n.rva, oldP.funcs[o].exact ? symbolpack::Exact : symbolpack::Matched};
            return true;
        }
        int c = oldP.Containing(oldRva);
        if (c >= 0 && oldP.funcs[c].match >= 0 && oldP.funcs[c].exact) {
            const Func& n = newP.funcs[oldP.funcs[c].match];
            *out = {n.rva + (oldRva - oldP.funcs[c].rva), symbolpack::Exact};
            return true;
        }
        return false;
    }
    auto it = dataPlaced.find(oldRva);
    if (it == dataPlaced.end()) {
        return false;
    }
    *out = it->second;
    return true;
}

bool Port::PlaceCached(uint32_t rva, Placed* out)
{
    if (auto it = placedCache.find(rva); it != placedCache.end()) {
        *out = it->second;
        return true;
    }
    if (unplaced.count(rva)) {
        return false;
    }
    if (Place(rva, out)) {
        placedCache[rva] = *out;
        return true;
    }
    unplaced.insert(rva);
    return false;
}

void Port::CarrySymbols()
{
    newPack.guid = newGuid;
    newPack.age = newAge;
    newPack.timeDateStamp = newStamp;
    newPack.sizeOfImage = newSize;
    // a chain reads "ported by symport from <PDB> to build <a> to build <b>", not nested
    const std::string ported = "ported by symport from ";
    std::string from = oldPack.source.rfind(ported, 0) == 0 ? oldPack.source : ported + oldPack.source;
    newPack.source = from + " to build " + symbolpack::IdentityString(newGuid, newAge);
    newPack.strings = oldPack.strings;

    for (const auto& s : oldPack.symbols) {
        Placed p;
        if (PlaceCached(s.rva, &p)) {
            symbolpack::Symbol ns = s;
            ns.rva = p.rva;
            ns.status = s.status == symbolpack::Matched ? symbolpack::Matched : p.status;
            if (ns.kind == symbolpack::Function) {
                int n = newP.At(p.rva);
                if (n >= 0) {
                    ns.size = newP.funcs[n].size;
                }
            }
            newPack.symbols.push_back(ns);
        }
    }
    for (const auto& d : oldPack.decorated) {
        Placed p;
        if (PlaceCached(d.rva, &p)) {
            symbolpack::Decorated nd = d;
            nd.rva = p.rva;
            nd.status = d.status == symbolpack::Matched ? symbolpack::Matched : p.status;
            newPack.decorated.push_back(nd);
        }
    }
    for (const auto& pick : oldPack.picks) {
        Placed p;
        if (PlaceCached(pick.rva, &p)) {
            newPack.picks.push_back({pick.name, p.rva});
        }
    }

    // layouts and enums: carried over, then corrected (PortLayouts, PortEnums, ApplyLayoutFixes)
    newPack.types = oldPack.types;
    for (auto& t : newPack.types) {
        t.status = symbolpack::Copied;
    }
    newPack.choices = oldPack.choices;
    newPack.enumNames = oldPack.enumNames;
    newPack.enums = oldPack.enums;
}

// Per class, this->field displacements of its matched methods: identical code keeps them (delta 0); in changed code,
// aligned instructions give old -> new. Reliable points (most votes agree) make a delta function over the class's
// offsets; members between two points that agree take their delta. In a class that changed, members without a
// determinable offset are dropped (GetFieldOffset then fails cleanly instead of pointing at the wrong bytes), and so is
// the size unless every point agrees.
void Port::PortLayouts()
{
    for (const auto& s : oldPack.symbols) {
        if (s.kind == symbolpack::Global) {
            continue;
        }
        const std::string& name = oldPack.strings[s.name];
        size_t sep = name.rfind("::");
        int o = oldP.At(s.rva);
        if (sep != std::string::npos && o >= 0) {
            auto& list = methodsOf[name.substr(0, sep)];
            if (std::find(list.begin(), list.end(), o) == list.end()) {
                list.push_back(o);
            }
        }
    }

    for (const auto& [cls, methods] : methodsOf) {
        ClassLayout& L = layouts[cls];
        for (int o : methods) {
            const Func& a = oldP.funcs[o];
            if (a.match < 0) {
                continue;
            }
            if (a.exact) {
                for (const auto& x : a.insns) {
                    if (x.thisRel && x.hasDisp && x.disp >= 0) {
                        L.votes[x.disp][0]++;
                        L.identical[x.disp]++;
                    }
                }
                continue;
            }
            const Func& b = newP.funcs[a.match];
            for (const auto& [i, j] : matcher->Aligned(o, a.match)) {
                const Insn& x = a.insns[i];
                const Insn& y = b.insns[j];
                if (x.thisRel && x.hasDisp && x.disp >= 0 && y.thisRel && y.hasDisp && y.disp >= 0) {
                    L.votes[x.disp][y.disp - x.disp]++;
                }
            }
        }
        for (const auto& [offset, deltasAt] : L.votes) {
            int total = 0;
            auto best = deltasAt.begin();
            for (auto it = deltasAt.begin(); it != deltasAt.end(); ++it) {
                total += it->second;
                if (it->second > best->second) {
                    best = it;
                }
            }
            bool fromIdentical = L.identical.count(offset) && best->first == 0;
            if (best->second * 4 >= total * 3 && (total >= 2 || fromIdentical)) {
                L.points[offset] = {best->first, best->second, total, fromIdentical};
                L.changed |= best->first != 0;
            }
        }
    }

    if (const char* cls = getenv("SYMPORT_DEBUG_CLASS")) {
        auto it = layouts.find(cls);
        if (it != layouts.end()) {
            for (const auto& [offset, deltasAt] : it->second.votes) {
                auto p = it->second.points.find(offset);
                printf("class %s @%lld:", cls, static_cast<long long>(offset));
                for (const auto& [d, c] : deltasAt) {
                    printf(" %+lld x%d", static_cast<long long>(d), c);
                }
                printf("%s\n", p != it->second.points.end() ? "  (reliable)" : "");
            }
        }
    }

    size_t classesChanged = 0, membersMoved = 0, membersDropped = 0, sizesDropped = 0;
    for (const auto& c : newPack.choices) {
        auto it = layouts.find(newPack.strings[c.name]);
        if (it == layouts.end() || !it->second.changed) {
            continue;
        }
        ++classesChanged;
        const ClassLayout& L = it->second;
        std::vector<uint32_t> copies = c.equals;
        copies.insert(copies.begin(), c.chosen);
        for (uint32_t ti : copies) {
            symbolpack::Type& t = newPack.types[ti];
            if (t.status == symbolpack::Changed) {
                continue; // a copy shared with another name, done
            }
            // the reliable points around a member, and where they went
            auto neighbours = [&](const symbolpack::Member& mem, int64_t* lowerEnd, int64_t* upperNew) {
                auto upper = L.points.upper_bound(mem.offset);
                if (upper == L.points.begin() || upper == L.points.end()) {
                    return false;
                }
                auto lower = std::prev(upper);
                uint64_t lowerSize = 1;
                for (const auto& other : t.members) {
                    if (other.tag == symbolpack::Data && other.offset == lower->first) {
                        lowerSize = std::max<uint64_t>(1, other.size);
                        break;
                    }
                }
                *lowerEnd = lower->first + lower->second.delta + static_cast<int64_t>(lowerSize);
                *upperNew = upper->first + upper->second.delta;
                return true;
            };
            // votes at the member's own offset that all agree, when the result stays between its neighbours
            auto direct = [&](const symbolpack::Member& mem, int64_t* delta) {
                auto v = L.votes.find(mem.offset);
                if (v == L.votes.end() || v->second.size() != 1) {
                    return false;
                }
                int64_t d = v->second.begin()->first;
                int64_t lowerEnd = 0, upperNew = 0;
                if (neighbours(mem, &lowerEnd, &upperNew) &&
                    (mem.offset + d < lowerEnd || mem.offset + d + static_cast<int64_t>(mem.size) > upperNew)) {
                    return false;
                }
                *delta = d;
                return true;
            };
            // A member between two points that moved differently (an insertion that used up padding): placed only
            // when exactly one aligned spot fits between the lower point's new end and the upper point's new start.
            auto packed = [&](const symbolpack::Member& mem, int64_t* delta) {
                int64_t lowerEnd = 0, upperNew = 0;
                if (!neighbours(mem, &lowerEnd, &upperNew)) {
                    return false;
                }
                int64_t align = mem.size >= 8 && mem.size % 8 == 0 ? 8
                                : mem.size % 4 == 0                ? 4
                                : mem.size % 2 == 0                ? 2
                                                                   : 1;
                int64_t first = (lowerEnd + align - 1) / align * align;
                int64_t last = upperNew - static_cast<int64_t>(mem.size);
                if (last < first || last - first >= align) {
                    return false; // no spot, or more than one
                }
                *delta = first - mem.offset;
                return true;
            };
            std::vector<symbolpack::Member> kept;
            for (auto mem : t.members) {
                int64_t delta = 0;
                Why why;
                if (mem.tag != symbolpack::Data) {
                    kept.push_back(mem);
                } else if (DeltaAt(L, mem.offset, &delta, &why) || direct(mem, &delta) || packed(mem, &delta)) {
                    membersMoved += delta != 0;
                    mem.offset = static_cast<int32_t>(mem.offset + delta);
                    kept.push_back(mem);
                } else {
                    ++membersDropped;
                }
            }
            t.members = std::move(kept);
            // the size follows the last point only when the evidence reaches the end
            if (ReachesEnd(L, t.size)) {
                t.size = static_cast<uint64_t>(static_cast<int64_t>(t.size) + std::prev(L.points.end())->second.delta);
            } else {
                t.size = 0;
                ++sizesDropped;
            }
            t.status = symbolpack::Changed;
        }
    }
    // classes whose code shows nothing moved, as far as the evidence reaches: verified when it reaches the end
    for (const auto& c : newPack.choices) {
        auto it = layouts.find(newPack.strings[c.name]);
        if (it == layouts.end() || it->second.changed || it->second.points.empty()) {
            continue;
        }
        std::vector<uint32_t> copies = c.equals;
        copies.insert(copies.begin(), c.chosen);
        for (uint32_t ti : copies) {
            if (newPack.types[ti].status == symbolpack::Copied && ReachesEnd(it->second, newPack.types[ti].size)) {
                newPack.types[ti].status = symbolpack::Verified;
            }
        }
    }
    printf("layouts: %zu classes changed: %zu member offsets moved, %zu members and %zu sizes dropped (unknown)\n",
           classesChanged, membersMoved, membersDropped, sizesDropped);
}

// enums: from their name tables where the game has one
void Port::PortEnums()
{
    Strings oldStr = IndexStrings(oldImg);
    Strings newStr = IndexStrings(newImg);
    size_t withTable = 0, enumsChanged = 0, enumeratorsDropped = 0;
    for (auto& e : newPack.enums) {
        if (e.values.size() < 3) {
            continue;
        }
        EnumPort port = PortEnum(oldPack, e, oldImg, oldStr, newImg, newStr);
        if (!port.table) {
            continue;
        }
        if (getenv("SYMPORT_DEBUG_ENUMS") && (port.changed || port.dropped)) {
            printf("debug enum %s: %d changed, %d dropped\n", newPack.str(e.name), port.changed, port.dropped);
            std::unordered_map<uint32_t, int64_t> now(port.values.begin(), port.values.end());
            for (const auto& [n, v] : e.values) {
                auto it = now.find(n);
                if (it == now.end() || it->second != v) {
                    printf("debug   %s: %lld -> %lld\n", newPack.str(n), static_cast<long long>(v),
                           it == now.end() ? -1LL : static_cast<long long>(it->second));
                }
            }
        }
        ++withTable;
        enumsChanged += port.changed > 0 || port.dropped > 0;
        enumeratorsDropped += port.dropped;
        e.values = port.values;
        enumPorts[newPack.strings[e.name]] = port;
    }
    printf("enums: %zu verified by name tables, %zu of them changed, %zu enumerators dropped\n", withTable,
           enumsChanged, enumeratorsDropped);
}

void Port::ApplyLayoutFixes()
{
    if (fixesPath.empty()) {
        return;
    }
    std::unordered_map<std::string, const symbolpack::TypeChoice*> choiceOf;
    for (const auto& c : newPack.choices) {
        choiceOf[newPack.strings[c.name]] = &c;
    }
    for (const auto& cols : ReadTabLines(fixesPath)) {
        if (!cols.empty() && cols[0] == "rva") {
            fixLog.push_back("hand placement: " + cols[1] + " -> " + cols[2]);
            continue;
        }
        if (cols.size() >= 3 && cols[0] == "verified") {
            // checked by hand in both builds' code: the report says so instead of "unverified"
            if (!choiceOf.count(cols[1])) {
                fixLog.push_back("verified line ignored (no type " + cols[1] + ")");
                continue;
            }
            handVerified.insert(cols[1] + "::" + cols[2]);
            fixLog.push_back("verified by hand: " + cols[1] + " " + cols[2]);
            continue;
        }
        if (cols.size() < 3) {
            fixLog.push_back("layout fix ignored (too few columns): " + (cols.empty() ? "" : cols[0]));
            continue;
        }
        auto c = choiceOf.find(cols[0]);
        if (c == choiceOf.end()) {
            fixLog.push_back("layout fix ignored (no type " + cols[0] + ")");
            continue;
        }
        std::vector<uint32_t> copies = c->second->equals;
        copies.insert(copies.begin(), c->second->chosen);
        bool applied = false;
        for (uint32_t ti : copies) {
            symbolpack::Type& t = newPack.types[ti];
            bool changed = false;
            if (cols[1] == "@size") {
                t.size = std::stoull(cols[2]);
                changed = true;
            } else if (cols[1] == "@shift" && cols.size() >= 4) {
                int32_t from = std::stoi(cols[2]);
                int32_t delta = std::stoi(cols[3]);
                for (auto& mem : t.members) {
                    if (mem.offset >= from) {
                        mem.offset += delta;
                    }
                }
                t.size = static_cast<uint64_t>(static_cast<int64_t>(t.size) + delta);
                changed = true;
            } else {
                for (auto& mem : t.members) {
                    if (mem.tag == symbolpack::Data && newPack.strings[mem.name] == cols[1]) {
                        mem.offset = std::stoi(cols[2]);
                        changed = true;
                    }
                }
                if (!changed) {
                    // PortLayouts dropped it (no evidence): the hand-checked offset brings it back. newPack.types
                    // started as a copy of oldPack.types, so the same index is the same copy, and the packs share
                    // their strings.
                    for (const auto& mem : oldPack.types[ti].members) {
                        if (mem.tag == symbolpack::Data && oldPack.strings[mem.name] == cols[1]) {
                            symbolpack::Member restored = mem;
                            restored.offset = std::stoi(cols[2]);
                            auto before = [](int32_t o, const symbolpack::Member& m) { return o < m.offset; };
                            t.members.insert(
                                std::upper_bound(t.members.begin(), t.members.end(), restored.offset, before),
                                restored);
                            changed = true;
                            break;
                        }
                    }
                }
            }
            if (changed) {
                t.status = symbolpack::Changed;
                applied = true;
            }
        }
        if (!applied) {
            fixLog.push_back("layout fix ignored (no member " + cols[0] + "::" + cols[1] + ")");
            continue;
        }
        std::string line = "layout fix: " + cols[0];
        for (size_t i = 1; i < cols.size(); ++i) {
            line += " " + cols[i];
        }
        fixLog.push_back(line);
    }
}

void Port::ReportUsed(FILE* report)
{
    std::set<std::vector<std::string>> used;
    for (auto& cols : ReadTabLines(usedPath)) {
        used.insert(cols);
    }

    std::unordered_map<std::string, uint32_t> oldPick, newPick;
    std::unordered_map<std::string, uint32_t> oldDecorated, newDecorated;
    for (const auto& p : oldPack.picks) {
        oldPick[oldPack.strings[p.name]] = p.rva;
    }
    for (const auto& p : newPack.picks) {
        newPick[newPack.strings[p.name]] = p.rva;
    }
    for (const auto& d : oldPack.decorated) {
        oldDecorated.emplace(oldPack.strings[d.name], d.rva);
    }
    for (const auto& d : newPack.decorated) {
        newDecorated.emplace(newPack.strings[d.name], d.rva);
    }

    fprintf(report, "\n--- names the loader and plugins look up (--used) ---\n");
    for (const auto& cols : used) {
        if (cols.size() < 2 || cols[0] != "symbol") {
            continue;
        }
        ++usedTotal;
        const std::string& name = cols[1];
        bool decorated = name[0] == '?';
        auto& oldMap = decorated ? oldDecorated : oldPick;
        auto& newMap = decorated ? newDecorated : newPick;
        auto o = oldMap.find(name);
        auto n = newMap.find(name);
        if (o == oldMap.end()) {
            fprintf(report, "symbol  %-70s not in the old build either\n", name.c_str());
            continue;
        }
        if (n == newMap.end()) {
            ++usedMissing;
            fprintf(report, "symbol  %-70s MISSING (old rva 0x%X: no match in the new build)\n", name.c_str(),
                    o->second);
            continue;
        }
        Placed p{};
        PlaceCached(o->second, &p);
        const char* how = p.status == symbolpack::Exact ? "identical" : "MATCHED (check)";
        usedMatched += p.status != symbolpack::Exact;
        std::string extra;
        if (oldImg.IsCode(o->second)) {
            int oi = oldP.At(o->second);
            if (oi >= 0 && oldP.funcs[oi].match >= 0 && !oldP.funcs[oi].exact) {
                char buf[64];
                snprintf(buf, sizeof(buf), " similarity %.2f",
                         Similarity(oldP.funcs[oi], newP.funcs[oldP.funcs[oi].match]));
                extra = buf;
            }
        }
        fprintf(report, "symbol  %-70s 0x%X -> 0x%X %s%s\n", name.c_str(), o->second, n->second, how, extra.c_str());
    }

    fprintf(report, "\n--- fields (offsets from the classes' own methods) ---\n");
    int fieldsMoved = 0, fieldsDropped = 0, fieldsVerified = 0, fieldsUnverified = 0;
    for (const auto& cols : used) {
        if (cols.size() < 3 || cols[0] != "field") {
            continue;
        }
        std::string owner, newOwner;
        int32_t inOwner = -1, newInOwner = -1;
        int32_t oldOffset = FindMember(oldPack, cols[1], cols[2], &owner, &inOwner);
        if (oldOffset < 0) {
            fprintf(report, "field   %s::%s: not in the old build\n", cols[1].c_str(), cols[2].c_str());
            continue;
        }
        int32_t newOffset = FindMember(newPack, cols[1], cols[2], &newOwner, &newInOwner);
        static const ClassLayout kNone;
        auto L = layouts.find(owner);
        const ClassLayout& layout = L != layouts.end() ? L->second : kNone;
        int64_t delta = 0;
        Why why;
        bool told = DeltaAt(layout, inOwner, &delta, &why);
        std::string evidence = owner + ": ";
        if (why == Why::AtPoint) {
            const Point& p = layout.points.at(inOwner);
            char buf[96];
            snprintf(buf, sizeof(buf), "%d of %d votes for %+lld", p.votes, p.total, static_cast<long long>(p.delta));
            evidence += buf;
        } else if (!told && newOffset >= 0) {
            evidence += "its own offset's votes, or the one spot that fits between moved neighbours";
            why = Why::Between; // placed by evidence about this member
        } else {
            evidence += WhyText(why);
        }
        if (layout.changed) {
            evidence += " (class changed)";
        }
        const char* verdict;
        if (newOffset < 0) {
            verdict = "DROPPED (unknown in the new build)";
            ++fieldsDropped;
        } else if (newOffset != oldOffset) {
            verdict = "moved";
            ++fieldsMoved;
        } else if (Verified(why)) {
            verdict = "same";
            ++fieldsVerified;
        } else if (handVerified.count(cols[1] + "::" + cols[2])) {
            verdict = "same";
            evidence = cols[1] + ": verified by hand (fixes file)";
            ++fieldsVerified;
        } else {
            verdict = "same (unverified)";
            ++fieldsUnverified;
        }
        fprintf(report, "field   %s::%s: %d -> %d %s [%s]\n", cols[1].c_str(), cols[2].c_str(), oldOffset, newOffset,
                verdict, evidence.c_str());
    }
    printf("used fields: %d moved, %d same with evidence, %d same without evidence, %d DROPPED\n", fieldsMoved,
           fieldsVerified, fieldsUnverified, fieldsDropped);

    fprintf(report, "\n--- enums (from the game's name tables where it has one) ---\n");
    int enumsVerified = 0, enumsUnverified = 0, enumsDropped = 0, enumsMoved = 0;
    for (const auto& cols : used) {
        if (cols.size() < 3 || cols[0] != "enum") {
            continue;
        }
        int64_t ov = 0, nv = 0;
        bool hasOld = EnumValue(oldPack, cols[1], cols[2], &ov);
        bool hasNew = EnumValue(newPack, cols[1], cols[2], &nv);
        bool table = enumPorts.count(cols[1]) > 0;
        if (!hasOld) {
            fprintf(report, "enum    %s::%s: not in the old build\n", cols[1].c_str(), cols[2].c_str());
            continue;
        }
        const char* verdict;
        if (!hasNew) {
            verdict = "DROPPED (gone, or not placeable)";
            ++enumsDropped;
        } else if (!table) {
            verdict = "same (unverified: no name table)";
            ++enumsUnverified;
        } else if (nv != ov) {
            verdict = "changed (name table)";
            ++enumsMoved;
        } else {
            verdict = "same (name table)";
            ++enumsVerified;
        }
        fprintf(report, "enum    %s::%s: %lld -> %lld %s\n", cols[1].c_str(), cols[2].c_str(),
                static_cast<long long>(ov), static_cast<long long>(hasNew ? nv : -1), verdict);
    }
    printf("used enum values: %d changed, %d same (name table), %d same without evidence, %d DROPPED\n", enumsMoved,
           enumsVerified, enumsUnverified, enumsDropped);

    fprintf(report, "\n--- type sizes ---\n");
    auto chosen = [](const Pack& pack, const std::string& name) -> const symbolpack::Type* {
        for (const auto& c : pack.choices) {
            if (pack.strings[c.name] == name) {
                return &pack.types[c.chosen];
            }
        }
        return nullptr;
    };
    for (const auto& cols : used) {
        if (cols.size() < 2 || cols[0] != "size") {
            continue;
        }
        const symbolpack::Type* o = chosen(oldPack, cols[1]);
        const symbolpack::Type* n = chosen(newPack, cols[1]);
        if (!o) {
            fprintf(report, "size    %s: not in the old build\n", cols[1].c_str());
            continue;
        }
        uint64_t newSize = n ? n->size : 0;
        const char* verdict;
        if (!newSize) {
            verdict = "DROPPED (unknown in the new build)";
        } else if (newSize != o->size) {
            verdict = n->status == symbolpack::Changed ? "changed" : "changed (unverified)";
        } else if (n->status == symbolpack::Verified || n->status == symbolpack::Changed) {
            verdict = "same";
        } else if (handVerified.count(cols[1] + "::@size")) {
            verdict = "same (verified by hand: fixes file)";
        } else {
            verdict = "same (unverified: no evidence reaching the end of the type)";
        }
        fprintf(report, "size    %s: %llu -> %llu %s\n", cols[1].c_str(), static_cast<unsigned long long>(o->size),
                static_cast<unsigned long long>(newSize), verdict);
    }
}

// Members whose type is a class that changed size (embedded, or arrays of it) get the new size, for the explorer and
// for later ports. Members of classes that themselves keep their offsets: only the recorded size changes.
void Port::UpdateEmbeddedSizes()
{
    std::unordered_map<std::string, uint64_t> resized;
    for (size_t i = 0; i < newPack.choices.size(); ++i) {
        const auto& oldType = oldPack.types[oldPack.choices[i].chosen];
        const auto& newType = newPack.types[newPack.choices[i].chosen];
        if (newType.size && newType.size != oldType.size) {
            resized[newPack.strings[newPack.choices[i].name]] = newType.size;
        }
    }
    if (resized.empty()) {
        return;
    }
    size_t updated = 0;
    for (auto& t : newPack.types) {
        for (auto& mem : t.members) {
            const std::string type = newPack.strings[mem.type];
            uint64_t count = 1;
            std::string element = type;
            size_t bracket = type.find('[');
            if (bracket != std::string::npos && type.back() == ']') {
                element = type.substr(0, bracket);
                count = std::strtoull(type.c_str() + bracket + 1, nullptr, 10);
            }
            auto it = resized.find(element);
            if (it != resized.end() && count && mem.size != it->second * count) {
                mem.size = it->second * count;
                ++updated;
            }
        }
    }
    printf("layouts: %zu member size(s) updated for %zu resized type(s)\n", updated, resized.size());
}

bool Port::WriteReport()
{
    FILE* report = _wfopen(reportPath.c_str(), L"w");
    if (!report) {
        printf("cannot write the report %ls\n", reportPath.c_str());
        return false;
    }
    fprintf(report, "symport report\nold: %s (%s)\nnew: build %s (%s)\n\n", oldPack.source.c_str(),
            Narrow(oldImg.path).c_str(), symbolpack::IdentityString(newGuid, newAge).c_str(),
            Narrow(newImg.path).c_str());
    fprintf(report, "functions: %zu old, %zu new; matched %zu (%zu identical code)\n", oldP.funcs.size(),
            newP.funcs.size(), matchedFuncs, exactFuncs);
    fprintf(report, "symbol records: %zu of %zu carried over; decorated %zu of %zu; picks %zu of %zu\n",
            newPack.symbols.size(), oldPack.symbols.size(), newPack.decorated.size(), oldPack.decorated.size(),
            newPack.picks.size(), oldPack.picks.size());
    for (const auto& l : fixLog) {
        fprintf(report, "%s\n", l.c_str());
    }

    if (!usedPath.empty()) {
        ReportUsed(report);
    }

    // displacement changes in changed methods, grouped by class: a field moved, or code changed
    fprintf(report, "\n--- displacement changes in matched-but-changed functions (by class) ---\n");
    std::unordered_map<uint32_t, std::string> oldFunctionName;
    for (const auto& s : oldPack.symbols) {
        if (s.kind == symbolpack::Function) {
            oldFunctionName.emplace(s.rva, oldPack.strings[s.name]);
        }
    }
    std::map<std::string, std::map<std::pair<int64_t, int64_t>, int>> byClass;
    std::map<std::string, std::set<std::string>> classFunctions;
    for (const auto& [rva, changes] : matcher->dispChanges) {
        std::string name = oldFunctionName.count(rva) ? oldFunctionName[rva] : "?";
        size_t sep = name.rfind("::");
        std::string cls = sep == std::string::npos ? "(free functions)" : name.substr(0, sep);
        for (const auto& [pair, c] : changes) {
            byClass[cls][pair] += c;
        }
        classFunctions[cls].insert(name);
    }
    for (const auto& [cls, changes] : byClass) {
        fprintf(report, "%s (%zu function(s)):", cls.c_str(), classFunctions[cls].size());
        int shown = 0;
        std::vector<std::pair<std::pair<int64_t, int64_t>, int>> sorted(changes.begin(), changes.end());
        std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        for (const auto& [pair, c] : sorted) {
            if (shown++ == 12) {
                fprintf(report, " ...");
                break;
            }
            fprintf(report, " %lld->%lld x%d", static_cast<long long>(pair.first), static_cast<long long>(pair.second),
                    c);
        }
        fprintf(report, "\n");
    }
    fclose(report);
    return true;
}

int Port::Run(int argc, wchar_t** argv)
{
    if (!ParseArgs(argc, argv)) {
        return 2;
    }
    if (!Load()) {
        return 1;
    }
    FindAllFunctions();
    MatchFunctions();
    DebugHooks();
    ApplyHandPlacedFunctions();
    PlaceGlobals();
    CarrySymbols();
    PortLayouts();
    PortEnums();
    ApplyLayoutFixes();
    UpdateEmbeddedSizes();

    std::string error;
    if (!symbolpack::Write(newPack, newPackPath, &error)) {
        printf("cannot write %ls: %s\n", newPackPath.c_str(), error.c_str());
        return 1;
    }
    if (!WriteReport()) {
        return 1;
    }

    printf("wrote %ls (%zu of %zu symbol records)\n", newPackPath.c_str(), newPack.symbols.size(),
           oldPack.symbols.size());
    if (usedTotal) {
        printf("used names: %d, %d missing, %d matched without identical code (see the report)\n", usedTotal,
               usedMissing, usedMatched);
    }
    printf("report: %ls\n", reportPath.c_str());
    return usedMissing ? 3 : 0;
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
    auto port = std::make_unique<Port>(); // big: off the stack
    return port->Run(argc, argv);
}

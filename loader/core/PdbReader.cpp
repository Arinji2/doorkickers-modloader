// A small, read-only PDB 7.0 reader: MSF container, DBI module list, TPI types and CodeView symbols. It exists for
// Wine/Proton, whose dbghelp parses the PDB but drops base classes, vtable pointers and some publics (see msc.c); the
// game PDB's layouts and names are then wrong or missing. The result is a symbolpack::Pack, so the loader's existing
// pack backend answers every lookup. No dbghelp, no DIA, no allocation in the crash-report path (that is the pack's).
#include "core/PdbReader.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pdbreader {

namespace {

constexpr uint32_t kStreamPdb = 1;
constexpr uint32_t kStreamTpi = 2;
constexpr uint32_t kStreamDbi = 3;

constexpr uint32_t kPdbVersionVc70 = 19990903;
constexpr uint32_t kDbiVersionV70 = 19990903;
constexpr uint32_t kTpiVersionV80 = 20040203;

// --- little-endian reads with bounds checks ---

class Reader {
  public:
    Reader(const void* data, size_t size)
        : p_(static_cast<const uint8_t*>(data)), end_(static_cast<const uint8_t*>(data) + size)
    {
    }

    template <typename T> bool Get(T* value)
    {
        if (static_cast<size_t>(end_ - p_) < sizeof(T)) {
            return false;
        }
        memcpy(value, p_, sizeof(T));
        p_ += sizeof(T);
        return true;
    }

    bool Skip(size_t n)
    {
        if (static_cast<size_t>(end_ - p_) < n) {
            return false;
        }
        p_ += n;
        return true;
    }

    bool Bytes(size_t n, const uint8_t** out)
    {
        if (static_cast<size_t>(end_ - p_) < n) {
            return false;
        }
        *out = p_;
        p_ += n;
        return true;
    }

    bool CString(std::string* out)
    {
        const uint8_t* start = p_;
        while (p_ < end_ && *p_ != 0) {
            ++p_;
        }
        if (p_ == end_) {
            return false;
        }
        out->assign(reinterpret_cast<const char*>(start), static_cast<size_t>(p_ - start));
        ++p_; // NUL
        return true;
    }

    size_t Remaining() const { return static_cast<size_t>(end_ - p_); }
    const uint8_t* Ptr() const { return p_; }

  private:
    const uint8_t* p_;
    const uint8_t* end_;
};

// Numeric leaf (CV_NUMERIC): a 16-bit value, or a type code followed by it.
bool ReadNumeric(Reader& r, int64_t* value)
{
    uint16_t first = 0;
    if (!r.Get(&first)) {
        return false;
    }
    if (first < 0x8000) {
        *value = first;
        return true;
    }

    switch (first) {
    case 0x8000: { // LF_CHAR
        int8_t v = 0;
        if (!r.Get(&v)) {
            return false;
        }
        *value = v;
        return true;
    }
    case 0x8001: { // LF_SHORT
        int16_t v = 0;
        if (!r.Get(&v)) {
            return false;
        }
        *value = v;
        return true;
    }
    case 0x8002: { // LF_USHORT
        uint16_t v = 0;
        if (!r.Get(&v)) {
            return false;
        }
        *value = v;
        return true;
    }
    case 0x8003: { // LF_LONG
        int32_t v = 0;
        if (!r.Get(&v)) {
            return false;
        }
        *value = v;
        return true;
    }
    case 0x8004: { // LF_ULONG
        uint32_t v = 0;
        if (!r.Get(&v)) {
            return false;
        }
        *value = v;
        return true;
    }
    case 0x8009: { // LF_QUADWORD
        int64_t v = 0;
        if (!r.Get(&v)) {
            return false;
        }
        *value = v;
        return true;
    }
    case 0x800a: { // LF_UQUADWORD
        uint64_t v = 0;
        if (!r.Get(&v)) {
            return false;
        }
        *value = static_cast<int64_t>(v);
        return true;
    }
    default:
        return false; // real, BCD, ...
    }
}

// --- MSF 7.0 container ---

class MsfFile {
  public:
    MsfFile() = default;
    ~MsfFile() { Close(); }

    MsfFile(const MsfFile&) = delete;
    MsfFile& operator=(const MsfFile&) = delete;

    struct View {
        const uint8_t* data = nullptr;
        size_t size = 0;
        std::vector<uint8_t> owned;
    };

    bool Open(const std::wstring& path, std::string* error)
    {
        Close();
        file_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file_ == INVALID_HANDLE_VALUE) {
            *error = "cannot open the PDB";
            return false;
        }

        LARGE_INTEGER size = {};
        if (!GetFileSizeEx(file_, &size) || size.QuadPart < 64 || size.QuadPart > (1LL << 40)) {
            *error = "the PDB has an invalid size";
            return false;
        }
        size_ = static_cast<uint64_t>(size.QuadPart);

        mapping_ = CreateFileMappingW(file_, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!mapping_) {
            *error = "cannot map the PDB";
            return false;
        }
        base_ = static_cast<const uint8_t*>(MapViewOfFile(mapping_, FILE_MAP_READ, 0, 0, 0));
        if (!base_) {
            *error = "cannot map the PDB";
            return false;
        }

        // MSF 7.0 superblock: 32-byte magic, then block size, free block map, block count, directory bytes,
        // reserved, and the block map block.
        static constexpr char kMagic[32] = {'M', 'i', 'c', 'r', 'o', 's', 'o', 'f', 't', ' ', 'C', '/', 'C', '+',
                                            '+', ' ', 'M', 'S', 'F', ' ', '7', '.', '0', '0', '\r', '\n', '\x1a',
                                            'D', 'S', '\0', '\0', '\0'};
        Reader sb(base_, 64);
        uint32_t blockSize = 0, freeBlockMap = 0, numBlocks = 0, directoryBytes = 0, unknown = 0, blockMap = 0;
        if (memcmp(base_, kMagic, sizeof(kMagic)) != 0 || !sb.Skip(32) || !sb.Get(&blockSize) ||
            !sb.Get(&freeBlockMap) || !sb.Get(&numBlocks) || !sb.Get(&directoryBytes) || !sb.Get(&unknown) ||
            !sb.Get(&blockMap)) {
            *error = "not a PDB 7.0 file";
            return false;
        }
        (void)freeBlockMap;
        (void)unknown;

        switch (blockSize) {
        case 512:
        case 1024:
        case 2048:
        case 4096:
        case 8192:
        case 16384:
        case 32768:
            break;
        default:
            *error = "the PDB has an invalid block size";
            return false;
        }
        blockSize_ = blockSize;
        if (numBlocks == 0 || static_cast<uint64_t>(numBlocks) * blockSize > size_ ||
            directoryBytes == 0 || directoryBytes > size_ || blockMap >= numBlocks) {
            *error = "the PDB header is corrupt";
            return false;
        }

        uint32_t directoryBlocks = (directoryBytes + blockSize - 1) / blockSize;
        uint64_t mapOffset = static_cast<uint64_t>(blockMap) * blockSize;
        if (mapOffset + static_cast<uint64_t>(directoryBlocks) * 4 > size_) {
            *error = "the PDB block map is corrupt";
            return false;
        }
        Reader map(base_ + mapOffset, static_cast<size_t>(directoryBlocks * 4));
        std::vector<uint32_t> blocks(directoryBlocks);
        for (uint32_t& b : blocks) {
            if (!map.Get(&b) || b >= numBlocks) {
                *error = "the PDB block map is corrupt";
                return false;
            }
        }

        std::vector<uint8_t> directory(directoryBlocks * blockSize);
        for (uint32_t i = 0; i < directoryBlocks; ++i) {
            memcpy(directory.data() + static_cast<size_t>(i) * blockSize, base_ + static_cast<size_t>(blocks[i]) * blockSize,
                   blockSize);
        }
        directory.resize(directoryBytes);

        Reader dir(directory.data(), directory.size());
        uint32_t streamCount = 0;
        if (!dir.Get(&streamCount) || streamCount == 0 || streamCount > (1u << 20)) {
            *error = "the PDB directory is corrupt";
            return false;
        }
        std::vector<uint32_t> sizes(streamCount);
        for (uint32_t& s : sizes) {
            if (!dir.Get(&s)) {
                *error = "the PDB directory is truncated";
                return false;
            }
        }
        streams_.resize(streamCount);
        for (uint32_t i = 0; i < streamCount; ++i) {
            // The directory stores the block list of each stream with no count: the count is derived from the
            // stream's size (a stream of size 0 has no blocks).
            uint32_t count = (sizes[i] + blockSize - 1) / blockSize;
            streams_[i].size = sizes[i];
            streams_[i].blocks.resize(count);
            for (uint32_t& b : streams_[i].blocks) {
                if (!dir.Get(&b) || b >= numBlocks) {
                    *error = "the PDB stream map is corrupt";
                    return false;
                }
            }
        }
        return true;
    }

    size_t StreamCount() const { return streams_.size(); }

    bool Stream(uint32_t index, View* out, std::string* error) const
    {
        out->data = nullptr;
        out->size = 0;
        out->owned.clear();
        if (index >= streams_.size()) {
            *error = "the PDB stream index is invalid";
            return false;
        }
        const StreamInfo& s = streams_[index];
        if (s.size == 0) {
            return true;
        }
        if (s.blocks.empty()) {
            *error = "a PDB stream has no blocks";
            return false;
        }

        bool contiguous = true;
        for (size_t i = 1; i < s.blocks.size(); ++i) {
            if (s.blocks[i] != s.blocks[i - 1] + 1) {
                contiguous = false;
                break;
            }
        }
        if (contiguous && static_cast<uint64_t>(s.blocks[0]) * blockSize_ + s.size <= size_) {
            out->data = base_ + static_cast<size_t>(s.blocks[0]) * blockSize_;
            out->size = s.size;
            return true;
        }

        out->owned.resize(s.size);
        size_t left = s.size;
        uint8_t* dest = out->owned.data();
        for (uint32_t block : s.blocks) {
            if (left == 0) {
                break;
            }
            size_t n = std::min<size_t>(blockSize_, left);
            if (static_cast<uint64_t>(block) * blockSize_ + n > size_) {
                *error = "a PDB stream points outside the file";
                return false;
            }
            memcpy(dest, base_ + static_cast<size_t>(block) * blockSize_, n);
            dest += n;
            left -= n;
        }
        if (left != 0) {
            *error = "a PDB stream is truncated";
            return false;
        }
        out->data = out->owned.data();
        out->size = out->owned.size();
        return true;
    }

  private:
    struct StreamInfo {
        uint32_t size = 0;
        std::vector<uint32_t> blocks;
    };

    void Close()
    {
        if (base_) {
            UnmapViewOfFile(base_);
            base_ = nullptr;
        }
        if (mapping_) {
            CloseHandle(mapping_);
            mapping_ = nullptr;
        }
        if (file_ != INVALID_HANDLE_VALUE) {
            CloseHandle(file_);
            file_ = INVALID_HANDLE_VALUE;
        }
        streams_.clear();
        size_ = 0;
        blockSize_ = 0;
    }

    HANDLE file_ = INVALID_HANDLE_VALUE;
    HANDLE mapping_ = nullptr;
    const uint8_t* base_ = nullptr;
    uint64_t size_ = 0;
    uint32_t blockSize_ = 0;
    std::vector<StreamInfo> streams_;
};

// --- CodeView type records ---

constexpr uint16_t LF_MODIFIER = 0x1001;
constexpr uint16_t LF_POINTER = 0x1002;
constexpr uint16_t LF_MFUNCTION = 0x1009;
constexpr uint16_t LF_PROCEDURE = 0x1008;
constexpr uint16_t LF_ARGLIST = 0x1201;
constexpr uint16_t LF_FIELDLIST = 0x1203;
constexpr uint16_t LF_BITFIELD = 0x1205;
constexpr uint16_t LF_ARRAY = 0x1503;
constexpr uint16_t LF_CLASS = 0x1504;
constexpr uint16_t LF_STRUCTURE = 0x1505;
constexpr uint16_t LF_UNION = 0x1506;
constexpr uint16_t LF_ENUM = 0x1507;
constexpr uint16_t LF_INTERFACE = 0x1519;
constexpr uint16_t LF_BCLASS = 0x1400;
constexpr uint16_t LF_VBCLASS = 0x1401;
constexpr uint16_t LF_IVBCLASS = 0x1402;
constexpr uint16_t LF_VFUNCTAB = 0x1409;
constexpr uint16_t LF_VFUNCOFF = 0x140c;
constexpr uint16_t LF_INDEX = 0x1404;
constexpr uint16_t LF_BINTERFACE = 0x1415;
constexpr uint16_t LF_MEMBER = 0x150d;
constexpr uint16_t LF_STMEMBER = 0x150e;
constexpr uint16_t LF_METHOD = 0x150f;
constexpr uint16_t LF_NESTTYPE = 0x1510;
constexpr uint16_t LF_ONEMETHOD = 0x1511;
constexpr uint16_t LF_ENUMERATE = 0x1502;

// --- CodeView symbols ---

constexpr uint16_t S_LDATA32 = 0x110c;
constexpr uint16_t S_GDATA32 = 0x110d;
constexpr uint16_t S_FILESTATIC = 0x1153;
constexpr uint16_t S_PUB32 = 0x110e;
constexpr uint16_t S_LPROC32 = 0x110f;
constexpr uint16_t S_GPROC32 = 0x1110;
constexpr uint16_t S_THUNK32 = 0x1102;
constexpr uint16_t S_LPROC32_ID = 0x1146;
constexpr uint16_t S_GPROC32_ID = 0x1147;

struct TypeRecord {
    uint16_t kind = 0;
    uint32_t size = 0; // payload after kind
    const uint8_t* data = nullptr;
};

struct UdtInfo {
    uint32_t index = 0;
    uint16_t kind = 0;
    uint16_t property = 0;
    uint32_t fieldList = 0;
    uint64_t size = 0;
    std::string name;
    bool complete = false;
};

struct MemberInfo {
    symbolpack::MemberTag tag = symbolpack::Data;
    std::string name;
    uint32_t type = 0;
    int32_t offset = 0;
    uint64_t size = 0;
    bool bitfield = false;
    uint32_t bitPosition = 0;
    uint32_t bitLength = 0;
};

// Predefined type numbers below 0x1000: a value type in the low byte, and bits 8-10 select a pointer mode.
// 0x0000-0x00ff are the value types; 0x0100-0x067f are near/far/huge/32-bit/64-bit pointers to them.
uint32_t BasicTypeMode(uint32_t index)
{
    if (index >= 0x1000) {
        return 0;
    }
    uint32_t mode = index & 0x0700;
    return mode <= 0x0600 ? mode : 0;
}

bool IsSimplePointer(uint32_t index)
{
    return BasicTypeMode(index) != 0;
}

uint32_t SimplePointerSize(uint32_t index)
{
    switch (BasicTypeMode(index)) {
    case 0x0100: return 2; // 16-bit near
    case 0x0200: return 4; // 16:16 far
    case 0x0300: return 4; // huge
    case 0x0400: return 4; // 32-bit near
    case 0x0500: return 6; // 32:16 far
    case 0x0600: return 8; // 64-bit near
    default: return 0;
    }
}

std::string BasicTypeName(uint32_t index)
{
    if (IsSimplePointer(index)) {
        return BasicTypeName(index & 0x00ff) + "*";
    }
    switch (index) {
    case 0x0000: return "void"; // T_NOTYPE
    case 0x0001: return "int8_t"; // T_ABS (a value, not normally a member)
    case 0x0003: return "void"; // T_VOID
    case 0x0004: return "int64_t"; // T_CURRENCY
    case 0x0008: return "int32_t"; // T_HRESULT
    case 0x0010: return "char"; // T_CHAR
    case 0x0011: return "int16_t"; // T_SHORT
    case 0x0012: return "long"; // T_LONG
    case 0x0013: return "int64_t"; // T_QUAD
    case 0x0020: return "uint8_t"; // T_UCHAR
    case 0x0021: return "uint16_t"; // T_USHORT
    case 0x0022: return "unsigned long"; // T_ULONG
    case 0x0023: return "uint64_t"; // T_UQUAD
    case 0x0030: return "bool"; // T_BOOL08
    case 0x0031: return "bool16"; // T_BOOL16
    case 0x0032: return "bool32"; // T_BOOL32
    case 0x0033: return "bool64"; // T_BOOL64
    case 0x0040: return "float"; // T_REAL32
    case 0x0041: return "double"; // T_REAL64
    case 0x0042: return "long double"; // T_REAL80
    case 0x0043: return "__float128"; // T_REAL128
    case 0x0044: return "float48"; // T_REAL48
    case 0x0050: return "float _Complex"; // T_CPLX32
    case 0x0051: return "double _Complex"; // T_CPLX64
    case 0x0052: return "long double _Complex"; // T_CPLX80
    case 0x0053: return "__float128 _Complex"; // T_CPLX128
    case 0x0070: return "char"; // T_RCHAR
    case 0x0071: return "wchar_t"; // T_WCHAR
    case 0x0072: return "int16_t"; // T_INT2
    case 0x0073: return "uint16_t"; // T_UINT2
    case 0x0074: return "int32_t"; // T_INT4
    case 0x0075: return "uint32_t"; // T_UINT4
    case 0x0076: return "int64_t"; // T_INT8
    case 0x0077: return "uint64_t"; // T_UINT8
    case 0x007a: return "char16_t"; // T_CHAR16
    case 0x007b: return "char32_t"; // T_CHAR32
    case 0x007c: return "char"; // T_CHAR8
    default: return "<" + std::to_string(index) + " basic type>";
    }
}

uint64_t BasicTypeSize(uint32_t index)
{
    if (IsSimplePointer(index)) {
        return SimplePointerSize(index);
    }
    switch (index) {
    case 0x0000:
    case 0x0003: return 0; // notype, void
    case 0x0004: return 8; // currency
    case 0x0010:
    case 0x0020:
    case 0x0030:
    case 0x0070:
    case 0x007c: return 1;
    case 0x0011:
    case 0x0021:
    case 0x0031:
    case 0x0071:
    case 0x0072:
    case 0x0073:
    case 0x007a: return 2;
    case 0x0008:
    case 0x0012:
    case 0x0022:
    case 0x0032:
    case 0x0040:
    case 0x0074:
    case 0x0075:
    case 0x007b: return 4;
    case 0x0001:
    case 0x0013:
    case 0x0023:
    case 0x0033:
    case 0x0041:
    case 0x0044:
    case 0x0076:
    case 0x0077: return 8;
    case 0x0042: return 10;
    case 0x0043: return 16;
    case 0x0050: return 8;
    case 0x0051: return 16;
    case 0x0052: return 20;
    case 0x0053: return 32;
    default: return 0;
    }
}

// The plain (UNDNAME_NAME_ONLY) form of an MSVC decorated name. Enough for static/public symbols: functions, data,
// constructors, destructors and the common operators. If it cannot parse the name it returns the input unchanged,
// which callers treat as "not a decorated form" (the exact decorated form still resolves).
std::string UndecorateName(const char* decorated)
{
    if (!decorated || decorated[0] != '?') {
        return decorated ? decorated : "";
    }

    std::vector<std::string> parts;
    const char* p = decorated + 1;
    if (*p == '?') {
        // ??<code><class parts>@@... for constructors, destructors, operators and compiler-generated symbols.
        const char* q = decorated + 2;
        char code = *q;
        if (code == '_' && q[1]) {
            code = q[1];
            q += 2;
        } else {
            ++q;
        }
        p = q;
        while (*p) {
            if (*p == '@' && p[1] == '@') {
                break;
            }
            const char* start = p;
            while (*p && *p != '@') {
                ++p;
            }
            parts.emplace_back(start, static_cast<size_t>(p - start));
            if (*p == '@' && p[1] == '@') {
                break;
            }
            if (*p == '@') {
                ++p;
            }
        }
        if (parts.empty()) {
            return decorated;
        }

        std::string qualified;
        for (size_t i = parts.size(); i-- > 0;) {
            qualified += (qualified.empty() ? "" : "::") + parts[i];
        }
        const std::string& simple = parts.front();
        switch (code) {
        case '0': return qualified + "::" + simple; // constructor
        case '1': return qualified + "::~" + simple; // destructor
        case '2': return qualified + "::operator new";
        case '3': return qualified + "::operator delete";
        case '4': return qualified + "::operator=";
        case '7': return qualified + "::`vftable'";
        case '8': return qualified + "::operator==";
        case '9': return qualified + "::operator!=";
        case 'A': return qualified + "::operator[]";
        case 'C': return qualified + "::operator->";
        case 'D': return qualified + "::operator*";
        case 'E': return qualified + "::operator++";
        case 'F': return qualified + "::operator--";
        case 'G': return qualified + "::operator-";
        case 'H': return qualified + "::operator+";
        default: return decorated;
        }
    }

    while (*p) {
        if (*p == '@' && p[1] == '@') {
            break;
        }
        const char* start = p;
        while (*p && *p != '@') {
            ++p;
        }
        parts.emplace_back(start, static_cast<size_t>(p - start));
        if (*p == '@' && p[1] == '@') {
            break;
        }
        if (*p == '@') {
            ++p;
        }
    }
    if (parts.empty()) {
        return decorated;
    }

    std::string out;
    for (size_t i = parts.size(); i-- > 1;) {
        out += (out.empty() ? "" : "::") + parts[i];
    }
    if (!out.empty()) {
        out += "::";
    }
    out += parts.front();
    return out;
}

// --- the PDB reader ---

class PdbReader {
  public:
    bool Read(const std::wstring& path, const void* imageBase, symbolpack::Pack* pack, std::string* error);

  private:
    bool ParseInfo(std::string* error);
    bool ParseDbi(std::string* error);
    bool ParseTpi(std::string* error);
    bool ParseUdt(const TypeRecord& rec, UdtInfo* info) const;
    bool ParseFields(uint32_t fieldList, std::vector<MemberInfo>* out, std::set<uint32_t>* visiting, int depth) const;
    bool ParseEnumerators(uint32_t fieldList, std::vector<std::pair<std::string, int64_t>>* out,
                          std::set<uint32_t>* visiting, int depth) const;
    bool ParseSymbols(const uint8_t* data, size_t size, std::string* error);
    bool ParseSymbolRecord(uint16_t kind, const uint8_t* payload, size_t size);
    bool BuildPack(symbolpack::Pack* pack, std::string* error);

    const TypeRecord* Record(uint32_t index) const
    {
        if (index < typeBegin_ || index >= typeEnd_) {
            return nullptr;
        }
        size_t i = index - typeBegin_;
        return i < records_.size() ? &records_[i] : nullptr;
    }

    uint64_t TypeSize(uint32_t index, int depth = 0) const;
    std::string TypeName(uint32_t index, int depth = 0) const;
    const std::vector<MemberInfo>& Fields(uint32_t index);
    uint32_t ResolveUdt(uint32_t index) const;
    int PointerSize(uint32_t index, int depth) const;
    int LayoutMismatch(uint32_t index);
    int32_t AddType(uint32_t index, symbolpack::Pack* pack, symbolpack::StringTable* str,
                    std::unordered_map<uint32_t, int32_t>* added, int depth);

    bool Rva(uint16_t segment, uint32_t offset, uint32_t* rva) const;
    void AddSymbol(symbolpack::Pack* pack, symbolpack::StringTable* str, symbolpack::Kind kind, const char* name,
                   uint32_t rva, uint32_t size);
    void AddPublic(symbolpack::Pack* pack, symbolpack::StringTable* str, const char* name, uint32_t rva);

    MsfFile msf_;
    MsfFile::View tpiView_;
    GUID guid_ = {};
    uint32_t age_ = 0;
    uint32_t timeDateStamp_ = 0;
    uint32_t sizeOfImage_ = 0;

    uint32_t typeBegin_ = 0;
    uint32_t typeEnd_ = 0;
    std::vector<TypeRecord> records_;
    std::unordered_map<uint32_t, UdtInfo> udts_;
    std::map<std::string, std::vector<uint32_t>> udtCopies_;
    std::unordered_map<std::string, uint32_t> preferredByName_; // a forward declaration's complete definition
    mutable std::unordered_map<uint32_t, uint64_t> typeSizes_;
    mutable std::unordered_map<uint32_t, std::vector<MemberInfo>> fieldCache_;

    struct Module {
        uint16_t stream = 0;
        uint32_t symbolBytes = 0;
    };
    std::vector<Module> modules_;
    uint16_t globalSymbolStream_ = 0xffff;

    struct Section {
        uint32_t rva = 0;
        uint32_t size = 0;
    };
    std::vector<Section> sections_;

    std::set<std::tuple<uint32_t, uint32_t, uint8_t>> seenSymbols_;
    std::set<std::pair<std::string, uint32_t>> seenDecorated_;

    // Set while BuildPack parses symbols; the symbol records are recorded straight into the pack.
    symbolpack::Pack* pack_ = nullptr;
    symbolpack::StringTable* str_ = nullptr;
};

bool PdbReader::ParseInfo(std::string* error)
{
    MsfFile::View view;
    if (!msf_.Stream(kStreamPdb, &view, error) || view.size < 28 || msf_.StreamCount() <= kStreamDbi ||
        msf_.StreamCount() <= kStreamTpi) {
        *error = "the PDB info stream is missing";
        return false;
    }
    Reader r(view.data, view.size);
    uint32_t version = 0, signature = 0, age = 0;
    GUID guid = {};
    if (!r.Get(&version) || !r.Get(&signature) || !r.Get(&age) || !r.Get(&guid)) {
        *error = "the PDB info stream is truncated";
        return false;
    }
    (void)signature;
    if (version < kPdbVersionVc70) {
        *error = "the PDB is older than PDB 7.0";
        return false;
    }
    if (age != age_ || memcmp(&guid, &guid_, sizeof(GUID)) != 0) {
        *error = "the PDB describes another build";
        return false;
    }
    return true;
}

bool PdbReader::ParseDbi(std::string* error)
{
    MsfFile::View view;
    if (!msf_.Stream(kStreamDbi, &view, error) || view.size < 64) {
        *error = "the PDB DBI stream is missing";
        return false;
    }
    Reader r(view.data, view.size);
    int32_t signature = 0;
    uint32_t version = 0, age = 0;
    uint16_t globalStream = 0, build = 0, publicStream = 0, pdbDllVersion = 0, symRecordStream = 0, pdbDllRbld = 0;
    int32_t modiSize = 0, secContrSize = 0, secMapSize = 0, fileInfoSize = 0, typeServerSize = 0;
    uint32_t mfcTypeServer = 0;
    int32_t optionalDbgSize = 0, ecSize = 0;
    uint16_t flags = 0, machine = 0;
    uint32_t reserved = 0;
    if (!r.Get(&signature) || !r.Get(&version) || !r.Get(&age) || !r.Get(&globalStream) || !r.Get(&build) ||
        !r.Get(&publicStream) || !r.Get(&pdbDllVersion) || !r.Get(&symRecordStream) || !r.Get(&pdbDllRbld) ||
        !r.Get(&modiSize) || !r.Get(&secContrSize) || !r.Get(&secMapSize) || !r.Get(&fileInfoSize) ||
        !r.Get(&typeServerSize) || !r.Get(&mfcTypeServer) || !r.Get(&optionalDbgSize) || !r.Get(&ecSize) ||
        !r.Get(&flags) || !r.Get(&machine) || !r.Get(&reserved)) {
        *error = "the PDB DBI header is truncated";
        return false;
    }
    (void)build;
    (void)publicStream;
    (void)pdbDllVersion;
    (void)globalStream;
    (void)pdbDllRbld;
    (void)mfcTypeServer;
    (void)flags;
    (void)machine;
    (void)reserved;
    if (signature != -1 || version < kDbiVersionV70 || age != age_) {
        *error = "the PDB DBI stream is unsupported";
        return false;
    }
    uint64_t total = 64ull + static_cast<uint64_t>(std::max(0, modiSize)) + std::max(0, secContrSize) +
                     std::max(0, secMapSize) + std::max(0, fileInfoSize) + std::max(0, typeServerSize) +
                     std::max(0, optionalDbgSize) + std::max(0, ecSize);
    if (total != view.size || modiSize < 0) {
        *error = "the PDB DBI stream is corrupt";
        return false;
    }

    // The module substream is first. Each record is a 64-byte header, then module and object file names, padded to 4.
    size_t offset = 64;
    size_t end = offset + static_cast<size_t>(modiSize);
    while (offset < end) {
        if (end - offset < 64) {
            *error = "the PDB module list is truncated";
            return false;
        }
        Reader m(view.data + offset, end - offset);
        uint32_t mod = 0;
        int32_t sectionOffset = 0, sectionSize = 0;
        uint32_t characteristics = 0;
        uint16_t section = 0, moduleIndex = 0, moduleFlags = 0, moduleStream = 0, numFiles = 0;
        uint32_t dataCrc = 0, relocCrc = 0, symbolBytes = 0, c11Bytes = 0, c13Bytes = 0, fileNameOffs = 0;
        uint32_t sourceName = 0, pdbPath = 0;
        if (!m.Get(&mod) || !m.Get(&section) || !m.Skip(2) || !m.Get(&sectionOffset) || !m.Get(&sectionSize) ||
            !m.Get(&characteristics) || !m.Get(&moduleIndex) || !m.Skip(2) || !m.Get(&dataCrc) || !m.Get(&relocCrc) ||
            !m.Get(&moduleFlags) || !m.Get(&moduleStream) || !m.Get(&symbolBytes) || !m.Get(&c11Bytes) ||
            !m.Get(&c13Bytes) || !m.Get(&numFiles) || !m.Skip(2) || !m.Get(&fileNameOffs) || !m.Get(&sourceName) ||
            !m.Get(&pdbPath)) {
            *error = "the PDB module list is corrupt";
            return false;
        }
        (void)mod;
        (void)sectionOffset;
        (void)sectionSize;
        (void)characteristics;
        (void)moduleIndex;
        (void)dataCrc;
        (void)relocCrc;
        (void)fileNameOffs;
        (void)sourceName;
        (void)pdbPath;
        std::string moduleName, objectName;
        if (!m.CString(&moduleName) || !m.CString(&objectName)) {
            *error = "the PDB module list is corrupt";
            return false;
        }
        size_t used = static_cast<size_t>(m.Ptr() - (view.data + offset));
        offset += (used + 3) & ~size_t(3);
        if (offset > end) {
            *error = "the PDB module list is corrupt";
            return false;
        }
        if (moduleStream < msf_.StreamCount()) {
            modules_.push_back({moduleStream, symbolBytes});
        }
        (void)moduleFlags;
        (void)c11Bytes;
        (void)c13Bytes;
        (void)numFiles;
    }
    // Public symbols (S_PUB32) live in the symbol record stream, not in the global hash (GSI) stream.
    globalSymbolStream_ = symRecordStream;
    return true;
}

bool PdbReader::ParseTpi(std::string* error)
{
    if (!msf_.Stream(kStreamTpi, &tpiView_, error) || tpiView_.size < 56) {
        *error = "the PDB TPI stream is missing";
        return false;
    }
    Reader header(tpiView_.data, tpiView_.size);
    uint32_t version = 0, headerSize = 0, begin = 0, end = 0, recordBytes = 0;
    uint16_t hashStream = 0, hashAux = 0;
    uint32_t hashKeySize = 0, hashBuckets = 0;
    int32_t hashValueOffset = 0, indexOffset = 0, hashAdjOffset = 0;
    uint32_t hashValueLength = 0, indexLength = 0, hashAdjLength = 0;
    if (!header.Get(&version) || !header.Get(&headerSize) || !header.Get(&begin) || !header.Get(&end) ||
        !header.Get(&recordBytes) || !header.Get(&hashStream) || !header.Get(&hashAux) || !header.Get(&hashKeySize) ||
        !header.Get(&hashBuckets) || !header.Get(&hashValueOffset) || !header.Get(&hashValueLength) ||
        !header.Get(&indexOffset) || !header.Get(&indexLength) || !header.Get(&hashAdjOffset) ||
        !header.Get(&hashAdjLength)) {
        *error = "the PDB TPI header is truncated";
        return false;
    }
    (void)hashStream;
    (void)hashAux;
    (void)hashKeySize;
    (void)hashBuckets;
    (void)hashValueOffset;
    (void)hashValueLength;
    (void)indexOffset;
    (void)indexLength;
    (void)hashAdjOffset;
    (void)hashAdjLength;
    if (version != kTpiVersionV80 || headerSize < 56 || headerSize > tpiView_.size || begin < 0x1000 || end <= begin ||
        recordBytes > tpiView_.size - headerSize) {
        *error = "the PDB TPI stream is unsupported";
        return false;
    }

    typeBegin_ = begin;
    typeEnd_ = end;
    records_.clear();
    records_.reserve(end - begin);
    const uint8_t* p = tpiView_.data + headerSize;
    const uint8_t* last = p + recordBytes;
    while (p < last) {
        if (static_cast<size_t>(last - p) < 4) {
            *error = "a PDB type record is truncated";
            return false;
        }
        uint16_t len = 0, kind = 0;
        memcpy(&len, p, 2);
        memcpy(&kind, p + 2, 2);
        if (len < 2 || static_cast<size_t>(last - p) < static_cast<size_t>(len) + 2) {
            *error = "a PDB type record is truncated";
            return false;
        }
        records_.push_back({kind, static_cast<uint32_t>(len - 2), p + 4});
        p += static_cast<size_t>(len) + 2;
    }
    if (p != last || records_.size() != static_cast<size_t>(end - begin)) {
        *error = "the PDB TPI record count is wrong";
        return false;
    }

    for (const TypeRecord& rec : records_) {
        if (rec.kind != LF_CLASS && rec.kind != LF_STRUCTURE && rec.kind != LF_UNION && rec.kind != LF_INTERFACE &&
            rec.kind != LF_ENUM) {
            continue;
        }
        UdtInfo info;
        if (!ParseUdt(rec, &info)) {
            continue; // a type we do not need, or a damaged optional record
        }
        uint32_t index = static_cast<uint32_t>(typeBegin_ + (&rec - records_.data()));
        info.index = index;
        udts_[index] = info;
        if (info.complete) {
            udtCopies_[info.name].push_back(index);
        }
    }

    // A member's type may be a forward declaration (size 0) while the definition lives in another record, often in
    // another module. DbgHelp merges the two; map each name to its complete copy, the larger one when a 32-bit copy
    // exists too.
    for (const auto& [name, copies] : udtCopies_) {
        uint32_t best = copies.front();
        uint64_t bestSize = udts_[best].size;
        for (uint32_t copy : copies) {
            if (udts_[copy].size > bestSize) {
                best = copy;
                bestSize = udts_[copy].size;
            }
        }
        preferredByName_[name] = best;
    }
    return true;
}

bool PdbReader::ParseUdt(const TypeRecord& rec, UdtInfo* info) const
{
    Reader r(rec.data, rec.size);
    uint16_t count = 0, property = 0;
    if (!r.Get(&count) || !r.Get(&property)) {
        return false;
    }
    info->kind = rec.kind;
    info->property = property;
    info->complete = (property & 0x0080) == 0; // forward declaration

    if (rec.kind == LF_ENUM) {
        uint32_t underlying = 0, field = 0;
        if (!r.Get(&underlying) || !r.Get(&field)) {
            return false;
        }
        info->fieldList = field;
        if (!r.CString(&info->name)) {
            return false;
        }
        info->size = 4;
        return !info->name.empty();
    }

    uint32_t field = 0, derived = 0, vshape = 0;
    if (!r.Get(&field)) {
        return false;
    }
    if (rec.kind != LF_UNION) {
        if (!r.Get(&derived) || !r.Get(&vshape)) {
            return false;
        }
    }
    int64_t size = 0;
    if (!ReadNumeric(r, &size) || size < 0 || !r.CString(&info->name)) {
        return false;
    }
    (void)derived;
    (void)vshape;
    info->fieldList = field;
    info->size = static_cast<uint64_t>(size);
    if (info->size == 0) {
        info->complete = false;
    }
    return !info->name.empty();
}

// One field-list record; LF_INDEX continues the list in another record.
bool PdbReader::ParseFields(uint32_t fieldList, std::vector<MemberInfo>* out, std::set<uint32_t>* visiting,
                            int depth) const
{
    if (depth > 16 || fieldList == 0 || !visiting->insert(fieldList).second) {
        return true;
    }
    const TypeRecord* rec = Record(fieldList);
    if (!rec || rec->kind != LF_FIELDLIST) {
        visiting->erase(fieldList);
        return false;
    }

    Reader r(rec->data, rec->size);
    while (r.Remaining() >= 2) {
        const uint8_t* at = r.Ptr();
        if (*at >= 0xf0) { // LF_PAD
            size_t n = *at & 0x0f;
            if (!r.Skip(n ? n : 1)) {
                break;
            }
            continue;
        }

        uint16_t kind = 0;
        if (!r.Get(&kind)) {
            break;
        }
        if (kind == LF_MEMBER) {
            uint16_t attrs = 0;
            uint32_t type = 0;
            int64_t offset = 0;
            std::string name;
            if (!r.Get(&attrs) || !r.Get(&type) || !ReadNumeric(r, &offset) || !r.CString(&name)) {
                break;
            }
            (void)attrs;
            MemberInfo m;
            m.tag = symbolpack::Data;
            m.name = std::move(name);
            m.type = ResolveUdt(type);
            m.offset = static_cast<int32_t>(offset);
            const TypeRecord* typeRec = Record(type);
            if (typeRec && typeRec->kind == LF_BITFIELD) {
                Reader br(typeRec->data, typeRec->size);
                uint32_t underlying = 0;
                uint8_t bits = 0, position = 0;
                if (br.Get(&underlying) && br.Get(&bits) && br.Get(&position)) {
                    m.bitfield = true;
                    m.bitPosition = position;
                    m.bitLength = bits;
                    m.type = ResolveUdt(underlying);
                    m.size = TypeSize(underlying);
                }
            } else {
                m.size = TypeSize(type);
            }
            out->push_back(std::move(m));
        } else if (kind == LF_BCLASS || kind == LF_BINTERFACE) {
            uint16_t attrs = 0;
            uint32_t type = 0;
            int64_t offset = 0;
            if (!r.Get(&attrs) || !r.Get(&type) || !ReadNumeric(r, &offset)) {
                break;
            }
            (void)attrs;
            type = ResolveUdt(type);
            out->push_back({symbolpack::Base, "(base class)", type, static_cast<int32_t>(offset), TypeSize(type), false,
                            0, 0});
        } else if (kind == LF_VFUNCTAB) {
            uint16_t pad = 0;
            uint32_t type = 0;
            if (!r.Get(&pad) || !r.Get(&type)) {
                break;
            }
            (void)pad;
            (void)type;
            out->push_back({symbolpack::VTable, "(vtable pointer)", 0, 0, sizeof(void*), false, 0, 0});
        } else if (kind == LF_INDEX) {
            uint16_t pad = 0;
            uint32_t next = 0;
            if (!r.Get(&pad) || !r.Get(&next)) {
                break;
            }
            (void)pad;
            if (!ParseFields(next, out, visiting, depth + 1)) {
                break;
            }
        } else if (kind == LF_STMEMBER) {
            uint16_t attrs = 0;
            uint32_t type = 0;
            std::string name;
            if (!r.Get(&attrs) || !r.Get(&type) || !r.CString(&name)) {
                break;
            }
            (void)attrs;
            (void)type;
        } else if (kind == LF_NESTTYPE) {
            uint16_t pad = 0;
            uint32_t type = 0;
            std::string name;
            if (!r.Get(&pad) || !r.Get(&type) || !r.CString(&name)) {
                break;
            }
            (void)pad;
            (void)type;
        } else if (kind == LF_METHOD) {
            uint16_t count = 0;
            uint32_t list = 0;
            std::string name;
            if (!r.Get(&count) || !r.Get(&list) || !r.CString(&name)) {
                break;
            }
            (void)count;
            (void)list;
        } else if (kind == LF_ONEMETHOD) {
            // Methods can precede data members (MSVC emits nested types and methods first); skip them exactly.
            uint16_t attrs = 0;
            uint32_t index = 0;
            if (!r.Get(&attrs) || !r.Get(&index)) {
                break;
            }
            uint32_t mprop = (attrs >> 2) & 7;
            if (mprop == 4 || mprop == 6) { // (pure) introducing virtual: a vtable offset follows
                uint32_t vbaseoff = 0;
                if (!r.Get(&vbaseoff)) {
                    break;
                }
            }
            std::string name;
            if (!r.CString(&name)) {
                break;
            }
        } else if (kind == LF_VFUNCOFF) {
            uint16_t pad = 0;
            uint32_t offset = 0;
            if (!r.Get(&pad) || !r.Get(&offset)) {
                break;
            }
        } else if (kind == LF_VBCLASS || kind == LF_IVBCLASS) {
            // Virtual bases are located through the vbtable; their layout is not a plain offset. Skip the record.
            uint16_t attrs = 0;
            uint32_t type = 0, vbptr = 0;
            int64_t vbpoff = 0, vboff = 0;
            if (!r.Get(&attrs) || !r.Get(&type) || !r.Get(&vbptr) || !ReadNumeric(r, &vbpoff) ||
                !ReadNumeric(r, &vboff)) {
                break;
            }
            (void)attrs;
            (void)type;
            (void)vbptr;
            (void)vbpoff;
            (void)vboff;
        } else {
            break;
        }
    }
    visiting->erase(fieldList);
    return true;
}

bool PdbReader::ParseEnumerators(uint32_t fieldList, std::vector<std::pair<std::string, int64_t>>* out,
                                 std::set<uint32_t>* visiting, int depth) const
{
    if (depth > 16 || fieldList == 0 || !visiting->insert(fieldList).second) {
        return true;
    }
    const TypeRecord* rec = Record(fieldList);
    if (!rec || rec->kind != LF_FIELDLIST) {
        visiting->erase(fieldList);
        return false;
    }
    Reader r(rec->data, rec->size);
    while (r.Remaining() >= 2) {
        const uint8_t* at = r.Ptr();
        if (*at >= 0xf0) {
            size_t n = *at & 0x0f;
            if (!r.Skip(n ? n : 1)) {
                break;
            }
            continue;
        }
        uint16_t kind = 0;
        if (!r.Get(&kind)) {
            break;
        }
        if (kind == LF_ENUMERATE) {
            uint16_t attrs = 0;
            int64_t value = 0;
            std::string name;
            if (!r.Get(&attrs) || !ReadNumeric(r, &value) || !r.CString(&name)) {
                break;
            }
            (void)attrs;
            out->push_back({std::move(name), value});
        } else if (kind == LF_INDEX) {
            uint16_t pad = 0;
            uint32_t next = 0;
            if (!r.Get(&pad) || !r.Get(&next)) {
                break;
            }
            (void)pad;
            if (!ParseEnumerators(next, out, visiting, depth + 1)) {
                break;
            }
        } else {
            break;
        }
    }
    visiting->erase(fieldList);
    return true;
}

uint32_t PdbReader::ResolveUdt(uint32_t index) const
{
    auto it = udts_.find(index);
    if (it == udts_.end() || it->second.complete) {
        return index;
    }
    auto preferred = preferredByName_.find(it->second.name);
    return preferred != preferredByName_.end() ? preferred->second : index;
}

uint64_t PdbReader::TypeSize(uint32_t index, int depth) const
{
    if (index < 0x1000) {
        return BasicTypeSize(index);
    }
    index = ResolveUdt(index);
    if (depth > 16) {
        return 0;
    }
    auto cached = typeSizes_.find(index);
    if (cached != typeSizes_.end()) {
        return cached->second;
    }
    uint64_t result = 0;
    const TypeRecord* rec = Record(index);
    if (rec) {
        switch (rec->kind) {
        case LF_MODIFIER: {
            Reader r(rec->data, rec->size);
            uint32_t underlying = 0;
            if (r.Get(&underlying)) {
                result = TypeSize(underlying, depth + 1);
            }
            break;
        }
        case LF_POINTER: {
            Reader r(rec->data, rec->size);
            uint32_t referent = 0, attrs = 0;
            if (r.Get(&referent) && r.Get(&attrs)) {
                (void)referent;
                result = (attrs >> 13) & 0x3f;
                if (result == 0) {
                    result = 8;
                }
            }
            break;
        }
        case LF_ARRAY: {
            Reader r(rec->data, rec->size);
            uint32_t element = 0, indexType = 0;
            int64_t size = 0;
            if (r.Get(&element) && r.Get(&indexType) && ReadNumeric(r, &size) && size >= 0) {
                (void)element;
                (void)indexType;
                result = static_cast<uint64_t>(size);
            }
            break;
        }
        case LF_BITFIELD: {
            Reader r(rec->data, rec->size);
            uint32_t underlying = 0;
            uint8_t bits = 0, position = 0;
            if (r.Get(&underlying) && r.Get(&bits) && r.Get(&position)) {
                (void)bits;
                (void)position;
                result = TypeSize(underlying, depth + 1);
            }
            break;
        }
        case LF_CLASS:
        case LF_STRUCTURE:
        case LF_UNION:
        case LF_INTERFACE: {
            auto it = udts_.find(index);
            if (it != udts_.end()) {
                result = it->second.size;
            }
            break;
        }
        case LF_ENUM: {
            Reader r(rec->data, rec->size);
            uint16_t count = 0, property = 0;
            uint32_t underlying = 0;
            if (r.Get(&count) && r.Get(&property) && r.Get(&underlying)) {
                result = TypeSize(underlying, depth + 1);
                if (result == 0) {
                    result = 4;
                }
            }
            break;
        }
        default:
            break;
        }
    }
    typeSizes_[index] = result;
    return result;
}

std::string PdbReader::TypeName(uint32_t index, int depth) const
{
    if (index < 0x1000) {
        return BasicTypeName(index);
    }
    index = ResolveUdt(index);
    if (depth > 8) {
        return "?";
    }
    const TypeRecord* rec = Record(index);
    if (!rec) {
        auto it = udts_.find(index);
        return it != udts_.end() ? it->second.name : "?";
    }
    switch (rec->kind) {
    case LF_MODIFIER: {
        Reader r(rec->data, rec->size);
        uint32_t underlying = 0;
        uint16_t modifiers = 0;
        if (r.Get(&underlying) && r.Get(&modifiers)) {
            return TypeName(underlying, depth + 1);
        }
        return "?";
    }
    case LF_POINTER: {
        Reader r(rec->data, rec->size);
        uint32_t referent = 0, attrs = 0;
        if (r.Get(&referent) && r.Get(&attrs)) {
            uint32_t mode = (attrs >> 5) & 7;
            return TypeName(referent, depth + 1) + (mode == 1 ? "&" : "*");
        }
        return rec ? "?" : "?";
    }
    case LF_ARRAY: {
        Reader r(rec->data, rec->size);
        uint32_t element = 0, indexType = 0;
        int64_t size = 0;
        if (r.Get(&element) && r.Get(&indexType) && ReadNumeric(r, &size)) {
            (void)indexType;
            uint64_t elementSize = TypeSize(element);
            uint64_t count = size >= 0 && elementSize ? static_cast<uint64_t>(size) / elementSize : 0;
            return TypeName(element, depth + 1) + "[" + std::to_string(count) + "]";
        }
        return "?";
    }
    case LF_BITFIELD: {
        Reader r(rec->data, rec->size);
        uint32_t underlying = 0;
        uint8_t bits = 0, position = 0;
        if (r.Get(&underlying) && r.Get(&bits) && r.Get(&position)) {
            (void)bits;
            (void)position;
            return TypeName(underlying, depth + 1);
        }
        return "?";
    }
    case LF_CLASS:
    case LF_STRUCTURE:
    case LF_UNION:
    case LF_INTERFACE:
    case LF_ENUM: {
        auto it = udts_.find(index);
        return it != udts_.end() ? it->second.name : "?";
    }
    case LF_PROCEDURE:
    case LF_MFUNCTION:
        return "function";
    default:
        return "?";
    }
}

const std::vector<MemberInfo>& PdbReader::Fields(uint32_t index)
{
    auto it = fieldCache_.find(index);
    if (it != fieldCache_.end()) {
        return it->second;
    }
    std::vector<MemberInfo> members;
    auto udt = udts_.find(index);
    if (udt != udts_.end() && udt->second.complete && udt->second.fieldList) {
        std::set<uint32_t> visiting;
        ParseFields(udt->second.fieldList, &members, &visiting, 0);
    }
    return fieldCache_.emplace(index, std::move(members)).first->second;
}

int PdbReader::PointerSize(uint32_t index, int depth) const
{
    if (depth > 16) {
        return 0;
    }
    auto it = udts_.find(index);
    if (it == udts_.end() || !it->second.complete) {
        return 0;
    }
    // own members first, then base classes (as Symbols.cpp does)
    std::vector<MemberInfo> members;
    {
        std::set<uint32_t> visiting;
        ParseFields(it->second.fieldList, &members, &visiting, 0);
    }
    for (const MemberInfo& m : members) {
        if (m.tag != symbolpack::Data || m.bitfield) {
            continue;
        }
        uint32_t type = m.type;
        if (IsSimplePointer(type)) {
            uint32_t size = SimplePointerSize(type);
            if (size == 4 || size == 8) {
                return static_cast<int>(size);
            }
            continue;
        }
        const TypeRecord* rec = Record(type);
        if (rec && rec->kind == LF_MODIFIER) {
            Reader r(rec->data, rec->size);
            uint32_t underlying = 0;
            if (r.Get(&underlying)) {
                type = underlying;
                rec = Record(type);
            }
        }
        if (!rec || rec->kind != LF_POINTER) {
            continue;
        }
        Reader r(rec->data, rec->size);
        uint32_t referent = 0, attrs = 0;
        if (r.Get(&referent) && r.Get(&attrs)) {
            (void)referent;
            uint32_t size = (attrs >> 13) & 0x3f;
            if (size == 4 || size == 8) {
                return static_cast<int>(size);
            }
        }
    }
    for (const MemberInfo& m : members) {
        if (m.tag == symbolpack::Base) {
            if (int size = PointerSize(m.type, depth + 1)) {
                return size;
            }
        }
    }
    return 0;
}

int PdbReader::LayoutMismatch(uint32_t index)
{
    if (PointerSize(index, 0) == 4) {
        return 1 << 20;
    }
    auto it = udts_.find(index);
    if (it == udts_.end()) {
        return 0;
    }
    const auto& members = Fields(index);

    std::vector<std::pair<uint64_t, uint64_t>> spans;
    for (const MemberInfo& m : members) {
        if (m.size == 0) {
            continue;
        }
        if (m.tag == symbolpack::Data && m.bitfield) {
            continue; // bitfields share storage
        }
        if (m.tag == symbolpack::Data || m.tag == symbolpack::Base) {
            spans.push_back({static_cast<uint64_t>(static_cast<uint32_t>(m.offset)), m.size});
        }
    }
    std::sort(spans.begin(), spans.end());

    int overlaps = 0;
    for (size_t i = 0; i + 1 < spans.size(); ++i) {
        if (spans[i + 1].first < spans[i].first + spans[i].second) {
            ++overlaps;
        }
    }
    if (!spans.empty()) {
        uint64_t end = spans.back().first + spans.back().second;
        if (end > it->second.size) {
            ++overlaps;
        }
    }
    return overlaps;
}

int32_t PdbReader::AddType(uint32_t index, symbolpack::Pack* pack, symbolpack::StringTable* str,
                           std::unordered_map<uint32_t, int32_t>* added, int depth)
{
    index = ResolveUdt(index);
    auto existing = added->find(index);
    if (existing != added->end()) {
        return existing->second;
    }
    if (depth > 16) {
        return -1;
    }
    auto udt = udts_.find(index);
    if (udt == udts_.end() || !udt->second.complete) {
        return -1;
    }

    int32_t packIndex = static_cast<int32_t>(pack->types.size());
    (*added)[index] = packIndex;
    pack->types.emplace_back();

    symbolpack::Type t{};
    t.name = (*str)(udt->second.name);
    t.size = udt->second.size;
    t.status = symbolpack::FromPdb;

    const auto& members = Fields(index);
    for (const MemberInfo& m : members) {
        symbolpack::Member pm{};
        pm.name = (*str)(m.name);
        pm.type = (*str)(m.tag == symbolpack::VTable ? "void*" : TypeName(m.type));
        pm.offset = m.offset;
        pm.size = m.size;
        pm.tag = m.tag;
        pm.bitfield = m.bitfield;
        pm.bitPosition = m.bitPosition;
        pm.bitLength = m.bitLength;
        pm.baseType = -1;
        if (m.tag == symbolpack::Base) {
            pm.baseType = AddType(m.type, pack, str, added, depth + 1);
        }
        t.members.push_back(pm);
    }
    pack->types[packIndex] = std::move(t);
    return packIndex;
}

bool PdbReader::Rva(uint16_t segment, uint32_t offset, uint32_t* rva) const
{
    uint64_t value = 0;
    if (segment == 0) {
        value = offset;
    } else if (segment <= sections_.size()) {
        value = static_cast<uint64_t>(sections_[segment - 1].rva) + offset;
    } else {
        return false;
    }
    if (value >= sizeOfImage_) {
        return false;
    }
    *rva = static_cast<uint32_t>(value);
    return true;
}

void PdbReader::AddSymbol(symbolpack::Pack* pack, symbolpack::StringTable* str, symbolpack::Kind kind,
                          const char* name, uint32_t rva, uint32_t size)
{
    std::string plain = UndecorateName(name);
    uint32_t nameId = (*str)(plain);
    uint8_t kindBits = static_cast<uint8_t>(kind);
    if (!seenSymbols_.insert(std::make_tuple(rva, nameId, kindBits)).second) {
        return;
    }
    pack->symbols.push_back({nameId, rva, size, kind, symbolpack::Exact});
}

void PdbReader::AddPublic(symbolpack::Pack* pack, symbolpack::StringTable* str, const char* name, uint32_t rva)
{
    std::string plain = UndecorateName(name);
    uint32_t nameId = (*str)(plain);
    uint32_t decoratedId = (*str)(name);
    if (seenDecorated_.insert({name, rva}).second) {
        pack->decorated.push_back({decoratedId, nameId, rva, symbolpack::Exact});
    }
    uint8_t kindBits = static_cast<uint8_t>(symbolpack::Public);
    if (seenSymbols_.insert(std::make_tuple(rva, nameId, kindBits)).second) {
        pack->symbols.push_back({nameId, rva, 0, symbolpack::Public, symbolpack::Exact});
    }
}

bool PdbReader::ParseSymbolRecord(uint16_t kind, const uint8_t* payload, size_t size)
{
    auto* pack = pack_;
    auto* str = str_;
    if (!pack || !str) {
        return false;
    }
    Reader r(payload, size);

    if (kind == S_GPROC32 || kind == S_LPROC32 || kind == S_GPROC32_ID || kind == S_LPROC32_ID) {
        uint32_t parent = 0, end = 0, next = 0, length = 0, debugStart = 0, debugEnd = 0, type = 0, offset = 0;
        uint16_t segment = 0;
        uint8_t flags = 0;
        if (!r.Get(&parent) || !r.Get(&end) || !r.Get(&next) || !r.Get(&length) || !r.Get(&debugStart) ||
            !r.Get(&debugEnd) || !r.Get(&type) || !r.Get(&offset) || !r.Get(&segment) || !r.Get(&flags)) {
            return false;
        }
        (void)parent;
        (void)end;
        (void)next;
        (void)debugStart;
        (void)debugEnd;
        (void)type;
        (void)flags;
        std::string name;
        if (!r.CString(&name)) {
            return false;
        }
        uint32_t rva = 0;
        if (!Rva(segment, offset, &rva)) {
            return false;
        }
        AddSymbol(pack, str, symbolpack::Function, name.c_str(), rva, length);
        return true;
    }

    if (kind == S_THUNK32) {
        uint32_t parent = 0, end = 0, next = 0, offset = 0;
        uint16_t segment = 0, length = 0;
        uint8_t thunkType = 0;
        if (!r.Get(&parent) || !r.Get(&end) || !r.Get(&next) || !r.Get(&offset) || !r.Get(&segment) ||
            !r.Get(&length) || !r.Get(&thunkType)) {
            return false;
        }
        (void)parent;
        (void)end;
        (void)next;
        if (thunkType != 0) {
            return true; // adjustor and vcall thunks carry extra fields we do not need
        }
        std::string name;
        if (!r.CString(&name)) {
            return false;
        }
        uint32_t rva = 0;
        if (!Rva(segment, offset, &rva)) {
            return false;
        }
        AddSymbol(pack, str, symbolpack::Function, name.c_str(), rva, length);
        return true;
    }

    if (kind == S_PUB32) {
        uint32_t flags = 0, offset = 0;
        uint16_t segment = 0;
        if (!r.Get(&flags) || !r.Get(&offset) || !r.Get(&segment)) {
            return false;
        }
        (void)flags;
        std::string name;
        if (!r.CString(&name)) {
            return false;
        }
        uint32_t rva = 0;
        if (!Rva(segment, offset, &rva)) {
            return false;
        }
        AddPublic(pack, str, name.c_str(), rva);
        return true;
    }

    // File-scope statics included, as live dbghelp's SymFromName resolves them on Windows (plugins rely on this,
    // e.g. Formations' preview renderer). Pack files from Symbols_WritePack still exclude them.
    if (kind == S_GDATA32 || kind == S_LDATA32 || kind == S_FILESTATIC) {
        uint32_t type = 0, offset = 0;
        uint16_t segment = 0;
        if (!r.Get(&type) || !r.Get(&offset) || !r.Get(&segment)) {
            return false;
        }
        (void)type;
        std::string name;
        if (!r.CString(&name)) {
            return false;
        }
        uint32_t rva = 0;
        if (!Rva(segment, offset, &rva)) {
            return false;
        }
        AddSymbol(pack, str, symbolpack::Global, name.c_str(), rva, 0);
        return true;
    }

    return true; // other records are not needed
}

bool PdbReader::ParseSymbols(const uint8_t* data, size_t size, std::string* error)
{
    size_t p = 0;
    while (p < size) {
        if (size - p < 4) {
            *error = "a PDB symbol record is truncated";
            return false;
        }
        uint16_t len = 0, kind = 0;
        memcpy(&len, data + p, 2);
        memcpy(&kind, data + p + 2, 2);
        if (len < 2 || static_cast<size_t>(len) + 2 > size - p) {
            *error = "a PDB symbol record is truncated";
            return false;
        }
        ParseSymbolRecord(kind, data + p + 4, static_cast<size_t>(len) - 2);
        p += static_cast<size_t>(len) + 2;
    }
    return true;
}

bool PdbReader::BuildPack(symbolpack::Pack* pack, std::string* error)
{
    pack_ = pack;
    symbolpack::StringTable str(*pack);
    str_ = &str;

    // Every complete UDT copy, recursively including base classes.
    std::unordered_map<uint32_t, int32_t> added;
    for (const auto& [name, copies] : udtCopies_) {
        for (uint32_t copy : copies) {
            AddType(copy, pack, &str, &added, 0);
        }

        int bestScore = 0;
        uint32_t chosen = 0;
        bool have = false;
        for (uint32_t copy : copies) {
            int score = LayoutMismatch(copy);
            if (!have || score < bestScore || (score == bestScore && copy < chosen)) {
                bestScore = score;
                chosen = copy;
                have = true;
            }
        }
        if (!have) {
            continue;
        }
        auto chosenIt = added.find(chosen);
        if (chosenIt == added.end() || chosenIt->second < 0) {
            continue;
        }
        symbolpack::TypeChoice choice{};
        choice.name = str(name);
        choice.chosen = static_cast<uint32_t>(chosenIt->second);
        choice.copies = static_cast<uint32_t>(copies.size());
        for (uint32_t copy : copies) {
            auto it = added.find(copy);
            if (copy != chosen && it != added.end() && it->second >= 0 && LayoutMismatch(copy) == bestScore) {
                choice.equals.push_back(static_cast<uint32_t>(it->second));
            }
        }
        pack->choices.push_back(std::move(choice));
    }

    // Enums, and the names the explorer lists.
    std::map<std::string, std::vector<std::pair<std::string, int64_t>>> enums;
    for (const auto& [index, udt] : udts_) {
        if (udt.kind != LF_ENUM || udt.name.empty()) {
            continue;
        }
        auto& values = enums[udt.name];
        if (values.empty() && udt.fieldList) {
            std::set<uint32_t> visiting;
            ParseEnumerators(udt.fieldList, &values, &visiting, 0);
        }
    }
    for (auto& [name, values] : enums) {
        pack->enumNames.push_back(str(name));
        symbolpack::Enum e{str(name), {}};
        for (auto& [valueName, value] : values) {
            e.values.push_back({str(valueName), value});
        }
        pack->enums.push_back(std::move(e));
    }

    // Symbols: module streams first, then the global stream (publics).
    for (const Module& module : modules_) {
        MsfFile::View view;
        std::string streamError;
        if (!msf_.Stream(module.stream, &view, &streamError)) {
            continue;
        }
        size_t count = std::min<size_t>(view.size, module.symbolBytes ? module.symbolBytes : view.size);
        // The module debug stream starts with CV_SIGNATURE_C13 (4), then the symbol records; SymBytes covers both.
        if (count < 4) {
            continue;
        }
        uint32_t signature = 0;
        memcpy(&signature, view.data, sizeof(signature));
        if (signature != 4) {
            continue;
        }
        if (!ParseSymbols(view.data + 4, count - 4, error)) {
            return false;
        }
    }
    if (globalSymbolStream_ < msf_.StreamCount()) {
        MsfFile::View view;
        std::string streamError;
        if (msf_.Stream(globalSymbolStream_, &view, &streamError)) {
            if (!ParseSymbols(view.data, view.size, error)) {
                return false;
            }
        }
    }

    // The first record for each plain name, as Symbols_WritePack walks its symbols: module functions and globals
    // precede the global publics parsed above. (Symbols_WritePack then asks SymFromName, whose choice among
    // overloads is undefined; plugins that care pass a decorated name.)
    std::set<uint32_t> picked;
    for (const auto& s : pack->symbols) {
        if (picked.insert(s.name).second) {
            pack->picks.push_back({s.name, s.rva});
        }
    }

    pack->guid = guid_;
    pack->age = age_;
    pack->timeDateStamp = timeDateStamp_;
    pack->sizeOfImage = sizeOfImage_;
    pack->source = "DoorKickers2.pdb " + symbolpack::IdentityString(guid_, age_);
    return true;
}

bool PdbReader::Read(const std::wstring& path, const void* imageBase, symbolpack::Pack* pack, std::string* error)
{
    *pack = symbolpack::Pack();
    if (!symbolpack::ImageIdentity(imageBase, &guid_, &age_, &timeDateStamp_, &sizeOfImage_)) {
        *error = "the exe has no CodeView record";
        return false;
    }

    // Sections map symbol segment numbers to RVAs.
    auto* base = static_cast<const uint8_t*>(imageBase);
    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < static_cast<LONG>(sizeof(IMAGE_DOS_HEADER)) ||
        dos->e_lfanew > 0x10000) {
        *error = "the exe headers are invalid";
        return false;
    }
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        nt->FileHeader.NumberOfSections > 96) {
        *error = "the exe headers are invalid";
        return false;
    }
    auto* section = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        sections_.push_back({section[i].VirtualAddress, section[i].Misc.VirtualSize
                                                          ? section[i].Misc.VirtualSize
                                                          : section[i].SizeOfRawData});
    }

    if (!msf_.Open(path, error) || !ParseInfo(error) || !ParseDbi(error) || !ParseTpi(error)) {
        return false;
    }
    return BuildPack(pack, error);
}

} // namespace

// --- public API ---

bool IsWine()
{
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    return ntdll && GetProcAddress(ntdll, "wine_get_version") != nullptr;
}

namespace {

bool FileExists(const std::wstring& path)
{
    DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

void AddCandidate(std::vector<std::wstring>* list, const std::wstring& path)
{
    if (path.empty()) {
        return;
    }
    for (const auto& existing : *list) {
        if (_wcsicmp(existing.c_str(), path.c_str()) == 0) {
            return;
        }
    }
    list->push_back(path);
}

std::vector<std::wstring> Candidates(const std::wstring& gameDir, HMODULE exe)
{
    std::vector<std::wstring> list;
    wchar_t module[MAX_PATH] = {};
    DWORD n = GetModuleFileNameW(exe, module, MAX_PATH);
    std::wstring exePath(module, n > 0 && n < MAX_PATH ? n : 0);
    size_t slash = exePath.find_last_of(L"\\/");
    std::wstring exeDir = slash == std::wstring::npos ? L"" : exePath.substr(0, slash + 1);
    std::wstring stem = slash == std::wstring::npos ? exePath : exePath.substr(slash + 1);
    size_t dot = stem.find_last_of(L'.');
    if (dot != std::wstring::npos) {
        stem.resize(dot);
    }

    auto addUnder = [&](const std::wstring& dir) {
        if (dir.empty() || !stem.empty()) {
            if (!dir.empty()) {
                std::wstring prefix = dir;
                if (prefix.back() != L'\\' && prefix.back() != L'/') {
                    prefix += L'\\';
                }
                AddCandidate(&list, prefix + stem + L".pdb");
            }
        }
    };

    addUnder(gameDir);
    addUnder(exeDir);

    // The build machine's path, if it happens to be present (or relative to the game/exe folder).
    std::wstring cvPath;
    if (symbolpack::ImagePdbPath(exe, &cvPath)) {
        if (cvPath.size() > 2 && cvPath[1] == L':') {
            AddCandidate(&list, cvPath);
        } else {
            if (!gameDir.empty()) {
                std::wstring prefix = gameDir;
                if (prefix.back() != L'\\' && prefix.back() != L'/') {
                    prefix += L'\\';
                }
                AddCandidate(&list, prefix + cvPath);
            }
            if (!exeDir.empty()) {
                AddCandidate(&list, exeDir + cvPath);
            }
        }
    }

    if (!gameDir.empty()) {
        std::wstring prefix = gameDir;
        if (prefix.back() != L'\\' && prefix.back() != L'/') {
            prefix += L'\\';
        }
        AddCandidate(&list, prefix + L"DoorKickers2.pdb");
    }
    return list;
}

} // namespace

bool Find(const std::wstring& gameDir, HMODULE exe, std::wstring* path, std::string* error)
{
    for (const auto& candidate : Candidates(gameDir, exe)) {
        if (FileExists(candidate)) {
            *path = candidate;
            return true;
        }
    }
    *error = "DoorKickers2.pdb is not next to the game exe";
    return false;
}

bool Read(const std::wstring& path, const void* imageBase, symbolpack::Pack* pack, std::string* error)
{
    PdbReader reader;
    return reader.Read(path, imageBase, pack, error);
}

bool Load(const std::wstring& gameDir, HMODULE exe, symbolpack::Pack* pack, std::wstring* usedPath, std::string* error)
{
    std::string lastError;
    bool found = false;
    for (const auto& candidate : Candidates(gameDir, exe)) {
        if (!FileExists(candidate)) {
            continue;
        }
        found = true;
        std::string candidateError;
        if (Read(candidate, exe, pack, &candidateError)) {
            *usedPath = candidate;
            return true;
        }
        lastError = candidateError;
    }
    *error = found ? lastError : "DoorKickers2.pdb is not next to the game exe";
    return false;
}

} // namespace pdbreader

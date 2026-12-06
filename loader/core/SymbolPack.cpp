#include "core/SymbolPack.h"

#include <cstdio>
#include <cstring>
#include <type_traits>

namespace symbolpack {

namespace {

constexpr char kMagic[8] = {'D', 'K', '2', 'M', 'L', 'S', 'Y', 'M'};
constexpr uint32_t kVersion = 1;

// Little-endian, sizes as uint32, strings as indices into one table.
class Writer {
  public:
    template <typename T> void Put(T v)
    {
        static_assert(std::is_trivially_copyable_v<T>);
        const char* p = reinterpret_cast<const char*>(&v);
        bytes.insert(bytes.end(), p, p + sizeof(T));
    }

    void Count(size_t n) { Put(static_cast<uint32_t>(n)); }

    void String(const std::string& s)
    {
        Count(s.size());
        bytes.insert(bytes.end(), s.begin(), s.end());
    }

    std::vector<char> bytes;
};

class Reader {
  public:
    Reader(const char* data, size_t size) : p_(data), end_(data + size) {}

    template <typename T> bool Get(T* v)
    {
        static_assert(std::is_trivially_copyable_v<T>);
        if (static_cast<size_t>(end_ - p_) < sizeof(T)) {
            return false;
        }
        memcpy(v, p_, sizeof(T));
        p_ += sizeof(T);
        return true;
    }

    // a count that can't exceed what's left (each element takes at least minBytes)
    bool Count(uint32_t* n, size_t minBytes)
    {
        return Get(n) && static_cast<size_t>(end_ - p_) / (minBytes ? minBytes : 1) >= *n;
    }

    bool String(std::string* s)
    {
        uint32_t n = 0;
        if (!Count(&n, 1)) {
            return false;
        }
        s->assign(p_, n);
        p_ += n;
        return true;
    }

    bool AtEnd() const { return p_ == end_; }

  private:
    const char* p_;
    const char* end_;
};

void PutStatus(Writer& w, uint8_t s)
{
    w.Put(s);
}

} // namespace

StringTable::StringTable(Pack& pack) : pack_(pack)
{
    for (uint32_t i = 0; i < pack_.strings.size(); ++i) {
        index_.emplace(pack_.strings[i], i);
    }
}

uint32_t StringTable::operator()(const std::string& s)
{
    auto [it, added] = index_.emplace(s, static_cast<uint32_t>(pack_.strings.size()));
    if (added) {
        pack_.strings.push_back(s);
    }
    return it->second;
}

bool Write(const Pack& pack, const std::wstring& path, std::string* error)
{
    Writer w;
    for (char c : kMagic) {
        w.Put(c);
    }
    w.Put(kVersion);
    w.Put(pack.guid);
    w.Put(pack.age);
    w.Put(pack.timeDateStamp);
    w.Put(pack.sizeOfImage);
    w.String(pack.source);

    w.Count(pack.strings.size());
    for (const auto& s : pack.strings) {
        w.String(s);
    }

    w.Count(pack.symbols.size());
    for (const auto& s : pack.symbols) {
        w.Put(s.name);
        w.Put(s.rva);
        w.Put(s.size);
        PutStatus(w, s.kind);
        PutStatus(w, s.status);
    }

    w.Count(pack.decorated.size());
    for (const auto& d : pack.decorated) {
        w.Put(d.name);
        w.Put(d.plain);
        w.Put(d.rva);
        PutStatus(w, d.status);
    }

    w.Count(pack.picks.size());
    for (const auto& p : pack.picks) {
        w.Put(p.name);
        w.Put(p.rva);
    }

    w.Count(pack.types.size());
    for (const auto& t : pack.types) {
        w.Put(t.name);
        w.Put(t.size);
        PutStatus(w, t.status);
        w.Count(t.members.size());
        for (const auto& m : t.members) {
            w.Put(m.name);
            w.Put(m.type);
            w.Put(m.offset);
            w.Put(m.size);
            PutStatus(w, m.tag);
            w.Put(static_cast<uint8_t>(m.bitfield));
            w.Put(m.bitPosition);
            w.Put(m.bitLength);
            w.Put(m.baseType);
        }
    }

    w.Count(pack.choices.size());
    for (const auto& c : pack.choices) {
        w.Put(c.name);
        w.Put(c.chosen);
        w.Count(c.equals.size());
        for (uint32_t e : c.equals) {
            w.Put(e);
        }
        w.Put(c.copies);
    }

    w.Count(pack.enumNames.size());
    for (uint32_t n : pack.enumNames) {
        w.Put(n);
    }

    w.Count(pack.enums.size());
    for (const auto& e : pack.enums) {
        w.Put(e.name);
        w.Count(e.values.size());
        for (const auto& [name, value] : e.values) {
            w.Put(name);
            w.Put(value);
        }
    }

    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) {
        *error = "cannot create the file";
        return false;
    }
    bool ok = fwrite(w.bytes.data(), 1, w.bytes.size(), f) == w.bytes.size();
    ok = fclose(f) == 0 && ok;
    if (!ok) {
        *error = "write failed";
    }
    return ok;
}

bool Read(const std::wstring& path, Pack* pack, std::string* error)
{
    *pack = Pack();
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        *error = GetLastError() == ERROR_FILE_NOT_FOUND ? "not found" : "cannot open";
        return false;
    }
    LARGE_INTEGER size = {};
    GetFileSizeEx(file, &size);
    if (size.QuadPart > (1LL << 30)) {
        CloseHandle(file);
        *error = "too large";
        return false;
    }
    std::vector<char> bytes(static_cast<size_t>(size.QuadPart));
    DWORD got = 0;
    bool readOk = bytes.empty() || ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &got, nullptr);
    CloseHandle(file);
    if (!readOk || got != bytes.size()) {
        *error = "read failed";
        return false;
    }

    Reader r(bytes.data(), bytes.size());
    auto fail = [&](const char* what) {
        *error = what;
        *pack = Pack();
        return false;
    };

    char magic[8] = {};
    for (char& c : magic) {
        if (!r.Get(&c)) {
            return fail("not a symbol pack");
        }
    }
    uint32_t version = 0;
    if (memcmp(magic, kMagic, sizeof(magic)) != 0 || !r.Get(&version)) {
        return fail("not a symbol pack");
    }
    if (version != kVersion) {
        return fail("made by another loader version (format mismatch)");
    }

    uint32_t n = 0;
    bool ok = r.Get(&pack->guid) && r.Get(&pack->age) && r.Get(&pack->timeDateStamp) && r.Get(&pack->sizeOfImage) &&
              r.String(&pack->source) && r.Count(&n, 4);
    if (!ok) {
        return fail("truncated header");
    }

    pack->strings.resize(n);
    for (auto& s : pack->strings) {
        if (!r.String(&s)) {
            return fail("truncated strings");
        }
    }
    const uint32_t strings = static_cast<uint32_t>(pack->strings.size());
    auto validString = [&](uint32_t i) { return i < strings; };
    // every address lies in the image it describes: a bad pack can't hand a plugin a pointer outside the exe
    auto validRva = [&](uint32_t rva) { return rva < pack->sizeOfImage; };

    if (!r.Count(&n, 14)) {
        return fail("truncated symbols");
    }
    pack->symbols.resize(n);
    for (auto& s : pack->symbols) {
        uint8_t kind = 0;
        uint8_t status = 0;
        if (!r.Get(&s.name) || !r.Get(&s.rva) || !r.Get(&s.size) || !r.Get(&kind) || !r.Get(&status) ||
            !validString(s.name) || !validRva(s.rva) || kind > Public) {
            return fail("bad symbol");
        }
        s.kind = static_cast<Kind>(kind);
        s.status = static_cast<Status>(status);
    }

    if (!r.Count(&n, 13)) {
        return fail("truncated decorated names");
    }
    pack->decorated.resize(n);
    for (auto& d : pack->decorated) {
        uint8_t status = 0;
        if (!r.Get(&d.name) || !r.Get(&d.plain) || !r.Get(&d.rva) || !r.Get(&status) || !validString(d.name) ||
            !validString(d.plain) || !validRva(d.rva)) {
            return fail("bad decorated name");
        }
        d.status = static_cast<Status>(status);
    }

    if (!r.Count(&n, 8)) {
        return fail("truncated picks");
    }
    pack->picks.resize(n);
    for (auto& p : pack->picks) {
        if (!r.Get(&p.name) || !r.Get(&p.rva) || !validString(p.name) || !validRva(p.rva)) {
            return fail("bad pick");
        }
    }

    if (!r.Count(&n, 17)) {
        return fail("truncated types");
    }
    pack->types.resize(n);
    const int32_t types = static_cast<int32_t>(n);
    for (auto& t : pack->types) {
        uint8_t status = 0;
        uint32_t members = 0;
        if (!r.Get(&t.name) || !r.Get(&t.size) || !r.Get(&status) || !r.Count(&members, 34) || !validString(t.name)) {
            return fail("bad type");
        }
        t.status = static_cast<TypeStatus>(status);
        t.members.resize(members);
        for (auto& m : t.members) {
            uint8_t tag = 0;
            uint8_t bitfield = 0;
            if (!r.Get(&m.name) || !r.Get(&m.type) || !r.Get(&m.offset) || !r.Get(&m.size) || !r.Get(&tag) ||
                !r.Get(&bitfield) || !r.Get(&m.bitPosition) || !r.Get(&m.bitLength) || !r.Get(&m.baseType)) {
                return fail("truncated member");
            }
            if (!validString(m.name) || !validString(m.type) || tag > VTable || m.baseType >= types ||
                (tag != Base && m.baseType >= 0)) {
                return fail("bad member");
            }
            m.tag = static_cast<MemberTag>(tag);
            m.bitfield = bitfield != 0;
        }
    }

    if (!r.Count(&n, 16)) {
        return fail("truncated type choices");
    }
    pack->choices.resize(n);
    for (auto& c : pack->choices) {
        uint32_t equals = 0;
        if (!r.Get(&c.name) || !r.Get(&c.chosen) || !r.Count(&equals, 4) || !validString(c.name) ||
            c.chosen >= pack->types.size()) {
            return fail("bad type choice");
        }
        c.equals.resize(equals);
        for (uint32_t& e : c.equals) {
            if (!r.Get(&e) || e >= pack->types.size()) {
                return fail("bad type choice");
            }
        }
        if (!r.Get(&c.copies)) {
            return fail("truncated type choice");
        }
    }

    if (!r.Count(&n, 4)) {
        return fail("truncated enum names");
    }
    pack->enumNames.resize(n);
    for (uint32_t& e : pack->enumNames) {
        if (!r.Get(&e) || !validString(e)) {
            return fail("bad enum name");
        }
    }

    if (!r.Count(&n, 8)) {
        return fail("truncated enums");
    }
    pack->enums.resize(n);
    for (auto& e : pack->enums) {
        uint32_t values = 0;
        if (!r.Get(&e.name) || !r.Count(&values, 12) || !validString(e.name)) {
            return fail("bad enum");
        }
        e.values.resize(values);
        for (auto& [name, value] : e.values) {
            if (!r.Get(&name) || !r.Get(&value) || !validString(name)) {
                return fail("bad enum value");
            }
        }
    }

    if (!r.AtEnd()) {
        return fail("trailing bytes");
    }
    return true;
}

namespace {

// The RSDS blob of the image's CodeView debug entry; null if it has none.
const unsigned char* CodeViewRecord(const void* imageBase, uint32_t* sizeOfImage, uint32_t* recordSize = nullptr)
{
    auto* base = static_cast<const unsigned char*>(imageBase);
    if (!base) {
        return nullptr;
    }
    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < static_cast<LONG>(sizeof(IMAGE_DOS_HEADER)) ||
        dos->e_lfanew > 0x10000) {
        return nullptr;
    }
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return nullptr;
    }
    *sizeOfImage = nt->OptionalHeader.SizeOfImage;

    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
    if (!dir.VirtualAddress || dir.Size < sizeof(IMAGE_DEBUG_DIRECTORY) ||
        dir.VirtualAddress > *sizeOfImage || dir.Size > *sizeOfImage - dir.VirtualAddress) {
        return nullptr;
    }
    auto* entries = reinterpret_cast<const IMAGE_DEBUG_DIRECTORY*>(base + dir.VirtualAddress);
    for (DWORD i = 0; i < dir.Size / sizeof(IMAGE_DEBUG_DIRECTORY); ++i) {
        const IMAGE_DEBUG_DIRECTORY& e = entries[i];
        if (e.Type != IMAGE_DEBUG_TYPE_CODEVIEW || !e.AddressOfRawData || e.SizeOfData < 24 ||
            e.AddressOfRawData > *sizeOfImage || e.SizeOfData > *sizeOfImage - e.AddressOfRawData) {
            continue;
        }
        const unsigned char* cv = base + e.AddressOfRawData;
        if (memcmp(cv, "RSDS", 4) != 0) {
            continue;
        }
        if (recordSize) {
            *recordSize = e.SizeOfData;
        }
        return cv;
    }
    return nullptr;
}

} // namespace

bool ImageIdentity(const void* imageBase, GUID* guid, uint32_t* age, uint32_t* timeDateStamp, uint32_t* sizeOfImage)
{
    uint32_t imageSize = 0;
    const unsigned char* cv = CodeViewRecord(imageBase, &imageSize);
    if (!cv) {
        return false;
    }

    auto* base = static_cast<const unsigned char*>(imageBase);
    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    *timeDateStamp = nt->FileHeader.TimeDateStamp;
    *sizeOfImage = imageSize;
    memcpy(guid, cv + 4, sizeof(GUID));
    memcpy(age, cv + 20, sizeof(uint32_t));
    return true;
}

bool ImagePdbPath(const void* imageBase, std::wstring* path)
{
    uint32_t imageSize = 0;
    uint32_t recordSize = 0;
    const unsigned char* cv = CodeViewRecord(imageBase, &imageSize, &recordSize);
    if (!cv || recordSize <= 24) {
        return false;
    }

    // RSDS, GUID (16), age (4), then a NUL-terminated path inside the debug entry.
    const char* text = reinterpret_cast<const char*>(cv + 24);
    size_t available = recordSize - 24;
    size_t length = 0;
    while (length < available && text[length] != '\0') {
        ++length;
    }
    if (length == 0) {
        return false;
    }

    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, static_cast<int>(length), nullptr, 0);
    UINT codePage = CP_UTF8;
    DWORD flags = MB_ERR_INVALID_CHARS;
    if (n <= 0) {
        codePage = CP_ACP;
        flags = 0;
        n = MultiByteToWideChar(codePage, flags, text, static_cast<int>(length), nullptr, 0);
    }
    if (n <= 0) {
        return false;
    }
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(codePage, flags, text, static_cast<int>(length), out.data(), n);
    *path = std::move(out);
    return true;
}

std::string IdentityString(const GUID& g, uint32_t age)
{
    char buf[64];
    snprintf(buf, sizeof(buf), "%08lX%04X%04X%02X%02X%02X%02X%02X%02X%02X%02X-%u", g.Data1, g.Data2, g.Data3,
             g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3], g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7], age);
    return buf;
}

std::wstring FileName(const GUID& guid, uint32_t age)
{
    std::string id = IdentityString(guid, age);
    return L"dk2ml-symbols-" + std::wstring(id.begin(), id.end()) + L".dk2sym";
}

} // namespace symbolpack

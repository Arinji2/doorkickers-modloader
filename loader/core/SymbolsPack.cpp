// The symbol lookups from a pack (core/SymbolPack.h), for game builds that ship without their PDB. Mirrors
// Symbols.cpp's answers and warnings: the pack stores dbghelp's records in its order and ChooseType's picks.
#include "Loader.h"
#include "core/SymbolPack.h"
#include "core/SymbolsInternal.h"

#include <algorithm>
#include <string_view>
#include <unordered_map>
#include <utility>

using namespace symbols_detail;

namespace {

constexpr int kMaxTypeDepth = 16; // base-class recursion limit, as Symbols.cpp

SRWLOCK g_lock = SRWLOCK_INIT; // FirstReport's set; the pack is read-only after init
uintptr_t g_base = 0;
symbolpack::Pack g_pack;

// built at init; string_views point into g_pack.strings, which never change after
std::unordered_map<std::string_view, uint32_t> g_picks; // plain name -> rva
std::unordered_map<std::string_view, uint32_t> g_decoratedRva; // decorated name -> rva
std::unordered_map<uint32_t, std::vector<uint32_t>> g_namesAt; // rva -> plain names (functions', then publics')
std::unordered_map<uint32_t, std::vector<uint32_t>> g_decoratedAt; // rva -> decorated records
std::unordered_map<std::string_view, std::vector<uint32_t>> g_addressesOf; // plain name -> rvas (functions, publics)
std::unordered_map<std::string_view, uint32_t> g_choices; // type name -> choices index
std::unordered_map<std::string_view, uint32_t> g_enums; // enum name -> enums index

// DescribeTry, sorted by rva
struct Span {
    uint32_t rva, size;
    const char* name;
};

std::vector<Span> g_functions;
std::vector<Span> g_anything;

struct Lock {
    Lock() { AcquireSRWLockExclusive(&g_lock); }

    ~Lock() { ReleaseSRWLockExclusive(&g_lock); }
};

void* Address(uint32_t rva)
{
    return reinterpret_cast<void*>(g_base + rva);
}

bool Rva(const void* address, uint32_t* rva)
{
    auto a = reinterpret_cast<uintptr_t>(address);
    if (a < g_base || a - g_base >= g_pack.sizeOfImage) {
        return false;
    }
    *rva = static_cast<uint32_t>(a - g_base);
    return true;
}

template <typename T> void AddUnique(std::vector<T>& v, T x)
{
    if (std::find(v.begin(), v.end(), x) == v.end()) {
        v.push_back(x);
    }
}

void BuildIndexes()
{
    const auto& p = g_pack;
    std::unordered_map<uint32_t, std::vector<uint32_t>> publicNames;
    for (const auto& s : p.symbols) {
        if (s.kind == symbolpack::Global) {
            continue;
        }
        AddUnique((s.kind == symbolpack::Function ? g_namesAt : publicNames)[s.rva], s.name);
        AddUnique(g_addressesOf[p.strings[s.name]], s.rva);
    }
    for (auto& [rva, names] : publicNames) {
        for (uint32_t n : names) {
            AddUnique(g_namesAt[rva], n);
        }
    }

    for (const auto& pick : p.picks) {
        g_picks.emplace(p.strings[pick.name], pick.rva);
    }
    for (uint32_t i = 0; i < p.decorated.size(); ++i) {
        const auto& d = p.decorated[i];
        g_decoratedRva.emplace(p.strings[d.name], d.rva);
        g_decoratedAt[d.rva].push_back(i);
    }
    for (uint32_t i = 0; i < p.choices.size(); ++i) {
        g_choices.emplace(p.strings[p.choices[i].name], i);
    }
    for (uint32_t i = 0; i < p.enums.size(); ++i) {
        g_enums.emplace(p.strings[p.enums[i].name], i);
    }

    for (const auto& s : p.symbols) {
        if (s.kind == symbolpack::Function && s.size) {
            g_functions.push_back({s.rva, s.size, p.str(s.name)});
        }
        if (s.kind != symbolpack::Global) {
            g_anything.push_back({s.rva, s.size, p.str(s.name)});
        }
    }
    auto byRva = [](const Span& a, const Span& b) { return a.rva < b.rva; };
    std::stable_sort(g_functions.begin(), g_functions.end(), byRva);
    std::stable_sort(g_anything.begin(), g_anything.end(), byRva);
}

const symbolpack::TypeChoice* Choice(const char* typeName)
{
    auto it = g_choices.find(typeName);
    return it != g_choices.end() ? &g_pack.choices[it->second] : nullptr;
}

// Symbols.cpp's FindField over the pack: data members, base classes included. -1: not found.
int32_t FindField(uint32_t type, std::string_view field, int depth, const symbolpack::Member** found = nullptr)
{
    if (depth > kMaxTypeDepth || type >= g_pack.types.size()) {
        return -1;
    }
    for (const auto& m : g_pack.types[type].members) {
        if (m.tag == symbolpack::Data && field == g_pack.strings[m.name]) {
            if (found) {
                *found = &m;
            }
            return m.offset;
        }
        if (m.tag == symbolpack::Base && m.baseType >= 0) {
            int32_t inner = FindField(static_cast<uint32_t>(m.baseType), field, depth + 1, found);
            if (inner >= 0) {
                return m.offset + inner;
            }
        }
    }
    return -1;
}

std::vector<std::string> Names(const std::vector<uint32_t>& ids)
{
    std::vector<std::string> names;
    for (uint32_t id : ids) {
        names.push_back(g_pack.strings[id]);
    }
    return names;
}

// back to no pack (a refused or repeated init leaves nothing behind)
void Reset()
{
    g_base = 0;
    g_pack = symbolpack::Pack();
    g_picks.clear();
    g_decoratedRva.clear();
    g_namesAt.clear();
    g_decoratedAt.clear();
    g_addressesOf.clear();
    g_choices.clear();
    g_enums.clear();
    g_functions.clear();
    g_anything.clear();
}

} // namespace

bool PackSymbols_Init(const std::wstring& dir, HMODULE exe)
{
    Reset();
    GUID guid = {};
    uint32_t age = 0;
    uint32_t stamp = 0;
    uint32_t sizeOfImage = 0;
    if (!symbolpack::ImageIdentity(exe, &guid, &age, &stamp, &sizeOfImage)) {
        LogF("no symbol pack: the exe has no CodeView record");
        return false;
    }

    std::wstring path = dir;
    if (!path.empty() && path.back() != L'\\' && path.back() != L'/') {
        path += L'\\';
    }
    path += symbolpack::FileName(guid, age);

    std::string error;
    if (!symbolpack::Read(path, &g_pack, &error)) {
        LogF("no symbol pack for this build either (%ls: %s). Plugins need DoorKickers2.pdb or a pack for build %s.",
             path.c_str(), error.c_str(), symbolpack::IdentityString(guid, age).c_str());
        return false;
    }
    if (memcmp(&g_pack.guid, &guid, sizeof(GUID)) != 0 || g_pack.age != age || g_pack.timeDateStamp != stamp ||
        g_pack.sizeOfImage != sizeOfImage) {
        LogF("symbol pack %ls describes another build (%s, stamp %08X), not this exe (stamp %08X): not using it",
             path.c_str(), symbolpack::IdentityString(g_pack.guid, g_pack.age).c_str(), g_pack.timeDateStamp, stamp);
        Reset();
        return false;
    }

    g_base = reinterpret_cast<uintptr_t>(exe);
    BuildIndexes();

    size_t matched = 0;
    for (const auto& s : g_pack.symbols) {
        matched += s.status == symbolpack::Matched;
    }
    // per type name, as plugins see them
    size_t copied = 0, changed = 0;
    for (const auto& c : g_pack.choices) {
        copied += g_pack.types[c.chosen].status == symbolpack::Copied;
        changed += g_pack.types[c.chosen].status == symbolpack::Changed;
    }
    LogF("symbols loaded from %ls (%s): %zu symbols, %zu types", path.c_str(), g_pack.source.c_str(),
         g_pack.symbols.size(), g_pack.choices.size());
    if (matched || copied || changed) {
        LogF("symbol pack: ported from an older build. %zu symbol record(s) placed by matching rather than identical "
             "code; %zu type layout(s) corrected from code, %zu carried over without evidence. If a plugin misbehaves, "
             "its names may be wrong in this build.",
             matched, changed, copied);
    }
    return true;
}

bool PackSymbols_InitFromPack(symbolpack::Pack&& pack, HMODULE exe)
{
    Reset();
    GUID guid = {};
    uint32_t age = 0;
    uint32_t stamp = 0;
    uint32_t sizeOfImage = 0;
    if (!symbolpack::ImageIdentity(exe, &guid, &age, &stamp, &sizeOfImage)) {
        LogF("the native PDB reader's pack cannot be used: the exe has no CodeView record");
        return false;
    }
    if (memcmp(&pack.guid, &guid, sizeof(GUID)) != 0 || pack.age != age || pack.timeDateStamp != stamp ||
        pack.sizeOfImage != sizeOfImage) {
        LogF("the native PDB reader's pack describes another build (%s, stamp %08X), not this exe (stamp %08X): not "
             "using it",
             symbolpack::IdentityString(pack.guid, pack.age).c_str(), pack.timeDateStamp, stamp);
        return false;
    }

    g_pack = std::move(pack);
    g_base = reinterpret_cast<uintptr_t>(exe);
    BuildIndexes();
    LogF("symbols loaded from %s: %zu symbols, %zu types", g_pack.source.c_str(), g_pack.symbols.size(),
         g_pack.choices.size());
    return true;
}

bool PackSymbols_CopyPack(symbolpack::Pack* out)
{
    Lock lock;
    if (g_pack.symbols.empty() && g_pack.types.empty()) {
        return false;
    }
    *out = g_pack;
    return true;
}

void* PackSymbols_Resolve(const char* name)
{
    if (name[0] == '?') {
        auto it = g_decoratedRva.find(name);
        return it != g_decoratedRva.end() ? Address(it->second) : nullptr;
    }

    auto it = g_picks.find(name);
    if (it == g_picks.end()) {
        return nullptr;
    }

    // Symbols.cpp's WarnIfOverloaded
    Lock lock;
    if (FirstReport(std::string("overloads of ") + name)) {
        auto byName = g_addressesOf.find(name);
        if (byName != g_addressesOf.end() && byName->second.size() >= 2) {
            std::vector<uint64_t> addresses;
            for (uint32_t rva : byName->second) {
                addresses.push_back(g_base + rva);
            }
            WarnOverloaded(name, addresses, g_base + it->second);
        }
    }
    return Address(it->second);
}

int32_t PackSymbols_FieldOffset(const char* typeName, const char* fieldName)
{
    const symbolpack::TypeChoice* choice = Choice(typeName);
    if (!choice) {
        return -1;
    }

    const symbolpack::Member* member = nullptr;
    int32_t offset = FindField(choice->chosen, fieldName, 0, &member);

    Lock lock;
    if (member && member->bitfield && FirstReport(std::string("bitfield ") + typeName + "::" + fieldName)) {
        WarnBitfield(typeName, fieldName, member->bitPosition, member->bitLength, offset);
    }

    std::string others;
    for (uint32_t copy : choice->equals) {
        int32_t other = FindField(copy, fieldName, 0);
        if (other != offset) {
            others += (others.empty() ? "" : ", ") + std::to_string(other);
        }
    }
    if (!others.empty() && FirstReport(std::string(typeName) + "::" + fieldName)) {
        WarnLayoutCopies(typeName, fieldName, offset, others);
    }
    return offset;
}

uint32_t PackSymbols_TypeSize(const char* typeName)
{
    const symbolpack::TypeChoice* choice = Choice(typeName);
    if (!choice) {
        return 0;
    }

    uint64_t size = g_pack.types[choice->chosen].size;
    std::string others;
    for (uint32_t copy : choice->equals) {
        uint64_t other = g_pack.types[copy].size;
        if (other != size) {
            others += (others.empty() ? "" : ", ") + std::to_string(other);
        }
    }

    Lock lock;
    if (!others.empty() && FirstReport(typeName)) {
        WarnSizeCopies(typeName, size, others);
    }
    return static_cast<uint32_t>(size);
}

bool PackSymbols_EnumValue(const char* enumType, const char* name, int64_t* out)
{
    auto it = g_enums.find(enumType);
    if (it == g_enums.end()) {
        return false;
    }
    for (const auto& [valueName, value] : g_pack.enums[it->second].values) {
        if (g_pack.strings[valueName] == name) {
            *out = value;
            return true;
        }
    }
    return false;
}

std::vector<std::string> PackSymbols_NamesAt(void* address)
{
    uint32_t rva = 0;
    if (!Rva(address, &rva)) {
        return {};
    }
    auto it = g_namesAt.find(rva);
    return it != g_namesAt.end() ? Names(it->second) : std::vector<std::string>();
}

// Never allocates: the crash report calls it.
bool PackSymbols_DescribeTry(uintptr_t address, char* out, size_t size)
{
    uint32_t rva = 0;
    if (!size || !Rva(reinterpret_cast<void*>(address), &rva)) {
        return false;
    }

    auto last = [rva](const std::vector<Span>& spans) -> const Span* {
        auto it = std::upper_bound(spans.begin(), spans.end(), rva,
                                   [](uint32_t value, const Span& s) { return value < s.rva; });
        return it == spans.begin() ? nullptr : &*(it - 1);
    };

    // inside a function's extent, else the nearest symbol below, as SymFromAddr
    const Span* span = last(g_functions);
    if (!span || rva >= span->rva + span->size) {
        span = last(g_anything);
    }
    if (!span) {
        return false;
    }
    _snprintf_s(out, size, _TRUNCATE, "%s+0x%X", span->name, rva - span->rva);
    return true;
}

std::vector<FoundSymbol> PackSymbols_Find(const char* mask, size_t limit)
{
    std::vector<FoundSymbol> found;
    for (const auto& s : g_pack.symbols) {
        if (found.size() > limit) {
            break; // the caller shows that there are more
        }

        const std::string& name = g_pack.strings[s.name];
        if (!WildcardMatch(mask, name.c_str())) {
            continue;
        }
        bool code = s.kind == symbolpack::Function;
        bool data = s.kind == symbolpack::Global;
        uint64_t address = g_base + s.rva;

        bool merged = false;
        for (auto& f : found) {
            if (f.address == address && f.name == name) {
                if (code || data) { // more specific than the public record
                    f.kind = code ? FoundSymbol::Function : FoundSymbol::Global;
                }
                merged = true;
                break;
            }
        }
        if (merged) {
            continue;
        }

        FoundSymbol::Kind kind = FoundSymbol::Public;
        if (code) {
            kind = FoundSymbol::Function;
        } else if (data) {
            kind = FoundSymbol::Global;
        }
        found.push_back({name, "", address, kind, 1});
    }

    // decorated (overload) and folded names, from the publics at each address
    for (auto& f : found) {
        uint32_t rva = static_cast<uint32_t>(f.address - g_base);
        auto names = g_namesAt.find(rva);
        f.foldedWith = names != g_namesAt.end() ? static_cast<int>(names->second.size()) : 0;
        auto decorated = g_decoratedAt.find(rva);
        if (decorated == g_decoratedAt.end()) {
            continue;
        }
        for (uint32_t i : decorated->second) {
            const auto& d = g_pack.decorated[i];
            const std::string& dn = g_pack.strings[d.name];
            if (!dn.empty() && dn[0] == '?' && g_pack.strings[d.plain] == f.name) {
                f.decorated = dn;
                break;
            }
        }
    }

    std::sort(found.begin(), found.end(), [](const FoundSymbol& a, const FoundSymbol& b) {
        return a.name != b.name ? a.name < b.name : a.address < b.address;
    });
    return found;
}

std::vector<std::string> PackSymbols_FindTypes(const char* mask)
{
    std::vector<std::string> names;
    std::vector<bool> seen(g_pack.strings.size());
    for (const auto& t : g_pack.types) {
        if (t.size == 0 || seen[t.name]) {
            continue;
        }
        seen[t.name] = true;
        if (WildcardMatch(mask, g_pack.str(t.name))) {
            names.push_back(g_pack.strings[t.name]);
        }
    }
    for (uint32_t e : g_pack.enumNames) {
        if (WildcardMatch(mask, g_pack.str(e))) {
            names.push_back("enum " + g_pack.strings[e]);
        }
    }
    std::sort(names.begin(), names.end());
    return names;
}

bool PackSymbols_DescribeType(const char* typeName, std::vector<TypeMember>* members, uint64_t* size, int* otherCopies)
{
    const symbolpack::TypeChoice* choice = Choice(typeName);
    if (!choice) {
        return false;
    }

    const symbolpack::Type& t = g_pack.types[choice->chosen];
    *size = t.size;
    *otherCopies = choice->copies > 0 ? static_cast<int>(choice->copies) - 1 : 0;
    for (const auto& m : t.members) {
        TypeMember tm{};
        tm.name = g_pack.strings[m.name];
        tm.type = g_pack.strings[m.type];
        tm.offset = m.offset;
        tm.size = m.size;
        tm.base = m.tag == symbolpack::Base;
        tm.bitfield = m.bitfield;
        tm.bitPosition = m.bitPosition;
        tm.bitLength = m.bitLength;
        members->push_back(tm);
    }
    std::stable_sort(members->begin(), members->end(),
                     [](const TypeMember& a, const TypeMember& b) { return a.offset < b.offset; });
    return true;
}

bool PackSymbols_EnumList(const char* enumType, std::vector<std::pair<std::string, int64_t>>* values)
{
    auto it = g_enums.find(enumType);
    if (it == g_enums.end()) {
        return false;
    }
    for (const auto& [name, value] : g_pack.enums[it->second].values) {
        values->push_back({g_pack.strings[name], value});
    }
    return true;
}

// loader/core/SymbolPack.cpp and SymbolsPack.cpp without the game: the file format (round trip, damaged and foreign
// files refused), and the lookups the loader answers from a pack (names, overloads, folded code, layouts with base
// classes and duplicate copies, enums, the crash report's names, the explorer), and the loader's Symbols_* entry
// points choosing the pack. The pack describes this exe itself, which is linked with /DEBUG for its CodeView record.
#include "../loader/Loader.h"
#include "../loader/core/SymbolPack.h"
#include "../loader/core/SymbolsInternal.h"

#include <cstdio>
#include <cstring>
#include <string>

namespace {

int g_failures = 0;

void Expect(const char* test, bool ok)
{
    printf("%-58s %s\n", test, ok ? "ok" : "FAILED");
    if (!ok) {
        ++g_failures;
    }
}

std::wstring TempDir()
{
    wchar_t base[MAX_PATH];
    GetTempPathW(MAX_PATH, base);
    std::wstring dir = std::wstring(base) + L"dk2ml-symbolpacktest-" + std::to_wstring(GetCurrentProcessId());
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\";
}

std::string ReadAll(const std::wstring& path)
{
    std::string bytes;
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (f) {
        char buf[4096];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
            bytes.append(buf, n);
        }
        fclose(f);
    }
    return bytes;
}

void WriteAll(const std::wstring& path, const std::string& bytes)
{
    FILE* f = _wfopen(path.c_str(), L"wb");
    fwrite(bytes.data(), 1, bytes.size(), f);
    fclose(f);
}

// A pack for this exe: functions at fixed rvas inside its own image, two copies of a type (one fitting worse), a base
// class, a bitfield, an enum.
symbolpack::Pack MakePack(HMODULE exe)
{
    symbolpack::Pack p;
    symbolpack::ImageIdentity(exe, &p.guid, &p.age, &p.timeDateStamp, &p.sizeOfImage);
    p.source = "test";
    symbolpack::StringTable s(p);

    // Thing::Run at 0x1000 (with a public record), Thing::Stop and Other::Stop folded at 0x1100, an overloaded
    // Thing::Get at 0x1200 and 0x1300, a global at 0x2000
    p.symbols = {
        {s("Thing::Run"), 0x1000, 0x80, symbolpack::Function, symbolpack::Exact},
        {s("Thing::Stop"), 0x1100, 0x40, symbolpack::Function, symbolpack::Exact},
        {s("Other::Stop"), 0x1100, 0, symbolpack::Public, symbolpack::Exact},
        {s("Thing::Get"), 0x1200, 0x20, symbolpack::Function, symbolpack::Exact},
        {s("Thing::Get"), 0x1300, 0x20, symbolpack::Function, symbolpack::Matched},
        {s("Thing::Run"), 0x1000, 0, symbolpack::Public, symbolpack::Exact},
        {s("g_thing"), 0x2000, 0, symbolpack::Global, symbolpack::Exact},
    };
    p.decorated = {
        {s("?Get@Thing@@QEAAHH@Z"), s("Thing::Get"), 0x1300, symbolpack::Exact},
        {s("?Get@Thing@@QEAAHXZ"), s("Thing::Get"), 0x1200, symbolpack::Exact},
        {s("?Run@Thing@@QEAAXXZ"), s("Thing::Run"), 0x1000, symbolpack::Exact},
    };
    p.picks = {
        {s("Thing::Run"), 0x1000}, {s("Thing::Stop"), 0x1100}, {s("Thing::Get"), 0x1200}, {s("g_thing"), 0x2000}};

    // types: 0 Base {int a @0}, 1 Thing : Base {flags bitfield @8, int b @12} 16 bytes, 2 Thing's other copy (b @16,
    // 24 bytes) that fits as well, 3 a worse copy nobody picks
    symbolpack::Type base{s("Base"), 8, symbolpack::FromPdb, {}};
    base.members.push_back({s("a"), s("int32_t"), 0, 4, symbolpack::Data, false, 0, 0, -1});
    symbolpack::Type thing{s("Thing"), 16, symbolpack::FromPdb, {}};
    thing.members.push_back({s("(base class)"), s("Base"), 0, 8, symbolpack::Base, false, 0, 0, 0});
    thing.members.push_back({s("b"), s("int32_t"), 12, 4, symbolpack::Data, false, 0, 0, -1});
    thing.members.push_back({s("flags"), s("uint32_t"), 8, 4, symbolpack::Data, true, 3, 5, -1});
    symbolpack::Type other{s("Thing"), 24, symbolpack::FromPdb, {}};
    other.members.push_back({s("b"), s("int32_t"), 16, 4, symbolpack::Data, false, 0, 0, -1});
    symbolpack::Type worse{s("Thing"), 12, symbolpack::FromPdb, {}};
    p.types = {base, thing, other, worse};
    p.choices = {{s("Base"), 0, {}, 1}, {s("Thing"), 1, {2}, 3}};

    p.enumNames = {s("Color"), s("Unread")};
    p.enums = {{s("Color"), {{s("RED"), 0}, {s("GREEN"), 1}, {s("BIG"), -5000000000LL}}}};
    return p;
}

void TestFormat(const std::wstring& dir, HMODULE exe)
{
    symbolpack::Pack p = MakePack(exe);
    std::wstring path = dir + L"roundtrip.dk2sym";
    std::string error;
    Expect("write", symbolpack::Write(p, path, &error));

    symbolpack::Pack back;
    bool read = symbolpack::Read(path, &back, &error);
    Expect("read back", read);
    Expect("identity kept", read && memcmp(&back.guid, &p.guid, sizeof(GUID)) == 0 && back.age == p.age &&
                                back.timeDateStamp == p.timeDateStamp && back.sizeOfImage == p.sizeOfImage &&
                                back.source == "test");
    Expect("records kept", read && back.symbols.size() == p.symbols.size() &&
                               back.decorated.size() == p.decorated.size() && back.picks.size() == p.picks.size() &&
                               back.strings == p.strings);
    Expect("status kept", read && back.symbols[4].status == symbolpack::Matched);
    Expect("types kept", read && back.types.size() == 4 && back.types[1].members.size() == 3 &&
                             back.types[1].members[2].bitfield && back.types[1].members[2].bitLength == 5 &&
                             back.types[1].members[0].baseType == 0);
    Expect("choices kept", read && back.choices[1].equals == std::vector<uint32_t>{2} && back.choices[1].copies == 3);
    Expect("64-bit enum values kept", read && back.enums[0].values[2].second == -5000000000LL);

    std::string bytes = ReadAll(path);
    std::wstring bad = dir + L"bad.dk2sym";
    WriteAll(bad, bytes.substr(0, bytes.size() - 3));
    Expect("truncated file refused", !symbolpack::Read(bad, &back, &error));
    Expect("refused read leaves an empty pack", back.symbols.empty() && back.strings.empty());
    WriteAll(bad, bytes + "x");
    Expect("trailing bytes refused", !symbolpack::Read(bad, &back, &error));
    std::string magic = bytes;
    magic[0] = 'X';
    WriteAll(bad, magic);
    Expect("foreign file refused", !symbolpack::Read(bad, &back, &error));
    std::string version = bytes;
    version[8] = 99;
    WriteAll(bad, version);
    Expect("other format version refused",
           !symbolpack::Read(bad, &back, &error) && error.find("format") != std::string::npos);

    // a string index past the table
    symbolpack::Pack broken = MakePack(exe);
    broken.symbols[0].name = 100000;
    symbolpack::Write(broken, bad, &error);
    Expect("bad string index refused", !symbolpack::Read(bad, &back, &error));
    broken = MakePack(exe);
    broken.choices[1].chosen = 99;
    symbolpack::Write(broken, bad, &error);
    Expect("bad type index refused", !symbolpack::Read(bad, &back, &error));
    broken = MakePack(exe);
    broken.symbols[0].rva = broken.sizeOfImage;
    symbolpack::Write(broken, bad, &error);
    Expect("symbol outside the image refused", !symbolpack::Read(bad, &back, &error));
    broken = MakePack(exe);
    broken.decorated[0].rva = broken.sizeOfImage + 16;
    symbolpack::Write(broken, bad, &error);
    Expect("decorated name outside the image refused", !symbolpack::Read(bad, &back, &error));
    broken = MakePack(exe);
    broken.picks[0].rva = 0xFFFFFFFF;
    symbolpack::Write(broken, bad, &error);
    Expect("pick outside the image refused", !symbolpack::Read(bad, &back, &error));
    Expect("missing file reported", !symbolpack::Read(dir + L"none.dk2sym", &back, &error) && error == "not found");

    GUID g = {0x12345678, 0x9ABC, 0xDEF0, {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x08}}; // made up
    Expect("identity string", symbolpack::IdentityString(g, 2) == "123456789ABCDEF01122334455667708-2");
    Expect("file name", symbolpack::FileName(g, 2) == L"dk2ml-symbols-123456789ABCDEF01122334455667708-2.dk2sym");
}

void TestLookups(const std::wstring& dir, HMODULE exe)
{
    symbolpack::Pack p = MakePack(exe);
    std::string error;

    // a pack for another build next to it must not load
    symbolpack::Pack foreign = p;
    foreign.timeDateStamp ^= 1;
    std::wstring name = symbolpack::FileName(p.guid, p.age);
    symbolpack::Write(foreign, dir + name, &error);
    Expect("pack for another build refused", !PackSymbols_Init(dir, exe));

    symbolpack::Write(p, dir + name, &error);
    Expect("pack for this build loads", PackSymbols_Init(dir, exe));

    auto* base = reinterpret_cast<char*>(exe);
    Expect("plain name", PackSymbols_Resolve("Thing::Run") == base + 0x1000);
    Expect("global", PackSymbols_Resolve("g_thing") == base + 0x2000);
    Expect("overloaded name: SymFromName's pick", PackSymbols_Resolve("Thing::Get") == base + 0x1200);
    Expect("decorated name picks the overload", PackSymbols_Resolve("?Get@Thing@@QEAAHH@Z") == base + 0x1300);
    Expect("unknown name", PackSymbols_Resolve("Thing::Nope") == nullptr);
    Expect("unknown decorated name", PackSymbols_Resolve("?Nope@@YAXXZ") == nullptr);

    std::vector<std::string> folded = PackSymbols_NamesAt(base + 0x1100);
    Expect("folded code: function record first, then publics",
           folded == std::vector<std::string>{"Thing::Stop", "Other::Stop"});
    Expect("names at a function", PackSymbols_NamesAt(base + 0x1000) == std::vector<std::string>{"Thing::Run"});
    Expect("no names mid-function", PackSymbols_NamesAt(base + 0x1001).empty());
    Expect("outside the image", PackSymbols_NamesAt(base - 16).empty());

    char buf[64];
    Expect("crash name inside a function",
           PackSymbols_DescribeTry(reinterpret_cast<uintptr_t>(base + 0x1010), buf, sizeof(buf)) &&
               strcmp(buf, "Thing::Run+0x10") == 0);
    Expect("crash name truncates",
           PackSymbols_DescribeTry(reinterpret_cast<uintptr_t>(base + 0x1010), buf, 6) && strcmp(buf, "Thing") == 0);
    Expect("crash name before any symbol",
           !PackSymbols_DescribeTry(reinterpret_cast<uintptr_t>(base + 0x10), buf, sizeof(buf)));

    Expect("field", PackSymbols_FieldOffset("Thing", "b") == 12);
    Expect("field of a base class", PackSymbols_FieldOffset("Thing", "a") == 0);
    Expect("bitfield: its storage's offset", PackSymbols_FieldOffset("Thing", "flags") == 8);
    Expect("unknown field", PackSymbols_FieldOffset("Thing", "nope") == -1);
    Expect("unknown type", PackSymbols_FieldOffset("Nope", "b") == -1);
    Expect("size: the chosen copy", PackSymbols_TypeSize("Thing") == 16);
    Expect("size of a base", PackSymbols_TypeSize("Base") == 8);

    int64_t v = 0;
    Expect("enum value", PackSymbols_EnumValue("Color", "GREEN", &v) && v == 1);
    Expect("64-bit enum value", PackSymbols_EnumValue("Color", "BIG", &v) && v == -5000000000LL);
    Expect("unknown enumerator", !PackSymbols_EnumValue("Color", "BLUE", &v));
    Expect("enum without values", !PackSymbols_EnumValue("Unread", "X", &v));

    std::vector<FoundSymbol> found = PackSymbols_Find("thing::*", 100);
    bool foundGet = false, foundRun = false;
    for (const auto& f : found) {
        if (f.name == "Thing::Get" && f.address == reinterpret_cast<uint64_t>(base + 0x1300)) {
            foundGet = f.decorated == "?Get@Thing@@QEAAHH@Z" && f.kind == FoundSymbol::Function;
        }
        if (f.name == "Thing::Run") {
            foundRun = f.kind == FoundSymbol::Function; // the public record merges into the function's
        }
    }
    Expect("explorer: case-insensitive mask, decorated overloads", found.size() == 4 && foundGet);
    Expect("explorer: public merged into the function record", foundRun);
    Expect("explorer: limit", PackSymbols_Find("*", 1).size() == 2); // stops past the limit
    std::vector<std::string> types = PackSymbols_FindTypes("*");
    Expect("explorer: type names once, enums marked",
           types == std::vector<std::string>{"Base", "Thing", "enum Color", "enum Unread"});

    std::vector<TypeMember> members;
    uint64_t size = 0;
    int others = 0;
    Expect("describe type", PackSymbols_DescribeType("Thing", &members, &size, &others) && size == 16 && others == 2 &&
                                members.size() == 3 && members[1].name == "flags" && members[2].name == "b" &&
                                members[0].base);
    std::vector<std::pair<std::string, int64_t>> values;
    Expect("list enum", PackSymbols_EnumList("Color", &values) && values.size() == 3 && values[0].first == "RED");

    Expect("init again: no duplicated names",
           PackSymbols_Init(dir, exe) && PackSymbols_NamesAt(base + 0x1100).size() == 2);
}

// The loader's entry points (Symbols_*): with DK2ML_SYMBOLS=pack, Symbols_Init skips this exe's own PDB and answers
// from the pack in dir, as the loader does when a game build has no PDB.
void TestDispatch(const std::wstring& dir, HMODULE exe)
{
    SetEnvironmentVariableW(L"DK2ML_SYMBOLS", L"pack");
    bool init = Symbols_Init(dir, exe);
    SetEnvironmentVariableW(L"DK2ML_SYMBOLS", nullptr);
    Expect("Symbols_Init reads the pack", init && Symbols_FromPack());

    auto* base = reinterpret_cast<char*>(exe);
    Expect("Symbols_Resolve", Symbols_Resolve("Thing::Run") == base + 0x1000);
    Expect("Symbols_Resolve, decorated", Symbols_Resolve("?Get@Thing@@QEAAHH@Z") == base + 0x1300);
    Expect("Symbols_Resolve(NULL)", Symbols_Resolve(nullptr) == nullptr);
    Expect("Symbols_FieldOffset through a base", Symbols_FieldOffset("Thing", "a") == 0);
    Expect("Symbols_FieldOffset", Symbols_FieldOffset("Thing", "b") == 12);
    Expect("Symbols_TypeSize", Symbols_TypeSize("Thing") == 16);
    int64_t v = 0;
    Expect("Symbols_EnumValue", Symbols_EnumValue("Color", "GREEN", &v) && v == 1);
    Expect("Symbols_NameAt", Symbols_NameAt(base + 0x1000) == "Thing::Run");
    Expect("Symbols_WarnIfShared counts folded names", Symbols_WarnIfShared(base + 0x1100, "test") == 2);
    Expect("Symbols_WarnIfShared on a single function", Symbols_WarnIfShared(base + 0x1000, "test") == 1);
    char buf[64];
    Expect("Symbols_DescribeTry", Symbols_DescribeTry(reinterpret_cast<uintptr_t>(base + 0x1004), buf, sizeof(buf)) &&
                                      strcmp(buf, "Thing::Run+0x4") == 0);
    Expect("Symbols_Find", Symbols_Find("g_*", 10).size() == 1);
    Expect("Symbols_FindTypes", Symbols_FindTypes("*").size() == 4); // Base, Thing, enum Color, enum Unread
    std::vector<TypeMember> members;
    uint64_t size = 0;
    int others = 0;
    Expect("Symbols_DescribeType", Symbols_DescribeType("Base", &members, &size, &others) && size == 8);
    std::vector<std::pair<std::string, int64_t>> values;
    Expect("Symbols_EnumList", Symbols_EnumList("Color", &values) && values.size() == 3);
    Expect("Symbols_CheckIndex: no PDB index to check", Symbols_CheckIndex({}, 1) == -1);
}

} // namespace

int wmain()
{
    LogOpen(L"symbolpacktest.log");
    LogEchoToStdout(false);
    HMODULE exe = GetModuleHandleW(nullptr);
    GUID guid;
    uint32_t age, stamp, size;
    if (!symbolpack::ImageIdentity(exe, &guid, &age, &stamp, &size)) {
        printf("this exe has no CodeView record (link it with /DEBUG)\n");
        return 1;
    }

    std::wstring dir = TempDir();
    TestFormat(dir, exe);
    TestLookups(dir, exe);
    TestDispatch(dir, exe);

    for (const wchar_t* f : {L"roundtrip.dk2sym", L"bad.dk2sym"}) {
        DeleteFileW((dir + f).c_str());
    }
    DeleteFileW((dir + symbolpack::FileName(guid, age)).c_str());
    RemoveDirectoryW(dir.c_str());

    printf(g_failures ? "%d FAILED\n" : "all passed\n", g_failures);
    return g_failures ? 1 : 0;
}

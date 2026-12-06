// loader/core/PdbReader.cpp on this exe's own PDB: the MSF/DBI/TPI/CodeView reader must produce the same pack
// Symbols_WritePack would, so the pack backend resolves functions, globals, inheritance, bitfields, nested types
// and enums. Linked with /DEBUG and compiled /Z7 so the PDB is beside the exe, as the game's is.
#include "../loader/Loader.h"
#include "../loader/core/PdbReader.h"
#include "../loader/core/SymbolPack.h"
#include "../loader/core/SymbolsInternal.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace {

int g_failures = 0;

void Expect(const char* test, bool ok)
{
    printf("%-58s %s\n", test, ok ? "ok" : "FAILED");
    if (!ok) {
        ++g_failures;
    }
}

template <typename T> int OffsetOf(char* base, T& field)
{
    return static_cast<int>(reinterpret_cast<char*>(&field) - base);
}

} // namespace

enum class PdbTestColor { Red = 3, Green = 5 };

struct PdbTestBase {
    virtual ~PdbTestBase();
    int baseField = 0;
};

PdbTestBase::~PdbTestBase() = default;

struct PdbTestOuter {
    struct Inner {
        int v = 0;
        int pad = 0;
        double d = 0;
    };
    Inner inner;
    PdbTestBase* base = nullptr;
};

struct PdbTestDerived : PdbTestBase {
    int derivedField = 0;
    unsigned flagA : 3;
    unsigned flagB : 5;
    PdbTestOuter::Inner inner;
    const char* label = nullptr;

    __declspec(noinline) virtual int Get() const;
};

int PdbTestDerived::Get() const
{
    return baseField + derivedField;
}

volatile int pdbtest_counter = 42;
static int pdbtest_file_static = 7;
volatile PdbTestColor pdbtest_color = PdbTestColor::Green;

__declspec(dllexport) __declspec(noinline) int PdbTestAdd(int a, int b)
{
    return a + b;
}

int wmain()
{
    LogOpen(L"pdbreadertest.log");
    LogEchoToStdout(false);

    HMODULE exe = GetModuleHandleW(nullptr);
    GUID guid = {};
    uint32_t age = 0, stamp = 0, size = 0;
    if (!symbolpack::ImageIdentity(exe, &guid, &age, &stamp, &size)) {
        printf("this exe has no CodeView record (link it with /DEBUG)\n");
        return 1;
    }

    symbolpack::Pack pack;
    std::wstring usedPath;
    std::string error;
    bool loaded = pdbreader::Load(L"", exe, &pack, &usedPath, &error);
    Expect("native reader loads this exe's PDB", loaded);
    if (!loaded) {
        printf("  %s\n", error.c_str());
        return 1;
    }
    Expect("pack identity matches the exe", memcmp(&pack.guid, &guid, sizeof(GUID)) == 0 && pack.age == age &&
                                                pack.timeDateStamp == stamp && pack.sizeOfImage == size);
    Expect("pack has symbols and types", !pack.symbols.empty() && !pack.types.empty() && !pack.choices.empty());

    Expect("pack backend init from the native pack", PackSymbols_InitFromPack(std::move(pack), exe));

    void* add = PackSymbols_Resolve("PdbTestAdd");
    Expect("resolve plain function", add != nullptr);
    Expect("resolve decorated function", PackSymbols_Resolve("?PdbTestAdd@@YAHHH@Z") == add);
    bool named = false;
    for (const std::string& name : PackSymbols_NamesAt(add)) {
        named = named || name == "PdbTestAdd";
    }
    Expect("name at the function", named);

    Expect("resolve global", PackSymbols_Resolve("pdbtest_counter") ==
                                  reinterpret_cast<void*>(const_cast<int*>(&pdbtest_counter)));
    Expect("resolve file-static global", PackSymbols_Resolve("pdbtest_file_static") ==
                                              reinterpret_cast<void*>(&pdbtest_file_static));

    PdbTestDerived derived;
    derived.baseField = 7;
    derived.derivedField = 5;
    derived.flagA = 1;
    derived.flagB = 2;
    derived.inner.v = 11;
    derived.label = "pdbtest";
    if (derived.Get() != 12) {
        printf("the test's own method is broken\n");
        return 1;
    }
    char* derivedBase = reinterpret_cast<char*>(&derived);

    Expect("type size (derived)", PackSymbols_TypeSize("PdbTestDerived") == sizeof(PdbTestDerived));
    Expect("field in base class", PackSymbols_FieldOffset("PdbTestDerived", "baseField") ==
                                       OffsetOf(derivedBase, derived.baseField));
    Expect("field in derived class", PackSymbols_FieldOffset("PdbTestDerived", "derivedField") ==
                                         OffsetOf(derivedBase, derived.derivedField));
    Expect("bitfield storage unit",
           PackSymbols_FieldOffset("PdbTestDerived", "flagA") ==
               OffsetOf(derivedBase, derived.derivedField) + static_cast<int>(sizeof(int)));

    PdbTestOuter outer;
    char* outerBase = reinterpret_cast<char*>(&outer);
    Expect("nested type size", PackSymbols_TypeSize("PdbTestOuter::Inner") == sizeof(PdbTestOuter::Inner));
    Expect("member of nested type", PackSymbols_FieldOffset("PdbTestDerived", "inner") ==
                                         OffsetOf(derivedBase, derived.inner));
    Expect("field of nested member type", PackSymbols_FieldOffset("PdbTestOuter::Inner", "d") ==
                                              OffsetOf(outerBase, outer.inner.d));

    int64_t color = 0;
    Expect("enum value", PackSymbols_EnumValue("PdbTestColor", "Green", &color) && color == 5);
    std::vector<std::pair<std::string, int64_t>> values;
    Expect("enum list", PackSymbols_EnumList("PdbTestColor", &values) && values.size() == 2 &&
                            values[0].first == "Red" && values[0].second == 3);

    std::vector<TypeMember> members;
    uint64_t typeSize = 0;
    int otherCopies = 0;
    Expect("describe derived type",
           PackSymbols_DescribeType("PdbTestDerived", &members, &typeSize, &otherCopies) &&
               typeSize == sizeof(PdbTestDerived));
    bool sawBase = false, sawBitfield = false;
    for (const TypeMember& m : members) {
        sawBase = sawBase || m.base;
        sawBitfield = sawBitfield || (m.name == "flagA" && m.bitfield);
    }
    Expect("described members include base and bitfield", sawBase && sawBitfield);

    printf(g_failures ? "%d FAILED\n" : "all passed\n", g_failures);
    return g_failures ? 1 : 0;
}

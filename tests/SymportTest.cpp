// tools/SymPort.cpp without the game: a pack from sample_v1.dll's PDB (Symbols_WritePack, as symtest --write-pack),
// carried to sample_v2.dll by symport.exe, checked against v2's truth (its exports, and the layout tests/symport/
// Sample.cpp gives it): unchanged and changed functions placed, a removed one left out, globals placed past an
// inserted one, a class member's move found from its methods.
#include "../loader/Loader.h"
#include "../loader/core/SymbolPack.h"

#include <cstdio>
#include <map>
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

std::wstring ExeDir()
{
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring dir = path;
    return dir.substr(0, dir.find_last_of(L'\\') + 1);
}

int Run(const std::wstring& commandLine)
{
    std::wstring cmd = commandLine;
    STARTUPINFOW si = {sizeof(si)};
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        return -1;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return static_cast<int>(code);
}

struct Placed {
    uint32_t rva = 0;
    symbolpack::Status status = symbolpack::Exact;
};

// plain name -> its first record
std::map<std::string, Placed> ByName(const symbolpack::Pack& p)
{
    std::map<std::string, Placed> names;
    for (const auto& s : p.symbols) {
        names.emplace(p.strings[s.name], Placed{s.rva, s.status});
    }
    return names;
}

int32_t FieldOffset(const symbolpack::Pack& p, const char* type, const char* field)
{
    for (const auto& c : p.choices) {
        if (p.strings[c.name] != type) {
            continue;
        }
        for (const auto& m : p.types[c.chosen].members) {
            if (m.tag == symbolpack::Data && p.strings[m.name] == field) {
                return m.offset;
            }
        }
    }
    return -1;
}

uint64_t TypeSize(const symbolpack::Pack& p, const char* type)
{
    for (const auto& c : p.choices) {
        if (p.strings[c.name] == type) {
            return p.types[c.chosen].size;
        }
    }
    return 0;
}

uint32_t ExportRva(HMODULE m, const char* name)
{
    auto* p = reinterpret_cast<char*>(GetProcAddress(m, name));
    return p ? static_cast<uint32_t>(p - reinterpret_cast<char*>(m)) : 0;
}

} // namespace

int wmain()
{
    std::wstring dir = ExeDir();
    std::wstring v1 = dir + L"sample_v1.dll", v2 = dir + L"sample_v2.dll";
    std::wstring oldPack = dir + L"symporttest_v1.dk2sym", newPack = dir + L"symporttest_v2.dk2sym";

    LogOpen(dir + L"symporttest.log");
    RealDbghelp_Load();
    HMODULE m1 = LoadLibraryExW(v1.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
    HMODULE m2 = LoadLibraryExW(v2.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
    if (!m1 || !m2) {
        printf("cannot map sample_v1.dll / sample_v2.dll (build them)\n");
        return 1;
    }

    // the old build's pack, from its PDB
    Expect("v1's PDB loads", Symbols_Init(dir, m1) && !Symbols_FromPack());
    std::string summary;
    Expect("pack written from v1's PDB", Symbols_WritePack(oldPack, &summary));

    // symport to v2: exit 0 (no --used)
    int code = Run(L"\"" + dir + L"symport.exe\" \"" + v1 + L"\" \"" + oldPack + L"\" \"" + v2 + L"\" \"" + newPack +
                   L"\" --report \"" + dir + L"symporttest.report.txt\"");
    Expect("symport ran", code == 0);

    symbolpack::Pack p;
    std::string error;
    bool read = symbolpack::Read(newPack, &p, &error);
    Expect("new pack reads", read);
    GUID guid;
    uint32_t age = 0, stamp = 0, size = 0;
    symbolpack::ImageIdentity(m2, &guid, &age, &stamp, &size);
    Expect("new pack describes v2",
           read && memcmp(&guid, &p.guid, sizeof(GUID)) == 0 && p.age == age && p.timeDateStamp == stamp);

    auto names = ByName(p);
    auto placed = [&](const char* name, const char* exportName) {
        auto it = names.find(name);
        return it != names.end() && it->second.rva == ExportRva(m2, exportName);
    };
    Expect("unchanged function at its new address", placed("SampleSame", "SampleSame"));
    Expect("unchanged function marked identical",
           names.count("SampleSame") && names["SampleSame"].status == symbolpack::Exact);
    Expect("changed function at its new address", placed("SampleChanged", "SampleChanged"));
    Expect("caller of changed code at its new address", placed("SampleWidget", "SampleWidget"));
    Expect("removed function left out", !names.count("SampleRemoved"));
    Expect("global before the inserted one", placed("g_sampleCounter", "g_sampleCounter"));
    Expect("global past the inserted one", placed("g_sampleTable", "g_sampleTable"));
    Expect("nothing placed at the inserted function", [&] {
        uint32_t inserted = ExportRva(m2, "SampleNew");
        for (const auto& s : p.symbols) {
            if (s.rva == inserted) {
                return false;
            }
        }
        return inserted != 0;
    }());

    // Widget: v2 inserts an int after a; Sum and Bump read b and c
    Expect("member before the insertion stays", FieldOffset(p, "Widget", "a") == 0);
    Expect("member after the insertion moves (b 4 -> 8)", FieldOffset(p, "Widget", "b") == 8);
    Expect("member after the insertion moves (c 8 -> 12)", FieldOffset(p, "Widget", "c") == 12);
    Expect("size grows with the evidence at the end (12 -> 16)", TypeSize(p, "Widget") == 16);

    // Gadget: v2 inserts 8 bytes after head; mid has evidence, tail (40 -> 48) is past its reach and dropped
    Expect("member with evidence moves (Gadget::mid 4 -> 12)", FieldOffset(p, "Gadget", "mid") == 12);
    Expect("member without evidence dropped (Gadget::tail)", FieldOffset(p, "Gadget", "tail") == -1);

    // a fixes line brings a dropped member back at the hand-checked offset; one naming no member is reported ignored
    std::wstring fixes = dir + L"symporttest.fixes.txt", fixedPack = dir + L"symporttest_v2fixed.dk2sym";
    std::wstring fixedReport = dir + L"symporttest_fixed.report.txt";
    if (FILE* f = _wfopen(fixes.c_str(), L"w")) {
        fputs("Gadget\ttail\t48\nGadget\tbogus\t4\n", f);
        fclose(f);
    }
    code = Run(L"\"" + dir + L"symport.exe\" \"" + v1 + L"\" \"" + oldPack + L"\" \"" + v2 + L"\" \"" + fixedPack +
               L"\" --report \"" + fixedReport + L"\" --fixes \"" + fixes + L"\"");
    symbolpack::Pack fixed;
    bool fixedRead = code == 0 && symbolpack::Read(fixedPack, &fixed, &error);
    Expect("fixes: dropped member restored (Gadget::tail at 48)",
           fixedRead && FieldOffset(fixed, "Gadget", "tail") == 48);
    Expect("fixes: other members unchanged (Gadget::mid at 12)",
           fixedRead && FieldOffset(fixed, "Gadget", "mid") == 12);
    std::string reportText;
    if (FILE* f = _wfopen(fixedReport.c_str(), L"rb")) {
        char buf[4096];
        for (size_t n; (n = fread(buf, 1, sizeof(buf), f)) > 0;) {
            reportText.append(buf, n);
        }
        fclose(f);
    }
    Expect("fixes: a line naming no member is reported ignored",
           reportText.find("layout fix ignored (no member Gadget::bogus)") != std::string::npos);

    // a ported pack ported again: the provenance names the chain once ("... to build <v2> to build <v2>")
    std::wstring chainPack = dir + L"symporttest_v2b.dk2sym";
    code = Run(L"\"" + dir + L"symport.exe\" \"" + v2 + L"\" \"" + newPack + L"\" \"" + v2 + L"\" \"" + chainPack +
               L"\" --report \"" + dir + L"symporttest_chain.report.txt\"");
    symbolpack::Pack chain;
    bool chainRead = code == 0 && symbolpack::Read(chainPack, &chain, &error);
    auto count = [](const std::string& s, const std::string& what) {
        size_t n = 0;
        for (size_t at = s.find(what); at != std::string::npos; at = s.find(what, at + what.size())) {
            ++n;
        }
        return n;
    };
    Expect("chained port: source says \"ported by symport from\" once",
           chainRead && chain.source.rfind("ported by symport from ", 0) == 0 &&
               count(chain.source, "ported by symport from ") == 1 && count(chain.source, " to build ") == 2);

    if (!g_failures) { // kept for a look when something failed
        DeleteFileW(oldPack.c_str());
        DeleteFileW(newPack.c_str());
        DeleteFileW(chainPack.c_str());
        DeleteFileW(fixedPack.c_str());
        DeleteFileW(fixes.c_str());
    }
    printf(g_failures ? "%d FAILED\n" : "all passed\n", g_failures);
    return g_failures ? 1 : 0;
}

#pragma once
// A symbol pack: what the loader reads from DoorKickers2.pdb (names, layouts, enums), saved per exe build. The loader
// falls back to it when the build's PDB is missing (game updates stopped shipping one). symtest --write-pack makes one
// from a PDB; symport carries one from an old exe to a new one. Only the loader repo's symbols\ keeps packs in git
// (the ones the release ships); plugin repos never commit them (R25).

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace symbolpack {

// How a ported entry was placed. From a PDB, everything is Exact.
enum Status : uint8_t {
    Exact = 0, // the PDB's, or the same normalized code in the new build
    Matched = 1, // by references, call order, vtable slot or strings (symport)
};

enum Kind : uint8_t { Function = 0, Global = 1, Public = 2 };

// One record of dbghelp's SymEnumSymbols("*"), in its order. Plain names: undecorated (SYMOPT_UNDNAME).
struct Symbol {
    uint32_t name; // string table
    uint32_t rva;
    uint32_t size; // functions; 0 if unknown
    Kind kind;
    Status status;
};

// A public's decorated name (SYMOPT_PUBLICS_ONLY without SYMOPT_UNDNAME), with UnDecorateSymbolName's NAME_ONLY
// form, so the explorer can pair overloads without dbghelp.
struct Decorated {
    uint32_t name;
    uint32_t plain;
    uint32_t rva;
    Status status;
};

// SymFromName's pick for a plain name (several functions can share one).
struct Pick {
    uint32_t name;
    uint32_t rva;
};

enum MemberTag : uint8_t { Data = 0, Base = 1, VTable = 2 };

// A non-static data member, base class or vtable pointer, in dbghelp's child order.
struct Member {
    uint32_t name; // "" for bases and vtable pointers
    uint32_t type; // the type's spelled-out name
    int32_t offset;
    uint64_t size;
    MemberTag tag;
    bool bitfield;
    uint32_t bitPosition, bitLength;
    int32_t baseType; // Base: index into types; else -1
};

enum TypeStatus : uint8_t {
    FromPdb = 0,
    Copied = 1, // ported unchanged: no evidence it moved, not proven either
    Changed = 2, // ported with changes: offsets the class's code shows moved, or symport --fixes
    Verified = 3, // ported unchanged, and the class's code agrees
};

// One copy of a struct/class/union. The PDB has several copies of many (32-bit layouts too).
struct Type {
    uint32_t name;
    uint64_t size;
    TypeStatus status;
    std::vector<Member> members;
};

// ChooseType's result for a name: the copy that fits this build, and the copies that fit as well.
struct TypeChoice {
    uint32_t name;
    uint32_t chosen; // index into types
    std::vector<uint32_t> equals;
    uint32_t copies; // all copies with this name
};

struct Enum {
    uint32_t name;
    std::vector<std::pair<uint32_t, int64_t>> values;
};

struct Pack {
    // the exe it describes (its CodeView record)
    GUID guid = {};
    uint32_t age = 0;
    uint32_t timeDateStamp = 0;
    uint32_t sizeOfImage = 0;
    std::string source; // where it came from, for the log

    std::vector<std::string> strings;
    std::vector<Symbol> symbols;
    std::vector<Decorated> decorated;
    std::vector<Pick> picks;
    std::vector<Type> types;
    std::vector<TypeChoice> choices;
    std::vector<uint32_t> enumNames; // every enum's name (explorer), whether or not values were read
    std::vector<Enum> enums;

    const char* str(uint32_t i) const { return i < strings.size() ? strings[i].c_str() : ""; }
};

// Deduplicates strings while a pack is built.
class StringTable {
  public:
    explicit StringTable(Pack& pack);
    uint32_t operator()(const std::string& s);

  private:
    Pack& pack_;
    std::unordered_map<std::string, uint32_t> index_;
};

bool Write(const Pack& pack, const std::wstring& path, std::string* error);
bool Read(const std::wstring& path, Pack* pack, std::string* error);

// The CodeView record of a PE image mapped as an image (the running exe, LoadLibraryEx). false if it has none.
bool ImageIdentity(const void* imageBase, GUID* guid, uint32_t* age, uint32_t* timeDateStamp, uint32_t* sizeOfImage);

// The PDB path stored in that CodeView record (the build machine's path; it may not exist here). false if none.
bool ImagePdbPath(const void* imageBase, std::wstring* path);

// "<GUID as 32 hex digits>-<age>", e.g. "123456789ABCDEF01122334455667708-2"
std::string IdentityString(const GUID& guid, uint32_t age);

// dk2ml-symbols-<identity>.dk2sym
std::wstring FileName(const GUID& guid, uint32_t age);

} // namespace symbolpack

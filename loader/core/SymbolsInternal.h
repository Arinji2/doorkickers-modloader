#pragma once
// Shared by the two symbol backends: Symbols.cpp (DoorKickers2.pdb via dbghelp) and SymbolsPack.cpp (a symbol pack,
// when the build's PDB is missing). Same answers, same warnings: plugins and symtest can't tell them apart.
#include "Loader.h"

#include <cstdint>
#include <string>
#include <vector>

namespace symbols_detail {

constexpr size_t kMaxListedNames = 8; // per warning, then "..."

bool FirstReport(const std::string& key); // warnings are logged once per key; callers hold their backend's lock
std::string Hex(uint64_t v);
bool WildcardMatch(const char* pattern, const char* text); // '*', '?', case-insensitive
std::string JoinNames(const std::vector<std::string>& names); // up to kMaxListedNames, then ", ..."

// the plugin-facing warnings
void WarnOverloaded(const char* name, const std::vector<uint64_t>& addresses, uint64_t chosen);
void WarnBitfield(const char* typeName, const char* fieldName, uint32_t position, uint64_t length, int32_t offset);
void WarnLayoutCopies(const char* typeName, const char* fieldName, int32_t offset, const std::string& others);
void WarnSizeCopies(const char* typeName, uint64_t size, const std::string& others);
void WarnFolded(const char* who, uint64_t address, const std::vector<std::string>& names);

} // namespace symbols_detail

// --- SymbolsPack.cpp: the same lookups from a pack ---
// Loads <dir>\dk2ml-symbols-<exe's CodeView id>.dk2sym; logs why not. Not thread safe; the rest are.
bool PackSymbols_Init(const std::wstring& dir, HMODULE exe);

// Uses a pack already in memory (the native PDB reader's result) for this exe. Validates its identity first.
// Not thread safe.
namespace symbolpack {
struct Pack;
}
bool PackSymbols_InitFromPack(symbolpack::Pack&& pack, HMODULE exe);
// A copy of the pack in use (for Symbols_WritePack of a native-read PDB). false if no pack is loaded.
bool PackSymbols_CopyPack(symbolpack::Pack* out);
void* PackSymbols_Resolve(const char* name);
int32_t PackSymbols_FieldOffset(const char* typeName, const char* fieldName);
uint32_t PackSymbols_TypeSize(const char* typeName);
bool PackSymbols_EnumValue(const char* enumType, const char* name, int64_t* out);
std::vector<std::string> PackSymbols_NamesAt(void* address);
bool PackSymbols_DescribeTry(uintptr_t address, char* out, size_t size);
std::vector<FoundSymbol> PackSymbols_Find(const char* mask, size_t limit);
std::vector<std::string> PackSymbols_FindTypes(const char* mask);
bool PackSymbols_DescribeType(const char* typeName, std::vector<TypeMember>* members, uint64_t* size, int* otherCopies);
bool PackSymbols_EnumList(const char* enumType, std::vector<std::pair<std::string, int64_t>>* values);

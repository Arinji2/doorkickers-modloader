#pragma once
// DoorKickers2.pdb, read directly: MSF/PDB 7.0, CodeView symbols and types, without dbghelp. Wine's dbghelp loads the
// PDB but its type reader drops base classes, vtable pointers and some child records (msc.c FIXMEs), so layouts
// resolve wrongly there. The reader produces the same in-memory symbol pack the pack backend already answers from
// (core/SymbolPack.h), so both platforms share one lookup implementation.
#include "core/SymbolPack.h"

#include <string>

namespace pdbreader {

// True under Wine/Proton (ntdll exports wine_get_version).
bool IsWine();

// Locates the PDB for exe: the game folder's <exe name>.pdb first, then the exe's CodeView path. Empty on failure.
bool Find(const std::wstring& gameDir, HMODULE exe, std::wstring* path, std::string* error);

// Reads path and validates its GUID/age against imageBase's CodeView record. Fills pack (RVA-based, as a .dk2sym).
bool Read(const std::wstring& path, const void* imageBase, symbolpack::Pack* pack, std::string* error);

// Find + Read. usedPath is the file that was read.
bool Load(const std::wstring& gameDir, HMODULE exe, symbolpack::Pack* pack, std::wstring* usedPath,
          std::string* error);

} // namespace pdbreader

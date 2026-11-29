# Dev install: copies build\dk2ml.dll and the build\dbghelp.dll stub into the game folder, and the symbol packs in
# symbols\ (the ones the release ships) for game builds that ship without their PDB, removing any other pack from the
# game folder. Plugins install from their own repos; players copy both DLLs from the release zip.
# Uninstall: .\tools\install.ps1 -Uninstall   (or delete dbghelp.dll, dk2ml.dll and dk2ml-symbols-*.dk2sym from the
# game folder)
param(
    [string]$GameDir = 'C:\Program Files (x86)\Steam\steamapps\common\DoorKickers2',
    [switch]$Uninstall
)

$ErrorActionPreference = 'Stop'
$files = 'dbghelp.dll', 'dk2ml.dll'

if (Get-Process DoorKickers2 -ErrorAction SilentlyContinue) { throw 'Close Door Kickers 2 first (its DLLs are locked).' }
if ($Uninstall) {
    Remove-Item ($files | ForEach-Object { Join-Path $GameDir $_ }) -ErrorAction SilentlyContinue
    Remove-Item (Join-Path $GameDir 'dk2ml-symbols-*.dk2sym') -ErrorAction SilentlyContinue
    Write-Host 'Loader removed; the game will start vanilla.'
    return
}
$built = $files | ForEach-Object { Join-Path $PSScriptRoot "..\build\$_" }
if ($built | Where-Object { -not (Test-Path $_) }) { throw 'Build first: .\tools\build.ps1' }

Copy-Item $built $GameDir -Force
$packs = @(Get-ChildItem (Join-Path $PSScriptRoot '..\symbols') -Filter 'dk2ml-symbols-*.dk2sym' -ErrorAction SilentlyContinue)
# packs the release no longer ships (for builds Steam has replaced) only clutter the game folder
Get-ChildItem $GameDir -Filter 'dk2ml-symbols-*.dk2sym' | Where-Object { $packs.Name -notcontains $_.Name } |
    ForEach-Object { Remove-Item $_.FullName; Write-Host "Removed the stale symbol pack $($_.Name)." }
if ($packs) {
    Copy-Item $packs.FullName $GameDir -Force
}
Write-Host "Installed the loader$(if ($packs) { " and $($packs.Count) symbol pack(s)" }) into $GameDir. It logs to $GameDir\dk2ml.log."

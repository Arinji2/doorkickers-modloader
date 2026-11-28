# Checks a symbol pack against the PDB it came from: runs symtest twice per case (DK2ML_SYMBOLS=pdb, then =pack) and
# diffs the output, timestamps and the "symbols loaded" lines aside. Run it after changing Symbols.cpp,
# SymbolsPack.cpp or the pack format. Needs a folder holding DoorKickers2.exe, its PDB and the pack
# (symtest <dir> --write-pack). Game-derived output: keep it local (R25).
# usage: packcheck.ps1 -GameDir <dir> [-Plugins a.dll, b.dll] [-Symtest build\symtest.exe]
param(
    [Parameter(Mandatory)][string]$GameDir,
    [string[]]$Plugins = @(),
    [string]$Symtest
)

$ErrorActionPreference = 'Stop'
if (-not $Symtest) { $Symtest = Join-Path $PSScriptRoot '..\build\symtest.exe' }
$Symtest = (Resolve-Path $Symtest).Path
$GameDir = (Resolve-Path $GameDir).Path

$cases = @(
    , @()
    , @('--find', 'GameClient::*')
    , @('--find', 'GUI::Item::*')
    , @('--find', '*Camera*')
    , @('--find', 'g_p*')
    , @('--find', '*operator*')
    , @('--find', '*vftable*')
    , @('--types', '*GUI*')
    , @('--types', '*Camera*')
    , @('--type', 'GameClient')
    , @('--type', 'Camera')
    , @('--type', 'GUI::Button')
    , @('--type', 'Human_Server')
    , @('--type', 'StaticQueue<Human_Server::sCommand,32>')
    , @('--enum', 'GUI::eAction')
    , @('--enum', 'GUI::eGUIEvent')
)
foreach ($p in $Plugins) { $cases += , @((Resolve-Path $p).Path) }

# symtest writes symtest.log where it runs
$work = Join-Path ([IO.Path]::GetTempPath()) "dk2ml-packcheck-$PID"
New-Item -ItemType Directory -Force $work | Out-Null

function Invoke-Symtest([string]$mode, [string[]]$arguments) {
    $env:DK2ML_SYMBOLS = $mode
    Push-Location $work
    try {
        $out = & $Symtest $GameDir @arguments 2>&1 | ForEach-Object { "$_" }
        $code = $LASTEXITCODE
    } finally {
        Pop-Location
        Remove-Item Env:\DK2ML_SYMBOLS
    }
    $lines = $out | ForEach-Object { $_ -replace '^\[\d\d:\d\d:\d\d\.\d{3}\] ', '' } |
        Where-Object { $_ -notmatch '^\[dk2ml\] (symbols loaded from|symbol index|DK2ML_SYMBOLS=pack)' }
    [pscustomobject]@{ Lines = @($lines); Code = $code }
}

$failed = 0
foreach ($case in $cases) {
    $label = if ($case.Count) { $case -join ' ' } else { '(loader names)' }
    $pdb = Invoke-Symtest 'pdb' $case
    $pack = Invoke-Symtest 'pack' $case
    $diff = Compare-Object $pdb.Lines $pack.Lines -SyncWindow 1000
    if ($diff -or $pdb.Code -ne $pack.Code) {
        $failed++
        Write-Host "DIFFERENT  $label (exit $($pdb.Code) vs $($pack.Code))"
        $diff | Select-Object -First 20 | ForEach-Object {
            $side = if ($_.SideIndicator -eq '<=') { 'pdb ' } else { 'pack' }
            Write-Host "    ${side}: $($_.InputObject)"
        }
    } else {
        Write-Host "same       $label ($($pdb.Lines.Count) lines)"
    }
}
Remove-Item -Recurse -Force $work
if ($failed) {
    Write-Host "$failed case(s) differ"
    exit 1
}
Write-Host 'pack matches the PDB in every case'

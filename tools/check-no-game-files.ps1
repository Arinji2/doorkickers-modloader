# Fails (exit 1) if git tracks game-derived material or big blobs: PDBs, crash dumps, executables, publics dumps,
# anything under re\, or any file over 5 MB (R25). CI runs it; run it before pushing too.
# The one exception: the symbol packs players need (symbols\dk2ml-symbols-<build>.dk2sym, shipped in the player zip;
# up to 32 MB each). Anything else under symbols\ or a pack elsewhere still fails.
# -Staged checks what is staged for the next commit instead of what is tracked.
param([switch]$Staged)

$ErrorActionPreference = 'Stop'
Push-Location (Split-Path $PSScriptRoot -Parent)
try {
    $files = if ($Staged) { git diff --cached --name-only --diff-filter=AM } else { git ls-files }
    if ($LASTEXITCODE -ne 0) { throw 'git failed' }

    $releasedPack = '^symbols/dk2ml-symbols-[0-9A-F]{32}-\d+\.dk2sym$'
    $patterns = '\.(pdb|dk2sym|exe|dll|dmp|zip)$', '(^|/)publics[^/]*\.txt$', '^symbols/', '^re/', '(^|/)DoorKickers2'
    $bad = @()
    foreach ($f in $files) {
        $size = if (Test-Path -LiteralPath $f) { (Get-Item -LiteralPath $f).Length } else { 0 }
        if ($f -cmatch $releasedPack) {
            if ($size -gt 32MB) { $bad += "$f (a symbol pack over 32 MB)" }
        } elseif ($patterns | Where-Object { $f -match $_ }) {
            $bad += "$f (game-derived or binary)"
        } elseif ($size -gt 5MB) {
            $bad += "$f (over 5 MB)"
        }
    }
    if ($bad) {
        $bad | ForEach-Object { Write-Host "not allowed in git: $_" }
        exit 1
    }
    Write-Host "no game files $(if ($Staged) { 'staged' } else { 'tracked' }) ($(@($files).Count) files checked)"
} finally {
    Pop-Location
}

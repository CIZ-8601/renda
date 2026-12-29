# Build renda.exe (requires: winget install zig.zig)
param([string]$out = "$PSScriptRoot\renda.exe")
$ErrorActionPreference = 'Stop'
$zig = (Get-Command zig -ErrorAction SilentlyContinue).Source
if (-not $zig) {
    $zig = Get-ChildItem "$env:LOCALAPPDATA\Microsoft\WinGet\Packages\zig.zig*" -Recurse -Depth 2 -Filter zig.exe |
        Select-Object -First 1 -ExpandProperty FullName
}
if (-not $zig) { throw 'zig not found. Run: winget install zig.zig' }
Push-Location "$PSScriptRoot\src"
try {
    & $zig cc -target x86_64-windows-gnu -std=c11 -Os -s -Wall -Wextra renda.c renda.rc -o $out '-Wl,--subsystem,windows' -luser32 -lshell32 -lgdi32 -ldwmapi -ladvapi32 -limm32
    if ($LASTEXITCODE) { throw "build failed ($LASTEXITCODE)" }
} finally { Pop-Location }
Remove-Item ([IO.Path]::ChangeExtension($out, "pdb")) -ErrorAction SilentlyContinue
Get-Item $out | Select-Object Name, Length

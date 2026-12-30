# Builds build\genie.exe with the portable compiler in tools\.
$ErrorActionPreference = 'Stop'
$bin = Get-ChildItem "$PSScriptRoot\tools\llvm-mingw-*\bin" -Directory | Select-Object -First 1
if (-not $bin) { throw 'No compiler found under tools\. See README.md.' }
$out = "$PSScriptRoot\build"
New-Item -ItemType Directory -Force $out | Out-Null
& "$($bin.FullName)\x86_64-w64-mingw32-windres.exe" -I "$PSScriptRoot\assets" "$PSScriptRoot\assets\genie.rc" -O coff -o "$out\genie.res.o"
if ($LASTEXITCODE) { throw "Resources failed ($LASTEXITCODE)" }
& "$($bin.FullName)\x86_64-w64-mingw32-clang++.exe" -std=c++20 -O2 -Wall -Wextra -Wno-missing-field-initializers -municode -mwindows -static `
    "$PSScriptRoot\src\main.cpp" "$PSScriptRoot\src\ui.cpp" "$PSScriptRoot\src\switcher.cpp" "$out\genie.res.o" -o "$out\genie.exe" `
    -ld3d11 -ldxgi -ldcomp -ld3dcompiler_47 -ldwmapi -lruntimeobject -lole32 -loleaut32 -luuid -lshell32 -luser32 -lgdi32 -luiautomationcore `
    -lcomctl32 -luxtheme -lgdiplus -ladvapi32
if ($LASTEXITCODE) { throw "Build failed ($LASTEXITCODE)" }
Remove-Item "$out\genie.res.o"
Write-Output "Built $out\genie.exe"

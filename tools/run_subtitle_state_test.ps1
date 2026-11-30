$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'find-msvc.ps1')
$toolchain = Find-MsvcToolchain
$vswhereDir = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer"
New-Item -ItemType Directory -Force (Join-Path $PSScriptRoot 'obj') | Out-Null
$batch = Join-Path $PSScriptRoot 'obj\run_subtitle_state_test.cmd'
@"
@echo off
set "PATH=$vswhereDir;%PATH%"
call "$($toolchain.VcVars)" -vcvars_ver=$($toolchain.Version) >nul
if errorlevel 1 exit /b 1
cd /d "$PSScriptRoot"
cl /nologo /EHsc /std:c++20 /utf-8 /I"..\src" /I"..\..\dantto4k\src" subtitle_state_test.cpp ..\src\TtmlAdapter.cpp ..\..\dantto4k\src\ttml\parser.cpp ..\..\dantto4k\src\ttml\resolver.cpp ..\..\dantto4k\src\ttml\style.cpp ..\..\dantto4k\src\pugixml.cpp /Fo:obj\ /Fe:subtitle_state_test.exe
if errorlevel 1 exit /b 1
"$PSScriptRoot\subtitle_state_test.exe"
"@ | Set-Content -LiteralPath $batch -Encoding ascii
& $batch
exit $LASTEXITCODE

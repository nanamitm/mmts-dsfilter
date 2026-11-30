$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'find-msvc.ps1')
$fixture = Join-Path ([IO.Path]::GetTempPath()) ('mmts-toolchain-' + [guid]::NewGuid())
function Add-FixtureFile([string]$Path) {
    New-Item -ItemType Directory -Force (Split-Path -Parent $Path) | Out-Null
    New-Item -ItemType File -Force $Path | Out-Null
}
function Assert([bool]$Condition, [string]$Message) { if (-not $Condition) { throw $Message } }
try {
    $csharp = Join-Path $fixture 'newest-csharp'
    $newCpp = Join-Path $fixture 'newer-without-v143'
    $valid = Join-Path $fixture 'older-v143'
    foreach ($candidate in $csharp, $newCpp, $valid) {
        Add-FixtureFile (Join-Path $candidate 'MSBuild\Current\Bin\amd64\MSBuild.exe')
    }
    foreach ($candidate in $newCpp, $valid) {
        Add-FixtureFile (Join-Path $candidate 'VC\Auxiliary\Build\vcvars64.bat')
        Add-FixtureFile (Join-Path $candidate 'VC\Tools\MSVC\14.51.12345\bin\Hostx64\x64\cl.exe')
        Add-FixtureFile (Join-Path $candidate 'MSBuild\Microsoft\VC\v180\Platforms\x64\PlatformToolsets\v145\Toolset.props')
    }
    Add-FixtureFile (Join-Path $valid 'MSBuild\Microsoft\VC\v180\Platforms\x64\PlatformToolsets\v143\Toolset.props')
    Add-FixtureFile (Join-Path $valid 'VC\Tools\MSVC\14.44.12345\bin\Hostx64\x64\cl.exe')
    Add-FixtureFile (Join-Path $valid 'VC\Tools\MSVC\14.29.12345\bin\Hostx64\x64\cl.exe')
    New-Item -ItemType Directory -Force (Join-Path $valid 'VC\Tools\MSVC\14.49.99999') | Out-Null
    $selected = Find-MsvcToolchain -CandidatePaths @($csharp, $newCpp, $valid)
    Assert ($selected.InstallPath -eq $valid) 'Did not fall back to the older C++ installation'
    Assert ($selected.Version -eq '14.44.12345') 'Selected an incompatible/missing compiler'
    $selected = Find-MsvcToolchain -PlatformToolset v145 -CandidatePaths @($csharp, $newCpp, $valid)
    Assert ($selected.InstallPath -eq $newCpp) 'Did not respect the requested toolset'
    $failed = $false
    try { Find-MsvcToolchain -CandidatePaths @($csharp, $newCpp) | Out-Null } catch { $failed = $true }
    Assert $failed 'Missing v143 must fail with an installation diagnostic'
    Write-Host 'Build toolchain: 4 checks passed'
} finally {
    if ((Split-Path -Parent ([IO.Path]::GetFullPath($fixture))) -ne ([IO.Path]::GetTempPath()).TrimEnd('\')) { throw 'Unsafe fixture path' }
    Remove-Item -LiteralPath $fixture -Recurse -Force
}

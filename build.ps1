param(
    [ValidateSet("Debug", "Release")]
    [string]$Configuration = "Debug",

    [ValidateSet("x64")]
    [string]$Platform = "x64",

    [string]$PlatformToolset = "v143"
)

$ErrorActionPreference = "Stop"

$repoRoot = Split-Path -Parent $MyInvocation.MyCommand.Path
$project = Join-Path $repoRoot "msvc\mmts-dsfilter.vcxproj"

. (Join-Path $repoRoot 'tools\find-msvc.ps1')
$toolchain = Find-MsvcToolchain -PlatformToolset $PlatformToolset
Write-Host "Using $($toolchain.InstallPath), $PlatformToolset / $($toolchain.Version)"
& $toolchain.MSBuild $project `
    /p:Configuration=$Configuration `
    /p:Platform=$Platform `
    /p:PlatformToolset=$PlatformToolset `
    /p:VCToolsVersion=$($toolchain.Version)

if ($LASTEXITCODE -ne 0) {
    exit $LASTEXITCODE
}

$output = Join-Path $repoRoot "msvc\$Platform\$Configuration\mmts-dsfilter.ax"
Write-Host "Built: $output"

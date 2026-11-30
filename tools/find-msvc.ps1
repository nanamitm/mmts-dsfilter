# Shared by the build and regression runners. CandidatePaths allows isolated
# fixtures to exercise mixed Visual Studio installations without running them.
function Find-MsvcToolchain {
    param([string]$PlatformToolset = 'v143', [string[]]$CandidatePaths)
    $ranges = @{
        v141 = @([version]'14.10', [version]'14.20')
        v142 = @([version]'14.20', [version]'14.30')
        v143 = @([version]'14.30', [version]'14.50')
        v145 = @([version]'14.50', [version]'14.60')
    }
    if (-not $ranges.ContainsKey($PlatformToolset)) {
        throw "Unsupported toolset $PlatformToolset; supported: $($ranges.Keys -join ', ')"
    }
    if (-not $PSBoundParameters.ContainsKey('CandidatePaths')) {
        $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
        if (-not (Test-Path -LiteralPath $vswhere)) { throw 'Install Visual Studio C++ Build Tools (vswhere not found).' }
        $CandidatePaths = @(& $vswhere -products * -sort -requires Microsoft.Component.MSBuild Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath)
        if ($LASTEXITCODE -ne 0) { throw "vswhere failed: $LASTEXITCODE" }
    }
    foreach ($candidate in $CandidatePaths) {
        $msbuild = Join-Path $candidate 'MSBuild\Current\Bin\amd64\MSBuild.exe'
        $vcvars = Join-Path $candidate 'VC\Auxiliary\Build\vcvars64.bat'
        $props = @(Get-ChildItem (Join-Path $candidate 'MSBuild\Microsoft\VC') -Directory -ErrorAction SilentlyContinue |
            Where-Object { Test-Path -LiteralPath (Join-Path $_.FullName "Platforms\x64\PlatformToolsets\$PlatformToolset\Toolset.props") })
        if (-not (Test-Path -LiteralPath $msbuild) -or -not (Test-Path -LiteralPath $vcvars) -or $props.Count -eq 0) { continue }
        $compiler = Get-ChildItem (Join-Path $candidate 'VC\Tools\MSVC') -Directory -ErrorAction SilentlyContinue |
            Where-Object {
                $version = $null
                [version]::TryParse($_.Name, [ref]$version) -and
                $version -ge $ranges[$PlatformToolset][0] -and $version -lt $ranges[$PlatformToolset][1] -and
                (Test-Path -LiteralPath (Join-Path $_.FullName 'bin\Hostx64\x64\cl.exe'))
            } | Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1
        if ($compiler) {
            return [pscustomobject]@{ MSBuild = $msbuild; VcVars = $vcvars; Version = $compiler.Name; InstallPath = $candidate }
        }
    }
    throw "No Visual Studio installation has MSBuild and the $PlatformToolset x64 C++ compiler. Install that toolset and Windows SDK via Visual Studio Installer."
}

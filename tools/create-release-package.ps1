param(
    [ValidatePattern('^[A-Za-z0-9][A-Za-z0-9._-]*$')][string]$Version = 'snapshot-local',
    [string]$OutputDirectory = (Join-Path (Split-Path -Parent $PSScriptRoot) 'artifacts'),
    [string]$DanttoRoot = (Join-Path (Split-Path -Parent (Split-Path -Parent $PSScriptRoot)) 'dantto4k')
)
$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
$packageName = "mmts-dsfilter-$Version-x64"
# Older Asio submodule revisions keep the distribution under asio/; newer
# revisions moved those same files to the repository root.
$asioRoot = Join-Path $DanttoRoot 'thirdparty\asio'
if (-not (Test-Path -LiteralPath (Join-Path $asioRoot 'COPYING'))) {
    $asioRoot = Join-Path $asioRoot 'asio'
}
$files = [ordered]@{
    'mmts-dsfilter.ax' = Join-Path $repo 'msvc\x64\Release\mmts-dsfilter.ax'
    'mmts-dsfilter.ini' = Join-Path $repo 'settings\mmts-dsfilter.ini'
    'Install_mmts-dsfilter_64.cmd' = Join-Path $repo 'scripts\Install_mmts-dsfilter_64.cmd'
    'Uninstall_mmts-dsfilter_64.cmd' = Join-Path $repo 'scripts\Uninstall_mmts-dsfilter_64.cmd'
    'README.md' = Join-Path $repo 'README.md'
    'Runtime-Requirements.txt' = Join-Path $repo 'scripts\Runtime-Requirements.txt'
    'LICENSE.txt' = Join-Path $repo 'LICENSE'
    'BaseClasses-LICENSE.txt' = Join-Path $repo 'baseclasses\LICENSE'
    'dantto4k-LICENSE.txt' = Join-Path $DanttoRoot 'LICENSE'
    'Asio-COPYING.txt' = Join-Path $asioRoot 'COPYING'
    'Asio-LICENSE.txt' = Join-Path $asioRoot 'LICENSE_1_0.txt'
    'FFmpeg-NOTICE.txt' = Join-Path $repo 'thirdparty\ffmpeg\NOTICE.txt'
    'FFmpeg-LICENSE.txt' = Join-Path $repo 'thirdparty\ffmpeg\COPYING.LGPLv2.1'
}
foreach ($file in $files.Values) {
    if (-not (Test-Path -LiteralPath $file -PathType Leaf) -or (Get-Item -LiteralPath $file).Length -eq 0) { throw "Missing or empty package input: $file" }
}
# pugixml carries its MIT notice in the compiled source, not a separate file.
$pugi = Get-Content -LiteralPath (Join-Path $DanttoRoot 'src\pugixml.cpp') -Raw
$notice = [regex]::Match($pugi, '(?s)/\*\*\s*\r?\n( \* Copyright \(c\).*?)\*/\s*$')
if (-not $notice.Success -or $notice.Value -notmatch 'Permission is hereby granted' -or $notice.Value -notmatch 'OTHER DEALINGS IN THE SOFTWARE\.') {
    throw 'Cannot extract the complete pugixml MIT license'
}
$pugiLicense = [regex]::Replace($notice.Groups[1].Value, '(?m)^ \* ?', '').Trim()
New-Item -ItemType Directory -Force $OutputDirectory | Out-Null
$staging = Join-Path $OutputDirectory ($packageName + '-' + [guid]::NewGuid())
New-Item -ItemType Directory $staging | Out-Null
$zipPath = Join-Path $OutputDirectory "$packageName.zip"
try {
    foreach ($entry in $files.GetEnumerator()) { Copy-Item -LiteralPath $entry.Value -Destination (Join-Path $staging $entry.Key) }
    $pugiLicense | Set-Content -LiteralPath (Join-Path $staging 'pugixml-LICENSE.txt') -Encoding utf8
    Compress-Archive -Path (Join-Path $staging '*') -DestinationPath $zipPath -Force
    # Verify the archive that will be uploaded, including notices at ZIP root.
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $archive = [IO.Compression.ZipFile]::OpenRead($zipPath)
    try {
        $expected = @($files.Keys) + 'pugixml-LICENSE.txt'
        if ($archive.Entries.Count -ne $expected.Count) { throw 'Unexpected release ZIP contents' }
        foreach ($name in $expected) {
            $entry = $archive.GetEntry($name)
            if (-not $entry -or $entry.Length -eq 0) { throw "Missing/empty ZIP entry: $name" }
        }
    } finally { $archive.Dispose() }
} finally {
    # Only remove our unique staging directory, never the requested output root.
    if ((Split-Path -Parent ([IO.Path]::GetFullPath($staging))) -ne ([IO.Path]::GetFullPath($OutputDirectory)).TrimEnd('\')) { throw 'Unsafe staging path' }
    Remove-Item -LiteralPath $staging -Recurse -Force
}
Write-Host "Verified $($expected.Count) release files: $zipPath"
[pscustomobject]@{ Name = $packageName; ZipPath = [IO.Path]::GetFullPath($zipPath) }

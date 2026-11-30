$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
$fixture = Join-Path ([IO.Path]::GetTempPath()) ('mmts-registration-' + [guid]::NewGuid())
New-Item -ItemType Directory $fixture | Out-Null
$checks = 0
try {
    foreach ($action in 'Install', 'Uninstall') {
        $source = Get-Content -LiteralPath (Join-Path $repo "scripts\${action}_mmts-dsfilter_64.cmd") -Raw
        foreach ($code in 0, 3, 5) {
            # Replace only the invocation and pause in a private copy. Never
            # execute regsvr32 or change any real registration in this test.
            $mock = [regex]::Replace($source, '(?m)^"%regsvr%"[^\r\n]*', "cmd.exe /c exit $code")
            if ($mock -eq $source) { throw 'Could not replace regsvr32 invocation' }
            $withoutPause = $mock.Replace('pause >NUL', 'rem No pause in test')
            if ($withoutPause -eq $mock) { throw 'Could not disable the pause; the test would wait for input' }
            $mock = $withoutPause
            $script = Join-Path $fixture "${action}-${code}.cmd"
            $mock | Set-Content -LiteralPath $script -Encoding ascii
            $output = (& $script 2>&1) -join "`n"
            if ($LASTEXITCODE -ne $code) { throw "$action lost exit code $code" }
            if ($code -eq 0) {
                if ($output -notmatch 'succeeded') { throw 'Missing success message' }
            } elseif ($output -notmatch "exit code: $code" -or $output -notmatch 'Redistributable' -or $output -notmatch 'administrator' -or $output -notmatch 'regsvr32.exe') {
                throw "Missing failure diagnostics: $output"
            }
            ++$checks
        }
    }
    Write-Host "Registration scripts: $checks checks passed (mock commands only)"
} finally {
    if ((Split-Path -Parent ([IO.Path]::GetFullPath($fixture))) -ne ([IO.Path]::GetTempPath()).TrimEnd('\')) { throw 'Unsafe fixture path' }
    Remove-Item -LiteralPath $fixture -Recurse -Force
}
# The mocks exit non-zero by design. Leaving that in $LASTEXITCODE would fail a
# CI step that ends with this script, and any caller that inspects it.
$global:LASTEXITCODE = 0

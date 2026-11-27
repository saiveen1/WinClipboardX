param([string]$InstallPrefix)

$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $PSScriptRoot
& (Join-Path $PSScriptRoot 'ensure-build-env.ps1') release WinClipboardX -FinalizeBuild {
    param($buildDirectory)
    $objdumpEntry = Select-String -LiteralPath (Join-Path $buildDirectory 'CMakeCache.txt') -Pattern '^CMAKE_OBJDUMP:FILEPATH=(.+)$'
    if (-not $objdumpEntry) { throw 'The configured toolchain did not provide objdump for release dependency verification.' }
    $objdump = $objdumpEntry.Matches[0].Groups[1].Value
    $imports = Invoke-BuildCommand 'verify-imports' $objdump @('-p', (Join-Path $buildDirectory 'WinClipboardX.exe')) | Select-String 'DLL Name:'
    if (-not $imports) { throw 'No DLL import table was reported; installation cancelled.' }
    if ($imports -match 'DLL Name:\s*lib(gcc|stdc\+\+|winpthread)\S*\.dll') {
        throw 'Release executable still depends on MinGW runtime DLLs; installation cancelled.'
    }

    $installArgs = @('--install', $buildDirectory, '--component', 'Runtime')
    if ($InstallPrefix) { $installArgs += @('--prefix', $InstallPrefix) }
    Invoke-BuildCommand install $cmake $installArgs

    $app = if ($InstallPrefix) { Join-Path $InstallPrefix 'WinClipboardX.exe' } else { Join-Path $root 'out\release\WinClipboardX.exe' }
    if (-not (Test-Path -LiteralPath $app)) {
        throw "Release executable was not installed: $app"
    }

    Write-Output "Release executable: $app"
}

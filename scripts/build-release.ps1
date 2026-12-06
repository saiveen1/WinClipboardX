[CmdletBinding(DefaultParameterSetName='Install')]
param([Parameter(ParameterSetName='Install')][string]$InstallPrefix,
      [Parameter(Mandatory,ParameterSetName='BuildOnly')][switch]$BuildOnly)

$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $PSScriptRoot
# Both public local build commands publish the same verified executable.
if (!$BuildOnly -and !$InstallPrefix) {
    & (Join-Path $PSScriptRoot 'build-portable.ps1')
    return
}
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

    if ($BuildOnly) { return }
    $installArgs = @('--install', $buildDirectory, '--component', 'Runtime', '--prefix', $InstallPrefix)
    Invoke-BuildCommand install $cmake $installArgs

    $app = Join-Path $InstallPrefix 'WinClipboardX.exe'
    if (-not (Test-Path -LiteralPath $app)) {
        throw "Release executable was not installed: $app"
    }

    Write-Output "Release executable: $app"
}

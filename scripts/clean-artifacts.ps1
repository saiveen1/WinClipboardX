[CmdletBinding()]
param(
    [switch] $IncludeRelease
)

$ErrorActionPreference = 'Stop'

$root = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$legacyBuild = Join-Path $root 'build'
$legacyToolWrapper = Join-Path $root 'tools\bin'
$buildOutput = Join-Path $root 'out\build'
$releaseOutput = Join-Path $root 'out\release'

# Do not delete an executable that Windows is currently using.  Exit it from
# the tray first so normal application shutdown restores its system state.
$activeLegacyProcess = Get-CimInstance Win32_Process -Filter "Name = 'WinClipboardX.exe'" |
    Where-Object { $_.ExecutablePath -and $_.ExecutablePath.StartsWith($legacyBuild, [System.StringComparison]::OrdinalIgnoreCase) }
if ($activeLegacyProcess) {
    $paths = ($activeLegacyProcess | ForEach-Object ExecutablePath) -join ', '
    throw "WinClipboardX is still running from the legacy build directory. Exit it from the tray, then rerun this script. Active path: $paths"
}

$targets = @($legacyBuild, $legacyToolWrapper, $buildOutput)
if ($IncludeRelease) {
    $activeReleaseProcess = Get-CimInstance Win32_Process -Filter "Name = 'WinClipboardX.exe'" |
        Where-Object { $_.ExecutablePath -and $_.ExecutablePath.StartsWith($releaseOutput, [System.StringComparison]::OrdinalIgnoreCase) }
    if ($activeReleaseProcess) {
        throw 'WinClipboardX is running from out\\release. Exit it from the tray before removing the release artifact.'
    }
    $targets += $releaseOutput
}

foreach ($target in $targets) {
    if (Test-Path -LiteralPath $target) {
        Remove-Item -LiteralPath $target -Recurse -Force
        Write-Output "Removed: $target"
    }
}

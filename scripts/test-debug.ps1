[CmdletBinding()]
param(
    [switch]$FixturesOnly,
    [string]$Filter,
    [ValidatePattern('\A[A-Za-z0-9_.-]+\.cpp\z')][string]$SourceFile
)

$ErrorActionPreference = 'Stop'
if (-not $FixturesOnly -and ($PSBoundParameters.ContainsKey('Filter') -or $PSBoundParameters.ContainsKey('SourceFile'))) {
    throw '-Filter and -SourceFile require -FixturesOnly.'
}
if ($PSBoundParameters.ContainsKey('Filter') -and ($Filter -notmatch '[^,\\\s]' -or $Filter -match '\p{Cc}')) {
    throw '-Filter must contain a nonempty doctest pattern without control characters.'
}
if (($Filter -or $SourceFile) -and $PSVersionTable.PSVersion -lt [version]'7.3') {
    throw 'Targeted fixtures require PowerShell 7.3+ for safe native argument passing.'
}
if ($FixturesOnly) { Write-Host '[test mode] Explicit isolated regressions; not real-data acceptance.' }
else { Write-Host '[test mode] Active WinClipboardX database, read-only. Fixtures will not run.' }
$target = if ($FixturesOnly) { 'winclipboardx_tests' } else { 'winclipboardx_live' }
& (Join-Path $PSScriptRoot 'ensure-build-env.ps1') debug $target {
    param($buildDir)
    if ($FixturesOnly) {
        $fixtureArgs = @('--fixtures-only', '--reporters=console', '--no-colors')
        if ($Filter) { $fixtureArgs += "--test-case=$Filter" }
        if ($SourceFile) { $fixtureArgs += "--source-file=$SourceFile,*/$SourceFile,*\$SourceFile" }
        # Preserve literal quotes and spaces in a single option value across Windows argv parsing.
        $PSNativeCommandArgumentPassing = 'Standard'
        $PSNativeCommandUseErrorActionPreference = $false
        $summaries = [Collections.Generic.List[System.Text.RegularExpressions.Match]]::new()
        & (Join-Path $buildDir 'winclipboardx_tests.exe') @fixtureArgs | ForEach-Object {
            $_
            $summary = [regex]::Match($_, '^\[doctest\] test cases:\s*([0-9]+)\s*\|\s*([0-9]+) passed\s*\|\s*([0-9]+) failed\s*\|\s*[0-9]+ skipped\s*$')
            if ($summary.Success) { $summaries.Add($summary) }
        }
        $nativeExit = $LASTEXITCODE
        if ($summaries.Count -ne 1) { throw "Expected one doctest test-case summary; doctest exit=$nativeExit." }
        $executed, $passed, $failed = $summaries[0].Groups[1..3].Value -as [long[]]
        $counts = "executed=$executed; passed=$passed; failed=$failed"
        if ($nativeExit -ne 0 -or $executed -le 0 -or $failed -ne 0 -or $passed -ne $executed) {
            throw "Isolated regression failed; $counts; doctest exit=$nativeExit."
        }
        "[fixtures] PASS; $counts"
    } else {
        ctest --test-dir $buildDir --verbose --no-tests=error
        if ($LASTEXITCODE -ne 0) { throw 'Tests failed' }
    }
}

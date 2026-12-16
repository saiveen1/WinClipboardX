#requires -Version 7.0
# Launcher checks only: use the unmodified launcher with inert sibling tasks, never the active store.
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $false
$parent = if ($env:PI_SCRATCH_DIR) { $env:PI_SCRATCH_DIR } else { [IO.Path]::GetTempPath() }
$testRoot = Join-Path $parent ("wcx check # " + [guid]::NewGuid())
$scripts = Join-Path $testRoot 'scripts'
$null = New-Item -ItemType Directory -Path $scripts
try {
    $entry = Join-Path $scripts 'run-check.ps1'
    Copy-Item -LiteralPath (Join-Path (Split-Path $PSScriptRoot) 'run-check.ps1') -Destination $entry
    function Assert-Run([string]$check, [string]$body, [int]$expected, [string]$detail, [string[]]$options = @()) {
        $name = if ($check -in 'Performance','QueuedSearch','TypedPrefix','FreshPage','SelectionPreview','SupersededPreview') { 'measure-performance.ps1' } else { 'test-debug.ps1' }
        [IO.File]::WriteAllText((Join-Path $scripts $name), $body)
        $output = & (Join-Path $PSHOME 'pwsh.exe') -NoProfile -NonInteractive -File $entry $check @options 2>&1 | Out-String
        if ($LASTEXITCODE -ne $expected -or -not $output.Contains($detail)) {
            throw "Expected exit $expected and '$detail', got $LASTEXITCODE instead:`n$output"
        }
        Write-Host "[launcher regression] OK: $detail (exit $expected)"
    }
    # Fail before launching anything if the WMI call regresses to a visible console.
    $denied = ''
    try {
        & {
            function Invoke-CimMethod($ClassName, $MethodName, $Arguments) {
                $startup = $Arguments.ProcessStartupInformation
                if ($ClassName -ne 'Win32_Process' -or $MethodName -ne 'Create' -or
                    $startup.CimSystemProperties.ClassName -ne 'Win32_ProcessStartup' -or
                    $startup.CreateFlags -ne 0x10 -or $startup.ShowWindow -ne 0) {
                    throw 'Missing windowless WMI startup configuration; no process started.'
                }
                @{ReturnValue=2; ProcessId=0}
            }
            & $entry Test
        }
    } catch { $denied = $_.Exception.Message }
    if (!$denied.Contains('return=2')) { throw "Hidden launch guard failed: $denied" }
    Write-Host '[launcher regression] OK: windowless creation requested; WMI denial reported'
    function Assert-FreshRequest([bool]$preview) {
        $denied = ''
        try {
            & {
                function Invoke-CimMethod($ClassName, $MethodName, $Arguments) {
                    $startup = $Arguments.ProcessStartupInformation
                    if ($ClassName -ne 'Win32_Process' -or $MethodName -ne 'Create' -or
                        $startup.CreateFlags -ne 0x10 -or $startup.ShowWindow -ne 0) { throw 'Unsafe startup configuration.' }
                    if ($Arguments.CommandLine -match '-WorkerId ([0-9a-fA-F-]{36})$') { $id = $Matches[1] } else { throw 'Missing worker ID.' }
                    if ($Arguments.CommandLine -match '(?i)previewmiss') { throw 'Preview leaked to the command line.' }
                    $path = Join-Path $Arguments.CurrentDirectory "out/checks/$id/request.json"
                    $request = Get-Content -LiteralPath $path -Raw | ConvertFrom-Json
                    $names = @('check','skipBuild','enforceBudgets','filter','sourceFile')
                    if ($preview) { $names += 'previewMiss' }
                    if ((@($request.PSObject.Properties.Name | Sort-Object) -join ',') -cne (@($names | Sort-Object) -join ',') -or
                        $request.check -cne 'FreshPage' -or $request.skipBuild -ne $true -or $request.enforceBudgets -ne $false -or
                        ($preview -and ($request.previewMiss -isnot [bool] -or -not $request.previewMiss))) {
                        throw 'Invalid fresh-page request.'
                    }
                    @{ReturnValue=2; ProcessId=0}
                }
                if ($preview) { & $entry FreshPage -SkipBuild -PreviewMiss } else { & $entry FreshPage -SkipBuild }
            }
        } catch { $denied = $_.Exception.Message }
        if (!$denied.Contains('return=2')) { throw "Fresh-page request guard failed: $denied" }
    }
    Assert-FreshRequest $false
    Assert-FreshRequest $true

    function Assert-PreviewRequest([string]$previewCheck, [bool]$skip) {
        $denied = ''
        try {
            & {
                function Invoke-CimMethod($ClassName, $MethodName, $Arguments) {
                    $startup = $Arguments.ProcessStartupInformation
                    if ($ClassName -ne 'Win32_Process' -or $MethodName -ne 'Create' -or
                        $startup.CreateFlags -ne 0x10 -or $startup.ShowWindow -ne 0) { throw 'Unsafe startup configuration.' }
                    if ($Arguments.CommandLine -match '-WorkerId ([0-9a-fA-F-]{36})$') { $id = $Matches[1] } else { throw 'Missing worker ID.' }
                    if ($Arguments.CommandLine -match '(?i)selectionpreview|supersededpreview|skipbuild') { throw 'Preview options leaked to the command line.' }
                    $path = Join-Path $Arguments.CurrentDirectory "out/checks/$id/request.json"
                    $request = Get-Content -LiteralPath $path -Raw | ConvertFrom-Json
                    $names = @('check','skipBuild','enforceBudgets','filter','sourceFile')
                    if ((@($request.PSObject.Properties.Name | Sort-Object) -join ',') -cne (@($names | Sort-Object) -join ',') -or
                        $request.check -cne $previewCheck -or $request.skipBuild -isnot [bool] -or $request.skipBuild -ne $skip -or
                        $request.enforceBudgets -isnot [bool] -or $request.enforceBudgets -ne $false) { throw 'Invalid preview request.' }
                    @{ReturnValue=2; ProcessId=0}
                }
                & $entry $previewCheck -SkipBuild:$skip
            }
        } catch { $denied = $_.Exception.Message }
        if (!$denied.Contains('return=2')) { throw "$previewCheck request guard failed: $denied" }
    }
    foreach ($previewCheck in 'SelectionPreview','SupersededPreview') {
        Assert-PreviewRequest $previewCheck $false
        Assert-PreviewRequest $previewCheck $true
    }

    function Assert-NoLaunch([string]$check, [hashtable]$options, [string]$detail) {
        $problem = ''
        try {
            & {
                function Invoke-CimMethod { throw 'Unexpected WMI launch.' }
                & $entry $check @options
            }
        } catch { $problem = $_.Exception.Message }
        if (!$problem.Contains($detail)) { throw "Invalid options were not rejected before launch: $problem" }
    }

    Assert-NoLaunch Compare @{} 'Compare requires -Baseline.'
    Assert-NoLaunch Replay @{} 'Replay requires -Manifest.'
    Assert-NoLaunch Methods @{Manifest='manifest.json'} '-Manifest requires Replay.'
    Assert-NoLaunch Test @{Method='build.gcc-lto'} 'Option Method requires Compare.'
    Assert-NoLaunch Compare @{Query='build'} '-Query requires Methods.'
    Assert-NoLaunch Replay @{Experiment='P123'} 'Option Experiment requires Compare.'
    Assert-NoLaunch Compare @{Baseline='HEAD';SkipBuild=$true} '-SkipBuild requires a performance check'
    Assert-NoLaunch Methods @{Filter='*'} '-Filter and -SourceFile require Regression.'
    Assert-NoLaunch Replay @{Manifest='manifest.json';Pairs=1} 'Option Pairs requires Compare.'
    Assert-NoLaunch Test @{Candidate='INDEX'} 'Option Candidate requires Compare.'
    Assert-NoLaunch Test @{FirstArm='B'} 'Option FirstArm requires Compare.'

    function Assert-BadWorkerRequest([hashtable]$request, [string]$detail) {
        $id = [guid]::NewGuid()
        $run = Join-Path $testRoot "out/checks/$id"
        $null = New-Item -ItemType Directory -Path $run
        $request | ConvertTo-Json -Compress | Set-Content -LiteralPath (Join-Path $run 'request.json')
        # Model a worker invocation without starting a process; the harness requires an exit receipt.
        $global:LASTEXITCODE = 0
        $null = & $entry -WorkerId $id
        $log = Join-Path $run 'run.log'
        $receipts = @(Get-ChildItem -LiteralPath $run -Filter 'exit-*.txt' -File)
        if ($LASTEXITCODE -ne 1 -or -not [IO.File]::Exists($log) -or $receipts.Count -ne 1 -or
            [IO.File]::ReadAllText($receipts[0].FullName) -cne '1' -or -not ([IO.File]::ReadAllText($log)).Contains($detail)) {
            throw 'Invalid worker request was not rejected.'
        }
    }

    $checkConsole = @'
param([switch]$Child)
$ErrorActionPreference = 'Stop'
Add-Type -Namespace WcxTest -Name ConsoleProbe -MemberDefinition @"
[System.Runtime.InteropServices.DllImport("kernel32.dll")] public static extern System.IntPtr GetConsoleWindow();
[System.Runtime.InteropServices.DllImport("user32.dll")] public static extern bool IsWindowVisible(System.IntPtr hwnd);
[System.Runtime.InteropServices.DllImport("user32.dll")] public static extern System.IntPtr GetForegroundWindow();
"@
$console = [WcxTest.ConsoleProbe]::GetConsoleWindow()
if ($console -ne [IntPtr]::Zero -and ([WcxTest.ConsoleProbe]::IsWindowVisible($console) -or
    $console -eq [WcxTest.ConsoleProbe]::GetForegroundWindow())) { throw 'Console is visible or foreground.' }
if ($Child) { 'child console not visible'; return }
$childOutput = & (Join-Path $PSHOME 'pwsh.exe') -NoProfile -NonInteractive -File $PSCommandPath -Child
if ($LASTEXITCODE -ne 0 -or $childOutput -cnotcontains 'child console not visible') { throw 'Child console check failed.' }
'Worker and native child have no visible console.'
'1: [real/read-only] PASS; fixtures run: 0'
'@
    Assert-Run Test $checkConsole 0 'Worker and native child have no visible console.'
    Assert-Run Test "Write-Output 'Access denied'; exit 0" 1 'Missing live read-only PASS marker.'
    Assert-Run Test "Write-Output '[real/read-only] PASS; fixtures run: 0'; exit 17" 17 'Check script returned exit 17.'
    Assert-Run Test '[Environment]::Exit(0)' 1 'Worker exited without a result'
    Assert-Run Test '' 1 '-Filter and -SourceFile require Regression.' @('-Filter','*')
    Assert-Run Regression '' 1 'Regression requires -Filter or -SourceFile.'
    $fixture = @'
param([switch]$FixturesOnly, [string]$Filter, [string]$SourceFile)
if (!$FixturesOnly -or $Filter -cne 'named "case",* concurrent* --live-only; $(1+1)' -or $SourceFile -cne 'test_example.cpp') {
    throw 'Fixture options did not arrive unchanged.'
}
'[doctest] test cases: 2 | 2 passed | 0 failed | 120 skipped'
'[fixtures] PASS; executed=2; passed=2; failed=0'
'@
    Assert-Run Regression $fixture 0 '[Regression] verified.' @('-Filter','named "case",* concurrent* --live-only; $(1+1)','-SourceFile','test_example.cpp')
    Assert-Run Regression "'[fixtures] PASS; executed=0; passed=0; failed=0'" 1 'Missing exclusive, nonempty fixture PASS marker.' @('-Filter','none')
    Assert-Run Regression "'[fixtures] PASS; executed=2; passed=1; failed=1'" 1 'Missing exclusive, nonempty fixture PASS marker.' @('-Filter','fail')
    Assert-Run Regression "'[real/read-only] PASS; fixtures run: 0'; '[fixtures] PASS; executed=1; passed=1; failed=0'" 1 'Missing exclusive, nonempty fixture PASS marker.' @('-SourceFile','test_example.cpp')
    Assert-Run Performance "Write-Host 'no report'; exit 0" 1 'Missing validated performance report'
    $publish = @'
param([switch]$PassThru, [switch]$SkipBuild, [switch]$EnforceBudgets)
if (!$PassThru -or !$SkipBuild -or !$EnforceBudgets) { throw 'Worker options did not arrive.' }
$report = Join-Path $PSScriptRoot 'results.json'
[IO.File]::WriteAllText($report, '{}')
Get-Item -LiteralPath $report
'@
    Assert-Run Performance $publish 0 '[Performance] verified.' @('-SkipBuild','-EnforceBudgets')
    $typedPrefix = @'
param([string]$Term, [switch]$PassThru, [switch]$SkipBuild)
if ($Term -cne 'conn' -or !$PassThru -or !$SkipBuild) { throw 'Typed prefix options did not arrive.' }
$report = Join-Path $PSScriptRoot 'results.json'
[IO.File]::WriteAllText($report, '{}')
Get-Item -LiteralPath $report
'@
    Assert-Run TypedPrefix $typedPrefix 0 '[TypedPrefix] verified.' @('-SkipBuild')
    Assert-Run TypedPrefix "Write-Host 'no report'" 1 'Missing validated performance report'
    Assert-NoLaunch TypedPrefix @{EnforceBudgets=$true} '-EnforceBudgets requires Performance.'
    $publishFresh = @'
param([switch]$FreshPage, [switch]$PassThru, [switch]$SkipBuild, [string]$MappingMiB, [switch]$PreviewMiss)
if (!$FreshPage -or !$PassThru) { throw 'Fresh-page worker options did not arrive.' }
$mapping = if ($PSBoundParameters.ContainsKey('MappingMiB')) { $MappingMiB } else { 'default' }
$hasPreview = $PSBoundParameters.ContainsKey('PreviewMiss')
if ($hasPreview -and !$PreviewMiss) { throw 'Unexpected false preview option.' }
Write-Output "mapping=$mapping preview=$hasPreview skip=$([bool]$SkipBuild)"
$report = Join-Path $PSScriptRoot 'fresh-page.json'
[IO.File]::WriteAllText($report, '{}')
Get-Item -LiteralPath $report
'@
    Assert-Run FreshPage $publishFresh 0 'mapping=default preview=False skip=True' @('-SkipBuild')
    Assert-Run FreshPage $publishFresh 0 'mapping=default preview=True skip=False' @('-PreviewMiss')
    Assert-Run FreshPage $publishFresh 0 'mapping=default preview=True skip=True' @('-SkipBuild','-PreviewMiss')
    foreach ($mib in '0','128','256','512') {
        Assert-Run FreshPage $publishFresh 0 "mapping=$mib preview=False skip=True" @('-SkipBuild','-MappingMiB',$mib)
        Assert-NoLaunch FreshPage @{PreviewMiss=$true; MappingMiB=$mib} '-PreviewMiss cannot be combined with -MappingMiB.'
    }
    Assert-Run FreshPage '' 1 '-EnforceBudgets requires Performance.' @('-EnforceBudgets')
    Assert-NoLaunch FreshPage @{PreviewMiss=$true; EnforceBudgets=$true} '-EnforceBudgets requires Performance.'
    Assert-Run FreshPage '' 1 'ValidateSet' @('-MappingMiB','64')
    foreach ($check in 'Test','Regression','Performance','PageDiagnostic','ReportProtocol','LauncherProtocol','QueuedSearch','SelectionPreview','SupersededPreview') {
        Assert-Run $check '' 1 '-MappingMiB requires FreshPage.' @('-MappingMiB','0')
        Assert-NoLaunch $check @{PreviewMiss=$true} '-PreviewMiss requires FreshPage.'
    }
    $badRequest = @{check='FreshPage'; skipBuild=$true; enforceBudgets=$false; filter=''; sourceFile=''}
    foreach ($bad in @($false, 'true', $null, 1)) {
        $badRequest.previewMiss = $bad
        Assert-BadWorkerRequest $badRequest 'Invalid check request preview option.'
    }
    $badRequest.previewMiss = $true; $badRequest.check = 'Performance'
    Assert-BadWorkerRequest $badRequest '-PreviewMiss requires FreshPage.'
    $badRequest.check = 'FreshPage'; $badRequest.mappingMiB = 0
    Assert-BadWorkerRequest $badRequest '-PreviewMiss cannot be combined with -MappingMiB.'
    Assert-Run FreshPage "Get-Item -LiteralPath (Join-Path `$PSScriptRoot 'results.json')" 1 'Missing validated performance report'
    $deletedFresh = @'
param([switch]$FreshPage, [switch]$PassThru, [switch]$SkipBuild)
$path = Join-Path $PSScriptRoot 'fresh-page.json'
[IO.File]::WriteAllText($path, '{}')
$report = Get-Item -LiteralPath $path
Remove-Item -LiteralPath $path
$report
'@
    Assert-Run FreshPage $deletedFresh 1 'Missing validated performance report'
    Assert-Run FreshPage '[Environment]::Exit(0)' 1 'Worker exited without a result'
    $publishPreview = @'
param([switch]$PreviewCheck, [switch]$PassThru, [switch]$SkipBuild)
if (!$PreviewCheck -or !$PassThru) { throw 'Preview worker options did not arrive.' }
Write-Output "preview=$([bool]$PreviewCheck) skip=$([bool]$SkipBuild)"
$report = Join-Path $PSScriptRoot 'report-name.json'
[IO.File]::WriteAllText($report, '{}')
Get-Item -LiteralPath $report
'@
    foreach ($previewCheck in 'SelectionPreview','SupersededPreview') {
        $name = if ($previewCheck -eq 'SelectionPreview') { 'selection-preview.json' } else { 'superseded-preview.json' }
        $publish = $publishPreview.Replace('PreviewCheck', $previewCheck).Replace('report-name.json', $name)
        Assert-Run $previewCheck $publish 0 'preview=True skip=False'
        Assert-Run $previewCheck $publish 0 'preview=True skip=True' @('-SkipBuild')
        Assert-NoLaunch $previewCheck @{EnforceBudgets=$true} '-EnforceBudgets requires Performance.'
        Assert-NoLaunch $previewCheck @{Filter='*'} '-Filter and -SourceFile require Regression.'
        Assert-NoLaunch $previewCheck @{SourceFile='test_example.cpp'} '-Filter and -SourceFile require Regression.'
        Assert-Run $previewCheck "Write-Host 'no report'; exit 0" 1 'Missing validated performance report'
        $wrongName = if ($previewCheck -eq 'SelectionPreview') { 'results.json' } else { 'selection-preview.json' }
        Assert-Run $previewCheck ($publish.Replace($name, $wrongName)) 1 'Missing validated performance report'
        $deleted = $publish.Replace('Get-Item -LiteralPath $report', '$receipt = Get-Item -LiteralPath $report; Remove-Item -LiteralPath $report; $receipt')
        Assert-Run $previewCheck $deleted 1 'Missing validated performance report'
        Assert-Run $previewCheck '[Environment]::Exit(0)' 1 'Worker exited without a result'
        $badPreview = @{check=$previewCheck; skipBuild=$true; enforceBudgets=$true; filter=''; sourceFile=''}
        Assert-BadWorkerRequest $badPreview '-EnforceBudgets requires Performance.'
        $badPreview.enforceBudgets = $false; $badPreview.mappingMiB = 0
        Assert-BadWorkerRequest $badPreview '-MappingMiB requires FreshPage.'
        $null = $badPreview.Remove('mappingMiB'); $badPreview.previewMiss = $true
        Assert-BadWorkerRequest $badPreview '-PreviewMiss requires FreshPage.'
    }
} finally {
    Remove-Item -LiteralPath $testRoot -Recurse -Force
}
'[launcher protocol] PASS'
exit 0 # Expected child failures must not become the successful suite's exit code.

#requires -Version 7.0
[CmdletBinding()]
param(
    [Parameter(Mandatory, Position=0, ParameterSetName='Run')][ValidateSet('Test','ReleaseTest','Regression','Performance','PageDiagnostic','ReportProtocol','LauncherProtocol','QueuedSearch','TypedPrefix','FreshPage','FreshPrefix','SelectionPreview','SupersededPreview','PrefixFirst','PrefixIds','SpaceTrial','SpaceRead','ReferenceCreate','ReferenceVerify','ReferenceMeasure','PortableRelease','Compare','Replay','ComparisonProtocol','Methods')][string]$Check,
    [Parameter(ParameterSetName='Run')][ValidateNotNullOrEmpty()][string]$Baseline,
    [Parameter(ParameterSetName='Run')][ValidateNotNullOrEmpty()][string]$Candidate = 'HEAD',
    [Parameter(ParameterSetName='Run')][ValidateSet('Search','Capture','Ingest','IngestFile','Pack')][string]$Workload = 'Search',
    [Parameter(ParameterSetName='Run')][ValidateRange(1,64)][int]$Pairs = 4,
    [Parameter(ParameterSetName='Run')][ValidateSet('A','B', IgnoreCase=$false)][string]$FirstArm = 'A',
    [Parameter(ParameterSetName='Run')][ValidateNotNullOrEmpty()][string]$Manifest,
    [Parameter(ParameterSetName='Run')][ValidatePattern('^P[1-9][0-9]*$', Options='None')][string]$Experiment,
    [Parameter(ParameterSetName='Run')][ValidateNotNullOrEmpty()][string]$Method,
    [Parameter(ParameterSetName='Run')][ValidateNotNullOrEmpty()][string]$Query,
    [Parameter(ParameterSetName='Run')][switch]$SkipBuild,
    [Parameter(ParameterSetName='Run')][switch]$EnforceBudgets,
    [Parameter(ParameterSetName='Run')][ValidateSet('0','128','256','512')][string]$MappingMiB,
    [Parameter(ParameterSetName='Run')][ValidateNotNullOrEmpty()][string]$Filter,
    [Parameter(ParameterSetName='Run')][ValidateNotNullOrEmpty()][string]$SourceFile,
    [Parameter(ParameterSetName='Run')][switch]$PreviewMiss,
    [Parameter(Mandatory, DontShow, ParameterSetName='Worker')][guid]$WorkerId
)
$ErrorActionPreference = 'Stop'
if (-not $IsWindows) { throw 'This check launcher requires Windows and PowerShell 7.' }
function Assert-CheckOptions {
    if ($EnforceBudgets -and $Check -ne 'Performance') { throw '-EnforceBudgets requires Performance.' }
    if ($SkipBuild -and $Check -notin 'Performance','QueuedSearch','TypedPrefix','FreshPage','FreshPrefix','SelectionPreview','SupersededPreview','PrefixFirst','PrefixIds') { throw '-SkipBuild requires a performance check that supports it.' }
    if ($mappingSpecified -and $Check -ne 'FreshPage') { throw '-MappingMiB requires FreshPage.' }
    if ($PreviewMiss -and $Check -ne 'FreshPage') { throw '-PreviewMiss requires FreshPage.' }
    if ($PreviewMiss -and $mappingSpecified) { throw '-PreviewMiss cannot be combined with -MappingMiB.' }
    if ($Check -eq 'Regression') {
        if (-not ($Filter -or $SourceFile)) { throw 'Regression requires -Filter or -SourceFile.' }
    } elseif ($Filter -or $SourceFile) { throw '-Filter and -SourceFile require Regression.' }
}
$mappingSpecified = $PSBoundParameters.ContainsKey('MappingMiB')
$root = Split-Path -Parent $PSScriptRoot
$worker = $PSBoundParameters.ContainsKey('WorkerId')
if (!$worker) {
    foreach ($name in 'Baseline','Candidate','Workload','Pairs','Experiment','Method','FirstArm') {
        if ($PSBoundParameters.ContainsKey($name) -and $Check -ne 'Compare') { throw "Option $name requires Compare." }
    }
    if ($Manifest -and $Check -ne 'Replay') { throw '-Manifest requires Replay.' }
    if ($Query -and $Check -ne 'Methods') { throw '-Query requires Methods.' }
    if ($Check -eq 'Methods') {
        Assert-CheckOptions
        . (Join-Path $PSScriptRoot 'compare-methods.ps1')
        Show-ComparisonMethods $Query
        return
    }
    # Each build and measurement uses its own regular WMI worker.
    # Replaying saved samples performs no build and opens no database.
    if ($Check -in 'Compare','Replay') {
        Assert-CheckOptions
        if ($Check -eq 'Replay') {
            if (!$Manifest) { throw 'Replay requires -Manifest.' }
            & (Join-Path $PSScriptRoot 'compare-performance.ps1') -Manifest $Manifest
        } else {
            if (!$Baseline) { throw 'Compare requires -Baseline.' }
            & (Join-Path $PSScriptRoot 'compare-performance.ps1') -Baseline $Baseline -Candidate $Candidate -Workload $Workload -Pairs $Pairs -FirstArm $FirstArm -Experiment $Experiment -Method $Method
        }
        return
    }
}
$id = if ($worker) { $WorkerId } else { [guid]::NewGuid() }
$run = Join-Path $root "out/checks/$id"
$log = Join-Path $run 'run.log'
$requestFile = Join-Path $run 'request.json'

if ($worker) {
    # CreateNew keeps a duplicate launch from overwriting this run's evidence.
    $stream = [IO.File]::Open($log, 'CreateNew', 'Write', 'Read')
    $writer = [IO.StreamWriter]::new($stream)
    $writer.AutoFlush = $true
    $code = 1
    try {
        $writer.WriteLine("[worker] started pid=$PID")
        $request = Get-Content -LiteralPath $requestFile -Raw | ConvertFrom-Json
        if ($request.check -notin 'Test','ReleaseTest','Regression','Performance','PageDiagnostic','ReportProtocol','LauncherProtocol','QueuedSearch','TypedPrefix','FreshPage','FreshPrefix','SelectionPreview','SupersededPreview','PrefixFirst','PrefixIds','SpaceTrial','SpaceRead','ReferenceCreate','ReferenceVerify','ReferenceMeasure','PortableRelease','ComparisonProtocol' -or
            $request.skipBuild -isnot [bool] -or $request.enforceBudgets -isnot [bool] -or
            $request.filter -isnot [string] -or $request.sourceFile -isnot [string]) {
            throw 'Invalid check request.'
        }
        $Check = $request.check
        $SkipBuild = $request.skipBuild
        $EnforceBudgets = $request.enforceBudgets
        $mappingSpecified = $null -ne $request.PSObject.Properties['mappingMiB']
        if ($mappingSpecified) {
            if (($request.mappingMiB -isnot [int] -and $request.mappingMiB -isnot [long]) -or
                $request.mappingMiB -notin 0,128,256,512) { throw 'Invalid check request mapping size.' }
            $MappingMiB = [string]$request.mappingMiB
        }
        if ($null -ne $request.PSObject.Properties['previewMiss']) {
            if ($request.previewMiss -isnot [bool] -or -not $request.previewMiss) { throw 'Invalid check request preview option.' }
            $PreviewMiss = $true
        }
        if ($request.filter) { $Filter = $request.filter }
        if ($request.sourceFile) { $SourceFile = $request.sourceFile }
        Assert-CheckOptions
        $livePassed = $false
        $regressionPassed = $false
        $protocolPassed = $false
        $protocolMarker = switch ($Check) {
            'LauncherProtocol' { '[launcher protocol] PASS' }
            'ComparisonProtocol' { '[comparison protocol] PASS' }
            default { '[report protocol] PASS' }
        }
        $refMarkers = @{ReferenceCreate='reference_created=1';ReferenceVerify='reference_verified=1';ReferenceMeasure='reference_measure_verified=1'}
        $referencePassed = $false
        $portablePassed = $false
        $report = $null
        $requiresReport = $Check -in 'Performance','QueuedSearch','TypedPrefix','FreshPage','FreshPrefix','SelectionPreview','SupersededPreview','PrefixFirst','PrefixIds'
        $reportName = switch ($Check) {
            'QueuedSearch' { 'queued-suffix.json' }
            'FreshPage' { 'fresh-page.json' }
            'FreshPrefix' { 'fresh-page.json' }
            'SelectionPreview' { 'selection-preview.json' }
            'SupersededPreview' { 'superseded-preview.json' }
            'PrefixFirst' { 'prefix-first.json' }
            'PrefixIds' { 'prefix-ids.json' }
            default { 'results.json' }
        }
        $global:LASTEXITCODE = 0
        & {
            if ($Check -eq 'Test') { & (Join-Path $PSScriptRoot 'test-debug.ps1') }
            elseif ($Check -eq 'ReleaseTest') {
                & (Join-Path $PSScriptRoot 'ensure-build-env.ps1') release winclipboardx_live -AfterBuild {
                    param($buildDir)
                    & (Join-Path $buildDir 'winclipboardx_live.exe') --live-only
                    if ($LASTEXITCODE -ne 0) {throw 'Release live check failed.'}
                }
            }
            elseif ($Check -eq 'PortableRelease') { & (Join-Path $PSScriptRoot 'build-portable.ps1') }
            elseif ($Check -eq 'Regression') {
                $selection = @{FixturesOnly=$true}
                if ($Filter) { $selection.Filter = $Filter }
                if ($SourceFile) { $selection.SourceFile = $SourceFile }
                & (Join-Path $PSScriptRoot 'test-debug.ps1') @selection
            }
            elseif ($Check -eq 'ComparisonProtocol') { & (Join-Path $PSScriptRoot 'tests/test-comparison.ps1') }
            elseif ($Check -eq 'ReportProtocol') { & (Join-Path $PSScriptRoot 'tests/test-performance-report.ps1') }
            elseif ($Check -eq 'SpaceRead') { & (Join-Path $PSScriptRoot 'measure-performance.ps1') -SpaceRead }
            elseif ($refMarkers.ContainsKey($Check)) {
                & (Join-Path $PSScriptRoot 'measure-performance.ps1') -ReferenceAction $Check.Substring(9) -SpaceTrialScratch $request.spaceScratch -SpaceTrialId $request.spaceId
            }
            elseif ($Check -eq 'SpaceTrial') {
                & (Join-Path $PSScriptRoot 'measure-performance.ps1') -SpaceTrialScratch $request.spaceScratch -SpaceTrialId $request.spaceId
            }
            elseif ($Check -eq 'LauncherProtocol') { & (Join-Path $PSScriptRoot 'tests/test-run-check.ps1') }
            elseif ($Check -eq 'PageDiagnostic') { & (Join-Path $PSScriptRoot 'measure-performance.ps1') -PageDiagnostic }
            elseif ($Check -eq 'QueuedSearch') { & (Join-Path $PSScriptRoot 'measure-performance.ps1') -QueuedSuffixDiagnostic -PassThru -SkipBuild:$SkipBuild }
            elseif ($Check -eq 'TypedPrefix') { & (Join-Path $PSScriptRoot 'measure-performance.ps1') -Term 'conn' -PassThru -SkipBuild:$SkipBuild }
            elseif ($Check -eq 'FreshPrefix') { & (Join-Path $PSScriptRoot 'measure-performance.ps1') -FreshPage -Term 'con' -PassThru -SkipBuild:$SkipBuild }
            elseif ($Check -eq 'FreshPage') {
                $options = @{FreshPage=$true; PassThru=$true; SkipBuild=$SkipBuild}
                if ($mappingSpecified) { $options.MappingMiB = $MappingMiB }
                if ($PreviewMiss) { $options.PreviewMiss = $true }
                & (Join-Path $PSScriptRoot 'measure-performance.ps1') @options
            }
            elseif ($Check -eq 'SelectionPreview') { & (Join-Path $PSScriptRoot 'measure-performance.ps1') -SelectionPreview -PassThru -SkipBuild:$SkipBuild }
            elseif ($Check -eq 'SupersededPreview') { & (Join-Path $PSScriptRoot 'measure-performance.ps1') -SupersededPreview -PassThru -SkipBuild:$SkipBuild }
            elseif ($Check -eq 'PrefixFirst') { & (Join-Path $PSScriptRoot 'measure-performance.ps1') -PrefixFirst -PassThru -SkipBuild:$SkipBuild }
            elseif ($Check -eq 'PrefixIds') { & (Join-Path $PSScriptRoot 'measure-performance.ps1') -PrefixIds -PassThru -SkipBuild:$SkipBuild }
            else { & (Join-Path $PSScriptRoot 'measure-performance.ps1') -PassThru -SkipBuild:$SkipBuild -EnforceBudgets:$EnforceBudgets }
        } *>&1 | ForEach-Object {
            if ($requiresReport -and $_ -is [IO.FileInfo] -and $_.Name -ceq $reportName) { $report = $_ }
            else {
                $line = [string]$_
                $writer.WriteLine($line)
                if ($line -cmatch '^(?:\d+:\s*)?\[real/read-only\] PASS; fixtures run: 0\s*$') { $livePassed = $true }
                if ($line -cmatch '^\[fixtures\] PASS; executed=(?<count>[1-9][0-9]*); passed=\k<count>; failed=0$') { $regressionPassed = $true }
                if ($line -ceq $protocolMarker) { $protocolPassed = $true }
                if ($refMarkers.ContainsKey($Check) -and $line -ceq $refMarkers[$Check]) { $referencePassed=$true }
                if ($Check -eq 'PortableRelease' -and $line -match '^PortableRelease report: .+report\.json$') { $portablePassed = $true }
            }
        }
        if ($LASTEXITCODE -ne 0) { throw "Check script returned exit $LASTEXITCODE." }
        if ($refMarkers.ContainsKey($Check) -and !$referencePassed) { throw 'Missing verified reference worker receipt.' }
        if ($Check -eq 'PortableRelease' -and -not $portablePassed) { throw 'Missing portable release report marker.' }
        if ($Check -in 'Test','ReleaseTest' -and -not $livePassed) { throw 'Missing live read-only PASS marker.' }
        if ($Check -eq 'Regression' -and ($livePassed -or -not $regressionPassed)) { throw 'Missing exclusive, nonempty fixture PASS marker.' }
        if ($Check -in 'ReportProtocol','LauncherProtocol','ComparisonProtocol' -and -not $protocolPassed) { throw "Missing $Check PASS marker." }
        if ($requiresReport -and (-not $report -or -not [IO.File]::Exists($report.FullName))) {
            throw 'Missing validated performance report from this run.'
        }
        $code = 0
    } catch {
        if ($LASTEXITCODE) { $code = $LASTEXITCODE }
        $writer.WriteLine("[$Check] FAILED: $($_.Exception.Message)")
    } finally { $writer.Dispose() }
    [IO.File]::WriteAllText((Join-Path $run "exit-$PID.txt"), [string]$code)
    exit $code
}

Assert-CheckOptions
$null = New-Item -ItemType Directory -Path $run
# Keep task options out of the WMI command line; only the fresh run ID is passed to the worker.
$request = @{check=$Check; skipBuild=[bool]$SkipBuild; enforceBudgets=[bool]$EnforceBudgets; filter=$Filter; sourceFile=$SourceFile}
if ($Check -eq 'SpaceTrial') {
    if (!$env:PI_SCRATCH_DIR) { throw 'A session and its one-time grant are required.' }
    $grant = [IO.File]::ReadAllText((Join-Path $env:PI_SCRATCH_DIR 'space-priority.once')) | ConvertFrom-Json
    $request.spaceScratch = $env:PI_SCRATCH_DIR; $request.spaceId = [string]([guid]$grant.run)
}
if ($Check -in 'ReferenceCreate','ReferenceVerify','ReferenceMeasure') {
    if (!$env:PI_SCRATCH_DIR) { throw 'A private session is required.' }
    $request.spaceScratch=$env:PI_SCRATCH_DIR
    $request.spaceId=if ($Check -eq 'ReferenceCreate') { [string]([guid]$env:WCX_REFERENCE_GRANT) } else { [string]$id }
}
if ($mappingSpecified) { $request.mappingMiB = [int]$MappingMiB }
if ($PreviewMiss) { $request.previewMiss = $true }
$request | ConvertTo-Json -Compress | Set-Content -LiteralPath $requestFile
$exe = Join-Path $PSHOME 'pwsh.exe'
$command = '"{0}" -NoLogo -NoProfile -NonInteractive -File "{1}" -WorkerId {2}' -f $exe, $PSCommandPath, $id
# Native build tools inherit this private, initially hidden console, not the caller's terminal.
$startup = New-CimInstance -ClassName Win32_ProcessStartup -ClientOnly -Property @{
    CreateFlags = [uint32]0x10 # CREATE_NEW_CONSOLE (WMI rejects CREATE_NO_WINDOW)
    ShowWindow = [uint16]0     # SW_HIDE at creation, before pwsh runs
}
$launch = Invoke-CimMethod -ClassName Win32_Process -MethodName Create -Arguments @{
    CommandLine=$command; CurrentDirectory=$root; ProcessStartupInformation=$startup
}
if ($launch.ReturnValue -ne 0 -or -not $launch.ProcessId) { throw "WMI did not create the check worker (return=$($launch.ReturnValue)); no retry." }
$childId = $launch.ProcessId
Write-Host "[$Check] pid=$childId log=$log"
$process = Get-Process -Id $childId -ErrorAction SilentlyContinue
$osExit = $null
if ($process) {
    try {
        $null = $process.Handle # Retain the exit code even when the worker exits during observation.
        $observationMs = if ($Check -eq 'ReferenceMeasure') { 600000 } else { 180000 } # Three disposable databases plus two index builds.
        if (-not $process.WaitForExit($observationMs)) { throw "Observation deadline reached; inspect PID $childId and $log. The worker was not killed or restarted." }
        $osExit = $process.ExitCode
    } catch [InvalidOperationException] {
        # Already exited before its handle could be opened. Still require this worker's receipt.
    } finally { $process.Dispose() }
}
if ([IO.File]::Exists($log)) { Get-Content -LiteralPath $log -Tail 15 | Out-Host }
$receipt = Join-Path $run "exit-$childId.txt"
if (-not [IO.File]::Exists($receipt)) {
    $status = if ($null -eq $osExit) { 'unavailable' } else { $osExit }
    $stage = if ([IO.File]::Exists($log)) { "log=$log" } else { 'worker did not open its log' }
    throw "Worker exited without a result; check was not verified. PID=$childId process_exit=$status; $stage. No retry."
}
$code = 0
if (-not [int]::TryParse([IO.File]::ReadAllText($receipt), [ref]$code)) { throw "Invalid worker result; see $log" }
if ($code -eq 0 -and $osExit) { $code = $osExit }
if ($code -ne 0) {
    [Console]::Error.WriteLine("[$Check] failed (exit $code); see $log")
    exit $code
}
Write-Host "[$Check] verified. Log: $log"

#requires -Version 7.0
[CmdletBinding(DefaultParameterSetName='Compare')]
param(
    [Parameter(Mandatory,ParameterSetName='Replay')][string]$Manifest,
    [Parameter(Mandatory,ParameterSetName='Compare')][string]$Baseline,
    [Parameter(ParameterSetName='Compare')][string]$Candidate = 'HEAD',
    [Parameter(ParameterSetName='Compare')][string]$Experiment,
    [Parameter(ParameterSetName='Compare')][string]$Method,
    [Parameter(ParameterSetName='Compare')][ValidateSet('A','B', IgnoreCase=$false)][string]$FirstArm = 'A',
    [Parameter(ParameterSetName='Compare')][ValidateSet('Search','Capture','Ingest','IngestFile','Pack')][string]$Workload = 'Search',
    [Parameter(ParameterSetName='Compare')][ValidateRange(1,64)][int]$Pairs = 4
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'compare-report.ps1')
if ($PSCmdlet.ParameterSetName -eq 'Replay') {
    Read-ComparisonManifest $Manifest -Render
    return
}

. (Join-Path $PSScriptRoot 'compare-sources.ps1')
. (Join-Path $PSScriptRoot 'compare-receipt.ps1')
if ($Experiment) {
    if ($Experiment -cnotmatch '\AP[1-9][0-9]*\z') { throw 'Expected a numbered experiment.' }
    . (Join-Path $PSScriptRoot 'compare-archive.ps1')
}
if ($Method) {
    . (Join-Path $PSScriptRoot 'compare-methods.ps1')
    Show-PreviousMethod $Method
}
$root = Split-Path -Parent $PSScriptRoot
$cache = Resolve-ComparisonInput $root 'out/comparisons/builds'
$directory = Join-Path $root ('out/comparisons/' + [guid]::NewGuid().ToString('N'))
$null = [IO.Directory]::CreateDirectory($cache)
$null = [IO.Directory]::CreateDirectory($directory)
$path = Join-Path $directory 'manifest.json'
$Workload = @{Search='Search'; Capture='Capture'; Ingest='Ingest'; IngestFile='IngestFile'; Pack='Pack'}[$Workload]
$check = @{Search='Performance'; Capture='FreshPage'; Ingest='Regression'; IngestFile='Regression'; Pack='Regression'}[$Workload]
$record = [ordered]@{
    format='WinClipboardX.compare.1'; status='running'; workload=$Workload
    scope=(Get-ComparisonScope $Workload)
    pairs=$Pairs; order='alternating'; first_arm=$FirstArm; started_utc=[datetime]::UtcNow.ToString('o')
    sources=[ordered]@{}; warmups=@(); runs=@()
}
if ($Experiment) { $record.experiment = $Experiment }
if ($Method) { $record.method = $Method }
function Save-Progress {
    $json = ConvertTo-Json -InputObject $record -Depth 12
    [IO.File]::WriteAllText("$path.tmp", $json)
    [IO.File]::Move("$path.tmp", $path, $true)
}

function Invoke-ComparisonRun([string]$Arm, [switch]$Warm) {
    $source = $record.sources[$Arm]
    $dir = Join-Path $cache $source.build_key
    $entry = Join-Path $dir 'scripts/run-check.ps1'
    $options = @()
    if ($check -eq 'Regression') {
        $options = @('-Filter',(Get-ComparisonFixtureFilter $Workload))
        $binary = 'debug/winclipboardx_tests.exe'
    } else {
        if (!$Warm) { $options = @('-SkipBuild') }
        $binary = 'release/performance_probe.exe'
    }
    $phase = if ($Warm) { 'warmup' } else { "$($record.runs.Count + 1)/$(2 * $Pairs)" }
    $record.current = [ordered]@{ phase=$phase; arm=$Arm; worker=$null }
    Save-Progress
    Write-Host "[compare] $phase $Arm $check"
    $PSNativeCommandUseErrorActionPreference = $false
    & (Join-Path $PSHOME 'pwsh.exe') -NoProfile -NonInteractive -File $entry $check @options 2>&1 |
        ForEach-Object {
            if ("$_" -match '^\[\w+\] pid=(\d+) log=(.+)[\\/]out[\\/]checks[\\/]([0-9a-f-]{36})[\\/]run.log$') {
                if ($record.current.worker -or $Matches[2] -ine $dir) { throw 'Unexpected worker directory.' }
                $record.current.worker = $Matches[3]
                $record.current.pid = [int]$Matches[1]
                Set-ComparisonWorker $cache $source.build_key $record.current.worker $record.current.pid
                Save-Progress
                Write-Host "[compare] worker=$($record.current.worker)"
            } elseif ("$_" -match 'Observation deadline reached') {
                $record.current.timed_out = $true
            }
        }
    $record.current.exit = $LASTEXITCODE
    if ($record.current.timed_out) { throw "Observation deadline reached at $phase $Arm. Inspect the worker before another run." }
    if ($LASTEXITCODE -or !$record.current.worker) { throw "Check failed at $phase $Arm. See the recorded worker log." }
    if ($Warm) {
        $source.build = Get-ComparisonBuildInfo $dir $Workload $record.environment $source.dependencies
        $source.binary_sha256 = (Get-FileHash -LiteralPath (Join-Path $dir "out/build/local/$binary")).Hash
    }
    $result = Read-ComparisonReceipt -Root $dir -Workload $Workload -Arm $Arm -WorkerId $record.current.worker -ExpectedSha256 $source.binary_sha256
    Assert-ComparisonIdle $cache
    if ($Warm) { $record.warmups += $result } else { $record.runs += $result }
    if (($record.warmups[0].cohort -join ',') -cne ($result.cohort -join ',')) {
        throw 'Input cohort changed. Retained the incomplete comparison.'
    }
    Save-Progress
}

Write-Host "[compare] $path"
# A single workspace may reuse its own build cache. Never run two measured
# binaries at once or reuse an already occupied build drive.
$lock = [IO.File]::Open((Join-Path $cache 'comparison.lock'), 'OpenOrCreate', 'ReadWrite', 'None')
try {
    Assert-ComparisonIdle $cache
    $compiler = (Get-Command g++.exe -CommandType Application | Select-Object -First 1).Source
    $record.current = @{phase='resolve'}
    $version = & $compiler -dumpfullversion
    if ($LASTEXITCODE) { throw 'Cannot identify GCC.' }
    $target = & $compiler -dumpmachine
    if ($LASTEXITCODE -or $target -ne 'x86_64-w64-mingw32') { throw 'Expected the project x64 MinGW toolchain.' }
    $record.environment = [ordered]@{
        arch=[Runtime.InteropServices.RuntimeInformation]::OSArchitecture.ToString()
        windows=[Environment]::OSVersion.Version.ToString()
        powershell=$PSVersionTable.PSVersion.ToString()
        gcc=$version; target=$target
        compiler_sha256=(Get-FileHash -LiteralPath $compiler).Hash
        cmake_sha256=(Get-FileHash -LiteralPath (Get-Command cmake.exe -CommandType Application | Select-Object -First 1).Source).Hash
        ninja_sha256=(Get-FileHash -LiteralPath (Get-Command ninja.exe -CommandType Application | Select-Object -First 1).Source).Hash
    }
    $record.sources.A = Get-BenchmarkSource $root $Baseline
    $record.sources.B = Get-BenchmarkSource $root $Candidate
    if ($record.sources.A.tree -ceq $record.sources.B.tree) { throw 'Select two distinct Git trees.' }
    Save-Progress
    foreach ($arm in 'A','B') {
        Write-Host "[compare] preparing $arm"
        $record.current = @{phase='prepare';arm=$arm}
        Save-Progress
        $null = Initialize-ComparisonBuild $root $cache $record.sources[$arm] $arm $Workload $record.environment.compiler_sha256 $directory
        if ($arm -eq 'B' -and $record.sources.A.harness_sha256 -cne $record.sources.B.harness_sha256) {
            throw 'The measurement harness changed between builds.'
        }
        Invoke-ComparisonRun $arm -Warm
    }
    foreach ($field in 'build','dependencies') {
        if (($record.sources.A[$field] | ConvertTo-Json -Compress) -cne
            ($record.sources.B[$field] | ConvertTo-Json -Compress)) {
            throw "Different $field inputs."
        }
    }
    for ($i=0; $i -lt $Pairs; ++$i) {
        $order = if (($i % 2 -eq 1) -xor ($FirstArm -ceq 'B')) { 'B','A' } else { 'A','B' }
        foreach ($arm in $order) { Invoke-ComparisonRun $arm }
    }
    $record.status = 'complete'
    $summary = Get-ComparisonSummary $record
    $record.Remove('current')
    $record.finished_utc = [datetime]::UtcNow.ToString('o')
    Save-Progress
    $digest = (Get-FileHash -LiteralPath $path).Hash.ToLowerInvariant()
    [IO.File]::WriteAllText("$path.sha256", $digest)
    $report = Read-ComparisonManifest $path
    if ($Experiment) {
        $archive = ConvertTo-ComparisonArchive $record $Experiment
        $saved = Join-Path $directory "$Experiment.json"
        [IO.File]::WriteAllText($saved, ($archive | ConvertTo-Json -Depth 12 -Compress) + [char]10)
        [IO.File]::WriteAllText("$saved.sha256", (Get-FileHash -LiteralPath $saved).Hash.ToLowerInvariant() + [char]10)
        $null = Read-ComparisonManifest $saved
        Write-Host "[compare] archive $saved"
    }
    [IO.File]::WriteAllText((Join-Path $directory 'summary.html'), (ConvertTo-ComparisonHtml $record $summary))
    $report | Set-Content -LiteralPath (Join-Path $directory 'summary.md') -Encoding utf8
    $summary | ConvertTo-Json -Depth 10 | Set-Content -LiteralPath (Join-Path $directory 'summary.json') -Encoding utf8
    $report
    Write-Host "[compare] verified $path"
} catch {
    $record.status='failed'
    $record.failure=$_.Exception.Message
    Save-Progress
    throw
} finally { $lock.Dispose() }

#requires -Version 7.0
# Static metrics only: no application, toolchain, project fixtures, or database.
$ErrorActionPreference = 'Stop'
. (Join-Path (Split-Path $PSScriptRoot) 'build-profile.ps1')
$base = if ($env:PI_SCRATCH_DIR) { $env:PI_SCRATCH_DIR } else { [IO.Path]::GetTempPath() }
$root = Join-Path $base ('wcx-profile-test-' + [guid]::NewGuid().ToString('N'))
$null = [IO.Directory]::CreateDirectory($root)

function Assert($condition, [string]$message) { if (-not $condition) { throw "FAILED: $message" } }
function New-Run([string]$name) {
    $dir = Join-Path $root $name
    $null = [IO.Directory]::CreateDirectory($dir)
    return $dir
}
function Event($stage, $start, $end, $cpu, $peak, $read, $write, $exitCode = 0, $output = '') {
    return [ordered]@{ stage=$stage; startMs=$start; endMs=$end; cpuMs=$cpu; peakCommitBytes=$peak
        readBytes=$read; writeBytes=$write; exitCode=$exitCode; output=$output }
}
function Add-Event($dir, $id, $event) {
    $json = ConvertTo-Json -InputObject $event -Compress -Depth 5
    [IO.File]::WriteAllText((Join-Path $dir "edge-$id.json"), $json)
}
function Invoke-Profile($dir, $status = 'ok') {
    $result = @(Write-BuildProfile -Directory $dir -Preset 'debug' -Target 'WinClipboardX' `
        -StartedUtc ([datetime]'2026-01-02T03:04:05Z') -ElapsedMs 123.5 -SetupMs 4.5 -SetupHostCpuMs 1.25 -SetupHostWorkingSetBytes 2048 -Status $status)
    Assert ($result.Count -eq 0) 'function must not emit success-stream objects'
    return (Get-Content -LiteralPath (Join-Path $dir 'build.json') -Raw | ConvertFrom-Json -AsHashtable)
}
function Expect-Rejection($dir, $status, $message) {
    $problem = ''
    try { $null = Invoke-Profile $dir $status } catch { $problem = $_.Exception.Message }
    Assert ($problem -and $problem.Contains($message)) "expected rejection containing '$message'; got '$problem'"
    Assert (-not [IO.File]::Exists((Join-Path $dir 'build.json'))) 'rejected report must not be published'
    Assert (@([IO.Directory]::GetFiles($dir, 'edge-*.json')).Count -gt 0) 'rejected raw metrics must remain'
}

try {
    $dir = New-Run 'overlap-and-serial'
    Add-Event $dir 1 (Event 'build' 0 100 90 500 1000 2000 0 '')
    $one = Event 'compile' 10 40 30 100 10 20 0 'obj/one.o'
    $one['argv'] = 'PRIVATE_ARGV_SENTINEL'
    Add-Event $dir 2 $one
    Add-Event $dir 3 (Event 'compile' 20 50 20 150 11 21 0 'obj/two.o')
    Add-Event $dir 4 (Event 'compile' 60 70 5 80 12 22 0 'obj/three.o')
    Add-Event $dir 5 (Event 'compile' 5 8 2 70 1 2 0 'obj/prefix.hpp.gch')
    Add-Event $dir 6 (Event 'compile' 8 10 2 60 1 2 0 'obj/prefix.PCH')
    Add-Event $dir 7 (Event 'link' 40 45 3 200 5 6 0 'bin/app.exe')
    Add-Event $dir 8 (Event 'link' 50 60 7 210 7 8 0 'bin/other.exe')
    Add-Event $dir 9 (Event 'configure' 0 5 1 20 2 3)
    [IO.File]::WriteAllText((Join-Path $dir 'edge-other.json.tmp'), 'not a consolidated event')
    [IO.File]::WriteAllText((Join-Path $dir 'unrelated.txt'), 'keep')
    $report = Invoke-Profile $dir
    Assert ($report.schemaVersion -eq 1 -and $report.preset -eq 'debug' -and $report.target -eq 'WinClipboardX' -and
        $report.status -eq 'ok' -and $report.elapsedMs -eq 123.5 -and $report.setupMs -eq 4.5 -and
        $report.setupHostCpuMs -eq 1.25 -and $report.setupHostWorkingSetBytesAtEnd -eq 2048 -and
        ([datetime]$report.startedUtc).ToUniversalTime() -eq ([datetime]'2026-01-02T03:04:05Z').ToUniversalTime()) 'run signature'
    $compile = $report.stages.compile
    Assert ($compile.count -eq 3 -and $compile.activeWallMs -eq 50 -and $compile.cpuMs -eq 55 -and
        $compile.readBytes -eq 33 -and $compile.writeBytes -eq 63 -and $compile.maxCommandPeakCommitBytes -eq 150) 'overlap union, summed resources, maximum not sum'
    Assert ($report.stages.link.count -eq 2 -and $report.stages.link.activeWallMs -eq 15) 'serial interval sum'
    Assert ($report.stages.pch.count -eq 2 -and $report.stages.pch.activeWallMs -eq 5) 'gch/pch classification'
    Assert ($report.stages.build.inclusive -and $report.stages.build.cpuMs -eq 90 -and
        $report.stages.build.maxCommandPeakCommitBytes -eq 500 -and -not $compile.inclusive) 'inclusive build not added to children'
    Assert ($report.stages.configure.count -eq 1 -and $report.commands.Count -eq 9) 'all recorded commands and stages'
    $command = @($report.commands | Where-Object output -eq 'obj/one.o')[0]
    Assert ($command.stage -eq 'compile' -and $command.category -eq 'compile' -and $command.elapsedMs -eq 30 -and
        $command.cpuMs -eq 30 -and $command.peakCommitBytes -eq 100 -and $command.exitCode -eq 0 -and $command.status -eq 'ok') 'command detail'
    $pch = @($report.commands | Where-Object output -eq 'obj/prefix.hpp.gch')[0]
    Assert ($pch.stage -eq 'compile' -and $pch.category -eq 'pch') 'original command stage retained'
    $text = [IO.File]::ReadAllText((Join-Path $dir 'build.json'))
    Assert (-not $text.Contains('PRIVATE_ARGV_SENTINEL')) 'no argv in report'
    Assert (@([IO.Directory]::GetFiles($dir, 'edge-*.json')).Count -eq 0 -and
        [IO.File]::Exists((Join-Path $dir 'edge-other.json.tmp')) -and
        [IO.File]::Exists((Join-Path $dir 'unrelated.txt'))) 'only consolidated raw files removed'
    Write-Host '[profile test] PASS overlap, serial, peaks, resources, classification and cleanup'

    $dir = New-Run 'no-op'
    $build = Event 'build' 100 101 1 2 3 4
    $build.Remove('output')
    Add-Event $dir 1 $build
    $report = Invoke-Profile $dir
    foreach ($name in 'compile','pch','link') {
        $stage = $report.stages[$name]
        Assert ($stage.status -eq 'not-recorded' -and $stage.count -eq 0 -and $stage.activeWallMs -eq 0 -and
            $stage.cpuMs -eq 0 -and $stage.readBytes -eq 0 -and $stage.writeBytes -eq 0 -and
            $stage.maxCommandPeakCommitBytes -eq 0) "no-op zeros: $name"
    }
    Write-Host '[profile test] PASS no-op'

    $dir = New-Run 'failed-partial'
    Add-Event $dir 1 (Event 'compile' 10 20 4 12 20 30 7 'obj/failed.o')
    $report = Invoke-Profile $dir 'failed'
    Assert ($report.status -eq 'failed' -and $report.stages.build.status -eq 'not-recorded' -and
        $report.stages.compile.status -eq 'failed' -and $report.stages.link.status -eq 'not-recorded' -and
        $report.commands[0].status -eq 'failed' -and $report.commands[0].exitCode -eq 7) 'partial failure retained'
    $dir = New-Run 'failed-before-native'
    $report = Invoke-Profile $dir 'failed'
    Assert ($report.status -eq 'failed' -and $report.stages.build.status -eq 'not-recorded' -and
        $report.commands.Count -eq 0) 'setup-only failure retained'
    Write-Host '[profile test] PASS partial and setup-only failure'

    $dir = New-Run 'missing-build'
    Add-Event $dir 1 (Event 'compile' 1 2 1 1 1 1)
    Expect-Rejection $dir 'ok' 'missing a build event'
    $dir = New-Run 'failed-command'
    Add-Event $dir 1 (Event 'build' 0 5 1 1 1 1)
    Add-Event $dir 2 (Event 'link' 1 2 1 1 1 1 13)
    Expect-Rejection $dir 'ok' 'failed command'
    Write-Host '[profile test] PASS success consistency and raw preservation'

    $cases = @(
        @{ name='missing'; field='cpuMs'; value=$null },
        @{ name='string'; field='startMs'; value='1' },
        @{ name='negative'; field='readBytes'; value=-1 },
        @{ name='fraction'; field='writeBytes'; value=1.5 },
        @{ name='order'; field='endMs'; value=0 },
        @{ name='output'; field='output'; value=@('not','a','path') }
    )
    foreach ($case in $cases) {
        $dir = New-Run ('invalid-' + $case.name)
        $event = Event 'compile' 1 2 1 1 1 1
        if ($case.name -eq 'missing') { $event.Remove($case.field) } else { $event[$case.field] = $case.value }
        Add-Event $dir 1 $event
        $message = if ($case.name -eq 'missing') { 'Missing metric' } else { 'Invalid' }
        Expect-Rejection $dir 'failed' $message
    }
    $dir = New-Run 'invalid-json'
    [IO.File]::WriteAllText((Join-Path $dir 'edge-1.json'), '{PRIVATE_ARGV_SENTINEL')
    Expect-Rejection $dir 'failed' 'Invalid build profile event JSON'
    $dir = New-Run 'array-json'
    $json = ConvertTo-Json -InputObject @(, (Event 'build' 1 2 1 1 1 1)) -Compress -Depth 5
    [IO.File]::WriteAllText((Join-Path $dir 'edge-1.json'), $json)
    Expect-Rejection $dir 'failed' 'Invalid build profile event stage'
    Write-Host '[profile test] PASS malformed metrics and interval rejection'

    $dir = New-Run 'large-counters'
    Add-Event $dir 1 (Event 'build' 0 10 1 1 1 1)
    Add-Event $dir 2 (Event 'compile' 1 2 1 9007199254740993 9007199254740993 1)
    Add-Event $dir 3 (Event 'compile' 3 4 1 2 3 1)
    $report = Invoke-Profile $dir
    Assert ($report.stages.compile.readBytes -eq 9007199254740996 -and
        $report.stages.compile.maxCommandPeakCommitBytes -eq 9007199254740993) 'integer counters retain precision'
    Write-Host '[profile test] PASS large integer precision'

    $dir = New-Run 'existing-report'
    Add-Event $dir 1 (Event 'build' 0 1 1 1 1 1)
    $destination = Join-Path $dir 'build.json'
    [IO.File]::WriteAllText($destination, 'original report')
    $problem = ''
    try { $null = Invoke-Profile $dir } catch { $problem = $_.Exception.Message }
    Assert ($problem -and [IO.File]::ReadAllText($destination) -ceq 'original report' -and
        [IO.File]::Exists((Join-Path $dir 'edge-1.json')) -and
        @([IO.Directory]::GetFiles($dir, '.build-*.tmp')).Count -eq 0) 'publication failure preserves previous report and raw event'
    Write-Host '[profile test] PASS atomic no-overwrite publication'
    Write-Host '[profile test] ALL PASS'
} finally {
    if ([IO.Directory]::Exists($root)) { [IO.Directory]::Delete($root, $true) }
}

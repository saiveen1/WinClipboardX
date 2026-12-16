#requires -Version 7.0
$ErrorActionPreference = 'Stop'
. (Join-Path (Split-Path $PSScriptRoot) 'compare-archive.ps1')

function Json($Value) { ConvertTo-Json -InputObject $Value -Depth 8 -Compress }
function Assert-Rejected($Case, [scriptblock]$Edit, $Experiment = 'P9876') {
    $copy = ConvertFrom-Json -InputObject $original -AsHashtable
    $null = & $Edit $copy
    try { $null = ConvertTo-ComparisonArchive $copy $Experiment } catch { return }
    throw "Accepted invalid archive input: $Case"
}

# A committed baseline and a staged candidate on the same commit.
$record = [ordered]@{
    format='WinClipboardX.compare.1'; status='complete'; order='alternating'; pairs=2
    workload='Search'; scope='active-read-only'; sources=[ordered]@{}; warmups=@(); runs=@()
    environment=@{ machine='PRIVATE_MACHINE' }; method='PRIVATE_NOTE'; current='PRIVATE_PATH'
}
foreach ($arm in 'B','A') {
    $record.sources[$arm] = @{
        commit='c'*40; tree=$arm*40; staged=($arm -eq 'B'); binary_sha256=$arm*64
        harness_sha256='d'*64; build_key='PRIVATE_SLOT'; archive_sha256='e'*64
    }
}
foreach ($i in 1..6) {
    $arm = ('A','B','A','B','B','A')[$i-1]
    $paint = @($i + 0.123456789) + @(7..2)
    $metrics = [ordered]@{
        repeat_paint_ms=$paint[1..6]; first_paint_ms=@($paint[0]); last_key_to_first_page_paint=$paint
        dispatch_ms=@(1..7); repository_wait_ms=@(1..7); first_prime_ms=@(0); first_post_prime_ms=@(0)
        last_key_to_long_text_preview_ready=@(1..7); message_dispatch_blocking=@(1..$i)
        key_message_blocking=@(1)*49; scheduled_key_delay=@(1)*49
    }
    if ($i -eq 4) { $metrics.message_dispatch_blocking[0] = 51 }
    $run = @{
        arm=$arm; binary_sha256=$arm*64; worker="00000000-0000-0000-0000-00000000000$i"
        log_sha256=('a','b','c','d','e','f')[$i-1]*64; report='PRIVATE_REPORT'; log='PRIVATE_LOG'
        cohort=@(30,18,12,10,8,4,3,3); metrics=$metrics; budgets_met=($i -ne 4)
    }
    if ($i -le 2) { $record.warmups += $run } else { $record.runs += $run }
}
$original = Json $record
$output = @(ConvertTo-ComparisonArchive -Record $record -Experiment P9876)
if ($output.Count -ne 1 -or (Json $record) -cne $original) { throw 'Expected a single result and unchanged input.' }
$archive = $output[0]
$jsonText = Json $archive
if ($jsonText -match 'PRIVATE_|00000000-' -or $archive.experiment -cne 'P9876' -or
    ($archive.Keys -join ',') -cne 'format,status,archive,experiment,workload,scope,pairs,order,sources,warmups,runs' -or
    ($archive.sources.Keys -join ',') -cne 'A,B') { throw 'Unexpected archive metadata.' }
foreach ($arm in 'A','B') {
    $source = $archive.sources[$arm]
    if (($source.Keys -join ',') -cne 'commit,tree,staged,binary_sha256,harness_sha256') { throw 'Unexpected build fields.' }
    foreach ($key in $source.Keys) {
        if ($source[$key] -cne $record.sources[$arm][$key]) { throw 'Changed build identity.' }
    }
}
foreach ($phase in 'warmups','runs') {
    if ($archive[$phase].Length -ne $record[$phase].Length) { throw 'Lost processes.' }
    for ($i=0; $i -lt $record[$phase].Length; ++$i) {
        $before = $record[$phase][$i]
        $after = $archive[$phase][$i]
        if (($after.Keys -join ',') -cne 'arm,binary_sha256,worker,cohort,metrics,budgets_met' -or
            $after.worker -cne $before.log_sha256 -or $after.arm -cne $before.arm -or
            (Json $after.cohort) -cne (Json $before.cohort) -or (Json $after.metrics) -cne (Json $before.metrics)) {
            throw 'Unexpected worker fields, process order or samples.'
        }
    }
}
$summary = Get-ComparisonSummary (ConvertFrom-Json -InputObject $jsonText -AsHashtable)
if ($summary.budget_misses.B -ne 1 -or $summary.metrics.first_paint_ms.candidate.count -ne 2) { throw 'Replay changed results.' }
$archive.runs[0].metrics.first_paint_ms[0] = 0
$archive.warmups[0].cohort[0] = 0
if ((Json $record) -cne $original) { throw 'Archive shares mutable arrays with input.' }

Assert-Rejected 'incomplete' { param($r) $r.status = 'running' }
Assert-Rejected 'invalid live order' { param($r) $r.runs = $r.runs[1,0,2,3] }
Assert-Rejected 'existing archive' {
    param($r)
    $r.archive = $true; $r.order = 'recorded'; $r.experiment = 'P123'
    foreach ($run in $r.runs + $r.warmups) { $run.worker = $run.log_sha256 }
}
Assert-Rejected 'staged flag' { param($r) $r.sources.B.staged = 'PRIVATE_PATH' }
Assert-Rejected 'missing digest' { param($r) $r.warmups[0].Remove('log_sha256') }
Assert-Rejected 'malformed digest' { param($r) $r.runs[0].log_sha256 = 'z'*64 }
Assert-Rejected 'duplicate digest' { param($r) $r.runs[1].log_sha256 = $r.warmups[0].log_sha256.ToUpperInvariant() }
foreach ($bad in 'P0','p12','P01','P1 extra','') { Assert-Rejected 'experiment' {} $bad }

'[comparison archive] PASS'

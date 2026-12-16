#requires -Version 7.0
# In-memory manifests only. No worker, store or report files.
$ErrorActionPreference = 'Stop'
. (Join-Path (Split-Path $PSScriptRoot) 'compare-report.ps1')

function Copy-Record($Record) {
    ConvertFrom-Json -InputObject (ConvertTo-Json -InputObject $Record -Compress -Depth 8) -AsHashtable
}

function New-Record($Workload, $Cohort, $Metrics, [switch]$Archive) {
    $record = @{
        format='WinClipboardX.compare.1'; status='complete'; workload=$Workload; pairs=1
        order='alternating'; scope='active-read-only'; sources=@{}; warmups=@(); runs=@()
    }
    if ($Workload -in 'Ingest','Pack') { $record.scope = 'isolated-memory' }
    if ($Workload -eq 'IngestFile') { $record.scope = 'isolated-file-wal' }
    if ($Archive) { $record.archive = $true; $record.experiment = 'P9876'; $record.order = 'recorded' }
    foreach ($arm in 'A','B') {
        $source = @{ commit=$arm*40; tree=$arm*40; binary_sha256=$arm*64 }
        if (!$Archive) {
            $source.harness_sha256 = 'd'*64
            $source.build = @{BUILD_TYPE='Release'; CXX_FLAGS=''; CXX_FLAGS_RELEASE='-O3 -DNDEBUG'}
            $source.cmake_sha256 = $source.preset_sha256 = $source.archive_sha256 = 'e'*64
            $source.dependencies = @{dependency='c'*64}
        }
        $record.sources[$arm] = $source
    }
    foreach ($i in 1..4) {
        $arm = if ($i % 2) { 'A' } else { 'B' }
        $worker = if ($Archive) { "$i"*64 } else { "00000000-0000-0000-0000-00000000000$i" }
        $run = @{ arm=$arm; worker=$worker; binary_sha256=$arm*64; cohort=$Cohort; metrics=$Metrics; budgets_met=$null }
        if ($Workload -eq 'Search') {
            $run.budgets_met = $true
            $run.prime_starts = $run.prime_returns = 1
        }
        if ($i -le 2) { $record.warmups += $run } else { $record.runs += $run }
    }
    # Give every process independent arrays, just as a replay would.
    Copy-Record $record
}

function Assert-Rejected($Record, $Fault, [scriptblock]$Edit) {
    $copy = Copy-Record $Record
    $null = & $Edit $copy
    try { $null = Get-ComparisonSummary $copy } catch { return }
    throw "Accepted invalid comparison: $Fault"
}

$search = New-Record Search @(20,18,12,9,6,4,3,3) @{
    last_key_to_first_page_paint=@(1..7); first_paint_ms=@(1); repeat_paint_ms=@(2..7)
    first_prime_ms=@(0); first_post_prime_ms=@(0); dispatch_ms=@(1..7); repository_wait_ms=@(1..7)
    last_key_to_long_text_preview_ready=@(1..7); message_dispatch_blocking=@(1,2)
    key_message_blocking=@(1)*49; scheduled_key_delay=@(1)*49
}
$search.warmups[0].metrics.message_dispatch_blocking = @(100)
$search.warmups[0].budgets_met = $false
$summary = Get-ComparisonSummary $search
if ($summary.budget_misses.A -ne 0 -or $summary.metrics.message_dispatch_blocking.baseline.count -ne 2) {
    throw 'Warmups affected measured results.'
}
Assert-Rejected $search 'missing warmups' { param($r) $r.Remove('warmups') }
Assert-Rejected $search 'warmup order' { param($r) $r.warmups = $r.warmups[1,0] }
Assert-Rejected $search 'first arm mismatch' { param($r) $r.first_arm = 'B' }
Assert-Rejected $search 'noncanonical arm' { param($r) $r.first_arm = 'a' }
$reversed = Copy-Record $search
$reversed.first_arm = 'B'
$reversed.runs = $reversed.runs[1,0]
$null = Get-ComparisonSummary $reversed
Assert-Rejected $reversed 'reversed measured order without flag' { param($r) $r.Remove('first_arm') }
Assert-Rejected $search 'duplicate worker across phases' { param($r) $r.runs[1].worker = $r.warmups[0].worker }
Assert-Rejected $search 'invalid worker ID' { param($r) $r.runs[0].worker = 'unknown' }
Assert-Rejected $search 'same tree' { param($r) $r.sources.B.tree = $r.sources.A.tree }
Assert-Rejected $search 'missing harness' { param($r) $r.sources.A.Remove('harness_sha256') }
Assert-Rejected $search 'different harnesses' { param($r) $r.sources.B.harness_sha256 = 'f'*64 }
Assert-Rejected $search 'warmup binary' { param($r) $r.warmups[1].binary_sha256 = $r.sources.A.binary_sha256 }
Assert-Rejected $search 'measured binary' { param($r) $r.runs[0].binary_sha256 = $r.sources.B.binary_sha256 }
Assert-Rejected $search 'warmup sample' { param($r) $r.warmups[0].metrics.dispatch_ms[2] = '3' }
Assert-Rejected $search 'warmup budget' { param($r) $r.warmups[0].budgets_met = $true }
Assert-Rejected $search 'first paint' { param($r) $r.runs[1].metrics.first_paint_ms[0] = 2 }
Assert-Rejected $search 'repeat paint order' { param($r) $r.warmups[0].metrics.repeat_paint_ms = @(7..2) }
Assert-Rejected $search 'warmup cohort' { param($r) $r.warmups[1].cohort[1] = 17 }
Assert-Rejected $search 'joined cohort' { param($r) $r.runs[1].cohort = $r.runs[0].cohort -join ',' }
Assert-Rejected $search 'numeric string' { param($r) $r.runs[0].cohort[1] = '18' }
Assert-Rejected $search 'wrong cohort length' { param($r) $r.runs[0].cohort = @(1..7) }
Assert-Rejected $search 'negative prefix' { param($r) foreach ($run in $r.runs + $r.warmups) { $run.cohort[0] = -1 } }
Assert-Rejected $search 'final count' { param($r) foreach ($run in $r.runs + $r.warmups) { $run.cohort[7] = 2 } }
Assert-Rejected $search 'recorded order without archive' { param($r) $r.order = 'recorded' }
Assert-Rejected $search 'archive flag type' { param($r) $r.archive = 'false' }
Assert-Rejected $search 'different flags' { param($r) $r.sources.B.build.CXX_FLAGS_RELEASE='-O0' }
Assert-Rejected $search 'missing source digest' { param($r) $r.sources.A.Remove('archive_sha256') }
Assert-Rejected $search 'missing B build' { param($r) $r.sources.B.Remove('build') }
Assert-Rejected $search 'both builds removed' { param($r) foreach ($s in $r.sources.Values) { $s.Remove('build') } }
Assert-Rejected $search 'different dependencies' { param($r) $r.sources.B.dependencies.dependency='f'*64 }
Assert-Rejected $search 'unverified dependency' { param($r) foreach ($s in $r.sources.Values) { $s.dependencies.dependency='FetchContent' } }
Assert-Rejected $search 'prime counters' { param($r) $r.runs[1].prime_returns=2 }
Assert-Rejected $search 'missing prime count' { param($r) $r.runs[0].Remove('prime_returns') }
Assert-Rejected $search 'false prime timing' { param($r) $r.runs[0].prime_returns=0; $r.runs[0].metrics.first_prime_ms[0]=1 }
$cancelled = Copy-Record $search
$cancelled.runs[0].metrics.first_prime_ms[0] = 50
$cancelled.runs[1].prime_returns = 0
$cancelledSummary = Get-ComparisonSummary $cancelled
if ($cancelledSummary.metrics.Contains('first_prime_ms') -or $cancelledSummary.metrics.Contains('first_post_prime_ms') -or
    $cancelledSummary.metrics.first_paint_ms.pairs -ne 1) { throw 'Cancelled prime counted as a faster measurement.' }

$capture = New-Record Capture @(10,2,50,60,70,4096,0) @{
    hash_ms=@(1)*7; lookup_ms=@(2)*7; combined_ms=@(3)*7; terms_ms=@(4)*7; screen_ms=@(5)*7
    peak_working_set_bytes=@(10); peak_commit_bytes=@(20)
}
$null = Get-ComparisonSummary $capture
Assert-Rejected $capture 'non-search budget' { param($r) $r.runs[0].budgets_met = $false }
Assert-Rejected $capture 'capture sum' { param($r) $r.runs[1].metrics.combined_ms[6] = 4 }
Assert-Rejected $capture 'capture peak' { param($r) $r.warmups[1].metrics.peak_commit_bytes[0] = 0 }
Assert-Rejected $capture 'capture count' { param($r) foreach ($run in $r.runs + $r.warmups) { $run.cohort[1] = 3 } }
Assert-Rejected $capture 'empty capture' { param($r) foreach ($run in $r.runs + $r.warmups) { $run.cohort[4] = 0 } }
Assert-Rejected $capture 'changed database size' { param($r) $r.runs[1].cohort[5] = 8192 }
Assert-Rejected $capture 'changed mapping' { param($r) $r.warmups[1].cohort[6] = 1024 }
Assert-Rejected $capture 'missing actual size and mapping' { param($r) foreach ($run in $r.runs + $r.warmups) { $run.cohort = $run.cohort[0..4] } }

$ingest = @{}
foreach ($n in 128,8192,262144,2097152) {
    $ingest["insert_${n}_ms"] = $ingest["repeat_${n}_ms"] = @(1..7)
}
$history = New-Record Ingest @(128,8192,262144,2097152) $ingest -Archive
$history.runs = $history.runs[1,0]
$null = Get-ComparisonSummary $history
Assert-Rejected $history 'partial archive warmups' { param($r) $r.warmups = @($r.warmups[0]) }
$null = $history.Remove('warmups')
$null = Get-ComparisonSummary $history
Assert-Rejected $history 'missing archive marker' { param($r) $r.Remove('archive') }
Assert-Rejected $history 'unnumbered archive' { param($r) $r.experiment = 'experiment' }
Assert-Rejected $history 'alternating archive' { param($r) $r.order = 'alternating' }
Assert-Rejected $history 'invalid worker digest' { param($r) $r.runs[0].worker = 'g'*64 }
Assert-Rejected $history 'incorrect ingest sizes' { param($r) foreach ($run in $r.runs) { $run.cohort[2] = 123 } }
$memory = Copy-Record $history
foreach ($run in $memory.runs) {
    $run.metrics.peak_working_set_bytes = @(60000)
    $run.metrics.peak_commit_bytes = @(40000)
}
$null = Get-ComparisonSummary $memory
Assert-Rejected $memory 'ingest memory count' { param($r) $r.runs[0].metrics.peak_commit_bytes = @(100,100) }
Assert-Rejected $memory 'ingest memory type' { param($r) $r.runs[1].metrics.peak_working_set_bytes = @(1.25) }
$disk = New-Record IngestFile @(128,8192,4,2,2) @{
    insert_128_ms=@(1..7); repeat_128_ms=@(1..7); insert_8192_ms=@(1..7); repeat_8192_ms=@(1..7)
}
$null = Get-ComparisonSummary $disk
Assert-Rejected $disk 'file scope' { param($r) $r.scope = 'isolated-memory' }
Assert-Rejected $disk 'changed synchronous setting' { param($r) $r.runs[1].cohort[4] = 1 }
Assert-Rejected $disk 'memory workload' { param($r) $r.workload = 'Ingest'; $r.scope = 'isolated-memory' }
foreach ($run in $disk.warmups + $disk.runs) {
    foreach ($metric in 'insert_128_mcycles','repeat_128_mcycles','insert_8192_mcycles','repeat_8192_mcycles') {
        $run.metrics[$metric] = @(1..7)
    }
}
$null = Get-ComparisonSummary $disk
Assert-Rejected $disk 'incomplete cycle counts' { param($r) $r.warmups[1].metrics.Remove('repeat_8192_mcycles') }
$packed = New-Record Pack @(8388608,9000000,20000) @{
    pack_ms=@(1..7); pack_mcycles=@(2..8); peak_working_set_bytes=@(8192); peak_commit_bytes=@(16384)
}
$null = Get-ComparisonSummary $packed
Assert-Rejected $packed 'mismatched packed size' { param($r) $r.runs[1].cohort[2] = 12345 }
Assert-Rejected $packed 'unprofitable frame' { param($r) foreach ($run in $r.runs + $r.warmups) { $run.cohort[2] = 9000000 } }

'[comparison integrity] PASS'

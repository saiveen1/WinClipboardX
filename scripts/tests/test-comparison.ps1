#requires -Version 7.0
# Offline only. No check in this file launches an executable or opens a store.
$ErrorActionPreference = 'Stop'
$scripts = Split-Path -Parent $PSScriptRoot
foreach ($component in 'statistics','receipt','integrity','archive','sources','methods','methods-html','json') {
    $messages = @(& (Join-Path $PSScriptRoot "test-compare-$component.ps1"))
    if ($messages.Count -ne 1 -or $messages[0] -cne "[comparison $component] PASS") {
        throw "Missing verified $component marker."
    }
    Write-Host $messages[0]
}
. (Join-Path $scripts 'compare-report.ps1')
$root = Split-Path -Parent $scripts
function Assert-ReplayFails($Data) {
    try { $null = Get-ComparisonSummary $Data } catch { return }
    throw 'An invalid comparison was accepted.'
}
. (Join-Path $scripts 'compare-methods.ps1')
$rows = @(Get-ComparisonMethods)
$archives = @(Get-ChildItem -LiteralPath (Join-Path $root 'benchmarks/replays') -Filter '*.json' -File)
foreach ($id in 'P199','P200','P220','P221') {
    if ($archives.BaseName -cnotcontains $id) { throw "Missing reference archive $id." }
}
foreach ($id in $archives.BaseName) {
    $path = Join-Path $root "benchmarks/replays/$id.json"
    if ($rows.id -cnotcontains $id) { throw "Missing method for $id." }
    $item = $rows | Where-Object id -CEQ $id
    $report = Read-ComparisonManifest $path -CatalogId $id -CatalogMethod $item.method
    $record = Get-Content -LiteralPath $path -Raw | ConvertFrom-Json -AsHashtable
    $stats = Get-ComparisonSummary $record
    $page = ConvertTo-ComparisonHtml $record $stats
    if ([regex]::Matches($page, '<details ').Count -ne $record.runs.Count -or
        [regex]::Matches($page, '<details class=.bad.').Count -ne ($stats.budget_misses.A + $stats.budget_misses.B) -or
        $page -match '(?i)<script|https?://|[a-z]:\\' -or $page.Contains($record.runs[0].worker)) {
        throw 'HTML output has missing samples, invalid budget labels or unexpected external details.'
    }
    $metrics = $stats.metrics
    if ($report.Count -lt 10) { throw 'Missing readable replay report.' }
    if ($id -eq 'P199' -and ($stats.scope -cne 'isolated-memory' -or $metrics.repeat_2097152_ms.faster_pairs -ne 6)) {
        throw 'Isolated ingest replay changed.'
    }
    if ($id -eq 'P200' -and ($metrics.combined_ms.candidate.count -ne 28 -or
        $metrics.combined_ms.faster_pairs -ne 4 -or $metrics.peak_working_set_bytes.baseline.count -ne 4 -or
        [math]::Abs($metrics.screen_ms.candidate.median - 87.455) -gt 0.001)) { throw 'Large text replay changed.' }
    if ($id -eq 'P220' -and ($stats.budget_misses.B -ne 1 -or
        $metrics.last_key_to_first_page_paint.faster_pairs -ne 5 -or
        [math]::Abs($metrics.last_key_to_first_page_paint.candidate.p95 - 108.8656) -gt 0.000001)) {
        throw 'Search tail or budget breach lost.'
    }
    if ($id -eq 'P221' -and (!$record.sources.B.staged -or $metrics.first_prime_ms.faster_pairs -ne 3 -or
        $metrics.first_paint_ms.slower_pairs -ne 4 -or $metrics.first_paint_ms.median_change_percent -le 0)) {
        throw 'Rejected candidate changed during replay.'
    }
    Write-Host "[replay] $id matched"
}
$record = Get-Content -LiteralPath (Join-Path $root 'benchmarks/replays/P220.json') -Raw | ConvertFrom-Json -AsHashtable
$record.status = 'failed'
Assert-ReplayFails $record
$record.status = 'complete'
$record.runs[0].budgets_met = !$record.runs[0].budgets_met
Assert-ReplayFails $record
$record.runs[0].budgets_met = !$record.runs[0].budgets_met
$record.runs[1].cohort[0]++
Assert-ReplayFails $record
$record.runs[1].cohort[0]--
$record.runs[1].worker = $record.runs[0].worker
Assert-ReplayFails $record
'[comparison protocol] PASS'

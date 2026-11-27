param(
    [switch]$SkipBuild,
    [switch]$EnforceBudgets,
    [switch]$PageDiagnostic,
    [ValidateSet('Real','Synthetic')][string]$Mode = 'Real',
    [string]$DatabasePath,
    [string]$Term,
    [string]$DatasetDirectory,
    [string]$ProbePath,
    [ValidateSet('rare_ascii', 'rare_cjk', 'common', 'no_match')]
    [string]$Query,
    [switch]$PassThru,
    [switch]$QueuedSuffixDiagnostic,
    [switch]$FreshPage,
    [ValidateSet('0','128','256','512')][string]$MappingMiB,
    [switch]$PreviewMiss,
    [switch]$SelectionPreview,
    [switch]$SupersededPreview,
    [switch]$PrefixFirst,
    [switch]$PrefixIds,
    [switch]$SpaceRead,
    [ValidateSet('Create','Verify','Measure')][string]$ReferenceAction,
    [guid]$SpaceTrialId,
    [string]$SpaceTrialScratch
)

$ErrorActionPreference = 'Stop'
if ($ReferenceAction) {
    if ($PSBoundParameters.Count -ne 3 -or !$SpaceTrialScratch -or !$SpaceTrialId -or $SpaceTrialId -eq [guid]::Empty) { throw 'Invalid reference experiment parameters.' }
    if ($ReferenceAction -eq 'Measure') {
        & (Join-Path $PSScriptRoot 'ensure-build-env.ps1') release space_native_probe
        if (!$?) { throw 'Native reference probe build failed.' }
    }
    & (Join-Path $PSScriptRoot 'space-reference.ps1') -Action $ReferenceAction -SessionScratch $SpaceTrialScratch -RunId $SpaceTrialId
    exit $LASTEXITCODE
}
if ($SpaceRead) {
    if ($PSBoundParameters.Count -ne 1) { throw 'SpaceRead is a standalone live read-only experiment.' }
    & (Join-Path $PSScriptRoot 'ensure-build-env.ps1') release space_read_probe
    $exe = Join-Path (Split-Path -Parent $PSScriptRoot) 'out/build/local/release/space_read_probe.exe'
    Write-Host ('space_read_sha256=' + (Get-FileHash -LiteralPath $exe).Hash)
    $verified = $false
    & $exe | ForEach-Object { if ($_ -ceq 'space_read_verified=1') { $verified = $true }; Write-Output $_ }
    if ($LASTEXITCODE -ne 0 -or !$verified) { throw 'Missing successful live space-read receipt.' }
    return
}
if ($PSBoundParameters.ContainsKey('SpaceTrialId') -or $PSBoundParameters.ContainsKey('SpaceTrialScratch')) {
    if ($PSBoundParameters.Count -ne 2 -or !$SpaceTrialScratch -or !$SpaceTrialId -or $SpaceTrialId -eq [guid]::Empty) { throw 'The snapshot experiment requires only its private session and one-time grant.' }
    & (Join-Path $PSScriptRoot 'space-priority-trial.ps1') -SessionScratch $SpaceTrialScratch -RunId $SpaceTrialId
    exit $LASTEXITCODE
}
$mappingSpecified = $PSBoundParameters.ContainsKey('MappingMiB')
$requestedMappingMiB = if ($mappingSpecified) { [int]$MappingMiB } else { $null }
. (Join-Path $PSScriptRoot 'performance-report-validation.ps1')
$root = Split-Path -Parent $PSScriptRoot
$prefixDiagnostic = if ($PrefixIds) { 'prefix-ids' } elseif ($PrefixFirst) { 'prefix-first' }
if ($prefixDiagnostic -and (($PrefixFirst -and $PrefixIds) -or $Mode -ne 'Real' -or $PageDiagnostic -or $QueuedSuffixDiagnostic -or $FreshPage -or
    $SelectionPreview -or $SupersededPreview -or $EnforceBudgets -or $mappingSpecified -or $PreviewMiss -or
    $PSBoundParameters.ContainsKey('DatabasePath') -or $PSBoundParameters.ContainsKey('Term'))) {
    throw 'Prefix-first diagnostic requires the active real database and no other diagnostics or options.'
}
if ($SupersededPreview -and ($Mode -ne 'Real' -or $PageDiagnostic -or $QueuedSuffixDiagnostic -or $FreshPage -or $SelectionPreview -or
    $EnforceBudgets -or $mappingSpecified -or $PreviewMiss)) {
    throw 'Superseded-preview diagnostic requires real mode and no other diagnostics, budgets, mapping or preview-miss option.'
}
if ($SelectionPreview -and ($Mode -ne 'Real' -or $PageDiagnostic -or $QueuedSuffixDiagnostic -or $FreshPage -or
    $EnforceBudgets -or $mappingSpecified -or $PreviewMiss)) {
    throw 'Selection-preview diagnostic requires real mode and no other diagnostics, budgets, mapping or preview-miss option.'
}
if ($PageDiagnostic -and ($Mode -ne 'Real' -or $EnforceBudgets)) { throw 'Page diagnostic is separate from performance acceptance.' }
if ($QueuedSuffixDiagnostic -and ($Mode -ne 'Real' -or $PageDiagnostic -or $EnforceBudgets -or ($Term -and $Term.Length -lt 5))) {
    throw 'Queued-suffix diagnostic requires real mode, at least five input characters and no acceptance budgets.'
}
if ($FreshPage -and ($Mode -ne 'Real' -or $PageDiagnostic -or $QueuedSuffixDiagnostic -or $EnforceBudgets)) {
    throw 'Fresh-page diagnostic requires real mode and no other diagnostics or acceptance budgets.'
}
if ($mappingSpecified -and -not $FreshPage) { throw '-MappingMiB requires -FreshPage.' }
if ($PreviewMiss -and -not $FreshPage) { throw '-PreviewMiss requires -FreshPage.' }
if ($PreviewMiss -and $mappingSpecified) { throw '-PreviewMiss cannot be combined with -MappingMiB.' }
if ($Mode -eq 'Real' -and ($Query -or $DatasetDirectory)) { throw 'Use -Mode Synthetic with -Query or -DatasetDirectory.' }
if ($Mode -eq 'Synthetic' -and ($DatabasePath -or $Term)) { throw '-DatabasePath and -Term require real mode.' }
if ($DatabasePath) {
    if (-not (Test-Path -LiteralPath $DatabasePath -PathType Leaf)) { throw 'Real database file not found.' }
    $DatabasePath = (Resolve-Path -LiteralPath $DatabasePath).Path
}
if ($ProbePath) {
    if (-not $SkipBuild) { throw 'Use -SkipBuild when selecting an already-built -ProbePath.' }
    $ProbePath = (Resolve-Path -LiteralPath $ProbePath).Path
}
if ($DatasetDirectory) {
    $DatasetDirectory = (Resolve-Path -LiteralPath $DatasetDirectory).Path
    if (-not (Test-Path -LiteralPath (Join-Path $DatasetDirectory 'dataset.json') -PathType Leaf)) {
        throw 'The supplied dataset must have been prepared by performance_probe.'
    }
}
if (-not $SkipBuild) {
    & (Join-Path $PSScriptRoot 'ensure-build-env.ps1') release performance_probe
}
Push-Location -LiteralPath $root
try {
    $probe = if ($ProbePath) { $ProbePath } else { Join-Path $root 'out\build\local\release\performance_probe.exe' }
    if (-not (Test-Path -LiteralPath $probe)) { throw "Missing performance executable: $probe" }
    $run = Join-Path $root ('out\performance\' + (Get-Date -Format 'yyyyMMdd-HHmmss') + '-' + [guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Path $run | Out-Null
    $metadata = @{
        probe_sha256 = (Get-FileHash -LiteralPath $probe -Algorithm SHA256).Hash
        mode = $Mode.ToLowerInvariant()
        started_utc = [DateTime]::UtcNow.ToString('o')
    }
    if ($Mode -eq 'Real') {
        Write-Host 'Measuring the real clipboard database (read-only; contents are not reported).'
        $probeArguments = @('--measure-real')
        if ($PageDiagnostic) { $probeArguments += '--page-diagnostic' }
        if ($QueuedSuffixDiagnostic) { $probeArguments += '--queued-suffix'; $metadata.delivery = 'queued_suffix' }
        if ($SelectionPreview) { $probeArguments += '--selection-preview'; $metadata.diagnostic = 'selection_preview' }
        if ($SupersededPreview) { $probeArguments += '--superseded-preview'; $metadata.diagnostic = 'superseded_preview' }
        if ($prefixDiagnostic) { $probeArguments += "--$prefixDiagnostic"; $metadata.diagnostic = $prefixDiagnostic.Replace('-', '_') }
        if ($FreshPage) {
            $probeArguments += '--fresh-page'
            if ($PreviewMiss) { $probeArguments += '--preview-miss'; $metadata.preview_miss = $true }
            if ($mappingSpecified) { $probeArguments += @('--mapping-mib', $MappingMiB) }
            $metadata.diagnostic = 'fresh_page'
            $metadata.requested_mapping_mib = $requestedMappingMiB
        }
        if ($DatabasePath) { $probeArguments += @('--database', $DatabasePath) }
        if ($Term) { $probeArguments += @('--term', $Term) }
        $metadata.database_source = if ($DatabasePath) { 'explicit' } else { 'active' }
    } else {
        $dataset = if ($DatasetDirectory) { $DatasetDirectory } else { Join-Path $run 'dataset' }
        if (-not $DatasetDirectory) {
            Write-Host "Preparing fixed synthetic dataset: $run"
            & $probe --prepare $dataset
            if ($LASTEXITCODE -ne 0) { throw 'Performance dataset preparation failed' }
        } else {
            Write-Host "Reusing fixed synthetic dataset: $dataset"
        }
        $metadata.dataset = $dataset
        $metadata.query = if ($Query) { $Query } else { 'mixed' }
        $probeArguments = @('--measure', $dataset)
        if ($Query) { $probeArguments += @('--query', $Query) }
    }
    $metadata | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $run 'run.json') -Encoding utf8
    if ($EnforceBudgets) { $probeArguments += '--strict' }
    # Capture the native exit code ourselves, even if the caller enables native-command errors.
    $PSNativeCommandUseErrorActionPreference = $false
    $json = & $probe @probeArguments
    $probeExitCode = $LASTEXITCODE
    if ($probeExitCode -ne 0 -and -not ($EnforceBudgets -and $probeExitCode -eq 2)) {
        throw "Performance measurement failed (exit $probeExitCode); inspect probe diagnostics."
    }
    if ($prefixDiagnostic) {
        try {
            $document = [System.Text.Json.JsonDocument]::Parse(($json -join "`n"), [System.Text.Json.JsonDocumentOptions]::new())
            try {
                $reportRoot = $document.RootElement
                Assert-PreviewReportFields $reportRoot @('mode','verification','samples') 'prefix-first'
                $modeValue = $reportRoot.GetProperty('mode')
                $verification = $reportRoot.GetProperty('verification')
                $samples = $reportRoot.GetProperty('samples')
                if ($modeValue.ValueKind -ne [System.Text.Json.JsonValueKind]::String -or $modeValue.GetString() -cne $metadata.diagnostic -or
                    $verification.ValueKind -ne [System.Text.Json.JsonValueKind]::Object -or
                    $samples.ValueKind -ne [System.Text.Json.JsonValueKind]::Array -or $samples.GetArrayLength() -ne 16) { throw 'Invalid prefix-first report.' }
                Assert-PreviewReportFields $verification @('medium_total','sparse_total','zero_total','rows_compared','fields_equal') 'prefix-first verification'
                foreach ($name in 'medium_total','sparse_total','zero_total','rows_compared') {
                    if (!(Test-PreviewReportCounter ($verification.GetProperty($name)))) { throw 'Invalid prefix-first verification count.' }
                }
                if ($verification.GetProperty('fields_equal').ValueKind -ne [System.Text.Json.JsonValueKind]::True) { throw 'Prefix-first projections differ.' }
                $seen = [System.Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
                $timings = 'prefix_paint_ms','suffix_paint_ms','sequence_ms'
                $fields = @('pair','arm','immediate','prefix_total','suffix_total','suffix_count_path','prime_started','count_ready_ms') + $timings
                foreach ($row in $samples.EnumerateArray()) {
                    $ordered = $PrefixIds -and $row.GetProperty('arm').GetString() -ceq 'B'
                    $rowFields = if ($ordered) { $fields + @('ordered_ids_ms','project_fields_ms') } else { $fields }
                    Assert-PreviewReportFields $row $rowFields $prefixDiagnostic
                    if ($ordered) {
                        $parts = Get-PreviewReportTimings $row @('ordered_ids_ms','project_fields_ms','prefix_paint_ms') $prefixDiagnostic
                        if ($parts.ordered_ids_ms -le 0 -or $parts.project_fields_ms -le 0 -or
                            $parts.ordered_ids_ms + $parts.project_fields_ms -gt $parts.prefix_paint_ms) { throw 'Invalid ordered prefix timing.' }
                    }
                    if ($row.GetProperty('prime_started').ValueKind -notin @([System.Text.Json.JsonValueKind]::True, [System.Text.Json.JsonValueKind]::False)) { throw 'Invalid prefix-first prime state.' }
                    if ($row.GetProperty('count_ready_ms').ValueKind -ne [System.Text.Json.JsonValueKind]::Null) {
                        $null = Get-PreviewReportTimings $row @('count_ready_ms') 'prefix-first'
                    }
                    $pair = $row.GetProperty('pair')
                    $arm = $row.GetProperty('arm')
                    $immediate = $row.GetProperty('immediate')
                    $countPath = $row.GetProperty('suffix_count_path')
                    if ($pair.ValueKind -ne [System.Text.Json.JsonValueKind]::Number -or $pair.GetRawText() -cnotmatch '^[1-4]$' -or
                        $arm.ValueKind -ne [System.Text.Json.JsonValueKind]::String -or $arm.GetString() -cnotin 'A','B' -or
                        $immediate.ValueKind -notin @([System.Text.Json.JsonValueKind]::True, [System.Text.Json.JsonValueKind]::False) -or
                        $countPath.ValueKind -ne [System.Text.Json.JsonValueKind]::String -or $countPath.GetString() -cnotin 'full','narrow','cache') { throw 'Invalid prefix-first sample.' }
                    $key = $pair.GetRawText() + ':' + $arm.GetString() + ':' + $immediate.GetRawText()
                    if (-not $seen.Add($key)) { throw 'Duplicate prefix-first sample.' }
                    $null = Get-PreviewReportTimings $row $timings 'prefix-first'
                    $prefixTotal = $row.GetProperty('prefix_total')
                    if (($prefixTotal.ValueKind -ne [System.Text.Json.JsonValueKind]::Null -and !(Test-PreviewReportCounter $prefixTotal)) -or
                        !(Test-PreviewReportCounter ($row.GetProperty('suffix_total')))) { throw 'Invalid prefix-first total.' }
                }
            } finally { $document.Dispose() }
        } catch { throw "$prefixDiagnostic measurement returned an invalid report; inspect probe diagnostics." }
        $path = Join-Path $run "$prefixDiagnostic.json"
        $json | Set-Content -LiteralPath $path -Encoding utf8
        $receipt = Get-Item -LiteralPath $path
        if ($receipt -isnot [IO.FileInfo] -or $receipt.Name -cne "$prefixDiagnostic.json" -or
            -not [IO.File]::Exists($receipt.FullName)) { throw 'Missing validated prefix-first report.' }
        Write-Host "$prefixDiagnostic diagnostic (not acceptance): $path"
        if ($PassThru) { $receipt }
        return
    }
    if ($SelectionPreview -or $SupersededPreview) {
        $diagnostic = if ($SupersededPreview) { 'Superseded-preview' } else { 'Selection-preview' }
        $reportName = $diagnostic.ToLowerInvariant() + '.json'
        try {
            $reportJson = $json -join "`n"
            if ($SupersededPreview) { Assert-SupersededPreviewReport -Json $reportJson }
            else { Assert-SelectionPreviewReport -Json $reportJson }
        } catch { throw "$diagnostic measurement returned an invalid report; inspect probe diagnostics." }
        $path = Join-Path $run $reportName
        $json | Set-Content -LiteralPath $path -Encoding utf8
        $receipt = Get-Item -LiteralPath $path
        if ($receipt -isnot [IO.FileInfo] -or $receipt.Name -cne $reportName -or
            -not [IO.File]::Exists($receipt.FullName)) { throw "Missing validated $($diagnostic.ToLowerInvariant()) report." }
        Write-Host "$diagnostic diagnostic (not acceptance): $path"
        if ($PassThru) { $receipt }
        return
    }
    if ($FreshPage) {
        try {
            $null = ConvertFrom-FreshPageReport -Json ($json -join "`n") -RequestedMappingMiB $requestedMappingMiB -PreviewMiss:$PreviewMiss
        } catch { throw 'Fresh-page measurement returned an invalid report; inspect probe diagnostics.' }
        $path = Join-Path $run 'fresh-page.json'
        $json | Set-Content -LiteralPath $path -Encoding utf8
        Write-Host "Fresh-page diagnostic (not acceptance): $path"
        if ($PassThru) { Get-Item -LiteralPath $path }
        return
    }
    if ($PageDiagnostic) {
        $diagnostic = ($json -join "`n") | ConvertFrom-Json
        if ($diagnostic.mode -cne 'page_diagnostic' -or -not $diagnostic.rows) { throw 'Invalid page diagnostic.' }
        $path = Join-Path $run 'page-diagnostic.json'
        $json | Set-Content -LiteralPath $path -Encoding utf8
        Write-Host "Page diagnostic (not acceptance): $path"
        return
    }
    if ($QueuedSuffixDiagnostic) {
        $d = ($json -join "`n") | ConvertFrom-Json
        if ($d.mode -cne 'queued_suffix_diagnostic' -or $d.sample_counts -isnot [array] -or $d.sample_counts.Count -ne 7 -or
            $d.first_page_paint.sample_count -ne 7 -or $d.concurrent_change_observed -isnot [bool] -or
            !(Test-PerformanceCount $d.final_repository_count)) { throw 'Invalid queued-suffix diagnostic.' }
        foreach ($count in $d.sample_counts) { if (!(Test-PerformanceCount $count)) { throw 'Invalid queued-suffix count.' } }
        Assert-PerformanceSamples $d.first_page_paint $false
        if ($null -ne $d.PSObject.Properties['initial_prefix_pages_settled']) {
            Assert-PerformanceSamples $d.initial_prefix_pages_settled $false
            if ($d.initial_prefix_pages_settled.sample_count -ne 7) { throw 'Incomplete queued-prefix preparation samples.' }
        }
        if ($null -ne $d.PSObject.Properties['initial_prefix_phases']) {
            Assert-PrefixPreparationPhases $d.initial_prefix_phases $d.initial_prefix_pages_settled
        }
        Assert-FirstPagePhases $d.first_page_phases $d.first_page_paint.samples -QueuedSuffix
        if ($null -ne $d.long_text_preview_ready) { Assert-PerformanceSamples $d.long_text_preview_ready $false }
        $path = Join-Path $run 'queued-suffix.json'
        $json | Set-Content -LiteralPath $path -Encoding utf8
        Write-Host "Queued-suffix diagnostic (not acceptance): $path"
        if ($PassThru) { Get-Item -LiteralPath $path }
        return
    }
    try {
        $result = ConvertFrom-PerformanceReport -Json ($json -join "`n") -Mode $Mode -Query $Query -Term $Term
    } catch {
        $exitDetail = if ($probeExitCode -ne 0) { " (exit $probeExitCode)" } else { '' }
        throw "Performance measurement returned an invalid report$exitDetail; inspect probe diagnostics."
    }
    $report = Join-Path $run 'results.json'
    $json | Set-Content -LiteralPath $report -Encoding utf8
    foreach ($metric in $result.metrics.PSObject.Properties) {
        Write-Host ('{0}: p95={1:N2} {2}, budget={3}, met={4}' -f $metric.Name,
            $metric.Value.p95, $metric.Value.unit, $metric.Value.budget, $metric.Value.within_budget)
    }
    if ($result.query_metrics) {
        foreach ($entry in $result.query_metrics.PSObject.Properties) {
            $values = $entry.Value
            Write-Host ('query={0}: samples={1}, repository_p95={2:N2} ms, first_result_p95={3:N2} ms, settled_paint_p95={4:N2} ms' -f
                $entry.Name, $values.repository_search_first_page.sample_count,
                $values.repository_search_first_page.p95,
                $values.first_result_available_including_debounce.p95,
                $values.search_input_to_hidden_result_paint_including_debounce.p95)
        }
    }
    Write-Host "Performance report: $report"
    if ($probeExitCode -ne 0 -or ($EnforceBudgets -and -not $result.all_measured_budgets_met)) {
        throw "Measured performance budgets failed (exit $probeExitCode); see $report"
    }
    if ($PassThru) { Get-Item -LiteralPath $report }
}
finally {
    Pop-Location
}

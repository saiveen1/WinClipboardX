# Isolated protocol tests: an inert probe returns only the supplied JSON and exit status.
$ErrorActionPreference = 'Stop'
$base = if ($env:PI_SCRATCH_DIR) { $env:PI_SCRATCH_DIR } else { [IO.Path]::GetTempPath() }
$root = Join-Path $base ('wcx-report-' + [guid]::NewGuid())
$dir = Join-Path $root 'scripts'
$null = New-Item -ItemType Directory -Path $dir
try {
    foreach ($file in 'measure-performance.ps1','performance-report-validation.ps1') {
        Copy-Item -LiteralPath (Join-Path (Split-Path $PSScriptRoot) $file) -Destination $dir
    }
    $script = Join-Path $dir 'measure-performance.ps1'
    $probe = Join-Path $root 'probe.ps1'
    $inputFile = Join-Path $root 'payload.txt'
    $codeFile = Join-Path $root 'code.txt'
    $argumentsFile = Join-Path $root 'arguments.json'
    Set-Content -LiteralPath $probe -Value @(
        '[IO.File]::WriteAllText((Join-Path $PSScriptRoot "arguments.json"), (ConvertTo-Json -InputObject @($args) -Compress))'
        '[IO.File]::ReadAllText((Join-Path $PSScriptRoot "payload.txt"))'
        'exit ([int][IO.File]::ReadAllText((Join-Path $PSScriptRoot "code.txt")))'
    )
    $metric = @{ samples = (@(1) * 7); sample_count = 7; p95 = 1; budget = 2; within_budget = $true; unit = 'ms' }
    $real = @{ mode = 'real'; prefixes = @(@{ length = 1 }); sample_counts = (@(0) * 7); all_measured_budgets_met = $true
        metrics = @{ key_message_blocking = $metric; scheduled_key_delay = $metric; last_key_to_first_page_paint = $metric } }
    $phases = @(1..7 | ForEach-Object { @{ sample = $_; last_key_to_model_dispatch_ms = 0.25;
        model_dispatch_to_worker_page_return_ms = 0.5; worker_page_return_to_offscreen_paint_ms = 0.25 } })
    $real.first_page_phases = $phases
    function ToJson($value) { ConvertTo-Json -InputObject $value -Compress -Depth 8 }
    $reports = Join-Path $root 'out/performance'
    function Get-ProtocolReports([string]$name) {
        # The stub publishes only to an immediate child of this suite's own temporary root.
        if ([IO.Directory]::Exists($reports)) {
            foreach ($runDir in [IO.Directory]::EnumerateDirectories($reports)) {
                $path = [IO.Path]::Combine($runDir, $name)
                if ([IO.File]::Exists($path)) { [IO.FileInfo]::new($path) }
            }
        }
    }
    function Check($name, [string]$text, [int]$code, [bool]$strict, [bool]$published, [string]$errorPart = '', [string]$term = 'a',
        [bool]$queued = $false, [bool]$fresh = $false, $mapping = $null, [string]$mode = 'Real', [bool]$page = $false,
        [bool]$preview = $false, [bool]$selection = $false, [bool]$superseded = $false) {
        [IO.File]::WriteAllText($inputFile, $text); [IO.File]::WriteAllText($codeFile, [string]$code)
        if ([IO.File]::Exists($argumentsFile)) { [IO.File]::Delete($argumentsFile) }
        $diagnostic = if ($superseded) { 'superseded-preview' } elseif ($selection) { 'selection-preview' }
        $nameOfReport = if ($diagnostic) { "$diagnostic.json" } elseif ($fresh) { 'fresh-page.json' } elseif ($queued) { 'queued-suffix.json' } else { 'results.json' }
        $otherNames = if ($diagnostic) {
            @('results.json','fresh-page.json','queued-suffix.json','page-diagnostic.json','selection-preview.json','superseded-preview.json') -cne $nameOfReport
        } elseif ($fresh -or $queued) { 'results.json' }
        $before = @(Get-ProtocolReports $nameOfReport | ForEach-Object FullName)
        $othersBefore = @(foreach ($otherName in $otherNames) { Get-ProtocolReports $otherName | ForEach-Object FullName })
        $options = @{SkipBuild=$true; ProbePath=$probe; Mode=$mode; EnforceBudgets=$strict; QueuedSuffixDiagnostic=$queued;
            FreshPage=$fresh; PageDiagnostic=$page; PassThru=$true}
        if ($mode -eq 'Real' -and -not $fresh -and -not $diagnostic) { $options.Term = $term }
        if ($null -ne $mapping) { $options.MappingMiB = [string]$mapping }
        if ($preview) { $options.PreviewMiss = $true }
        if ($selection) { $options.SelectionPreview = $true }
        if ($superseded) { $options.SupersededPreview = $true }
        $problem = ''; $output = @()
        try { & $script @options 6>&1 | ForEach-Object { $output += $_ } }
        catch { $problem = $_.Exception.Message }
        $files = @(Get-ProtocolReports $nameOfReport | Where-Object FullName -notin $before)
        $others = @(foreach ($otherName in $otherNames) { Get-ProtocolReports $otherName | Where-Object FullName -notin $othersBefore })
        $handles = @($output | Where-Object { $_ -is [IO.FileInfo] })
        if ($files.Count -ne [int]$published -or ($errorPart -and !$problem.Contains($errorPart)) -or (!$errorPart -and $problem) -or
            $handles.Count -ne [int](!$errorPart) -or ($handles.Count -and $handles[0].FullName -ne $files[0].FullName) -or
            $others.Count -or (($output | Out-String) + $problem).Contains('PRIVATE_SENTINEL')) {
            throw "Failed: $name ($problem)"
        }
        if (($fresh -or $diagnostic) -and ($published -or $errorPart -in 'invalid report','exit 17') -and -not [IO.File]::Exists($argumentsFile)) {
            throw "Diagnostic probe was not invoked: $name"
        }
        if (($preview -or $diagnostic) -and $errorPart -and $errorPart -notin 'invalid report','exit 17' -and [IO.File]::Exists($argumentsFile)) {
            throw "Invalid diagnostic options reached the probe: $name"
        }
        if ([IO.File]::Exists($argumentsFile)) {
            $received = @(ConvertFrom-Json -InputObject ([IO.File]::ReadAllText($argumentsFile)))
            if ($diagnostic) {
                if (($received -join "`n") -cne (@('--measure-real',"--$diagnostic") -join "`n")) { throw "Wrong $diagnostic arguments: $name" }
            } elseif ($fresh) {
                $expected = @('--measure-real','--fresh-page')
                if ($preview) { $expected += '--preview-miss' }
                if ($null -ne $mapping) { $expected += @('--mapping-mib', [string]$mapping) }
                if (($received -join "`n") -cne ($expected -join "`n")) { throw "Wrong fresh-page arguments: $name" }
            } elseif ($received -ccontains '--mapping-mib' -or $received -ccontains '--preview-miss' -or
                $received -ccontains '--selection-preview' -or $received -ccontains '--superseded-preview') { throw "Diagnostic option leaked to another mode: $name" }
        }
        if ($fresh -and $files.Count) {
            $metadata = Get-Content -LiteralPath (Join-Path $files[0].DirectoryName 'run.json') -Raw | ConvertFrom-Json
            if ($metadata.mode -cne 'real' -or $metadata.database_source -cne 'active' -or $metadata.diagnostic -cne 'fresh_page' -or
                $metadata.probe_sha256 -cne (Get-FileHash -LiteralPath $probe -Algorithm SHA256).Hash -or
                $null -eq $metadata.PSObject.Properties['requested_mapping_mib'] -or
                ($null -eq $mapping -and $null -ne $metadata.requested_mapping_mib) -or
                ($null -ne $mapping -and (($metadata.requested_mapping_mib -isnot [int] -and $metadata.requested_mapping_mib -isnot [long]) -or
                    $metadata.requested_mapping_mib -ne $mapping))) { throw "Invalid fresh-page metadata: $name" }
            $hasPreview = $null -ne $metadata.PSObject.Properties['preview_miss']
            if ($hasPreview -ne $preview -or ($preview -and ($metadata.preview_miss -isnot [bool] -or -not $metadata.preview_miss))) {
                throw "Invalid preview metadata: $name"
            }
        }
        if ($diagnostic -and $files.Count) {
            if (([IO.File]::ReadAllText($files[0].FullName)).Trim() -cne $text.Trim()) { throw "$diagnostic receipt content changed: $name" }
            $metadata = Get-Content -LiteralPath (Join-Path $files[0].DirectoryName 'run.json') -Raw | ConvertFrom-Json
            if ($metadata.mode -cne 'real' -or $metadata.database_source -cne 'active' -or $metadata.diagnostic -cne $diagnostic.Replace('-','_') -or
                $metadata.probe_sha256 -cne (Get-FileHash -LiteralPath $probe -Algorithm SHA256).Hash -or
                $null -ne $metadata.PSObject.Properties['requested_mapping_mib'] -or
                $null -ne $metadata.PSObject.Properties['preview_miss'] -or $null -ne $metadata.PSObject.Properties['delivery']) {
                throw "Invalid $diagnostic metadata: $name"
            }
        }
        Write-Host "[report regression] OK: $name"
    }
    Check valid (ToJson $real) 0 $true $true
    foreach ($row in $phases) {
        $row['input_dispatch'] = @{ key_to_schedule_ms = 0.0625; requested_wait_ms = 75; schedule_to_apply_ms = 0.125;
            apply_to_model_ms = 0.0625; model_dispatches = 1; worker_first_page_starts = 1; worker_count_only_starts = 0 }
    }
    Check valid_input_with_early_timer (ToJson $real) 0 $true $true
    foreach ($row in $phases) {
        $row['worker_return_to_result_observed_ms'] = 0.125
        $row['observed_to_offscreen_paint_ms'] = 0.125
    }
    Check valid_observation_split (ToJson $real) 0 $true $true
    $inputDispatch = $phases[0].input_dispatch
    $queuedReport = @{ mode='queued_suffix_diagnostic'; first_page_phases=$phases; first_page_paint=$metric;
        sample_counts=(@(0) * 7); final_repository_count=0; concurrent_change_observed=$false }
    Check valid_queued_suffix (ToJson $queuedReport) 0 $false $true '' 'connect' $true
    $inputDispatch.worker_prime_starts = 1
    Check incomplete_prime_metrics (ToJson $real) 0 $true $false 'invalid report'
    $inputDispatch.worker_primed_frames = 1
    $inputDispatch.worker_post_count_prime_ms = 13.75
    Check valid_prime_metrics (ToJson $real) 0 $true $true
    Check queued_prime_work (ToJson $queuedReport) 0 $false $false 'exactly one complete search' 'connect' $true
    $inputDispatch.worker_primed_frames = 2
    Check too_many_primed_frames (ToJson $real) 0 $true $false 'invalid report'
    $inputDispatch.worker_primed_frames = 0
    $inputDispatch.worker_prime_returns = 1
    Check incomplete_prime_counts (ToJson $real) 0 $true $false 'invalid report'
    $inputDispatch.worker_prime_count_hits = 1
    $inputDispatch.worker_prime_count_ms = 0.012
    Check valid_prime_count_hit (ToJson $real) 0 $true $true
    $inputDispatch.worker_prime_selection_hits = 1
    Check valid_prime_selection_hit (ToJson $real) 0 $true $true
    $inputDispatch.worker_prime_selection_hits = 2
    Check extra_prime_selection_hit (ToJson $real) 0 $true $false 'invalid report'
    $inputDispatch.worker_prime_selection_hits = -1
    Check negative_prime_selection_hits (ToJson $real) 0 $true $false 'invalid report'
    $null = $inputDispatch.Remove('worker_prime_selection_hits')
    $inputDispatch.worker_prime_count_hits = 2
    Check extra_prime_count_hit (ToJson $real) 0 $true $false 'invalid report'
    $inputDispatch.worker_prime_count_hits = 0
    $inputDispatch.worker_prime_returns = 2
    Check extra_prime_return (ToJson $real) 0 $true $false 'invalid report'
    $inputDispatch.worker_prime_returns = 0
    $inputDispatch.worker_post_count_prime_ms = 0
    Check prime_count_time_without_return (ToJson $real) 0 $true $false 'invalid report'
    $inputDispatch.worker_prime_count_ms = 0
    Check interrupted_prime_count (ToJson $real) 0 $true $true
    $inputDispatch.worker_primed_frames = 1
    Check frame_without_prime_return (ToJson $real) 0 $true $false 'invalid report'
    $inputDispatch.worker_primed_frames = 0
    $inputDispatch.worker_post_count_prime_ms = 13.75
    Check post_count_without_prime_return (ToJson $real) 0 $true $false 'invalid report'
    $null = $inputDispatch.Remove('worker_prime_returns')
    $null = $inputDispatch.Remove('worker_prime_count_hits')
    $null = $inputDispatch.Remove('worker_prime_count_ms')
    $inputDispatch.worker_prime_selection_hits = 0
    Check prime_selection_without_counts (ToJson $real) 0 $true $false 'invalid report'
    $null = $inputDispatch.Remove('worker_prime_selection_hits')
    $inputDispatch.worker_prime_starts = 0
    Check prime_time_without_job (ToJson $real) 0 $true $false 'invalid report'
    $inputDispatch.worker_post_count_prime_ms = 0
    Check queued_no_prime_work (ToJson $queuedReport) 0 $false $true '' 'connect' $true
    $queuedReport.initial_prefix_pages_settled = @{ samples=@(1); sample_count=1; p95=1; unit='ms' }
    Check incomplete_prefix_preparation (ToJson $queuedReport) 0 $false $false 'Incomplete queued-prefix preparation' 'connect' $true
    $queuedReport.initial_prefix_pages_settled = $metric
    Check valid_prefix_preparation (ToJson $queuedReport) 0 $false $true '' 'connect' $true
    $prefixPhases = @(1..7 | ForEach-Object { @{ sample=$_; first_result_observed_ms=0.5; observed_to_settled_ms=0.5;
        pages=@(@{first=$true;rows=50;returned_ms=0.25}, @{first=$false;rows=1;returned_ms=0.75}) } })
    $queuedReport.initial_prefix_phases = $prefixPhases
    Check valid_prefix_phases (ToJson $queuedReport) 0 $false $true '' 'connect' $true
    $first = $prefixPhases[0]; $first.observed_to_settled_ms = 0.25
    Check mismatched_prefix_total (ToJson $queuedReport) 0 $false $false 'Invalid prefix phase boundary' 'connect' $true
    $first.observed_to_settled_ms = 0.5; $first.pages[1].first = $true
    Check duplicate_first_prefix_page (ToJson $queuedReport) 0 $false $false 'Invalid prefix page sequence' 'connect' $true
    $first.pages[1].first = $false; $first.pages[0].returned_ms = 0.625
    Check prefix_return_after_observed (ToJson $queuedReport) 0 $false $false 'Invalid prefix page sequence' 'connect' $true
    $first.completed_preview_reads = @(@{began_ms=0.25;returned_ms=1.25;same_previous=$false;reused_object=$false})
    $first.pages[0].returned_ms = 0.25
    Check prefix_preview_past_settled (ToJson $queuedReport) 0 $false $false 'Invalid prefix preview reads' 'connect' $true
    $first.completed_preview_reads[0].returned_ms = 0.75
    Check timed_prefix_preview (ToJson $queuedReport) 0 $false $true '' 'connect' $true
    $first.completed_preview_reads[0].reused_object = $true
    Check prefix_reuse_wrong_selection (ToJson $queuedReport) 0 $false $false 'Invalid prefix preview reads' 'connect' $true
    $first.completed_preview_reads[0].same_previous = $true
    Check reused_prefix_preview (ToJson $queuedReport) 0 $false $true '' 'connect' $true
    $first.completed_preview_reads = @()
    $first.pages = @(@{first=$true;rows=0;returned_ms=0.5})
    Check empty_prefix_result (ToJson $queuedReport) 0 $false $true '' 'connect' $true
    $inputDispatch.worker_count_only_starts = 1
    Check queued_extra_work (ToJson $queuedReport) 0 $false $false 'exactly one complete search' 'connect' $true
    $inputDispatch.worker_count_only_starts = 0
    Check queued_excludes_budgets (ToJson $queuedReport) 0 $true $false 'no acceptance budgets' 'connect' $true
    $phases[0].input_dispatch = $null; Check null_input_dispatch (ToJson $real) 0 $true $false 'invalid report'; $phases[0].input_dispatch = $inputDispatch
    $phases[0].input_dispatch = @(); Check array_input_dispatch (ToJson $real) 0 $true $false 'invalid report'; $phases[0].input_dispatch = $inputDispatch
    $inputDispatch.key_to_schedule_ms = 0.125
    Check input_sum_mismatch (ToJson $real) 0 $true $false 'invalid report'; $inputDispatch.key_to_schedule_ms = 0.0625
    $inputDispatch.schedule_to_apply_ms = -0.125
    Check negative_input_phase (ToJson $real) 0 $true $false 'invalid report'; $inputDispatch.schedule_to_apply_ms = 0.125
    $inputDispatch.apply_to_model_ms = '0.0625'
    Check string_input_phase (ToJson $real) 0 $true $false 'invalid report'; $inputDispatch.apply_to_model_ms = 0.0625
    $inputDispatch.requested_wait_ms = 1.5
    Check fractional_requested_wait (ToJson $real) 0 $true $false 'invalid report'; $inputDispatch.requested_wait_ms = 75
    $inputDispatch.model_dispatches = 0
    Check missing_model_dispatch (ToJson $real) 0 $true $false 'invalid report'; $inputDispatch.model_dispatches = 1
    $inputDispatch.worker_first_page_starts = 0
    Check missing_first_page_start (ToJson $real) 0 $true $false 'invalid report'; $inputDispatch.worker_first_page_starts = 1
    $caseIndex = 0
    foreach ($bad in @(-1, 0.5, '1', $true, $null, 4294967296)) {
        $inputDispatch.worker_count_only_starts = $bad
        Check "invalid_count_$caseIndex" (ToJson $real) 0 $true $false 'invalid report'
        ++$caseIndex
    }
    $inputDispatch.worker_count_only_starts = 0
    $null = $inputDispatch.Remove('worker_count_only_starts')
    Check absent_count (ToJson $real) 0 $true $false 'invalid report'; $inputDispatch['worker_count_only_starts'] = 0
    $phases[0].worker_return_to_result_observed_ms = 0.25
    Check observation_sum_mismatch (ToJson $real) 0 $true $false 'invalid report'; $phases[0].worker_return_to_result_observed_ms = 0.125
    $phases[0].observed_to_offscreen_paint_ms = -0.125
    Check negative_observation_phase (ToJson $real) 0 $true $false 'invalid report'; $phases[0].observed_to_offscreen_paint_ms = 0.125
    $null = $phases[0].Remove('observed_to_offscreen_paint_ms')
    Check partial_observation_split (ToJson $real) 0 $true $false 'invalid report'; $phases[0]['observed_to_offscreen_paint_ms'] = 0.125
    $oldPrefixes = $real.prefixes
    $oldKeyMetric = $real.metrics.key_message_blocking
    $typingMetric = @{ samples = (@(1) * 28); sample_count = 28; p95 = 1; budget = 2; within_budget = $true; unit = 'ms' }
    $real.prefixes = @(1..4 | ForEach-Object { @{ length = $_ } })
    $real.metrics.key_message_blocking = $typingMetric
    $real.metrics.scheduled_key_delay = $typingMetric
    foreach ($row in $phases) { $row.input_dispatch.model_dispatches = 3 }
    Check valid_multiple_dispatches_fewer_starts (ToJson $real) 0 $true $true '' 'abcd'
    foreach ($row in $phases) { $row.input_dispatch.model_dispatches = 1 }
    $inputDispatch.worker_count_only_starts = 1
    Check valid_count_only (ToJson $real) 0 $true $true '' 'abcd'
    $inputDispatch.worker_count_only_starts = 0
    $real.prefixes = $oldPrefixes
    $real.metrics.key_message_blocking = $oldKeyMetric
    $real.metrics.scheduled_key_delay = $oldKeyMetric
    $real.first_page_phases = @(); Check missing_phases (ToJson $real) 0 $true $false 'invalid report'; $real.first_page_phases = $phases
    $phases[0].sample = 2; Check wrong_phase_round (ToJson $real) 0 $true $false 'invalid report'; $phases[0].sample = 1
    $phases[1].last_key_to_model_dispatch_ms = 0.75
    Check phase_sum_mismatch (ToJson $real) 0 $true $false 'invalid report'; $phases[1].last_key_to_model_dispatch_ms = 0.25
    Check empty '' 0 $false $false 'invalid report'
    Check malformed '{PRIVATE_SENTINEL' 0 $false $false 'invalid report'
    Check missing_metrics '{}' 0 $false $false 'invalid report'
    Check failed_probe 'PRIVATE_SENTINEL' 17 $false $false 'exit 17'
    $real.mode = 'synthetic'; Check wrong_mode (ToJson $real) 0 $false $false 'invalid report'; $real.mode = 'real'
    $real.sample_counts = @(0); Check partial_run (ToJson $real) 0 $true $false 'invalid report'; $real.sample_counts = @(0) * 7
    $metric.samples = @(); Check missing_samples (ToJson $real) 0 $false $false 'invalid report'; $metric.samples = @(1) * 7
    $metric.within_budget = 'true'; Check wrong_type (ToJson $real) 0 $true $false 'invalid report'
    $metric.samples = @(3) * 7; $metric.p95 = 3; $metric.within_budget = $false; $real.all_measured_budgets_met = $false
    foreach ($row in $phases) { $row.model_dispatch_to_worker_page_return_ms = 2.5 }
    Check over_budget_report_only (ToJson $real) 0 $false $true
    Check over_budget_exit_zero (ToJson $real) 0 $true $true 'budgets failed'
    Check over_budget_exit_two (ToJson $real) 2 $true $true 'exit 2'

    $counts = @(0, 1, 49, 50, 51, 100, [long]4294967296)
    $freshSamples = @(for ($i = 0; $i -lt 7; ++$i) {
        $total = $counts[$i]
        $rows = if ($total -lt 50) { $total } else { 50 }
        $effective = if ($i -eq 0) { $null } elseif ($i -eq 1) { 0 } else { 67108864 }
        @{ sample = $i + 1; total_count = $total; page_rows = $rows; database_bytes = [long]5000000000
            effective_mapping_bytes = $effective; open_ms = 0.5; page_ms = 2.0
            working_set_bytes = [long]5000000001; private_bytes = [long]5000000002; peak_working_set_bytes = [long]5000000003
            read_calls = [long]5000000004; read_bytes = [long]5000000005
            repository = @{plan_snapshot_token_ms=0.125; exact_count_ms=0.25; ordered_page_and_projection_ms=0.5; detail='ignored'} }
    })
    $freshReport = @{mode='fresh_page'; requested_mapping_mib=$null; samples=$freshSamples}
    $freshSamples[0].working_set_before_bytes = 12
    $freshSamples[0].after_close_working_set_bytes = 10
    Check fresh_default (ToJson $freshReport) 0 $false $true '' 'a' $false $true
    Check preview_missing_all (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true -preview $true
    foreach ($row in $freshSamples) {
        $row.preview_miss = @{reference_equal=$true; read_path=$(if ($row.sample % 2) { 'column' } else { 'incremental_utf16le' });
            elapsed_ms=2.0; lookup_ms=0.5; materialize_ms=1.5; read_calls=0; read_bytes=[long]5000000000;
            working_set_bytes=20; private_bytes=10; peak_working_set_bytes=21; peak_private_bytes=11}
    }
    # Preview observations may be lower than the pre-preview page observations.
    Check preview_valid_both_paths (ToJson $freshReport) 0 $false $true '' 'a' $false $true -preview $true
    Check preview_stale_unrequested (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true
    $freshSamples[0].preview_miss.extra = 'PRIVATE_SENTINEL'
    Check preview_unlisted_payload (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true -preview $true
    $null = $freshSamples[0].preview_miss.Remove('extra')
    $freshReport.requested_mapping_mib = 0
    Check preview_wrong_mapping (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true -preview $true
    $freshReport.requested_mapping_mib = $null
    $lastPreview = $freshSamples[6].preview_miss; $null = $freshSamples[6].Remove('preview_miss')
    Check preview_missing_one (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true -preview $true
    $freshSamples[6].preview_miss = $lastPreview
    $p = $freshSamples[0].preview_miss; $freshSamples[0].preview_miss = $null
    Check preview_null (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true -preview $true
    $freshSamples[0].preview_miss = @($p)
    Check preview_array (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true -preview $true
    $freshSamples[0].preview_miss = $p
    foreach ($bad in @($false, 'true', $null)) {
        $p.reference_equal = $bad
        Check preview_bad_identity (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true -preview $true
    }
    $p.reference_equal = $true
    foreach ($bad in @('weak_cache_hit', 'COLUMN', 'PRIVATE_SENTINEL')) {
        $p.read_path = $bad
        Check preview_bad_path (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true -preview $true
    }
    $p.read_path = 'column'
    foreach ($field in 'elapsed_ms','lookup_ms','materialize_ms','read_calls','read_bytes','working_set_bytes','private_bytes','peak_working_set_bytes','peak_private_bytes') {
        $old = $p[$field]; $p[$field] = '1'
        Check "preview_string_$field" (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true -preview $true
        $p[$field] = $old
    }
    $null = $p.Remove('lookup_ms')
    Check preview_missing_phase (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true -preview $true
    $p.lookup_ms = 0.5; $p.materialize_ms = -1
    Check preview_negative_phase (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true -preview $true
    $p.materialize_ms = 1.5; $p.read_calls = 0.5
    Check preview_fractional_counter (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true -preview $true
    $p.read_calls = $true
    Check preview_bool_counter (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true -preview $true
    $p.read_calls = -1
    Check preview_negative_counter (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true -preview $true
    $p.read_calls = 0; $p.elapsed_ms = 1.9999995
    Check preview_rounding_tolerance (ToJson $freshReport) 0 $false $true '' 'a' $false $true -preview $true
    $p.elapsed_ms = 1.999998
    Check preview_phases_exceed_elapsed (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true -preview $true
    $p.elapsed_ms = 2.0; $p.peak_working_set_bytes = 20; $p.peak_private_bytes = 10
    Check preview_peaks_equal (ToJson $freshReport) 0 $false $true '' 'a' $false $true -preview $true
    $p.peak_working_set_bytes = 19
    Check preview_low_working_set_peak (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true -preview $true
    $p.peak_working_set_bytes = 21; $p.peak_private_bytes = 9
    Check preview_low_private_peak (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true -preview $true
    foreach ($row in $freshSamples) { $null = $row.Remove('preview_miss') }
    $freshSamples[6].preview_miss = $null
    Check preview_partial_null_unrequested (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true
    $null = $freshSamples[6].Remove('preview_miss')
    $freshSamples[0].after_close_private_bytes = '0'; Check fresh_bad_after_close (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true
    $freshSamples[0].after_close_private_bytes = 0
    $freshSamples[0].peak_working_set_bytes = 1; Check fresh_peak_below_working_set (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true
    $freshSamples[0].peak_working_set_bytes = [long]5000000003
    $freshReport.requested_mapping_mib = 0
    Check fresh_explicit_off (ToJson $freshReport) 0 $false $true '' 'a' $false $true 0
    foreach ($mib in 128,256,512) {
        $freshReport.requested_mapping_mib = $mib
        Check "fresh_explicit_$mib" (ToJson $freshReport) 0 $false $true '' 'a' $false $true $mib
    }
    $freshReport.requested_mapping_mib = $null
    Check fresh_not_real_acceptance (ToJson $freshReport) 0 $false $false 'invalid report'
    Check fresh_not_synthetic_acceptance (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $false $null 'Synthetic'
    Check queued_not_acceptance (ToJson $queuedReport) 0 $false $false 'invalid report'
    Check fresh_strict (ToJson $freshReport) 0 $true $false 'no other diagnostics or acceptance budgets' 'a' $false $true
    Check fresh_synthetic (ToJson $freshReport) 0 $false $false 'requires real mode' 'a' $false $true $null 'Synthetic'
    Check fresh_queued (ToJson $freshReport) 0 $false $false 'no other diagnostics' 'a' $true $true
    Check fresh_page_diagnostic (ToJson $freshReport) 0 $false $false 'no other diagnostics' 'a' $false $true $null 'Real' $true
    Check preview_without_fresh (ToJson $real) 0 $false $false '-PreviewMiss requires -FreshPage' -preview $true
    Check preview_synthetic_without_fresh (ToJson $real) 0 $false $false '-PreviewMiss requires -FreshPage' 'a' $false $false $null 'Synthetic' -preview $true
    Check preview_queued_without_fresh (ToJson $queuedReport) 0 $false $false '-PreviewMiss requires -FreshPage' 'connect' $true -preview $true
    Check preview_page_without_fresh (ToJson $real) 0 $false $false '-PreviewMiss requires -FreshPage' 'a' $false $false $null 'Real' $true -preview $true
    Check preview_strict (ToJson $freshReport) 0 $true $false 'no other diagnostics or acceptance budgets' 'a' $false $true -preview $true
    Check preview_synthetic (ToJson $freshReport) 0 $false $false 'requires real mode' 'a' $false $true $null 'Synthetic' -preview $true
    Check preview_queued (ToJson $freshReport) 0 $false $false 'no other diagnostics' 'connect' $true $true -preview $true
    Check preview_page (ToJson $freshReport) 0 $false $false 'no other diagnostics' 'a' $false $true $null 'Real' $true -preview $true
    foreach ($mib in 0,128,256,512) {
        Check "preview_mapping_$mib" (ToJson $freshReport) 0 $false $false '-PreviewMiss cannot be combined with -MappingMiB' 'a' $false $true $mib -preview $true
    }
    Check mapping_without_fresh (ToJson $real) 0 $false $false '-MappingMiB requires -FreshPage' 'a' $false $false 0
    Check mapping_with_queued (ToJson $queuedReport) 0 $false $false '-MappingMiB requires -FreshPage' 'connect' $true $false 0
    Check mapping_not_allowlisted (ToJson $freshReport) 0 $false $false 'ValidateSet' 'a' $false $true 64
    Check preview_failed_probe 'PRIVATE_SENTINEL' 17 $false $false 'exit 17' 'a' $false $true -preview $true
    Check preview_malformed '{PRIVATE_SENTINEL' 0 $false $false 'invalid report' 'a' $false $true -preview $true
    Check fresh_failed_probe 'PRIVATE_SENTINEL' 17 $false $false 'exit 17' 'a' $false $true
    Check fresh_malformed '{PRIVATE_SENTINEL' 0 $false $false 'invalid report' 'a' $false $true
    Check fresh_array_root ("[" + (ToJson $freshReport) + "]") 0 $false $false 'invalid report' 'a' $false $true
    $null = $freshReport.Remove('requested_mapping_mib')
    Check fresh_missing_request (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true
    $freshReport.requested_mapping_mib = 0
    Check fresh_default_request_mismatch (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true
    $freshReport.requested_mapping_mib = $null
    Check fresh_off_request_mismatch (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true 0
    foreach ($bad in @('0', $false, 128)) {
        $freshReport.requested_mapping_mib = $bad
        Check 'fresh_invalid_request' (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true 0
    }
    $freshReport.requested_mapping_mib = $null
    $freshReport.samples = @($freshSamples[0..5]); Check fresh_six_samples (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true
    $freshReport.samples = $freshSamples
    $freshReport.samples = @($null) + @($freshSamples[1..6]); Check fresh_null_sample (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true
    $freshReport.samples = $freshSamples
    $freshSamples[0].sample = 2; Check fresh_wrong_sample (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true; $freshSamples[0].sample = 1
    $freshSamples[0].sample = '1'; Check fresh_string_sample (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true; $freshSamples[0].sample = 1
    foreach ($bad in @(-1, 0.5, '0', $false, $null)) {
        $freshSamples[0].total_count = $bad
        Check 'fresh_invalid_count' (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true
    }
    $freshSamples[0].total_count = 0
    $freshSamples[0].page_rows = 1; Check fresh_wrong_rows (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true; $freshSamples[0].page_rows = 0
    $freshSamples[0].database_bytes = 0; Check fresh_empty_database (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true
    $freshSamples[0].database_bytes = [long]5000000000
    $null = $freshSamples[0].Remove('effective_mapping_bytes')
    Check fresh_missing_mapping (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true
    $freshSamples[0].effective_mapping_bytes = -1
    Check fresh_negative_mapping (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true
    $freshSamples[0].effective_mapping_bytes = '0'; Check fresh_string_mapping (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true
    $freshSamples[0].effective_mapping_bytes = $null
    foreach ($field in 'database_bytes','working_set_bytes','private_bytes','peak_working_set_bytes','read_calls','read_bytes') {
        $old = $freshSamples[0][$field]; $freshSamples[0][$field] = '1'
        Check "fresh_string_$field" (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true
        $freshSamples[0][$field] = $old
    }
    $freshSamples[0].private_bytes = $true; Check fresh_bool_memory (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true; $freshSamples[0].private_bytes = [long]5000000002
    $freshSamples[0].read_bytes = -1; Check fresh_negative_read (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true; $freshSamples[0].read_bytes = [long]5000000005
    $freshSamples[0].open_ms = -0.1; Check fresh_negative_time (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true; $freshSamples[0].open_ms = 0.5
    $repository = $freshSamples[0].repository; $freshSamples[0].repository = $null
    Check fresh_missing_repository (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true; $freshSamples[0].repository = $repository
    $freshSamples[0].repository.exact_count_ms = '0.25'; Check fresh_string_phase (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true; $freshSamples[0].repository.exact_count_ms = 0.25
    $freshSamples[0].page_ms = 0.8749995; Check fresh_rounding_tolerance (ToJson $freshReport) 0 $false $true '' 'a' $false $true
    $freshSamples[0].page_ms = 0.874998; Check fresh_phases_exceed_page (ToJson $freshReport) 0 $false $false 'invalid report' 'a' $false $true
    # Each slot is a different selected item; a held selection may or may not reuse its object.
    $selectionSamples = @(foreach ($slot in 1..4) {
        foreach ($phase in 'first','held','released') {
            @{slot=$slot; scenario=$phase; same_previous=($phase -ne 'first'); reused_object=($phase -eq 'held');
              reference_equal=$true; select_to_worker_ms=0.25; worker_read_ms=0.5; worker_to_show_ms=0.25;
              select_to_show_ms=1.0; read_calls=0; read_bytes=[long]5000000000;
              edit_set_text_calls=[int]($phase -ne 'held'); edit_set_text_ms=if ($phase -eq 'held') { 0.0 } else { 0.125 }}
        }
    })
    $selectionReport = @{mode='selection_preview'; samples=@($selectionSamples[0..5])}
    Check selection_two_slots (ToJson $selectionReport) 0 $false $true -selection $true
    $selectionSamples[1].reused_object = $false
    Check selection_held_cache_miss (ToJson $selectionReport) 0 $false $true -selection $true
    $selectionReport.samples = @($selectionSamples[0..8])
    Check selection_three_slots (ToJson $selectionReport) 0 $false $true -selection $true
    $selectionReport.samples = $selectionSamples
    Check selection_four_slots (ToJson $selectionReport) 0 $false $true -selection $true
    $selectionReport.samples = @($selectionSamples[0..5])
    $selectionJson = ToJson $selectionReport
    Check selection_not_acceptance $selectionJson 0 $false $false 'invalid report'
    Check selection_not_synthetic_acceptance $selectionJson 0 $false $false 'invalid report' 'a' $false $false $null 'Synthetic'
    Check selection_strict $selectionJson 0 $true $false 'requires real mode' -selection $true
    Check selection_synthetic $selectionJson 0 $false $false 'requires real mode' -mode 'Synthetic' -selection $true
    Check selection_fresh $selectionJson 0 $false $false 'no other diagnostics' -fresh $true -selection $true
    Check selection_queued $selectionJson 0 $false $false 'no other diagnostics' -queued $true -selection $true
    Check selection_page $selectionJson 0 $false $false 'no other diagnostics' -page $true -selection $true
    Check selection_mapping $selectionJson 0 $false $false 'no other diagnostics' -mapping 0 -selection $true
    Check selection_preview_miss $selectionJson 0 $false $false 'no other diagnostics' -preview $true -selection $true
    Check selection_failed_probe 'PRIVATE_SENTINEL' 17 $false $false 'exit 17' -selection $true
    Check selection_malformed '{PRIVATE_SENTINEL' 0 $false $false 'invalid report' -selection $true
    Check selection_array_root ("[" + $selectionJson + "]") 0 $false $false 'invalid report' -selection $true
    $selectionReport.mode = 'Selection_Preview'
    Check selection_wrong_mode (ToJson $selectionReport) 0 $false $false 'invalid report' -selection $true
    $selectionReport.mode = 'selection_preview'; $selectionReport.private = 'PRIVATE_SENTINEL'
    Check selection_private_root (ToJson $selectionReport) 0 $false $false 'invalid report' -selection $true
    $null = $selectionReport.Remove('private')
    Check selection_duplicate_root ('{"mode":"PRIVATE_SENTINEL",' + $selectionJson.Substring(1)) 0 $false $false 'invalid report' -selection $true
    $selectionReport.samples = @($selectionSamples[0..2])
    Check selection_one_slot (ToJson $selectionReport) 0 $false $false 'invalid report' -selection $true
    $selectionReport.samples = @($selectionSamples[0..4])
    Check selection_missing_phase (ToJson $selectionReport) 0 $false $false 'invalid report' -selection $true
    $selectionReport.samples = @($selectionSamples + @($selectionSamples[0..2]))
    Check selection_five_slots (ToJson $selectionReport) 0 $false $false 'invalid report' -selection $true
    $selectionReport.samples = @($null) + @($selectionSamples[1..5])
    Check selection_null_sample (ToJson $selectionReport) 0 $false $false 'invalid report' -selection $true
    $selectionReport.samples = @($selectionSamples[0..5]); $selectionSamples[3].slot = 3
    Check selection_noncontiguous_slot (ToJson $selectionReport) 0 $false $false 'invalid report' -selection $true
    $selectionSamples[3].slot = 2; $selectionSamples[0].slot = '1'
    Check selection_string_slot (ToJson $selectionReport) 0 $false $false 'invalid report' -selection $true
    $selectionSamples[0].slot = 1; $selectionSamples[0].scenario = 'held'
    Check selection_wrong_phase (ToJson $selectionReport) 0 $false $false 'invalid report' -selection $true
    $selectionSamples[0].scenario = 'first'; $selectionSamples[0].same_previous = $true
    Check selection_first_not_distinct (ToJson $selectionReport) 0 $false $false 'invalid report' -selection $true
    $selectionSamples[0].same_previous = $false; $selectionSamples[0].reused_object = $true
    Check selection_first_reused (ToJson $selectionReport) 0 $false $false 'invalid report' -selection $true
    $selectionSamples[0].reused_object = $false; $selectionSamples[1].same_previous = $false
    Check selection_held_not_same (ToJson $selectionReport) 0 $false $false 'invalid report' -selection $true
    $selectionSamples[1].same_previous = $true; $selectionSamples[2].reused_object = $true
    Check selection_released_reused (ToJson $selectionReport) 0 $false $false 'invalid report' -selection $true
    $selectionSamples[2].reused_object = $false; $selectionSamples[2].same_previous = $false
    Check selection_released_not_same (ToJson $selectionReport) 0 $false $false 'invalid report' -selection $true
    $selectionSamples[2].same_previous = $true
    foreach ($bad in @($false, 'true', 1, $null)) {
        $selectionSamples[0].reference_equal = $bad
        Check selection_bad_reference (ToJson $selectionReport) 0 $false $false 'invalid report' -selection $true
    }
    $selectionSamples[0].reference_equal = $true; $selectionSamples[1].same_previous = 'true'
    Check selection_string_bool (ToJson $selectionReport) 0 $false $false 'invalid report' -selection $true
    $selectionSamples[1].same_previous = $true; $selectionSamples[1].reused_object = 0
    Check selection_integer_bool (ToJson $selectionReport) 0 $false $false 'invalid report' -selection $true
    $selectionSamples[1].reused_object = $false
    $selectionSamples[0].private = 'PRIVATE_SENTINEL'
    Check selection_private_sample (ToJson $selectionReport) 0 $false $false 'invalid report' -selection $true
    $null = $selectionSamples[0].Remove('private'); $null = $selectionSamples[0].Remove('read_calls')
    Check selection_missing_counter (ToJson $selectionReport) 0 $false $false 'invalid report' -selection $true
    $selectionSamples[0].read_calls = 0
    foreach ($field in 'select_to_worker_ms','worker_read_ms','worker_to_show_ms','select_to_show_ms','read_calls','read_bytes','edit_set_text_calls','edit_set_text_ms') {
        $old = $selectionSamples[0][$field]; $selectionSamples[0][$field] = '1'
        Check "selection_string_$field" (ToJson $selectionReport) 0 $false $false 'invalid report' -selection $true
        $selectionSamples[0][$field] = $old
    }
    foreach ($bad in @(-1, 0.5, $true, $null)) {
        $selectionSamples[0].read_calls = $bad
        Check selection_bad_counter (ToJson $selectionReport) 0 $false $false 'invalid report' -selection $true
    }
    $selectionSamples[0].read_calls = 0; $selectionSamples[0].worker_read_ms = -0.5
    Check selection_negative_phase (ToJson $selectionReport) 0 $false $false 'invalid report' -selection $true
    $selectionSamples[0].worker_read_ms = 0.5; $selectionSamples[0].select_to_show_ms = 1.0000005
    Check selection_tolerance (ToJson $selectionReport) 0 $false $true -selection $true
    $selectionSamples[0].select_to_show_ms = 1.000002
    Check selection_total_too_large (ToJson $selectionReport) 0 $false $false 'invalid report' -selection $true
    $selectionSamples[0].select_to_show_ms = 0.999998
    Check selection_total_too_small (ToJson $selectionReport) 0 $false $false 'invalid report' -selection $true
    $selectionSamples[0].select_to_show_ms = 1.0
    $selectionSamples[0].edit_set_text_ms = 1.001
    Check selection_edit_exceeds_total (ToJson $selectionReport) 0 $false $false 'invalid report' -selection $true
    $selectionSamples[0].edit_set_text_ms = 0.125; $selectionSamples[0].edit_set_text_calls = 0
    Check selection_time_without_edit (ToJson $selectionReport) 0 $false $false 'invalid report' -selection $true
    $null = $selectionSamples[0].Remove('edit_set_text_calls')
    Check selection_missing_edit_counter (ToJson $selectionReport) 0 $false $false 'invalid report' -selection $true
    $selectionSamples[0].edit_set_text_calls = 1
    $selectionJson = ToJson $selectionReport
    Check selection_overflow ($selectionJson.Replace('0.5', '1e9999')) 0 $false $false 'invalid report' -selection $true
    Check selection_underflow_negative ($selectionJson.Replace('0.5', '-1e-9999')) 0 $false $false 'invalid report' -selection $true
    $duplicateSample = $selectionJson.Replace('"scenario":"first"', '"scenario":"PRIVATE_SENTINEL","scenario":"first"')
    Check selection_duplicate_sample $duplicateSample 0 $false $false 'invalid report' -selection $true

    $supersededRows = @(foreach ($i in 1..7) {
        @{ sample=$i; old_outcome=$(if ($i % 2) { 'completed' } else { 'cancelled' })
            reference_equal=$true; standalone_reference_equal=$true; stale_shows=0
            old_start_to_switch_ms=1.5; signal_to_switch_ms=0.5; switch_to_old_exit_ms=0.25; old_exit_to_new_start_ms=0.25
            new_read_ms=0.75; new_return_to_show_ms=0.25; switch_to_show_ms=1.5000005
            standalone_read_ms=0.5000005; standalone_to_show_ms=0.5
            old_bytes_at_signal=1MB; old_read_calls=1; old_read_bytes=1MB; standalone_read_calls=0; standalone_read_bytes=0 }
    })
    $supersededReport = @{mode='superseded_preview'; samples=$supersededRows}
    $supersededJson = ToJson $supersededReport
    Check superseded_both_outcomes $supersededJson 0 $false $true -superseded $true
    Check superseded_not_acceptance $supersededJson 0 $false $false 'invalid report'
    Check superseded_wrong_mode ($supersededJson.Replace('superseded_preview','selection_preview')) 0 $false $false 'invalid report' -superseded $true
    Check superseded_failed_probe 'PRIVATE_SENTINEL' 17 $false $false 'exit 17' -superseded $true
    $exclusiveOptions = @{ mode='Synthetic'; strict=$true; fresh=$true; queued=$true; page=$true; mapping=0; preview=$true; selection=$true }
    foreach ($option in $exclusiveOptions.GetEnumerator()) {
        $flags = @{strict=$false}; $flags[$option.Key] = $option.Value
        Check "superseded_with_$($option.Key)" $supersededJson 0 -published $false -errorPart 'requires real mode' -superseded $true @flags
    }
    $supersededReport.samples = @($supersededRows[0..5])
    Check superseded_six_samples (ToJson $supersededReport) 0 $false $false 'invalid report' -superseded $true
    $supersededReport.samples = $supersededRows + @($supersededRows[0])
    Check superseded_eight_samples (ToJson $supersededReport) 0 $false $false 'invalid report' -superseded $true
    $supersededReport.samples = $supersededRows
    $row = $supersededRows[0]
    $invalidValues = @{ sample=2; old_outcome='Completed'; reference_equal=$false; standalone_reference_equal='true'; stale_shows=1
        signal_to_switch_ms=1.5000005; switch_to_show_ms=1.499998; standalone_to_show_ms=0.499998
        old_bytes_at_signal=(1MB - 1); old_read_calls=0; standalone_read_calls=-1; standalone_read_bytes=0.5 }
    foreach ($entry in $invalidValues.GetEnumerator()) {
        $old = $row[$entry.Key]; $row[$entry.Key] = $entry.Value
        Check "superseded_bad_$($entry.Key)" (ToJson $supersededReport) 0 $false $false 'invalid report' -superseded $true
        $row[$entry.Key] = $old
    }
    $null = $row.Remove('new_return_to_show_ms')
    Check superseded_missing_field (ToJson $supersededReport) 0 $false $false 'invalid report' -superseded $true
    $wide = $supersededJson.Replace('"old_bytes_at_signal":1048576','"old_bytes_at_signal":9007199254740993').Replace('"old_read_bytes":1048576','"old_read_bytes":9007199254740993')
    Check superseded_wide_counters $wide 0 $false $true -superseded $true
    Check superseded_signal_exceeds_read ($wide.Replace('"old_read_bytes":9007199254740993','"old_read_bytes":9007199254740992')) 0 $false $false 'invalid report' -superseded $true
    Check superseded_bad_timing ($supersededJson.Replace('"new_read_ms":0.75','"new_read_ms":-1e-9999')) 0 $false $false 'invalid report' -superseded $true
    Check superseded_nonfinite_timing ($supersededJson.Replace('"new_read_ms":0.75','"new_read_ms":1e9999')) 0 $false $false 'invalid report' -superseded $true
    Check superseded_fractional_zero ($supersededJson.Replace('"stale_shows":0','"stale_shows":0.0')) 0 $false $false 'invalid report' -superseded $true
    Check superseded_private_root ('{"private":"PRIVATE_SENTINEL",' + $supersededJson.Substring(1)) 0 $false $false 'invalid report' -superseded $true
    Check superseded_duplicate_root ('{"mode":"PRIVATE_SENTINEL",' + $supersededJson.Substring(1)) 0 $false $false 'invalid report' -superseded $true
    Check superseded_private_row ($supersededJson.Replace('"old_outcome":"completed"','"private":"PRIVATE_SENTINEL","old_outcome":"completed"')) 0 $false $false 'invalid report' -superseded $true
    Check superseded_duplicate_row ($supersededJson.Replace('"old_outcome":"completed"','"old_\u006futcome":"PRIVATE_SENTINEL","old_outcome":"completed"')) 0 $false $false 'invalid report' -superseded $true
} finally { Remove-Item -LiteralPath $root -Recurse -Force }
'[report protocol] PASS'
exit 0 # The negative cases above deliberately left a nonzero stub exit code.

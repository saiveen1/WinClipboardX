function Test-PerformanceNumber($n) {
    # JSON numbers from ConvertFrom-Json; do not silently coerce strings or booleans.
    return ($n -is [int] -or $n -is [long] -or $n -is [decimal] -or $n -is [double]) -and
        $n -ge 0 -and -not [double]::IsInfinity($n) -and -not [double]::IsNaN($n)
}

function Test-PerformanceCount($n) {
    return ($n -is [int] -or $n -is [long]) -and $n -ge 0 -and $n -le [uint32]::MaxValue
}

function Assert-PerformanceSamples($metric, [bool]$budgeted) {
    if ($metric -isnot [pscustomobject] -or $metric.samples -isnot [array] -or !$metric.samples.Count -or
        !(Test-PerformanceNumber $metric.sample_count) -or $metric.sample_count -ne $metric.samples.Count -or
        !(Test-PerformanceNumber $metric.p95) -or $metric.unit -cnotin @('ms','MiB')) { throw 'Invalid metric.' }
    foreach ($value in $metric.samples) { if (!(Test-PerformanceNumber $value)) { throw 'Invalid sample.' } }
    $sorted = [double[]]$metric.samples.Clone()
    [array]::Sort($sorted)
    if ($metric.p95 -ne $sorted[[math]::Ceiling($sorted.Length * 0.95) - 1]) { throw 'P95 disagrees with samples.' }
    if ($budgeted -and (!(Test-PerformanceNumber $metric.budget) -or $metric.budget -le 0 -or
        $metric.within_budget -isnot [bool] -or $metric.within_budget -ne ($metric.p95 -le $metric.budget))) {
        throw 'Invalid metric budget.'
    }
}

function Assert-PrefixPreparationPhases($phases, $settled) {
    if ($phases -isnot [array] -or $phases.Count -ne 7 -or $settled.samples -isnot [array] -or
        $settled.samples.Count -ne 7 -or $settled.unit -cne 'ms') { throw 'Invalid prefix phase samples.' }
    for ($i = 0; $i -lt 7; ++$i) {
        $row = $phases[$i]; $total = $settled.samples[$i]
        if (!(Test-PerformanceCount $row.sample) -or $row.sample -ne ($i + 1) -or
            !(Test-PerformanceNumber $row.first_result_observed_ms) -or !(Test-PerformanceNumber $row.observed_to_settled_ms) -or
            [math]::Abs($row.first_result_observed_ms + $row.observed_to_settled_ms - $total) -gt 0.000001 -or
            $row.pages -isnot [array] -or !$row.pages.Count) { throw 'Invalid prefix phase boundary.' }
        $previous = 0
        for ($j = 0; $j -lt $row.pages.Count; ++$j) {
            $page = $row.pages[$j]
            if ($page.first -isnot [bool] -or $page.first -ne ($j -eq 0) -or !(Test-PerformanceCount $page.rows) -or
                $page.rows -gt 50 -or !(Test-PerformanceNumber $page.returned_ms) -or $page.returned_ms -lt $previous -or
                $page.returned_ms -gt $total -or (!$j -and $page.returned_ms -gt $row.first_result_observed_ms)) {
                throw 'Invalid prefix page sequence.'
            }
            $previous = $page.returned_ms
        }
        if ($null -ne $row.PSObject.Properties['completed_preview_reads']) {
            if ($row.completed_preview_reads -isnot [array]) { throw 'Invalid prefix preview reads.' }
            $previous = 0
            foreach ($read in $row.completed_preview_reads) {
                if ($read.same_previous -isnot [bool] -or $read.reused_object -isnot [bool] -or
                    ($read.reused_object -and !$read.same_previous) -or !(Test-PerformanceNumber $read.began_ms) -or
                    !(Test-PerformanceNumber $read.returned_ms) -or $read.began_ms -lt $previous -or
                    $read.returned_ms -lt $read.began_ms -or $read.returned_ms -gt $total) { throw 'Invalid prefix preview reads.' }
                $previous = $read.returned_ms
            }
        }
    }
}

function Assert-FirstPagePhases($phases, $paintSamples, [switch]$QueuedSuffix) {
    if ($phases -isnot [array] -or $paintSamples -isnot [array] -or $phases.Count -ne $paintSamples.Count) {
        throw 'Missing first-page phases.'
    }
    for ($i = 0; $i -lt $phases.Count; ++$i) {
        $row = $phases[$i]
        if (!(Test-PerformanceNumber $row.sample) -or $row.sample -ne ($i + 1)) { throw 'Wrong phase sample.' }
        $sum = 0.0
        foreach ($name in 'last_key_to_model_dispatch_ms','model_dispatch_to_worker_page_return_ms','worker_page_return_to_offscreen_paint_ms') {
            if (!(Test-PerformanceNumber $row.$name)) { throw 'Invalid first-page phase.' }
            $sum += $row.$name
        }
        if ([math]::Abs($sum - $paintSamples[$i]) -gt 0.000001) { throw 'First-page phases disagree with the same typing sample.' }
        if ($QueuedSuffix -or $null -ne $row.PSObject.Properties['input_dispatch']) {
            $d = $row.input_dispatch
            if ($d -isnot [pscustomobject]) { throw 'Invalid input-dispatch phases.' }
            $sum = 0.0
            foreach ($name in 'key_to_schedule_ms','schedule_to_apply_ms','apply_to_model_ms') {
                if (!(Test-PerformanceNumber $d.$name)) { throw 'Invalid input-dispatch phase.' }
                $sum += $d.$name
            }
            if ([math]::Abs($sum - $row.last_key_to_model_dispatch_ms) -gt 0.000001) { throw 'Input-dispatch phases disagree with model dispatch.' }
            foreach ($name in 'requested_wait_ms','model_dispatches','worker_first_page_starts','worker_count_only_starts') {
                if (!(Test-PerformanceCount $d.$name)) { throw 'Invalid input-dispatch count or wait.' }
            }
            if ($d.model_dispatches -lt 1 -or $d.worker_first_page_starts -lt 1) { throw 'Missing model dispatch or first-page start.' }
            # Older probes only report count-only work. New priming fields form one group.
            $priming = $d.PSObject.Properties['worker_prime_starts'] -or $d.PSObject.Properties['worker_primed_frames'] -or
                $d.PSObject.Properties['worker_post_count_prime_ms']
            if ($priming -and (!(Test-PerformanceCount $d.worker_prime_starts) -or
                !(Test-PerformanceCount $d.worker_primed_frames) -or !(Test-PerformanceNumber $d.worker_post_count_prime_ms) -or
                $d.worker_primed_frames -gt $d.worker_prime_starts -or
                ($d.worker_prime_starts -eq 0 -and $d.worker_post_count_prime_ms -ne 0))) { throw 'Invalid prefix priming measurements.' }
            $primeCounts = $d.PSObject.Properties['worker_prime_returns'] -or $d.PSObject.Properties['worker_prime_count_hits'] -or
                $d.PSObject.Properties['worker_prime_count_ms']
            if ($primeCounts -and (!$priming -or !(Test-PerformanceCount $d.worker_prime_returns) -or
                !(Test-PerformanceCount $d.worker_prime_count_hits) -or !(Test-PerformanceNumber $d.worker_prime_count_ms) -or
                $d.worker_prime_returns -gt $d.worker_prime_starts -or $d.worker_prime_count_hits -gt $d.worker_prime_returns -or
                $d.worker_primed_frames -gt $d.worker_prime_returns -or
                ($d.worker_prime_returns -eq 0 -and ($d.worker_prime_count_ms -ne 0 -or $d.worker_post_count_prime_ms -ne 0)))) {
                throw 'Invalid prefix count measurements.'
            }
            if ($d.PSObject.Properties['worker_prime_selection_hits'] -and
                (!$primeCounts -or !(Test-PerformanceCount $d.worker_prime_selection_hits) -or
                $d.worker_prime_selection_hits -gt $d.worker_prime_count_hits)) {
                throw 'Invalid prefix selection reuse count.'
            }
            if ($QueuedSuffix -and ($d.model_dispatches -ne 1 -or $d.worker_first_page_starts -ne 1 -or
                $d.worker_count_only_starts -ne 0 -or ($priming -and $d.worker_prime_starts -ne 0))) {
                throw 'Queued suffix did not issue exactly one complete search.'
            }
        }
        $hasObserved = $null -ne $row.PSObject.Properties['worker_return_to_result_observed_ms']
        $hasPaint = $null -ne $row.PSObject.Properties['observed_to_offscreen_paint_ms']
        if ($QueuedSuffix -or $hasObserved -or $hasPaint) {
            if (!$hasObserved -or !$hasPaint -or !(Test-PerformanceNumber $row.worker_return_to_result_observed_ms) -or
                !(Test-PerformanceNumber $row.observed_to_offscreen_paint_ms) -or
                [math]::Abs(($row.worker_return_to_result_observed_ms + $row.observed_to_offscreen_paint_ms) -
                    $row.worker_page_return_to_offscreen_paint_ms) -gt 0.000001) { throw 'Invalid observed-to-paint phases.' }
        }
    }
}

function Test-FreshPageInteger($n) {
    return ($n -is [int] -or $n -is [long] -or $n -is [System.Numerics.BigInteger]) -and $n -ge 0
}

function ConvertFrom-FreshPageReport([string]$Json, $RequestedMappingMiB, [switch]$PreviewMiss) {
    if ([string]::IsNullOrWhiteSpace($Json) -or !$Json.TrimStart().StartsWith('{')) { throw 'Missing fresh-page report object.' }
    $report = ConvertFrom-Json -InputObject $Json -ErrorAction Stop
    if ($report -isnot [pscustomobject] -or $report.mode -isnot [string] -or $report.mode -cne 'fresh_page' -or
        $null -eq $report.PSObject.Properties['requested_mapping_mib'] -or
        $report.samples -isnot [array] -or $report.samples.Count -ne 7) { throw 'Invalid fresh-page report.' }
    if ($null -eq $RequestedMappingMiB) {
        if ($null -ne $report.requested_mapping_mib) { throw 'Wrong requested mapping.' }
    } elseif (!(Test-FreshPageInteger $report.requested_mapping_mib) -or $report.requested_mapping_mib -ne $RequestedMappingMiB) {
        throw 'Wrong requested mapping.'
    }
    for ($i = 0; $i -lt $report.samples.Count; ++$i) {
        $row = $report.samples[$i]
        if ($row -isnot [pscustomobject] -or !(Test-FreshPageInteger $row.sample) -or $row.sample -ne ($i + 1) -or
            !(Test-FreshPageInteger $row.total_count) -or !(Test-FreshPageInteger $row.page_rows)) { throw 'Invalid fresh-page sample or count.' }
        $expectedRows = if ($row.total_count -lt 50) { $row.total_count } else { 50 }
        if ($row.page_rows -ne $expectedRows -or !(Test-FreshPageInteger $row.database_bytes) -or $row.database_bytes -eq 0 -or
            $null -eq $row.PSObject.Properties['effective_mapping_bytes'] -or
            ($null -ne $row.effective_mapping_bytes -and !(Test-FreshPageInteger $row.effective_mapping_bytes))) {
            throw 'Invalid fresh-page rows, database size or mapping.'
        }
        foreach ($name in 'working_set_bytes','private_bytes','peak_working_set_bytes','read_calls','read_bytes') {
            if (!(Test-FreshPageInteger $row.$name)) { throw 'Invalid fresh-page memory or I/O counter.' }
        }
        foreach ($name in 'working_set_before_bytes','private_before_bytes','after_close_working_set_bytes','after_close_private_bytes') {
            if ($null -ne $row.PSObject.Properties[$name] -and !(Test-FreshPageInteger $row.$name)) { throw 'Invalid fresh-page memory observation.' }
        }
        if ($row.peak_working_set_bytes -lt $row.working_set_bytes) { throw 'Invalid fresh-page peak working set.' }
        if (!(Test-PerformanceNumber $row.open_ms) -or !(Test-PerformanceNumber $row.page_ms) -or
            $row.repository -isnot [pscustomobject]) { throw 'Invalid fresh-page timing.' }
        $sum = 0.0
        foreach ($name in 'plan_snapshot_token_ms','exact_count_ms','ordered_page_and_projection_ms') {
            if (!(Test-PerformanceNumber $row.repository.$name)) { throw 'Invalid fresh-page repository phase.' }
            $sum += [double]$row.repository.$name
        }
        if ($sum -gt ([double]$row.page_ms + 0.000001)) { throw 'Fresh-page phases exceed page time.' }
        # The existing row memory values are the page observations; preview memory is post-read.
        $hasPreview = $null -ne $row.PSObject.Properties['preview_miss']
        if ($hasPreview -ne [bool]$PreviewMiss) { throw 'Fresh-page preview does not match the request.' }
        if ($PreviewMiss) {
            $preview = $row.preview_miss
            if ($preview -isnot [pscustomobject] -or $preview.reference_equal -isnot [bool] -or
                -not $preview.reference_equal -or $preview.read_path -isnot [string] -or
                $preview.read_path -cnotin @('column','incremental_utf16le')) { throw 'Invalid fresh-page preview.' }
            $fields = 'reference_equal','read_path','elapsed_ms','lookup_ms','materialize_ms','read_calls','read_bytes',
                      'working_set_bytes','private_bytes','peak_working_set_bytes','peak_private_bytes'
            foreach ($property in $preview.PSObject.Properties.Name) {
                if ($property -cnotin $fields) { throw 'Unexpected fresh-page preview field.' }
            }
            foreach ($name in 'elapsed_ms','lookup_ms','materialize_ms') {
                if (!(Test-PerformanceNumber $preview.$name)) { throw 'Invalid fresh-page preview timing.' }
            }
            if (([double]$preview.lookup_ms + [double]$preview.materialize_ms) -gt ([double]$preview.elapsed_ms + 0.000001)) {
                throw 'Fresh-page preview phases exceed elapsed time.'
            }
            foreach ($name in 'read_calls','read_bytes','working_set_bytes','private_bytes','peak_working_set_bytes','peak_private_bytes') {
                if (!(Test-FreshPageInteger $preview.$name)) { throw 'Invalid fresh-page preview counter.' }
            }
            if ($preview.peak_working_set_bytes -lt $preview.working_set_bytes -or
                $preview.peak_private_bytes -lt $preview.private_bytes) { throw 'Invalid fresh-page preview peak.' }
        }
    }
    return $report
}

# Validate the original JSON property stream, not just ConvertFrom-Json's object:
# duplicate keys could otherwise hide private data in the file that is published.
function Assert-PreviewReportFields([System.Text.Json.JsonElement]$object, [string[]]$fields, [string]$diagnostic) {
    if ($object.ValueKind -ne [System.Text.Json.JsonValueKind]::Object) { throw "Invalid $diagnostic object." }
    $remaining = [System.Collections.Generic.HashSet[string]]::new($fields, [StringComparer]::Ordinal)
    foreach ($property in $object.EnumerateObject()) {
        if (-not $remaining.Remove($property.Name)) { throw "Unexpected $diagnostic field." }
    }
    if ($remaining.Count) { throw "Missing $diagnostic field." }
}

function Get-PreviewReportTimings([System.Text.Json.JsonElement]$row, [string[]]$timings, [string]$diagnostic) {
    $values = @{}
    foreach ($name in $timings) {
        $number = $row.GetProperty($name)
        if ($number.ValueKind -ne [System.Text.Json.JsonValueKind]::Number) { throw "Invalid $diagnostic timing." }
        $raw = $number.GetRawText()
        # Reject negative values even when their magnitude underflows a double; allow negative zero.
        if ($raw.StartsWith('-') -and $raw -cnotmatch '^-0(?:\.0+)?(?:[eE][+-]?[0-9]+)?$') { throw "Invalid $diagnostic timing." }
        $value = $number.GetDouble()
        if (!(Test-PerformanceNumber $value)) { throw "Invalid $diagnostic timing." }
        $values[$name] = $value
    }
    return $values
}

function Test-PreviewReportCounter([System.Text.Json.JsonElement]$number) {
    # Check the JSON integer spelling without imposing an artificial counter maximum.
    return $number.ValueKind -eq [System.Text.Json.JsonValueKind]::Number -and $number.GetRawText() -cmatch '^(?:-?0|[1-9][0-9]*)$'
}

function Assert-SelectionPreviewReport([string]$Json) {
    if ([string]::IsNullOrWhiteSpace($Json)) { throw 'Missing selection-preview report.' }
    $document = [System.Text.Json.JsonDocument]::Parse($Json, [System.Text.Json.JsonDocumentOptions]::new())
    try {
        $root = $document.RootElement
        Assert-PreviewReportFields $root @('mode','samples') 'selection-preview'
        $mode = $root.GetProperty('mode')
        $samples = $root.GetProperty('samples')
        if ($mode.ValueKind -ne [System.Text.Json.JsonValueKind]::String -or $mode.GetString() -cne 'selection_preview' -or
            $samples.ValueKind -ne [System.Text.Json.JsonValueKind]::Array -or $samples.GetArrayLength() -notin 6,9,12) {
            throw 'Invalid selection-preview report.'
        }
        $fields = 'slot','scenario','same_previous','reused_object','reference_equal',
            'select_to_worker_ms','worker_read_ms','worker_to_show_ms','select_to_show_ms','read_calls','read_bytes',
            'edit_set_text_calls','edit_set_text_ms'
        $timings = 'select_to_worker_ms','worker_read_ms','worker_to_show_ms','select_to_show_ms','edit_set_text_ms'
        $scenarios = 'first','held','released'
        $booleans = [System.Text.Json.JsonValueKind]::True, [System.Text.Json.JsonValueKind]::False
        $i = 0
        foreach ($row in $samples.EnumerateArray()) {
            Assert-PreviewReportFields $row $fields 'selection-preview'
            $slot = $row.GetProperty('slot')
            $scenario = $row.GetProperty('scenario')
            $expectedSlot = [int][math]::Floor($i / 3) + 1
            $phase = $i % 3
            if ($slot.ValueKind -ne [System.Text.Json.JsonValueKind]::Number -or $slot.GetRawText() -cne [string]$expectedSlot -or
                $scenario.ValueKind -ne [System.Text.Json.JsonValueKind]::String -or $scenario.GetString() -cne $scenarios[$phase]) {
                throw 'Invalid selection-preview sequence.'
            }
            $same = $row.GetProperty('same_previous')
            $reused = $row.GetProperty('reused_object')
            if ($same.ValueKind -notin $booleans -or $reused.ValueKind -notin $booleans -or
                $row.GetProperty('reference_equal').ValueKind -ne [System.Text.Json.JsonValueKind]::True) {
                throw 'Invalid selection-preview identity.'
            }
            $samePrevious = $same.ValueKind -eq [System.Text.Json.JsonValueKind]::True
            $reusedObject = $reused.ValueKind -eq [System.Text.Json.JsonValueKind]::True
            if (($phase -eq 0 -and ($samePrevious -or $reusedObject)) -or
                ($phase -eq 1 -and -not $samePrevious) -or
                ($phase -eq 2 -and (-not $samePrevious -or $reusedObject))) {
                throw 'Invalid selection-preview classification.'
            }
            $values = Get-PreviewReportTimings $row $timings 'selection-preview'
            $sum = $values.select_to_worker_ms + $values.worker_read_ms + $values.worker_to_show_ms
            if ([double]::IsInfinity($sum) -or [math]::Abs($sum - $values.select_to_show_ms) -gt 0.000001) {
                throw 'Invalid selection-preview phase total.'
            }
            foreach ($name in 'read_calls','read_bytes','edit_set_text_calls') {
                if (!(Test-PreviewReportCounter ($row.GetProperty($name)))) { throw 'Invalid selection-preview counter.' }
            }
            if ($values.edit_set_text_ms -gt ($values.select_to_show_ms + 0.000001) -or
                ($row.GetProperty('edit_set_text_calls').GetRawText() -cmatch '^-?0$' -and
                 $row.GetProperty('edit_set_text_ms').GetRawText() -cnotmatch '^-?0(?:\.0+)?(?:[eE][+-]?[0-9]+)?$')) {
                throw 'Invalid selection-preview native edit timing.'
            }
            ++$i
        }
    } finally { $document.Dispose() }
}

function Assert-SupersededPreviewReport([string]$Json) {
    if ([string]::IsNullOrWhiteSpace($Json)) { throw 'Missing superseded-preview report.' }
    $document = [System.Text.Json.JsonDocument]::Parse($Json, [System.Text.Json.JsonDocumentOptions]::new())
    try {
        $root = $document.RootElement
        Assert-PreviewReportFields $root @('mode','samples') 'superseded-preview'
        $mode = $root.GetProperty('mode')
        $samples = $root.GetProperty('samples')
        if ($mode.ValueKind -ne [System.Text.Json.JsonValueKind]::String -or
            -not [string]::Equals($mode.GetString(), 'superseded_preview', [StringComparison]::Ordinal) -or
            $samples.ValueKind -ne [System.Text.Json.JsonValueKind]::Array -or $samples.GetArrayLength() -ne 7) {
            throw 'Invalid superseded-preview report.'
        }
        $timings = 'old_start_to_switch_ms','signal_to_switch_ms','switch_to_old_exit_ms','old_exit_to_new_start_ms',
            'new_read_ms','new_return_to_show_ms','switch_to_show_ms','standalone_read_ms','standalone_to_show_ms'
        $counters = 'stale_shows','old_bytes_at_signal','old_read_calls','old_read_bytes','standalone_read_calls','standalone_read_bytes'
        $fields = @('sample','old_outcome','reference_equal','standalone_reference_equal') + $timings + $counters
        $outcomes = @('completed','cancelled')
        $i = 0
        foreach ($row in $samples.EnumerateArray()) {
            Assert-PreviewReportFields $row $fields 'superseded-preview'
            ++$i
            $sample = $row.GetProperty('sample')
            $outcome = $row.GetProperty('old_outcome')
            if ($sample.ValueKind -ne [System.Text.Json.JsonValueKind]::Number -or $sample.GetRawText() -cne [string]$i -or
                $outcome.ValueKind -ne [System.Text.Json.JsonValueKind]::String -or [array]::IndexOf($outcomes, $outcome.GetString()) -lt 0 -or
                $row.GetProperty('reference_equal').ValueKind -ne [System.Text.Json.JsonValueKind]::True -or
                $row.GetProperty('standalone_reference_equal').ValueKind -ne [System.Text.Json.JsonValueKind]::True) {
                throw 'Invalid superseded-preview sample or outcome.'
            }
            foreach ($name in $counters) {
                if (!(Test-PreviewReportCounter ($row.GetProperty($name)))) { throw 'Invalid superseded-preview counter.' }
            }
            $signalBytes = [System.Numerics.BigInteger]::Parse($row.GetProperty('old_bytes_at_signal').GetRawText())
            $oldBytes = [System.Numerics.BigInteger]::Parse($row.GetProperty('old_read_bytes').GetRawText())
            if ($signalBytes -lt 1MB -or $signalBytes -gt $oldBytes -or
                $row.GetProperty('old_read_calls').GetRawText() -cmatch '^-?0$' -or
                $row.GetProperty('stale_shows').GetRawText() -cnotmatch '^-?0$') { throw 'Invalid superseded-preview trace counters.' }

            $values = Get-PreviewReportTimings $row $timings 'superseded-preview'
            $sum = $values.switch_to_old_exit_ms + $values.old_exit_to_new_start_ms + $values.new_read_ms + $values.new_return_to_show_ms
            if ([double]::IsInfinity($sum) -or [math]::Abs($sum - $values.switch_to_show_ms) -gt 0.000001 -or
                $values.signal_to_switch_ms -gt $values.old_start_to_switch_ms -or
                $values.standalone_read_ms -gt ($values.standalone_to_show_ms + 0.000001)) { throw 'Invalid superseded-preview chronology.' }
        }
    } finally { $document.Dispose() }
}

function ConvertFrom-PerformanceReport([string]$Json, [string]$Mode, [string]$Query, [string]$Term) {
    # The leading object check also prevents single-element JSON arrays from being unwrapped as reports.
    if ([string]::IsNullOrWhiteSpace($Json) -or !$Json.TrimStart().StartsWith('{')) { throw 'Missing report object.' }
    $report = ConvertFrom-Json -InputObject $Json -ErrorAction Stop
    if ($report.metrics -isnot [pscustomobject] -or $report.all_measured_budgets_met -isnot [bool]) { throw 'Incomplete report.' }
    if ($Mode -eq 'Real') {
        if (!$Term) { $Term = 'connect' }
        if ($report.mode -isnot [string] -or $report.mode -cne 'real' -or $null -ne $report.query_metrics -or
            $report.prefixes -isnot [array] -or $report.prefixes.Count -ne $Term.Length -or
            $report.sample_counts -isnot [array] -or $report.sample_counts.Count -ne 7) { throw 'Wrong or incomplete real run.' }
        $rounds = $report.sample_counts.Count
        if ($report.metrics.last_key_to_first_page_paint.sample_count -ne $rounds -or
            $report.metrics.key_message_blocking.sample_count -ne ($rounds * $Term.Length) -or
            $report.metrics.scheduled_key_delay.sample_count -ne ($rounds * $Term.Length)) { throw 'Missing typing samples.' }
        Assert-FirstPagePhases $report.first_page_phases $report.metrics.last_key_to_first_page_paint.samples
        $required = 'key_message_blocking','scheduled_key_delay','last_key_to_first_page_paint'
    } else {
        $selection = if ($Query) { $Query } else { 'mixed' }
        if ($report.measurement_format -cne 'winclipboardx-performance-v2' -or $report.build -cne 'Release' -or
            $report.query_selection -isnot [string] -or $report.query_selection -cne $selection -or
            $report.query_metrics -isnot [pscustomobject] -or $report.mode -ceq 'real') { throw 'Wrong synthetic run.' }
        $required = 'database_and_hidden_ui_first_result','cached_hidden_list_paint','selection_and_hidden_list_paint',
            'repository_first_page','repository_search_first_page','search_input_to_hidden_result_paint_including_debounce','settled_probe_working_set'
        $queries = if ($Query) { $Query } else { 'rare_ascii','rare_cjk','common','no_match' }
        foreach ($name in $queries) {
            $entry = $report.query_metrics.$name
            Assert-PerformanceSamples $entry.repository_search_first_page $true
            Assert-PerformanceSamples $entry.first_result_available_including_debounce $false
            Assert-PerformanceSamples $entry.search_input_to_hidden_result_paint_including_debounce $true
        }
    }
    foreach ($name in $required) { if (!$report.metrics.PSObject.Properties[$name]) { throw 'Missing core metric.' } }
    $within = $true
    foreach ($property in $report.metrics.PSObject.Properties) {
        Assert-PerformanceSamples $property.Value $true
        $within = $within -and $property.Value.within_budget
    }
    if ($report.all_measured_budgets_met -ne $within) { throw 'Invalid budget summary.' }
    return $report
}

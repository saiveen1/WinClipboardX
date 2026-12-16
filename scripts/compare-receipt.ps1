function Get-ComparisonFixtureFilter([string]$Workload) {
    switch -CaseSensitive ($Workload) {
        'Ingest' { 'performance replay isolated ingest' }
        'IngestFile' { 'performance replay isolated file ingest' }
        'Pack' { 'performance replay isolated pack' }
        default { throw 'Expected a generated workload.' }
    }
}

function Read-ComparisonReceipt {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory)][string]$Root,
        [Parameter(Mandatory)][ValidateSet('Search','Capture','Ingest','IngestFile','Pack', IgnoreCase=$false)][string]$Workload,
        [Parameter(Mandatory)][ValidateSet('A','B', IgnoreCase=$false)][string]$Arm,
        [Parameter(Mandatory)][string]$WorkerId,
        [Parameter(Mandatory)][string]$ExpectedSha256
    )
    $ErrorActionPreference = 'Stop'
    Set-StrictMode -Version 1.0 # The shared validators read optional properties.

    # Deny writes and replacements until all the evidence has been checked.
    $files = [Collections.Generic.List[IO.FileStream]]::new()
    function Read-ReceiptFile($relative, [switch]$Digest) {
        $path = $Root
        foreach ($part in $relative.Split('/')) {
            $path = [IO.Path]::Combine($path, $part)
            if ([IO.File]::GetAttributes($path) -band [IO.FileAttributes]::ReparsePoint) { throw 'Unexpected link.' }
        }
        $file = [IO.File]::Open($path, 'Open', 'Read', 'Read')
        $files.Add($file)
        if ($Digest) { return (Get-FileHash -InputStream $file -Algorithm SHA256).Hash }
        $reader = [IO.StreamReader]::new($file, [Text.UTF8Encoding]::new($false, $true), $false, 4096, $true)
        try { return $reader.ReadToEnd() } finally { $reader.Dispose() }
    }

    # ConvertFrom-Json silently keeps the last value of duplicate properties.
    function Assert-ReceiptJson($node) {
        if ($node.ValueKind -eq 'Object') {
            $seen = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
            foreach ($property in $node.EnumerateObject()) {
                if (!$seen.Add($property.Name)) { throw 'Duplicate field.' }
                Assert-ReceiptJson $property.Value
            }
        } elseif ($node.ValueKind -eq 'Array') {
            foreach ($element in $node.EnumerateArray()) { Assert-ReceiptJson $element }
        } elseif ($node.ValueKind -eq 'Number' -and $node.GetRawText() -cmatch '^-(?!0(?:\.0+)?(?:[eE][+-]?[0-9]+)?$)') {
            throw 'Negative measurement.'
        }
    }
    function Read-ReceiptJson($text, [string[]]$fields, $mode, $keys) {
        $doc = [Text.Json.JsonDocument]::Parse($text, [Text.Json.JsonDocumentOptions]::new())
        try {
            Assert-PreviewReportFields $doc.RootElement $fields 'receipt'
            Assert-ReceiptJson $doc.RootElement
            if ($mode -eq 'Search') {
                Assert-PreviewReportFields ($doc.RootElement.GetProperty('metrics')) $keys 'search'
            } elseif ($mode -eq 'Capture') {
                foreach ($row in $doc.RootElement.GetProperty('samples').EnumerateArray()) {
                    Assert-PreviewReportFields ($row.GetProperty('capture')) $keys 'capture'
                }
            }
        } finally { $doc.Dispose() }
        if ($mode -eq 'Search') { return ConvertFrom-PerformanceReport -Json $text -Mode Real }
        if ($mode -eq 'Capture') { return ConvertFrom-FreshPageReport -Json $text -RequestedMappingMiB $null }
        return ConvertFrom-Json -InputObject $text
    }

    $stage = 'validator'
    try {
        . (Join-Path $PSScriptRoot 'performance-report-validation.ps1')
        $stage = 'request'
        $Root = [IO.Path]::GetFullPath($Root, $PWD.ProviderPath)
        $worker = [guid]::ParseExact($WorkerId, 'D')
        if ($worker -eq [guid]::Empty -or $WorkerId -ne $worker.ToString() -or
            $ExpectedSha256 -cnotmatch '\A[0-9A-Fa-f]{64}\z') { throw 'Invalid identity.' }
        $run = "out/checks/$worker"
        $ingest = $Workload -in 'Ingest','IngestFile','Pack'
        $check = if ($ingest) { 'Regression' } elseif ($Workload -eq 'Search') { 'Performance' } else { 'FreshPage' }
        $filter = if ($ingest) { Get-ComparisonFixtureFilter $Workload } else { '' }
        $request = Read-ReceiptJson (Read-ReceiptFile "$run/request.json") @('check','skipBuild','enforceBudgets','filter','sourceFile')
        if ($request.check -isnot [string] -or !$check.Equals($request.check) -or
            $request.filter -isnot [string] -or !$filter.Equals($request.filter) -or
            $request.sourceFile -isnot [string] -or $request.sourceFile.Length -or
            $request.skipBuild -isnot [bool] -or ($ingest -and $request.skipBuild) -or
            $request.enforceBudgets -isnot [bool] -or ($request.enforceBudgets -and $Workload -ne 'Search')) { throw 'Wrong request.' }

        $stage = 'log'
        $lines = (Read-ReceiptFile "$run/run.log") -split '\r?\n'
        # The first handle still denies writes and replacements.
        $logHash = Read-ReceiptFile "$run/run.log" -Digest
        if (@($lines -match '\[worker\]').Count -ne 1 -or $lines -match '\[real/read-only\]|\] FAILED:|FAILURE!|^performance_probe:' -or
            $lines -match '^(?:Preparing|Reusing) fixed synthetic dataset:|^phase=(?:sample|text_capture) ' -or
            $lines[0] -cnotmatch '^\[worker\] started pid=([1-9][0-9]*)$') { throw 'Invalid worker log.' }
        $stage = 'exit'
        $exit = "$run/exit-$([int]$Matches[1]).txt"
        if ([IO.Directory]::GetFiles((Join-Path $Root $run), 'exit-*.txt').Length -ne 1 -or
            (Read-ReceiptFile $exit) -cnotmatch '\A0(?:\r?\n)?\z') { throw 'Unverified worker.' }
        $stage = 'hash'
        $exe = if ($ingest) { 'debug/winclipboardx_tests.exe' } else { 'release/performance_probe.exe' }
        $hash = Read-ReceiptFile "out/build/local/$exe" -Digest
        if ($hash -ne $ExpectedSha256) { throw 'Binary mismatch.' }

        $report = $budgets = $null
        $metrics = [ordered]@{}
        $published = @($lines -match '^(?:Performance report|[\w-]+ diagnostic(?: \(not acceptance\))?):')
        if ($ingest) {
            $stage = 'ingest'
            $fileIngest = $Workload -ceq 'IngestFile'
            $marker = @{Ingest='ingest-samples';IngestFile='ingest-file-samples';Pack='pack-samples'}[$Workload]
            $samples = @($lines -match '\[(?:ingest(?:-file)?|pack)-samples\]')
            $profiles = @($lines -match '\[ingest-file-profile\]')
            $cases = @($lines -match '\[doctest\] test cases:')
            $pass = @($lines -match '\[fixtures\] PASS')
            if ($published.Count -or $lines -match '^Measuring the real clipboard database|^phase=|^\[test mode\] Active' -or
                $pass.Count -ne 1 -or $pass[0] -cne '[fixtures] PASS; executed=1; passed=1; failed=0' -or
                $cases.Count -ne 1 -or $cases[0] -cnotmatch '^\[doctest\] test cases:\s*1\s*\|\s*1 passed\s*\|\s*0 failed\s*\|\s*[0-9]+ skipped\s*$' -or
                $samples.Count -ne 1 -or $samples[0] -cnotmatch ("^\[$marker\] " + '(\{.*\})$')) { throw 'Invalid fixture result.' }
            if ($Workload -ceq 'Pack') {
                $keys = 'pack_ms','pack_mcycles','peak_working_set_bytes','peak_commit_bytes'
                $values = Read-ReceiptJson $Matches[1] (@('units','bytes','frame') + $keys)
                $cohort = $values.units,$values.bytes,$values.frame
                foreach ($size in $cohort) {
                    if (!(Test-FreshPageInteger $size) -or !$size) { throw 'Missing packing inputs.' }
                }
            } else {
                $cohort = if ($fileIngest) { 128,8192 } else { 128,8192,262144,2097152 }
                $keys = foreach ($size in $cohort) {
                    "insert_$($size)_ms"; "repeat_$($size)_ms"
                    if ($fileIngest) { "insert_$($size)_mcycles"; "repeat_$($size)_mcycles" }
                }
                if (!$fileIngest) { $keys += 'peak_working_set_bytes','peak_commit_bytes' }
                $values = Read-ReceiptJson $Matches[1] $keys
            }
            if ($fileIngest) {
                if ($profiles.Count -ne 1 -or $profiles[0] -cnotmatch '^\[ingest-file-profile\] wal ([0-3]) 4 2$') {
                    throw 'Missing WAL and synchronization evidence.'
                }
                $cohort += 4,2,[int]$Matches[1]
            } elseif ($profiles.Count) { throw 'Unexpected WAL evidence for an in-memory test.' }
            foreach ($key in $keys) {
                $peak = $key.EndsWith('_bytes')
                $count = if ($peak) { 1 } else { 7 }
                if ($values.$key -isnot [array] -or $values.$key.Count -ne $count) { throw 'Incomplete ingest samples.' }
                if ($peak -and (!(Test-FreshPageInteger $values.$key[0]) -or !$values.$key[0])) { throw 'Invalid ingest peak.' }
                foreach ($n in $values.$key) { if (!(Test-PerformanceNumber $n)) { throw 'Invalid ingest sample.' } }
                $metrics[$key] = $values.$key
            }
        } else {
            # Only the generated folder name comes from the log. Reconstruct the complete marker locally.
            $stage = 'report path'
            if ($lines -match '\[(?:fixtures|doctest|ingest(?:-file)?-samples|pack-samples|ingest-file-profile|test mode)\]' -or $published.Count -ne 1 -or
                $published[0] -cnotmatch '[\\/]([0-9]{8}-[0-9]{6}-[0-9a-f]{32})[\\/][^\\/]+$') { throw 'Missing unique report.' }
            $report = $Matches[1]
            $dir = "out/performance/$report"
            $metaKeys = 'probe_sha256','mode','started_utc','database_source'
            if ($Workload -eq 'Search') {
                if ($lines -match '^phase=fresh_page ') { throw 'Mixed diagnostics.' }
                $marker = 'Performance report: '
                $fileName = 'results.json'
                $keys = 'message_dispatch_blocking','scheduled_key_delay','key_message_blocking',
                    'last_key_to_first_page_paint','last_key_to_long_text_preview_ready'
                $fields = 'mode','prefixes','metrics','sample_counts','first_page_phases','concurrent_change_observed',
                    'final_repository_count','long_text_preview_samples','all_measured_budgets_met','limitations'
            } else {
                if ($lines -match '^phase=(?:repository_prefix|typing) ') { throw 'Mixed diagnostics.' }
                $marker = 'Fresh-page diagnostic (not acceptance): '
                $fileName = 'fresh-page.json'
                $times = 'hash_ms','lookup_ms','combined_ms','terms_ms','screen_ms'
                $peaks = 'peak_working_set_bytes','peak_commit_bytes'
                $keys = @('n','units','out','bytes') + $times + $peaks
                $metaKeys += 'diagnostic','requested_mapping_mib'
                $fields = 'mode','requested_mapping_mib','diagnostic','samples'
            }
            $path = "$dir/$fileName"
            if (!$published[0].Equals(($marker + (Join-Path $Root $path)), [StringComparison]::OrdinalIgnoreCase)) { throw 'Wrong report path.' }
            $stage = 'metadata'
            $meta = Read-ReceiptJson (Read-ReceiptFile "$dir/run.json") $metaKeys
            if (!'real'.Equals($meta.mode) -or !'active'.Equals($meta.database_source) -or
                $meta.probe_sha256 -isnot [string] -or !$hash.Equals($meta.probe_sha256, [StringComparison]::OrdinalIgnoreCase) -or
                ($Workload -eq 'Capture' -and (!'fresh_page'.Equals($meta.diagnostic) -or $null -ne $meta.requested_mapping_mib))) {
                throw 'Report source mismatch.'
            }
            $stage = $Workload.ToLowerInvariant()
            $data = Read-ReceiptJson (Read-ReceiptFile $path) $fields $Workload $keys
            $stage = 'report time'
            $started = ([datetime]$meta.started_utc).ToUniversalTime()
            $written = [IO.File]::GetLastWriteTimeUtc((Join-Path $Root $path))
            if ($started -lt [IO.File]::GetLastWriteTimeUtc((Join-Path $Root "$run/request.json")) -or
                $started -gt $written -or $written -gt [IO.File]::GetLastWriteTimeUtc((Join-Path $Root $exit))) {
                throw 'Report outside worker interval.'
            }
        }

        if ($Workload -eq 'Search') {
            $stage = 'search cohort'
            $budgets = $data.all_measured_budgets_met
            $final = $data.final_repository_count
            if ($data.concurrent_change_observed -isnot [bool] -or $data.concurrent_change_observed -or
                ($request.enforceBudgets -and !$budgets) -or !(Test-PerformanceCount $final) -or
                !(Test-PerformanceCount $data.long_text_preview_samples) -or $data.long_text_preview_samples -ne 7) { throw 'Incomplete search.' }
            $cohort = @()
            foreach ($prefix in $data.prefixes) {
                if (!$prefix.PSObject.Properties['count'] -or !(Test-PerformanceCount $prefix.length) -or $prefix.length -ne ($cohort.Count + 1) -or
                    !(Test-PerformanceCount $prefix.count) -or !(Test-PerformanceCount $prefix.first_page_items) -or
                    $prefix.first_page_items -ne [math]::Min(50L, $prefix.count) -or !(Test-PerformanceNumber $prefix.elapsed_ms)) { throw 'Invalid prefix.' }
                $cohort += $prefix.count
            }
            if ($cohort[-1] -ne $final) { throw 'Prefix mismatch.' }
            $cohort += $final
            foreach ($n in $data.sample_counts) { if (!(Test-PerformanceCount $n) -or $n -ne $final) { throw 'Search count changed.' } }
            $stage = 'search metrics'
            foreach ($key in $keys) {
                $metric = $data.metrics.$key
                if ($metric.unit -isnot [string] -or !'ms'.Equals($metric.unit) -or
                    !(Test-PerformanceCount $metric.sample_count)) { throw 'Invalid timing.' }
                $metrics[$key] = $metric.samples
            }
            if ($metrics.last_key_to_long_text_preview_ready.Count -ne 7) { throw 'Missing preview samples.' }

            $stage = 'search phases'
            $phases = $data.first_page_phases
            foreach ($phase in $phases) {
                $wait = $phase.dispatch_to_repository_entry_ms
                if (!(Test-PerformanceNumber $wait) -or $wait -gt $phase.model_dispatch_to_worker_page_return_ms -or
                    !(Test-PerformanceCount $phase.input_dispatch.worker_prime_starts)) { throw 'Missing dispatch timing.' }
                if ($phase.PSObject.Properties['repository']) {
                    $elapsed = [double]$wait
                    foreach ($key in 'plan_snapshot_token_ms','exact_count_ms','ordered_page_and_projection_ms') {
                        if (!(Test-PerformanceNumber $phase.repository.$key)) { throw 'Invalid repository time.' }
                        $elapsed += $phase.repository.$key
                    }
                    if ([math]::Abs($elapsed - $phase.model_dispatch_to_worker_page_return_ms) -gt 0.000001) { throw 'Repository sum mismatch.' }
                }
            }
            # The shared validator checks phase sums and requires zero priming time when no job returned.
            $first = $phases[0].input_dispatch
            if (!(Test-PerformanceCount $first.worker_prime_returns) -or !(Test-PerformanceNumber $first.worker_prime_count_ms)) {
                throw 'Missing prime completion data.'
            }
            $metrics.dispatch_ms = @($phases.last_key_to_model_dispatch_ms)
            $metrics.repository_wait_ms = @($phases.dispatch_to_repository_entry_ms)
            $metrics.first_prime_ms = @(if ($first.worker_prime_starts) { $first.worker_prime_count_ms } else { 0 })
            $metrics.first_post_prime_ms = @($first.worker_post_count_prime_ms)
            $metrics.first_paint_ms = @($metrics.last_key_to_first_page_paint[0])
            $metrics.repeat_paint_ms = $metrics.last_key_to_first_page_paint[1..6]
        } elseif ($Workload -eq 'Capture') {
            $stage = 'capture'
            if (!'capture-v1'.Equals($data.diagnostic)) { throw 'Wrong diagnostic.' }
            $first = $data.samples[0]
            $cohort = $first.total_count,$first.capture.n,$first.capture.units,$first.capture.out,$first.capture.bytes,
                $first.database_bytes,$first.effective_mapping_bytes
            foreach ($key in $times) { $metrics[$key] = @() }
            foreach ($row in $data.samples) {
                $c = $row.capture
                if (!(Test-PerformanceCount $row.total_count) -or !(Test-PerformanceCount $c.n) -or $c.n -ne 2 -or
                    $row.total_count -ne $first.total_count -or $row.database_bytes -ne $first.database_bytes -or
                    $row.effective_mapping_bytes -ne $first.effective_mapping_bytes) { throw 'Capture inputs changed.' }
                foreach ($key in 'units','out','bytes') {
                    if (!(Test-FreshPageInteger $c.$key) -or !$c.$key -or $c.$key -ne $first.capture.$key) { throw 'Capture size changed.' }
                }
                foreach ($key in $times) {
                    if (!(Test-PerformanceNumber $c.$key)) { throw 'Invalid capture time.' }
                    $metrics[$key] += $c.$key
                }
                if ([math]::Abs([double]$c.hash_ms + $c.lookup_ms - $c.combined_ms) -gt 0.000001) { throw 'Capture sum mismatch.' }
                foreach ($key in $peaks) {
                    if (!(Test-FreshPageInteger $c.$key) -or !$c.$key -or ($row.sample -gt 1 -and $c.$key -lt $previous.$key)) { throw 'Invalid peak.' }
                    if ($row.sample -eq 1) { $metrics[$key] = @($c.$key) }
                }
                $previous = $c
            }
        }
        $receipt = [ordered]@{arm=$Arm; worker=$worker.ToString(); report=$report; log_sha256=$logHash; binary_sha256=$hash
            cohort=$cohort; metrics=$metrics; budgets_met=$budgets}
        if ($Workload -ceq 'Search') {
            $receipt.prime_starts = $first.worker_prime_starts
            $receipt.prime_returns = $first.worker_prime_returns
        }
        return $receipt
    } catch { throw "Invalid comparison receipt ($stage)." }
    finally { foreach ($file in $files) { $file.Dispose() } }
}

#requires -Version 7.0
. (Join-Path $PSScriptRoot 'compare-statistics.ps1')
. (Join-Path $PSScriptRoot 'compare-html.ps1')
. (Join-Path $PSScriptRoot 'compare-json.ps1')

function Get-ComparisonScope([string]$Workload) {
    switch -CaseSensitive ($Workload) {
        'Ingest' { 'isolated-memory' }
        'Pack' { 'isolated-memory' }
        'IngestFile' { 'isolated-file-wal' }
        'Capture' { 'active-read-only' }
        'Search' { 'active-read-only' }
        default { throw 'Unknown comparison workload.' }
    }
}

function Get-ComparisonSummary($Record) {
    function Test-Digest($Value, $Length = 64) {
        return $Value -is [string] -and $Value.Length -eq $Length -and $Value -cmatch '\A[0-9a-fA-F]+\z'
    }

    if ($Record -isnot [Collections.IDictionary] -or !'WinClipboardX.compare.1'.Equals($Record.format) -or
        !'complete'.Equals($Record.status) -or $Record.workload -isnot [string] -or
        ($Record.pairs -isnot [long] -and $Record.pairs -isnot [int]) -or $Record.pairs -lt 1 -or
        $Record.runs -isnot [array] -or $Record.runs.Length -ne 2 * $Record.pairs) {
        throw 'Only a complete comparison can be replayed.'
    }
    if ($Record.Contains('archive') -and $Record.archive -isnot [bool]) { throw 'Invalid archive flag.' }
    $archive = $Record.Contains('archive') -and $Record.archive
    # Historical sample files used "method" for an explanatory sentence.
    $methodField = if ($archive) { 'method_key' } else { 'method' }
    if ($Record.Contains($methodField) -and
        ($Record[$methodField] -isnot [string] -or !(Test-ComparisonMethod $Record[$methodField]))) {
        throw 'Invalid method key.'
    }
    if ($Record.Contains('first_arm') -and
        ($archive -or $Record.first_arm -isnot [string] -or $Record.first_arm -cnotin 'A','B')) {
        throw 'Invalid first measured arm.'
    }
    if ($archive) {
        if (!'recorded'.Equals($Record.order) -or $Record.experiment -isnot [string] -or
            $Record.experiment -cnotmatch '\AP[1-9][0-9]*\z') { throw 'Expected a numbered recorded experiment.' }
    } elseif (!'alternating'.Equals($Record.order)) { throw 'Regular comparisons require alternating order.' }

    $warmups = @()
    if ($Record.Contains('warmups')) { $warmups = $Record.warmups }
    if ($warmups -isnot [array] -or ($warmups.Length -ne 2 -and (!$archive -or $warmups.Length -ne 0))) {
        throw 'Expected warmups for A then B.'
    }
    $sources = $Record.sources
    if ($sources -isnot [Collections.IDictionary] -or $sources.psbase.Count -ne 2) { throw 'Expected two sources.' }
    foreach ($arm in 'A','B') {
        $source = $sources[$arm]
        if ($source -isnot [Collections.IDictionary] -or !(Test-Digest $source.commit 40) -or
            !(Test-Digest $source.tree 40) -or !(Test-Digest $source.binary_sha256) -or
            ($source.Contains('staged') -and $source.staged -isnot [bool]) -or
            ((!$archive -or $source.Contains('harness_sha256')) -and !(Test-Digest $source.harness_sha256))) {
            throw "Missing comparison build identity for $arm."
        }
    }
    if ($sources.A.tree -ieq $sources.B.tree -or $sources.A['harness_sha256'] -ine $sources.B['harness_sha256']) {
        throw 'Expected distinct source trees and a common measurement harness.'
    }
    if (!$archive -or $sources.A.Contains('build') -or $sources.B.Contains('build')) {
        foreach ($arm in 'A','B') {
            $source = $sources[$arm]
            if ($source.build -isnot [Collections.IDictionary] -or !'Release'.Equals($source.build.BUILD_TYPE) -or
                $source.build.CXX_FLAGS_RELEASE -isnot [string] -or !(Test-Digest $source.archive_sha256) -or
                !(Test-Digest $source.cmake_sha256) -or !(Test-Digest $source.preset_sha256) -or
                $source.dependencies -isnot [Collections.IDictionary] -or !$source.dependencies.psbase.Count) {
                throw 'Incomplete comparison build metadata.'
            }
            foreach ($value in $source.dependencies.psbase.Values) {
                if (!(Test-Digest $value)) { throw 'Unverified dependency.' }
            }
        }
        foreach ($field in 'build','dependencies') {
            $a = $sources.A[$field]
            $b = $sources.B[$field]
            if ($a.psbase.Count -ne $b.psbase.Count) { throw "Different $field inputs." }
            foreach ($key in $a.psbase.Keys) {
                if ($a[$key] -isnot [string] -or !$a[$key].Equals($b[$key])) { throw "Different $field inputs." }
            }
        }
    }

    $sizes = @{}
    $expected = $Record.runs[0].cohort
    switch -CaseSensitive ($Record.workload) {
        'Search' {
            $cohortSize = 8
            $limits = @{last_key_to_first_page_paint=200;last_key_to_long_text_preview_ready=500;
                key_message_blocking=50;message_dispatch_blocking=50;scheduled_key_delay=35}
            foreach ($key in 'last_key_to_first_page_paint','last_key_to_long_text_preview_ready','dispatch_ms','repository_wait_ms') {
                $sizes[$key] = 7
            }
            $sizes.message_dispatch_blocking = -1
            $sizes.key_message_blocking = $sizes.scheduled_key_delay = 49
            $sizes.first_paint_ms = $sizes.first_prime_ms = $sizes.first_post_prime_ms = 1
            $sizes.repeat_paint_ms = 6
        }
        'Capture' {
            $cohortSize = if ($archive -and $expected.Length -eq 5) { 5 } else { 7 }
            foreach ($key in 'hash_ms','lookup_ms','combined_ms','terms_ms','screen_ms') { $sizes[$key] = 7 }
            $sizes.peak_working_set_bytes = $sizes.peak_commit_bytes = 1
        }
        'Pack' {
            $cohortSize = 3
            $sizes.pack_ms = $sizes.pack_mcycles = 7
            $sizes.peak_working_set_bytes = $sizes.peak_commit_bytes = 1
        }
        { $_ -cin 'Ingest','IngestFile' } {
            $units = if ($_ -ceq 'IngestFile') { 128,8192 } else { 128,8192,262144,2097152 }
            if ($_ -ceq 'IngestFile') {
                $sync = $expected[4]
                if (($sync -isnot [long] -and $sync -isnot [int]) -or $sync -lt 0 -or $sync -gt 3) {
                    throw 'Missing SQLite synchronization level.'
                }
                $expected = $units + @(4,2,$sync)
            } else { $expected = $units }
            $cohortSize = $expected.Length
            if ($Record.workload -ceq 'Ingest' -and $Record.runs[0].metrics.Contains('peak_working_set_bytes')) {
                $sizes.peak_working_set_bytes = $sizes.peak_commit_bytes = 1
            }
            foreach ($n in $units) {
                # File comparisons predating the thread counter retain only elapsed times.
                if ($Record.workload -ceq 'IngestFile' -and $Record.runs[0].metrics.Contains('insert_128_mcycles')) {
                    $sizes["insert_$($n)_mcycles"] = $sizes["repeat_$($n)_mcycles"] = 7
                }
                $sizes["insert_${n}_ms"] = $sizes["repeat_${n}_ms"] = 7
            }
        }
        default { throw 'Unknown comparison workload.' }
    }
    $scope = Get-ComparisonScope $Record.workload
    if (!$scope.Equals($Record.scope)) { throw 'Wrong comparison data source.' }

    # Apply the same arm, metric and numeric checks without pooling warmups into the measured samples.
    if ($warmups.Length) { $null = Get-ComparisonStatistics -Runs $warmups }
    $stats = Get-ComparisonStatistics -Runs $Record.runs -RecordedOrder:$archive -FirstB:($Record['first_arm'] -ceq 'B')
    $workers = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    $misses = @{A=0;B=0}
    $all = $Record.runs + $warmups
    for ($i = 0; $i -lt $all.Length; ++$i) {
        $run = $all[$i]
        if ($run.worker -isnot [string] -or !$workers.Add($run.worker) -or
            $run.binary_sha256 -isnot [string] -or
            !$sources[$run.arm].binary_sha256.Equals($run.binary_sha256, [StringComparison]::OrdinalIgnoreCase)) {
            throw 'Duplicate worker or unexpected binary.'
        }
        if ($archive) {
            if (!(Test-Digest $run.worker)) { throw 'Expected an archived worker log digest.' }
        } else {
            $id = [guid]::Empty
            if (![guid]::TryParseExact($run.worker, 'D', [ref]$id) -or $id -eq [guid]::Empty -or
                $id.ToString() -ine $run.worker) { throw 'Invalid comparison worker ID.' }
        }

        $cohort = $run.cohort
        if ($cohort -isnot [array] -or $cohort.Rank -ne 1 -or $cohort.Length -ne $cohortSize) {
            throw 'Invalid comparison cohort shape.'
        }
        for ($j = 0; $j -lt $cohortSize; ++$j) {
            $n = $cohort[$j]
            if (($n -isnot [long] -and $n -isnot [int]) -or $n -lt 0 -or $n -ne $expected[$j] -or
                (($j -eq 0 -or $Record.workload -eq 'Search') -and $n -gt [uint32]::MaxValue)) {
                throw 'Invalid or inconsistent comparison cohort.'
            }
        }

        $metrics = $run.metrics
        if ($metrics.psbase.Count -ne $sizes.Count) { throw 'Unexpected comparison metric set.' }
        foreach ($key in $sizes.Keys) {
            if ($metrics.psbase.Keys -cnotcontains $key -or ($sizes[$key] -gt 0 -and $metrics[$key].Length -ne $sizes[$key])) {
                throw "Missing or incomplete $key samples."
            }
        }
        if ($Record.workload -ne 'Search' -and $null -ne $run['budgets_met']) { throw 'Unexpected budget outcome.' }
        if ($sizes.Contains('peak_commit_bytes')) {
            foreach ($key in 'peak_working_set_bytes','peak_commit_bytes') {
                $bytes = $metrics[$key][0]
                if (($bytes -isnot [long] -and $bytes -isnot [int]) -or !$bytes) { throw 'Invalid measurement peak.' }
            }
        }
        if ($Record.workload -eq 'Search') {
            if (!$archive -or $run.Contains('prime_starts') -or $run.Contains('prime_returns')) {
                foreach ($key in 'prime_starts','prime_returns') {
                    $value = $run[$key]
                    if (($value -isnot [long] -and $value -isnot [int]) -or $value -lt 0 -or $value -gt [uint32]::MaxValue) {
                        throw 'Invalid prime counter.'
                    }
                }
                if ($run.prime_returns -gt $run.prime_starts -or (!$run.prime_returns -and
                    ($metrics.first_prime_ms[0] -ne 0 -or $metrics.first_post_prime_ms[0] -ne 0))) {
                    throw 'Inconsistent prime completion.'
                }
            }
            if ($cohort[6] -ne $cohort[7]) { throw 'Search final count differs from the last prefix.' }
            $paint = $metrics.first_paint_ms + $metrics.repeat_paint_ms
            for ($j = 0; $j -lt 7; ++$j) {
                if ($paint[$j] -ne $metrics.last_key_to_first_page_paint[$j]) { throw 'Inconsistent search paint samples.' }
            }
            $ok = $true
            foreach ($key in $limits.Keys) {
                $values = [double[]]$metrics[$key].Clone()
                [array]::Sort($values)
                if ($values[[math]::Ceiling($values.Length * 0.95)-1] -gt $limits[$key]) { $ok = $false }
            }
            if ($run.budgets_met -isnot [bool] -or $ok -ne $run.budgets_met) {
                throw 'Search budget flag disagrees with the raw samples.'
            }
            if (!$ok -and $i -lt $Record.runs.Length) { ++$misses[$run.arm] }
        } elseif ($Record.workload -ceq 'Pack') {
            if ($cohort[0] -ne 8388608 -or $cohort[1] -lt $cohort[0] -or $cohort[1] -gt 3 * $cohort[0] -or
                !$cohort[2] -or $cohort[2] -ge $cohort[1] -or $cohort[2] -ge 2 * $cohort[0]) {
                throw 'Invalid UTF-8 packing cohort.'
            }
        } elseif ($Record.workload -eq 'Capture') {
            if ($cohort[1] -ne 2 -or !$cohort[2] -or !$cohort[3] -or !$cohort[4]) { throw 'Invalid capture inputs.' }
            if ($cohort.Length -eq 7 -and !$cohort[5]) { throw 'Missing capture database size.' }
            for ($j = 0; $j -lt 7; ++$j) {
                if ([math]::Abs([double]$metrics.hash_ms[$j] + $metrics.lookup_ms[$j] - $metrics.combined_ms[$j]) -gt 0.000001) {
                    throw 'Capture sum mismatch.'
                }
            }
        }
    }
    [ordered]@{ workload=$Record.workload; scope=$scope; pairs=$Record.pairs; budget_misses=$misses; metrics=$stats }
}

function Format-ComparisonSummary($Record, $Summary) {
    $culture = [Globalization.CultureInfo]::InvariantCulture
    function Show-Number($x) { if ($null -eq $x) { return 'n/a' }; ([double]$x).ToString('0.###',$culture) }
    "# WinClipboardX $($Summary.workload) comparison"
    ''
    foreach ($arm in 'A','B') {
        $source = $Record.sources[$arm]
        $identity = if ($source.staged) { "staged tree $($source.tree) on $($source.commit)" } else { $source.commit }
        "- $arm · $identity"
    }
    ''
    $unit = if ($Summary.pairs -eq 1) { 'pair' } else { 'pairs' }
    "$($Summary.scope) · $($Summary.pairs) $unit · warm-ups excluded"
    if ($Summary.workload -eq 'IngestFile') {
        "SQLite WAL · synchronous=$([int]$Record.runs[0].cohort[4]) · 4 × 128 and 2 × 8192 UTF-16 units per sample"
    }
    ''
    if ($Summary.workload -eq 'Search') {
        "Processes over budget · A $($Summary.budget_misses.A) · B $($Summary.budget_misses.B)"
        "Complete first-prime pairs · $([int]$Summary.metrics.first_prime_ms.pairs) / $($Summary.pairs). Other timings include every pair."
        ''
    }
    'Negative changes indicate lower values. Wins compare the two process medians within each pair.'
    ''
    '| Metric | Samples A / B | Median A / B | Change % | P95 A / B | Change % | B wins / ties / losses |'
    '| --- | ---: | ---: | ---: | ---: | ---: | ---: |'
    foreach ($name in $Summary.metrics.psbase.Keys) {
        $item = $Summary.metrics[$name]
        $a = $item.baseline
        $b = $item.candidate
        "| $name | $($a.count) / $($b.count) | $(Show-Number $a.median) / $(Show-Number $b.median) | $(Show-Number $item.median_change_percent) | $(Show-Number $a.p95) / $(Show-Number $b.p95) | $(Show-Number $item.p95_change_percent) | $($item.faster_pairs) / $($item.tied_pairs) / $($item.slower_pairs) |"
    }
    ''
    '## Run order'
    ''
    for ($i=0; $i -lt $Record.runs.Count; ++$i) {
        $r = $Record.runs[$i]
        $state = if ($r.budgets_met -is [bool] -and !$r.budgets_met) { ' · over budget' } else { '' }
        "$($i+1). $($r.arm) · $($r.worker)$state"
    }
}

function Read-ComparisonManifest([string]$Manifest, [switch]$Render, [string]$CatalogId, [string]$CatalogMethod) {
    $path = (Resolve-Path -LiteralPath $Manifest).ProviderPath
    $expected = [IO.File]::ReadAllText("$path.sha256").Trim()
    $bytes = [IO.File]::ReadAllBytes($path)
    $stream = [IO.MemoryStream]::new($bytes, $false)
    try { $digest = (Get-FileHash -InputStream $stream -Algorithm SHA256).Hash } finally { $stream.Dispose() }
    if ($expected -notmatch '^[0-9a-f]{64}$' -or $digest -ine $expected) {
        throw 'Manifest checksum mismatch.'
    }
    $text = [Text.UTF8Encoding]::new($false,$true).GetString($bytes)
    Assert-UniqueComparisonJson $text
    $record = ConvertFrom-Json -InputObject $text -AsHashtable -NoEnumerate
    $summary = Get-ComparisonSummary $record
    if ($CatalogId -and (!$record.archive -or !$CatalogId.Equals($record.experiment))) {
        throw 'The archive and method catalog IDs disagree.'
    }
    if ($CatalogMethod -and $record.Contains('method_key') -and !$CatalogMethod.Equals($record.method_key)) {
        throw 'The archive and catalog method keys disagree.'
    }
    if ($Render) {
        $out = Join-Path (Split-Path -Parent $PSScriptRoot) 'out/comparisons/replayed'
        $null = [IO.Directory]::CreateDirectory($out)
        $page = Join-Path $out ("$($summary.workload)-" + $expected.Substring(0,16) + '.html')
        [IO.File]::WriteAllText($page, (ConvertTo-ComparisonHtml $record $summary))
        if ($CatalogId) { return [IO.Path]::GetFileName($page) }
        Write-Host "[replay] $page"
    }
    Format-ComparisonSummary $record $summary
}

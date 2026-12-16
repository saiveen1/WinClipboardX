#requires -Version 7.0

function Get-ComparisonStatistics($Runs, [switch]$RecordedOrder, [switch]$FirstB) {
    function Test-CompletedPrime($Run) {
        if ($Run.Contains('prime_starts') -or $Run.Contains('prime_returns')) {
            $starts = $Run['prime_starts']
            $returns = $Run['prime_returns']
            return ($starts -is [int] -or $starts -is [long]) -and ($returns -is [int] -or $returns -is [long]) -and
                $returns -gt 0 -and $returns -eq $starts
        }
        # Older probes also recorded zero when no prime returned.
        $first = $Run['metrics']['first_prime_ms']
        return $first -is [array] -and $first.Length -eq 1 -and $first[0] -gt 0
    }

    function Get-SortedMedian($Values) {
        $middle = $Values.Count -shr 1
        if ($Values.Count % 2) { return $Values[$middle] }
        $left = $Values[$middle - 1]
        $right = $Values[$middle]
        $sum = $left + $right
        if ([double]::IsInfinity($sum)) { return $left / 2 + $right / 2 }
        return $sum / 2
    }

    function Get-ArmSummary($Pool) {
        $Pool.Sort()
        return [ordered]@{
            count = $Pool.Count
            median = Get-SortedMedian $Pool
            p95 = $Pool[[math]::Ceiling($Pool.Count * 0.95) - 1]
        }
    }

    function Get-PercentChange($Baseline, $Candidate) {
        if ($Baseline -eq 0) { return $null }
        return ($Candidate - $Baseline) / $Baseline * 100
    }

    if ($Runs -isnot [array] -or $Runs.Rank -ne 1 -or !$Runs.Length -or $Runs.Length % 2) {
        throw 'Expected one or more complete comparison pairs.'
    }

    # Keep the first run's key order and match names exactly, even for case-insensitive input dictionaries.
    $result = [Collections.Specialized.OrderedDictionary]::new([StringComparer]::Ordinal)
    $order = if ($FirstB) { 'B','A','A','B' } else { 'A','B','B','A' }
    for ($i = 0; $i -lt $Runs.Length; ++$i) {
        $run = $Runs[$i]
        if ($run -isnot [Collections.IDictionary] -or $run['arm'] -isnot [string] -or
            [array]::IndexOf($order, $run['arm']) -lt 0) {
            throw "Expected arm A or B at run $($i + 1)."
        }
        if ($RecordedOrder) {
            if ($i % 2 -and $run['arm'] -ceq $Runs[$i - 1]['arm']) {
                throw "Expected one A and one B in the pair ending at run $($i + 1)."
            }
        } elseif (!$order[$i % 4].Equals($run['arm'])) {
            throw "Expected alternating AB/BA pairs at run $($i + 1)."
        }
        $metrics = $run['metrics']
        if ($metrics -isnot [Collections.IDictionary] -or !$metrics.psbase.Count) {
            throw "Expected nonempty metrics at run $($i + 1)."
        }
        if ($i -gt 0 -and $metrics.psbase.Count -ne $result.psbase.Count) {
            throw "Metric set differs at run $($i + 1)."
        }
        foreach ($key in $metrics.psbase.Keys) {
            if ($key -isnot [string] -or [string]::IsNullOrWhiteSpace($key)) { throw 'Invalid metric key.' }
            if ($i -eq 0) { $result.Add($key, $null) }
            elseif (!$result.Contains($key)) { throw "Metric set differs at run $($i + 1)." }
        }
    }

    $numericTypes = [byte], [sbyte], [int16], [uint16], [int], [uint32], [long], [uint64],
        [System.Numerics.BigInteger], [single], [double], [decimal]
    foreach ($key in $Runs[0]['metrics'].psbase.Keys) {
        $prime = $key -cin 'first_prime_ms','first_post_prime_ms'
        $pool = @{ A = [Collections.Generic.List[double]]::new(); B = [Collections.Generic.List[double]]::new() }
        $medians = @{}
        $faster = $tied = $slower = 0
        for ($i = 0; $i -lt $Runs.Length; ++$i) {
            $arm = $Runs[$i]['arm']
            $samples = $Runs[$i]['metrics'][$key]
            if ($samples -isnot [array] -or $samples.Rank -ne 1 -or !$samples.Length) {
                throw "Expected a nonempty sample array for '$key' at run $($i + 1)."
            }

            # Sort a private copy so replaying the comparison preserves the original sample order.
            $values = [double[]]::new($samples.Length)
            for ($j = 0; $j -lt $samples.Length; ++$j) {
                $sample = $samples[$j]
                if ($null -eq $sample -or $sample.GetType() -notin $numericTypes -or
                    ![double]::IsFinite([double]$sample) -or $sample -lt 0) {
                    throw "Invalid sample for '$key' at run $($i + 1), sample $($j + 1)."
                }
                $values[$j] = $sample
            }
            # Validate both runs even when one unfinished prime excludes this pair from both timings.
            if ($prime) {
                if ($i % 2 -eq 0) {
                    $includePair = (Test-CompletedPrime $Runs[$i]) -and (Test-CompletedPrime $Runs[$i + 1])
                }
                if (!$includePair) { continue }
            }
            $pool[$arm].AddRange($values)
            [array]::Sort($values)
            $medians[$arm] = Get-SortedMedian $values

            # Compare process medians once per pair, independent of sample counts.
            if ($i % 2) {
                if ($medians.B -lt $medians.A) { ++$faster }
                elseif ($medians.B -gt $medians.A) { ++$slower }
                else { ++$tied }
            }
        }

        $pairs = $faster + $tied + $slower
        if (!$pairs) {
            $result.Remove($key)
            continue
        }
        $baseline = Get-ArmSummary $pool.A
        $candidate = Get-ArmSummary $pool.B
        $result[$key] = [ordered]@{
            baseline = $baseline
            candidate = $candidate
            median_change_percent = Get-PercentChange $baseline.median $candidate.median
            p95_change_percent = Get-PercentChange $baseline.p95 $candidate.p95
            pairs = $pairs
            faster_pairs = $faster
            tied_pairs = $tied
            slower_pairs = $slower
        }
    }
    return $result
}

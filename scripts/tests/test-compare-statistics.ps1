#requires -Version 7.0
$ErrorActionPreference = 'Stop'
. (Join-Path (Split-Path $PSScriptRoot) 'compare-statistics.ps1')

function Assert($Condition, [string]$Message) {
    if (!$Condition) { throw "FAILED: $Message" }
}

function Assert-Rejected($Runs, [string]$Case, [switch]$RecordedOrder) {
    try { $null = Get-ComparisonStatistics -Runs $Runs -RecordedOrder:$RecordedOrder } catch { return }
    throw "Accepted invalid comparison: $Case"
}

# Pooled latency is 1..19 plus one outlier for A and 1..20 plus one outlier for B.
# The first UI pair ties on its median despite different means, P95s and sample counts.
$runs = @(
    @{ arm='A'; metrics=[ordered]@{ ui=[double[]]@(9,3); latency=@(1000,19,18) }; extra='ignored' }
    @{ arm='B'; metrics=[ordered]@{ ui=@(15,1,6); latency=@(2000,20,19) } }
    @{ arm='B'; metrics=[ordered]@{ latency=@(1..18); ui=@(2) } }
    @{ arm='A'; metrics=[ordered]@{ latency=@(1..17); ui=@(10,7) } }
)
$json = ConvertTo-Json -InputObject $runs -Depth 5 -Compress
$output = @(Get-ComparisonStatistics -Runs $runs)
Assert ($output.Count -eq 1 -and $output[0] -is [Collections.Specialized.OrderedDictionary]) 'single ordered result'
$result = $output[0]
Assert (($result.Keys -join ',') -ceq 'ui,latency') 'first-run metric order'
Assert ((ConvertTo-Json -InputObject $runs -Depth 5 -Compress) -ceq $json) 'input samples unchanged'

$time = $result.latency
Assert ($time.baseline.count -eq 20 -and $time.baseline.median -eq 10.5 -and $time.baseline.p95 -eq 19) 'baseline pooling'
Assert ($time.candidate.count -eq 21 -and $time.candidate.median -eq 11 -and $time.candidate.p95 -eq 20) 'candidate pooling'
Assert ([math]::Abs($time.median_change_percent - 100/21) -lt 1e-10 -and
    [math]::Abs($time.p95_change_percent - 100/19) -lt 1e-10) 'unrounded positive changes'
Assert ($time.pairs -eq 2 -and $time.slower_pairs -eq 2 -and $time.faster_pairs -eq 0 -and $time.tied_pairs -eq 0) 'AB and BA losses'

$ui = $result.ui
Assert ($ui.baseline.count -eq 4 -and $ui.baseline.median -eq 8 -and $ui.baseline.p95 -eq 10) 'variable UI counts for A'
Assert ($ui.candidate.count -eq 4 -and $ui.candidate.median -eq 4 -and $ui.candidate.p95 -eq 15) 'variable UI counts for B'
Assert ($ui.median_change_percent -eq -50 -and $ui.p95_change_percent -eq 50) 'independent change directions'
Assert ($ui.pairs -eq 2 -and $ui.faster_pairs -eq 1 -and $ui.tied_pairs -eq 1 -and $ui.slower_pairs -eq 0) 'tie then BA win'

$replay = Get-ComparisonStatistics -Runs (ConvertFrom-Json -InputObject $json -AsHashtable)
foreach ($key in $result.Keys) {
    Assert ((ConvertTo-Json -InputObject $replay[$key] -Depth 4 -Compress) -ceq
        (ConvertTo-Json -InputObject $result[$key] -Depth 4 -Compress)) "JSON replay of $key"
}

# A third pair restarts the order. Averaging two maximum values must still produce the same finite value.
$large = [double[]]@([double]::MaxValue, [double]::MaxValue)
$third = $runs + @(
    @{ arm='A'; metrics=[ordered]@{ latency=$large; ui=@(2) } }
    @{ arm='B'; metrics=[ordered]@{ latency=@([double]::MaxValue); ui=@(1) } }
)
$extended = Get-ComparisonStatistics -Runs $third
Assert ($extended.latency.pairs -eq 3 -and $extended.latency.tied_pairs -eq 1 -and
    $extended.latency.slower_pairs -eq 2) 'AB/BA/AB with a finite midpoint for large samples'
Assert ($extended.ui.faster_pairs -eq 2 -and $extended.ui.tied_pairs -eq 1) 'third pair restarts with AB'

$zero = Get-ComparisonStatistics -Runs @(
    @{ arm='A'; metrics=[ordered]@{ all_zero=@(0); mostly_zero=@(0,0,0.5) } }
    @{ arm='B'; metrics=[ordered]@{ all_zero=@(1); mostly_zero=@(0,0,0.25) } }
)
$decoded = ConvertFrom-Json -InputObject (ConvertTo-Json -InputObject $zero -Depth 5) -AsHashtable
Assert ($decoded.all_zero.pairs -eq 1 -and $decoded.all_zero.slower_pairs -eq 1) 'single AB pair'
Assert ($decoded.all_zero.Contains('median_change_percent') -and $null -eq $decoded.all_zero.median_change_percent -and
    $decoded.all_zero.Contains('p95_change_percent') -and $null -eq $decoded.all_zero.p95_change_percent) 'zero denominators serialize as null'
Assert ($null -eq $decoded.mostly_zero.median_change_percent -and $decoded.mostly_zero.p95_change_percent -eq -50 -and
    $decoded.mostly_zero.tied_pairs -eq 1) 'zero median with nonzero P95'

$a = @{ arm='A'; metrics=[ordered]@{ x=@(1) } }
$b = @{ arm='B'; metrics=[ordered]@{ x=@(2) } }
Assert-Rejected $null 'missing series'
Assert-Rejected @() 'empty series'
Assert-Rejected @($a) 'one run'
Assert-Rejected @($a,$b,$b) 'incomplete final pair'
Assert-Rejected @($b,$a) 'BA first'
Assert-Rejected @($a,$a) 'same arm'
Assert-Rejected @($a,$b,$a,$b) 'AB repeated'
Assert-Rejected @($a,$b,$b,$a,$b,$a) 'BA repeated'
Assert-Rejected @($a,@{ arm='b'; metrics=$b.metrics }) 'lowercase arm'
Assert-Rejected @($a,@{ arm=@('B'); metrics=$b.metrics }) 'array arm'
Assert-Rejected @($a,$null) 'missing run'
Assert-Rejected @($a,@{ arm='B' }) 'missing metrics'
Assert-Rejected @(@{ arm='A'; metrics=@{} },@{ arm='B'; metrics=@{} }) 'empty metrics'
Assert-Rejected @($a,@{ arm='B'; metrics=@{ x=@(1); y=@(2) } }) 'extra key'
Assert-Rejected @($a,@{ arm='B'; metrics=@{ y=@(2) } }) 'different key'
Assert-Rejected @($a,@{ arm='B'; metrics=@{ X=@(2) } }) 'key case mismatch'
Assert-Rejected @($runs[0],$runs[1],$runs[2],@{ arm='A'; metrics=@{ ui=@(1) } }) 'missing key in later pair'
Assert-Rejected @($a,@{ arm='B'; metrics=@{ x=1 } }) 'scalar sample'
Assert-Rejected @($a,@{ arm='B'; metrics=@{ x=@() } }) 'empty sample array'
foreach ($invalid in $null, $true, '2', -0.1, [double]::NaN, [double]::PositiveInfinity, [double]::NegativeInfinity, @(2)) {
    Assert-Rejected @($a,@{ arm='B'; metrics=@{ x=@(1,$invalid) } }) "invalid sample <$invalid>"
}

# Six rounds projected onto two arms in BA/BA/AB/BA/AB/AB order.
$recorded = $runs[2,0, 2,0, 3,1, 1,3, 0,2, 3,1]
$before = ConvertTo-Json -InputObject $recorded -Depth 5 -Compress
Assert-Rejected $recorded 'recorded order without opt-in'
$archive = Get-ComparisonStatistics -Runs $recorded -RecordedOrder
Assert ((ConvertTo-Json -InputObject $recorded -Depth 5 -Compress) -ceq $before) 'preserve recorded evidence'
Assert (($archive.Keys -join ',') -ceq 'latency,ui') 'retain first recorded B metric order'
Assert ($archive.latency.pairs -eq 6 -and $archive.latency.faster_pairs -eq 3 -and
    $archive.latency.slower_pairs -eq 3 -and $archive.latency.tied_pairs -eq 0) 'compare adjacent recorded runs'
Assert ($archive.ui.baseline.median -eq 8 -and $archive.ui.candidate.median -eq 4 -and
    $archive.ui.faster_pairs -eq 6) 'keep A as baseline and B as candidate in both directions'
Assert-Rejected @($a,$a,$b,$b) 'recorded AA followed by BB' -RecordedOrder
Assert-Rejected @($b,$a,$b,$b) 'recorded duplicate B in later pair' -RecordedOrder
Assert-Rejected @($b,$a,$a) 'recorded incomplete pair' -RecordedOrder
Assert-Rejected @(@{ metrics=$b.metrics },$a) 'recorded missing arm' -RecordedOrder
Assert-Rejected @($b,@{ arm='C'; metrics=$a.metrics }) 'recorded unknown arm' -RecordedOrder
Assert-Rejected @(@{ arm='b'; metrics=$b.metrics },$a) 'recorded lowercase arm' -RecordedOrder
Assert-Rejected @($a,@{ arm=@('B'); metrics=$b.metrics }) 'recorded array arm' -RecordedOrder

# The first AB pair lost the candidate prime. Only the BA pair has complete timings.
$priming = @(
    @{ arm='A'; prime_starts=1; prime_returns=1; metrics=[ordered]@{ first_post_prime_ms=@(99); paint=@(10); first_prime_ms=@(50) } }
    @{ arm='B'; prime_starts=1; prime_returns=0; metrics=[ordered]@{ first_post_prime_ms=@(0); paint=@(20); first_prime_ms=@(0) } }
    @{ arm='B'; prime_starts=2; prime_returns=2; metrics=[ordered]@{ first_post_prime_ms=@(6); paint=@(11); first_prime_ms=@(3) } }
    @{ arm='A'; prime_starts=1; prime_returns=1; metrics=[ordered]@{ first_post_prime_ms=@(4); paint=@(11); first_prime_ms=@(5) } }
)
$summary = Get-ComparisonStatistics -Runs $priming
Assert ($summary.paint.pairs -eq 2 -and $summary.paint.slower_pairs -eq 1 -and $summary.paint.tied_pairs -eq 1 -and
    $summary.paint.candidate.p95 -eq 20) 'retain adverse primary samples after a cancelled prime'
foreach ($key in 'first_prime_ms','first_post_prime_ms') {
    $item = $summary[$key]
    Assert ($item.pairs -eq 1 -and $item.baseline.count -eq 1 -and $item.candidate.count -eq 1) "paired exclusion for $key"
}
Assert ($summary.first_prime_ms.baseline.median -eq 5 -and $summary.first_prime_ms.candidate.median -eq 3 -and
    $summary.first_prime_ms.faster_pairs -eq 1 -and $summary.first_post_prime_ms.slower_pairs -eq 1 -and
    $summary.first_post_prime_ms.baseline.p95 -eq 4) 'only complete BA timings contribute'

$priming[3].prime_starts = 2
$missing = Get-ComparisonStatistics -Runs $priming
Assert (($missing.Keys -join ',') -ceq 'paint' -and $missing.paint.pairs -eq 2) 'cancelled and partial pairs omit both timings'
$priming[1].metrics.first_post_prime_ms[0] = -1
Assert-Rejected $priming 'negative post-count sample despite cancellation'
$priming[1].metrics.first_post_prime_ms[0] = 0
$priming[2].metrics.first_prime_ms[0] = -1
Assert-Rejected $priming 'negative count sample despite incomplete peer'

$pair = $priming[0,1]
$pair[1].prime_starts = 0
Assert (((Get-ComparisonStatistics -Runs $pair).Keys -join ',') -ceq 'paint') 'no prime started'
$pair[1].prime_starts = $pair[1].prime_returns = 1
$complete = Get-ComparisonStatistics -Runs $pair
Assert ($complete.first_prime_ms.candidate.median -eq 0 -and $complete.first_post_prime_ms.pairs -eq 1) 'confirmed zero is measured'

foreach ($run in $pair) {
    $run.Remove('prime_starts')
    $run.Remove('prime_returns')
}
$pair[1].metrics.first_post_prime_ms[0] = 2
Assert (((Get-ComparisonStatistics -Runs $pair).Keys -join ',') -ceq 'paint') 'historical zero count excludes both timings'
$pair[1].metrics.first_prime_ms[0] = 8
$pair[1].metrics.first_post_prime_ms[0] = 0
$historical = Get-ComparisonStatistics -Runs $pair[1,0] -RecordedOrder
Assert ($historical.first_prime_ms.pairs -eq 1 -and $historical.first_post_prime_ms.candidate.median -eq 0) 'historical positive count'
$pair[1].prime_returns = 1
Assert (((Get-ComparisonStatistics -Runs $pair[1,0] -FirstB).Keys -join ',') -ceq 'paint') 'one counter is not historical'

'[comparison statistics] PASS'

#requires -Version 7.0
# Inert worker evidence only. The file with an .exe suffix is hashed and never run.
$ErrorActionPreference = 'Stop'
. (Join-Path (Split-Path -Parent $PSScriptRoot) 'compare-receipt.ps1')

function Write-IngestRequest([string]$Filter = 'performance replay isolated ingest') {
    @{check='Regression'; skipBuild=$false; enforceBudgets=$false; filter=$Filter; sourceFile=''} |
        ConvertTo-Json -Compress | Set-Content -LiteralPath $requestFile
}

function Write-IngestLog([int]$WorkerPid = 4242, [switch]$Duplicate, [string[]]$Summaries = $doctest, [switch]$File, [switch]$Pack) {
    $marker = if ($File) { '[ingest-file-samples] ' } elseif ($Pack) { '[pack-samples] ' } else { '[ingest-samples] ' }
    $line = $marker + (ConvertTo-Json -InputObject $samples -Compress)
    @(
        "[worker] started pid=$WorkerPid"
        if ($File) { '[ingest-file-profile] wal 2 4 2' }
        $line
        if ($Duplicate) { $line }
        $Summaries
        '[fixtures] PASS; executed=1; passed=1; failed=0'
    ) | Set-Content -LiteralPath $log
}

function Assert-ReceiptRejected([string]$Fault) {
    $emitted = $false
    try {
        Read-ComparisonReceipt @options *>&1 | ForEach-Object { $emitted = $true }
    } catch {
        if ($emitted) { throw "Partial output before rejection of $Fault." }
        return
    }
    throw "Accepted invalid Ingest evidence for $Fault."
}

$base = if ($env:PI_SCRATCH_DIR) { $env:PI_SCRATCH_DIR } else { [IO.Path]::GetTempPath() }
$root = (New-Item -ItemType Directory -Path (Join-Path $base ('wcx-receipt-' + [guid]::NewGuid()))).FullName
try {
    $worker = [guid]::NewGuid().ToString()
    $run = Join-Path $root "out/checks/$worker"
    $build = Join-Path $root 'out/build/local/debug'
    $null = [IO.Directory]::CreateDirectory($run)
    $null = [IO.Directory]::CreateDirectory($build)
    $binary = Join-Path $build 'winclipboardx_tests.exe'
    [IO.File]::WriteAllText($binary, 'inert test file')
    $digest = (Get-FileHash -LiteralPath $binary -Algorithm SHA256).Hash.ToLowerInvariant()
    $options = @{Root=$root; Workload='Ingest'; Arm='B'; WorkerId=$worker; ExpectedSha256=$digest}

    $requestFile = Join-Path $run 'request.json'
    $log = Join-Path $run 'run.log'
    $exitFile = Join-Path $run 'exit-4242.txt'
    $doctest = '[doctest] test cases: 1 | 1 passed | 0 failed | 120 skipped'
    $cohort = 128,8192,262144,2097152
    $samples = [ordered]@{}
    foreach ($size in $cohort) {
        foreach ($operation in 'insert','repeat') {
            $samples["${operation}_${size}_ms"] = @(0, 1.25, 2, 4, 3, 5, $samples.Count)
        }
    }
    $samples.peak_working_set_bytes = @(8192)
    $samples.peak_commit_bytes = @(16384)
    Write-IngestRequest
    Write-IngestLog
    [IO.File]::WriteAllText($exitFile, '0')

    $output = @(Read-ComparisonReceipt @options *>&1)
    if ($output.Count -ne 1 -or $output[0] -isnot [Collections.IDictionary]) {
        throw 'Expected exactly one Ingest receipt dictionary.'
    }
    $record = $output[0]
    if ((($record.Keys | Sort-Object) -join ',') -cne 'arm,binary_sha256,budgets_met,cohort,log_sha256,metrics,report,worker' -or
        $record.log_sha256 -ne (Get-FileHash -LiteralPath $log -Algorithm SHA256).Hash -or
        $record.arm -cne 'B' -or $record.worker -cne $worker -or $record.binary_sha256 -ne $digest -or
        $null -ne $record.report -or $null -ne $record.budgets_met -or ($record.cohort -join ',') -cne ($cohort -join ',') -or
        $record.metrics.Count -ne $samples.Count) {
        throw 'Incorrect Ingest receipt fields, identity, cohort or metric count.'
    }
    foreach ($key in $samples.Keys) {
        if (($record.metrics[$key] -join ',') -cne ($samples[$key] -join ',')) {
            throw 'Ingest samples changed during receipt parsing.'
        }
    }

    [IO.File]::Delete($exitFile)
    Assert-ReceiptRejected 'missing exit receipt'
    [IO.File]::WriteAllText($exitFile, '1')
    Assert-ReceiptRejected 'failed worker'
    [IO.File]::WriteAllText($exitFile, '0')
    Write-IngestLog -WorkerPid 4243
    Assert-ReceiptRejected 'mismatched worker PID'
    Write-IngestLog -Duplicate
    Assert-ReceiptRejected 'duplicate sample line'
    Write-IngestLog -Summaries @()
    Assert-ReceiptRejected 'missing doctest summary'
    Write-IngestLog -Summaries @($doctest, $doctest)
    Assert-ReceiptRejected 'duplicate doctest summary'
    Write-IngestLog -Summaries '[doctest] test cases: 2 | 2 passed | 0 failed | 119 skipped'
    Assert-ReceiptRejected 'doctest count inconsistent with fixture PASS'
    foreach ($bad in -1,'1.25') {
        $samples.insert_128_ms[1] = $bad
        Write-IngestLog
        Assert-ReceiptRejected 'negative or quoted duration'
    }
    $samples.insert_128_ms[1] = 1.25
    $original = $samples.repeat_2097152_ms
    $samples.repeat_2097152_ms = $original[0..5]
    Write-IngestLog
    Assert-ReceiptRejected 'incomplete sample group'
    $samples.repeat_2097152_ms = $original
    $samples.peak_commit_bytes = @(0)
    Write-IngestLog
    Assert-ReceiptRejected 'empty ingest peak'
    $samples.peak_commit_bytes = @(16384)
    Write-IngestLog

    Write-IngestRequest -Filter 'unrelated regression'
    Assert-ReceiptRejected 'wrong regression filter'
    $options.Workload = 'IngestFile'
    Write-IngestRequest
    Assert-ReceiptRejected 'memory request for a file test'
    Write-IngestRequest -Filter 'performance replay isolated file ingest'
    Assert-ReceiptRejected 'memory results for a file test'
    Write-IngestLog -File
    Assert-ReceiptRejected 'unexpected file groups'
    foreach ($size in 262144,2097152) {
        $samples.Remove("insert_$($size)_ms")
        $samples.Remove("repeat_$($size)_ms")
    }
    $samples.Remove('peak_working_set_bytes')
    $samples.Remove('peak_commit_bytes')
    Write-IngestLog -File
    Assert-ReceiptRejected 'missing file thread cycles'
    foreach ($size in 128,8192) {
        $samples["insert_$($size)_mcycles"] = @(1..7)
        $samples["repeat_$($size)_mcycles"] = @(1..7)
    }
    Write-IngestLog -File
    $disk = Read-ComparisonReceipt @options
    if ($disk.metrics.Count -ne 8 -or ($disk.cohort -join ',') -cne '128,8192,4,2,2') { throw 'Unexpected file receipt.' }
    [IO.File]::WriteAllText($log,[IO.File]::ReadAllText($log).Replace('wal 2 4 2','wal 2 64 8'))
    Assert-ReceiptRejected 'wrong file batch sizes'
    Write-IngestLog -File
    Add-Content -LiteralPath $log -Value '[ingest-samples] {}'
    Assert-ReceiptRejected 'mixed memory and file evidence'
    Write-IngestLog -File
    $options.Workload = 'Pack'
    Write-IngestRequest -Filter 'performance replay isolated pack'
    Assert-ReceiptRejected 'file results presented as packing'
    $samples = @{units=8388608; bytes=9000000; frame=20000; pack_ms=@(1..7); pack_mcycles=@(2..8)
                 peak_working_set_bytes=@(8192); peak_commit_bytes=@(16384)}
    Write-IngestLog -Pack
    $packed = Read-ComparisonReceipt @options
    if ($packed.metrics.Count -ne 4 -or ($packed.cohort -join ',') -cne '8388608,9000000,20000') {
        throw 'Unexpected packing receipt.'
    }
    $samples.frame = '20000'
    Write-IngestLog -Pack
    Assert-ReceiptRejected 'quoted packing size'
    $samples.frame = 20000
    Write-IngestLog -Pack
    [IO.File]::WriteAllText($binary, 'changed inert test file')
    Assert-ReceiptRejected 'binary digest mismatch'
} finally {
    if ((Resolve-Path -LiteralPath $root).ProviderPath -ne $root) { throw 'Unexpected receipt test root.' }
    Remove-Item -LiteralPath $root -Recurse -Force
}
'[comparison receipt] PASS'

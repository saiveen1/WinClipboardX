#requires -Version 7.0

# Dot-source this file; each run directory is owned by one build.
function Write-BuildProfile {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory)][string]$Directory,
        [Parameter(Mandatory)][string]$Preset,
        [Parameter(Mandatory)][string]$Target,
        [Parameter(Mandatory)][datetime]$StartedUtc,
        [Parameter(Mandatory)][double]$ElapsedMs,
        [Parameter(Mandatory)][double]$SetupMs,
        [Parameter(Mandatory)][double]$SetupHostCpuMs,
        [Parameter(Mandatory)][long]$SetupHostWorkingSetBytes,
        [Parameter(Mandatory)][ValidateSet('ok', 'failed')][string]$Status
    )

    function Get-ProfileNumber($event, [string]$name, [bool]$integer, [bool]$signed) {
        if (-not $event.Contains($name) -or $null -eq $event[$name]) { throw "Missing metric: $name" }
        $value = $event[$name]
        $type = [Type]::GetTypeCode($value.GetType())
        if ($type -notin @([TypeCode]::Int32, [TypeCode]::Int64, [TypeCode]::UInt32, [TypeCode]::UInt64,
                [TypeCode]::Single, [TypeCode]::Double, [TypeCode]::Decimal) -and
                $value -isnot [System.Numerics.BigInteger]) { throw "Invalid metric: $name" }
        if (-not [double]::IsFinite([double]$value)) { throw "Invalid metric: $name" }
        if ($integer) {
            try { $number = [decimal]$value } catch { throw "Invalid counter: $name" }
            $minimum = if ($signed) { [decimal][int]::MinValue } else { [decimal]0 }
            $maximum = if ($signed) { [decimal][uint32]::MaxValue } else { [decimal][uint64]::MaxValue }
            if ($number -lt $minimum -or $number -gt $maximum -or [decimal]::Truncate($number) -ne $number) {
                throw "Invalid counter: $name"
            }
            return $number
        }
        $number = [double]$value
        if ($number -lt 0) { throw "Invalid metric: $name" }
        return $number
    }

    if (-not [IO.Path]::IsPathFullyQualified($Directory) -or -not [IO.Directory]::Exists($Directory)) {
        throw 'Build profile directory must be an existing absolute directory.'
    }
    if (-not [double]::IsFinite($ElapsedMs) -or $ElapsedMs -lt 0 -or
        -not [double]::IsFinite($SetupMs) -or $SetupMs -lt 0 -or ![double]::IsFinite($SetupHostCpuMs) -or
        $SetupHostCpuMs -lt 0 -or $SetupHostWorkingSetBytes -lt 0) { throw 'Invalid build profile setup or wall time.' }
    $Directory = [IO.Path]::GetFullPath($Directory)
    $Status = $Status.ToLowerInvariant()
    $files = @([IO.Directory]::GetFiles($Directory, 'edge-*.json') | Sort-Object)
    $raw = [Collections.Generic.List[object]]::new()
    $commands = [Collections.Generic.List[object]]::new()
    $groups = [ordered]@{ build = @(); compile = @(); pch = @(); link = @() }

    foreach ($file in $files) {
        $text = [IO.File]::ReadAllText($file)
        try { $event = ConvertFrom-Json -InputObject $text -AsHashtable -NoEnumerate -ErrorAction Stop }
        catch { throw 'Invalid build profile event JSON.' }
        if ($event -isnot [System.Collections.IDictionary] -or $event.stage -isnot [string] -or
            [string]::IsNullOrWhiteSpace($event.stage)) { throw 'Invalid build profile event stage.' }
        $originalStage = $event.stage
        $stage = $originalStage.ToLowerInvariant()
        $output = ''
        if ($null -ne $event.output) {
            if ($event.output -isnot [string]) { throw 'Invalid build profile event output.' }
            $output = $event.output
        }
        if ($stage -eq 'compile' -and $output -match '(?i)\.(gch|pch)$') { $stage = 'pch' }
        $start = Get-ProfileNumber $event 'startMs' $false $false
        $end = Get-ProfileNumber $event 'endMs' $false $false
        if ($end -lt $start) { throw 'Invalid build profile event interval.' }
        $cpu = Get-ProfileNumber $event 'cpuMs' $false $false
        $peak = Get-ProfileNumber $event 'peakCommitBytes' $true $false
        $read = Get-ProfileNumber $event 'readBytes' $true $false
        $write = Get-ProfileNumber $event 'writeBytes' $true $false
        $exitCode = Get-ProfileNumber $event 'exitCode' $true $true
        $command = [pscustomobject][ordered]@{
            stage = $originalStage; category = $stage; output = $output
            startMs = $start; endMs = $end; elapsedMs = $end - $start; cpuMs = $cpu
            peakCommitBytes = $peak; readBytes = $read; writeBytes = $write
            exitCode = $exitCode; status = $(if ($exitCode -eq 0) { 'ok' } else { 'failed' })
        }
        if (-not $groups.Contains($stage)) { $groups[$stage] = @() }
        $groups[$stage] += $command
        $commands.Add($command)
        $raw.Add([pscustomobject]@{ path = $file; text = $text })
    }

    if ($Status -eq 'ok' -and ($groups.build.Count -eq 0 -or @($commands | Where-Object exitCode -ne 0).Count -gt 0)) {
        throw 'Successful build profile is missing a build event or contains a failed command.'
    }
    $stages = [ordered]@{}
    foreach ($name in $groups.Keys) {
        $items = @($groups[$name] | Sort-Object startMs, endMs)
        $active = 0.0; $cpu = 0.0; $read = [decimal]0; $write = [decimal]0; $peak = [decimal]0
        $begin = $null; $end = $null; $failed = $false
        foreach ($item in $items) {
            if ($null -eq $begin) { $begin = $item.startMs; $end = $item.endMs }
            elseif ($item.startMs -gt $end) { $active += $end - $begin; $begin = $item.startMs; $end = $item.endMs }
            elseif ($item.endMs -gt $end) { $end = $item.endMs }
            $cpu += $item.cpuMs; $read += $item.readBytes; $write += $item.writeBytes
            if ($item.peakCommitBytes -gt $peak) { $peak = $item.peakCommitBytes }
            if ($item.exitCode -ne 0) { $failed = $true }
        }
        if ($null -ne $begin) { $active += $end - $begin }
        if (-not [double]::IsFinite($cpu) -or -not [double]::IsFinite($active)) { throw 'Invalid build profile aggregate.' }
        $stageStatus = if ($items.Count -eq 0) { 'not-recorded' } elseif ($failed) { 'failed' } else { 'ok' }
        $stages[$name] = [ordered]@{
            status = $stageStatus; inclusive = ($name -eq 'build'); count = $items.Count
            activeWallMs = $active; cpuMs = $cpu; readBytes = $read; writeBytes = $write
            maxCommandPeakCommitBytes = $peak
        }
    }
    $report = [ordered]@{
        schemaVersion = 1; preset = $Preset; target = $Target; status = $Status
        startedUtc = $StartedUtc.ToUniversalTime().ToString('o'); elapsedMs = $ElapsedMs; setupMs = $SetupMs
        setupHostCpuMs = $SetupHostCpuMs; setupHostWorkingSetBytesAtEnd = $SetupHostWorkingSetBytes
        stages = $stages; commands = @($commands.ToArray())
    }
    $json = ConvertTo-Json -InputObject $report -Depth 10
    $destination = Join-Path $Directory 'build.json'
    $temporary = Join-Path $Directory ('.build-' + [guid]::NewGuid().ToString('N') + '.tmp')
    try {
        $stream = [IO.File]::Open($temporary, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write, [IO.FileShare]::None)
        $writer = [IO.StreamWriter]::new($stream, [Text.UTF8Encoding]::new($false))
        try { $writer.Write($json); $writer.Flush(); $stream.Flush($true) } finally { $writer.Dispose() }
        # Move without overwrite; readers see either no report or the complete report.
        [IO.File]::Move($temporary, $destination)
    } finally {
        if ([IO.File]::Exists($temporary)) { [IO.File]::Delete($temporary) }
    }
    foreach ($entry in $raw) {
        # Do not delete a record that changed after it was read.
        if ([IO.File]::Exists($entry.path) -and [string]::Equals([IO.File]::ReadAllText($entry.path), $entry.text, [StringComparison]::Ordinal)) {
            [IO.File]::Delete($entry.path)
        }
    }
    Write-Host ('[build profile] {0}/{1}: {2}; elapsedMs={3:0.##} setupMs={4:0.##}' -f $Preset, $Target, $Status, $ElapsedMs, $SetupMs)
    foreach ($name in $stages.Keys) {
        $s = $stages[$name]
        $label = if ($s.inclusive) { "$name (inclusive)" } else { $name }
        Write-Host (('[build profile] {0}: status={1} count={2} activeWallMs={3:0.##} cpuMs={4:0.##} readBytes={5} writeBytes={6} maxCommandPeakCommitBytes={7}' -f
            $label, $s.status, $s.count, $s.activeWallMs, $s.cpuMs, $s.readBytes, $s.writeBytes, $s.maxCommandPeakCommitBytes))
    }
    Write-Host "[build profile] report: $destination"
}

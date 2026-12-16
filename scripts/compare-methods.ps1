#requires -Version 7.0
# The tracked catalog contains method decisions only. No access to local notes,
# worker directories, clipboard data or executable candidates is required.
function Test-ComparisonMethod([string]$Name) {
    $Name -cmatch '\A(search|preview|storage|capture|index|ui|build|hash|validation)\.[a-z][a-z0-9]*(-[a-z0-9]+)*\z'
}

function Get-ComparisonMethods([string]$Directory) {
    if (!$Directory) { $Directory = Join-Path (Split-Path $PSScriptRoot) 'benchmarks/methods' }
    $seen = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    $files = @(Get-ChildItem -LiteralPath $Directory -File -Filter '*.jsonl')
    if (!$files.Count) { throw 'Missing method catalog.' }
    $rows = foreach ($file in $files) {
        $lineNo = 0
        foreach ($line in [IO.File]::ReadLines($file.FullName, [Text.UTF8Encoding]::new($false,$true))) {
            ++$lineNo
            $location = "$($file.Name) line $lineNo"
            $item = ConvertFrom-Json -InputObject $line -AsHashtable -NoEnumerate
            if ($item -isnot [Collections.IDictionary] -or $item.psbase.Count -ne 9) { throw "Invalid method in $location." }
            foreach ($key in 'id','method','outcome','idea','zh','reason','retry','reasonZh','retryZh') {
                if ($item[$key] -isnot [string] -or [string]::IsNullOrWhiteSpace($item[$key]) -or
                    $item[$key] -match '[\x00-\x1F]') { throw "Invalid $key in $location." }
            }
            if ($item.id -cnotmatch '\AP(?:0[1-9]|[1-9][0-9]*)[a-zA-Z]?\z' -or !$seen.Add($item.id) -or
                !(Test-ComparisonMethod $item.method) -or $item.outcome -cnotin 'kept','mixed','rejected','inconclusive','measurement') {
                throw "Invalid or duplicate method entry in $location."
            }
            $item
        }
        if (!$lineNo) { throw 'Empty method file.' }
    }
    $rows | Sort-Object { [int]($_.id -replace '\D') } -Stable
}

function Find-ComparisonMethods($Rows, [string]$Query) {
    $tokens = $Query.Trim() -split '\s+'
    $outcomes = @{kept='采用'; mixed='有取舍'; rejected='撤回'; inconclusive='证据不足'; measurement='测量或验证'}
    foreach ($item in $Rows) {
        $found = $true
        $text = ($item.psbase.Values -join ' ') + ' ' + $outcomes[$item.outcome]
        foreach ($token in $tokens) {
            if ($token -match '^p[0-9]+[a-z]?$') {
                if ($item.id -ine $token) { $found = $false; break }
            } elseif ($text.IndexOf($token, [StringComparison]::OrdinalIgnoreCase) -lt 0) {
                $found = $false
                break
            }
        }
        if ($found) { $item }
    }
}

function Format-ComparisonMethod($Item) {
    $outcomes = @{kept='采用'; mixed='有取舍'; rejected='撤回'; inconclusive='证据不足'; measurement='测量或验证'}
    "[$($Item.id) · $($outcomes[$Item.outcome]) / $($Item.outcome)] $($Item.method)"
    "  $($Item.zh) · $($Item.idea)"
    "  $($Item.reasonZh) · $($Item.reason)"
    "  重试条件或需保留的约束 · $($Item.retryZh)"
    "  Revisit · $($Item.retry)"
}

function Show-ComparisonMethods([string]$Query) {
    $rows = @(Get-ComparisonMethods)
    $root = Split-Path $PSScriptRoot
    $archives = Join-Path $root 'benchmarks/replays'
    if ([string]::IsNullOrWhiteSpace($Query)) {
        "$($rows.Count) entries · $(@($rows.method | Sort-Object -Unique).Count) method keys"
        $rows | Group-Object outcome | Sort-Object Name | ForEach-Object { "  $($_.Name) · $($_.Count)" }
        'Use Methods -Query "term" to search by ID, method, outcome or words in either language.'
        . (Join-Path $PSScriptRoot 'compare-report.ps1')
        . (Join-Path $PSScriptRoot 'compare-methods-html.ps1')
        $pages = @{}
        foreach ($archive in Get-ChildItem -LiteralPath $archives -Filter '*.json' -File) {
            $id = $archive.BaseName
            if ($rows.id -cnotcontains $id) { throw "Missing method for archive $id." }
            $pages[$id] = Read-ComparisonManifest $archive.FullName -Render -CatalogId $id
        }
        $out = Join-Path $root 'out/comparisons'
        $null = [IO.Directory]::CreateDirectory($out)
        $page = Join-Path $out 'methods.html'
        [IO.File]::WriteAllText($page, (ConvertTo-MethodCatalogHtml $rows $pages))
        "[methods] $($pages.Count) replayable comparisons · $page"
        return
    }
    $matchesFound = @(Find-ComparisonMethods $rows $Query)
    "$($matchesFound.Count) matches · $($rows.Count) catalog entries"
    foreach ($entry in $matchesFound) {
        Format-ComparisonMethod $entry
        if ([IO.File]::Exists((Join-Path $archives "$($entry.id).json"))) {
            "  pwsh -NoProfile -File ./scripts/run-check.ps1 Replay -Manifest ./benchmarks/replays/$($entry.id).json"
        }
    }
    if (!$matchesFound.Count) { 'Try a broader term. A missing match does not prove the method is new.' }
}

function Show-PreviousMethod([string]$Method) {
    if (!(Test-ComparisonMethod $Method)) { throw 'Use an area and lowercase method key, for example index.owned-terminator.' }
    $prior = @(Get-ComparisonMethods | Where-Object method -CEQ $Method)
    Write-Host "[compare] $Method · $($prior.Count) earlier entries"
    foreach ($entry in $prior) { Format-ComparisonMethod $entry | Write-Host }
}

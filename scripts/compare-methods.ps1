#requires -Version 7.0
. (Join-Path $PSScriptRoot 'compare-json.ps1')
# The tracked catalog contains method decisions only. No access to local notes,
# worker directories, clipboard data or executable candidates is required.
function Get-ComparisonMethods([string]$Directory) {
    if (!$Directory) { $Directory = Join-Path (Split-Path $PSScriptRoot) 'benchmarks/methods' }
    $seen = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    $files = @(Get-ChildItem -LiteralPath $Directory -File -Filter '*.jsonl')
    if (!$files.Count) { throw 'Missing method catalog.' }
    $rows = foreach ($file in $files) {
        $lineNo = 0
        # Rejecting an entry must leave no open reader behind.
        foreach ($line in [IO.File]::ReadAllLines($file.FullName, [Text.UTF8Encoding]::new($false,$true))) {
            ++$lineNo
            $location = "$($file.Name) line $lineNo"
            Assert-UniqueComparisonJson $line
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

function Get-MethodReplayFiles([string]$Root) {
    # Shared reference cases are available on a fresh clone. Routine comparisons
    # stay in their original ignored output directory alongside their receipts.
    $files = @{}
    $shared = Join-Path $Root 'benchmarks/replays'
    if ([IO.Directory]::Exists($shared)) {
        foreach ($item in Get-ChildItem -LiteralPath $shared -Filter '*.json' -File) {
            $files[$item.BaseName] = $item.FullName
        }
    }
    $local = Join-Path $Root 'out/comparisons'
    $ambiguous = @{}
    if ([IO.Directory]::Exists($local)) {
        foreach ($dir in Get-ChildItem -LiteralPath $local -Directory) {
            if ($dir.Name -cnotmatch '\A[0-9a-f]{32}\z' -or $dir.LinkType) { continue }
            foreach ($item in Get-ChildItem -LiteralPath $dir.FullName -Filter 'P*.json' -File) {
                $id = $item.BaseName
                if ($id -cnotmatch '\AP[1-9][0-9]*\z' -or $ambiguous[$id] -or $item.LinkType -or
                    ![IO.File]::Exists($item.FullName + '.sha256')) { continue }
                if ($files.Contains($id)) {
                    if ([IO.Path]::GetDirectoryName($files[$id]) -eq $shared) { continue }
                    # A repeated ID must never silently replace an earlier decision.
                    $files.Remove($id)
                    $ambiguous[$id] = $true
                    Write-Warning "Multiple local runs use $id. Replay the intended manifest directly."
                    continue
                }
                $files[$id] = $item.FullName
            }
        }
    }
    $files
}

function Show-ComparisonMethods([string]$Query) {
    $rows = @(Get-ComparisonMethods)
    $root = Split-Path $PSScriptRoot
    $archives = Get-MethodReplayFiles $root
    . (Join-Path $PSScriptRoot 'compare-report.ps1')
    if ([string]::IsNullOrWhiteSpace($Query)) {
        "$($rows.Count) entries · $(@($rows.method | Sort-Object -Unique).Count) method keys"
        $rows | Group-Object outcome | Sort-Object Name | ForEach-Object { "  $($_.Name) · $($_.Count)" }
        'Use Methods -Query "term" to search by ID, method, outcome or words in either language.'
        . (Join-Path $PSScriptRoot 'compare-methods-html.ps1')
        $pages = @{}
        foreach ($entry in $rows) {
            $id = $entry.id
            if (!$archives.Contains($id)) { continue }
            try { $pages[$id] = Read-ComparisonManifest $archives[$id] -Render -CatalogId $id -CatalogMethod $entry.method }
            catch {
                if ($archives[$id] -eq (Join-Path $root "benchmarks/replays/$id.json")) { throw }
                Write-Warning "Local replay for $id failed validation and was omitted."
            }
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
        if ($archives.Contains($entry.id)) {
            try { $null = Read-ComparisonManifest $archives[$entry.id] -CatalogId $entry.id -CatalogMethod $entry.method }
            catch { Write-Warning "Replay for $($entry.id) failed validation and was omitted."; continue }
            $file = [IO.Path]::GetRelativePath($root, $archives[$entry.id]).Replace('\','/')
            "  pwsh -NoProfile -File ./scripts/run-check.ps1 Replay -Manifest ./$file"
        }
    }
    if (!$matchesFound.Count) { 'Try a broader term. A missing match does not prove the method is new.' }
}

function Find-RelatedComparisonMethods($Rows, [string]$Method) {
    # A renamed method may have a different key. Offer a few names to inspect
    # without treating similarity as proof of duplicate work.
    $area, $name = $Method.Split('.')
    $parts = @($name.Split('-') | Sort-Object -Unique)
    if ($parts.Count -lt 2) { return }
    $rowsByKey = @{}
    foreach ($row in $Rows) {
        if ($row.method -ceq $Method -or !$row.method.StartsWith($area + '.', [StringComparison]::Ordinal)) { continue }
        $words = $row.method.Split('.')[1].Split('-')
        $hits = 0
        foreach ($part in $parts) { if ($words -ccontains $part) { ++$hits } }
        if ($hits -ge 2) { $rowsByKey[$row.method] = @{hits=$hits; row=$row} }
    }
    $rowsByKey.Values | Sort-Object @{Expression={$_.hits}; Descending=$true}, {$_.row.method} |
        Select-Object -First 3 | ForEach-Object { $_.row }
}

function Show-PreviousMethod([string]$Method) {
    if (!(Test-ComparisonMethod $Method)) { throw 'Use an area and lowercase method key, for example index.owned-terminator.' }
    $rows = @(Get-ComparisonMethods)
    $prior = @($rows | Where-Object method -CEQ $Method)
    Write-Host "[compare] $Method · $($prior.Count) earlier entries"
    foreach ($entry in $prior) { Format-ComparisonMethod $entry | Write-Host }
    foreach ($row in Find-RelatedComparisonMethods $rows $Method) {
        Write-Host "[compare] Similar name · $($row.id) · $($row.method) · $($row.outcome) · $($row.zh)"
    }
}

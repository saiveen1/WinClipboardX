#requires -Version 7.0
$ErrorActionPreference = 'Stop'
$scripts = Split-Path -Parent $PSScriptRoot
. (Join-Path $scripts 'compare-json.ps1')
. (Join-Path $scripts 'compare-report.ps1')
. (Join-Path $scripts 'compare-methods.ps1')

function Assert-DuplicateRejected([scriptblock]$Read) {
    try { $null = & $Read }
    catch {
        if ($_.Exception.Message -ceq 'Duplicate comparison JSON key.') { return }
        throw
    }
    throw 'Accepted a duplicate comparison JSON key.'
}

# Distinct keys may differ by whitespace or Unicode normalization. Siblings may reuse keys.
$valid = '{"key":-1,"key ":0,"\u00e9":1,"e\u0301":2,"rows":[{"key":true},{"KEY":null}]}'
if (@(Assert-UniqueComparisonJson $valid *>&1).Count) { throw 'Unexpected validator output.' }
foreach ($text in @(
    '{"key":1,"key":2}'
    '{"key":1,"KEY":2}'
    '{"key":1,"k\u0065y":2}'
    '[{"nested":{"samples":[{"metric":0,"M\u0045TRIC":1}]}}]'
)) {
    Assert-DuplicateRejected { Assert-UniqueComparisonJson $text }
}

# Exercise both readers before conversion can collapse duplicate properties.
$root = (New-Item -ItemType Directory -Path (Join-Path ([IO.Path]::GetTempPath()) ('wcx-json-' + [guid]::NewGuid()))).FullName
$manifest = Join-Path $root 'comparison.json'
$catalog = Join-Path $root 'methods.jsonl'
try {
    [IO.File]::WriteAllText($manifest, '{"runs":[],"r\u0075ns":[{}]}')
    [IO.File]::WriteAllText("$manifest.sha256", (Get-FileHash -LiteralPath $manifest -Algorithm SHA256).Hash)
    Assert-DuplicateRejected { Read-ComparisonManifest -Manifest $manifest }

    $row = '{"id":"P9876","method":"validation.json","outcome":"kept","outcome":"rejected",' +
           '"idea":"test","zh":"测试","reason":"test","retry":"test","reasonZh":"测试","retryZh":"测试"}'
    [IO.File]::WriteAllText($catalog, $row)
    Assert-DuplicateRejected { Get-ComparisonMethods -Directory $root }
} finally {
    [IO.File]::Delete($catalog)
    [IO.File]::Delete("$manifest.sha256")
    [IO.File]::Delete($manifest)
    [IO.Directory]::Delete($root)
}
'[comparison json] PASS'

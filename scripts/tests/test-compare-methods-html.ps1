#requires -Version 7.0
$ErrorActionPreference = 'Stop'
. (Join-Path (Split-Path $PSScriptRoot) 'compare-methods-html.ps1')

function New-MethodRow($Id, $Method, $Outcome) {
    [ordered]@{ id=$Id; method=$Method; outcome=$Outcome; zh='复用布局'; idea='Reuse layout'
        reason='Fewer redraws'; retry='Keep the width check' }
}

$rows = @(
    New-MethodRow P09  ui.layout kept
    New-MethodRow P12a preview.resize mixed
    New-MethodRow P12b preview.resize rejected
    New-MethodRow P100 hash.batch inconclusive
    New-MethodRow P21  storage.read measurement
)
$rows[0].zh = '布局 <b>标题</b> & "宽度"'
$rows[0].idea = "A & B's <input>"
$rows[0].reason = '</dd><script>unexpected()</script>'
$rows[0].retry = 'Keep "A" < "B"'
$rows[0].reasonZh = '重绘减少，耗时 < 2 ms'
$rows[0].retryZh = '保留宽度 & 字体检查'
$result = @(ConvertTo-MethodCatalogHtml -Rows $rows -Pages @{P09='Ingest-0123456789abcdef.html'})
if ($result.Count -ne 1 -or $result[0] -isnot [string]) { throw 'Expected one HTML string.' }
$html = $result[0]
foreach ($text in 'lang="zh-CN"','共 5 条记录，涉及 4 种方法','采用','有取舍','撤回','证据不足','测量或验证',
    "href='replayed/Ingest-0123456789abcdef.html'",'其中 1 条有逐轮样本','<select id="replay"',
    'type="search"','<select id="area"','<select id="outcome"','<noscript>','<summary>','<code>preview.resize</code>',
    "重绘减少，耗时 &lt; 2 ms<small lang='en'>", "保留宽度 &amp; 字体检查<small lang='en'>",
    "<span lang='en'>Fewer redraws</span>", "<span lang='en'>Keep the width check</span>",
    '布局 &lt;b&gt;标题&lt;/b&gt; &amp; &quot;宽度&quot;', 'A &amp; B&#39;s &lt;input&gt;',
    '&lt;/dd&gt;&lt;script&gt;unexpected()&lt;/script&gt;', 'Keep &quot;A&quot; &lt; &quot;B&quot;') {
    if (!$html.Contains($text)) { throw "Missing catalog text: $text" }
}

$ids = [regex]::Matches($html, '<b class="id">([^<]+)</b>') | ForEach-Object { $_.Groups[1].Value }
if (($ids -join ',') -cne 'P100,P21,P12b,P12a,P09' -or $rows[0].id -cne 'P09') { throw 'Incorrect ledger order.' }
if ([regex]::Matches($html, '<details ').Count -ne 5 -or [regex]::Matches($html, '<li [^>]+>[^<]+<b>1</b>').Count -ne 5) {
    throw 'Missing records or incorrect decision totals.'
}
if ($html -match '<script[^>]+src|https?://|\.innerHTML|eval\(' -or [regex]::Matches($html, '<script>').Count -ne 1) {
    throw 'Unexpected executable content or external resource.'
}

# Exercise both quote styles even outside the normal validated identifier grammar.
$odd = New-MethodRow 'P01<em>' 'ui" data-extra="x&y.layout' kept
$single = ConvertTo-MethodCatalogHtml -Rows @($odd)
if (!$single.Contains('P01&lt;em&gt;') -or !$single.Contains('data-area="ui&quot; data-extra=&quot;x&amp;y"') -or
    $single.Contains(' data-extra="') -or !$single.Contains('共 1 条记录，涉及 1 种方法')) { throw 'Unsafe attribute or ID.' }
if ([regex]::Match($single, '(?s)<script>.*?</script>').Value -cne [regex]::Match($html, '(?s)<script>.*?</script>').Value) {
    throw 'Script must be independent of catalog values.'
}

$denied = $false
try { $null = ConvertTo-MethodCatalogHtml $rows @{P09='../outside.html'} } catch { $denied = $true }
if (!$denied) { throw 'Untrusted replay URL.' }
'[comparison methods-html] PASS'

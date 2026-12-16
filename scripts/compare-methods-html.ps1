#requires -Version 7.0

function ConvertTo-MethodCatalogHtml($Rows, $Pages = @{}) {
    function Encode-MethodText([string]$Text) { [Net.WebUtility]::HtmlEncode($Text) }

    function Format-MethodDetail($Chinese, $English) {
        $original = Encode-MethodText $English
        if ([string]::IsNullOrWhiteSpace($Chinese)) { return "<span lang='en'>$original</span>" }
        return "$(Encode-MethodText $Chinese)<small lang='en'>$original</small>"
    }

    $decisions = [ordered]@{ kept='采用'; mixed='有取舍'; rejected='撤回'; inconclusive='证据不足'; measurement='测量或验证' }
    $areas = [ordered]@{ search='搜索'; preview='预览'; storage='存储'; capture='采集'; index='索引'
        ui='界面'; build='构建'; hash='哈希'; validation='校验' }
    # Reverse the stable ledger order too, so later trials with the same number come first.
    $entries = @($Rows | Sort-Object { [int]($_.id -replace '\D') } -Stable)
    [array]::Reverse($entries)
    $methods = [Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
    $counts = @{}
    foreach ($key in $decisions.Keys) { $counts[$key] = 0 }
    $cards = foreach ($row in $entries) {
        $area = $row.method.Split('.')[0]
        $null = $methods.Add($row.method)
        ++$counts[$row.outcome]
        $link = ''
        if ($Pages.Contains($row.id)) {
            $file = $Pages[$row.id]
            if ($file -isnot [string] -or $file -cnotmatch '\A(Search|Capture|Ingest|IngestFile|Pack)-[a-fA-F0-9]{16}\.html\z') {
                throw 'Expected a validated local replay file name.'
            }
            $link = "<dt>数值复盘</dt><dd><a href='replayed/$(Encode-MethodText $file)'>打开逐轮样本与统计对照</a></dd>"
        }
        @"
<details data-area="$(Encode-MethodText $area)" data-outcome="$(Encode-MethodText $row.outcome)" data-replay="$(if ($link) { 'yes' } else { 'no' })">
<summary>
  <b class="id">$(Encode-MethodText $row.id)</b>
  <span class="tag">$(Encode-MethodText $decisions[$row.outcome])</span>
  <span class="title">$(Encode-MethodText $row.zh) <small>$(Encode-MethodText $areas[$area]) · <code>$(Encode-MethodText $row.method)</code></small></span>
</summary>
<dl>
  <dt>依据与取舍</dt><dd>$(Format-MethodDetail $row['reasonZh'] $row.reason)</dd>
  <dt>重试条件或保留约束</dt><dd>$(Format-MethodDetail $row['retryZh'] $row.retry)</dd>
  $link
  <dt>方法原文</dt><dd lang="en">$(Encode-MethodText $row.idea)</dd>
</dl>
</details>
"@
    }
    $totals = foreach ($key in $decisions.Keys) {
        "<li data-outcome='$(Encode-MethodText $key)'>$(Encode-MethodText $decisions[$key]) <b>$(Encode-MethodText $counts[$key])</b></li>"
    }
    function Format-MethodOptions($Labels) {
        foreach ($key in $Labels.Keys) {
            "<option value='$(Encode-MethodText $key)'>$(Encode-MethodText $Labels[$key])</option>"
        }
    }
    $total = Encode-MethodText $entries.Length
    return @"
<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<meta http-equiv="Content-Security-Policy" content="default-src 'none'; style-src 'unsafe-inline'; script-src 'unsafe-inline'; base-uri 'none'; form-action 'none'">
<title>性能实验记录 · WinClipboardX</title>
<style>
*{box-sizing:border-box}body{margin:0;background:#f3f6f7;color:#182e3b;font:15px/1.6 "Segoe UI","Microsoft YaHei",sans-serif}
main{max-width:1060px;margin:auto;padding:32px 22px 56px}header{border-top:4px solid #087769;padding-top:16px}
strong{color:#086a61;letter-spacing:.04em}h1{font-size:clamp(24px,4vw,32px);margin:4px 0}
p,small,output{color:#506572}p{margin:0}ul{display:flex;gap:8px;flex-wrap:wrap;padding:0;list-style:none}
li,.tag{font-size:13px;font-weight:600;border-radius:5px;padding:3px 9px;color:var(--ink,#374e63);background:var(--fill,#e6edf3)}
li b{margin-left:5px;font-variant-numeric:tabular-nums}
[data-outcome=kept]{--ink:#096451;--fill:#def4eb}[data-outcome=mixed]{--ink:#855100;--fill:#fff0cd}
[data-outcome=rejected]{--ink:#973631;--fill:#fbe7e5}[data-outcome=inconclusive]{--ink:#60438e;--fill:#efe9ff}
[role=search]:not([hidden]){display:grid;grid-template-columns:minmax(0,1fr) 9em 8em 9em auto;align-items:end;gap:12px;margin:20px 0 12px}
a{color:#07675e}details[data-replay=yes] code:after{content:' · 有逐轮样本';font:600 13px "Segoe UI","Microsoft YaHei",sans-serif;color:#086a61}
label{min-width:0;font-size:13px;font-weight:600}input,select,button{width:100%;height:40px;padding:0 10px;margin-top:4px;
font:inherit;font-size:15px;font-weight:400;border:1px solid #adbec5;border-radius:7px;background:white;color:inherit}
button{cursor:pointer;background:#09685f;color:white;border:0;padding:0 17px}button:hover{background:#07544d}
:focus-visible{outline:3px solid #117c9e;outline-offset:2px}output,small{display:block;font-size:13px}
output{margin:14px 0 8px}details{border:1px solid #d5e0e4;background:white;border-radius:9px;margin-bottom:8px;overflow-wrap:anywhere}
details[open]{border-color:#73aaa3}summary{display:grid;grid-template-columns:65px 88px 1fr 12px;
align-items:center;gap:12px;padding:14px 18px;cursor:pointer;list-style:none;border-radius:9px}
summary::-webkit-details-marker{display:none}summary:hover{background:#f7fbfb}
summary:after{content:"";width:7px;height:7px;border:solid #51717b;border-width:0 2px 2px 0;transform:rotate(45deg)}
details[open] summary:after{transform:rotate(225deg)}.tag{justify-self:start}.id,code{font-family:Consolas,monospace}
.title{font-weight:600}small{margin-top:3px;font-weight:400}dl{display:grid;grid-template-columns:10em 1fr;gap:9px;
margin:0 18px;padding:15px 0;border-top:1px solid #e0e9eb;font-size:14px}dt{font-weight:600;color:#086a61}dd{margin:0}
@media(max-width:680px){main{padding:18px 12px}[role=search]:not([hidden]){grid-template-columns:1fr 1fr;gap:8px}
label:first-child,button,.title{grid-column:1/-1}summary{grid-template-columns:auto 1fr 12px;padding:12px;gap:8px}
summary:after{grid-area:1/3}dl{display:block;margin:0 12px;padding:4px 0 14px}dt{margin-top:10px}}
</style>
</head>
<body>
<main>
<header><strong>WinClipboardX</strong><h1>性能实验记录</h1>
<p>共 $total 条记录，涉及 $(Encode-MethodText $methods.Count) 种方法，其中 $(Encode-MethodText $Pages.Count) 条有逐轮样本。展开记录查看依据、取舍和重试条件。</p>
<ul aria-label="全部记录的决策分布">$($totals -join '')</ul></header>
<div role="search" aria-label="筛选实验记录" hidden>
<label>关键词<input type="search" id="query" placeholder="实验编号、方法标识或中英文关键词，用空格分隔"></label>
<label>决策<select id="outcome"><option value="">全部决策</option>$(Format-MethodOptions $decisions)</select></label>
<label>领域<select id="area"><option value="">全部领域</option>$(Format-MethodOptions $areas)</select></label>
<label>证据<select id="replay"><option value="">全部记录</option><option value="yes">有逐轮样本</option><option value="no">仅方法记录</option></select></label>
<button type="button" id="reset">清空筛选</button>
</div>
<noscript>已列出全部记录，可使用浏览器查找并逐条展开。</noscript>
<output id="count" aria-live="polite">共 $total 条记录 · 最新在前</output>
<p id="empty" hidden>未找到匹配记录。请减少关键词或清空筛选。未收录的方法也可能曾被尝试过。</p>
$($cards -join [Environment]::NewLine)
</main>
<script>
const bar = document.querySelector('[role=search]');
const query = bar.querySelector('input'), area = bar.querySelector('#area'), outcome = bar.querySelector('#outcome');
const replay = bar.querySelector('#replay');
const entries = Array.from(document.querySelectorAll('details'), el => ({
  el, id: el.querySelector('.id').textContent.toLowerCase(),
  text: (el.textContent + ' ' + el.dataset.outcome).toLowerCase()
}));
function filter() {
  const terms = query.value.toLowerCase().trim().split(/\s+/).filter(Boolean);
  let count = 0;
  for (const {el, id, text} of entries) {
    el.hidden = (area.value && area.value !== el.dataset.area) ||
      (outcome.value && outcome.value !== el.dataset.outcome) ||
      (replay.value && replay.value !== el.dataset.replay) ||
      !terms.every(term => /^p[0-9]+[a-z]?$/.test(term) ? term === id : text.includes(term));
    if (!el.hidden) count++;
  }
  document.getElementById('count').textContent = '显示 ' + count + ' / ' + entries.length + ' 条记录 · 最新在前';
  document.getElementById('empty').hidden = count !== 0;
}
query.addEventListener('input', filter);
area.addEventListener('change', filter);
outcome.addEventListener('change', filter);
replay.addEventListener('change', filter);
document.getElementById('reset').addEventListener('click', () => {
  query.value = area.value = outcome.value = replay.value = '';
  filter();
  query.focus();
});
bar.hidden = false;
filter();
</script>
</body>
</html>
"@
}

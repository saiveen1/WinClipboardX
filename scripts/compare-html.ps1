#requires -Version 7.0
# Render validated comparison data only. Never interpolate free-form manifest text.
function ConvertTo-ComparisonHtml($Record, $Summary) {
    $culture = [Globalization.CultureInfo]::InvariantCulture
    function Format-Revision([string]$Hash) {
        if ($Hash -cnotmatch '\A[0-9a-fA-F]{40}\z') { throw 'Invalid revision.' }
        [Net.WebUtility]::HtmlEncode($Hash.Substring(0, 12))
    }
    function Format-Source($Source) {
        if ($Source.staged) { return '暂存树 ' + (Format-Revision $Source.tree) }
        return Format-Revision $Source.commit
    }
    function Format-Reading([double]$Value, [double]$Scale) { ($Value / $Scale).ToString('0.####', $culture) }
    function New-ValueCell([double]$Value, $Arm, $Scale, $Max) {
        $width = if ($Max -gt 0) { ($Value / $Max * 100).ToString('0.##', $culture) } else { '0' }
        "<td class='$Arm'>$(Format-Reading $Value $Scale)<span class='bar' aria-hidden='true'><i style='width:$width%'></i></span></td>"
    }
    function New-DeltaCell($Change) {
        if ($null -eq $Change) { return '<td>—</td>' }
        $tone = if ($Change -gt 0) { 'higher' } elseif ($Change -lt 0) { 'lower' } else { '' }
        "<td class='$tone'>$(([double]$Change).ToString('+0.##;-0.##;0', $culture))%</td>"
    }

    $labels = [ordered]@{
        last_key_to_first_page_paint='末键至首屏离屏绘完'; last_key_to_long_text_preview_ready='末键至长文本预览就绪'
        first_paint_ms='首次搜索 · 末键至首屏绘完'; repeat_paint_ms='重复搜索 · 末键至首屏绘完'
        dispatch_ms='末键至派发搜索请求'; repository_wait_ms='派发至进入仓储查询'
        first_prime_ms='首次搜索 · 后台预取计数'; first_post_prime_ms='首次搜索 · 计数后的预取'
        key_message_blocking='处理一次按键'; message_dispatch_blocking='派发一条窗口消息'; scheduled_key_delay='按键计划时间至实际发送'
        combined_ms='指纹计算与精确查重合计'; hash_ms='计算文本指纹'; lookup_ms='精确查重'
        terms_ms='生成有序索引词'; screen_ms='生成检索位图（已绑定）'
        pack_ms='校验并压缩正文'; pack_mcycles='压缩线程'
        peak_working_set_bytes='进程峰值工作集'; peak_commit_bytes='进程峰值提交量'
    }
    foreach ($n in 128,8192,262144,2097152) {
        $labels["insert_$($n)_ms"] = "首次写入 · $n 单元"
        $labels["repeat_$($n)_ms"] = "重复写入 · $n 单元"
        $labels["insert_$($n)_mcycles"] = "首次写入线程 · $n 单元"
        $labels["repeat_$($n)_mcycles"] = "重复写入线程 · $n 单元"
    }
    $columns = foreach ($key in $labels.psbase.Keys) {
        if ($Summary.metrics.psbase.Keys -cnotcontains $key) { continue }
        $unit, $scale = if ($key.EndsWith('_bytes')) { 'MiB', 1MB }
            elseif ($key.EndsWith('_mcycles')) { '百万周期', 1 }
            else { 'ms', 1 }
        @{ Key=$key; Scale=$scale; Label="$($labels[$key]) <small>$unit</small>" }
    }

    $experiment = if ($Record.experiment -is [string] -and $Record.experiment -cmatch '\AP[1-9][0-9]*\z') {
        "　/　$($Record.experiment)"
    } else { '' }
    $budget = ''
    $group = $Record.runs[0].cohort
    switch ($Summary.workload) {
        Search {
            $title = '搜索延迟'
            $scope = "活动库只读 · 同一组 $($group.Count - 1) 个搜索前缀，最终匹配 $([long]$group[-1]) 条 · 每进程 7 次搜索"
            $ma, $mb = [int]$Summary.budget_misses.A, [int]$Summary.budget_misses.B
            $tone = if ($ma + $mb) { 'bad' } else { '' }
            $budget = "<p class='notice $tone'><b>超预算进程数　A $ma　B $mb</b>　按各进程的 P95 单独判定，汇总 P95 可能掩盖单次超限。</p>"
            $budget += "<p>首次预取完整返回的对照共 $([int]$Summary.metrics.first_prime_ms.pairs) 对。未完成的预取不参与两项预取耗时比较，首屏和预览仍保留全部样本。</p>"
        }
        Capture {
            $title = '采集计算'
            $scope = "活动库只读 · 每次合计 $([int]$group[1]) 篇长文本，共 $([long]$group[2]) 个 UTF-16 单元 · 进程峰值取首个样本"
        }
        Ingest { $title = '文本写入'; $scope = '隔离内存数据库 · 四组生成文本，长度以 UTF-16 单元计 · 每组各测 7 次' }
        Pack { $title = '长文本压缩'; $scope = "隔离内存库 · $([int]$group[0]) 个 UTF-16 单元 · 每进程 7 次，峰值取自第一次完成压缩、独立校验之前" }
        IngestFile { $title = '文件库文本写入'; $scope = "一次性文件库 · WAL · synchronous=$([int]$group[4]) · 每批 4 × 128 或 2 × 8192 个 UTF-16 单元，分别测 7 次 · 关闭后只读重开验证" }
    }
    $rows = foreach ($col in $columns) {
        $m = $Summary.metrics[$col.Key]
        $a, $b = $m.baseline, $m.candidate
        $max = [math]::Max([double]$a.p95, [double]$b.p95)
        "<tr><th scope='row'>$($col.Label)</th><td>$([long]$a.count) / $([long]$b.count)</td>" +
        "$(New-ValueCell $a.median 'a' $col.Scale $max)$(New-ValueCell $b.median 'b' $col.Scale $max)$(New-DeltaCell $m.median_change_percent)" +
        "$(New-ValueCell $a.p95 'a' $col.Scale $max)$(New-ValueCell $b.p95 'b' $col.Scale $max)$(New-DeltaCell $m.p95_change_percent)" +
        "<td>$([int]$m.faster_pairs) / $([int]$m.tied_pairs) / $([int]$m.slower_pairs)</td></tr>"
    }
    $runs = for ($i = 0; $i -lt $Record.runs.Count; ++$i) {
        $run = $Record.runs[$i]
        $arm = [Net.WebUtility]::HtmlEncode($run.arm)
        $tone, $status = '', ''
        if ($Summary.workload -eq 'Search') {
            if ($run.budgets_met) { $status = '预算内' } else { $tone = 'bad'; $status = '超出预算' }
            if ($run.Contains('prime_returns')) { $status += " · 预取返回 $([int]$run.prime_returns)/$([int]$run.prime_starts)" }
        }
        $values = foreach ($col in $columns) {
            $samples = foreach ($x in $run.metrics[$col.Key]) { Format-Reading $x $col.Scale }
            "<dt>$($col.Label)</dt><dd>$($samples -join ' · ')</dd>"
        }
        "<details class='$tone'><summary>第 $($i+1) 次　·　第 $([math]::Floor($i/2)+1) 对　·　版本 $arm <b>$status</b></summary><dl>$($values -join '')</dl></details>"
    }
    @"
<!doctype html>
<html lang="zh-CN"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>WinClipboardX · $title 对照</title>
<style>
*{box-sizing:border-box}body{margin:0;background:#f3f6f9;color:#152942;font:15px/1.65 'Segoe UI','Microsoft YaHei',sans-serif;font-variant-numeric:tabular-nums}
main{max-width:1260px;margin:auto;padding:4vw 3vw}h1,h2,p{margin:0 0 12px}h1{font-size:30px}h2{margin-top:32px;font-size:21px}
header{border-top:4px solid #14776d;padding-top:16px}header>b,.lower{color:#076858}p,small{color:#52667b}code{padding:3px 7px;background:#e1eaf2;border-radius:5px}
.sheet,details,.notice{border:1px solid #d8e1eb;border-radius:10px;background:white;overflow:auto}.notice,summary,dl{padding:12px 16px}
table{width:100%;border-collapse:collapse;font-size:14px;white-space:nowrap}th,td{padding:11px 10px;text-align:right;border-bottom:1px solid #e4ebf1}
thead{background:#1c344d;color:white}th:first-child{text-align:left}small{font-weight:400}
.bar{display:block;width:5.5em;margin:4px 0 0 auto;border-radius:3px;background:#e6ecf2}i{display:block;height:4px;border-radius:3px;background:#53789e}
.b i{background:#138073}.higher{color:#a6441d}tbody tr:hover,summary:hover{background:#edf6fa}
details{margin-bottom:8px}summary{cursor:pointer;font-weight:600}summary b{float:right}.bad,.bad summary{background:#fff2ec;border-color:#d98260;color:#982d0b}
dl{margin:0;display:grid;grid-template-columns:17em 1fr;gap:10px;background:white;color:#152942}dd{margin:0;overflow-wrap:anywhere}
@media(max-width:720px){dl{display:block}dt{font-weight:bold}dd{margin-bottom:12px}summary b{float:none}}
</style></head><body>
<main><header><b>WinClipboardX　/　性能对照$experiment</b><h1>$title · $([int]$Summary.pairs) 对进程</h1>
<p>版本 A <code>$(Format-Source $Record.sources.A)</code>　版本 B <code>$(Format-Source $Record.sources.B)</code></p>
<p>$scope。预热不计入统计。</p></header>
$budget
<h2>汇总指标</h2>
<p>变化率以 A 为基准。负值表示 B 更低，正值表示 B 更高，— 表示无法计算。同一行的条形共用刻度，从零到该行较高的 P95。</p>
<div class="sheet"><table><thead><tr><th>指标与单位</th><th>样本 A / B</th><th>中位数 A</th><th>中位数 B</th><th>变化</th>
<th>P95 A</th><th>P95 B</th><th>变化</th><th>B 胜 / 平 / 负</th></tr></thead><tbody>
$($rows -join [Environment]::NewLine)
</tbody></table></div>
<p>汇总使用两版各自的全部原始样本。每对进程分别比较中位数，B 较低记一胜。结果仅适用于本次输入组与测试条件。</p>
<h2>逐进程样本</h2><p>按实际执行顺序排列。展开查看各指标的采样顺序，数值最多显示四位小数。</p>
$($runs -join [Environment]::NewLine)
</main></body></html>
"@
}

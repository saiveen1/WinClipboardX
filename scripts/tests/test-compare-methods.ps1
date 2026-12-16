#requires -Version 7.0
$ErrorActionPreference='Stop'
. (Join-Path (Split-Path $PSScriptRoot) 'compare-methods.ps1')
$rows = @(Get-ComparisonMethods)
$exact = @(Find-ComparisonMethods $rows P182)
$repeat = @(Find-ComparisonMethods $rows 'hash.direct-key-buffer')
if ($exact.Count -ne 1 -or $exact[0].id -cne 'P182' -or
    $repeat.id -cnotcontains 'P182B' -or $repeat.id -cnotcontains 'P182' -or
    (@(Find-ComparisonMethods $rows 'p182b 指纹').Count -ne 1) -or
    (@(Find-ComparisonMethods $rows 'lto rejected').id -cnotcontains 'P202') -or
    (@(Find-ComparisonMethods $rows 'LTO 撤回').id -cnotcontains 'P202') -or
    (@(Find-ComparisonMethods $rows '*.*').Count -ne 0)) {
    throw 'Unexpected method search result.'
}
foreach ($bad in 'capture','capture.x?','ui.a b','../outside','build.Local','unknown.method') {
    if (Test-ComparisonMethod $bad) { throw 'Unexpected method key.' }
}
if (!(Test-ComparisonMethod 'storage.utf16-chunks')) { throw 'Valid method key rejected.' }
$related = @(Find-RelatedComparisonMethods @(
    @{id='P01';method='capture.insert-statement-reuse'}
    @{id='P02';method='capture.insert-statement-reuse'}
    @{id='P03';method='capture.reuse-copy'}
    @{id='P04';method='search.insert-statement-reuse'}
    @{id='P05';method='capture.update-statement-reuse'}
) 'capture.update-statement-reuse')
if ($related.Count -ne 1 -or $related[0].id -cne 'P02') { throw 'Similar-name hint missed the latest related decision.' }
'[comparison methods] PASS'

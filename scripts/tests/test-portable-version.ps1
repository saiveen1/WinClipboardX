$ErrorActionPreference = 'Stop'
$reader = Join-Path $PSScriptRoot '../get-portable-version.ps1'
$version = [version](& $reader)
$tag = 'v' + $version.ToString(3)
if ((& $reader -ReleaseTag $tag) -cne "$($tag.Substring(1)).0") { throw 'Valid release tag rejected.' }
$wrong = if ($tag -ceq 'v0.0.0') { 'v0.0.1' } else { 'v0.0.0' }
foreach ($invalid in @($wrong, "$tag-rc.1", "$tag.0", $tag.ToUpperInvariant(), 'v01.2.3')) {
    $rejected = $false
    try { $null = & $reader -ReleaseTag $invalid } catch { $rejected = $true }
    if (!$rejected) { throw "Invalid or mismatched release tag accepted: $invalid" }
}
Write-Output 'Portable version checks passed.'

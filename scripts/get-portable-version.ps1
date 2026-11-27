# Read the version to expect in the EXE; a release tag must have the form vX.Y.Z.
param([string]$ReleaseTag)
$ErrorActionPreference = 'Stop'
$rc = Join-Path $PSScriptRoot '../resources/app.rc'
$lines = @(Select-String -LiteralPath $rc -Pattern '^\s*FILEVERSION\s+([0-9]+),([0-9]+),([0-9]+),([0-9]+)\s*$')
if ($lines.Count -ne 1) { throw 'Expected one numeric FILEVERSION in resources/app.rc.' }
$version = $lines[0].Matches[0].Groups[1..4].Value -join '.'
if ($ReleaseTag) {
    if ($ReleaseTag -cnotmatch '\Av(?:0|[1-9][0-9]*)(?:\.(?:0|[1-9][0-9]*)){2}\z') { throw 'Expected a stable tag in the form vX.Y.Z.' }
    if ($version -cne ($ReleaseTag.Substring(1) + '.0')) { throw "Tag $ReleaseTag does not match FILEVERSION $version." }
}
$version

#requires -Version 7.0
param([Parameter(Mandatory)][guid]$RunId,[Parameter(Mandatory)][string]$Scratch)
$ErrorActionPreference='Stop'
$root=Split-Path -Parent (Split-Path -Parent $PSScriptRoot); $dir=Join-Path $Scratch ('upgrade-fixture-'+$RunId.ToString('N')); $log="$dir.log"
if(![IO.Path]::IsPathFullyQualified($Scratch) -or ![IO.Directory]::Exists($Scratch) -or (Test-Path -LiteralPath $dir) -or (Test-Path -LiteralPath $log)){throw 'invalid fixture destination'}
$sid=[Security.Principal.WindowsIdentity]::GetCurrent().User;$acl=[Security.AccessControl.DirectorySecurity]::new();$acl.SetOwner($sid);$acl.SetAccessRuleProtection($true,$false);$acl.AddAccessRule([Security.AccessControl.FileSystemAccessRule]::new($sid,'FullControl','ContainerInherit,ObjectInherit','None','Allow'))
[IO.FileSystemAclExtensions]::Create([IO.DirectoryInfo]::new($dir),$acl) | Out-Null
$code=1
try {
    & (Join-Path $root 'scripts/ensure-build-env.ps1') release upgrade_current_store -AfterBuild {
        param($buildDir)
        $env:TEMP=$env:TMP=$Scratch
        & (Join-Path $buildDir 'upgrade_current_store.exe') --fixture-check $dir
        if ($LASTEXITCODE -ne 0) {throw "offline fixture failed (exit $LASTEXITCODE)"}
    } *>&1 | ForEach-Object { [IO.File]::AppendAllText($log,([string]$_)+"`n") }
    $verified='^upgrade=verified schema=7 integrity=ok fk=ok fts=ok logical_rows=identical backup=retained '
    foreach ($pair in 'source_schema=5 backup_schema=5','source_schema=6 backup_schema=6','source_schema=6 backup_schema=5') {
        $match=@(Select-String -LiteralPath $log -Pattern ($verified+$pair+' '))
        if ($match.Count -ne 1 -or $match[0].Line -notmatch ' pre_bytes=(\d+) post_bytes=(\d+) main_bytes=\d+ backup_bytes=(\d+)$') {throw 'missing fixture size verification'}
        if ([long]$Matches[2] -ge [long]$Matches[1] -or ($pair -eq 'source_schema=6 backup_schema=5' -and [long]$Matches[2] -ge [long]$Matches[3])) {throw 'fixture did not shrink'}
    }
    if (!(Select-String -LiteralPath $log -Pattern '^fixture=verified offline_wal=ok sparse_v6=ok reuse_v5=ok positive_fts=ok size=ok ')) {throw 'missing fixture verification'}
    $code=0
} catch { [IO.File]::AppendAllText($log,"fixture_failed=1`n") }
finally { [IO.Directory]::Delete($dir,$true); [IO.File]::AppendAllText($log,"fixture_cleanup=1 fixture_exit=$code`n") }
exit $code

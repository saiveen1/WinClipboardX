#requires -Version 7.0
# Explicit production operation, never called by the test or packaging suites.
param([Parameter(Mandatory)][guid]$OperationId,
      [Parameter(Mandatory)][ValidatePattern('^[0-9a-f]{32}$')][string]$PackageId,
      [Parameter(Mandatory)][ValidatePattern('^[0-9a-fA-F]{64}$')][string]$ExeSha256,
      [guid]$ExistingRollbackId)
$ErrorActionPreference='Stop'
$root=Split-Path -Parent $PSScriptRoot
$id=$OperationId.ToString('N'); $run=Join-Path $root "out/operations/$id"
$null=[IO.Directory]::CreateDirectory($run)
$log=[IO.StreamWriter]::new([IO.File]::Open((Join-Path $run 'run.log'),'CreateNew','Write','Read')); $log.AutoFlush=$true
$code=1; $stage='preflight'; $tmp=$null
function Stage($s) { $script:stage=$s; $log.WriteLine("stage=$s") }
function Hash($p) { (Get-FileHash -LiteralPath $p -Algorithm SHA256).Hash }
function PlainDir($p) { for ($d=[IO.DirectoryInfo]::new($p);$d;$d=$d.Parent) { if (!$d.Exists -or ($d.Attributes -band [IO.FileAttributes]::ReparsePoint)) {throw 'directory identity'} } }
function Within($a,$b) { $a=[IO.Path]::GetFullPath($a).TrimEnd('\');$b=[IO.Path]::GetFullPath($b).TrimEnd('\');$a.Equals($b,'OrdinalIgnoreCase') -or $a.StartsWith($b+'\','OrdinalIgnoreCase') }
try {
    $log.WriteLine("worker_pid=$PID"); Stage 'preflight'
    $package=Join-Path $root "out/portable/$PackageId"; $app=Join-Path $package 'staging/WinClipboardX.exe'; $report=Get-Content -LiteralPath (Join-Path $package 'report.json') -Raw|ConvertFrom-Json
    $daily=Join-Path $root 'out/release/WinClipboardX.exe'; $helper=Join-Path $root 'out/build/local/release/upgrade_current_store.exe'
    if (!(Test-Path -LiteralPath $helper -PathType Leaf) -or (Hash $app) -ine $ExeSha256 -or $ExeSha256 -ine $report.sha256 -or $report.version -ne '0.5.0.0' -or $report.files.Count -ne 1 -or $report.files[0] -cne 'WinClipboardX.exe') {throw 'artifact preflight'}
    if ((Get-Process -Name WinClipboardX,WinClipboardX-portable -ErrorAction SilentlyContinue)) {throw 'application running'}
    $local=[Environment]::GetFolderPath('LocalApplicationData'); $reuse=$ExistingRollbackId -and $ExistingRollbackId -ne [guid]::Empty
    $rollbackId=if($reuse){$ExistingRollbackId.ToString('N')}else{$id}; $backupDir=Join-Path $local "WinClipboardX-Rollback-$rollbackId"; $dbBackupDir=Join-Path $backupDir 'database'; $backup=Join-Path $dbBackupDir $(if($reuse){'before-v6.db'}else{'before-v7.db'})
    $boot=Join-Path $local 'WinClipboardX.bootstrap.json';$data=Join-Path $local WinClipboardX
    if ([IO.File]::Exists($boot)) { $cfg=Get-Content -LiteralPath $boot -Raw|ConvertFrom-Json; if ($cfg.active_data_root) {$data=$cfg.active_data_root} }
    if (![IO.Path]::IsPathFullyQualified($data)) {throw 'invalid data root'}
    PlainDir $local; PlainDir $data; PlainDir (Split-Path -Parent $daily); PlainDir (Split-Path -Parent $app)
    foreach($p in @($data,$root,$env:OneDrive,$env:OneDriveCommercial,$env:OneDriveConsumer)) {if ($p -and ((Within $backupDir $p) -or (Within $p $backupDir))) {throw 'unsafe backup location'}}
    $dbFile=Get-Item -LiteralPath (Join-Path $data 'WinClipboardX.db'); if($dbFile.Attributes -band [IO.FileAttributes]::ReparsePoint){throw 'unexpected database link'}
    $log.WriteLine("before_main_bytes=$($dbFile.Length)")
    $needed=2*$dbFile.Length+64MB; foreach($p in @($local,$data)){ if([IO.DriveInfo]::new([IO.Path]::GetPathRoot($p)).AvailableFreeSpace -lt $needed) {throw 'insufficient free space'} }
    if ($reuse) {
        PlainDir $dbBackupDir
        if (![IO.File]::Exists($backup) -or ![IO.File]::Exists((Join-Path $backupDir 'WinClipboardX-before.exe'))) {throw 'incomplete existing rollback set'}
    } else {
        if (Test-Path -LiteralPath $backupDir) {throw 'backup destination exists'}
        $sid=[Security.Principal.WindowsIdentity]::GetCurrent().User; $acl=[Security.AccessControl.DirectorySecurity]::new(); $acl.SetOwner($sid); $acl.SetAccessRuleProtection($true,$false)
        $acl.AddAccessRule([Security.AccessControl.FileSystemAccessRule]::new($sid,'FullControl','ContainerInherit,ObjectInherit','None','Allow'))
        [IO.FileSystemAclExtensions]::Create([IO.DirectoryInfo]::new($backupDir),$acl) | Out-Null
        $actual=Get-Acl -LiteralPath $backupDir; $rules=@($actual.GetAccessRules($true,$true,[Security.Principal.SecurityIdentifier])); if(!$actual.AreAccessRulesProtected -or $rules.Count -ne 1 -or !$rules[0].IdentityReference.Equals($sid) -or $rules[0].FileSystemRights -ne 'FullControl'){throw 'backup ACL'}
        [IO.FileSystemAclExtensions]::Create([IO.DirectoryInfo]::new($dbBackupDir),$acl) | Out-Null
        $old=Join-Path $backupDir 'WinClipboardX-before.exe'; [IO.File]::Copy($daily,$old,$false); if((Hash $daily) -ne (Hash $old)){throw 'old exe backup'}
        # Older dynamic builds need their matching DLL on rollback. Do not remove anything from the daily folder.
        $oldDll=Join-Path (Split-Path -Parent $daily) 'libzstd.dll'; if ([IO.File]::Exists($oldDll)){[IO.File]::Copy($oldDll,(Join-Path $backupDir 'libzstd.dll'),$false)}
    }
    $previousAppHash=Hash $daily
    $candidate="$daily.$id.new"; [IO.File]::Copy($app,$candidate,$false); $tmp=$candidate; if((Hash $tmp) -ine $ExeSha256){throw 'staged exe'}
    Stage 'database_operation'
    $action=if($reuse){'--repair-current'}else{'--upgrade-current'}
    & $helper $action $backup 2>&1 | ForEach-Object { $log.WriteLine([string]$_) }; $nativeExit=$LASTEXITCODE; $log.WriteLine("helper_exit=$nativeExit")
    if ($nativeExit -ne 0 -or ![IO.File]::Exists($backup) -or !(Select-String -LiteralPath (Join-Path $run 'run.log') -Pattern '^upgrade=verified schema=7 integrity=ok fk=ok fts=ok logical_rows=identical backup=retained ')) {throw 'database operation not verified'}
    if ($reuse) {
        Stage 'verify_closed_disk_footprint'
        $after=[long](Get-Item -LiteralPath $dbFile.FullName).Length
        foreach ($suffix in '-wal','-shm','-journal') {
            $side=$dbFile.FullName+$suffix
            if ([IO.File]::Exists($side)) { $after+=(Get-Item -LiteralPath $side).Length }
        }
        $baseline=(Get-Item -LiteralPath $backup).Length
        $log.WriteLine("closed_store_bytes=$after precompression_baseline_bytes=$baseline")
        if ($after -ge $baseline) {throw 'disk saving not verified'}
    }
    Stage 'install_exe'; if ((Hash $daily) -ne $previousAppHash) {throw 'daily executable changed'}
    [IO.File]::Replace($tmp,$daily,[NullString]::Value); $tmp=$null
    if ((Hash $daily) -ine $ExeSha256) {throw 'installed exe verification'}
    $log.WriteLine('installed_exe_verified=1'); $code=0; Stage 'complete'
} catch { $log.WriteLine("failed_stage=$stage"); $log.WriteLine("error_type=$($_.Exception.GetType().Name)") }
finally { if($tmp -and [IO.File]::Exists($tmp)){[IO.File]::Delete($tmp)}; $log.Dispose(); [IO.File]::WriteAllText((Join-Path $run "exit-$PID.txt"),[string]$code) }
exit $code

# Internal worker for an owner-authorized, one-time experiment. Not a default check.
param([Parameter(Mandatory)][string]$SessionScratch,[Parameter(Mandatory)][guid]$RunId)
$ErrorActionPreference='Stop'
$stage='preflight'; $owned=$false; $rc=1; $log=$null
function Full([string]$p) { [IO.Path]::TrimEndingDirectorySeparator([IO.Path]::GetFullPath($p)) }
function Under([string]$p,[string]$root) { $p -eq $root -or $p.StartsWith($root+'\',[StringComparison]::OrdinalIgnoreCase) }
function Distinct([string]$a,[string]$b) { if ((Under $a $b) -or (Under $b $a)) { throw 'overlap' } }
function Plain([string]$p) { for ($d=[IO.DirectoryInfo]::new($p); $null -ne $d; $d=$d.Parent) { if (!$d.Exists -or ($d.Attributes -band [IO.FileAttributes]::ReparsePoint)) { throw 'not plain' } } }
function ActiveRoot {
    $local=[Environment]::GetFolderPath('LocalApplicationData'); $boot=Join-Path $local 'WinClipboardX.bootstrap.json'; $data=Join-Path $local 'WinClipboardX'
    if ([IO.File]::Exists($boot)) { $c=[IO.File]::ReadAllText($boot) | ConvertFrom-Json; if ($null -ne $c.active_data_root) { $data=$c.active_data_root } }
    if (![IO.Path]::IsPathFullyQualified($data)) { throw 'ambiguous' }; $data=Full $data; Plain $data; $data
}
function Note([string]$s) { if ($null -ne $log) { $log.WriteLine($s); $log.Flush() } }
function CheckOwned {
    if (!$owned -or (Full ([IO.Directory]::GetParent($dir).FullName)) -ne $scratch -or [IO.Path]::GetFileName($dir) -cne "space-trial-$RunId") { throw 'not owned' }
    Plain $dir; Distinct $dir $data; Distinct $dir (ActiveRoot); $acl=Get-Acl -LiteralPath $dir
    if (!$acl.AreAccessRulesProtected -or !$acl.GetOwner([Security.Principal.SecurityIdentifier]).Equals($sid)) { throw 'acl' }
    $rules=@($acl.GetAccessRules($true,$true,[Security.Principal.SecurityIdentifier])); if ($rules.Count -ne 1 -or !$rules[0].IdentityReference.Equals($sid) -or $rules[0].AccessControlType -ne 'Allow' -or $rules[0].FileSystemRights -ne 'FullControl') {throw 'access'}
}
try {
    $scratch=Full $SessionScratch; $repo=Full (Split-Path -Parent $PSScriptRoot); $data=ActiveRoot
    if ([IO.Path]::GetFileName((Split-Path -Parent $scratch)) -ne 'scratch' -or [IO.Path]::GetFileName($scratch) -notmatch '^[a-fA-F0-9-]{36}$') { throw 'session' }
    Plain $scratch; Distinct $scratch $repo; Distinct $scratch $data
    $drive=[IO.DriveInfo]::new([IO.Path]::GetPathRoot($scratch)); if ($drive.DriveType -ne 'Fixed' -or $drive.DriveFormat -ne 'NTFS' -or $drive.AvailableFreeSpace -lt 3GB) {throw 'volume'}
    for ($d=[IO.DirectoryInfo]::new($scratch);$null -ne $d;$d=$d.Parent) { if (Test-Path -LiteralPath (Join-Path $d.FullName '.git')) {throw 'git'} }
    foreach ($envRoot in @($env:OneDrive,$env:OneDriveCommercial,$env:OneDriveConsumer)) { if ($envRoot) { Distinct $scratch (Full $envRoot) } }
    $dir=Join-Path $scratch "space-trial-$RunId"; $sid=[Security.Principal.WindowsIdentity]::GetCurrent().User
    $exe=Join-Path $scratch 'space_trial_snapshot.exe'; $measure=Join-Path $repo 'tools/space_trial_measure.py'
    $permit=Join-Path $scratch 'space-priority.once'; $spent=Join-Path $scratch 'space-priority.spent'; $settings=[IO.File]::ReadAllText($permit) | ConvertFrom-Json
    if ($settings.run -cne "$RunId" -or $settings.snapshot -ne (Get-FileHash -LiteralPath $exe).Hash -or $settings.measure -ne (Get-FileHash -LiteralPath $measure).Hash) { throw 'permit' }
    $python=(Get-Command python.exe -CommandType Application | Select-Object -First 1).Source
    $log=[IO.StreamWriter]::new([IO.File]::Open((Join-Path $scratch "space-metrics-$RunId.log"),'CreateNew','Write','Read')); Note 'preflight=ok'
    if ([IO.Directory]::Exists($dir) -or [IO.File]::Exists($dir)) {throw 'exists'}
    $sec=[Security.AccessControl.DirectorySecurity]::new(); $sec.SetOwner($sid); $sec.SetAccessRuleProtection($true,$false)
    $sec.AddAccessRule([Security.AccessControl.FileSystemAccessRule]::new($sid,'FullControl','ContainerInherit,ObjectInherit','None','Allow'))
    [IO.FileSystemAclExtensions]::Create([IO.DirectoryInfo]::new($dir),$sec); $owned=$true; CheckOwned
    $env:PI_SCRATCH_DIR=$scratch; $env:WCX_SPACE_TRIAL_RUN="$RunId"; $env:TEMP=$dir; $env:TMP=$dir; $env:SQLITE_TMPDIR=$dir
    $stage='snapshot'; [IO.File]::Move($permit,$spent); Note 'stage=snapshot'
    & $exe $dir 2>$null | ForEach-Object { Note ([string]$_) }; if ($LASTEXITCODE -ne 0 -or ![IO.File]::Exists((Join-Path $dir 'snapshot.db'))) { throw 'no snapshot' }
    $stage='measurement'; CheckOwned; Note 'stage=measurement'
    & $python -I -B -u $measure $dir 2>$null | ForEach-Object { Note ([string]$_) }; if ($LASTEXITCODE -ne 0) { throw 'measurement failed' }
    $rc=0
} catch { Note "failed_stage=$stage worker_line=$($_.InvocationInfo.ScriptLineNumber)" } finally {
    if ($owned) { try {
        CheckOwned
        foreach ($entry in [IO.Directory]::EnumerateFileSystemEntries($dir)) {
            $attr=[IO.File]::GetAttributes($entry); if (($attr -band [IO.FileAttributes]::Directory) -or ($attr -band [IO.FileAttributes]::ReparsePoint)) {throw 'unexpected entry'}
            [IO.File]::Delete($entry)
        }
        [IO.Directory]::Delete($dir,$false); if ([IO.Directory]::Exists($dir)) {throw 'not removed'}; Note 'cleanup_verified=1'
    } catch { $rc=3; Note 'cleanup_verified=0' } }
    Note "worker_exit=$rc"; if ($log) {$log.Dispose()}
}
exit $rc

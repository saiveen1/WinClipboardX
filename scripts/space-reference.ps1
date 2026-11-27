# Owner-authorized retained reference worker. Never print paths or exception details.
param(
    [Parameter(Mandatory)][ValidateSet('Create','Verify','Measure')][string]$Action,
    [Parameter(Mandatory)][string]$SessionScratch,
    [Parameter(Mandatory)][guid]$RunId
)
$ErrorActionPreference='Stop'
$ProgressPreference='SilentlyContinue'
$ownedWork=$false; $ownedParent=$false; $ownedConfig=$false; $ownedTemp=$false; $published=$false; $validReference=$false; $checkedBefore=$false
$rc=1; $outputLines=@(); $sid=[Security.Principal.WindowsIdentity]::GetCurrent().User
function Full([string]$p) { [IO.Path]::TrimEndingDirectorySeparator([IO.Path]::GetFullPath($p)) }
function Under([string]$p,[string]$root) { $p -eq $root -or $p.StartsWith($root+'\',[StringComparison]::OrdinalIgnoreCase) }
function Distinct([string]$a,[string]$b) { if ((Under $a $b) -or (Under $b $a)) { throw 'overlap' } }
function Plain([string]$p) { for ($d=[IO.DirectoryInfo]::new($p); $null -ne $d; $d=$d.Parent) { if (!$d.Exists -or ($d.Attributes -band [IO.FileAttributes]::ReparsePoint)) { throw 'not plain' } } }
function ActiveRoot {
    $local=[Environment]::GetFolderPath('LocalApplicationData'); $boot=Join-Path $local 'WinClipboardX.bootstrap.json'; $data=Join-Path $local 'WinClipboardX'
    if ([IO.File]::Exists($boot)) { $c=[IO.File]::ReadAllText($boot) | ConvertFrom-Json; if ($null -ne $c.active_data_root) { $data=$c.active_data_root } }
    if (![IO.Path]::IsPathFullyQualified($data)) { throw 'ambiguous' }; $data=Full $data; Plain $data; $data
}
function PrivateAcl($p) {
    $acl=Get-Acl -LiteralPath $p
    if (!$acl.AreAccessRulesProtected -or !$acl.GetOwner([Security.Principal.SecurityIdentifier]).Equals($sid)) { throw 'acl' }
    $rules=@($acl.GetAccessRules($true,$true,[Security.Principal.SecurityIdentifier]))
    if ($rules.Count -ne 1 -or !$rules[0].IdentityReference.Equals($sid) -or $rules[0].AccessControlType -ne 'Allow' -or $rules[0].FileSystemRights -ne 'FullControl') { throw 'access' }
}
function DirectorySecurity {
    $sec=[Security.AccessControl.DirectorySecurity]::new(); $sec.SetOwner($sid); $sec.SetAccessRuleProtection($true,$false)
    $sec.AddAccessRule([Security.AccessControl.FileSystemAccessRule]::new($sid,'FullControl','ContainerInherit,ObjectInherit','None','Allow')); $sec
}
function NewPrivateDirectory([string]$p) {
    if ([IO.File]::Exists($p) -or [IO.Directory]::Exists($p)) { throw 'exists' }
    [IO.FileSystemAclExtensions]::Create([IO.DirectoryInfo]::new($p),(DirectorySecurity)) | Out-Null
    Plain $p; PrivateAcl $p
}
function ProtectFile([string]$p) {
    $sec=[Security.AccessControl.FileSecurity]::new(); $sec.SetOwner($sid); $sec.SetAccessRuleProtection($true,$false)
    $sec.AddAccessRule([Security.AccessControl.FileSystemAccessRule]::new($sid,'FullControl','Allow'))
    [IO.FileSystemAclExtensions]::SetAccessControl([IO.FileInfo]::new($p),$sec); PrivateAcl $p
}
function NoSyncOrGit([string]$p) {
    for ($d=[IO.DirectoryInfo]::new($p); $null -ne $d; $d=$d.Parent) { if (Test-Path -LiteralPath (Join-Path $d.FullName '.git')) { throw 'git' } }
    foreach ($r in @($env:OneDrive,$env:OneDriveCommercial,$env:OneDriveConsumer)) { if ($r) { Distinct $p (Full $r) } }
}
function CheckFile([string]$p) {
    $f=[IO.FileInfo]::new($p); $f.Refresh()
    if (!$f.Exists -or ($f.Attributes -band ([IO.FileAttributes]::Directory -bor [IO.FileAttributes]::ReparsePoint)) -or [ReferenceFileCheck]::Links($p) -ne 1) { throw 'file' }
}
function NoSidecars([string]$p) { foreach ($s in @('-wal','-shm','-journal')) { if (Test-Path -LiteralPath ($p+$s)) { throw 'sidecar' } } }
function CheckRoot {
    Plain $root; PrivateAcl $root; Distinct $root $repo; Distinct $root $scratch; Distinct $root (ActiveRoot); NoSyncOrGit $root
}
function CheckReference {
    CheckRoot; CheckFile $config; PrivateAcl $config
    $cfg=[IO.File]::ReadAllText($config) | ConvertFrom-Json
    $names=@($cfg.PSObject.Properties.Name | Sort-Object)
    if (($names -join ',') -cne 'hash,path,size,version' -or $cfg.version -ne 1 -or $cfg.path -cne $reference -or $cfg.hash -cnotmatch '^[A-F0-9]{64}$' -or $cfg.size -isnot [long] -or $cfg.size -le 0) { throw 'config' }
    CheckFile $reference; PrivateAcl $reference; NoSidecars $reference
    $f=[IO.FileInfo]::new($reference)
    if (!(($f.Attributes -band [IO.FileAttributes]::ReadOnly)) -or $f.Length -ne $cfg.size -or (Get-FileHash -LiteralPath $reference -Algorithm SHA256).Hash -cne $cfg.hash) { throw 'identity' }
    $cfg
}
function CleanupDirectory([string]$p,[string]$parent) {
    if ((Full ([IO.Directory]::GetParent($p).FullName)) -ne $parent) { throw 'parent' }
    Plain $p; PrivateAcl $p; Distinct $p (ActiveRoot); Distinct $p $root; Distinct $p $repo
    foreach ($entry in [IO.Directory]::EnumerateFileSystemEntries($p)) {
        $attr=[IO.File]::GetAttributes($entry)
        if ($attr -band [IO.FileAttributes]::ReparsePoint) { throw 'reparse' }
        if ($attr -band [IO.FileAttributes]::Directory) { CleanupDirectory $entry $p }
        else { CheckFile $entry; [IO.File]::SetAttributes($entry,[IO.FileAttributes]::Normal); [IO.File]::Delete($entry) }
    }
    [IO.Directory]::Delete($p,$false)
}
try {
    Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;
public static class ReferenceFileCheck {
    [StructLayout(LayoutKind.Sequential)] struct Info { public uint Attributes, CreationLow, CreationHigh, AccessLow, AccessHigh, WriteLow, WriteHigh, Volume, SizeHigh, SizeLow, NumberOfLinks, IndexHigh, IndexLow; }
    [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)] static extern SafeFileHandle CreateFile(string p, uint access, uint share, IntPtr security, uint disposition, uint flags, IntPtr template);
    [DllImport("kernel32.dll", SetLastError=true)] static extern bool GetFileInformationByHandle(SafeFileHandle h, out Info i);
    public static uint Links(string p) { using (var h=CreateFile(p,0,7,IntPtr.Zero,3,0x00200000,IntPtr.Zero)) { Info i; if (h.IsInvalid || !GetFileInformationByHandle(h,out i)) throw new Win32Exception(); if ((i.Attributes & 0x410)!=0) throw new InvalidOperationException(); return i.NumberOfLinks; } }
}
'@
    $scratch=Full $SessionScratch; $repo=Full (Split-Path -Parent $PSScriptRoot); $data=ActiveRoot
    if ([IO.Path]::GetFileName((Split-Path -Parent $scratch)) -ne 'scratch' -or [IO.Path]::GetFileName($scratch) -notmatch '^[a-fA-F0-9-]{36}$') { throw 'session' }
    Plain $scratch; Distinct $scratch $repo; Distinct $scratch $data; NoSyncOrGit $scratch
    $drive=[IO.DriveInfo]::new([IO.Path]::GetPathRoot($scratch)); if ($drive.DriveType -ne 'Fixed' -or $drive.DriveFormat -ne 'NTFS' -or $drive.AvailableFreeSpace -lt 3GB) { throw 'volume' }
    $local=Full ([Environment]::GetFolderPath('LocalApplicationData')); Plain $local
    $root=Join-Path $local 'WinClipboardX-Space-Reference-Research'; $root=Full $root
    Distinct $root $repo; Distinct $root $scratch; Distinct $root $data; NoSyncOrGit $root
    $rd=[IO.DriveInfo]::new([IO.Path]::GetPathRoot($root)); if ($rd.DriveType -ne 'Fixed' -or $rd.DriveFormat -ne 'NTFS' -or $rd.AvailableFreeSpace -lt 3GB) { throw 'volume' }
    if (![IO.Directory]::Exists($root)) { if ($Action -ne 'Create') { throw 'no reference' }; NewPrivateDirectory $root }
    CheckRoot
    $config=Join-Path $root 'reference.json'; $reference=Join-Path $root 'reference.db'
    if ($Action -eq 'Create') {
        if ((Test-Path -LiteralPath $config) -or (Test-Path -LiteralPath $reference)) { throw 'exists' }
        $permit=Join-Path $scratch "reference-create-$RunId.once"; $spent=Join-Path $scratch "reference-create-$RunId.spent"
        CheckFile $permit; if ([IO.File]::ReadAllText($permit).Trim() -cne "$RunId") { throw 'grant' }
        $exe=Join-Path $scratch 'space_trial_snapshot.exe'; CheckFile $exe
        if ((Get-FileHash -LiteralPath $exe -Algorithm SHA256).Hash -ine 'c58c424420bc239a67f5282b7226c5a5d16071c0713bc946a97c5c28d5686f39') { throw 'binary' }
        $fs=[IO.File]::Open($config,[IO.FileMode]::CreateNew,[IO.FileAccess]::Write,[IO.FileShare]::None); $ownedConfig=$true
        try { $bytes=[Text.Encoding]::UTF8.GetBytes((@{version=1;path=$reference;size=0;hash=''} | ConvertTo-Json -Compress)); $fs.Write($bytes,0,$bytes.Length); $fs.Flush($true) } finally { $fs.Dispose() }
        ProtectFile $config
        $parent=Join-Path $scratch "reference-parent-$RunId"; NewPrivateDirectory $parent; $ownedParent=$true
        $work=Join-Path $parent "space-trial-$RunId"; NewPrivateDirectory $work; $ownedWork=$true
        [IO.File]::Move($permit,$spent)
        $marker=[IO.File]::Open((Join-Path $parent 'space-priority.spent'),[IO.FileMode]::CreateNew,[IO.FileAccess]::Write,[IO.FileShare]::None); $marker.Dispose()
        $env:PI_SCRATCH_DIR=$parent; $env:WCX_SPACE_TRIAL_RUN="$RunId"; $env:TEMP=$work; $env:TMP=$work; $env:SQLITE_TMPDIR=$work
        'reference_stage=snapshot_started'
        $receipt=@(& $exe $work 2>$null); if ($LASTEXITCODE -ne 0 -or @($receipt | Where-Object { $_ -match '^history_count=\d+ favorite_count=\d+ distinct_source_count=\d+ main_pages=\d+ page_size=\d+ integrity=ok counts=match receipt=success$' }).Count -ne 1) { throw 'snapshot' }
        $receipt | Where-Object { $_ -cmatch '^history_count=\d+ favorite_count=\d+ distinct_source_count=\d+ main_pages=\d+ page_size=\d+ integrity=ok counts=match receipt=success$' }
        $snapshot=Join-Path $work 'snapshot.db'; CheckFile $snapshot; NoSidecars $snapshot; CheckRoot
        $hash=(Get-FileHash -LiteralPath $snapshot -Algorithm SHA256).Hash; $size=([IO.FileInfo]::new($snapshot)).Length
        $temp=Join-Path $root "reference-$RunId.tmp"; $src=[IO.File]::Open($snapshot,'Open','Read','Read'); try {
            $dst=[IO.File]::Open($temp,'CreateNew','Write','None'); $ownedTemp=$true
            try { $src.CopyTo($dst); $dst.Flush($true) } finally { $dst.Dispose() }
        } finally { $src.Dispose() }
        CheckFile $temp; if ((Get-FileHash -LiteralPath $temp -Algorithm SHA256).Hash -cne $hash -or ([IO.FileInfo]::new($temp)).Length -ne $size) { throw 'copy' }
        ProtectFile $temp; [IO.File]::SetAttributes($temp,[IO.FileAttributes]::ReadOnly)
        [IO.File]::Move($temp,$reference); $ownedTemp=$false; $published=$true
        $json=@{version=1;path=$reference;size=[long]$size;hash=$hash} | ConvertTo-Json -Compress
        [IO.File]::WriteAllText($config,$json,[Text.UTF8Encoding]::new($false)); $null=CheckReference; $validReference=$true
    } else {
        $before=CheckReference; $checkedBefore=$true
        if ($Action -eq 'Measure') {
            $work=Join-Path $scratch "reference-measure-$RunId"; NewPrivateDirectory $work; $ownedWork=$true
            Distinct $work $root; Distinct $work $data; NoSyncOrGit $work
            $python=(Get-Command python.exe -CommandType Application | Select-Object -First 1).Source
            $script=Join-Path $repo 'tools/space_index_disk_trial.py'; CheckFile $script
            $env:PI_SCRATCH_DIR=$scratch; $env:TEMP=$work; $env:TMP=$work; $env:SQLITE_TMPDIR=$work
            $complete=$false
            & $python -I -B -u $script $reference $work 2>$null | ForEach-Object {
                $obj=([string]$_) | ConvertFrom-Json -ErrorAction Stop
                if ($obj -isnot [pscustomobject]) { throw 'output' }
                if ($obj.event -ceq 'complete' -and $obj.verified -is [bool] -and $obj.verified) { $complete=$true }
                [string]$_ # The experiment emits only reviewed aggregate metrics and fixed labels.
            }
            if ($LASTEXITCODE -ne 0 -or !$complete) { throw 'measure' }
        }
        $after=CheckReference
        if ($before.path -cne $after.path -or $before.hash -cne $after.hash -or $before.size -ne $after.size) { throw 'changed' }
    }
    $rc=0
} catch { $rc=1; "reference_failure_line=$($_.InvocationInfo.ScriptLineNumber)" } finally {
    try {
        if ($ownedWork) { $workParent=if ($ownedParent) { $parent } else { $scratch }; CleanupDirectory $work $workParent; $ownedWork=$false }
        if ($ownedParent) { CleanupDirectory $parent $scratch; $ownedParent=$false }
        if (($Action -in 'Create','Measure') -and $rc -eq 0) { 'reference_work_cleanup=1' }
    } catch { $rc=2; 'reference_work_cleanup=0' }
    if ($checkedBefore) { try { $final=CheckReference; if ($before.path -cne $final.path -or $before.hash -cne $final.hash -or $before.size -ne $final.size) { throw 'changed' } } catch { $rc=2 } }
    if ($rc -ne 0 -and $Action -eq 'Create' -and !$validReference) {
        try {
            CheckRoot
            if ($ownedTemp -and (Test-Path -LiteralPath $temp)) { CheckFile $temp; [IO.File]::SetAttributes($temp,[IO.FileAttributes]::Normal); [IO.File]::Delete($temp) }
            if ($published) { CheckFile $reference; [IO.File]::SetAttributes($reference,[IO.FileAttributes]::Normal); [IO.File]::Delete($reference) }
            if ($ownedConfig) { CheckFile $config; [IO.File]::Delete($config) }
        } catch { $rc=2 }
    }
}
if ($rc -eq 0) {
    switch ($Action) {
        'Create' { 'reference_created=1' }
        'Verify' { 'reference_verified=1' }
        'Measure' { 'reference_measure_verified=1' }
    }
} else { 'reference_worker_failed=1' }
exit $rc

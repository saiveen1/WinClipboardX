#requires -Version 7.0
[CmdletBinding(DefaultParameterSetName='Start')]
param([Parameter(Mandatory)][guid]$OperationId,
      [Parameter(Mandatory,ParameterSetName='Start')][string]$PackageId,
      [Parameter(Mandatory,ParameterSetName='Start')][string]$ExeSha256,
      [Parameter(ParameterSetName='Start')][guid]$ExistingRollbackId,
      [Parameter(Mandatory,ParameterSetName='Worker')][switch]$Worker)
$ErrorActionPreference='Stop'; $root=Split-Path -Parent $PSScriptRoot; $id=$OperationId.ToString('N')
$run=Join-Path $root "out/operations/$id"; $request=Join-Path $run 'request.json'; $receipt=Join-Path $run 'launcher-result.txt'
if ($Worker) {
    $status=1
    try {
        $r=Get-Content -Raw -LiteralPath $request | ConvertFrom-Json
        $options=@{OperationId=$OperationId;PackageId=$r.package;ExeSha256=$r.sha256}
        if($r.rollback){$options.ExistingRollbackId=[guid]$r.rollback}
        & (Join-Path $PSScriptRoot 'upgrade-current-store.ps1') @options
        $status=$LASTEXITCODE
    } catch {
        [IO.File]::WriteAllText((Join-Path $run 'launcher-error.txt'),("{0} line={1} id={2}" -f $_.Exception.GetType().Name,$_.InvocationInfo.ScriptLineNumber,$_.FullyQualifiedErrorId))
    }
    [IO.File]::WriteAllText($receipt,[string]$status); exit $status
}
if ([IO.Directory]::Exists($run)) { throw 'Operation already has effects or receipts; reconcile before any retry.' }
[void][IO.Directory]::CreateDirectory($run)
$options=@{package=$PackageId;sha256=$ExeSha256}
if($PSBoundParameters.ContainsKey('ExistingRollbackId')){if ($ExistingRollbackId -eq [guid]::Empty){throw 'Invalid rollback identifier'};$options.rollback=$ExistingRollbackId.ToString('N')}
$writer=[IO.StreamWriter]::new([IO.File]::Open($request,'CreateNew','Write','None'));try{$writer.Write(($options|ConvertTo-Json -Compress))}finally{$writer.Dispose()}
$cmd='"{0}" -NoLogo -NoProfile -NonInteractive -File "{1}" -OperationId {2} -Worker' -f (Join-Path $PSHOME pwsh.exe),$PSCommandPath,$OperationId
$startup=New-CimInstance -ClassName Win32_ProcessStartup -ClientOnly -Property @{ShowWindow=[uint16]0;CreateFlags=[uint32]16}
$x=Invoke-CimMethod -ClassName Win32_Process -MethodName Create -Arguments @{CommandLine=$cmd;CurrentDirectory=$root;ProcessStartupInformation=$startup}
if ($x.ReturnValue -ne 0){throw 'WMI rejected the request'}
Write-Output "operation=$id worker_pid=$($x.ProcessId)"
$p=Get-Process -Id $x.ProcessId -ErrorAction SilentlyContinue
if($p){$null=$p.Handle;if(!$p.WaitForExit(240000)){throw 'Observation deadline; do not restart worker.'}}
if(Test-Path -LiteralPath (Join-Path $run 'launcher-error.txt')){Get-Content -LiteralPath (Join-Path $run 'launcher-error.txt')}
if(Test-Path -LiteralPath (Join-Path $run 'run.log')){Get-Content -LiteralPath (Join-Path $run 'run.log') -Tail 32}
if(![IO.File]::Exists($receipt)){throw 'Missing WMI worker receipt; do not replay.'}
$code=[int][IO.File]::ReadAllText($receipt); if($p -and $p.ExitCode -ne $code){throw 'Worker exit mismatch'};exit $code

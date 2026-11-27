#requires -Version 7.0
param(
    [Parameter(Mandatory)][ValidateSet('debug','release')][string]$Preset,
    [Parameter(Mandatory)][string]$Target,
    [scriptblock]$AfterBuild,
    [scriptblock]$FinalizeBuild
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'build-profile.ps1')
$root = Split-Path -Parent $PSScriptRoot
$buildDir = "W:\out\build\local\$Preset"
$started = [datetime]::UtcNow
$timer = [Diagnostics.Stopwatch]::StartNew()
$setupProcess = [Diagnostics.Process]::GetCurrentProcess()
$initialCpu = $setupProcess.TotalProcessorTime
$runDir = Join-Path $root ('out/build-metrics/{0:yyyyMMdd-HHmmss}-{1}' -f $started, [guid]::NewGuid().ToString('N'))
$null = [IO.Directory]::CreateDirectory($runDir)
$previousComspec, $previousPath, $previousMetrics = $env:COMSPEC, $env:PATH, $env:WINCLIPBOARDX_BUILD_METRICS_DIR
$mapped = $pushed = $false
$setup = $null
$status = 'failed'

function Get-BuildSetup {
    $setupProcess.Refresh()
    @{SetupMs=$timer.Elapsed.TotalMilliseconds; SetupHostCpuMs=($setupProcess.TotalProcessorTime - $initialCpu).TotalMilliseconds;
      SetupHostWorkingSetBytes=$setupProcess.WorkingSet64}
}

function Invoke-BuildCommand([string]$Stage, [string]$Program, [string[]]$Arguments) {
    Write-Host "[build] $Stage"
    & $meter $Stage $Program @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Stage failed (exit $LASTEXITCODE): $Program" }
}

try {
    try {
        Write-Host "[build] $Preset/$Target metrics=$runDir"
        # FetchContent rejects '#' in paths. Never borrow or remove an occupied drive.
        if (Get-PSDrive -Name W -ErrorAction SilentlyContinue) { throw 'W: is already in use; build cancelled.' }
        & subst.exe W: $root
        if ($LASTEXITCODE -ne 0) { throw 'Cannot map W: to this checkout.' }
        $mapped = $true
        Push-Location -LiteralPath 'W:\'
        $pushed = $true
        $presets = Get-Content -Raw -LiteralPath CMakePresets.json | ConvertFrom-Json
        $compiler = ($presets.configurePresets | Where-Object name -eq $Preset).cacheVariables.CMAKE_CXX_COMPILER
        $compiler = (Get-Command $compiler -CommandType Application -ErrorAction Stop | Select-Object -First 1).Source
        $env:PATH = "$(Split-Path -Parent $compiler);$previousPath"
        $cmake = (Get-Command cmake.exe -CommandType Application | Select-Object -First 1).Source
        $meter = 'W:\out\tools\build_meter.exe'
        $wrapper = 'W:\out\tools\cmd_no_autorun.exe'
        $null = [IO.Directory]::CreateDirectory('W:\out\tools')
        $env:WINCLIPBOARDX_BUILD_METRICS_DIR = $runDir
        foreach ($tool in 'build_meter','cmd_no_autorun') {
            $source = "W:\tools\$tool.cpp"
            $exe = "W:\out\tools\$tool.exe"
            if ([IO.File]::Exists($exe) -and [IO.File]::GetLastWriteTimeUtc($exe) -ge [IO.File]::GetLastWriteTimeUtc($source)) { continue }
            # Publish only after a successful compile; a failed rebuild must not poison the cache.
            $temp = "$exe.new.exe"
            try {
                if ($tool -eq 'build_meter') {
                    & $compiler -std=c++17 -municode -static $source -o $temp
                    if ($LASTEXITCODE -ne 0) { throw "Cannot bootstrap build meter (exit $LASTEXITCODE)." }
                } else { Invoke-BuildCommand 'bootstrap-wrapper' $compiler @('-std=c++17', $source, '-o', $temp) }
                [IO.File]::Move($temp, $exe, $true)
            } finally { [IO.File]::Delete($temp) }
        }
        $env:COMSPEC = $wrapper
        $setup = Get-BuildSetup

        $stamp = Join-Path $buildDir 'wcx-preset.sha256'
        $presetHash = (Get-FileHash -LiteralPath CMakePresets.json).Hash
        $rules = Join-Path $buildDir 'CMakeFiles/rules.ninja'
        $manifest = Join-Path $buildDir 'build.ninja'
        if (![IO.File]::Exists($stamp) -or [IO.File]::ReadAllText($stamp) -cne $presetHash -or
            ![IO.File]::Exists((Join-Path $buildDir 'CMakeCache.txt')) -or ![IO.File]::Exists($manifest) -or ![IO.File]::Exists($rules)) {
            Invoke-BuildCommand configure $cmake @('--preset', $Preset, '-DCMAKE_CXX_COMPILER_WORKS=TRUE', '-DWINCLIPBOARDX_BUILD_METER:FILEPATH=W:/out/tools/build_meter.exe')
            [IO.File]::WriteAllText($stamp, $presetHash)
        } else {
            # Let Ninja check all CMake inputs AND glob membership before patching regenerated rules.
            Invoke-BuildCommand manifest $cmake @('--build', '--preset', $Preset, '--target', 'build.ninja')
        }
        foreach ($file in $manifest, $rules) {
            $content = [IO.File]::ReadAllText($file)
            $patched = $content.Replace('C:\Windows\system32\cmd.exe', $wrapper, [StringComparison]::OrdinalIgnoreCase)
            if ($content -cne $patched) { [IO.File]::WriteAllText($file, $patched) }
        }
        Invoke-BuildCommand build $cmake @('--build', '--preset', $Preset, '--target', $Target)
        if ($FinalizeBuild) { & $FinalizeBuild $buildDir }
        $status = 'ok'
    } finally {
        if (-not $setup) { $setup = Get-BuildSetup }
        try {
            Write-BuildProfile -Directory $runDir -Preset $Preset -Target $Target -StartedUtc $started -ElapsedMs $timer.Elapsed.TotalMilliseconds @setup -Status $status
        } catch {
            if ($status -eq 'ok') { throw }
            Write-Warning "Could not finalize failed build profile in ${runDir}: $_"
        }
    }
    # Checks keep the toolchain and drive, but do not contribute time or I/O to the build report.
    $env:WINCLIPBOARDX_BUILD_METRICS_DIR = $previousMetrics
    if ($AfterBuild) { & $AfterBuild $buildDir }
} finally {
    $setupProcess.Dispose()
    if ($pushed) { Pop-Location }
    $env:COMSPEC, $env:PATH, $env:WINCLIPBOARDX_BUILD_METRICS_DIR = $previousComspec, $previousPath, $previousMetrics
    if ($mapped) {
        & subst.exe W: /D
        if ($LASTEXITCODE -ne 0) { throw 'Failed to release the temporary W: mapping.' }
    }
}

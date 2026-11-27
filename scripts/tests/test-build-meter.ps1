#requires -Version 7.0
param([string]$Compiler, [switch]$FixturesOnly, [string]$Filter, [string]$SourceFile)
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $false

if (!$FixturesOnly) {
    if (!$env:PI_SCRATCH_DIR) { throw 'Set PI_SCRATCH_DIR to the session scratch directory.' }
    if (!$Compiler) { $Compiler = (Get-Command g++.exe -CommandType Application | Select-Object -First 1).Source }
    $Compiler = (Resolve-Path -LiteralPath $Compiler).Path
    $repo = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../..')).Path
    $source = Join-Path $repo 'tools/build_meter.cpp'
    $root = Join-Path $env:PI_SCRATCH_DIR ('wcx meter ' + [guid]::NewGuid())
    $scripts = Join-Path $root 'scripts'
    $null = New-Item -ItemType Directory -Path $scripts
    $launcher = Join-Path $scripts 'run-check.ps1'
    # Use the existing WMI launcher with only this fixture in its isolated scripts directory.
    Copy-Item -LiteralPath (Join-Path $repo 'scripts/run-check.ps1') -Destination $launcher
    Copy-Item -LiteralPath $PSCommandPath -Destination (Join-Path $scripts 'test-debug.ps1')
    Write-Host "[build-meter fixture] $root"
    & (Join-Path $PSHOME 'pwsh.exe') -NoProfile -NonInteractive -File $launcher Regression -Filter $source -SourceFile $Compiler
    if ($LASTEXITCODE -ne 0) { throw "Build meter fixture failed; see logs under $root." }
    Remove-Item -LiteralPath $root -Recurse -Force
    return
}
if ((Split-Path -Leaf $PSCommandPath) -cne 'test-debug.ps1') { throw 'Fixture worker must run from the isolated launcher.' }

$meter = Join-Path $PSScriptRoot 'build meter.exe'
& $SourceFile -std=c++17 -municode -static -Wall -Wextra -Werror $Filter -o $meter
if ($LASTEXITCODE -ne 0) { throw 'Standalone meter compilation failed.' }
Write-Output '[build-meter fixture] meter compiled'

@'
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>

int wmain(int argc, wchar_t** argv) {
    if (argc == 2 && !std::wcscmp(argv[1], L"tree")) {
        HANDLE self = GetCurrentProcess(), gate;
        if (!DuplicateHandle(self, self, self, &gate, SYNCHRONIZE, TRUE, 0)) return 5;
        auto command = L"\".\\probe fixture.exe\" " + std::to_wstring(reinterpret_cast<ULONG_PTR>(gate));
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION child{};
        if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &startup, &child)) return 6;
        CloseHandle(child.hThread);
        CloseHandle(child.hProcess);
        ExitProcess(0xc0000022u);
    }
    if (argc == 2) {
        // The descendant's allocations and writes happen only after the direct child exits.
        auto gate = reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(std::wcstoull(argv[1], nullptr, 10)));
        if (WaitForSingleObject(gate, 3000) != WAIT_OBJECT_0) return 7;
        void* bytes = VirtualAlloc(nullptr, 8 * 1024 * 1024, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        HANDLE file = CreateFileW(L"descendant.bin", GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        DWORD written;
        return !bytes || file == INVALID_HANDLE_VALUE || !WriteFile(file, bytes, 1024 * 1024, &written, nullptr);
    }
    if (argc != 6 || *argv[1] || std::wcscmp(argv[2], L"space value") ||
        std::wcscmp(argv[3], L"a\"b") || std::wcscmp(argv[4], L"slash\\") ||
        std::wcscmp(argv[5], L"@arg file.rsp") ||
        !std::wcsstr(GetCommandLineW(), LR"(  "" "space value" a\"b "slash\\" @"arg file.rsp")")) return 2;
    char input[32];
    if (!std::fgets(input, sizeof(input), stdin) || std::strcmp(input, "stdin token\n")) return 3;
    wchar_t value[16];
    if (GetEnvironmentVariableW(L"WCX_METER_FIXTURE", value, 16) != 3 || std::wcscmp(value, L"yes") ||
        GetFileAttributesW(L"probe.cpp") == INVALID_FILE_ATTRIBUTES) return 4;
    std::puts("child stdout");
    std::fputs("child stderr\n", stderr);
    return 37;
}
'@ | Set-Content -LiteralPath (Join-Path $PSScriptRoot 'probe.cpp')
Set-Content -LiteralPath (Join-Path $PSScriptRoot 'args file.rsp') -Value '-std=c++17 -municode -static probe.cpp'
$probe = Join-Path $PSScriptRoot 'probe fixture.exe'
$metrics = Join-Path $PSScriptRoot 'measures 雪'
$null = New-Item -ItemType Directory -Path $metrics

function Invoke-Meter([string]$arguments, [string]$directory, [string]$inputLine) {
    $start = [Diagnostics.ProcessStartInfo]::new($meter, $arguments)
    $start.WorkingDirectory = $PSScriptRoot
    $start.UseShellExecute = $false
    $start.RedirectStandardInput = $start.RedirectStandardOutput = $start.RedirectStandardError = $true
    if ($directory) { $start.Environment['WINCLIPBOARDX_BUILD_METRICS_DIR'] = $directory }
    else { $null = $start.Environment.Remove('WINCLIPBOARDX_BUILD_METRICS_DIR') }
    $start.Environment['WCX_METER_FIXTURE'] = 'yes'
    $process = [Diagnostics.Process]::Start($start)
    try {
        $stdout = $process.StandardOutput.ReadToEndAsync()
        $stderr = $process.StandardError.ReadToEndAsync()
        if ($inputLine) { $process.StandardInput.WriteLine($inputLine) }
        $process.StandardInput.Close()
        if (!$process.WaitForExit(8000)) {
            $process.Kill($true) # only the owned synthetic invocation
            throw 'Build meter fixture deadline reached.'
        }
        return @{ ExitCode=$process.ExitCode; Out=$stdout.GetAwaiter().GetResult(); Err=$stderr.GetAwaiter().GetResult() }
    } finally { $process.Dispose() }
}

$result = Invoke-Meter ('"compile 雪" "{0}" @"args file.rsp" -o "{1}"' -f $SourceFile, $probe) $metrics
if ($result.ExitCode -ne 0) { throw "Metered compiler failed: $($result.Err)" }
Write-Output '[build-meter fixture] response-file compilation completed'
$raw = 'run "{0}"  "" "space value" a\"b "slash\\" @"arg file.rsp"' -f $probe
$missing = Join-Path $metrics 'missing'
foreach ($dir in @('', $metrics, $missing)) {
    $result = Invoke-Meter $raw $dir 'stdin token'
    if ($result.ExitCode -ne 37 -or $result.Out.Trim() -cne 'child stdout' -or $result.Err -cnotmatch 'child stderr' -or
        $result.Err.Contains('publish metrics record failed') -ne ($dir -eq $missing)) {
        throw "Unexpected pass-through, child status or persistence diagnostic (exit=$($result.ExitCode)): $($result.Err)"
    }
}
$result = Invoke-Meter ('tree "{0}" tree' -f $probe) $metrics
if ($result.ExitCode -ne [int]0xc0000022 -or !(Test-Path -LiteralPath (Join-Path $PSScriptRoot 'descendant.bin'))) {
    throw "The descendant was not measured to completion or the DWORD exit was changed (exit=$($result.ExitCode))."
}
$result = Invoke-Meter ('denied "{0}" --version' -f $SourceFile) $missing
if ($result.ExitCode -ne 125 -or !$result.Err.Contains('publish metrics record failed')) {
    throw 'A metrics write failure did not fail an otherwise successful invocation.'
}

$files = @(Get-ChildItem -LiteralPath $metrics -File)
if ($files.Count -ne 3 -or @($files | Where-Object Name -CNotMatch '^edge-\d+-\d+\.json$').Count) {
    throw 'Expected exactly three published JSON files and no temporaries.'
}
$events = $files | ForEach-Object { Get-Content -LiteralPath $_.FullName -Raw | ConvertFrom-Json }
$compile = $events | Where-Object stage -CEQ 'compile 雪'
$run = $events | Where-Object stage -CEQ 'run'
$tree = $events | Where-Object stage -CEQ 'tree'
if (!$tree -or $tree.exitCode -ne 3221225506 -or $tree.peakCommitBytes -lt 8MB -or $tree.writeBytes -lt 1MB) {
    throw 'Expected the direct child DWORD exit and the surviving descendant commit and write bytes.'
}
if (!$compile -or !$run -or $compile.output -cne 'probe fixture.exe' -or $run.output -cne '' -or
    $compile.exitCode -ne 0 -or $run.exitCode -ne 37 -or $compile.cpuMs -le 0 -or
    $compile.peakCommitBytes -le 0 -or $compile.readBytes -le 0 -or $compile.writeBytes -le 0 -or
    $compile.startMs -ge $compile.endMs -or $compile.endMs -gt $run.startMs -or $run.startMs -ge $run.endMs) {
    throw 'Invalid build meter accounting, paths, exit codes or shared-clock timestamps.'
}
'[fixtures] PASS; executed=6; passed=6; failed=0'

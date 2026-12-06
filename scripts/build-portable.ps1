#requires -Version 7.0
param([ValidateNotNullOrEmpty()][string]$ReleaseTag, [ValidateNotNullOrEmpty()][string]$OutputDirectory)
$ErrorActionPreference = 'Stop'
if (-not $IsWindows) { throw 'Portable release packaging requires Windows.' }
$root = Split-Path -Parent $PSScriptRoot
$expected = & (Join-Path $PSScriptRoot 'get-portable-version.ps1') -ReleaseTag $ReleaseTag
if ($OutputDirectory) {
    $run = [IO.Path]::GetFullPath($OutputDirectory)
    $stage = Join-Path $run 'staging'
    if (Test-Path -LiteralPath $run) { throw 'Portable run directory already exists.' }
    $null = [IO.Directory]::CreateDirectory($stage)
    & (Join-Path $PSScriptRoot 'build-release.ps1') -InstallPrefix $stage
    $app = Join-Path $stage 'WinClipboardX.exe'
    $items = @(Get-ChildItem -LiteralPath $stage -Force -Recurse)
    if ($items.Count -ne 1 -or $items[0].PSIsContainer -or $items[0].Name -cne 'WinClipboardX.exe') {
        throw 'Release must contain only WinClipboardX.exe.'
    }
} else {
    $run = Join-Path $root 'out/release'
    & (Join-Path $PSScriptRoot 'build-release.ps1') -BuildOnly
    $app = Join-Path $root 'out/build/local/release/WinClipboardX.exe'
}
$version = [Diagnostics.FileVersionInfo]::GetVersionInfo($app)
$fixedFile = $version.FileMajorPart, $version.FileMinorPart, $version.FileBuildPart, $version.FilePrivatePart -join '.'
$fixedProduct = $version.ProductMajorPart, $version.ProductMinorPart, $version.ProductBuildPart, $version.ProductPrivatePart -join '.'
if ($version.FileVersion -cne $expected -or $version.ProductVersion -cne $expected -or
    $fixedFile -cne $expected -or $fixedProduct -cne $expected) {
    throw "Executable file and product versions must both match $expected."
}
$cache = Join-Path $root 'out/build/local/release/CMakeCache.txt'
$entry = Select-String -LiteralPath $cache -Pattern '^CMAKE_OBJDUMP:FILEPATH=(.+)$'
if (-not $entry) { throw 'No configured objdump.' }
$objdump = $entry.Matches[0].Groups[1].Value
foreach ($binary in @($app)) {
    $header = & $objdump -f $binary
    if ($LASTEXITCODE -ne 0 -or ($header -join "`n") -notmatch 'file format pei-x86-64' -or
        ($header -join "`n") -notmatch 'architecture:\s*i386:x86-64') { throw "Not an x64 PE binary: $binary" }
    $details = & $objdump -p $binary
    if ($LASTEXITCODE -ne 0) { throw "Cannot inspect imports: $binary" }
    $imports = @($details | Select-String 'DLL Name:\s*(\S+)' | ForEach-Object { $_.Matches[0].Groups[1].Value })
    if (-not $imports) { throw "No imports reported for $binary" }
    foreach ($import in $imports) {
        if ($import -notmatch '^[a-zA-Z0-9_.-]+\.dll$') { throw "Invalid import name: $import" }
        if ($import -match '(?i)(zstd|^(lib)?(gcc|stdc\+\+|winpthread|pthread|gomp|atomic|ssp|quadmath))') {
            throw "Forbidden zstd or MinGW import $import in $binary"
        }
        if ($import -match '^(?i:api-ms-win-|ext-ms-win-)' -or
            [IO.File]::Exists((Join-Path $env:SystemRoot "System32/$import"))) { continue }
        throw "Unresolved non-system import $import in $binary"
    }
}
# Map the executable as data/image resources only; this does not execute its code.
Add-Type -TypeDefinition @'
using System;
using System.IO;
using System.Runtime.InteropServices;

public static class PortableResourceVerifier {
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, ExactSpelling = true, SetLastError = true)]
    private static extern IntPtr LoadLibraryExW(string file, IntPtr reserved, uint flags);
    [DllImport("kernel32.dll", ExactSpelling = true, SetLastError = true)]
    private static extern IntPtr FindResourceW(IntPtr module, IntPtr name, IntPtr type);
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern uint SizeofResource(IntPtr module, IntPtr resource);
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern IntPtr LoadResource(IntPtr module, IntPtr resource);
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern IntPtr LockResource(IntPtr resource);
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool FreeLibrary(IntPtr module);

    public static void Verify(string exe, int id, string source) {
        IntPtr module = LoadLibraryExW(exe, IntPtr.Zero, 0x02 | 0x20);
        if (module == IntPtr.Zero) throw new System.ComponentModel.Win32Exception(Marshal.GetLastWin32Error());
        try {
            IntPtr resource = FindResourceW(module, (IntPtr)id, (IntPtr)10); // RT_RCDATA
            if (resource == IntPtr.Zero) throw new System.ComponentModel.Win32Exception(Marshal.GetLastWin32Error());
            uint size = SizeofResource(module, resource);
            byte[] expected = File.ReadAllBytes(source);
            if (size != expected.Length || size == 0) throw new InvalidDataException("Resource size mismatch: " + id);
            IntPtr loaded = LoadResource(module, resource);
            if (loaded == IntPtr.Zero) throw new System.ComponentModel.Win32Exception(Marshal.GetLastWin32Error());
            IntPtr data = LockResource(loaded);
            if (data == IntPtr.Zero) throw new InvalidDataException("Cannot lock resource: " + id);
            byte[] actual = new byte[expected.Length];
            Marshal.Copy(data, actual, 0, actual.Length);
            for (int i = 0; i < actual.Length; i++)
                if (actual[i] != expected[i]) throw new InvalidDataException("Resource bytes mismatch: " + id);
        } finally { FreeLibrary(module); }
    }
}
'@
[PortableResourceVerifier]::Verify($app, 401, (Join-Path $root 'resources/licenses/zstd-LICENSE.txt'))
[PortableResourceVerifier]::Verify($app, 402, (Join-Path $root 'resources/UPGRADE.txt'))
[PortableResourceVerifier]::Verify($app, 403, (Join-Path $root 'LICENSE'))
[PortableResourceVerifier]::Verify($app, 404, (Join-Path $root 'resources/licenses/nlohmann-json-LICENSE.txt'))
$report = Join-Path $run 'report.json'
$hash = (Get-FileHash -LiteralPath $app -Algorithm SHA256).Hash
if (!$OutputDirectory) {
    $null = [IO.Directory]::CreateDirectory($run)
    $daily = Join-Path $run 'WinClipboardX.exe'
    [IO.File]::Move($app, $daily, $true)
    $app = $daily
}
[IO.File]::WriteAllText((Join-Path $run 'SHA256SUMS.txt'), ($hash.ToLowerInvariant() + " *WinClipboardX.exe`n"), [Text.Encoding]::ASCII)
@{version=$version.FileVersion; architecture='x64'; sha256=$hash; files=@('WinClipboardX.exe')} |
    ConvertTo-Json -Depth 4 | Set-Content -LiteralPath $report
Write-Output "PortableRelease verified: $app"
Write-Output "PortableRelease report: $report"

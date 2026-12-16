#requires -Version 7.0
# Only inert files below a newly created directory. No executable is run.
$ErrorActionPreference='Stop'
$scripts = Split-Path -Parent $PSScriptRoot
. (Join-Path $scripts 'compare-sources.ps1')
. (Join-Path $scripts 'compare-report.ps1')

function Assert-SourceFailure([string]$Message, [scriptblock]$Action) {
    try { $null = & $Action } catch {
        if ($_.Exception.Message -like "*$Message*") { return }
        throw
    }
    throw "Expected $Message."
}
$base = if ($env:PI_SCRATCH_DIR) { $env:PI_SCRATCH_DIR } else { [IO.Path]::GetTempPath() }
$root = (New-Item -ItemType Directory -Path (Join-Path $base ('wcx-compare-' + [guid]::NewGuid()))).FullName
try {
    $dir = Join-Path $root 'slot'
    Set-BenchmarkInput $dir 'src/test.h' @(1,2,3)
    $header = Join-Path $dir 'src/test.h'
    $stamp = [datetime]::UtcNow.AddDays(-1)
    [IO.File]::SetLastWriteTimeUtc($header,$stamp)
    $stamp = [IO.File]::GetLastWriteTimeUtc($header)
    $before = Get-ComparisonDependencyHash $dir
    Set-BenchmarkInput $dir 'src/test.h' @(1,2,3)
    if ([IO.File]::GetLastWriteTimeUtc($header) -ne $stamp -or $before -cne (Get-ComparisonDependencyHash $dir)) {
        throw 'Unchanged bytes triggered a rebuild.'
    }
    Set-BenchmarkInput $dir 'src/test.h' @(1,2,4)
    if ($before -ceq (Get-ComparisonDependencyHash $dir)) { throw 'Missed header change.' }
    foreach ($escape in '../other','src/../../other',(Join-Path $root 'other'),'src/x:alternate') {
        Assert-SourceFailure 'outside comparison' { Set-BenchmarkInput $dir $escape @(1) }
    }

    $environment = @{}
    $paths = @{}
    foreach ($tool in 'compiler','ninja','cmake') {
        $paths[$tool] = Join-Path $dir $tool
        [IO.File]::WriteAllText($paths[$tool], 'inert ' + $tool)
        $environment[$tool + '_sha256'] = (Get-FileHash -LiteralPath $paths[$tool]).Hash
    }
    $cache = Join-Path $dir 'out/build/local/release/CMakeCache.txt'
    $settings = @(
        'CMAKE_BUILD_TYPE:STRING=Release'
        'CMAKE_CXX_FLAGS:STRING='
        'CMAKE_CXX_FLAGS_RELEASE:STRING=-O3 -DNDEBUG'
        "CMAKE_CXX_COMPILER:FILEPATH=$($paths.compiler)"
        "CMAKE_MAKE_PROGRAM:FILEPATH=$($paths.ninja)"
        "CMAKE_COMMAND:INTERNAL=$($paths.cmake)"
        'FETCHCONTENT_SOURCE_DIR_LIBRARY:PATH='
    )
    Set-BenchmarkInput $dir 'out/build/local/release/_deps/library-src/header.h' @(4,5)
    [IO.File]::WriteAllLines($cache, [string[]]$settings)
    $dependencies = @{library='FetchContent'}
    $info = Get-ComparisonBuildInfo $dir Search $environment $dependencies
    if ($info.CXX_FLAGS_RELEASE -cne '-O3 -DNDEBUG' -or
        $dependencies.library -cne (Get-ComparisonDependencyHash (Join-Path $dir 'out/build/local/release/_deps/library-src'))) {
        throw 'Incorrect build evidence.'
    }
    Assert-SourceFailure 'dependency path' { Get-ComparisonBuildInfo $dir Search $environment $dependencies }
    [IO.File]::WriteAllLines($cache,[string[]]($settings -replace 'STRING=Release','STRING=Debug'))
    Assert-SourceFailure 'Release build' { Get-ComparisonBuildInfo $dir Search $environment $dependencies }
    [IO.File]::WriteAllLines($cache,[string[]]$settings)
    [IO.File]::WriteAllText($paths.compiler, 'changed compiler')
    Assert-SourceFailure 'different CXX_COMPILER' { Get-ComparisonBuildInfo $dir Search $environment $dependencies }

    $example = Join-Path $root 'example.json'
    [IO.File]::WriteAllText($example,'{}')
    [IO.File]::WriteAllText("$example.sha256",'f'*64)
    Assert-SourceFailure 'checksum mismatch' { Read-ComparisonManifest $example }

    # Stand in for a timed-out worker with this process and inert exit files.
    $builds = [IO.Directory]::CreateDirectory((Join-Path $root 'builds')).FullName
    $key = 'A-0123456789abcdef'
    $worker = [guid]::NewGuid().ToString()
    $marker = Join-Path $builds 'comparison.worker'
    $run = [IO.Directory]::CreateDirectory((Join-Path $builds "$key/out/checks/$worker")).FullName
    Assert-ComparisonIdle $builds
    Assert-SourceFailure 'cannot record' { Set-ComparisonWorker $builds '../outside' $worker $PID }
    Assert-SourceFailure 'cannot record' { Set-ComparisonWorker $builds $key ([guid]::Empty) $PID }
    Set-ComparisonWorker $builds $key $worker $PID
    Assert-SourceFailure 'previous comparison worker' { Assert-ComparisonIdle $builds }
    Assert-SourceFailure 'previous comparison worker' { Set-ComparisonWorker $builds $key ([guid]::NewGuid()) $PID }
    foreach ($wrong in "B-0123456789abcdef/out/checks/$worker", "$key/out/checks/$([guid]::NewGuid())") {
        $null = [IO.Directory]::CreateDirectory((Join-Path $builds $wrong))
        [IO.File]::WriteAllText((Join-Path $builds "$wrong/exit-$PID.txt"), '0')
    }
    [IO.File]::WriteAllText((Join-Path $run "exit-0$PID.txt"), '0')
    Assert-SourceFailure 'previous comparison worker' { Assert-ComparisonIdle $builds }
    $exitFile = Join-Path $run "exit-$PID.txt"
    [IO.File]::WriteAllText($exitFile, 'unfinished')
    Assert-SourceFailure 'previous comparison worker' { Assert-ComparisonIdle $builds }
    [IO.File]::WriteAllText($exitFile, '1')
    Assert-ComparisonIdle $builds
    if ([IO.File]::Exists($marker)) { throw 'Completed worker marker was not cleared.' }

    # A successful warmup can be followed by another worker under the same lock.
    [IO.File]::WriteAllText($exitFile, '0')
    Set-ComparisonWorker $builds $key $worker $PID
    Set-ComparisonWorker $builds $key ([guid]::NewGuid()) $PID
    $saved = [IO.File]::ReadAllText($marker)
    [IO.File]::WriteAllText($marker, $saved.TrimEnd())
    Assert-SourceFailure 'previous comparison worker' { Assert-ComparisonIdle $builds }
    [IO.File]::WriteAllText($marker, $saved.Replace($key, '../outside'))
    Assert-SourceFailure 'previous comparison worker' { Assert-ComparisonIdle $builds }
    [IO.File]::WriteAllText($marker, ($saved -replace 'started=[0-9]+$', 'started=0'))
    Assert-SourceFailure 'previous comparison worker' { Assert-ComparisonIdle $builds }
    [IO.File]::WriteAllText($marker, ($saved -replace 'started=[0-9]+$', "started=$([datetime]::UnixEpoch.Ticks)"))
    Assert-ComparisonIdle $builds
    if ([IO.File]::Exists($marker)) { throw 'Reused PID blocked a subsequent comparison.' }
} finally {
    if ((Resolve-Path -LiteralPath $root).ProviderPath -ne $root -or
        [IO.Path]::GetDirectoryName($root) -ne [IO.Path]::TrimEndingDirectorySeparator([IO.Path]::GetFullPath($base))) {
        throw 'Unexpected test directory.'
    }
    Remove-Item -LiteralPath $root -Recurse -Force
}
'[comparison sources] PASS'

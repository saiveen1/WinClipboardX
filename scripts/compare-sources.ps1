#requires -Version 7.0
# Materialize tracked inputs only. Each arm has a disposable incremental Ninja
# build. A change to the file set, build rules or toolchain gets a fresh slot.
function Get-BenchmarkDigest([byte[]]$Bytes) {
    $sha = [Security.Cryptography.SHA256]::Create()
    try { return ([BitConverter]::ToString($sha.ComputeHash($Bytes))).Replace('-', '').ToLowerInvariant() }
    finally { $sha.Dispose() }
}

function Get-BenchmarkSource($Root, [string]$Revision) {
    $staged = $Revision -ceq 'INDEX'
    $rev = if ($staged) { 'HEAD' } else { $Revision }
    $commit = git -C $Root rev-parse --verify --end-of-options "$rev^{commit}"
    if ($LASTEXITCODE -or $commit -cnotmatch '^[0-9a-f]{40}$') { throw 'Cannot resolve the specified Git revision.' }
    $tree = if ($staged) { git -C $Root write-tree } else { git -C $Root rev-parse "$commit^{tree}" }
    if ($LASTEXITCODE -or $tree -cnotmatch '^[0-9a-f]{40}$') { throw 'Cannot snapshot the specified Git tree.' }
    [ordered]@{ commit=$commit; tree=$tree; staged=$staged }
}

function Resolve-ComparisonInput([string]$Directory, [string]$Relative) {
    if ([IO.Path]::IsPathRooted($Relative) -or $Relative -match '[:]|(^|[/\\])\.\.?($|[/\\])') {
        throw 'Input outside comparison directory.'
    }
    $path = [IO.Path]::GetFullPath($Directory)
    foreach ($part in @('') + ($Relative -split '[/\\]')) {
        if ($part) { $path = [IO.Path]::Combine($path, $part) }
        try {
            if ([IO.File]::GetAttributes($path) -band [IO.FileAttributes]::ReparsePoint) {
                throw 'Unexpected link in comparison inputs.'
            }
        } catch [IO.FileNotFoundException], [IO.DirectoryNotFoundException] { continue }
    }
    $path
}

function Set-BenchmarkInput($Directory, $Relative, [byte[]]$Bytes) {
    $path = Resolve-ComparisonInput $Directory $Relative
    if ([IO.File]::Exists($path) -and (Get-BenchmarkDigest ([IO.File]::ReadAllBytes($path))) -ceq (Get-BenchmarkDigest $Bytes)) {
        return
    }
    $null = [IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($path))
    [IO.File]::WriteAllBytes($path, $Bytes)
}

function Get-ComparisonDependencyHash([string]$Path) {
    $hash = [Security.Cryptography.SHA256]::Create()
    try {
        $names = [IO.Directory]::GetFiles($Path, '*', 'AllDirectories')
        [array]::Sort($names, [StringComparer]::Ordinal)
        $entries = foreach ($file in $names) {
            $stream = [IO.File]::OpenRead($file)
            try { $digest = $hash.ComputeHash($stream) } finally { $stream.Dispose() }
            [IO.Path]::GetRelativePath($Path, $file) + '=' + [BitConverter]::ToString($digest)
        }
        if (!$entries) { throw 'Empty build dependency.' }
        Get-BenchmarkDigest ([Text.Encoding]::UTF8.GetBytes(($entries -join '|')))
    } finally { $hash.Dispose() }
}

function Get-ComparisonBuildInfo([string]$Directory, [string]$Workload, $Environment, $Dependencies) {
    $preset = if ($Workload -in 'Ingest','IngestFile','Pack') { 'debug' } else { 'release' }
    $cache = [IO.File]::ReadAllLines((Join-Path $Directory "out/build/local/$preset/CMakeCache.txt"))
    $info = [ordered]@{}
    foreach ($name in 'BUILD_TYPE','CXX_FLAGS','CXX_FLAGS_RELEASE','CXX_COMPILER','MAKE_PROGRAM','COMMAND') {
        $line = @($cache -cmatch "^CMAKE_${name}:[A-Z_]+=")
        if ($line.Count -ne 1) { throw "Missing CMake $name." }
        $value = ($line[0] -split '=', 2)[1]
        $tool = @{CXX_COMPILER='compiler_sha256'; MAKE_PROGRAM='ninja_sha256'; COMMAND='cmake_sha256'}[$name]
        if ($tool) {
            if ((Get-FileHash -LiteralPath $value).Hash -ine $Environment[$tool]) {
                throw "Worker used a different $name."
            }
        } else { $info[$name] = $value }
    }
    if ($info.BUILD_TYPE -cne 'Release') { throw 'Worker did not compile a Release build.' }
    foreach ($dep in @($Dependencies.psbase.Keys)) {
        $line = @($cache -cmatch "^FETCHCONTENT_SOURCE_DIR_$($dep.ToUpperInvariant()):[A-Z_]+=")
        if ($line.Count -ne 1) { throw 'Missing dependency configuration.' }
        $override = ($line[0] -split '=', 2)[1]
        if ($Dependencies[$dep] -ceq 'FetchContent') {
            if ($override) { throw 'Unexpected cached dependency override.' }
            $path = Resolve-ComparisonInput $Directory "out/build/local/$preset/_deps/$dep-src"
            $Dependencies[$dep] = Get-ComparisonDependencyHash $path
        } elseif ($override -cne "W:/out/deps/$dep" -and
                  $override -cne "W:/out/deps/$dep-$($Dependencies[$dep].Substring(0,16))") {
            throw 'Unexpected dependency path in build cache.'
        }
    }
    $info
}

function Initialize-ComparisonBuild($Root, $Cache, $Source, $Arm, $Workload, $Toolchain, $Directory) {
    $utf8 = [Text.UTF8Encoding]::new($false)
    $tree = $Source.tree
    # Export only build inputs. All intermediate snapshots stay under out/.
    $archive = Join-Path $Directory "$Arm.zip"
    # Only the fixed set of runner scripts below is ever invoked. Changes to
    # unrelated script names or protocol tests must not evict the native build.
    git -C $Root archive --format=zip "--output=$archive" $tree -- CMakeLists.txt CMakePresets.json LICENSE resources src tests tools
    if ($LASTEXITCODE) { throw 'Could not export the selected source.' }
    $Source.archive_sha256 = (Get-FileHash -LiteralPath $archive).Hash.ToLowerInvariant()
    $inputs = @{}
    $zip = [IO.Compression.ZipFile]::OpenRead($archive)
    try {
        foreach ($entry in $zip.Entries) {
            if (!$entry.Name) { continue }
            $data = [IO.MemoryStream]::new()
            $stream = $entry.Open()
            try { $stream.CopyTo($data); $inputs[$entry.FullName] = $data.ToArray() }
            finally { $stream.Dispose(); $data.Dispose() }
        }
    } finally { $zip.Dispose() }

    # Keep the instrument and the runner identical even on pre-framework refs.
    $harness = @('scripts/run-check.ps1','scripts/ensure-build-env.ps1','scripts/build-profile.ps1',
                 'scripts/measure-performance.ps1','scripts/performance-report-validation.ps1',
                 'scripts/test-debug.ps1','tools/performance_probe.cpp')
    if ($Workload -eq 'Capture') { $harness += 'tools/performance_workloads.h' }
    $ingest = $Workload -in 'Ingest','IngestFile','Pack'
    if ($ingest) { $harness += 'tools/ingest_benchmark.cpp' }
    foreach ($file in $harness) { $inputs[$file] = [IO.File]::ReadAllBytes((Join-Path $Root $file)) }

    $rules = $utf8.GetString($inputs['CMakeLists.txt'])
    $presets = $utf8.GetString($inputs['CMakePresets.json']) | ConvertFrom-Json -AsHashtable
    $preset = if ($ingest) { 'debug' } else { 'release' }
    $config = @($presets.configurePresets | Where-Object name -eq $preset)
    if ($config.Count -ne 1) { throw 'Missing project build preset.' }
    $options = $config[0].cacheVariables
    if ($Workload -eq 'Capture') {
        $rules += [Environment]::NewLine + 'target_compile_definitions(performance_probe PRIVATE WINCLIPBOARDX_CAPTURE_WORKLOAD=1)'
    } elseif ($ingest) {
        # Regression retains its isolated test main and its usual directory.
        $options.CMAKE_BUILD_TYPE = 'Release'
        $options.WINCLIPBOARDX_GROUP_RELEASE_SOURCES = 'ON'
        $rules += [Environment]::NewLine + 'set_property(TARGET winclipboardx_tests PROPERTY SOURCES tests/test_main.cpp tools/ingest_benchmark.cpp resources/app.rc)'
        if ($Workload -ceq 'IngestFile') {
            $rules += [Environment]::NewLine + 'target_compile_definitions(winclipboardx_tests PRIVATE WINCLIPBOARDX_FILE_INGEST=1)'
        } else {
            $rules += [Environment]::NewLine + 'target_link_libraries(winclipboardx_tests PRIVATE psapi)'
        }
    }
    if ($options.CMAKE_BUILD_TYPE -cne 'Release') { throw 'Comparison requires a Release build.' }
    $inputs['CMakeLists.txt'] = $utf8.GetBytes($rules + [Environment]::NewLine)
    $identities = foreach ($file in $harness) {
        Set-BenchmarkInput (Join-Path $Directory 'harness') $file $inputs[$file]
        $file + '=' + (Get-BenchmarkDigest $inputs[$file])
    }
    $Source.harness_sha256 = Get-BenchmarkDigest ($utf8.GetBytes(($identities -join '|')))
    # Pack and Ingest select different tests from the same isolated binary.
    $target = if ($Workload -ceq 'Pack') { 'Ingest' } else { $Workload }
    $key = @($Arm, $target, $Toolchain, (Get-BenchmarkDigest $inputs['CMakeLists.txt']),
             (Get-BenchmarkDigest $inputs['CMakePresets.json']), (($inputs.Keys | Sort-Object -CaseSensitive) -join '|')) -join '|'
    $slot = (Get-BenchmarkDigest ($utf8.GetBytes($key))).Substring(0,16)
    $dir = Resolve-ComparisonInput $Cache "$Arm-$slot"
    $null = [IO.Directory]::CreateDirectory($dir)
    $null = Resolve-ComparisonInput $dir "out/build/local/$preset"
    foreach ($sub in 'src','tests','tools','scripts','resources') {
        $child = Resolve-ComparisonInput $dir $sub
        if (![IO.Directory]::Exists($child)) { continue }
        foreach ($file in [IO.Directory]::EnumerateFiles($child, '*', 'AllDirectories')) {
            $relative = [IO.Path]::GetRelativePath($dir, $file).Replace('\','/')
            if (!$inputs.ContainsKey($relative)) { throw 'Untracked input in the comparison build cache.' }
        }
    }

    # Prefer the already configured project sources. FetchContent retains its
    # usual behavior when a dependency has not been downloaded here yet.
    $deps = if ($ingest) { 'nlohmann_json','wcx_zstd','doctest' } else { 'nlohmann_json','wcx_zstd' }
    $Source.dependencies = [ordered]@{}
    foreach ($dep in $deps) {
        $from = Join-Path $Root "out/build/local/$preset/_deps/$dep-src"
        $to = Resolve-ComparisonInput $dir "out/deps/$dep"
        if ([IO.Directory]::Exists($from) -and $rules.StartsWith([IO.File]::ReadAllText((Join-Path $Root 'CMakeLists.txt')))) {
            $expected = Get-ComparisonDependencyHash $from
            $verified = [IO.Directory]::Exists($to) -and (Get-ComparisonDependencyHash $to) -ceq $expected
            if (!$verified -and [IO.Directory]::Exists($to)) {
                $to = Resolve-ComparisonInput $dir "out/deps/$dep-$($expected.Substring(0,16))"
            }
            if (![IO.Directory]::Exists($to)) {
                $null = [IO.Directory]::CreateDirectory((Split-Path -Parent $to))
                $copy = "$to-$([guid]::NewGuid().ToString('N'))"
                Copy-Item -LiteralPath $from -Destination $copy -Recurse
                [IO.Directory]::Move($copy,$to)
            }
            if (!$verified -and (Get-ComparisonDependencyHash $to) -cne $expected) { throw 'Cached dependency differs from the project.' }
            $Source.dependencies[$dep] = $expected
            $options['FETCHCONTENT_SOURCE_DIR_' + $dep.ToUpperInvariant()] = 'W:/out/deps/' + [IO.Path]::GetFileName($to)
        } else {
            $Source.dependencies[$dep] = 'FetchContent'
            $options['FETCHCONTENT_SOURCE_DIR_' + $dep.ToUpperInvariant()] = ''
        }
    }
    $inputs['CMakePresets.json'] = $utf8.GetBytes(($presets | ConvertTo-Json -Depth 12))
    $Source.build_key = "$Arm-$slot"
    $Source.preset_sha256 = Get-BenchmarkDigest $inputs['CMakePresets.json']
    $Source.cmake_sha256 = Get-BenchmarkDigest $inputs['CMakeLists.txt']
    foreach ($name in $inputs.Keys) { Set-BenchmarkInput $dir $name $inputs[$name] }
    return $dir
}

# The caller holds comparison.lock. A timed-out worker can outlive that lock.
function Assert-ComparisonIdle($Cache) {
    $process = $null
    try {
        $marker = Resolve-ComparisonInput $Cache 'comparison.worker'
        try { $record = [IO.File]::ReadAllText($marker) }
        catch [IO.FileNotFoundException] { return }
        if ($record -cnotmatch '\Abuild_key=([AB]-[0-9a-f]{16}) worker=([0-9a-f-]{36}) pid=([1-9][0-9]{0,9}) started=([0-9]{1,19})\n\z') {
            throw 'Invalid marker.'
        }
        $key = $Matches[1]
        $worker = [guid]::ParseExact($Matches[2], 'D')
        $workerPid = [int]$Matches[3]
        $started = [long]$Matches[4]
        if ($worker -eq [guid]::Empty -or $started -gt [datetime]::MaxValue.Ticks) { throw 'Invalid identity.' }

        $exitFile = Resolve-ComparisonInput $Cache "$key/out/checks/$worker/exit-$workerPid.txt"
        if ([IO.File]::Exists($exitFile)) {
            # A nonzero exit also ends the worker. Receipt validation decides success.
            $code = [IO.File]::ReadAllText($exitFile)
            $exitCode = 0
            if ($code -cnotmatch '\A(?:0|-?[1-9][0-9]*)(?:\r?\n)?\z' -or ![int]::TryParse($code, [ref]$exitCode)) {
                throw 'Invalid exit.'
            }
        } else {
            try { $process = [Diagnostics.Process]::GetProcessById($workerPid) }
            catch [ArgumentException] { } # No process owns the PID.
            # Only a newer process proves the PID has been reused.
            if ($process -and !$process.HasExited -and
                (!$started -or $process.StartTime.ToUniversalTime().Ticks -le $started)) { throw 'Still running.' }
        }
        [IO.File]::Delete($marker)
    } catch { throw 'Previous comparison worker is still running or its completion cannot be verified.' }
    finally { if ($process) { $process.Dispose() } }
}

function Set-ComparisonWorker($Cache, [string]$BuildKey, [string]$WorkerId, [int]$WorkerPid) {
    Assert-ComparisonIdle $Cache
    try {
        $worker = [guid]::ParseExact($WorkerId, 'D')
        if ($worker -eq [guid]::Empty -or $BuildKey -cnotmatch '\A[AB]-[0-9a-f]{16}\z' -or $WorkerPid -le 0) {
            throw 'Invalid identity.'
        }
        $marker = Resolve-ComparisonInput $Cache 'comparison.worker'
        # A partial write leaves an invalid marker, which blocks reuse.
        $stream = [IO.File]::Open($marker, 'CreateNew', 'Write', 'None')
        try {
            $process = $null
            try {
                $process = [Diagnostics.Process]::GetProcessById($WorkerPid)
                $started = $process.StartTime.ToUniversalTime().Ticks
            } catch { $started = 0L } # Unknown start time keeps the PID guarded until exit.
            finally { if ($process) { $process.Dispose() } }
            $bytes = [Text.Encoding]::ASCII.GetBytes("build_key=$BuildKey worker=$worker pid=$WorkerPid started=$started`n")
            $stream.Write($bytes, 0, $bytes.Length)
        } finally { $stream.Dispose() }
    } catch { throw 'Cannot record comparison worker.' }
}

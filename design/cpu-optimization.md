# Windows CPU optimization plan

English · [简体中文](cpu-optimization.zh-CN.md) · [Project README](../README.md)

**Compatibility goal.** A user should be able to copy the same portable `WinClipboardX.exe` between supported Windows x64 machines and keep every feature. An older Intel processor, an AMD processor and a virtual machine with AVX2 disabled must produce identical results for the same input and settings. The user never has to choose a CPU build.

## Compatibility and current scope

The [release workflow](../.github/workflows/release.yml) targets MinGW-w64 `x86_64-w64-mingw32`. The [packaging script](../scripts/build-portable.ps1) checks the x64 PE format, dependencies and resources. Those checks alone cannot tell whether an unsupported instruction runs at startup.

| Environment | Design decision |
| --- | --- |
| Windows x64 on Intel, AMD or a virtual CPU | Keep the x64 baseline, including SSE2. Startup, detection and every operation must work without AVX, AVX2, SSE4.x, BMI2 or SHA extensions. Existing Windows API requirements still apply. |
| Windows x64 with usable AVX2 | The same EXE may select a measured fast path for a particular operation and input size. All other operations keep their baseline implementation. |
| Windows on Arm running an emulated x64 process | Use only capabilities exposed to the process. Record emulation tests separately. |
| Native Windows ARM64 or 32-bit x86 | Keep the algorithm and reference tests portable. Native support needs a matching toolchain, dependencies, package checks and runs on the target. ARM64 could later use NEON. Neither target currently has a release here. |

The [indexer](../src/core/SearchNormalizer.cpp), [fingerprint encoder](../src/core/ContentFingerprint.cpp), [body codec](../src/storage/BodyCodec.cpp), [mask builder](../src/storage/BodyScreen.cpp) and [SQLite filter](../src/storage/Database.cpp) have compile-time SSE2 paths. The retained changes use the existing x64 baseline. AVX2 and hand-written x64 assembly were tested only in local comparison builds.

Share the same C++17 interfaces and output rules across Windows targets. Each native architecture needs its own executable. Keep all x86-specific headers, detection and assembly out of native ARM64 builds.

## Results through P200

P159–P200 covered 42 numbered experiments. The work moved from instruction selection to repeated passes over text, database binding and temporary memory as the measurements identified their costs. Four performance commits changed the product.

| Work | Decision and evidence |
| --- | --- |
| P159–P176 · `5f266b7` | Scan ASCII segments once, fill bounded storage and verify short hash hits. Only fold blocks when the current locale agrees. For 565 inputs the median fell from 286.81 to 201.28 ms. In P175 a variant with explicit SIMD disabled also improved on the original. |
| P177–P182 · `1495704` | Format the SHA-256 key directly in one allocation. With both first-call orders represented, 256 short fingerprints took 0.445 → 0.361 ms. The existing 4 KiB stream and Windows CNG remain. |
| P183–P190 · `7f49be2` | Look up the key before copying long bodies. Verify unique candidates fully, stream large frames through their checksums and retain ordered SQL for ambiguous keys. In P189, four independent process pairs had median peak working sets of 171.99 → 57.21 MiB during two long repeat lookups. Peak commit fell from 158.96 to 44.45 MiB. These are process peaks including source loading. |
| P191–P198 · `21196ac` | Reuse the 63-scalar overlap between 256-scalar blocks. Compare all 64 bytes on mask hash hits. P196 verified 7,728 outputs in each dictionary mode, including the original algorithm, scalar code and the new SQL function. A 64-input short inline group had a higher trained P95 (0.485 → 0.541 ms). |

**Why stay at SSE2?** In P167 the guarded AVX2 version of index normalization and whitespace scanning took 311.09 ms versus 298.68 ms for SSE2, with fewer cycles in 13 of 28 pairs. In P180 hand-written assembly for a 16-unit ASCII fingerprint loop won 5 of 14 large-text comparisons. Neither result justified another production path. The machine used for these comparisons was an Intel x64 host. AMD, instruction-limited hardware and native ARM64 remain unverified.

### P200 · Read-only comparison against 0.5.0

Two independent Release builds (`54cc5b2` and `21196ac`) ran in serial AB/BA/AB/BA order after warm-up. Each process used seven new read-only connections. Each sample covered the two largest eligible side frames with 2–64 MiB decoded text. Each mode checked the original IDs, full stored terms and complete document and block masks. The same two inputs were repeated.

| Operation, ms per pair of texts | 0.5.0 median / P95 | P200 median / P95 |
| --- | ---: | ---: |
| Fingerprint plus exact ID lookup | 216.30 / 249.01 | 175.57 / 218.89 |
| Generate ordered terms | 222.94 / 246.70 | 153.20 / 182.15 |
| Build the search mask in SQLite, input already bound | 184.30 / 203.37 | 87.46 / 101.31 |

The three operations each improved in all four process pairs. Hashing alone improved in two pairs and its P95 rose from 122.98 to 138.08 ms. The rows cover separate operations and must not be added together. The measurements exclude fetching the source text, OS clipboard access, UI painting and database writes.

### P199 · Isolated write control

Three Release builds ran in all six orders. Each process used seven disposable in-memory databases per group and verified the complete body, terms, timestamps and identity. For a generated 2,097,152-unit text with an embedded NUL, median first insertion went from 138.78 to 119.21 ms and a repeat from 25.74 to 17.33 ms between `54cc5b2` and `21196ac`. Against the intermediate `7f49be2`, the last change reduced first insertion from 125.85 ms and repeat time rose from 16.92 ms. These controls measure `IngestText` on generated input. Real disk writes were not timed.

### P201–P208 · Compiler and loop choices

Keep the ordinary Release flags. In four alternating process pairs, link-time optimization (LTO) increased probe link time from 0.71 to 26.81 seconds in the measured builds and search first-page P95 from 94.39 to 102.35 ms. Profile-guided optimization (PGO) trained exclusively on generated captures reduced long-text indexing from 147.14 to 133.61 ms. In its separate search comparison first-page P95 rose from 92.69 to 102.68 ms. One PGO process reached 204.32 ms against the 200 ms budget.

The portable indexer now keeps each scratch string exactly as long as the current chunk. Its terminator bounds an ASCII segment while the outer scan continues after embedded NUL. Against `21196ac`, median / P95 for 565 inputs fell from 184.45 / 226.95 to 177.99 / 213.17 ms. A pair of smaller side frames had a higher P95 (15.56 → 17.82 ms). All 15,820 outputs agreed. The paired comparisons have different baselines.

### P209–P220 · Search scheduling

The 50–120 ms adaptive delay still depends on the interval between edits. Windows sometimes delivers a normal timer several milliseconds after it expires. For delayed queries longer than two characters, the app also arms a high-resolution one-shot when available. Its callback only posts a message. The UI checks elapsed time on a monotonic clock and applies the latest pending search once. Cancellation disarms both timers. Window teardown drains callbacks before releasing the handles. The app leaves system-wide timer resolution unchanged.

P220 compared three standard Release builds in all six orders, seven searches per process at 35 ms between keys. Each build returned 199 matches on all 42 searches with one model dispatch and one first-page request. All numbers below are median / P95 in milliseconds.

| Operation | Original `54cc5b2` | Before timer `72fabae` | With auxiliary wake |
| --- | ---: | ---: | ---: |
| Extra time after scheduled delay | 6.69 / 12.19 | 7.69 / 12.57 | 0.42 / 1.28 |
| Last key to first page | 70.04 / 105.26 | 72.47 / 104.75 | 61.15 / 108.87 |
| Last key to long preview | 93.94 / 153.92 | 95.95 / 135.33 | 88.78 / 140.97 |

First-page median improved in five of six comparisons with the original. One process exceeded the 200 ms target with a 229.20 ms first page, including 118.61 ms waiting to enter the repository. Earlier wake-up cannot guarantee that background work has finished. An independent strict run passed all five budgets. Mixed-cadence checks observed about four more process handles while in use and seven extra timer messages in 42 searches. After warm-up the handle count returned to 190 after each group of 24 destroyed test windows, including a separate run with timer creation forced to fail.

## Selecting an implementation safely

Keep a portable C++ reference. On x64, reuse the existing SSE2 implementation where available. Resolve CPU and OS capabilities once, thread-safely, in baseline code. Select per operation and keep the size check outside the inner loop. Unknown capabilities, omitted kernels and short inputs all use the baseline.

For an x64 AVX2 kernel, perform these checks in order. Any failed check returns the baseline immediately.

1. Check that the kernel was built and that `CPUID(0).EAX` exposes basic leaf 7. Check `CPUID(1).ECX` bits 26, 27 and 28 for XSAVE, OSXSAVE and AVX.
2. Only then execute `XGETBV(0)`. Require `(XCR0 & 0x6) == 0x6` so the OS saves both XMM and YMM state.
3. Require `CPUID(7,0).EBX` bit 5 for AVX2. Check any additional instructions the kernel uses independently, including BMI2, FMA or SHA extensions. A CPU model name never selects a path.

Keep specialized code out of the shared `text` unity group in [CMake](../CMakeLists.txt). Give each specialized translation unit its own flags and a plain pointer-and-length interface. Keep startup, static initialization, the selector, dependencies and fallback code at baseline. Avoid global `-march=native` and `-mavx2`. Inspect the linked code for cross-target inlining, especially with LTO.

Assembly must follow the Windows x64 ABI, preserve nonvolatile registers, maintain stack alignment and supply unwind information where required. Handle AVX-to-SSE transitions inside the guarded code. Builds without the optional assembler must still produce the portable EXE.

## Evidence required before adoption

| Check | Expected evidence |
| --- | --- |
| Selection | Simulate missing leaves, missing OSXSAVE, missing YMM state, AVX without AVX2 and an omitted kernel. Tests may mask features off. Never force unsupported instructions on. |
| Baseline execution | Exercise startup and the affected operations in a disposable environment on a baseline x64 CPU or an emulator that enforces that instruction set. Also cover AVX without AVX2. A CPUID mask alone tests selection and can hide leaked instructions. |
| Accelerated execution | Use the same x64 EXE on AVX2-capable Intel and AMD hosts. Confirm which implementation ran and compare full results with the baseline. Record unavailable configurations as untested. |
| [Index terms](../tests/test_storage_performance.cpp) | Preserve first-seen order, entire words on hash collisions, repeated fields, locale rules, full-width characters, CJK pairs and C++/C# aliases across chunk boundaries. |
| [Fingerprints](../tests/test_content_fingerprint.cpp) and [deduplication](../tests/test_capture_exact_dedup.cpp) | Match every byte and complete key for embedded NUL, paired and isolated surrogates, mixed input at every lane and lengths around 4,096 UTF-16 units. Verify exact duplicates against the full text. |
| [Body validation](../tests/test_body_format.cpp) and [previews](../tests/test_search_preview_optimization.cpp) | Keep the first hit, distinct SQLite `LIKE` and `instr` behavior at NUL, cancellation and validation through the frame tail. Check unaligned input and page boundaries without reading past the buffer. |

For each candidate, use the relevant commands under **Verify a change** in the README. Run isolated cases and disposable writes with `Regression`. Run `ReleaseTest` and `Performance -EnforceBudgets` with an existing active store opened read-only. Verify [worker results](../scripts/run-check.ps1). Keep isolated, live, packaging and CPU coverage separate.

Compare baseline and candidate serially on each host in alternating AB/BA order. Report sample counts, median, P95, CPU cycles, peak memory and adverse runs for short, mixed and long inputs. Separate kernel results from end-to-end timings. Retain a path only for a reproducible benefit with identical outputs and acceptable costs. If evidence is missing, keep the baseline and document the gap. No index rebuild, data migration or extra runtime DLL should be needed.

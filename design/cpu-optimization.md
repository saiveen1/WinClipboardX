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

## Performance results and tradeoffs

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

### P221–P248 · Capture, compression and search

Use the [method catalog and replay guide](../benchmarks/README.md) to inspect individual decisions. The Git history keeps the key figures and conditions for retrying a method. Routine sample files stay in the local comparison directory. The measurements below cover different operations and baselines. Do not add their savings.

| Experiment | Baseline → candidate | Measured result |
| --- | --- | --- |
| P222–P223 · streamed equality | `b344112` → `c21ccbb` | For two long stored texts the exact lookup median fell from 75.97 to 68.12 ms. The new build won 11 of 14 paired comparisons. The stream still reaches EOF and validates the checksum and UTF-16 after a mismatch. |
| P237–P238 · statements and transaction | `c21ccbb` → `60853f8` | In memory, 64 generated first inserts fell from 39.06 to 13.92 ms and repeats from 8.71 to 3.30 ms. Both won 12 of 12 pairs. One 2,097,152-unit first insert rose from 202.58 to 214.64 ms. |
| P241–P242 · conversion scratch | `60853f8` → `980350b` | On 8,388,608 generated UTF-16 units, the isolated UTF-8 packing call fell from 64.09 to 51.85 ms. Peak process working set fell from 99.50 to 83.53 MiB and commit from 91.44 to 75.45 MiB. All three improved in 12 of 12 comparisons. |
| P243–P244 · compression output | `980350b` → `a206bbd` | Writing only the produced bytes reduced peak working set from 83.52 to 74.42 MiB in 12 of 12 isolated comparisons. Peak commit was unchanged and timing improved in only 7 pairs. The full capture tests in P239 and P245–P246 did not reproduce lower process peaks. |
| P248 · cumulative read-only comparison | `54cc5b2` → `a206bbd` | Fingerprint plus exact lookup fell from 212.46 to 169.28 ms, ordered terms from 219.18 to 140.13 ms and masks from 179.15 to 81.65 ms. All three won four of four pairs on two long stored texts. Peak working set during the first lookup pair fell from 171.49 to 56.29 MiB and peak commit from 158.58 to 42.91 MiB. |

P234 ran out of observation time during file-backed warm-up. P235 and P236 used smaller groups on temporary WAL files with SQLite synchronous level 2 (FULL). In P236, four short inserts and repeats used 29.4% and 20.6% fewer thread cycles. Only two of four insert comparisons had a lower elapsed median. The storage volume and concurrent I/O can dominate latency. Each file was reopened read-only to check the generated contents. No writes were tested on the active store.

P240 recorded a 214.60 ms first search that spent 101.68 ms waiting for the worker. P247 then observed 12 first searches with the original scheduling policy. Eight still had a prime in progress at the first checkpoint after dispatch. CPU accounting could not reliably isolate preemption. Normal worker priority, cancellation and complete validation were retained.

### P249–P255 · Limit the destination without retrying

A smaller initial buffer saved committed memory on ordinary text, but replaying compression after it filled raised the median on 12 MiB of generated high-entropy ASCII from 271.02 to 484.33 ms. The first streaming alternative avoided a second pass but changed one reference frame. Both were discarded.

When the original source is at least 3 MiB smaller than its UTF-16 representation, the retained implementation limits the destination to the original size. If the stream fills the buffer, raw text is already at least as compact. The input stays alive and unchanged throughout compression. P254 and P255 measured 75.42 → 67.48 MiB peak commit in the isolated pack process, improving in all eight pairs. The difficult input took 243.93 → 241.30 ms with five wins. The pinned static zstd 1.5.6 library exposes `ZSTD_c_stableInBuffer` as experimental. Recheck complete compressed bytes, raw fallback and boundary cases before upgrading it.

### P256 · Direct comparison of the combined encoder changes

The clean `Pack` workload compared `60853f8` with all three buffer changes. Each of the six pairs used seven calls per build on the same generated text. Every frame decoded to the complete original. Median / P95 fell from 72.08 / 90.47 to 57.50 / 65.39 ms. Median thread cycles fell from 207.18 to 155.76 million, peak working set from 99.49 to 74.42 MiB and peak commit from 91.44 to 67.47 MiB. All four metrics improved in six of six pairs. These peaks belong to the isolated compression process.

### P258–P259 · Cumulative in-memory writes

Compare the initial 0.5.0 source `54cc5b2` to the final capture and compression code. P257 failed to compile the shared test on the older revision and contributed no samples. The corrected fixture used the same decoder API in both builds. P258 and P259 used identical binaries, reversing the starting arm for 12 pairs in total. Each cell reports the median for a whole batch in ms, pooled over 84 samples per build and group.

| Generated batch, UTF-16 units | First insert, initial → final | Repeat, initial → final | Faster pairs, first / repeat |
| --- | ---: | ---: | ---: |
| 64 × 128 | 25.017 → 7.735 | 7.747 → 1.844 | 12 / 12 |
| 8 × 8,192 | 7.091 → 4.933 | 2.008 → 0.929 | 12 / 12 |
| 1 × 262,144 | 16.489 → 13.662 | 3.331 → 2.218 | 12 / 12 |
| 1 × 2,097,152 | 133.363 → 112.084 | 24.542 → 15.827 | 11 / 12 |

For the largest group, first-insert P95 fell from 165.48 to 136.09 ms and repeat P95 from 32.79 to 21.75 ms. Whole-process peaks changed by less than 0.2%. This workload excludes system clipboard events and disk synchronization. Comparing to the initial source answers a different question from P237 and P238, which isolated the statement and transaction changes.

### P261–P265 · What the final build did on the active store

P261 compared `54cc5b2` and the packaged `5d38d40` source in eight pairs, 56 searches per build. All processes met the budgets. The pooled first-page median **rose** from 72.65 to 77.15 ms and P95 fell from 103.71 to 97.72 ms. Preview median rose from 93.41 to 96.95 ms and P95 fell from 130.32 to 124.36 ms. Each search dispatched exactly once.

The most common requested delay was 50 ms, used in 44 of 56 baseline searches and 31 of 56 candidate searches. Within that group, median paint fell from 71.96 to 58.92 ms. This difference in group sizes matters when comparing medians. It does not establish what caused the change. P263 rejected an input mismatch before timing. P264 and P265 tested smoothing the delay for rapid one-character appends. The standard median improved but P95 rose. Across seven typing speeds, first-page P95 rose from 139.63 to 203.89 ms and three candidate processes exceeded budget. The packaged build keeps the original delay calculation.

In a separate four-pair read-only control, P262, fingerprint plus exact lookup fell from 210.43 to 164.74 ms, terms from 225.87 to 145.20 ms and masks from 185.33 to 82.91 ms. All three improved in four of four pairs. Fingerprinting alone had a higher P95. The two-text diagnostic's peak working set fell from 171.50 to 56.28 MiB and its peak commit fell from 158.55 to 43.69 MiB. These numbers describe the test process during capture calculations.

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

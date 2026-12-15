# Windows CPU optimization plan

English · [简体中文](cpu-optimization.zh-CN.md) · [Project README](../README.md)

**Proposal following P158.** A user should be able to copy the same portable `WinClipboardX.exe` between supported Windows x64 machines and keep every feature. An older Intel processor, an AMD processor and a virtual machine with AVX2 disabled must produce identical results for the same input and settings. The user never has to choose a CPU build.

## Compatibility and current scope

The [release workflow](../.github/workflows/release.yml) targets MinGW-w64 `x86_64-w64-mingw32`. The [packaging script](../scripts/build-portable.ps1) checks the x64 PE format, dependencies and resources. Those checks alone cannot tell whether an unsupported instruction runs at startup.

| Environment | Design decision |
| --- | --- |
| Windows x64 on Intel, AMD or a virtual CPU | Keep the x64 baseline, including SSE2. Startup, detection and every operation must work without AVX, AVX2, SSE4.x, BMI2 or SHA extensions. Existing Windows API requirements still apply. |
| Windows x64 with usable AVX2 | The same EXE may select a measured fast path for a particular operation and input size. All other operations keep their baseline implementation. |
| Windows on Arm running an emulated x64 process | Use only capabilities exposed to the process. Record emulation tests separately. |
| Native Windows ARM64 or 32-bit x86 | Keep the algorithm and reference tests portable. Native support needs a matching toolchain, dependencies, package checks and runs on the target. ARM64 could later use NEON. Neither target currently has a release here. |

The existing [fingerprint encoder](../src/core/ContentFingerprint.cpp), [body codec](../src/storage/BodyCodec.cpp) and [SQLite text filter](../src/storage/Database.cpp) already contain compile-time SSE2 paths. The proposed AVX2 selection and hand-written assembly have **not been implemented**.

Share the same C++17 interfaces and output rules across Windows targets. Each native architecture needs its own executable. Keep all x86-specific headers, detection and assembly out of native ARM64 builds.

## Where to start

Start with [index generation](../src/core/SearchNormalizer.cpp). The Release loop in `AddIndexField` still checks capacity and writes a string terminator for individual characters. Compare a bounded, contiguous C++ write against the current loop before introducing wider instructions. That improvement could reach every supported machine.

| Earlier paired Release measurement | Median before → after | What it measured |
| --- | ---: | --- |
| P150, 565 inputs per batch | 856.21 → 267.86 ms | Ordered index terms. Two very long texts dominated the batch. |
| P158, two very long texts | 118.687 → 107.058 ms | Encoding and SHA-256 together. The final SSE2 version won all 28 pairs. |
| P158, 256 short texts | 0.400 → 0.410 ms | No short-text improvement. Keep a short-input control in every comparison. |

These measurements cover computation on read-only inputs. They do not measure disk writes or UI latency. In the earlier P155 diagnostic, hash updates took 103.822 ms of 131.743 ms for the long pair. Remeasure the split on the current build before estimating what faster encoding could save.

### Proposed experiments

The ranges below describe a possible sequence. Assign experiment numbers when work starts. Skip a stage if profiling no longer supports it.

| Tentative range | Question and comparison |
| --- | --- |
| P159–P163 | Profile the current Release build. Separate normalization, token scanning, table lookups, encoding and hash updates. Include ordinary inputs and measure the cost of selecting an implementation. |
| P164–P170 | Compare contiguous C++ normalization, SSE2 and AVX2 on the same fields. Use the current locale's mapping and fall back for cases the fast path cannot reproduce. |
| P171–P176 | Compare scalar and vector detection of words and separators. Measure index generation and packed search independently. |
| P177–P182 | Compare AVX2 against the retained SSE2 ASCII packer with the same 4 KiB buffer. Verify byte order across the two 128-bit lanes and the first mixed group. |
| P183–P188 | If hashing dominates, compare Windows BCrypt with a vetted equivalent on identical bytes. Keep SHA-256, the stored key format and exact text verification. |
| P189–P194 | Only investigate hand-written assembly for a measured bottleneck where compiler output leaves specific avoidable work. Compare with the best equivalent intrinsics on both vendors. |
| P195–P200 | Evaluate compiler choice, profile-guided optimization (PGO) and link-time optimization (LTO) separately. Use generated training data and repeat compatibility checks on the final linked binary. |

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

# Replaying and measuring WinClipboardX performance

English · [简体中文](README.zh-CN.md) · [Performance decisions](../design/cpu-optimization.md)

## Look up the method first

Run `Methods` to generate `out/comparisons/methods.html`. Filter the local catalog by area, outcome or availability of raw samples. Expand a row for details and a link to its replay when available. The command also works without a compiler or a clipboard database. For terminal results, use `-Query` for a case-insensitive literal search across operation, mechanism, decision, evidence and retry condition. Separate terms with spaces to require all of them. Try a broad operation, then synonyms or the exact method key. An experiment ID matches only that ID, including any letter suffix. An empty search result cannot establish novelty.

```powershell
pwsh -NoProfile -File ./scripts/run-check.ps1 Methods
pwsh -NoProfile -File ./scripts/run-check.ps1 Methods -Query "LTO rejected"
pwsh -NoProfile -File ./scripts/run-check.ps1 Methods -Query "hash.direct-key-buffer"
pwsh -NoProfile -File ./scripts/run-check.ps1 Methods -Query "P182B"
```

The [method files](methods/P181-P221.jsonl) contain one JSON object per decision. One approach can have multiple experiments. One numbered experiment can include lettered variants or a group of alternatives. Counts include measurements and failures, so they are not counts of independent speedups. Outcomes are `kept`, `rejected`, `mixed`, `inconclusive` and `measurement`. A historical decision records what was justified at the time. Later entries can supersede it.

Before coding, check the earlier evidence. If repeating a method, state the changed conditions and the result that could change the decision. Use the same `area.method-name` in `Compare -Method` to print prior entries before building. Append each decision to the ignored `benchmarks/methods/local.jsonl`, including failed builds, inconclusive comparisons and discarded implementations. `Methods` searches this file alongside the tracked history. Leave the tracked files unchanged. Include the ID, stable method key, outcome, English idea, Chinese translation, decisive evidence and a condition for revisiting or a constraint to preserve. Never copy private notes, record identities or data paths into the catalog. Keep the decision independently of discarded code. With a method key, the preflight also suggests up to three names in the same area with at least two matching words. Review these as hints.

## Recalculate a result offline

From the repository root on Windows with PowerShell 7, run the following command. Replay checks the adjacent SHA-256 file, verifies the two builds and run order, recomputes the statistics, prints the table, and writes a standalone Chinese HTML report under `out/comparisons/replayed/`. It needs neither a compiler nor a clipboard database.

```powershell
pwsh -NoProfile -File ./scripts/run-check.ps1 Replay -Manifest ./benchmarks/replays/P220.json
```

| Archive | What it reproduces | A → B |
| --- | --- | --- |
| [P199](replays/P199.json) | First insert and repeat on generated text in memory | `54cc5b2` → `21196ac` |
| [P200](replays/P200.json) | Two long stored texts, fingerprint, exact lookup, ordered terms and SQL mask | `54cc5b2` → `21196ac` |
| [P220](replays/P220.json) | Search, including one over-budget candidate process | `54cc5b2` → `b344112` |
| [P221](replays/P221.json) | Rejected first-page SQL candidate, faster in only 2 of 6 first-paint pairs | `b344112` → staged tree `d9518b65` |

The four shared archives exercise regression cases on a clean checkout. They preserve numeric samples at the recorded precision. P199 and P220 preserve the relative order of the outer builds in six three-build permutations. Each archived worker is identified by a digest of its log. SHA-256 sidecars detect accidental changes and do not authenticate the source.

## Measure again

Use the [normal Windows build prerequisites](../README.md#build-from-source). Keep `W:` free. Only run trusted local source revisions. The commands build and run their code. Each comparison uses two isolated snapshots, one warm-up per build and serial AB/BA pairs. Git refs are resolved once. The default candidate is `HEAD`. To measure exactly the proposed staged tree, stage explicit paths and use `-Baseline HEAD -Candidate INDEX`. Unstaged and untracked edits are excluded from the product snapshots. The current checkout supplies a common measurement harness. Generated ingest checks use PowerShell 7.3 or later for literal fixture arguments.

```powershell
pwsh -NoProfile -File ./scripts/run-check.ps1 Compare -Baseline 54cc5b2 -Candidate b344112 -Workload Search -Pairs 4
pwsh -NoProfile -File ./scripts/run-check.ps1 Compare -Baseline 54cc5b2 -Candidate 21196ac -Workload Capture -Pairs 4
pwsh -NoProfile -File ./scripts/run-check.ps1 Compare -Baseline 54cc5b2 -Candidate 21196ac -Workload Ingest -Pairs 4
pwsh -NoProfile -File ./scripts/run-check.ps1 Compare -Baseline c21ccbb -Candidate HEAD -Workload IngestFile -Pairs 4
pwsh -NoProfile -File ./scripts/run-check.ps1 Compare -Baseline 60853f8 -Candidate HEAD -Workload Pack -Pairs 4
```

For a new experiment, add `-Method capture.memory-ingest -Experiment P999` with the actual key and an unused number. A completed comparison writes the sanitized sample file and checksum under `out/comparisons/<run>/`. Keep both there. Keep the method row, per-run files and discarded implementations local. You can summarize the evidence in the corresponding code commit message.

Use `-FirstArm B` to start the timed pairs with BA, then AB, keeping the same version labels and warm-ups. Verify identical binary hashes before combining repeat measurements. A staged tree ID describes the source at measurement time. The numeric replay does not require that tree to be retained in Git.

After appending a method row, rerun `Methods`. It links validated local samples when available. `Methods -Query P999` also prints the replay command. Without the local output, the catalog still contains the decision and its supporting figures. A new checkout can recompute the four shared reference cases.

- **Search** measures seven standard searches per process with 35 ms between keys. The first-page metric is split into one first and six repeated searches. Both runs must finish priming to compare first-prime times. Cancelled or missing work never earns a timing win. Primary search samples and budget breaches stay in the comparison. Run `pwsh -NoProfile -File ./scripts/run-check.ps1 Performance -EnforceBudgets` separately for strict acceptance.
- **Capture** measures the two largest eligible compressed history bodies above 2 MiB and up to 64 MiB decoded, with a fresh pinned read-only connection per sample. The query must return the original ID and the complete ordered terms, document mask and block masks must match storage. Process peaks are taken once, after the first lookup pair, before measuring terms and masks. The work has separate stages. Only `combined_ms` sums fingerprint and lookup. New comparisons require the file size and effective mapping to match across workers.
- Both live modes require the current active store and fail closed. Input counts and aggregate lengths provide comparability checks, not an immutable database snapshot. Unrelated machine load or changes to the store may alter new timings. Never copy an active store for a benchmark.
- **Ingest** runs an explicit Release fixture using the isolated test main in the debug-named build directory. It verifies 64 × 128, 8 × 8,192, 1 × 262,144 and 1 × 2,097,152 UTF-16 units per group, with seven fresh memory databases per group. Each timing covers a whole group. It measures no OS clipboard or disk writes and contributes no live coverage. New runs record the process memory peaks once after the first large insert and repeat, before independently verifying that body.
- **IngestFile** uses the same generated data for 4 × 128 and 2 × 8,192 units per sample. Seven trials per group each get their own temporary WAL database inside the private fixture profile. The normal transaction commits are timed, and the SQLite synchronous level must agree across workers. The file is reopened read-only to verify contents after closing. Setup, verification and teardown are outside the timed operations. Durability, volume speed and background I/O can dominate these results. The active store and system clipboard are never written. New runs also report the writing thread’s CPU cycles in millions. They cannot be converted directly to elapsed milliseconds.
- **Pack** isolates the SQLite `wc_pack` call on generated UTF-8 representing 8,388,608 UTF-16 units. Each of seven samples starts after binding and ends when the statement returns. The thread cycle counter accompanies elapsed time. Process peaks are sampled once before independently checking the first frame. Every frame must match the full input. This measures compression, separate from lookup, indexing and commit time.

## Read the evidence

The console prints the directory under `out/comparisons/`. Watch `manifest.json` for each phase and worker. A completed run includes the two tracked source archives, the shared harness, the manifest with its checksum and `summary.json`, `summary.md` and `summary.html`. For a failed run, inspect the recorded phase and `builds/<build_key>/out/checks/<worker>/run.log` under the same comparisons root. Incomplete runs never produce a validated summary. Keep local artifacts private. A launcher timeout leaves the worker running. The workspace guard prevents another comparison until the previous worker exits or provides its exit receipt.

The median uses the two central values for even counts. P95 uses sorted sample number `ceil(0.95 × n)`. Pool the original samples from each build, excluding warm-ups. A win means B's process median was lower within that pair. A lower median can coexist with a worse P95. New comparisons default to four pairs. One pair is useful for testing the pipeline only. A separate `ComparisonProtocol` check exercises receipt rejection, build inputs, ordering, sample validation, the method catalog and every archived result without a live store.

```powershell
pwsh -NoProfile -File ./scripts/run-check.ps1 ComparisonProtocol
```

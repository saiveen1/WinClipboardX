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

Before coding, check the earlier evidence. If repeating a method, state the changed conditions and the result that could change the decision. Use the same `area.method-name` in `Compare -Method` to print prior entries before building. Append a new row under `benchmarks/methods/` even for a failed build, lost comparison or discarded implementation. Include the ID, stable method key, outcome, English idea, Chinese translation, decisive evidence and a condition for revisiting or a constraint to preserve. Never copy private notes, record identities or data paths into the catalog. Keep the decision independently of discarded code.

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
| [P222](replays/P222.json) | Streamed byte equality on long compressed bodies, 4 of 6 faster lookups | `b344112` → staged tree `3100d327` |
| [P223](replays/P223.json) | Reverse the builds. The new **A** wins 7 of 8 lookup pairs | staged tree `df0330af` → `b344112` |
| [P224](replays/P224.json) | Full generated ingest, including slower short controls | `b344112` → staged tree `6727748d` |
| [P225](replays/P225.json) | Same binaries, B measured first. Large repeats split 4 of 8 | `b344112` → staged tree `6727748d` |
| [P226](replays/P226.json), [P227](replays/P227.json) | Reuse the explicit transaction snapshot, then reverse measurement order | `c21ccbb` → staged tree `66569930` |
| [P228](replays/P228.json) | Reuse the prepared insert only, clearing all bound values | `c21ccbb` → staged tree `2a7ac7a7` |
| [P229](replays/P229.json) | Combine both changes, B measured first | `c21ccbb` → staged tree `dc0d1719` |
| [P230](replays/P230.json), [P231](replays/P231.json) | Add a reusable timestamp update. Short repeats won all 14 pairs, large-repeat P95 rose | `46831b2` → staged tree `defcbd3b` |

Archived measurements retain unrounded numeric samples at the precision recorded by each probe. P199 and P220 preserve the relative order of the outer builds in six three-build permutations. Worker identities in these exports are digests of local logs. Only the listed archives support offline recalculation here. The experiment notes and commit history cover other trials. Checksums detect accidental changes. They cannot establish authenticity if someone replaces both files.

## Measure again

Use the [normal Windows build prerequisites](../README.md#build-from-source). Keep `W:` free. Only run trusted local source revisions. The commands build and run their code. Each comparison uses two isolated snapshots, one warm-up per build and serial AB/BA pairs. Git refs are resolved once. The default candidate is `HEAD`. To measure exactly the proposed staged tree, stage explicit paths and use `-Baseline HEAD -Candidate INDEX`. Unstaged and untracked edits are excluded from the product snapshots. The current checkout supplies a common measurement harness.

```powershell
pwsh -NoProfile -File ./scripts/run-check.ps1 Compare -Baseline 54cc5b2 -Candidate b344112 -Workload Search -Pairs 4
pwsh -NoProfile -File ./scripts/run-check.ps1 Compare -Baseline 54cc5b2 -Candidate 21196ac -Workload Capture -Pairs 4
pwsh -NoProfile -File ./scripts/run-check.ps1 Compare -Baseline 54cc5b2 -Candidate 21196ac -Workload Ingest -Pairs 4
```

For a new experiment, add `-Method capture.memory-ingest -Experiment P999` with the appropriate method key and unused experiment number. The example number is illustrative. A successful run also produces a sanitized JSON archive and its SHA-256 sidecar in the new local comparison directory. Recheck the two files with `Replay`, review them, then copy only that pair into `benchmarks/replays/` to keep the numeric evidence. A failed or partial run still needs a method entry. Never count it as a successful measurement.

Use `-FirstArm B` to start the timed pairs with BA, then AB, keeping the same version labels and warm-ups. Verify identical binary hashes before combining repeat measurements. A staged tree ID describes the source at measurement time. The numeric replay does not require that tree to be retained in Git.

- **Search** measures seven standard searches per process with 35 ms between keys. The first-page metric is also split into one first and six repeated searches. First-prime times come from the first search, with zero when no work was recorded. Budget breaches remain in the comparison. Run `pwsh -NoProfile -File ./scripts/run-check.ps1 Performance -EnforceBudgets` separately for strict acceptance.
- **Capture** measures the two largest eligible compressed history bodies above 2 MiB and up to 64 MiB decoded, with a fresh pinned read-only connection per sample. The query must return the original ID and the complete ordered terms, document mask and block masks must match storage. Process peaks are taken once, after the first lookup pair, before measuring terms and masks. The work has separate stages. Only `combined_ms` sums fingerprint and lookup.
- Both live modes require the current active store and fail closed. Input counts and aggregate lengths provide comparability checks, not an immutable database snapshot. Unrelated machine load or changes to the store may alter new timings. Never copy an active store for a benchmark.
- **Ingest** runs an explicit Release fixture using the isolated test main in the debug-named build directory. It verifies 64 × 128, 8 × 8,192, 1 × 262,144 and 1 × 2,097,152 UTF-16 units per group, with seven fresh memory databases per group. Each timing covers a whole group. It measures no OS clipboard or disk writes and contributes no live coverage.

## Read the evidence

The console prints the directory under `out/comparisons/`. Watch `manifest.json` for each phase and worker. A completed run includes the two tracked source archives, the shared harness, the manifest with its checksum and `summary.json`, `summary.md` and `summary.html`. For a failed run, inspect the recorded phase and `builds/<build_key>/out/checks/<worker>/run.log` under the same comparisons root. Incomplete runs never produce a validated summary. Keep local artifacts private.

The median uses the two central values for even counts. P95 uses sorted sample number `ceil(0.95 × n)`. Pool the original samples from each build, excluding warm-ups. A win means B's process median was lower within that pair. A lower median can coexist with a worse P95. New comparisons default to four pairs. One pair is useful for testing the pipeline only. A separate `ComparisonProtocol` check exercises receipt rejection, build inputs, ordering, sample validation, the method catalog and every archived result without a live store.

```powershell
pwsh -NoProfile -File ./scripts/run-check.ps1 ComparisonProtocol
```

# WinClipboardX

English · [简体中文](README.zh-CN.md)

<img src="resources/app.svg" alt="WinClipboardX clipboard icon" width="64" height="64">

WinClipboardX is a native clipboard history manager for Windows x64. It keeps copied text and images locally. Open its popup to search earlier clips, preview a long entry or an image, and paste the selection back into the app you were using. Pin items independently in History and Favorites. When editing a favorite, select an existing group from the dropdown or type a new group name.

## Screenshots

Native Windows views captured during a UI test with sample clipboard entries.

| History | Favorites |
| --- | --- |
| ![History with six clips and their source apps](resources/screenshots/history.png) | ![Favorites with three saved entries and their notes](resources/screenshots/favorites.png) |

## Run and use

**WinClipboardX 0.5.0** improves search, history paging, long-text previews and index generation. Reopening unchanged history reuses the visible list when its layout still fits. Capturing screenshots and pasting PNGs use fewer full-image copies. On compatible format 7 stores, the app can compress a new long text before writing it to reduce temporary disk usage. The portable build is a single `WinClipboardX.exe` with no installer or companion DLL.

**Upgrading from 0.4.1?** Stores already on format 7 need no migration or index rebuild. Before running 0.5.0, use the old version to export a private backup and close all instances. The first writable open upgrades earlier formats to format 7. Replacing the EXE alone will not roll back a migration. See the [upgrade and rollback instructions](resources/UPGRADE.txt).

1. Run `WinClipboardX.exe`. The default shortcut is **Win+V**. If Windows still owns that shortcut, the app asks before disabling the system clipboard history shortcut and restarting Explorer. Declining that startup prompt stops the app from starting.
2. Copy some text or an image. Open history with the shortcut or the tray icon, then use the search box to narrow the list.
3. Select an entry and press **Enter** to paste. To find what you copied around the same time, press **Ctrl+Enter** on a history result; **Esc** returns to the search.

## Performance on a real clipboard history

**Database size (0.4.1, format 7):** 21,890 history entries and 33 favorites. After compaction, the closed database occupied **146.92 MiB** (154,054,656 bytes), **37.16% less** than the 233.79 MiB pre-compression baseline. This counts the SQLite database and its sidecar files, not image files, thumbnails, or backups.

**Search latency (December 15, 2026, UTC+8):** In a read-only Release comparison on the active database, first-page P95 fell from **135.04 to 113.04 ms** versus `103eeb5`. The median for the first search in each window fell from **123.56 to 101.55 ms**. Repeat searches were not faster in that comparison (median 89.38 vs. 90.98 ms). The table shows `8fdbecb`.

| Operation | Samples | Median (ms) | P95 (ms) | P95 target (ms) |
| --- | ---: | ---: | ---: | ---: |
| Final keystroke → first results page painted off-screen | 28 | 92.36 | **113.04** | 200 |
| Final keystroke → selected long-text preview ready | 28 | 112.81 | 137.53 | 500 |
| Time spent handling a keystroke | 196 | 0.40 | 1.20 | 50 |
| Delay from scheduled to actual keystroke | 196 | 5.59 | 15.84 | 35 |
| Time spent dispatching a window message | 181 | 2.93 | 21.14 | 50 |

The two builds ran serially on one machine in four alternating pairs (AB/BA/AB/BA). Each run used a new hidden native window and seven searches for `connect` at 35 ms per character, each returning 199 matches. First-page and preview P95 are the 27th of 28 sorted samples per build. Timings exclude cold start and desktop composition.

While you type, the worker can prepare one large excerpt. If the next search still matches at the first hit, the worker can finish checking the text instead of decoding it twice. In a separate faster-typing experiment (26 ms per character), first-search median fell from **148.29 to 108.55 ms**. Five of six pairs improved; the slowest new search took 163.88 ms. The independent standard `Performance -EnforceBudgets` check passed all five targets, with a first-page P95 of **98.47 ms**. See **Verify a change** to repeat the standard check.

**Clearing and retyping a search:** The worker can remember a four-character prefix with up to 512 matches while the database snapshot is unchanged. In a four-pair comparison against `bd040dc`, all 24 repeat searches reused that count. Median background work after opening the snapshot fell from **80.67 to 1.16 ms**. Most of this work overlaps typing: repeat first-page median fell from **95.26 to 85.75 ms**, while P95 across all searches rose slightly (114.90 to 116.73 ms).

Clearing the search shows all rows without discarding the matching IDs for the longer word. In four more pairs against `4f436c0`, all 24 repeats of `connect` skipped rechecking 215 candidates. Median time from search dispatch to the first page returning from the worker fell from **8.26 to 5.56 ms**. Repeat first paint improved in three pairs, but first-paint P95 including the initial search rose from 101.43 to 105.26 ms.

**Extending a settled search:** A longer word can first match farther down the same clip. While checking a large entry, History can save one alternate excerpt from text it already decoded. In four alternating pairs against `345fdc6`, `QueuedSearch` waited for `con` to settle, then sent `nect` together. The first extension in each window reused one additional excerpt. Median time from the last key to first paint fell from **141.14 to 55.12 ms**. Across all 28 searches per build, P95 fell from **167.65 to 71.15 ms**. Reuse depends on which clips the prefix pages loaded. In a later run with 1,456 prefix matches, all four windows needed fresh excerpts on the first extension.

**Browsing older history:** With no search or filters, History can select the page's IDs before decompressing list text. In four alternating Release pairs on the same machine, reading the last complete 50-row page took **8.06 ms** at the median, down from **242.58 ms**. The second page went from 0.97 to 1.12 ms. The comparison used 28 read-only connections per build, verified order and text prefixes against SQL, and measured repository work, not scrolling or painting.

History now also reads the IDs from whichever end is closer. In a separate four-pair comparison against `b39815c`, the last complete page went from **7.72 to 0.44 ms** at the median. At the midpoint there was no gain (4.56 to 4.58 ms). The display order is the same in both directions.

**Paging through broad searches:** When an ASCII word matches more than 2,048 rows, later pages can skip building excerpts for discarded rows. With counts already available, median time to read the last complete 50-row page fell from **446.45 to 18.16 ms** for `c` and **372.26 to 7.01 ms** for `co` in four alternating pairs against `66bdf68`. The second page for `c` was slightly slower (19.26 to 19.83 ms). These measurements exclude the initial search.

For ASCII words with 513–2,048 matches, History can resume from the last known row when loading the next page. In four alternating pairs against `4990533`, reading all 1,454 matches for `con` in 30 pages took **205.80 ms** at the median, down from **331.96 ms**. Each build used 28 read-only connections. The times sum the page reads after counting, excluding display work. On a separate return to three previously loaded pages, P95 rose from 88.32 to 94.88 ms.

When **generating search terms**, History and Favorites keep the same terms in first-seen order. No index rebuild is needed. In 28 paired Release runs against `574592b`, generating terms for a batch of 565 inputs took **267.86 ms** at the median, down from **856.21 ms**. The two largest texts accounted for most of the time. The comparison used complete inputs from a read-only history, including separate and repeated favorite fields. All 15,820 output pairs matched exactly. These timings exclude database reads, writes and clipboard access.

In a separate comparison against the 0.5.0 source (`54cc5b2`), scanning ASCII words once and normalizing long fields in blocks cut the median for the same batch shape from **286.81 to 201.28 ms**. All 28 paired batches were faster and all 15,820 outputs matched. The 256 short texts went from 1.00 to 0.81 ms per batch. For the 33 multi-field favorites, median time fell from 0.60 to 0.47 ms while P95 rose from 0.90 to 1.01 ms. These measurements cover term generation only.

**Checking for duplicates during capture.** If a fingerprint has one candidate, the app verifies the full text without sorting. A large compressed entry is compared in chunks through the final checksum. Ambiguous keys still use the ordered SQLite query. Against `1495704`, the median for 276 lookups of existing texts fell from **151.11 to 96.99 ms**. In a separate control using the same texts with a NUL appended in memory to produce misses, it fell from **30.01 to 8.46 ms**. Both comparisons used 28 paired read-only connections. These are batch lookup times after fingerprinting, excluding clipboard access and writes.

**Search scheduling.** Delayed searches keep the 50–120 ms typing policy. For queries longer than two characters, Windows can also wake the UI with a one-shot high-resolution timer. The ordinary timer stays armed. Both use the latest edit's deadline. In six alternating three-build comparisons, the median time from last key to first page went from **70.04 to 61.15 ms** versus the original 0.5.0 source. P95 rose from 105.26 to 108.87 ms. See the [timing results and limitations](design/cpu-optimization.md).

## Build from source

The [Windows CPU optimization plan](design/cpu-optimization.md) calls for one portable x64 EXE for Intel and AMD processors, including machines without AVX2. It describes how the app would select future SIMD and assembly optimizations at run time.

Use Windows x64, PowerShell 7, CMake 3.28 or later, Ninja, and a MinGW-w64 C++17 toolchain. Put the toolchain's `bin` directory on `PATH` so `g++.exe` resolves to your x64 compiler. Leave `W:` free: the build scripts map the checkout there temporarily. The first configure fetches dependencies unless already available.

From the repository root:

```powershell
pwsh -NoProfile -File ./scripts/build-release.ps1
.\out\release\WinClipboardX.exe
```

To produce and verify the standalone EXE **without launching it**, use `pwsh -NoProfile -File ./scripts/run-check.ps1 PortableRelease`. It replaces `out/release/WinClipboardX.exe` only after verification and writes `report.json` and `SHA256SUMS.txt` alongside it. Repeated local packaging does not retain extra EXEs. For an isolated release or upgrade candidate, pass a fresh `-OutputDirectory` to `scripts/build-portable.ps1` (use `out/portable/<32-hex-package-id>` for the upgrade tool).

### Publish a version

Keep the numeric and string file/product versions in [app.rc](resources/app.rc), the [application manifest](resources/app.manifest), the [upgrade package check](scripts/upgrade-current-store.ps1) and the [upgrade notes](resources/UPGRADE.txt) in sync. Commit and push the release commit to `main` first. When ready to publish version `0.5.0.0`, create and push **only that version tag**.

```sh
git tag v0.5.0 main
git push origin refs/tags/v0.5.0
```

Run the example when local `main` points to the intended release commit. A normal push to `main` does not publish. A new stable `vX.Y.Z` tag triggers the [release workflow](.github/workflows/release.yml): it checks that the tagged commit is on `main`, builds a Windows x64 EXE, and verifies its version (`X.Y.Z.0`), dependencies, and embedded resources. Only then does it publish a GitHub Release with `WinClipboardX.exe` and `SHA256SUMS.txt`. No clipboard database is needed. To verify a download on Windows, compare `(Get-FileHash .\WinClipboardX.exe -Algorithm SHA256).Hash` with the checksum file.

If CI failed before publishing, fix the workflow on `main` and run `gh workflow run release.yml --ref main -f tag=v0.5.0` with the existing tag. This rebuilds the tagged source. Do not move the tag.

## Verify a change

Check past experiments with `pwsh -NoProfile -File ./scripts/run-check.ps1 Methods -Query "LTO"`. The [performance guide](benchmarks/README.md) explains how to look up rejected approaches, recompute archived results offline and compare two Git revisions in alternating order. Run `pwsh -NoProfile -File ./scripts/run-check.ps1 Replay -Manifest ./benchmarks/replays/P220.json` for the search comparison, including the process that exceeded the first-page budget.

| Purpose | Command (from the repository root) |
| --- | --- |
| Default functional check on an existing active store, read-only | `pwsh -NoProfile -File ./scripts/run-check.ps1 Test` |
| Run the read-only check with the same Release core objects as the app | `pwsh -NoProfile -File ./scripts/run-check.ps1 ReleaseTest` |
| Measure search latency on that store and enforce the budgets | `pwsh -NoProfile -File ./scripts/run-check.ps1 Performance -EnforceBudgets` |
| Small, isolated smoke check without a store (window and tray icons) | `pwsh -NoProfile -File ./scripts/run-check.ps1 Regression -SourceFile test_app_icon.cpp` |

The first three checks fail if the real store cannot be opened safely. Report the isolated check separately. It cannot replace any of the real-store checks. Do not share clipboard contents, databases, or local test reports in issues or commits.

Run `pwsh -NoProfile -File ./scripts/run-check.ps1 TypedPrefix` to stop typing at `conn` and check whether the page reuses the worker's count. An identical search can finish the count already in progress. Changing the query or refreshing still cancels an unfinished count. This read-only diagnostic reports latency but does not enforce the standard search budgets.

For long-text previews, run `pwsh -NoProfile -File ./scripts/run-check.ps1 SelectionPreview` to compare first reads, reuse and rereads, or use `SupersededPreview` to switch selections during a read. Both diagnostics check the entire displayed body against SQL on the read-only store. They require at least two eligible raw or separately compressed long texts and a short preview in the first results page. The switch test also requires an observed read in progress. Neither replaces the standard checks.

## Contribute

Follow [the project instructions](AGENTS.md). Write the subject as `type(scope): summary`. The summary and body can be in English, Chinese, or both: `fix(search): preserve the selected result` and `fix(search): 保留选中的结果` are equally valid.

On a fresh clone with no existing hooks, run `git config --local core.hooksPath .githooks` once. The commit hook needs Python 3. If you already use hooks, integrate the checker as described in the project instructions instead of replacing them.

## License

WinClipboardX is licensed under the [MIT License](LICENSE). Bundled components retain their own notices: [zstd](resources/licenses/zstd-LICENSE.txt) and [nlohmann/json](resources/licenses/nlohmann-json-LICENSE.txt). The portable EXE embeds all three license texts.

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

The portable build is a single `WinClipboardX.exe`; no installer or companion DLL is required. **Upgrading an existing installation?** Before running 0.4.1, use the old version to export a private backup and close all instances. The first writable open upgrades an older store to format 7. Replacing the EXE alone will not roll back your data. See the [upgrade and rollback instructions](resources/UPGRADE.txt).

1. Run `WinClipboardX.exe`. The default shortcut is **Win+V**. If Windows still owns that shortcut, the app asks before disabling the system clipboard history shortcut and restarting Explorer. Declining that startup prompt stops the app from starting.
2. Copy some text or an image. Open history with the shortcut or the tray icon, then use the search box to narrow the list.
3. Select an entry and press **Enter** to paste. To find what you copied around the same time, press **Ctrl+Enter** on a history result; **Esc** returns to the search.

## Performance on a real clipboard history

**Database size (0.4.1, format 7):** 21,890 history entries and 33 favorites. After compaction, the closed database occupied **146.92 MiB** (154,054,656 bytes), **37.16% less** than the 233.79 MiB pre-compression baseline. This counts the SQLite database and its sidecar files, not image files, thumbnails, or backups.

**Search latency (December 13, 2026, UTC+8):** In a read-only Release comparison on the active database, each search returned 195 matches. Sharing one decode between the list text and the search excerpt for large compressed entries reduced first-page P95 from **309.84 to 178.43 ms** versus `d49d104`. All four paired runs improved. The table shows the optimized build.

| Operation | Samples | Median (ms) | P95 (ms) | P95 target (ms) |
| --- | ---: | ---: | ---: | ---: |
| Final keystroke → first results page painted off-screen | 28 | 159.86 | **178.43** | 200 |
| Final keystroke → selected long-text preview ready | 28 | 174.36 | 192.66 | 500 |
| Time spent handling a keystroke | 196 | 0.42 | 1.03 | 50 |
| Delay from scheduled to actual keystroke | 196 | 6.01 | 14.11 | 35 |
| Time spent dispatching a window message | 213 | 1.94 | 16.09 | 50 |

The two builds ran serially on one machine, alternating which ran first in each pair. Each run comprised seven warm searches for `connect`, typed at 35 ms intervals into a hidden native window. First-page and preview P95 are the 27th of 28 sorted samples per build, not averages of run P95s. These timings exclude cold start and desktop composition. A separate seven-search `Performance -EnforceBudgets` check passed all five targets. See **Verify a change** to repeat that check.

## Build from source

Use Windows x64, PowerShell 7, CMake 3.28 or later, Ninja, and a MinGW-w64 C++17 toolchain. Put the toolchain's `bin` directory on `PATH` so `g++.exe` resolves to your x64 compiler. Leave `W:` free: the build scripts map the checkout there temporarily. The first configure fetches dependencies unless already available.

From the repository root:

```powershell
pwsh -NoProfile -File ./scripts/build-release.ps1
.\out\release\WinClipboardX.exe
```

To produce and verify the standalone EXE **without launching it**, use `pwsh -NoProfile -File ./scripts/run-check.ps1 PortableRelease`. It replaces `out/release/WinClipboardX.exe` only after verification and writes `report.json` and `SHA256SUMS.txt` alongside it. Repeated local packaging does not retain extra EXEs. For an isolated release or upgrade candidate, pass a fresh `-OutputDirectory` to `scripts/build-portable.ps1` (use `out/portable/<32-hex-package-id>` for the upgrade tool).

### Publish a version

Update the numeric and string file/product versions in [app.rc](resources/app.rc) and the [upgrade notes](resources/UPGRADE.txt). Commit and push the release commit to `main` first. When ready to publish, create and push **only that version tag** (example for version `0.4.2.0`):

```sh
git tag v0.4.2 main
git push origin refs/tags/v0.4.2
```

Run the example when local `main` points to the intended release commit. A normal push to `main` does not publish. A new stable `vX.Y.Z` tag triggers the [release workflow](.github/workflows/release.yml): it checks that the tagged commit is on `main`, builds a Windows x64 EXE, and verifies its version (`X.Y.Z.0`), dependencies, and embedded resources. Only then does it publish a GitHub Release with `WinClipboardX.exe` and `SHA256SUMS.txt`. No clipboard database is needed. To verify a download on Windows, compare `(Get-FileHash .\WinClipboardX.exe -Algorithm SHA256).Hash` with the checksum file.

If CI failed before publishing, fix the workflow on `main` and run it from `main` with the existing tag: `gh workflow run release.yml --ref main -f tag=v0.4.2`. This rebuilds the tagged source; do not move the tag.

## Verify a change

| Purpose | Command (from the repository root) |
| --- | --- |
| Default functional check on an existing active store, read-only | `pwsh -NoProfile -File ./scripts/run-check.ps1 Test` |
| Measure search latency on that store and enforce the budgets | `pwsh -NoProfile -File ./scripts/run-check.ps1 Performance -EnforceBudgets` |
| Small, isolated smoke check without a store (window and tray icons) | `pwsh -NoProfile -File ./scripts/run-check.ps1 Regression -SourceFile test_app_icon.cpp` |

The first two checks fail if the real store cannot be opened safely; the isolated check does not substitute for either. Do not share clipboard contents, databases, or local test reports in issues or commits.

## Contribute

Follow [the project instructions](AGENTS.md). Write the subject as `type(scope): summary`. The summary and body can be in English, Chinese, or both: `fix(search): preserve the selected result` and `fix(search): 保留选中的结果` are equally valid.

On a fresh clone with no existing hooks, run `git config --local core.hooksPath .githooks` once. The commit hook needs Python 3. If you already use hooks, integrate the checker as described in the project instructions instead of replacing them.

## License

WinClipboardX is licensed under the [MIT License](LICENSE). Bundled components retain their own notices: [zstd](resources/licenses/zstd-LICENSE.txt) and [nlohmann/json](resources/licenses/nlohmann-json-LICENSE.txt). The portable EXE embeds all three license texts.

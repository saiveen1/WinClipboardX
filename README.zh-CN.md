# WinClipboardX

[English](README.md) · 简体中文

<img src="resources/app.svg" alt="WinClipboardX 剪贴板图标" width="64" height="64">

WinClipboardX 是一款 Windows x64 原生剪贴板历史工具。复制过的文字和图片保存在本机。需要再次使用时，呼出面板，搜索或预览条目，再粘贴回正在使用的应用。历史记录和收藏可以分别置顶。编辑收藏时，可以从下拉列表选择已有分组，也可以直接输入新组名。

## 界面截图

以下截图来自运行中的 Windows 原生界面测试，列表内容均为示例。

| 历史记录 | 收藏 |
| --- | --- |
| ![历史页显示六条剪贴板记录及其来源应用](resources/screenshots/history.png) | ![收藏页显示三个已保存条目及其备注](resources/screenshots/favorites.png) |

## 开始使用

便携版只有一个 `WinClipboardX.exe`，不需要安装程序或额外的 DLL。

**从旧版升级？** 请先在旧版中导出备份，保存到私有位置，并退出所有实例。0.4.1 首次以可写方式打开旧数据库时会将其升级到格式 7；仅换回旧版 EXE 不会还原数据。详见[升级与回退说明](resources/UPGRADE.txt)。

1. 运行 `WinClipboardX.exe`。默认快捷键是 **Win+V**。如果 Windows 仍占用该快捷键，程序会先询问是否停用系统剪贴板历史快捷键并重启资源管理器；拒绝后，本次不会启动。
2. 复制一段文字或一张图片，用快捷键或托盘图标打开历史面板。在搜索框输入关键词即可筛选条目。
3. 选中条目后按 **Enter** 粘贴。如果想找同一时间复制的其他内容，在历史搜索结果上按 **Ctrl+Enter** 查看首次记录附近的条目，再按 **Esc** 返回原搜索。

## 真实剪贴板库的性能基线

**数据库体积（0.4.1，格式 7）：** 21,890 条历史记录、33 条收藏。整理并关闭数据库后，实际占用 **146.92 MiB**（154,054,656 字节），比压缩前的 233.79 MiB 减少 **37.16%**。统计包括 SQLite 主文件及其侧文件，不含独立保存的图片、缩略图或备份。

**搜索延迟（2026 年 12 月 15 日，UTC+8）：** 在活动库上进行只读 Release 对照测试，首屏 P95 从 `103eeb5` 的 **135.04 ms 降至 113.04 ms**，每个窗口第一次搜索的首屏中位数从 **123.56 ms 降至 101.55 ms**。这组对照中重复搜索没有加快（中位数从 89.38 ms 变为 90.98 ms）。下表为 `8fdbecb` 的结果。

| 操作 | 样本数 | 中位数（ms） | P95（ms） | P95 目标（ms） |
| --- | ---: | ---: | ---: | ---: |
| 最后一次按键 → 首屏结果离屏绘完 | 28 | 92.36 | **113.04** | 200 |
| 最后一次按键 → 选中条目的长文本预览就绪 | 28 | 112.81 | 137.53 | 500 |
| 处理一次按键的耗时 | 196 | 0.40 | 1.20 | 50 |
| 计划按键时间到实际发送的延迟 | 196 | 5.59 | 15.84 | 35 |
| 派发一条窗口消息的耗时 | 181 | 2.93 | 21.14 | 50 |

两个版本在同一台机器上交替先后顺序，串行测试四组（AB/BA/AB/BA）。每轮新建一个隐藏的原生窗口，以 35 ms 的字符间隔搜索 `connect` 共 7 次，每次均命中 199 条。首屏和预览的 P95 分别取每版 28 个样本从快到慢排序后的第 27 项。计时不含冷启动或桌面合成。

连续输入时，后台线程可以提前准备一条长文本摘要。若下一次搜索仍能在原来的首个命中位置匹配，后台线程会继续完成全文校验，避免重复解压。另一次快速输入实验（字符间隔 26 ms）中，首次搜索的首屏中位数从 **148.29 ms 降至 108.55 ms**，六组中有五组更快，新版最慢一次为 163.88 ms。独立的标准 `Performance -EnforceBudgets` 验收五项均达标，首屏 P95 为 **98.47 ms**。标准验收命令见下方「验证改动」。

**清空后重新输入：** 在数据库快照不变时，后台线程可为一个四字符前缀保留完整的匹配 ID 集合，最多 512 个。与 `bd040dc` 的四组对照中，24 次重复搜索均复用了前缀计数。获取快照后的后台预取耗时中位数从 **80.67 ms 降至 1.16 ms**。大部分预取与输入同时进行，重复搜索的首屏中位数从 **95.26 ms 降至 85.75 ms**，全部搜索的首屏 P95 则略有上升（114.90 → 116.73 ms）。

清空搜索时，列表会显示全部记录，同时保留长词的匹配 ID。与 `4f436c0` 的另四组对照中，24 次重新输入 `connect` 都跳过了对 215 条候选的重新筛选。从派发搜索到后台返回首批结果的耗时中位数从 **8.26 ms 降至 5.56 ms**。重复搜索的首屏绘制在三组中更快，但计入每轮首次搜索后，首屏 P95 从 101.43 ms 升至 105.26 ms。

**等搜索结果加载完再续输：** 同一条记录中，长词的首次命中位置可能比短词更靠后。历史列表校验大段文本时，可以从已解压的内容中保留一条备用摘要。与 `345fdc6` 的四组交替对照中，`QueuedSearch` 等待 `con` 的结果加载完，再连续输入 `nect`。每个窗口首次续输都多复用了一条摘要，末键到首屏绘完的中位数从 **141.14 ms 降到 55.12 ms**。每版全部 28 次搜索的 P95 从 **167.65 ms 降到 71.15 ms**。其他搜索词仍可能需要重新读取正文。

**浏览较早的历史记录：** 不搜索、不筛选时，历史列表可以先确定当前页的 ID，再解压列表所需的文字。同机四组交错 Release 对照中，读取最后一个完整的 50 行页面，耗时中位数从 **242.58 ms 降至 8.06 ms**，第二页则从 0.97 ms 升至 1.12 ms。每版使用 28 个只读连接，通过独立 SQL 核对顺序和正文前缀。计时只包含仓储读取，不包含滚动和绘制。

## 从源码构建

需要 Windows x64、PowerShell 7、CMake 3.28 或更高版本、Ninja，以及支持 C++17 的 MinGW-w64 工具链。把工具链的 `bin` 目录加入 `PATH`，确认 `g++.exe` 指向 x64 编译器。构建脚本会把仓库临时映射到 `W:`，请保持该盘符空闲。首次配置时，若依赖未缓存，构建工具会下载依赖。

在仓库根目录构建并运行：

```powershell
pwsh -NoProfile -File ./scripts/build-release.ps1
.\out\release\WinClipboardX.exe
```

如果只想生成并验证便携版、不启动程序，运行 `pwsh -NoProfile -File ./scripts/run-check.ps1 PortableRelease`。验证通过后才替换 `out/release/WinClipboardX.exe`，并在同目录写入 `report.json` 和 `SHA256SUMS.txt`。重复本地打包不会保留额外的 EXE。需要独立发布包或升级候选包时，给 `scripts/build-portable.ps1` 指定新的 `-OutputDirectory`（升级工具要求 `out/portable/<32 位十六进制包 ID>`）。

### 发布新版本

在 [app.rc](resources/app.rc) 中更新文件版本和产品版本的数值、字符串，并更新[升级说明](resources/UPGRADE.txt)。先把版本提交推到 `main`。准备正式发布时，才创建并推送**这一个版本标签**。以 `0.4.2.0` 为例：

```sh
git tag v0.4.2 main
git push origin refs/tags/v0.4.2
```

执行示例前，确认本地 `main` 正指向要发布的提交。普通 `main` 推送不会发布。新建的正式标签 `vX.Y.Z` 会触发[发布工作流](.github/workflows/release.yml)：先确认标签提交属于 `main`，再构建 Windows x64 EXE，核对其版本（`X.Y.Z.0`）、依赖和内嵌资源。全部通过后，GitHub Release 才会公开 `WinClipboardX.exe` 和 `SHA256SUMS.txt`，全程不需要剪贴板数据库。下载后可用 `(Get-FileHash .\WinClipboardX.exe -Algorithm SHA256).Hash` 对照校验文件。

如果 CI 在发布前失败，在 `main` 修复工作流后可用原标签补发：`gh workflow run release.yml --ref main -f tag=v0.4.2`。它构建的是原标签的源码，不要移动标签。

## 验证改动

| 目的 | 命令（在仓库根目录运行） |
| --- | --- |
| 以只读方式在当前使用的数据库上做默认功能检查 | `pwsh -NoProfile -File ./scripts/run-check.ps1 Test` |
| 在该数据库上测量搜索延迟，超出预算即报错 | `pwsh -NoProfile -File ./scripts/run-check.ps1 Performance -EnforceBudgets` |
| 无需数据库，单独检查窗口和托盘图标 | `pwsh -NoProfile -File ./scripts/run-check.ps1 Regression -SourceFile test_app_icon.cpp` |

前两项在无法安全打开真实库时会失败，不会改用模拟数据。第三项是隔离测试，不能替代前两项。请勿在议题或提交中附上剪贴板内容、数据库或本地测试报告。

运行 `pwsh -NoProfile -File ./scripts/run-check.ps1 TypedPrefix`，模拟输入到 `conn` 时停下，检查首页是否复用后台计数。搜索词完全相同时，后台可以完成正在进行的计数；换词或刷新仍会取消未完成的计数。这项只读诊断会报告延迟，但不强制执行标准搜索预算。

要检查长文本预览，运行 `pwsh -NoProfile -File ./scripts/run-check.ps1 SelectionPreview` 对比首次读取、复用和重新读取，或用 `SupersededPreview` 测试读取途中切换选中项。两项诊断均在只读库上将预览全文与 SQL 结果核对，要求搜索首页至少有两条合格的长文本（原文或单独存放的压缩正文）和一条可预览的短文本。换项测试还必须观测到正在进行的读取。两项均不能替代标准检查。

## 参与开发

请遵循[仓库规范](AGENTS.md)。提交标题使用 `type(scope): 摘要` 格式。摘要和正文可用中文、英文或中英混写，例如 `fix(search): 保留选中的结果` 和 `fix(search): preserve the selected result` 都符合规范。

新克隆的仓库如果还没有使用其他 Git 钩子，运行一次 `git config --local core.hooksPath .githooks` 即可启用提交检查，需要 Python 3。如果已有钩子，请按仓库规范接入检查器，不要覆盖现有钩子。

## 许可证

WinClipboardX 采用 [MIT 许可证](LICENSE)。随程序分发的组件保留各自的许可声明：[zstd](resources/licenses/zstd-LICENSE.txt)、[nlohmann/json](resources/licenses/nlohmann-json-LICENSE.txt)。便携版 EXE 内嵌这三份许可文本。

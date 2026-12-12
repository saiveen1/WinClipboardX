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

**搜索延迟（2026 年 12 月 13 日，UTC+8）：** 在活动库上进行只读 Release 对照测试，首屏 P95 从 `c3ddb76` 的 **155.78 ms 降至 101.30 ms**，每个窗口第一次搜索的首屏中位数从 **155.41 ms 降至 92.30 ms**。优化版另外 36 次重复搜索的首屏中位数为 **84.61 ms**，P95 为 **100.40 ms**。下表为优化版结果。

| 操作 | 样本数 | 中位数（ms） | P95（ms） | P95 目标（ms） |
| --- | ---: | ---: | ---: | ---: |
| 最后一次按键 → 首屏结果离屏绘完 | 42 | 84.96 | **101.30** | 200 |
| 最后一次按键 → 选中条目的长文本预览就绪 | 42 | 99.34 | 121.95 | 500 |
| 处理一次按键的耗时 | 294 | 0.43 | 1.09 | 50 |
| 计划按键时间到实际发送的延迟 | 294 | 7.67 | 14.85 | 35 |
| 派发一条窗口消息的耗时 | 273 | 3.54 | 14.19 | 50 |

三个版本（基线版、分块解压版、分块解压加预取版）在同一台机器上按全部六种先后顺序串行测试。每轮新建一个隐藏的原生窗口，以 35 ms 的字符间隔搜索 `connect` 共 7 次，每次均命中 195 条。首屏和预览的 P95 分别取每版 42 个样本从快到慢排序后的第 40 项。计时不含冷启动或桌面合成。

在连续输入期间，后台线程可以在前缀计数完成后提前准备一条长文本摘要，把部分工作移到末次按键之前。六轮对照中首次搜索均复用了预取摘要，另一次 `Performance -EnforceBudgets` 独立验收的首次搜索则未能复用。该次首屏 P95 为 **154.98 ms**，五项均达标。实际耗时取决于关键词和输入节奏。复测命令见下方「验证改动」。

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

## 参与开发

请遵循[仓库规范](AGENTS.md)。提交标题使用 `type(scope): 摘要` 格式。摘要和正文可用中文、英文或中英混写，例如 `fix(search): 保留选中的结果` 和 `fix(search): preserve the selected result` 都符合规范。

新克隆的仓库如果还没有使用其他 Git 钩子，运行一次 `git config --local core.hooksPath .githooks` 即可启用提交检查，需要 Python 3。如果已有钩子，请按仓库规范接入检查器，不要覆盖现有钩子。

## 许可证

WinClipboardX 采用 [MIT 许可证](LICENSE)。随程序分发的组件保留各自的许可声明：[zstd](resources/licenses/zstd-LICENSE.txt)、[nlohmann/json](resources/licenses/nlohmann-json-LICENSE.txt)。便携版 EXE 内嵌这三份许可文本。

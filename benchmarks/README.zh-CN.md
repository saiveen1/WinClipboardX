# WinClipboardX 性能复盘与实测

[English](README.md) · 简体中文 · [优化决策和实测结论](../design/cpu-optimization.zh-CN.md)

## 动手前先查方法

直接运行 `Methods` 会生成 `out/comparisons/methods.html`，可按领域、结论、是否有逐轮样本筛选。展开条目查看详情和可用的数值复盘链接。无需编译器或剪贴板数据库。加 `-Query` 可在终端按操作、机制、结论、证据或重试条件检索，不区分英文大小写，不解析正则表达式。多个词用空格分隔，结果须同时包含这些词。先查操作，再试同义词或具体方法名。实验编号精确匹配，带后缀的编号单独查。没有命中不能证明从未试过。

```powershell
pwsh -NoProfile -File ./scripts/run-check.ps1 Methods
pwsh -NoProfile -File ./scripts/run-check.ps1 Methods -Query "LTO 撤回"
pwsh -NoProfile -File ./scripts/run-check.ps1 Methods -Query "hash.direct-key-buffer"
pwsh -NoProfile -File ./scripts/run-check.ps1 Methods -Query "P182B"
```

[方法记录](methods/P181-P221.jsonl)每行一个 JSON 对象。一个方法可以测多轮，一个主编号也可以包含多个字母子项或对照方案。记录数包括诊断和失败次数，不能当成独立提速次数。`kept` 表示当时采用，`rejected` 表示撤回，`mixed` 表示存在取舍，`inconclusive` 表示证据不足，`measurement` 表示测量或验证。保留当时的判断，用新记录补充后来改变结论的证据。

写代码前先看已有证据。重试时说明条件变了什么、测到什么结果会改变原决定。用原有的 `area.method-name` 运行 `Compare -Method`，构建前会列出同一方法的所有既往记录。新增记录写入 Git 忽略的 `benchmarks/methods/local.jsonl`，包括编译失败、对照变慢或撤回的方案。`Methods` 会同时检索本地记录和已提交的历史文件。已有历史文件保持不变。写清编号、稳定方法名、结论、英文思路和中文译文、关键证据、值得重试的条件或必须保留的约束。不要写入私人笔记、记录标识或数据路径。已撤回的代码无需随记录保留。 指定方法名时，预检还会列出同一领域内至少有两个单词相同的最多三个方法名，供人工核对。

## 离线重算历史结果

在 Windows 上用 PowerShell 7 从仓库根目录运行下方命令。回放会核对同目录的 SHA-256 校验文件、两个版本和运行顺序，重新统计原始样本，在终端打印对照表，并在 `out/comparisons/replayed/` 生成独立的中文 HTML 报告。无需编译器或剪贴板数据库。

```powershell
pwsh -NoProfile -File ./scripts/run-check.ps1 Replay -Manifest ./benchmarks/replays/P220.json
```

| 档案 | 可复盘内容 | A → B |
| --- | --- | --- |
| [P199](replays/P199.json) | 生成文本在内存库的首次插入和重复刷新 | `54cc5b2` → `21196ac` |
| [P200](replays/P200.json) | 两篇超长原文的指纹、查重、索引词和 SQL 位图 | `54cc5b2` → `21196ac` |
| [P220](replays/P220.json) | 搜索对照，保留了一个候选进程超预算的记录 | `54cc5b2` → `b344112` |
| [P221](replays/P221.json) | 撤回的首屏 SQL 候选，首次绘制六对只赢两对 | `b344112` → 暂存树 `d9518b65` |

仓库随附四组离线回归样本，新检出也能验证。保留了探针记录时的原始数值精度。P199 和 P220 来自三版按六种顺序轮换的对照，提取首尾两个版本时保留了原执行顺序。档案中的进程标识为本机日志的摘要。SHA-256 校验文件可以发现意外变化，不能证明来源可信。

## 重新实测

按[常规 Windows 构建要求](../README.zh-CN.md)准备工具链，保持 `W:` 空闲。命令会编译并执行指定版本的代码，仅选择可信的本地版本。每次对照使用两份隔离源码，各预热一次，再按 AB/BA 交替串行运行。Git 引用在开始时解析一次，默认候选为 `HEAD`。要直接测准备提交的改动，先明确暂存所需文件，使用 `-Baseline HEAD -Candidate INDEX`。未暂存和未跟踪的改动不会进入产品源码快照。测量工具由当前工作区统一提供。 生成文本写入检查使用 PowerShell 7.3 或更高版本，确保按字面传递测试参数。

```powershell
pwsh -NoProfile -File ./scripts/run-check.ps1 Compare -Baseline 54cc5b2 -Candidate b344112 -Workload Search -Pairs 4
pwsh -NoProfile -File ./scripts/run-check.ps1 Compare -Baseline 54cc5b2 -Candidate 21196ac -Workload Capture -Pairs 4
pwsh -NoProfile -File ./scripts/run-check.ps1 Compare -Baseline 54cc5b2 -Candidate 21196ac -Workload Ingest -Pairs 4
pwsh -NoProfile -File ./scripts/run-check.ps1 Compare -Baseline c21ccbb -Candidate HEAD -Workload IngestFile -Pairs 4
pwsh -NoProfile -File ./scripts/run-check.ps1 Compare -Baseline 60853f8 -Candidate HEAD -Workload Pack -Pairs 4
```

新实验可加 `-Method capture.memory-ingest -Experiment P999`，将示例方法和编号改成实际的方法名与未使用的编号。成功后，脱敏样本和校验文件只留在 `out/comparisons/<本次运行>/`。方法记录、逐轮文件和已放弃的代码仅保留在本地。对应的代码提交说明可以简述验证结果。

使用 `-FirstArm B` 可让正式测量从 BA 开始，再跑 AB，版本标识和预热顺序不变。合并重复测量前核对二进制哈希是否一致。暂存树编号用于标明当时的源码状态，重算数值无须在 Git 中长期保留那份代码。

追加方法记录后重新运行 `Methods`，目录会自动关联通过校验的本地样本。`Methods -Query P999` 也会打印可执行的复盘命令。清理本机输出后，目录仍会保留结论和关键数据。新检出的仓库可以直接重算四组固定回归样本。

- **Search** 每进程进行七次标准输入，按键间隔 35 毫秒。首屏拆成一次首次搜索和六次重复搜索。只有一对中的两个进程均完成预取，才会比较首次预取耗时。取消或缺失的工作不能记成更快。仍保留全部搜索样本和超预算进程。严格验收请另跑 `pwsh -NoProfile -File ./scripts/run-check.ps1 Performance -EnforceBudgets`。
- **Capture** 每个样本使用新连接固定只读快照，选取解压后大于 2 MiB 且不超过 64 MiB 的最大两篇压缩正文。必须命中原 ID，完整词序、整篇位图和分块位图必须与库内一致。每进程仅取第一组查重结束、计算词项与位图前的峰值。各段分别计时，只有 `combined_ms` 是指纹与查重的合计。 新对照还要求各进程的文件大小和实际映射大小保持一致。
- 两种真实库模式都要求已有活动库，无法安全打开时直接失败。分组计数和汇总长度只能用于判断可比性，无法保证数据库内容完全没有变化。后续重新测量会受机器负载和库内容变化影响。不要为跑分复制活动库。
- **Ingest** 用隔离测试入口在名称为 debug 的构建目录内实际编译 Release。四组生成文本分别是 64 × 128、8 × 8,192、1 × 262,144 和 1 × 2,097,152 个 UTF-16 单元。每组使用七个独立内存库，每个样本统计整组耗时。不测系统剪贴板或磁盘写入，不能算真实库覆盖。 新运行在第一组最大输入的首次写入和重复刷新完成后、单独验证正文前记录一次进程峰值内存。
- **IngestFile** 仍用生成文本，每批为 4 × 128 或 2 × 8,192 个码元。每组七轮，每轮在隔离测试目录中新建一个临时 WAL 文件库。计时包括正常事务提交，各进程的 SQLite 同步级别须一致。关闭后以只读方式重开验证，准备、校验和清理都不计时。持久性设置、存储卷速度和后台读写可能主导结果。不会写入活动库或系统剪贴板。 新运行同时报告写入线程的百万 CPU 周期，不能把它换算成用户等待的毫秒数。
- **Pack** 单独测量 SQLite 的 `wc_pack` 调用。把 8,388,608 个 UTF-16 单元的生成文本转为 UTF-8，每进程测七次，参数绑定后开始计时，语句返回时结束。同时记录线程周期。在首次压缩完成、独立验证帧之前记录一次进程峰值。逐帧比对完整原文。这个结果不含查重、建索引和提交事务的耗时。

## 查看记录

终端会输出 `out/comparisons/` 下的本次目录。运行时可从 `manifest.json` 查看阶段和工作进程。完成后保存两份 Git 源码归档、共用测量工具、清单和校验和，以及 `summary.json`、`summary.md`、`summary.html`。失败时，可按记录的阶段和进程标识在同一个 comparisons 根目录下查看 `builds/<build_key>/out/checks/<worker>/run.log`。不完整的运行不会生成通过验证的结论。请将本机产物保留在私有位置。 启动器超时不会终止后台进程，工作区会阻止下一次比较，直到上一进程退出或提供退出回执。

中位数在偶数个样本时取中间两数的平均值。P95 取排序后的第 `ceil(0.95 × n)` 个样本。每版合并全部正式原始样本，排除预热。同一对进程中，B 的中位数更低记为一胜。中位数改善时 P95 仍可能变慢。默认测四对，单对只适合检查流程。单独运行 `ComparisonProtocol` 可离线验证回执拒收、构建输入、顺序、样本、方法目录及所有历史数值档案，不需要真实库。

```powershell
pwsh -NoProfile -File ./scripts/run-check.ps1 ComparisonProtocol
```

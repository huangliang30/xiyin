# Round 3 性能基线测试报告

> 日期：2026-12-19
> 说明：本报告记录**本轮优化实施前的基线**（只读测量，未改产品源码）。所有数据均为本机实测，取自 `.tooling/round3_*.ps1` 脚本与原始 CSV；**样本量有限（每个场景 3 次启动、每次 8 秒稳态采样，采样间隔 500ms，统计值为各次启动内采样的中位数/P95，再取跨启动中位数）**。这不是完整 S1~S12 正式验收，未覆盖的场景已明确标注。
> 环境：Windows 11 10.0.26300，Ryzen 7 8845H（8C/16T），16 GB RAM，Radeon 780M + RTX 4060 Laptop，主屏 1536×864（100% 缩放），非管理员。
> 被测程序：`NeteaseMusic/build/NeteaseMusic.exe`（Release，1,785,856 字节，构建于 2026-12-19 20:13；阶段三代码 + 前两轮优化）。

---

## 1. 测试方法

### 1.1 工具

| 工具/脚本 | 用途 |
|---|---|
| `.tooling/round3_bench.ps1` | 8 个 demo/真实场景各启动 3 次，每次 8 秒采样；记录 WS/Private/Commit/GPU Dedicated/Shared/Committed/CPU/线程/句柄；输出 `.tooling/round3_samples.csv` |
| `.tooling/round3_s1.ps1` | 冷启动到窗口可见 / `WaitForInputIdle` 耗时（3 次） |
| `.tooling/round3_login.ps1` | 已登录真实模式 3 次启动、10 秒后采样（资源 + CPU） |
| `.tooling/round3_login_min.ps1` | 已登录真实模式可见 vs 最小化 12 秒后资源/CPU |
| `.tooling/round3_cpu_life.ps1` | 可见 vs 最小化 CPU 与最小化 GPU |
| `.tooling/round3_freeze.ps1` | `--demo` vs `--freeze-demo` vs `--material 3` 的 CPU 对比 |
| PowerShell `Get-Counter` | `\GPU Process Memory(*)\Dedicated Usage\|Shared Usage\|Total Committed`，按 `InstanceName` 含 `pid_<PID>` 过滤；中文系统下 CounterName 本地化，匹配 `Path` 尾部英文 |

### 1.2 指标口径

- **Working Set**：`Process.WorkingSet64`（采样中位数）。
- **Private Bytes**：`Process.PrivateMemorySize64`。
- **Commit Size（近似）**：`PagedSystemMemorySize64 + NonpagedSystemMemorySize64 + PrivateMemorySize64`（.NET Process 无直接 `PagefileUsage` API，故为近似值；与 Windows 任务管理器"提交大小"口径可能略有差异）。
- **GPU Dedicated / Shared / Total Committed**：Windows 性能计数器 `GPU Process Memory` 的 `Dedicated Usage`、`Shared Usage`、`Total Committed`，按进程 PID 求和（多适配器 LUID 聚合）。
- **CPU**：`TotalProcessorTime` 增量 ÷ 墙钟时间 × 100% = 占"单核"百分比；整机百分比 = 单核百分比 ÷ 逻辑处理器数（16）。采样窗口 4 秒。
- **线程/句柄**：`Threads.Count`、`HandleCount`。
- **启动耗时**：`Start-Process` 后到 `MainWindowHandle != 0`（可见）与 `WaitForInputIdle` 的毫秒数。
- **页面响应耗时**：**未测量**（需要 UI 自动化/埋点；见 §5 未覆盖项）。

### 1.3 备注

- PowerShell 采样脚本为 UTF-8 带 BOM（否则 PowerShell 5.1 读中文路径会乱码）。
- `--demo` 的首页/搜索/喜欢/歌单/歌词/播放页通过 `--page <name>` 选择（不联网）；真实模式用已保存的登录凭据（Credential Manager `NeteaseMusic/NeteaseCloudMusic/session-v1`）。
- 采样期间其它进程活动未完全隔离（聊天/IDE 等背景程序存在）；数据为相对对比用，不是绝对环境基准。

---

## 2. 已有实测数据（优化前基线）

### 2.1 S 场景（demo 与未登录真实模式；3 次启动 × 8 秒采样，500ms 间隔）

数据来自 `.tooling/round3_samples.csv`（24 行样本），下表为各场景跨 3 次的代表值（中位数；P95 列取自单次采样的 95 分位中位数）：

| 场景 | WS (MB) | WS P95 | Private (MB) | GPU Ded (MB) | GPU Shared (MB) | GPU Commit (MB) | CPU 单核% | 线程 | 句柄 | InputIdle (ms) |
|---|---|---|---|---|---|---|---|---|---|---|
| S2 空闲 demo | 101.2 | 104.7 | 135.4 | 74.5 | 13.4 | 91.3 | 60.4 | 99 | 890 | 462 |
| S2b 空闲真实（未登录） | 114.6 | 122.4 | 146.3 | 74.4 | 13.6 | — | 58.5 | 106 | 1089 | 539 |
| S3 首页 demo | 103.6 | 103.6 | 137.5 | 74.7 | 13.2 | — | 58.0 | 99 | 890 | 427 |
| S4 搜索页 demo | 102.6 | 102.6 | 134.1 | 71.5 | 12.3 | — | 56.8 | 99 | 890 | 434 |
| S6 喜欢列表 demo | 103.0 | 103.0 | 134.2 | 71.6 | 12.3 | — | 58.3 | 99 | 890 | 436 |
| S7 歌单页 demo | 101.9 | 101.9 | 132.3 | 71.5 | 12.2 | — | 58.7 | 99 | 890 | 431 |
| S8 歌词页 demo | 103.4 | 103.4 | 137.4 | 73.3 | 12.8 | — | 58.4 | 99 | 890 | 438 |
| S9 播放页 demo（`--demo-track 1`） | 102.6 | 102.6 | 135.0 | 74.5 | 12.8 | — | 58.7 | 99 | 890 | 432 |

> 注：Commit 列仅 S2 有值（首次脚本版本）；其余场景的 Commit 近似值未在最终 CSV 中记录，见 §5 未覆盖项。InputIdle 为 `Start-Process` 到 `WaitForInputIdle` 的时间，非严格首帧耗时。

### 2.2 已登录真实模式（3 次启动，10 秒后采样 4 秒 CPU；凭据为当前已登录账号）

| 指标 | 样本 1 | 样本 2 | 样本 3 | 中位数 |
|---|---|---|---|---|
| Working Set (MB) | 113.8 | 114.9 | 115.1 | 114.9 |
| Private Bytes (MB) | 144.3 | 147.8 | 149.3 | 147.8 |
| GPU Dedicated (MB) | 75.8 | 75.8 | 74.5 | 75.8 |
| GPU Shared (MB) | 13.4 | 13.4 | 13.8 | 13.4 |
| CPU 单核% | 57.35 | 57.80 | 61.71 | 57.80 |
| 线程 | 106 | 106 | 106 | 106 |
| 句柄 | 1085 | 1089 | 1089 | 1089 |

另一次单独测量（`round3_login_min.ps1`）：
- 已登录可见：CPU 53.83% 单核，WS 117.1 MB，Private 148.5 MB，GPU Ded 74.4 MB，Shared 13.3 MB，线程 106，句柄 1089。
- 已登录最小化 12 秒：CPU 0.78% 单核，WS 116.5 MB，Private 147.4 MB，GPU Ded 74.4 MB，Shared 13.1 MB，线程 105，句柄 1085。

### 2.3 冷启动（`--demo`，`round3_s1.ps1`，3 次）

| 样本 | 窗口可见 (ms) | InputIdle (ms) | 可见时 WS (MB) | 可见时 Private (MB) | GPU Ded (MB) | 线程 | 句柄 |
|---|---|---|---|---|---|---|---|
| 1 | 503 | 506 | 120.4 | 146.3 | 74.9 | 100 | 892 |
| 2 | 458 | 458 | 109.3 | 141.8 | 74.7 | 100 | 892 |
| 3 | 453 | 454 | 126.1 | 145.8 | 74.6 | 100 | 892 |
| 中位数 | **458** | **458** | 120.4 | 145.8 | 74.7 | 100 | 892 |

> 这是"进程启动 → 窗口句柄可见"的耗时，**不是首帧渲染完成耗时**；首帧耗时未打点（见 §5）。

### 2.4 CPU 生命周期对比（`round3_cpu_life.ps1` / `round3_freeze.ps1`）

| 状态/参数 | 单核 CPU% | 整机 CPU%（÷16） |
|---|---|---|
| `--demo` 可见（播放演示曲） | 60.07 | 3.75 |
| `--demo` 最小化 12 秒 | 0.78 | 0.05 |
| `--demo --freeze-demo` 可见（静止） | 60.54 | 3.78 |
| `--demo --material 3` 可见（纯色材质） | 56.62 | 3.54 |
| 已登录真实模式可见 | 53.83 | — |
| 已登录真实模式最小化 12 秒 | 0.78 | — |

**关键结论**：可见窗口无论静止与否、无论是否使用玻璃材质，CPU 都约为单核 56~61%；最小化后事件等待降到 0.78%。→ 空闲 CPU 的主要来源是可见窗口的 60fps 渲染循环本身（缺少静止降帧/按需重绘机制），而不是玻璃或某个动画。

### 2.5 GPU 内存对比（应用内部估算 vs 系统计数器）

| 资源（1220×760 客户区，RGBA8） | 估算大小 | 说明 |
|---|---|---|
| 交换链 2 缓冲 | 7.07 MiB | `1220×760×4×2` |
| 1/2 scene target（`stage/source`） | 0.88 MiB | 最小化 8 秒后 `releaseIdleGlass` 释放；恢复重建 |
| `compositeSource`（全分辨率） | 3.54 MiB | 有局部 glass job 时惰性创建；无 job 帧末释放；隐藏时释放 |
| 字体图集 | 8.00 MiB | 1024×2048（日志 `font_atlas a=1024 b=2048`；登录后 `extra=37`） |
| 封面纹理（`Covers`） | 预算 12/24/4 MiB | 实测常用远低于软预算（demo 约几 MiB） |
| 壁纸/缩略图/ImGui/渲染器状态 | <1 MiB | 预设壁纸+4 缩略图等 |
| **应用自持纹理小计** | **约 15~18 MiB（可见常态）** | 不含驱动/对齐/DWM |

系统计数器实测（同状态）：

| 状态 | GPU Dedicated | GPU Shared | 合计 |
|---|---|---|---|
| 可见（`--demo`） | ~74.5 MB | ~13.4 MB | ~87.9 MB |
| 最小化 12 秒（`--demo`） | ~75.8 MB | ~13.3 MB | ~89.1 MB |
| 已登录可见 | ~74.4~75.8 MB | ~13.3~13.8 MB | ~88~89 MB |
| 已登录最小化 12 秒 | ~74.4 MB | ~13.1 MB | ~87.5 MB |

**结论**：应用自持纹理估算 ~15~18 MiB，而系统计数器 Dedicated ~74.5 MB，最小化后几乎不变 → 约 55~60 MB 为 D3D11 驱动、DWM 合成与计数器口径造成的不可直接释放部分。**必须先引入 `IDXGIAdapter3::QueryVideoMemoryInfo` 拆分 Dedicated/Shared/CurrentUsage/Budget，才能确定应用可控边界**（本轮 A0 任务）。

---

## 3. S1~S12 场景覆盖情况

| 编号 | 场景 | 本轮是否已测 | 说明 |
|---|---|---|---|
| S1 | 冷启动 | **部分**（窗口可见 ~458ms；首帧/分段耗时未测） | 需加入打点后补测 |
| S2 | 空闲 | **已测**（S2 demo / S2b 真实未登录 / 登录态） | 见 §2.1/2.2 |
| S3 | 首页 | **已测 demo**（S3；真实未登录归入 S2b） | 真实登录首页数据见 §2.2 |
| S4 | 搜索 | **部分**（demo 页面；真实搜索网络/输入未测） | `--search-interaction-test` 仅覆盖交互夹具 |
| S5 | 登录 | **未完成正式采样** | 登录态资源已由 `round3_login.cs` 测得；扫码登录过程耗时未测 |
| S6 | 喜欢列表 | **已测 demo**（757 首真实喜欢已登录态含于 §2.2） | 真实喜欢页未单独采样 |
| S7 | 歌单浏览 | **已测 demo**（真实歌单打开未测） | — |
| S8 | 歌词显示 | **已测 demo 歌词页**（真实歌词滚动未测） | — |
| S9 | 正常播放 | **未完成**（演示模式播放页已测；真实在线播放需可播资源与音频输出） | 需真实可播曲目与长时间采样 |
| S10 | 快速滚动 | **未完成正式采样**（滚动夹具存在：`--smooth-list-interaction-test` 等） | 需自动化滚动 + 图集重建计数 |
| S11 | 最小化 | **已测**（demo 与登录态 12 秒后） | — |
| S12 | 托盘后台播放 | **未测**（`closeToTray` 默认关闭，需打开后 WM_CLOSE 或托盘面板） | 需托盘隐藏路径采样 + 后台播放 |

---

## 4. 数据解读与与目标差距

| 任务书目标 | 当前基线 | 差距/说明 |
|---|---|---|
| Release EXE ≤5 MB | 约 1.79 MB | 已达标 |
| 空闲 RAM <30 MB | WS ~101 MB（demo）/ ~115 MB（登录）；Private ~135/148 MB | 未达标；主要来自 D3D11/DWM/WIC/DirectWrite/WinRT 等运行时 + 进程堆 |
| 正常播放 RAM <60 MB | 未测（demo 播放页 WS ~103 MB） | 未达标/未测 |
| 空闲 GPU <20 MiB | Ded ~74.5 MB（应用自持约 15~18 MiB） | 未达标；需 QueryVideoMemoryInfo 拆分后再评估可优化空间 |
| 托盘 GPU <10 MiB | 最小化 12 秒后 Ded ~74.4~75.8 MB | 未达标；当前 `releaseIdleGlass` 释放量对系统计数器影响很小（总量为驱动/DWM 主导） |
| 图片并发 ≤3 | 3 个图片 Worker | 已达标 |
| 后台 CPU 接近 0% | 最小化 0.78% 单核；**可见空闲 60% 单核** | 隐藏态接近 0；可见空闲是最大问题（A1 目标） |

---

## 5. 未覆盖与后续补测项

1. **首帧耗时与启动分段**：需在 `wWinMain` 添加只读时间戳（`GetTickCount64`/`diag`），分解 `Gpu::init`、`FontPlan::make`、`App` 构造、首帧 `Present`。
2. **S1 冷启动正式测量**：多轮（≥10 次）冷启动取中位数/P95，区分冷/热缓存。
3. **S4 真实搜索**（输入 → 结果 → 页面响应耗时）。
4. **S5 扫码登录全流程耗时与资源峰值**（需实机扫码，无法自动）。
5. **S9 真实在线播放**：需要可播曲目/音频输出，测量播放 60s 的 WS/Private/CPU/GPU 及播放中断/恢复。
6. **S10 快速滚动**：需要 UI 自动化滚动（或注入滚动事件），统计滚动期间 `font_atlas` 重建次数、CPU 峰值与掉帧。
7. **S12 托盘后台播放**：开 `closeToTray` 后关闭到托盘，测量播放中托盘的 CPU/GPU/内存与唤醒恢复耗时。
8. **页面响应耗时**：各主要页面（首页/搜索/喜欢/歌单/播放/歌词/评论/设置）切换的点击→完整帧耗时（中位数/P95）。
9. **GPU 精确测量**：`IDXGIAdapter3::QueryVideoMemoryInfo`（Local/NonLocal 的 Budget/CurrentUsage）与系统计数器对比、应用内部纹理统计（A0 实施内容）。
10. **Commit Size 精确口径**：当前用 .NET 属性近似；后续用 `GetProcessMemoryInfo`（`PROCESS_MEMORY_COUNTERS_EX::PrivateUsage/PagefileUsage`）或性能计数器 `Private Bytes`/`Virtual Bytes` 校准。

---

## 6. 复测计划（优化后）

每项优化实施后按 §1 同一脚本、同一时长复测对应场景，并记录：
- 优化前/后：WS、Private、Commit、GPU Dedicated、GPU Shared、CPU（单核/整机）、线程、句柄；
- 优化项专项指标：如 A1 的 Present 次数/静止 CPU、A2 的 `font_atlas` 重建次数、A3 的 `sync()` 耗时/请求次数、A5 的启动分段耗时；
- 测试结果与未覆盖项说明。

**禁止伪造**：任何未实际运行的测试/场景必须标注"未测"；数据必须来自真实采样。

---

## 7. 优化后复测（A0~A6 实施后）

完整结果见 [round3_results.md](round3_results.md)。核心变化：

| 场景/指标 | 优化前 | 优化后 |
|---|---|---|
| `--demo --freeze-demo` 可见静止 CPU（单核） | 60.54% | 5~6%（3 次中 2 次 5~6%，另一次 18%） |
| 真实模式未登录空闲 CPU（S2b，单核） | 58.5% | 0.9% |
| 已登录真实模式空闲 CPU（单核） | 57.8% | 4.3~30.8%（加载完成后进入空闲等待） |
| 最小化 CPU（单核） | 0.78% | 0.39% |
| 冷启动窗口可见 | 453~503 ms | 76~78 ms（冷启动 389 ms） |
| 启动分段（boot_*） | 未测 | window 0 / gpu 266 / fonts 375 / present 547 ms |
| `--demo` 播放态 CPU（单核） | 59.28% | 57.7~58.9%（保持 60fps 动画） |
| GPU Dedicated（demo/登录） | 74.5~75.8 MB | 74.4~74.8 MB（应用自持 ~24~29 MiB，其余为驱动/DWM） |
| WorkingSet（demo/登录） | 101~115 MB | 92~116 MB（波动） |
| 线程 / 句柄（demo） | 99 / 890 | 87~99 / 747~863 |

未改变的目标差距：空闲 RAM<30 MB、空闲 GPU<20 MiB、托盘 GPU<10 MiB 仍未达标（驱动/DWM/运行时为主）；`ctest` 32 项 31 通过（唯一失败为既有 1536×864 屏幕分辨率限制）。

# Round 4 性能基线测试方案（优化前）

> 阶段：第四轮 **第一阶段产出（只读基线与测试方案，未修改产品源码）**。
> 日期：2026-12-20
> 环境：Windows 11 10.0.26300，Ryzen 7 8845H（8C/16T），16 GB RAM，Radeon 780M + RTX 4060 Laptop，主屏 1536×864，非管理员。采样期间其它桌面程序（聊天/IDE 等）未隔离，数据用于相对对比而非绝对基准。
> 被测二进制：`NeteaseMusic/build/NeteaseMusic.exe`，2026-12-20 03:47:45，1,793,024 字节（Release）。**注意**：源码中 2026-12-20 04:01 的字形修复（`FontPlan::observe` / 首页 `observeGlyph`）因当时运行实例占用 exe 而未能链接进该二进制；阶段二开工前应先重链（见 §5 缺口 0），下述基线中 round3 数据来自 2026-12-19 的 post-A 构建（1,792,512 字节），与当前 exe 仅差上次着色器/字形两处修复之外的代码无差异。

---

## 1. 指标定义（统一口径）

| 指标 | 定义 / 采集方式 | 备注 |
|---|---|---|
| Working Set | `Process.WorkingSet64`，采样期逐点中位数 | 取进程当前物理工作集 |
| Private Bytes | `Process.PrivateMemorySize64`，中位数 | 提交的私有字节 |
| Commit | 用 P/Invoke `GetProcessMemoryInfo` 的 `PROCESS_MEMORY_COUNTERS_EX::PrivateUsage`（或 `PagefileUsage`）取 `Commit` 口径；旧脚本用的是 .NET 属性求和近似值，**Round 4 起改用精确 API**，旧数据注明“近似” | 任务管理器“提交大小”近似对齐 |
| GPU Dedicated Memory | Windows 性能计数器 `\GPU Process Memory(*)\Dedicated Usage`，按 `InstanceName` 含 `pid_<PID>` 过滤并对该 PID 所有 LUID 实例求和，采样中位数 | **进程级口径**，硬件显存；任务管理器同源 |
| GPU Shared Memory | `\GPU Process Memory(*)\Shared Usage` 同上 | 共享系统内存 |
| GPU Total Committed | `\GPU Process Memory(*)\Total Committed` 同上（可选） | 参考 |
| GPU Engine 利用率 | `\GPU Engine(*)\Utilization Percentage`，按 `pid_<PID>` 过滤求和（百分比，可能跨引擎重复计，记录原始求和与引擎明细） | 仅用于验证后台“无 GPU 渲染活动”，不做显存口径 |
| 适配器预算/用量 | `IDXGIAdapter3::QueryVideoMemoryInfo(0, LOCAL/NON_LOCAL)` 的 Budget/CurrentUsage（`--gpu-mem-report` 的 `gpu_mem` 事件） | **适配器全局**，不是进程占用，仅作背景参考（round3 已证实 localUsage≈budget 为 GB 级全适配器值） |
| 应用自持 GPU 资源 | `Gpu::MemoryReport`（`--gpu-mem-report` 的 `gpu_mem_app`/`gpu_mem_app2`/`gpu_mem_frame`）：swapchain、scene、composite、font atlas、covers、wallpaper（KiB） | 用于证明应用对象是否释放（Round 4 扩展为含“挂起后=0”断言） |
| 进程 CPU 平均占用 | 单核百分比：`ΔTotalProcessorTime / Δwall × 100%`；整机百分比 = 单核% ÷ `Environment.ProcessorCount`（16）。采样窗口取整段（如 60s/300s），同时记录逐 500ms 最大值 | 旧 round3 用 4–8s 窗口；Round 4 至少 60s，S7/S8 为 300s |
| 后台线程数量 | `Process.Threads.Count`（中位数） + 应用自有线程分类（见分析 §4.2；Round 4 可加线程名/起始地址标签用于分解） | 自有：SharedPool 3 + AudioPlayer 1 + AppPeakMeter 1（最大 5） |
| 句柄数量 | `Process.HandleCount`（中位数） | — |
| 网络请求数量 | ① 本地 mock API (`--api`) 的 HTTP access log 按路径计数（权威）；② 应用 `diag` 事件计数（`recommend_start/liked_start/play_request/lyrics_ok/stream_reply/...`，Round 4 新增通用 `net` 分类计数） | 用于断言“后台无操作请求 = 0”；不记录 URL/查询内容到日志 |
| 磁盘读写 | P/Invoke `GetProcessIoCounters`：`ReadTransferCount`、`WriteTransferCount` 的 Δ/Δt（KiB/s 与总量），另可对照 `\Process(*)\IO Read/Write Bytes` | 记录启动阶段、稳态阶段分开统计；注意 pref 存档与封面磁盘缓存 |
| 启动耗时 | ① 窗口可见：`Start-Process` → 主窗口 `IsWindowVisible`（现有 `round3_s1.ps1` `HandleVisibleMs` 口径）；② 首帧：`diag` 的 `boot_present`；③ 可播放：新增 `boot_audio_ready`（进程启动 → `audio_state=Playing` 或首次 `audio_clock_running`）；④ 分段：`boot_window/boot_gpu/boot_imgui/boot_app/boot_fonts/boot_present` | 冷/热缓存分别记录（冷启动前清空 standby list 需管理员，非管理员环境只记录“进程首次启动”）；`--start-hidden` 场景另测首次显示→首帧耗时 |
| 切歌耗时 | `diag`：`play_request` 时间戳 → `stream_reply` → `audio_state=Playing`/`audio_clock_running`；分别记录“请求 URL 耗时”“首帧可听耗时”（各取 5 次中位/范围） | 后台切歌（隐藏）与前台切歌分开测；S9 |
| 播放稳定性 | 播放期间每 500ms 记录 `AudioStatus.position` 相对墙钟的推进比（目标 1.00±0.02）；`audio_state=Error` 次数/错误码；`stream_fail/stream_empty/lyrics_fail` 次数；`audio_clock_running` 是否出现；进程未崩溃/WER；人工听感（爆音/中断）记录 | S4/S7/S12；网络断开重连 S10 |
| 后台 UI 渲染次数 | Round 4 新增 `diag` 计数：`present_count`、`draw_view_count`（`DrawView` 调用次数）在后台稳态 300s 内的增量 = **0** | 当前可用 `Present` 代码路径 + 新增计数器验证 |
| 唤醒次数 | Round 4 新增：音频线程 wakeup、PeakMeter wakeup、主循环 `MsgWaitForMultipleObjects` 返回/超时次数（每 30s/总计） | 用于验证事件驱动降唤醒 |
| 图片下载并发 | 由 `Covers::pending.size()` 上界（=3）与 mock API 日志并发峰值共同验证 | 已在 `Covers::admit` 限制 `workers.size()==3` |

**禁止**：把 `QueryVideoMemoryInfo` 的 Local 数字当进程显存；把任务管理器单一时刻数字当“优化后仍存在资源”的证据；任何未实际运行的采样必须标“未测”。

---

## 2. 数据采集方法

### 2.1 现有工具与脚本（round3）

| 文件 | 内容 | 已知限制（Round 4 不直接复用为新基线脚本） |
|---|---|---|
| `.tooling/round3_bench.ps1` | 8 个 demo/真实场景 × 3 次启动 × 8s 采样（500ms 间隔），记录 WS/Private/Commit 近似/GPU Ded/Shared/Committed/CPU/线程/句柄 | `Stop-Process -Name NeteaseMusic` **会杀掉所有同名实例**；3 次、8s 太短；无 S5/S7/S8/S9/S10/S11/S12；无网络/磁盘/唤醒/Present 计数；Commit 是近似口径 |
| `.tooling/round3_s1.ps1` | 冷启动窗口可见/InputIdle 耗时（3 次），窗口可见时资源 | 未测首帧/可播放时间 |
| `.tooling/round3_login.ps1` / `round3_login_min.ps1` | 真实登录可见 3 次 10s 后采样 4s CPU；可见 vs 最小化 12s | 真实账号依赖；最小化仅 12s；无托盘隐藏 5min |
| `.tooling/round3_cpu_life.ps1` / `round3_freeze.ps1` | 可见/最小化/纯色材质的 CPU 对比（`Get-Process` 差值） | 每次强制结束所有实例 |
| `--gpu-mem-report`（应用内） | 可见第 2/120 帧与最小化 8s `releaseIdleGlass` 后输出 `gpu_mem*`（KiB） | 数值为内部估算 + 适配器全局；不覆盖挂起/恢复状态 |
| `diag` 日志 | `%LOCALAPPDATA%\NeteaseMusic\logs\neteasemusic-<pid>.log`（真实模式总是开启；仅数值事件，最多 8000 行） | 无网络统一计数/Present 计数/唤醒计数（Round 4 增加） |

### 2.2 Round 4 采集流程（R4-05 实施后执行）

1. **进程选择**：`perf-round4.ps1` 以 `-Launch` 启动自己的被测进程并只记录该 PID；脚本退出/清理只 `Stop-Process -Id $ownPid`。**禁止**按进程名结束，因为用户可能同时运行自己的 NeteaseMusic 实例（本轮分析时就有 PID 26012 在运行）。若用 `-Pid` 观测已有实例，只读采样，不结束它。
2. **隔离测试 profile**（R4-05 新增）：`--data-dir <workspace\.tmp_bench\profile>` + `--profile-test`（内存/文件会话，不写注册表/凭据管理器/用户 `%LOCALAPPDATA%`）；或使用 `--api http://127.0.0.1:<port>` 指向本地 mock API（提供账号/推荐/喜欢/歌单/播放 URL/歌词/评论/电台/短音频流；可切换 failure/latency 模式），避免依赖真实账号与外网并保证可重复。
3. **每个场景 5 次**（不同进程实例），每次记录：
   - 外部采样（500ms 一点）：WS、Private、精确 Commit、GPU Dedicated/Shared/Committed、GPU Engine、CPU（总窗口均值 + 逐点最大）、线程、句柄、IO 读写字节；CSV 每行 `Scenario,Run,TimestampMs,...`。
   - 应用内计数（退出或场景结束时输出 `--perf-json`）：`present_count`、`draw_view_count`、`net` 分类计数、`wake_*`、`gfx_suspend/resume` 次数、`boot_*`、`play_request/stream_reply/audio_state` 时间戳、`font_atlas` 尺寸/次数。
   - 复算：中位数 + 最小/最大值（或 P95）；CSV 保存在 `docs/round4_benchmark_runs/`（或任务约定路径，阶段二定）。
4. **GPU 采样的两个视角**：
   - 进程级：`Get-Counter '\GPU Process Memory(*)\Dedicated Usage'`（按 PID 过滤求和）——作为**主判定**；
   - 应用内部：`gpu_mem_app*`——证明应用持有对象是否真的释放；
   - 适配器级 `gpu_mem`——仅参考并在报告注明“全适配器，不是本进程”。
   背景：`DWM`/驱动可能延迟回收；每次状态切换后等待 ≥10s（可配置 settle）再采样稳态窗口。
5. **采样窗口**：S1 启动阶段逐事件；S2/S3 60s；S4 60s；S5/S6 隐藏/最小化后 60s（验证转换与资源释放）；S7/S8 300s（5 分钟）；S9 连续 10 首切歌；S10 断网 20s + 恢复 40s；S11 全屏遮挡 60s；S12 恢复后 60s。每次 500ms 间隔（IO/CPU 用进程时间差，不依赖逐点）。
6. **电源/显示固定**：插电、性能模式、屏幕不自动关闭；固定窗口大小（`--width 1220 --height 760 --scale 100` 或记录默认实际物理尺寸/缩放）；同分辨率/DPI；测试前确认没有其它 NeteaseMusic 实例干扰任务栏/热键（脚本提示，不终止）。
7. **失败/中止处理**：进程崩溃/提前退出：记录退出码、WER 事件、diag 日志尾部；该次重跑并注明；不纳入中位数。

### 2.3 计划新增的夹具（R4-05 实现，详见计划文档）

- `--start-hidden`、`--auto-hide-after <s>`、`--auto-restore-after <s>`、`--auto-minimize-after <s>`、`--play-saved`、`--perf-json <path>`、`--data-dir <dir>`（+ 测试会话隔离）；
- 全屏遮挡夹具（S11）：前台全屏测试窗口覆盖主屏/播放器窗口（复刻“游戏全屏”）；
- 本地 mock API（`--api` 已支持本地 HTTP）：可切换断网/延迟/错误/短音频流；
- 应用内计数器：`present_count`、`draw_view_count`、`net` 分类、`wake_*`、`gfx_suspend/resume`、`boot_audio_ready`、`font_bake_ms`。

---

## 3. 测试场景（S1–S12）

所有场景均 5 次重复（除 S1 可按 5 次冷/热混合记录），取中位数与最小/最大波动范围。表中“网络请求”指本地 mock API 日志计数。

| 场景 | 测试内容与状态 | 驱动方式 | 采样窗口 / 重点指标 | 预期（目标） |
|---|---|---|---|---|
| **S1 冷启动** | 未登录/已登录均可；正常前台启动 | 启动 → 窗口可见 → 首帧 | 启动分段 `boot_window/gpu/imgui/app/fonts/present`；窗口可见 ms；到可播放 ms（若 `--play-saved`）；启动峰值 WS/GPU/线程；`--start-hidden` 对照组（应无 `boot_gpu`/字体） | 正常启动不退化于 round3（窗口可见 76–78ms 热/389ms 冷；present 516–797ms 真实）；隐藏启动不初始化 D3D/字体 |
| **S2 启动后不登录** | 无会话，未登录；可见空闲 | 启动、无操作 | 60s：CPU、WS/Private/Commit、GPU、线程/句柄、网络请求（期望 0，登录/推荐数据按 R4-04 延迟到显示后且未登录时不发推荐？见下注）、磁盘 IO | 稳态空闲 CPU 小（A1 已把未登录空闲降到 0.9% 单核；Round 4 目标 ≤0.1% 后台口径另见 S8）；无周期请求 |
| **S3 登录但不播放** | 已登录（测试会话/真实），可见首页加载完成，不播放 | 启动、等加载完、静置 | 60s 稳态：CPU、内存/GPU、网络请求（稳态 0）、线程/句柄 | 稳态无周期请求；后台隐藏时 GPU 按 R4-02 释放（另测隐藏版） |
| **S4 正常播放歌曲** | 已登录，播放队列开始播放（本地桩或真实可播流） | `--play-saved` 或 mock 队列；前台可见 | 60s：CPU（可见播放预计仍较高，记录）、GPU、内存、播放稳定性（位置推进比 1.00±0.02、无 Error）、网络请求（播放 URL 1 次/首 + 按需） | 音频稳定无爆音/中断；不降音质；前台可见渲染维持 |
| **S5 播放时隐藏窗口** | 播放中 → `ShowWindow(SW_HIDE)`/托盘隐藏（`--auto-hide-after`） | 隐藏前 10s 播放稳态 → 隐藏后 10s settle → 采样 60s | 隐藏后：`present_count` 增量=0、`draw_view_count`=0；CPU、GPU Ded 前后（挂起后应用自持=0）、内存、线程/句柄、网络请求=0；音频仍 Playing | 隐藏后 0 渲染；宽限期后图形挂起；播放不中断 |
| **S6 播放时最小化** | 同 S5，但用 `SW_MINIMIZE`（`--auto-minimize-after`） | 同上，最小化后采样 60s | 同 S5 + 还原到前台后首帧/音频状态 | 同 S5；最小化恢复不抢焦点改变音频 |
| **S7 托盘后台播放 5 分钟** | 播放中关闭到托盘（`closeToTray=1` + WM_CLOSE 或托盘隐藏菜单） | `--auto-hide-after` 等；5 分钟（300s）采样 | 300s：CPU 单核均值（目标 ≤0.1%）、WS/Private/Commit、GPU Ded/Shared（挂起后与 5 分钟末）、线程/句柄、网络请求=0、磁盘 IO、唤醒计数、音频位置推进比/错误 | 背景似不存在：CPU ≤0.1%（单核均值，若 MF 解码导致超限需分解 UI/音频线程并如实报告）、0 渲染、0 无操作请求、无 Error/中断 |
| **S8 后台暂停 5 分钟** | 播放中 → 暂停 → 托盘后台隐藏 | `--play-saved` 播放数秒 → 暂停 → 隐藏；300s | 300s：CPU（应 ≤0.1%，接近 0）、音频线程无周期唤醒、网络请求=0、内存/GPU、线程/句柄 | 暂停后无音频轮询/无 UI 渲染/无请求；恢复后能继续播放 |
| **S9 后台连续切歌** | 后台隐藏状态下连续 10 首切歌（本地短音频 6–10s/首，或按 ended/next 夹具） | `--api` 本地桩自动短曲 + 隐藏；逐首记录日志 | 每首 `play_request→stream_reply→audio_state=Playing` 延迟；CPU/GPU 峰值；网络请求=10 次 playStream（+降级重试）；无歌词/评论请求；音频不中断 | 仅必需播放 URL 请求；切歌及时（事件唤醒后延迟不因 100ms 轮询放大）；无失败/错误累积 |
| **S10 后台断网和恢复** | 后台播放中，mock API 断网 20s 再恢复；或切歌时断网 | mock 控制开关；记录请求时间线 | 断网期间：请求次数有界（无快速重试循环）、AudioState Error/缓冲行为、CPU；恢复后：下一次切歌/重试可用；无崩溃 | 无无限快速重试；恢复后可继续播放；错误提示正确（后台不弹窗/不抢焦点） |
| **S11 游戏全屏期间播放** | 播放中，切换到一个覆盖主屏的全屏前台窗口（模拟游戏，或用 `--occlude-fixture`/现有全屏测试） | 启动全屏夹具 → 60s → 关闭夹具 | 60s 内：`present_count`/`draw_view_count` 增量=0；`GetForegroundWindow()` 仍是全屏窗口（无抢焦点）；音频 Playing/位置推进正常；CPU/GPU 对比 S4 | 进入后台渲染停摆 + 可进入 GPU 挂起；不打断游戏焦点/播放 |
| **S12 后台恢复前台并继续播放** | 从 S7（托盘后台播放中）恢复到前台 | 托盘恢复/ShowWindow；记录恢复动作 → 首帧时间 | 恢复耗时（动作→首帧 `Present`）；恢复后的 CPU/GPU/内存；`audio_clock_running` 持续、`audio_state` 仍 Playing、无重复 `play_request`；截图/字形正常（回归字形修复） | 恢复不重新请求/不重启音频；首帧正常无 `?` 字形；恢复延迟在可接受范围（记录实测，目标 <500ms L2 或 <200ms L1，按实现确定） |

> **S2 注**：`App` 构造函数目前会调用 `refresh()`（公共推荐）与 `account()`。R4-04 之后未登录+隐藏/未显示时应该 0 请求；若可见首页需要推荐内容，则首次显示后的推荐请求属于“界面展示请求”，需在报告中区分“启动阶段（显示前）”与“显示后页面加载”。无论哪种，**稳态无操作 60s 内**应 0 请求。
>
> **“后台”定义**：S5/S6/S7/S8/S9/S10/S12 的“后台”指窗口不可见/最小化（`IsIconic || trayWindow.hidden()`）；S11 额外验证“可见但被全屏全覆盖遮挡”的后台路径（R4-01 落地后生效）。

---

## 4. 优化前基线

### 4.1 round3 优化后（A0–A6，2026-12-19）：当前代码（post-A）的官方基线

数据来自 `docs/round3_results.md`、`.tooling/round3_after_samples.csv`（3 次启动 × 8s 采样，500ms 间隔；表中为跨 3 次中位数）：

| 场景 | WS MB | Private MB | Commit MB（近似） | GPU Ded MB | GPU Shared MB | GPU Commit MB | CPU 单核% | 线程 | 句柄 |
|---|---|---|---|---|---|---|---|---|---|
| S2 空闲 demo（`--demo`，演示曲在播） | 106.0 | 140.5 | 141.4 | 74.5 | 13.3 | 91.3 | 58.97 | 99 | 860 |
| S2b 真实未登录空闲 | 105.1 | 141.7 | 142.6 | 74.6 | 13.7 | 91.7 | 0.86 | 95 | 967 |
| S3 首页 demo | 95.4 | 134.7 | 135.6 | 74.7 | 13.4 | 91.8 | 60.77 | 87 | 747 |
| S4 搜索页 demo | 96.7 | 133.6 | 134.4 | 71.5 | 12.4 | 87.0 | 59.41 | 87 | 747 |
| S6 喜欢列表 demo | 92.3 | 127.6 | 128.4 | 71.7 | 12.1 | 86.7 | 58.88 | 87 | 747 |
| S7 歌单页 demo | 104.7 | 136.1 | 137.0 | 71.5 | 12.2 | 86.7 | 58.83 | 99 | 862 |
| S8 歌词页 demo | 105.3 | 137.1 | 138.0 | 73.3 | 12.9 | 89.1 | 59.57 | 99 | 862 |
| S9 播放页 demo（`--demo-track 1`） | 105.5 | 138.4 | 139.3 | 74.4 | 12.8 | 90.1 | 56.93 | 99 | 863 |

其它 round3 post-A 观测：

| 状态/指标 | 数值 |
|---|---|
| 登录态可见（3 次 10s 后 4s CPU） | WS 115.1~115.7 MB；Private 145.2~150.7 MB；GPU Ded 74.6~74.8 MB；Shared 13.2~13.7 MB；CPU 单核 4.30 / 27.73 / 30.83%（加载后时点不同）；线程 106；句柄 1064~1068 |
| 已登录最小化 12s | CPU 单核 0.39%；WS 116.0 MB；GPU Ded 74.4 MB；Shared 13.1 MB；线程 105；句柄 1085 |
| `--demo --freeze-demo` 可见静止 CPU | 5~6% 单核（另一次 18.36% 波动） |
| `--demo` 播放态（可见）CPU | 57.7~58.9% 单核（保持 60fps 动画） |
| 冷启动 `--demo`（`.tooling/round3_s1.csv`） | 窗口可见 389 / 76 / 78 ms；窗口可见瞬间 WS 64.3~70.9 MB、GPU Ded 74.6~74.7 MB、线程 41~57 |
| 启动分段（demo，A5） | boot_window 0 / boot_gpu 266 / boot_imgui 266 / boot_app 266 / boot_fonts 375 / boot_present 547 ms |
| 启动分段（真实，日志 9524） | boot_window 0 / boot_gpu 406 / boot_app 422 / boot_fonts 687 / boot_present 797 ms；`recommend_ok` 31 首、`liked_ok` 759 首 |
| `--gpu-mem-report`（demo，1525×950） | 交换链 11,318 KiB；scene 1,413 KiB；composite 3,564 KiB；字体图集 8,192 KiB（1024×2048）；covers 5,659 KiB（demo 6 首）；应用自持合计 30,147 KiB；系统计数器 Ded 74.73 MB，`releaseIdleGlass` 后仍 ~74.7 MB |
| 字体图集（真实播放日志 9524） | 启动 1024×2048（8 MiB）→ 播放/动态字形增长后 **2048×2048（16 MiB）**，单会话内多次 `font_atlas` 重建（extra 计数至 711） |
| 一次真实换 URL 延迟样本（日志 9524） | `stream_reply b=170/201/202/4838 ms`（多数 ~200ms，一次 4.8s） |
| 构建产物 | 1.79 MB（≤5 MB 目标已达标）；ctest 32 项 31 通过（`music_cover_resize_queue` 既有环境失败：当前屏 1536×864 不足其 2000×1100 窗口） |

### 4.2 round3 之前的原始基线（前两轮优化后、第三轮前，供趋势参考）

来自 `round3_benchmark.md` 的“优化前基线”（同一机器，3 次 × 8s）：

| 场景 | WS MB | Private MB | GPU Ded MB | GPU Shared MB | CPU 单核% | 线程 | 句柄 |
|---|---|---|---|---|---|---|---|
| S2 空闲 demo | 101.2 | 135.4 | 74.5 | 13.4 | 60.4 | 99 | 890 |
| S2b 空闲真实未登录 | 114.6 | 146.3 | 74.4 | 13.6 | 58.5 | 106 | 1089 |
| S3 首页 demo | 103.6 | 137.5 | 74.7 | 13.2 | 58.0 | 99 | 890 |
| S9 播放页 demo | 102.6 | 135.0 | 74.5 | 12.8 | 58.7 | 99 | 890 |
| 已登录可见（中位） | 114.9 | 147.8 | 75.8 | 13.4 | 57.80 | 106 | 1089 |
| 已登录最小化 12s | 116.5 | 147.4 | 74.4 | 13.1 | 0.78 | 105 | 1085 |

（完整表见 `docs/round3_benchmark.md` §2；该文档还记录了“最小化后 CPU 0.78% 单核、可见空闲 60% 单核”的第三轮核心问题。）

### 4.3 当前部署态补充观测（2026-12-20 04:07 前后，单次，非 5 轮基线）

被测：正在运行的已登录实例（PID 26012，命令行无参数，主窗口 `MainWindowHandle=0` 即已隐藏/收起），日志显示本次会话**未播放**（无 `play_request`/`audio_state`），启动日志 `boot_gpu=328ms`、`boot_fonts=438ms`、`boot_present=516ms`、`font_atlas a=2048 b=2048`、`recommend_ok a=31`、`liked_ok a=760`（之后已退出）。

| 指标 | 值 |
|---|---|
| Working Set | 118.3 MB |
| Private Bytes | 157.7 MB |
| GPU Dedicated | **82.4 MB** |
| GPU Shared | 0.7 MB |
| CPU（6 秒窗口，单核） | ≈ 0.00% |
| 线程 / 句柄 | 96 / 1026 |
| 结论 | 即使隐藏 + 无播放，GPU Dedicated 仍有 82.4 MB（含 16 MiB 字体图集 + 11.3 MiB 交换链 + 驱动/DWM 残留）；**这是 Round 4 P0 最直接的动机** |

---

## 5. 验收标准（与任务书目标对应）

| 指标 | 目标（任务书） | Round 4 可判定标准 / 测量方式 |
|---|---|---|
| Release EXE | 尽可能 ≤5 MB | 构建产物 `NeteaseMusic.exe` ≤5 MiB（当前 1.79 MB 已达标；不引入大依赖） |
| 后台空闲 CPU | 平均 ≤0.1%（单核） | S8（后台暂停 5 分钟）：单核均值 ≤0.10%；S7（后台播放 5 分钟）：目标 ≤0.10%（若 MF/音频驱动导致不可达，报告 UI 线程/音频线程/总进程分解与原因，不伪造）；逐点最大与中位同时记录 |
| 后台 UI 持续渲染次数 | 0 | S5/S6/S7/S11：`present_count` 增量=0 且 `draw_view_count` 增量=0（后台稳态 60–300s）；隐藏/遮挡后第一帧转换允许（之后必须归零） |
| 后台无操作网络请求 | 0 次 | S5/S7/S8/S11 稳态窗口 mock API 请求日志=0；`diag net` 计数=0；登录二维码轮询仅在登录界面可见时允许 |
| 图片下载并发 | ≤3 | 代码约束 `Covers::workers.size()==3` + mock 日志并发峰值 ≤3 |
| 项目自有后台线程 | 尽可能减少 | 记录：改造前最大 5（SharedPool 3 + AudioPlayer 1 + PeakMeter 1）；目标：空闲/暂停态不保留 PeakMeter 常驻轮询；MF 内部线程不算项目自有但如实列出总线程数 |
| 后台 GPU 资源 | 尽可能释放 | 挂起后 `gpu_mem_app*` 应用自持项 = 0（swapchain/scene/composite/font/covers/wallpaper）；系统计数器 GPU Ded/Shared 记录挂起前/后/恢复后并如实报告（驱动/DWM 残留可能不归零）；适配器级 `gpu_mem` 仅作参考 |
| 音频播放 | 无明显卡顿、爆音和中断 | S4/S7/S9/S12：无 `audio_state=Error`；位置推进比 1.00±0.02（稳态）；无 `stream_fail/stream_empty` 意外；切歌在 `stream_reply` 返回后无额外 >300ms 空窗（网络本身延迟单独报告）；人工听感记录 |
| 前后台切换 | 不影响当前播放状态 | S5/S6/S11/S12：隐藏/遮挡/恢复期间 `audioGen` 不变、无新的 `play_request`、`audio_state` 保持 Playing（或原状态）、位置连续；恢复后首帧与字形正常（回归上次字形修复） |
| 后台 GPU 资源测量方法 | 不能只看任务管理器 | 每次采样同时记录：进程级 `GPU Process Memory`、应用内 `gpu_mem_app*`、适配器级 `gpu_mem`（注明口径）；CSV 落盘；报告固定包含三方对照 |
| 回归 | 不破坏现有功能 | 32 项 ctest：31 项通过 + 1 项既有环境失败（`music_cover_resize_queue`，1536×864 屏限制）；新增挂起/恢复/隐藏/遮挡/网络夹具全部通过；无新 WER 崩溃 |

**未达标的处理**：若某项受系统成本限制（如后台整体 WS 与 MF 线程、GPU 驱动残留）未能达到数值目标，必须如实标注“未达标 + 实测数字 + 归因拆分（应用自持/驱动/系统运行时）+ 已做优化”，不得关闭功能或伪造数据。

---

## 6. 现有基线的缺口与阶段二补测清单

1. **基线二进制的链接状态**（缺口 0）：`build/NeteaseMusic.exe` 仍是 03:47:45 版本（未含 04:01 字形修复）；阶段二第一步应先重链（用户实例已退出），复测 `ctest`（预期 31/32）并确认 exe 时间戳/大小，作为 Round 4 对比的正式起点。
2. **S5/S6 隐藏/最小化（播放中）**：没有正式 5 次基线；round3 只有最小化 12s 的 1 次样本。
3. **S7 托盘后台播放 5 分钟**：未测（round3 文档已标“未测”）。
4. **S8 后台暂停 5 分钟**：未测（只有最小化 12s 里的 0.39% 样本，且非 5 分钟）。
5. **S9 后台连续切歌**：未测；缺少后台切歌延迟/请求计数。
6. **S10 后台断网与恢复**：未测。
7. **S11 游戏全屏期间播放**：未测（无遮挡检测代码，预期现状为 60fps 仍运行）。
8. **S12 后台恢复前台继续播放**：未测。
9. **网络请求计数**：当前无统一计数器；需用 mock API 日志 + `diag net` 统计。
10. **磁盘 IO**：旧脚本未采；需 `GetProcessIoCounters`。
11. **GPU Engine 利用率 / 唤醒计数 / Present 计数**：无；R4-05 增加。
12. **Commit 精确口径**：旧 CSV 为近似；Round 4 用 `GetProcessMemoryInfo`。
13. **字体图集真实尺寸**：round3 只记录 demo 8 MiB，真实登录/播放 16 MiB；Round 4 基线记录应采集真实会话。
14. **线程分解**：进程总线程 ~95–106，自有仅 ≤5；需在阶段二用线程创建时间/起始模块/WaitReason 分解并记录（`Get-Process -Id | Select Threads` 或用 ETW/`NtQuerySystemInformation`），避免把 MF/WinRT/DirectWrite 线程误当应用自有。

---

## 7. 复测计划（每项优化实施后）

1. 每完成 P0/P1 一项：`cmake --build` → 32 项 `ctest`（31 通过 + 既有失败）→ 对应 S 场景 5 次前后对比（同一脚本/同一窗口尺寸/同一 mock 数据）→ 写入 `docs/round4_results.md`（改动、文件、测试结果、前后中位与波动、未测项）。
2. 全部 P0 完成后做一轮完整 S1–S12（5 次）全量复测；与本文档 §4 基线逐项并列。
3. 最终交付：`round4_results.md`（逐项结果）+ 更新后的 `round4_benchmark.md`（最终基线/对比）+ 如仍有未达标项，明确列出并解释测算/运行时原因。

**基线数据来源声明**：本文档 §4.1–4.3 中所有数字来自 `docs/round3_results.md`、`docs/round3_benchmark.md`、`.tooling/round3_*.csv`、应用 `diag` 日志及 2026-12-20 对当时运行实例的一次只读采样；未在此列出的场景均为“未测”，将在阶段二 R4-05 完成后补采。

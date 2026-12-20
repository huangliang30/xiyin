# Round 4 优化计划：Background-First 后台轻量音乐播放器

> 阶段：第四轮 **第一阶段产出（计划，待用户确认后再实施）**。
> 日期：2026-12-20
> 依据：`round4_analysis.md` 的只读分析；所有行号以当前源码为准，实施时可能因改动顺延，用函数/结构名定位。
> 原则：播放优先于视觉；后台资源优先于前台动画；不动音质、播放稳定性、网络可靠性；不通过关必要功能/伪造数据/隐藏真实资源达标；不引入重量级依赖。

---

## 0. 总览

| 优先级 | 编号 | 项目 | 主要文件 | 预期收益 | 风险 |
|---|---|---|---|---|---|
| P0 | R4-01 | 前后台生命周期状态机（含全屏游戏遮挡检测） | `src/main.cpp`（主循环）、`src/view.hpp`（如需 UI 可见标志） | 后台/被遮挡时 0 次 Present、0 次 DrawView | 中（遮挡误判、测试模式兼容） |
| P0 | R4-02 | 后台释放图形资源与 D3D11 Device，前台重建 | `src/main.cpp`（`Gpu`/`Covers`/`FontPlan`/主循环）、`src/ambient_renderer.hpp`（`reset()`） | 隐藏态应用自持 VRAM→0；实测进程 Dedicated/Shared 下降 | 中高（重建顺序、字体/封面/回调悬挂） |
| P0 | R4-03 | 音频/主循环/峰值计事件驱动与降唤醒 | `src/audio.cpp/.hpp`、`src/app_peak.hpp`、`src/main.cpp` | 播放后台唤醒 33Hz→事件+低兜底；暂停/空闲近 0 唤醒；切歌检测即时 | 中（MF 事件覆盖不全需兜底） |
| P0 | R4-04 | 后台网络与启动加载治理 | `src/main.cpp`（`App` 构造/`update`/`start`/`useAccount`/`fetchComments`/`save`）、`src/netease_provider.cpp`（重试/取消）、`src/netease_http.*` | 后台无操作请求 0；后台切歌只发播放 URL；启动 0 非必要请求 | 中（登录态 UI 就绪、歌词/桌面歌词触发） |
| P0 | R4-05 | 第四轮测量/测试夹具基础设施 | `src/main.cpp`（`MemoryReport`/diag/CLI 夹具）、`NeteaseMusic/tools/perf-round4.ps1`（新增）、`docs/round4_benchmark.md` | 可复现 5 轮基线/前后对比、S1~S12 自动化 | 低 |
| P1 | R4-06 | 字体图集瘦身与重建节流验证 | `NeteaseMusic/CMakeLists.txt`（glyph 生成）、`src/main.cpp`（`FontPlan`） | 图集 16 MiB→更小；重建次数/耗时下降 | 低中（字形覆盖回归） |
| P1 | R4-07 | 封面缓存后台收敛与按需小图 | `src/main.cpp`（`Covers`/`trayPanelState`） | 后台封面显存/网络更可控；托盘面板可用封面 | 低 |
| P1 | R4-08 | 游戏场景体验：全局热键、媒体键、托盘菜单 | `src/main.cpp`（`wnd`/`taskbarMedia` 队列）、`src/taskbar_media.hpp`、`src/tray_window.hpp`、`src/tray_panel.cpp`、`src/main.cpp`（tray 右键菜单） | 游戏内可全局播放/暂停/切歌；媒体键在后台可用；托盘可控 | 中（热键冲突、用户可配置） |
| P1 | R4-09 | 启动顺序与懒初始化 | `src/main.cpp`（`wWinMain` 顺序、`Gpu`/ImGui 初始化条件） | 隐藏/后台启动不初始化 D3D/字体；冷启动到播放更快 | 中（窗口显示时机、首帧） |
| P1 | R4-10 | 请求取消、去重与前台等待优化 | `src/netease_http.*`、`src/netease_provider.cpp`、`src/main.cpp`（`Worker`/`hasPendingWork`） | 过期请求早取消；网络放大小；可见空闲加载不拉满 60fps | 中 |
| P2 | R4-11 | 小项：PeakMeter 生命周期、存档/日志/内存分配、TrayPanelState 拷贝等 | `src/app_peak.hpp`、`src/main.cpp` | 后台线程/写盘/CPU 细节更干净 | 低 |
| P2 | R4-12 | 可选 SMTC（系统媒体控制中心）与多显示器/多实例边界 | `src/taskbar_media.hpp`、新文件（可选）、`src/main.cpp` | 系统媒体浮层/硬件媒体键原生支持 | 中高（WinRT 依赖/兼容） |
| P2 | R4-13 | 文档/CI 固化与回归快照 | `docs/round4_*.md`、`.github/`（现有 CI 若适用）、`NeteaseMusic/tools/` | 可重复验收；避免回退 | 低 |

**推荐执行顺序**：R4-05（先建测量与夹具）→ R4-01 → R4-02 → R4-03 → R4-04 → R4-06 → R4-07 → R4-08 → R4-09 → R4-10 → P2。
每完成一项：编译 → 32 项 `ctest`（回归底线：31 通过 + 既有 `music_cover_resize_queue` 环境失败）→ 对应 S 场景 5 次采样前后对比 → 更新 `docs/round4_results.md`；未达预期保留数据并回退该项。

---

## P0-1 / R4-01 前后台生命周期状态机（含全屏游戏遮挡检测）

### 现状问题
- 只有 `IsIconic(hwnd) || trayWindow.hidden()` 两条路径（`main.cpp:2711`）；可见且 `v.playing` 时 `active` 恒 true → 60fps `DrawView`+`Present`，即使被全屏游戏遮挡（`main.cpp:2906-2914`、`view.cpp:3181`）。
- 没有显式的“前台/后台/挂起”状态与转换条件；挂起/恢复逻辑散落（`releaseIdleGlass` 只在隐藏分支 8s 后调用一次）。

### 实施方案
1. 在 `wWinMain` 内引入最小状态机（不新开文件）：
   - `UiExposure { Foreground, Background, Suspended }`；`Background` 表示已决定不渲染（隐藏/最小化/被全屏遮挡），`Suspended` 表示图形资源已释放（R4-02 完成）。
   - 每轮循环（消息泵后）计算 `exposure`：
     - `IsIconic(hwnd) || trayWindow.hidden()` → `Background`；
     - 否则调用 `foregroundOccluded()`：`GetForegroundWindow()` 不是 `hwnd`/不是其子窗口，`fg` 可见，`fg` 的窗口矩形覆盖 `fg` 所在显示器完整矩形（或完全覆盖 `hwnd` 客户区），且持续 ≥ `500ms`（用一个 `Clock::time_point occludedSince` 计时，任何非遮挡/输入/窗口可见性变化立即清零）→ `Background`；其余 → `Foreground`。
     - 排除 capture/interaction/labPickTest 及 `lab.isOpen()`；`foregroundOccluded()` 在异常/不确定（`fg==nullptr`、`fg` 是桌面/任务栏/Program Manager、我们的窗口有输入焦点或鼠标在其上）时返回 false（宁可多渲染，不误挂起）。
   - 进入 `Background`：停止 `ImGui_ImplDX11_NewFrame` / `DrawView` / `ImGui::Render` / `gpu.finish` / `Present`；通知 R4-02 的挂起计时器；继续处理消息/托盘/任务栏/音频。
   - 回到 `Foreground`：如处于 `Suspended` 调 R4-02 恢复；下一轮立即正常渲染首帧（不要等 500ms 心跳）。
2. 提取 `renderFrame(...)` 局部 lambda/函数，把原可见路径（`main.cpp:2725-2914`）搬入，行为保持不变（包括 A1 空闲门控 `!captureWindow && !interaction && ...` 时必须仍走原可见路径，确保交互/截图测试帧序列不变）。
3. 保留现有隐藏路径的“8 秒释放”语义但迁移到 R4-02：进入 `Background` 立即停渲染；宽限期后释放资源（见 R4-02）。
4. 给 `ViewState` 增加只读标志（如 `bool uiBackground=false`）以便 View 层得知当前不需要动画（`g_animating` 不再由 playing 强制为 true 时供 A1 判断）；不改任何页面布局。

### 涉及文件
- `src/main.cpp`：`wWinMain` 主循环（2673-2919）、`activityMessage`（2426-2442，如需把 `WM_SHOWWINDOW`/遮挡相关消息纳入活动源）、新增 `foregroundOccluded()` + 状态常量。
- `src/view.hpp` / `src/view.cpp`：仅当需要 `ViewState.uiBackground` 时改 `DrawView` 末尾的 `g_animating` 判定（`view.cpp:3181`）。

### 预期收益
- S11（全屏游戏盖住播放器窗口）与 S5/S6/S7：`DrawView`/Present 调用次数 = 0；CPU 从可见播放 ~57–61% 单核降到隐藏级别（近 0% 额外唤醒）；游戏不被后台 60fps 渲染抢 CPU/GPU。
- 任何恢复路径（托盘、任务栏、Alt-Tab、点击任务栏/热键恢复）首帧立即出现，无 500ms 延迟。

### 回归测试要求
- 现有 32 项 `ctest`（31 通过 + 既有环境失败）保持不变；交互测试（`--interaction-test` 等）必须走原路径。
- 新增夹具（R4-05）：`--hide-restore-fixture`：启动 → 播放演示/桩音频 → 隐藏/最小化 → 断言日志 `present_count` 不再增长、`ui_frame` 不增长 → 恢复 → 断言 `present_count` 增长、截图与隐藏前一致（允许动画差异）且 `audio_state` 仍 Playing。
- 新增夹具：`--fullscreen-occlude-fixture`（见 R4-05）：创建一个覆盖全屏的前台窗口（或复用 `--fullscreen-interaction-test` 思路），断言播放器进入 `Background`、Present=0、焦点未被抢走（`GetForegroundWindow()` 仍是全屏窗口）。
- 手工验证：Alt-Tab、Win+D、最小化、关闭到托盘、任务栏缩略图按钮、桌面歌词开启时隐藏。

---

## P0-2 / R4-02 后台图形资源释放与前台重建

### 现状问题
- 隐藏 8s 仅 `releaseIdleGlass()` 释放 `stage/source/composite/wallpaperSrv`（`main.cpp:2010-2014`）；SwapChain/RTV/Device/字体图集/封面 SRV/glass/preset/ambient 渲染器/DX11 后端全部常驻。真实隐藏实例 GPU Ded 82.4 MB（含 16 MiB 字体图集 + 11.3 MiB 交换链 + 驱动/DWM）。
- 应用自持纹理估算合计 30,147 KiB（demo，1525×950；round3 A0 报告）；字体在真实播放会话可到 2048×2048=16 MiB。

### 实施方案（分两级，均以测量判定是否保留）
**L1：释放应用/交换链级 GPU 资源（保留 Device）**
1. 新增 `Covers::releaseGpu()`：遍历 `map` 的 thumb/large：`srv.Reset()`、`bytes=0`；清空 `pending` 中已就绪 future 的结果（`pending.clear()`；在飞 worker 结果由 `Worker` 继续跑完但 on UI 不再 upload；如需彻底丢弃可在 job 完成回调检查 generation 丢弃）。保留 `map` 条目、`palette`、`trayThumb`、`trayThumbReady/Want`。
2. 清空 `ViewState` 的所有 GPU 回调（`compositeGlass`、`compositeScrollGlass`、`registerGlass`、`drawAmbient`、`wallpaperLuma`、`wallpaperPreview`）与 `v.wallpaperVisible=false`、`v.texture` 的 Mark 纹理通过 device 变化自动重载；`gpu.lenses.clear()`、`glassJobCount=0`。
3. `ImGui_ImplDX11_Shutdown()`（销毁字体纹理、着色器、输入布局、缓冲、`io.BackendRendererUserData` 置空）；不销毁 `ImGuiContext`、不销毁 `ImGui_ImplWin32`（保留窗口/输入/剪贴板状态、`view::Local` UI 状态）；若选完整销毁上下文模式则同时 `ImGui::DestroyContext()`（`DrawView` 的 `ui.context` 检测会重置 `Local`，页面回到默认首页——需先在实现前决定并验证）。
4. 释放 `Gpu` 成员：`compositeSrv/compositeSource`、`stage/source`、`wallpaperSrv`、`thumbnails`、`lightMotion={}`、`wallpaperId=-1`、`lumaReady=false`、`priorMode=-1`；`glass`（`ice_glass::dx11::Renderer`）提供 `reset()`/`= {}` 释放 deferred context+shaders+states；`presetRenderer`、`ambient` 同样 reset（给 `AmbientRenderer` 加 `reset()` 或直接 `ambient = AmbientRenderer{}`）。
5. `rtv.Reset()`；`swap->ResizeBuffers(0,0,0,DXGI_FORMAT_UNKNOWN,0)` 还是释放 `swap.Reset()`：先实现释放 RTV + `swap.Reset()`（D3D11 允许在 device 仍存活时由同一 HWND 创建新 swapchain；`D3D11CreateDeviceAndSwapChain` 不再适合重建，改用 `IDXGIFactory::CreateSwapChainForHwnd` 或 `D3D11CreateDevice` + 手动创建交换链；见下）。
6. `App` 状态：`gpu.ambientDrawn=false`、`idleGlassReleased` 语义改为独立 `suspendStage`；`app.covers.device=nullptr`。
7. `diag::log("gfx_suspend_l1", appTotalKiB, swapchainKiB, fontKiB, coversKiB)` + `gpu_mem_app*` 报告。

**L2：完全释放 D3D11 Device（在 L1 之后测量决定）**
1. L1 全部完成后：`ctx->ClearState(); ctx->Flush();`，Reset `rtv/swap/ctx/device`（释放全部引用），`gpu.glass = {}; gpu.presetRenderer={}; gpu.ambient={};`（若未在 L1 做）。
2. 保留 `Gpu::w/h/sceneW/sceneH` 等配置值；保留 `App` 的 `covers`/`wallpaperImage`/`wallpaperThumbImage`/`FontPlan`。
3. 恢复（`gpu.initForWindow(hwnd)`）：按当前 client 尺寸 + `GetDpiForWindow` 创建 Device（硬件优先，失败 WARP）与交换链（2 缓冲 FLIP_DISCARD，RGBA8），`rtv`；重建 `makeScene()`（或延迟到首次使用）；`glass.Initialize(device)`、`ambient`/`presetRenderer` 惰性重建；`app.covers.device=gpu.device.Get()`；重新绑定 `app.v.texture/playbackTexture` 不变（Mark 自动更新）。
4. ImGui 恢复：`ImGui_ImplDX11_Init(gpu.device, gpu.ctx)` → 置 `fonts.dirty=true`（或 `forceFontRefresh=true`）→ 主循环正常流程 `ImGui_ImplDX11_InvalidateDeviceObjects(); fonts.make(...); releasePixels=true;` → `ImGui_ImplDX11_NewFrame()` 会重建字体纹理（因为 `fonts.make` 重新 `io.Fonts->Clear()` + 加字体）。若之前选择了销毁 `ImGuiContext`，则先 `ImGui::CreateContext()` + `ImGui_ImplWin32_Init(hwnd)` 再走上述流程。
5. 壁纸恢复：`gpu.prepareWallpaper` 在新的 device 上重传/重绘（`wallpaperImage`/`wallpaperRevision` 仍在；`wallpaperId=-1` 触发重建）；`wallpaperThumb` 惰性通过 `v.wallpaperPreview` 重建（`drawPreset` 或 `uploadBitmap`）。
6. 封面恢复：`Covers::get()/resident()` 被 DrawView 再次触碰后 `admit()`（需 `stamp-seenSince>=55ms`），loader 走 `CoverDiskCache` 命中/网络，重新上传 SRV；`trayThumb` 若在 L1 释放前已生成则保留。
7. 恢复后的第一帧前完成 `gpu.resize(client)`；若隐藏期间 DPI/尺寸改变，走 `forceFontRefresh` + `compactLyrics` 重建。
8. 失败兜底：重建失败时记录 `gfx_resume_fail`，回退 WARP 设备；仍失败则保持后台纯音频运行、下次恢复重试；不能影响音频。

### 涉及文件
- `src/main.cpp`：`Gpu`（1670-2032）、`Covers`（285-474，新增 `releaseGpu()`）、`wWinMain` 初始化/恢复/挂起逻辑、`FontPlan` 的恢复重建路径（已有 `make`/`releasePixels` 机制）、`MemoryReport` 扩展。
- `src/ambient_renderer.hpp`：加 `reset()`（释放 5 个 ComPtr，`tried/ready=false`）。
- `src/view.cpp`：仅当 `ViewState` 回调清空/恢复需要新增标志；`DrawView` 已有上下文变化重置逻辑（不需要大改）。
- `src/music_icon.hpp`：无需改（`Mark::get` 检测 device 指针变化自动重载）。

### 预期收益（基于实测的诚实预期）
- 挂起态应用自持显存从 ~23–31 MiB（交换链 11.3 + 字体 8~16 + 封面 ≤4 + 小纹理）降至 **0**（L1 后字体纹理由 ImGui DX11 Shutdown 销毁、SwapChain 释放；L2 后连 Device 也释放）。
- 系统计数器 GPU Dedicated/Shared 是否随之下降、下降多少取决于驱动/DWM；round3 显示驱动/DWM 残留约 50 MB，L2 的直接收益需要实测（可能仍剩 30–50 MB 级）。验收以“前后实测差 + 应用自持归零 + 报告诚实”为准，不承诺任务管理器数字达标。
- 恢复延迟：需实测（预计 L1 ~50–150ms，L2 + D3D 设备/着色器编译 ~200–400ms + 字体重烘 ~100–170ms；对“用户主动打开主窗口”可接受，需在 S12 报告）。

### 回归测试要求
- 现有 32 项 `ctest`；特别覆盖 `music_glass_*`、`music_player_fullscreen`、`music_cover_*`、`music_smoke` 等。
- 新夹具 `--suspend-resume-fixture`：循环 20 次“播放中隐藏→等挂起→恢复→截图对比”；断言：
  - 音频：`audioGen`、`audio_state` 保持 Playing，`audio_clock_running` 位置连续（±2% 墙钟）；
  - 首次恢复后无 `?` 字形（字体重建后 `fonts.observe` + `make` 正确，回归上次字形修复）；
  - 恢复后首帧截图与隐藏前差异仅在动画允许范围（测试时可用 `--freeze-demo` 固定动画）；
  - 退出路径：在 `Suspended` 状态下关闭/退出无崩溃、无 `LNK` 泄漏（用 `--gpu-mem-report` 或应用退出码/日志）。
- `--gpu-mem-report` 增加前后对照：挂起前/挂起后/恢复后各输出 `gpu_mem_app*` 与 `gfx_suspend`/`gfx_resume` 日志；与系统计数器 CSV 对照。
- 手工：隐藏期间改变分辨率/DPI、隐藏期间播放结束自动切歌、挂起期间从托盘/媒体键切歌/暂停、挂起期间退出。

---

## P0-3 / R4-03 音频/主循环/峰值计事件驱动与降唤醒

### 现状问题
- 音频线程播放中 `wait_for(30ms)` 轮询（`audio.cpp:414`），淡入淡出 8ms；暂停/空闲已正确无限等待（已满足，不回退）。
- `AppPeakMeter` 永久线程，播放 33ms、非播放 100ms 轮询（`app_peak.hpp:63`）。
- 主循环隐藏分支 100ms/40ms 超时轮询（`main.cpp:2717`）；隐藏时 `App::update(true)` 仍执行全部接收/状态处理/每 12s 写盘。
- `AudioState::Ended` 直到主循环下一次轮询才被处理 → 隐藏时下一首请求最多延迟 100ms；真实 `stream_reply` 170ms~4.8s 的尾部等待由网络主导，但开始请求的时间可更即时。

### 实施方案
1. **AudioPlayer 事件通知**：
   - 增加一个线程安全的“状态变化”唤醒机制：`AudioPlayer` 可选持有一个 `HANDLE`（auto-reset event）或在 `Mailbox` 暴露 `std::function<void()> onStateChange`（在 `run()` 释放 mailbox 锁后调用，避免回调里锁重入）；事件触发点：`apply()` 后状态/错误/Ended 变化，以及 `replace()`/`setPlaying()` 等命令。
   - 在 `wWinMain` 创建一个 `HANDLE g_audioWake = CreateEventW(nullptr, FALSE, FALSE, nullptr)`，传给 `App`/`AudioPlayer`（或 `App` 持有并在 `aud()` 创建时注入），主循环等待用 `MsgWaitForMultipleObjects(1, &g_audioWake, FALSE, timeout, QS_ALLINPUT)`。音频线程只 `SetEvent`，不直接碰 HWND（避免销毁竞态）。
   - 这同时解决“`fMedia` 结果只在主循环轮询中接收”的唤醒：worker 任务完成时也可 `PostMessage(hwnd, WM_APP_WAKE, ...)` 或 `SetEvent`（需一个通用 worker 完成通知，见 R4-10）。
2. **音频线程自适应等待**：
   - 新增查询：App 是否需要连续进度（`v.playing` 且（窗口可见 或 桌面歌词启用））。`AudioPlayer::Impl` 增加 `setBackground(bool)` 或在 `Mailbox` 加 `background` 标志（`App` 在进入/退出后台时设置）。
   - 播放中：前台保持当前 30ms 轮询以满足进度/歌词/动画精度；后台（不可见且无桌面歌词）改为 **事件驱动等待 + 250–500ms 兜底超时**（`wait_for(lock, 500ms, [&]{return quit||dirty;})`）；`EventNotify` 已 `notify_one`，Ended/Error 立即打断。
   - 缓冲/Opening 后台时仍保持 250–500ms 兜底（超时 25s 逻辑不变），避免网络抖动时停滞；Ramping（淡入淡出）仍 8ms（时间短，可接受）。
   - 暂停/空闲/Ended：维持无限等待（`wake.wait`），不增加轮询。
   - 结束检测：`EngineNotify` 收到 `MF_MEDIA_ENGINE_EVENT_ENDED` 时 `box->signal()` → 后台 wait 立即醒 → `apply()` 从引擎读取 `IsEnded()` 更新 `status.state=Ended` → App 被事件唤醒 → `step(1,true)` → 发 `playStream`。
3. **AppPeakMeter**：
   - 改为按需：只有“可见 UI 需要波形/能量”时才 `active(true)`；进入后台/隐藏或暂停时 `active(false)`。线程在 `inactive` 时用条件变量等待（而不是 100ms sleep），恢复 active 时 `notify_one`；或完全懒创建并在长时间不播时销毁（重建成本需测）。
   - `App::update(true)` 隐藏时跳过 `audioMeter->active/peak`（保留原有 `audioEnergy` 值或置 0，不影响音频）。
4. **主循环隐藏等待**：
   - 进入 `Background` 后，替换 `MsgWaitForMultipleObjects(..., 100/40ms)` 为：
     - 需要周期性刷新的条件：桌面歌词启用且可见、托盘面板可见 → 40ms；否则无周期需求；
     - 计算下一个到期时间：`nextSave`（若保留周期保存）、`pendingLogin` 轮询（若在登录）、任何在飞 future 的轮询/超时、radio 补歌等；无到期项 → 无限等待（`INFINITE`）或 1s 安全超时（自愈用，可保留 1s 心跳而不是 100ms）；等待句柄包含 `g_audioWake` 与消息队列 `QS_ALLINPUT`。
     - 注意：worker future 完成不会发消息；若后台有在飞请求（fMedia 等），可加“请求期间 100–250ms 轮询”，或在 R4-10 给 Worker 加完成通知（推荐）。
5. **App::update(hidden) 拆分轻量后台 tick**：
   - 保持接收 future / 处理 `fMedia`、`fRadioFill` 等播放必需路径；
   - 跳过：`audioMeter` 更新、`colors()` 调色（无 UI 不需要；可保留 `v.accentRgb` 旧值）、`save()` 改成仅在脏/每 30–60s 播放中一次（见 R4-04）、`sync()` 仅 viewDirty 才做（已如此）。
   - `covers.tick(hidden)` 保留（trim/sweep 轻量；挂起后 `Covers::releaseGpu` 已清空 GPU 侧）。

### 涉及文件
- `src/audio.hpp` / `src/audio.cpp`：`Mailbox` 增加 background 标志/通知回调或 event；`run()` 等待逻辑（398-441）；`Impl::replace/setPlaying` 通知点；可选 `AudioPlayer::wakeHandle()` 或 `setStateCallback`。
- `src/app_peak.hpp`：线程等待方式（45-71）、`active()` 唤醒。
- `src/main.cpp`：`g_audioWake` 创建/销毁、隐藏循环等待、`App::update(bool hidden)` 的轻量路径、`audioMeter->active` 条件（1349-1354）、ended 处理（1346）。

### 预期收益
- 后台播放：音频线程唤醒 33Hz → 事件驱动 + ≤2–4Hz 兜底（主要来自 500ms 兜底）；主循环隐藏等待从 10Hz 超时轮询 → 事件等待（0 周期唤醒，除安全心跳/到期任务）；PeakMeter 30Hz → 0（暂停/后台）。
- 后台暂停：音频线程 0 唤醒（已如此）、PeakMeter 改为事件等待 0 唤醒、主循环无周期任务时事件等待。
- 下一首检测延迟从隐藏态最多 ~100ms 降到事件到达后的下一轮（通常 <10–20ms），不改变“结束时才请求下一首”的语义。
- 预期后台播放/暂停进程 CPU 均值 ≤0.1% 单核（需实测；音频解码本身主要在 MF/系统音频引擎）。

### 回归测试要求
- `music_audio_local`（现有） + 新音频夹具：本地音频文件循环播放、暂停/恢复/seek/切歌在后台正常；检查 `audio_state`/`audio_clock_running`/位置连续。
- 新夹具/日志指标：`wake_audio`、`wake_peakmeter`、`wake_ui_wait` 计数（或从 `audio_state` 时间差验证 Ended→play_request 延迟 <50ms）。
- S7（播放 5 分钟）、S8（暂停 5 分钟）5 轮：CPU 均值 & 唤醒计数对比；确认暂停后无周期性 CPU 噪声。
- 边界：后台正在 Opening/Buffering 时网络很慢（超时 25s）、后台断网（Error 状态）、恢复前台立即刷新进度；均不得漏掉 fMedia 接收。

---

## P0-4 / R4-04 后台网络与启动加载治理

### 现状问题（证据见分析 §4.4）
- 启动真实模式即发 `account()` + `recommend()`；账号返回后自动 `liked()`（760 首）、`createdPlaylists()/savedPlaylists()`、必要 `ensureRadioQueue()`；`recommend()` 失败回退链最多 4~5 次请求。
- 每次 `start()` 无条件 `fLyrics`；隐藏时 `commentsOpen` 仍驱动 `fetchComments()`；`pendingLogin` 隐藏仍 1.8s 轮询；`save()` 首次 update 立即 + 每 12s 写盘；`requestRadio` 一次任务内最多 3 次 `personalFM()`。
- 没有按请求粒度的取消；`hasPendingWork()` 使可见空闲加载期间仍 60fps。

### 实施方案
1. **启动数据延后（uiReady 门控）**：
   - `App` 增加 `bool uiShown=false` 与 `void startUiData()`（幂等）：
     - 仅在主窗口第一次真正可见/进入 Foreground（含正常启动、托盘恢复、任务栏点击）时调用一次；
     - `startUiData()` 才发 `fAccount=account()`、`refresh()`（如尚无数据）；账号返回（`useAccount`）才 `fetchLikes()/fetchPlaylists()/ensureRadioQueue()`；
     - 启动时仅做本地：读 `appearance`/`pref`、恢复 `queue`/`queueIndex`/position、按需创建音频；
   - `wWinMain` 增加“隐藏/最小化启动”路径（CLI `--start-hidden` 或记住上次托盘状态 — 需确认；至少测试夹具需要）时不调用 `Gpu::init`/ImGui/字体（见 R4-09）。
   - 页面级延迟加载：keep `fetchDiscovery` 仅在 `discover-open`；`fontCatalog` 仅设置页；已在需要时才触发；补充 `open-playlist` 等原本已按需。
2. **歌词按需**：
   - `start()` 中移除无条件 `fLyrics`；改为 `requestLyrics(gen, track)`：
     - 触发条件：用户进入播放页/歌词面板（View 在首次打开时 emit 新 action，如 `"lyrics-request"`；或通过 `ViewState` 标志），或 `v.desktopLyrics` 为 true（桌面歌词开启），或用户主动点歌词相关入口；
     - 保存小型内存缓存（按 track id，最多 20 首）避免重复请求；切歌时若有缓存直接用；
     - 若歌词请求期间又切歌：`fLyrics` 结果按 `request` gen 校验（现有 `if(x.first==request)`）丢弃旧结果。
   - 需同步调整 `v.lyricsState` 初始为 Idle（而不是 Loading）直到真正请求，避免 UI 永远显示加载中。
3. **评论/插曲门控**：
   - `App::update(bool hidden)` 里 `if(commentsOpen && ...)` 改为 `if(!hidden && commentsOpen && ...)`；进入 Background 时不关闭用户状态（恢复后仍显示评论），但不拉新评论；`fetchComments` 自身加 `if(hiddenForBackground) return;`（或者在 App 存 `bool uiBackground`）。
   - `interlude-comment` 由 View 仅在可见播放页触发，后台不绘制自然不发；如担心 `fInterlude` 在隐藏时完成的结果，可保留接收但不发新请求。
4. **登录轮询**：`pendingLogin && !hidden` 才发 `pollLogin()`；恢复后继续（`loginDeadline` 仍 180s 过期逻辑不变）；隐藏时可保留状态文本。
5. **存档节流**：
   - `nextSave` 初始不立即保存（首次 `save()` 删除）；改为 `dirtySave` 标记 + 每 30s（播放中）/60s（暂停/隐藏）兜底；在以下时机立即/去抖保存：切歌成功、暂停、seek、音量/循环/随机变化、关闭到托盘前、退出。
   - `pref.save()` 仍用临时文件 + 原子替换；去掉 `WRITE_THROUGH` 前需评估掉电风险（建议保留但降低频率）。
6. **电台/推荐重试收敛**：
   - `recommend()` 回退链去重：登录态失败后不要重复同一个 `/api/v1/discovery/recommend/songs`（`netease_provider.cpp:715-760` 的 718-727 与 730-737 是同一端点）；合并为一次尝试 + 有限回退（newsong / chart）。
   - `requestRadio` 的 `for attempt<3` 改为单次（或由 `radioRetryAfter` 15s 冷却控制下次），避免失败时 3 倍请求。
   - 登录轮询保持 1.8s/180s 上限（合理）；不给播放错误加自动重试循环。
7. **按请求取消（与 R4-10 衔接）**：
   - `netease_http::httpRequest` 的 `stop` 参数改为可按请求传入共享 `std::shared_ptr<std::atomic_bool>`（或 `HttpRequest.cancel`）；provider 对 latest-only 的 UI 请求（search/searchAlbums/searchArtists/comments/lyric/catalog/artistAlbums）传入可取消 token；`App` 在代次变化/关闭页面/切歌时置位。
   - WinHTTP 阻塞调用无法被外部直接中断：可在 `WinHttpReceiveResponse` 前检查 stop；要在传输中取消需异步 WinHTTP（`WINHTTP_FLAG_ASYNC` + 回调 `WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING`/`WinHttpCloseHandle`）或短超时轮询；**最小改动**先做到“排队中任务清空 + 传输前/每次 read 前检查 + 结果代次丢弃”，异步取消列为 P1/P2 可选项（评估收益）。
8. **封面后台**：已有“不 admit”；补充 R4-07：挂起时取消/丢弃在飞结果；`coverStop` 现在只在退出置位；可给每个 cover job 加代次，`Covers::releaseGpu()` 后到达的结果直接丢弃。

### 涉及文件
- `src/main.cpp`：`App` 构造（698-760）、`useAccount`（1160-1172）、`refresh/fetchLikes/fetchPlaylists`（805-844）、`ensureRadioQueue/requestRadio`（991-1012）、`update`（1185-1377，特别是 1355-1356 的 save/comments）、`start/step`（1358-1399）、`fetchComments`（1036-1056）、`save`（1151）、新增 `uiShown/startUiData/requestLyrics`。
- `src/netease_provider.cpp`：`recommend()`（715-760）、`requestRadio` 相关 provider 调用（App 侧）、`playStream`/`lyric` 接口不变；若要按请求 cancel 则扩展 `netease_http.hpp/.cpp` 与 provider 内部调用。
- `src/view.cpp` / `view.hpp`：进入播放页时 emit 歌词请求 action（若采用该方案），或在 `ViewState` 暴露 `playerVisible` 标志；不改 UI 外观。
- `src/netease_http.hpp/.cpp`：可选请求级取消 token。

### 预期收益
- 后台启动（不显示窗口）时网络请求数：**0**（只有本地读取/恢复队列）；首次显示窗口后才发生首页所需请求。
- 后台播放/切歌：每首仅 1 次 `playStream`（+音质降级时最多 4 次同接口）；歌词、评论、封面、推荐/喜欢/歌单请求均为 0。
- 后台无操作（暂停/空闲）网络请求：0；登录轮询只在登录界面可见时发生。
- 启动 CPU/IO 峰值下降（不再立刻拉 760 首喜欢与歌单）；`hasPendingWork` 对渲染的影响见 R4-10。
- 写盘从每 12s 一次降到仅状态变化/30–60s 一次；减少 SSD 写入与唤醒。

### 回归测试要求
- 新夹具日志计数：`net_request`（在 `httpRequest` 入口按调用名/路径分类计数；或用本地桩 `--api` 服务器 return access log 更权威）；场景断言：
  - S2 未登录空闲 60s：登录轮询/推荐/喜欢均 0（未登录时 `refresh` 被 `demo`/无登录逻辑……需按实际：未登录 `refresh()` 仍会被构造调用并请求公共推荐 → 需在 `startUiData` 内延迟，断言 0）；
  - S3 登录后不播放、隐藏：首次显示后只有首页数据请求，隐藏后 0 新增；
  - S5/S7：隐藏播放 5 分钟无操作 → 0 请求；
  - S9：后台切 10 首 → 仅 10 次 `play_request`（+可能音质降级），无 `lyrics`/`comments`；
  - 打开评论页再隐藏切歌 → 0 评论请求；恢复后评论页仍显示原数据。
- 功能回归：首页首次显示后数据正常；播放 URL 在未调用 `account()` 时也能获取（使用会话 Cookie 验证）；歌词页/桌面歌词开启时仍能正常获取歌词；播放页加载状态不卡 Loading。
- 现有 32 项 ctest。

---

## P0-5 / R4-05 测量/测试夹具基础设施

### 现状问题
- `.tooling/round3_bench.ps1` 用 `Stop-Process -Name NeteaseMusic`（会杀掉用户实例，2026-12-20 分析时就有用户实例在跑）；只覆盖 3 次/8s/部分场景；不采 `GPU Engine`/磁盘 IO/网络计数/唤醒计数/Present 计数；无 S5/S7/S8/S9/S10/S11/S12。
- `--capture`/`--interaction-test` 强制 demo 模式（`main.cpp:2533` `sample=sample||captureWindow`），真实模式自动化只能靠外部脚本 + 真实账号；需要确定性本地桩与隔离 profile。
- `Gpu::MemoryReport` 只统计应用自有纹理；`QueryVideoMemoryInfo` 是适配器全局（round3 已确认）。

### 实施方案
1. **应用内计数器/日志（编译期保留，默认零开销或仅 diag 启用）**：
   - `present_count`、`draw_view_count`、`ui_frame_count`（diag 周期/退出输出，或 `--perf-log` 每秒）；
   - 网络请求计数：`httpRequest` 入口按“类别”计数（建议通过 provider 层显式 `diag::log("net", kind, ...)`，避免记录 URL/隐私；kind 枚举：account/recommend/liked/playlists/playurl/lyric/comments/search/other）；
   - 唤醒计数：audio worker wakeups、PeakMeter wakeups、主循环 `MsgWaitForMultipleObjects` 返回次数/超时次数；
   - 音频状态/延迟已 log：`play_request`、`stream_reply`、`audio_state`、`audio_clock_running`；
   - 挂起/恢复：`gfx_suspend_l1/l2`、`gfx_resume_begin/ok/fail`、`gpu_mem_app*`（前后）。
2. **测试夹具 CLI（仅测试/benchmark 用，正常路径无影响）**：
   - `--start-hidden`：启动后不显示主窗口/不初始化图形（验证 R4-09）；
   - `--auto-hide-after <s>` / `--auto-restore-after <s>`：由主循环定时 `ShowWindow(SW_HIDE)` / `SW_SHOW`（测 S5/S12，不依赖 UI 自动化）；
   - `--auto-minimize-after <s>`；
   - `--play-saved`：启动后自动恢复队列并播放（真实会话；或配合 `--api` 本地桩）；
   - `--api <http://127.0.0.1:PORT>` 已有（`main.cpp:2494`）：新增本地确定性桩服务器（仓库 `tools/` 下，Python/Node 或 PowerShell 简单 HTTP；提供账号/推荐/喜欢/播放 URL/歌词/评论/电台/短音频流，可切换断网/错误/延迟）；这样 S1~S12 不需要真实账号/外网；
   - `--data-dir <dir>`/环境变量覆盖 `prefPath`/外观注册表/`%LOCALAPPDATA%\NeteaseMusic`：隔离测试 profile，避免污染用户配置与 Credential Manager（凭据存储位置 `NeteaseMusic/NeteaseCloudMusic/session-v1`；测试用 `--api` 本地桩时用 `--profile-test` 走内存/文件会话）。
   - `--occlude-fixture`：创建一个置顶全屏测试窗口模拟游戏（或使用 `--fullscreen-interaction-test` 的 fixture 模式）验证 R4-01。
   - `--perf-json <path>`：退出时输出 JSON 计数（present/draw_view/net 分类/audio/挂起次数），供脚本解析。
3. **脚本**：新增 `NeteaseMusic/tools/perf-round4.ps1`（纳入仓库，取代/补充 `.tooling/round3_*.ps1`）：
   - 参数：`-Exe`、`-Pid`（采样已启动实例，不杀进程）/`-Launch`（只结束脚本自己启动的 PID）、`-Scenario S1..S12`、`-Samples 5`、`-OutCsv`；
   - 指标：见 `round4_benchmark.md` §1；
   - 绝不 `Stop-Process -Name NeteaseMusic`（只操作自己记录的 PID；若检测到其它 NeteaseMusic 实例仅提示，不干扰）。
4. **内部统计扩展**：`Gpu::MemoryReport` 增加 `device/swapchain/font/covers/wallpaper/scene/composite` 各类 KiB、`released` 状态、`D3D` 重建次数；`--gpu-mem-report` 在 suspend/resume 各阶段输出。
5. **基线固化**：`round4_benchmark.md` 已记录已知基线；做完夹具后先用**当前未改行为**的 exe 跑一轮 5×S1~S12 基线（若用户批准实施阶段），写入 `round4_benchmark.md` 附录/CSV，再开始 R4-01 改动。

### 涉及文件
- `src/main.cpp`（CLI 解析 2443-2534、diag、`MemoryReport`、主循环夹具钩子）、`src/netease_http.cpp`（可选请求分类计数）、`docs/round4_benchmark.md`、`NeteaseMusic/tools/perf-round4.ps1`（新增）、可选 `NeteaseMusic/tools/mock-netease-api.*`（新增，仅测试用，不进入发布 exe 的默认路径；若用 Python 桩需确认本机 Python 可用——也可用 PowerShell HttpListener 或 C++ 小工具）。

### 预期收益
- 每个后续改动都有可重复的前后对比（5 次中位数 + 波动范围）；满足任务书“不能仅凭任务管理器 GPU 数值判断”的要求（进程级计数器 + 应用内部统计 + 适配器全局参考三方对照）。
- S1~S12 全部可自动化/半自动化，可测“后台 0 渲染/0 请求/唤醒次数/切歌延迟/音频连续性”。

### 回归测试要求
- 夹具默认关闭；开启时不得影响正常 `ctest` 断言（测试模式走原路径的既有条件不变）。
- 脚本自测：在已有用户实例运行时，脚本不结束它；仅操作自己 `Start-Process` 的 PID。

---

## P1-6 / R4-06 字体图集瘦身与重建节流验证

### 现状问题
- CMake 字形预扫描按正则去掉 ASCII 后把 5 个文件的所有非 ASCII 字符（含注释、网易云 provider 的错误文案）拼进 `music_glyphs.inc`，去重 499 个字符（`view.cpp` 256、`main.cpp` 328、`netease_provider.cpp` 175、`settings_ui.inc` 185、`playlist_ui.inc` 70）。
- `fixed` 字形集被 7 个固定字体使用（`title/hero/medium/playerTrack/playerArtist/activeLyric/passiveLyric`）；真实日志图集 1024×2048 或 2048×2048（8/16 MiB）；单会话内多次 `font_atlas` 重建（节流 180ms 仍会在播放中增长）。
- 图集重建需要从系统 TTC 读取并烘焙 8 个字体，恢复时也要重来。

### 实施方案
1. **收窄静态字形集**（收益最直接）：
   - `CMakeLists.txt` 的生成逻辑改为“只取字符串字面量、忽略注释”，或直接用脚本/CMake 处理：优先只扫描 `view.cpp`/`settings_ui.inc`/`playlist_ui.inc` 的字符串字面量 + `main.cpp` 中实际用于 UI 的静态文案；`netease_provider.cpp` 的字形不进固定集（运行时错误文案经 `observe(v.error)` 进 `current`，body 使用动态 `live`；需验证所有错误路径显示时的字体回退逻辑）。
   - 更稳妥的方案：保留生成脚本但把 `netease_provider.cpp` 从 `_ui_files` 移除，并对每个文件做简单的注释剥离（或由编译期字符串字面量提取器代替 regex）。
   - 验证：写一个离线测试/脚本比对 `music_glyphs.inc` 覆盖所有会出现在 `fixed` 字体的静态 UI 文案（`title/hero/medium/playerTrack/playerArtist/activeLyric/passiveLyric` 所用字符串）；`ctest` 静态/截图回归（各页面截图无 `?`/缺字）。必要时把 `medium/title/hero` 改为按需动态范围（`live`），但要防止正文切回 body 字体造成字号不一致——先保持 `fixed` 方案只做字符集瘦身。
2. **图集尺寸观测**：`diag::log("font_atlas", w,h,extra)` 已存在；在 benchmark 记录 1024×1024/1024×2048/2048×2048 出现频率与耗时（新增 `font_bake_ms`）。
3. **重建节流复核**：A2 的 180ms 阈值与 `observePlayerNames`（playerNameExtra 上限 448/216）保持；确认 `fonts.observe()` 不因 `v.liked` 760 首一次性加字（上次修复只预收集前 6 首喜欢 + 9 首推荐；`body` 的 `current` 仍可能随 `rows()` observeGlyph 滚动增长，达到 1800 上限；评估是否将 `extra` 上限或滚动批处理按窗口化——但不得破坏字形完整性）。
4. **可选**：把三处静态小字（`medium`）与 `body` 共用同一 `ImFont`（需要改 `view` 里的 `body/medium` 指针与字号布局，风险中，暂不做/列 P2）。
5. **恢复重建复用**：R4-02 释放后恢复需重读 TTC；可缓存已编译的 `ImFontAtlas` 到 CPU 内存（压缩位图？）代价大，不建议；测量恢复耗时即可。

### 涉及文件
- `NeteaseMusic/CMakeLists.txt`（33-41）、`src/main.cpp`（`FontPlan` 2103-2275、make 2224-2260）、`docs/` 测试记录。

### 预期收益
- 静态字形从 499 降到约 300–380（估计值，实施时以生成结果实测），7 个固定字体烘焙图集面积减小；目标图集从 2048×2048（16 MiB）回到 ≤1024×2048（8 MiB）甚至更小；启动 `boot_fonts` 与恢复 `fonts.make` 耗时下降（当前 109~173ms）。
- 不改变动态字形机制与已有修复。

### 回归测试要求
- 字形覆盖测试（新离线测试/脚本）：对每个页面 demo 截图用 `--capture`，OCR 不可靠则改为程序内检查：在 `FontPlan::make` 后遍历所有固定字体实际用到的静态文案字符，断言 `FindGlyphNoFallback` 为真（可加测试夹具 `--font-coverage-test`）；页面截图人工/哈希对比。
- 全部 32 项 ctest + 首页/播放页/设置页/歌单页截图。
- 真实模式播放日志：`font_atlas` 尺寸、重建次数、`boot_fonts` 改善；恢复 S12。

---

## P1-7 / R4-07 封面缓存后台收敛与按需小图

### 现状问题
- 隐藏 2s 后 `tick(true)` trim 到 4 MiB（已有）；但 SRV 仍在、device 释放后没有重置路径（R4-02 已含 `releaseGpu`）。
- `trayThumb` 只在 `Covers::upload` 时生成（`main.cpp:350-353`）；如果启动即隐藏、从未绘制封面，托盘面板无封面。
- `pending` 中最多 3 个在飞任务在隐藏后仍会完成解码+写盘（不上传）——可接受但可在挂起时丢弃结果。
- `admit()` 的 `seenSince>=55ms` 防滚动浪费已有；播放页大图 `playback-art:` 优先 CDN resize 已有。

### 实施方案
1. R4-02 的 `Covers::releaseGpu()`（保留条目/palette；`bytes=0`）；恢复后 `get()` 重新 admit；若内存紧张可在恢复时只保留最近 60 条的元数据（不必须）。
2. **托盘封面按需**：`trayPanelState` 若 `trayThumbReady != cover` 且窗口隐藏，不阻塞当前线程；改为通过 `covers` 的轻量 loader 异步请求 96×96（磁盘缓存优先，网络仅在托盘面板打开时），完成后 `trayPanel->update(...)` 重绘。可复用 `Covers::admit`/Worker：新增 `Covers::wantTrayThumb(url)` 优先级最高，`loader` 调 `decode(96)` + upload? 不上传 GPU，仅缓存 CPU Bitmap。需要把 `trayThumb` 的生成从 GPU `upload()` 解耦。
3. 挂起时：`pending` 结果丢弃（generation 递增）；`loader` 内 `stopFlag` 不用于常规挂起（否则恢复后无法再用，除非重置）。可以在 `Covers::tick` 检查 `suspended` 标志直接丢弃 ready future。
4. 内存/显存验证：隐藏稳态 covers bytes=0（R4-02 后）；恢复后再按可见性加载，命中磁盘缓存应 0 网络。

### 涉及文件
- `src/main.cpp`：`Covers`（285-474）、`trayPanelState`（1118-1150）、`update`/`covers.tick` 调用点、R4-02 挂起逻辑。

### 预期收益
- 挂起态封面显存 0（已含在 R4-02 预算内）；后台不再有封面上传/解码结果进入显存；托盘面板在隐藏启动后也能显示封面（仅面板打开时 1 次 96px 磁盘/网络请求）。

### 回归测试要求
- `music_cover_disk_cache`、`music_cover_resize_queue`（既有环境失败）、`music_cover_cache_stability` 等；`--cover-stress-fixture` 回归。
- 新夹具：隐藏启动→打开托盘面板→断言 trayThumb 就绪与 1 次请求；挂起/恢复后封面重新出现（磁盘缓存命中，无重复网络）；`Covers::bytes` 在挂起后为 0。

---

## P1-8 / R4-08 游戏场景体验：全局热键、媒体键、托盘菜单

### 现状问题
- 全仓无 `RegisterHotKey`/`WM_HOTKEY`；`taskbar_media.hpp:11` 明确说明没有全局热键/SMTC；`WM_APPCOMMAND` 仅在自身窗口是接收者且来源属于本窗口时处理（`taskbar_media.hpp:78-81`）→ 游戏全屏时本应用失焦，媒体键不生效。
- 托盘右键菜单（`tray_window.hpp:99-123`）只有 打开 / 收起到托盘 / 退出，无播放控制；托盘左键面板有播放控制（`tray_panel.cpp` 已实现）。
- 窗口不置顶、恢复不抢焦点（满足）；无 balloon 通知（满足）；桌面歌词默认关（满足）。

### 实施方案
1. **全局热键**（低风险，先做）：
   - 在 `wWinMain` 创建主窗口后注册 `RegisterHotKey(hwnd, id, mods, vk)`：
     - 媒体键：`VK_MEDIA_PLAY_PAUSE`、`VK_MEDIA_NEXT_TRACK`、`VK_MEDIA_PREV_TRACK`、`VK_MEDIA_STOP`（modifiers=0；若注册失败说明被别的程序占用，记录并继续，不报错弹窗）；
     - 可选固定组合（可配置开关，默认开启/或仅通过托盘菜单/设置开关启用，避免与游戏冲突）：例如 `Ctrl+Alt+Space` 播放/暂停、`Ctrl+Alt+Left/Right` 上/下一首；具体键位建议先做成“媒体键必开 + 组合键默认关，设置里可开”。
   - `wnd` 过程新增 `WM_HOTKEY` → 将动作推入 `taskbarMedia` 的 `pending` 队列（`TaskbarMedia::push(Action)` 或直接 `app.act` 的队列；`wnd` 是全局函数，需通过全局指针/消息 PostMessage 到主循环：可 `PostMessage(hwnd, TaskbarMedia::CallbackMessage...)` 或新增全局 `std::atomic<Action>`；最简单：在主窗口过程里直接 `taskbarMedia.enqueue(Action)` 并返回 0，主循环每轮 `taskbarMedia.take()` 已在 2675 行处理）。
   - 退出时 `UnregisterHotKey`（`wnd` `WM_DESTROY` 或 `WM_ENDSESSION`）。
   - 注意 `RegisterHotKey` 需要窗口线程；热键在窗口隐藏/最小化时仍有效（全局）。
2. **WM_APPCOMMAND 增强**：保留现有 taskbar 按钮与焦点内 APPCOMMAND；加入全局热键后，游戏内媒体键由 `WM_HOTKEY` 接管（如果系统把媒体键优先给游戏/其它媒体会话，可能仍收不到——见 SMTC 可选项 P2）。`TaskbarMedia::decode` 可新增 STOP 动作（`Action::Stop` 或忽略/暂停）。
3. **托盘右键菜单**：
   - 在 `TrayWindow::showMenu` 增加：当前曲目名（禁用项）、上一首/播放暂停/下一首（根据 `TrayPanelState`/playing 状态启用/文案），分隔线，打开/收起/退出；选中后通过 `onContextMenu_` 回调或新回调把动作交给 `TrayPanel`/`App::act`；保留现有默认项与行为。
   - 需要把 `trayWindow.setContextMenuHandler` 扩展到能拿到当前 `TrayPanelState`（已由 `app.trayPanelState(...)` 提供）。
4. **桌面歌词**：默认关已满足；开启时保持 `WM_EX_TRANSPARENT` 锁定点击穿透（已有 `WS_EX_TRANSPARENT`）与 `SW_SHOWNOACTIVATE`；后台更新只在歌词文本变化时重绘（若 `DesktopLyrics::update` 已按 `operator==` 判等则无需改）。
5. **不抢焦点/不置顶/无通知**：继续保证；恢复窗口沿用现有 `SetForegroundWindow` 失败才 `FlashWindowEx` 的逻辑，不新增 `SetWindowPos(HWND_TOPMOST)`；不做 balloon 通知。

### 涉及文件
- `src/main.cpp`：`wnd`（2078-2102）加 `WM_HOTKEY`；启动/销毁注册/注销；`taskbarMedia` 队列入口；托盘上下文回调。
- `src/taskbar_media.hpp`：`Action` 扩展（Stop 可选）、`enqueue(Action)` 辅助（或复用 `message` 路径）。
- `src/tray_window.hpp`：菜单项 + 回调数据（`TrayPanelState` 或最小字段）。
- `src/tray_panel.cpp/.hpp`：如需从右键菜单触发同一 action 队列。
- `src/appearance.hpp`（可选配置项：全局热键开关/组合键）。
- 测试：`tests/` 离线测试（`TaskbarMedia::offlineTest` 扩展 decode/队列；TrayWindow 菜单离线测试如已有）。

### 预期收益
- 游戏全屏时仍能全局播放/暂停/上一首/下一首（媒体键 + 可选组合键）；系统托盘右键可直接控制；符合任务书游戏场景要求。

### 回归测试要求
- `music_tray_window`（现有）；扩展离线测试覆盖新增菜单/热键映射；`--interaction-test` 仍通过（键盘快捷键不影响现有注入）。
- 手工：注册热键成功/被占用两种情况的日志与行为；全屏游戏窗口焦点不被抢；托盘菜单各项动作。
- 若有冲突（某游戏也占用媒体键），提示已注册失败且不崩溃；设置关闭后注销。

---

## P1-9 / R4-09 启动顺序与懒初始化

### 现状问题
- 启动无条件执行 `Gpu::init`（266~406ms）+ ImGui + `FontPlan::make`（109~173ms）+ 首帧（~100–170ms）；即使以隐藏/托盘/后台播放方式启动也照付。
- 窗口在 `CreateWindowExW` 后立即 `ShowWindow`（A5），但首帧未好 → 短暂空白。
- `App` 构造立即发 `account()` + `recommend()`（R4-04 修）。

### 实施方案
1. **按需图形初始化**：
   - 正常可见启动：保持 A5“窗口先出现”的用户体验前提下，把 `Gpu::init`+ImGui+字体初始化延迟到窗口首次真正可见（`ShowWindow` 后立即）——与现在几乎相同（仍在首帧前）；可进一步把 `boot_window → boot_gpu` 的 266~406ms 与`App` 构造并行/提前（App 构造只读 prefs 很快；网络异步）。
   - 隐藏/托盘启动（`--start-hidden` 或配置记住上次退出在托盘）：不调用 `Gpu::init`、不创建 ImGui context、不烘字体；只创建 HWND（不 show）、托盘、任务栏、App（仅本地恢复）、音频（按需）；首次 `Foreground` 才 `ensureGfx()`（R4-02 同一路径）。
2. **音频启动顺序**：
   - 保留 `AudioPlayer` 懒创建；`--play-saved`/用户按播放时才 `aud().open`（MFStartup 在音频线程执行，不阻塞 UI 启动）。
   - 建议（可选，需确认行为改变）：应用启动自动恢复上次播放状态并在“上次退出时正在播放”情况下自动续播？任务书建议启动顺序含“恢复上次播放状态”，但产品是否要自动出声需确认；**默认保守**：只恢复队列/位置，等待用户播放（现状）。若开启自动续播，作为设置项/命令行夹具。
3. **启动数据**：见 R4-04 `uiShown` 门控。
4. **日志/打点**：新增 `boot_audio_ready`、`first_frame_ms`、`restore_ms`；在 `--perf-log` 模式记录。
5. **窗口显示策略**：正常启动保留 `ShowWindow` 早显示（perceived startup）；不做“隐藏到首帧再显示”除非测量显示更优（A5 已证明早显示 76ms vs 458ms，保留）。

### 涉及文件
- `src/main.cpp`：`wWinMain` 初始化段（2546-2651）、`Gpu` 创建/恢复逻辑、`show` 启动参数/新 CLI、`App` 构造。

### 预期收益
- 后台/隐藏启动：省 `boot_gpu` 328~406ms + ImGui/字体 110~173ms，启动到可播放（若自动恢复/用户操作）更快、启动峰值内存/显存不升高（不初始化 D3D/字体图集）。
- 正常前台启动：时间线与现持平或略好；首帧前不产生非必要网络请求（R4-04 后）。

### 回归测试要求
- 现有 `music_cold_start` 类（round3_s1 脚本）复测：正常可见启动窗口可见时间、boot_gpu/boot_fonts/boot_present 不退化；新增 `--start-hidden` 夹具：启动后无 `boot_gpu`/`font_atlas`、无 D3D 线程/显存；首次 `ShowWindow` 后正常初始化并截图；`--capture`/交互测试不受影响。
- ctest 32 项（31 通过 + 既有环境失败）。

---

## P1-10 / R4-10 请求取消、去重与前台等待优化

### 现状问题
- 无按请求取消：`Worker::post(latest=true)` 只清排队；在跑请求继续占用线程/连接直到返回/超时（`netease_http.cpp` 的 stop 只在读循环之间检查）。
- `hasPendingWork()` 任一 future valid 即让可见空闲判定活跃 → 60fps 渲染等待网络结果（`main.cpp:681-689,2907-2910`）。
- `recommend()` 登录失败后重复同一端点（`netease_provider.cpp:718-737`）；`requestRadio` 内 3 次 × `personalFM()`（`main.cpp:1001-1004`）。

### 实施方案
1. **请求级取消**：
   - `netease::HttpRequest` 增加 `std::shared_ptr<std::atomic_bool> cancel`（可选；空则用 provider 全局 stop 的现有语义）；`httpRequest` 合并检查 `stop || (cancel && *cancel)`。
   - `IMusicProvider` 现有方法签名不带 token；为需要“latest-only”的方法增加内部可选 token（不改抽象接口也可：在 `NeteaseMusicProvider` 增加设置/返回 token 的旁路，或给这些方法加默认参数 `CancelToken cancel={}`——`net ease_provider.hpp` 是具体类，`IMusicProvider` 抽象接口可保持旧签名，由 App 持有 `NeteaseMusicProvider` 具体指针？当前 `App::provider` 是 `shared_ptr<IMusicProvider>`；最省改动：`IMusicProvider` 增加虚方法不破坏？所有实现只有 `NeteaseMusicProvider` 与旧 `Provider`（不参与构建）……为减少接口面，可只在 `netease_http` 加全局“按线程的当前 cancel token” TLS（worker 线程同时只跑一个任务——`Worker` 保证同 Worker 串行），provider 在每次请求前从 TLS 取 token；App 在任务提交时设置/取消。需要仔细设计，避免误取消播放请求。列为方案选项，实施前评估。
   - **最小可行**：现有结果代次丢弃已覆盖正确性；优先补 `recommend` 去重、`requestRadio` 单次、`hasPendingWork` 降帧、`Worker` 完成通知（见下）。
2. **前台等待不 60fps**：
   - `Worker` 任务完成时 `PostMessage(hwnd, WM_APP_WAKE)`（hwnd 通过 `SharedPool` 全局注入；任务包装在 `post` 内完成后调用，若 hwnd 有效）；这样 `hasPendingWork()` 不需要让可见空闲一直 60fps：把 `active` 判定里的 `hasPendingWork()` 移除（或仅保留 0.5s 心跳，结果到达由消息唤醒）。交互/测试模式保持原路径。
   - 对持续动画（播放进度/波形/歌词）仍需可见播放时连续渲染（见 R4-01 的可见播放策略，本轮不强制降帧；可 P2 评估“仅进度条页面 30fps/低帧”）。
3. **去重/重试**：`recommend` 回退去重；`requestRadio` 单次；`fetchPlaylists` 的 `created/saved` 共享缓存已有（A3）；搜索/分类的 `latest` 队列保留。
4. **上传/下载池**：核对 `mediaWorker`、`lyricWorker`、`radioWorker` 等的 `latest` 标记是否覆盖所有只关心最新结果的 UI 请求（现有代码基本如此），确保旧的排队任务被 `jobs.clear()` 丢弃（注意 `Worker::post(latest)` 清空队列里可能有别的类型任务？每个 Worker 专用于一种类型所以安全）。

### 涉及文件
- `src/netease_http.hpp/.cpp`、`src/netease_provider.cpp`（可选 token 传递）、`src/main.cpp`（`Worker`/`hasPendingWork`/`refresh`/`requestRadio`/`Worker` 完成唤醒注入）、`src/music_provider.hpp`（如改接口）。

### 预期收益
- 过期搜索/页面切换请求不会继续占用 3 个池线程/连接（提升下一次请求延迟、减少无效流量）。
- 可见空闲时等待慢网络不再 60fps 拉满 CPU（从 ~57% 单核降到事件驱动/低帧）。
- 失败时网络请求次数下降（recommend/radio）。

### 回归测试要求
- 网络夹具：连续快速搜索/切换歌单/切歌，断言旧请求被取消/结果被丢弃且 UI 只显示最新；统计请求数减少。
- S2/S3 可见空闲加载期间 CPU 对比（CSV）：`hasPendingWork` 不再导致持续 60fps。
- 全部 ctest 31/32 通过；`--search-interaction-test`、`--playlist-interaction-test`、`--smooth-list-interaction-test` 等。

---

## P2 项目

- **R4-11 小项**：
  - `AppPeakMeter` 与 `AudioPlayer` 线程的创建/销毁策略（空闲较长时间后可释放 MF 引擎/音频会话以省线程与内存；**仅在暂停且无恢复计划时**，需测恢复延迟，不得播放中销毁）。
  - `App::sync()` 仅数据变化时执行（已如此）；`TrayPanelState.coverRgba` 每次拷贝 36 KB 可用 `shared_ptr<const Bitmap>` 共享；`colors()` 在隐藏时不跑。
  - 日志文件轮转/清理（保留最近 N 个 PID 日志）；`diag::start()` 在后台隐藏启动时仍开文件（很小）。
  - `pref.save()` 的 `WRITE_THROUGH` 与原子替换保留；合并为脏时写。
  - `view.cpp`：`g_animating` 在后台时不被 `state.playing` 强制置位（R4-01 的 `uiBackground`）。
- **R4-12 可选 SMTC / 多显示器 / 多实例**：
  - `SystemMediaTransportControls`（WinRT，链接已在 `windowsapp.lib`）注册媒体会话与缩略图/元数据，供系统媒体浮层与媒体键原生路由；需评估 SDK 头文件/ABI 兼容与无 WinRT 环境回退；若实现，桌面歌词/托盘/游戏场景更完整。
  - 多显示器/DPI 变化时挂起/恢复的尺寸/缩放；多实例互斥（当前无单实例锁，两个实例会抢热键/托盘图标——评估）。
- **R4-13 文档/CI**：`round4_results.md` 逐项记录；`NeteaseMusic/tools/perf-round4.ps1` 纳入仓库；若 `.github` 有 CI，补跑 ctest（不依赖真实账号的测试）。

---

## 实施顺序与里程碑（获得批准后）

| 里程碑 | 内容 | 退出标准 |
|---|---|---|
| M0 | 批准本计划；重链 `build/NeteaseMusic.exe`（含前两轮修复）并确认 32 项 ctest 31/32 | 基线二进制明确（记录大小/时间戳） |
| M1 | R4-05 测量/夹具 | 5×S1~S12 基线 CSV 产出；脚本不干扰其它实例 |
| M2 | R4-01 + R4-02 | 隐藏/全屏遮挡 Present=0；挂起后应用自持 GPU 资源 0，系统 GPU 计数器前后对比记录；恢复播放不中断；20 次挂起/恢复无崩溃 |
| M3 | R4-03 + R4-04 | S7/S8 5 分钟 CPU、唤醒/请求计数达标；后台切歌即时；后台无操作请求 0；歌词/评论/首页功能回归通过 |
| M4 | R4-06 + R4-07 | 字体图集/重建统计改善；封面挂起/恢复与托盘小图测试通过 |
| M5 | R4-08 + R4-09 + R4-10 | 全局热键/托盘菜单测试；隐藏启动跳过图形初始化；等待优化回归 |
| M6 | P2 + 最终 5×全场景复测 + docs/round4_results.md | 所有目标项有前后数据；未达标项如实标注原因（驱动/DWM/运行时） |

### 风险与回滚
- 每个 P0 项单独可回退（git 不自动提交；建议每项一个 patch/提交由用户决定；至少保留改前 exe/源码 diff）。
- R4-02 若实测释放设备后进程 Dedicated 下降不显著：仍保留“应用自持资源=0”的结果与 L1（成本低），L2 是否默认启用按恢复延迟/收益数据决定（可设为“隐藏超过 30s 才 L2”）。
- 任何音频回归立即回退 R4-03 的轮询改动（保留事件通知但恢复 30ms 兜底）。
- 遮挡检测若造成误判/闪烁：默认只对“全屏覆盖 + 500ms 持续”生效，并可配置关闭；测试模式禁用。

---

## 需要用户确认的事项（实施前）

1. 是否批准按本计划进入实施阶段（修改 `src/main.cpp` 主循环、`Gpu`/`Covers`/音频线程等核心路径）。
2. 前后台切换后 UI 状态策略：保留 `ImGuiContext`/`view::Local`（恢复后回到原页面与滚动位置，推荐）；还是销毁重建上下文（更彻底释放、恢复回到首页，`DrawView` 已有重置分支）。建议保留上下文 + 仅重建 DX11 后端与字体（风险较低、体验更好）。
3. “后台”触发条件是否包含“被全屏游戏窗口遮挡”（推荐：是，仅全屏/完全覆盖 + 500ms 持续 + 可配置关闭）——这关系到 S11。
4. 全局热键默认策略：默认注册媒体键（`VK_MEDIA_*`）+ 组合键默认关还是默认开？建议媒体键开、组合键默认关，设置/托盘可开。
5. 是否允许新增测试夹具 CLI（`--start-hidden`、`--auto-hide-after`、`--data-dir` 等）与 `NeteaseMusic/tools/perf-round4.ps1`、本地 mock API 服务器（仅测试用）；以及是否接受测试时使用隔离 profile（不改用户现有配置/凭据）。
6. 后台切歌是否接受“播完再请求”的现有语义（任务书要求；不预取下一首）；若希望消除结尾 170ms~4.8s 的换 URL 间隔，需要另立“下一首提前解析”需求（不在本轮默认范围）。
7. 是否允许在本轮把 `build/NeteaseMusic.exe` 重新链接为含前两轮修复的基线版本（当前 exe 是 03:47:45 旧链接，源码已有字形修复未链接）。

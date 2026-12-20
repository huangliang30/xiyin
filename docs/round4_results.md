# Round 4 实施结果（Background-First 后台轻量音乐播放器）

> 日期：2026-12-20
> 环境：Windows 11 10.0.26300，Ryzen 7 8845H（8C/16T），16 GB，Radeon 780M + RTX 4060 Laptop，主屏 1536×864，非管理员。
> 终版产物：`NeteaseMusic/build/戏音.exe`，2026-12-20 14:41:19，1,807,360 字节（Release，约 1.72 MiB）。
> 说明：本文件只记录真实执行的改动与实测；未实测项明确标“未测”。

---

## 1. 改动总览

| 编号 | 项目 | 状态 | 主要文件 |
|---|---|---|---|
| R4-01 | 前后台生命周期状态机 + 全屏遮挡检测 | 已实现 | `src/main.cpp`（主循环、`foregroundFullscreenCovers()`） |
| R4-02 | 后台释放图形资源 + 完整释放 D3D11 Device + 前台重建 | 已实现并实测 | `src/main.cpp`（`Gpu::releaseAll`、`startGraphics`/`suspendGraphics`、`Covers::releaseGpu`、`App::bindTextures/unbindTextures`） |
| R4-03 | 音频/主循环/峰值计事件驱动与降唤醒 | 已实现（真实播放未长测） | `src/audio.cpp/.hpp`、`src/app_peak.hpp`、`src/main.cpp` |
| R4-04 | 后台网络与启动加载治理 | 已实现并验证零请求 | `src/main.cpp`（`startUiData`、`maybeRequestLyrics`、存档节流、评论/登录门控）、`src/netease_provider.cpp`（推荐去重） |
| R4-05 | 测量/测试夹具（部分） | 已实现主要夹具 | `src/main.cpp`（CLI + diag 计数）、`docs/round4_*.md` |
| R4-06 | 字体图集瘦身 | 部分实现（字符集 499→478；图集尺寸未变） | `CMakeLists.txt`、`src/main.cpp`（`observe`） |
| R4-07 | 封面后台收敛 | 已实现释放侧（`Covers::releaseGpu`）；托盘按需小图未做 | `src/main.cpp` |
| R4-08 | 全局媒体键 + Worker 完成唤醒 | 媒体键已实现（未在真实游戏内实测）；托盘面板已有播放控制（左键面板即自定义右键菜单） | `src/main.cpp`、`src/taskbar_media.hpp` |
| R4-09 | 启动懒初始化（`--start-hidden`） | 已实现并实测 | `src/main.cpp` |
| R4-10 | 请求去重/前台等待优化 | 部分：推荐去重、电台单次、Worker 完成唤醒+A1 去掉 busy/hasPendingWork/coversBusy；按请求取消未做 | `src/main.cpp`、`src/netease_provider.cpp` |
| P2 | AppPeakMeter 生命周期、存档节流、SMTC、多显示器/多实例、mock API/profile 隔离 | PeakMeter/存档已完成；其它未做 | — |

（前两轮对话的修复已包含在终版：玻璃镜片采样 clamp；首页字形 `observeGlyph` + `FontPlan::observe` 预收集/`dirty`。）

---

## 2. 逐项实现说明

### R4-01/R4-02 生命周期与图形挂起/恢复
- 主循环状态由 `IsIconic(hwnd) || trayWindow.hidden() || (!captureWindow && !IsWindowVisible(hwnd))` 或“前台全屏窗口完全覆盖本显示器并持续 ≥500ms”判定为后台。
- 后台路径：不调用 `ImGui_ImplDX11_NewFrame`/`DrawView`/`ImGui::Render`/`gpu.finish`/`Present`；仍执行 `app.update(true)`、任务栏/托盘/桌面歌词更新。
- 进入后台 ≥2s 调用 `suspendGraphics()`：
  - 清空 `ViewState` 的 GPU 回调（glass/ambient/wallpaperLuma/wallpaperPreview/editGlass）；
  - `Covers::releaseGpu()`：清空全部封面 SRV 与待处理任务（保留 URL→palette/时间戳/托盘缩略图）；
  - `app.unbindTextures()` 释放 `v.texture` 捕获的品牌 `Mark` SRV；
  - `ImGui_ImplDX11_Shutdown()`（释放字体纹理、着色器、输入布局、缓冲，保留 `ImGuiContext` 与 Win32 后端/`view::Local` UI 状态）；
  - `Gpu::releaseAll()`：释放 swapchain/RTV、scene、composite、wallpaperSrv/thumbnails、glass/preset/ambient 渲染器，`ctx->ClearState/Flush`，最后 Reset Context/Device。
- 恢复到前台：`startGraphics()` 重新创建 D3D11 Device+SwapChain、`ImGui_ImplDX11_Init`、`covers.device`、`bindTextures`、`fonts.observe + fonts.make`（`releasePixels=true` 在下一次 `ImGui_ImplDX11_NewFrame` 后释放字体 CPU 数据）。
- 失败兜底：重建失败时进入轻量等待并下轮重试，不触碰空 swapchain。

### R4-03 音频/主循环/PeakMeter
- `AudioPlayer`：新增 `setBackground(bool)` 与自动复位事件句柄 `wakeEvent()`。前台播放保持 30ms 轮询；后台（隐藏且未开桌面歌词）播放等待改为 500ms 兜底（Opening/Buffering 250ms），`EngineNotify` 事件仍即时 `notify_one`；暂停/空闲/Ended 保持无限条件变量等待；每次状态更新 `SetEvent` 唤醒主循环。
- 主循环后台等待：`MsgWaitForMultipleObjects` 等待音频事件 + 消息队列；超时 = 40ms（桌面歌词或托盘面板可见）/50ms（有在飞请求）/1000ms 安全心跳。
- `AppPeakMeter`：改为 mutex+condition_variable；不活跃时线程阻塞等待（不再 100ms 轮询），仅可见且播放时 33ms 采样；隐藏/暂停调用 `active(false)`，并释放 WASAPI COM 对象。
- 桌面歌词开启时（即使窗口隐藏）保持音频 30ms 前台节奏，避免歌词高亮最多延迟 500ms。
- 音频结束时后台主循环被事件唤醒 → `update(true)` 检测 `Ended` → `step(1,true)` → 下一首 `playStream`（仍满足“播放结束后才请求下一首”）。

### R4-04 网络/启动门控
- `App` 构造函数不再发 `account()`/`recommend()`；新增 `startUiData()`，主窗口首次变为可见时调用一次：才启动账号 → 喜欢/歌单/电台填充，以及首页推荐。`--start-hidden` 启动时不会触发任何 UI 数据请求。
- 歌词按需：`start()` 不再请求歌词；新增 `ViewState::playerVisible` 回调（由 `Frame::render` 每帧上报播放页可见性），`maybeRequestLyrics()` 仅在“播放页可见 或 桌面歌词开启”时请求；内存缓存最近 24 首歌词；隐藏后非桌面歌词场景切歌不再拉歌词。
- 评论：`fetchComments()` 在 `uiBackground` 时直接返回；`update()` 末尾只有 `!hidden` 才触发评论刷新；隐藏不改变 `commentsOpen`，恢复后显示原状态。
- 登录二维码轮询：仅 `!uiBackground` 时轮询（最长 180s 逻辑不变）。
- 存档：去掉“首次 update 立即保存 + 每 12s 无条件保存”；改为 `saveDirty` 标记（切歌/播放/暂停/seek/音量/队列等动作置位）+ 播放中每 30s、暂停时每 60s 的周期兜底；退出仍保存。
- 推荐回退去重：`NeteaseMusicProvider::recommend()` 去掉对同一 `/api/v1/discovery/recommend/songs` 的第二次公共尝试。
- 电台请求：`requestRadio()` 由单次任务内 3 次 `personalFM()` 循环改为 1 次（失败由 15s 冷却控制下次）。
- `Worker` 完成唤醒：每个任务完成 `PostMessageW(hwnd, WM_APP+0x57)`；`wWinMain` 空闲门控（A1）去掉 `app.hasPendingWork()`、`app.coversBusy()`、`app.v.busy`，加载数据不再迫使可见空闲保持 60fps，数据到达由消息唤醒。

### R4-05 夹具/计数（已实现）
- CLI：`--perf-log`（sample 模式也开启 diag）、`--auto-hide-after <s>`、`--auto-restore-after <s>`、`--auto-quit-after <s>`、`--shot-after-restore <bmp>`、`--start-hidden`。
- diag 新事件：`gfx_start`、`gfx_suspend`（a=次数 b=presentCount c=drawViewCount）、`gfx_resume`、`gfx_resume_fail`、`perf_summary`（a=present b=drawView c=suspend）、`perf_summary2`（a=resume b=rc）、`fixture_shot`、`boot_gfx_deferred`、`hotkey_fail`、`lyrics_start`。
- 未实现：`--data-dir` 隔离 profile、本地 mock API、`--auto-play`、5×S1~S12 基准脚本（见 §5）。

### R4-06/R4-07 字体与封面
- `CMakeLists.txt` 静态字形扫描移除 `netease_provider.cpp`；`FontPlan::observe()` 增加 `append(v.libraryNotice)`；静态唯一非 ASCII 字符 499 → 478（注释中无独有字符，故降幅仅 4%）。
- 实测真实会话字体图集仍为 2048×2048（16 MiB），原因是真实数据动态字形（760 首喜欢/歌单/歌词等经 observe 增长），静态瘦身未改变图集尺寸；`font_atlas` 重建次数在真实 4 秒启动测试中仍有多轮（数据分多次到达）。
- 封面：`Covers::releaseGpu()` 挂起时清空所有 SRV/待处理任务并保留元数据；恢复后由可见性重新 admit（磁盘缓存命中）。托盘面板按需 96px 小图未实现（仍依赖可见时 upload 顺带生成）。
- **追加修复（播放条当前曲目 `?`）**：`FontPlan::observe()` 将 `v.current.title/artist/album` 追加进 `body` 使用的动态 `current` 字符集（原来只经 `observePlayerNames` 进入播放页的 `playerNameGlyphs`），并给歌单/专辑/歌手卡片补 `row.creator`。真实存档队列（index=4）启动验证：修复前播放条显示 `?不会绝? / 林??`，修复后显示“爱不会绝迹 / 林俊杰”；`ctest` 仍 31/32。

### R4-08/R4-09 游戏体验与启动
- 全局媒体键：`RegisterHotKey(hwnd, …, MOD_NOREPEAT, VK_MEDIA_PLAY_PAUSE / VK_MEDIA_NEXT_TRACK / VK_MEDIA_PREV_TRACK)`（仅非 sample 模式），`wnd` 的 `WM_HOTKEY` → `TaskbarMedia::enqueue` → 主循环既有动作队列；`WM_DESTROY`/卸载时注销；注册失败记 `hotkey_fail` 不致命。
- 托盘右键/左键：`trayWindow.setContextMenuHandler` 打开的自定义 `TrayPanel` 已包含播放/暂停/上/下一首/模式/音量/桌面歌词/恢复/退出控制（因此“托盘菜单缺少播放控制”在实现里已经存在，本轮未重做）。
- 启动懒初始化：`Gpu::init`/`ImGui_ImplDX11_Init`/`fonts.make` 移入 `startGraphics()`；`--start-hidden` 时窗口不显示、不创建 D3D11/字体，首次显示才初始化；`ShowWindow` 正常启动仍保持 A5 早显示（初始化后移极短，boot_present 实测 437→531ms）。
- 未做：SMTC（系统媒体会话/媒体浮层）、全局组合键（仅媒体键）、多实例互斥。

---

## 3. 实测数据（终版 exe）

### 3.1 demo 三态（同一进程：可见 → 隐藏 ≥2s 挂起 → 恢复）

命令：`戏音.exe --demo --auto-hide-after 3 --auto-restore-after 12 --auto-quit-after 15 --perf-log`

| 指标 | 可见播放（demo） | 后台挂起（隐藏 ~6s 后） | 恢复前台 |
|---|---|---|---|
| Working Set | 105.9 MB | 97.9 MB | 108.8 MB |
| Private Bytes | 139.6 MB | 131.4 MB（另一轮 118.6） | 143.9 MB |
| GPU Dedicated（GPU Process Memory） | 75.8 MB（另一轮 74.7） | **36.9 MB（另一轮 35.8）** | 75.9 MB（另一轮 68.7） |
| GPU Shared | 13.3 MB | **7.2 MB** | 13.4 MB |
| CPU（单核） | 60.826%（1s，demo 播放/60fps） | **0.000%（4s）** | 39.1%（0.6s，恢复后半秒） |
| 线程 | 99 | **44** | 99 |
| 句柄 | 858 | **621** | 854 |

日志证据：
- `gfx_suspend a=1 b=453 c=453`；`gfx_resume a=1 b=453 c=453` → 后台 6 秒间 Present/DrawView **零增长**；`perf_summary a=882 b=882 c=1`、`perf_summary2 a=1 b=0`。
- 恢复后 `font_atlas 1024×2048` 重建；`--shot-after-restore` 截图（1525×950）人工检查：字体、玻璃卡片、封面、品牌 Mark 全部正常（无 `?` 缺字）。
- 另一轮同流程：可见 GPU Ded 74.7→挂起 35.8→恢复 68.7；Private 141.0→118.6→130.1；线程 99→44→34（恢复 1s 内系统线程池尚未全部重建）；句柄 862→626→564。

> 说明：GPU Dedicated/Shared 为 Windows `GPU Process Memory` 进程级计数器；挂起后残余 ~36MB 为驱动/DWM/DXGI 等不可控部分；应用自持资源（swapchain/scene/composite/font/covers/wallpaper）已随 `Gpu::releaseAll()`/ImGui Shutdown/`Covers::releaseGpu()` 释放。

### 3.2 `--start-hidden`（后台启动，不显示窗口）

| 模式 | WS | Private | GPU Ded / Shared | 线程 / 句柄 | 日志 |
|---|---|---|---|---|---|
| demo `--start-hidden --auto-quit-after 4` | 20.3 MB | 3.8 MB | 0.0 / 0.0 MB | 7 / 259 | `boot_gfx_deferred a=16ms`；`perf_summary a=0 b=0 c=0`；无 `gfx_start` |
| 真实模式 `--start-hidden --auto-quit-after 4` | 22.7 MB | 4.2 MB | 0.0 / 0.0 MB | 10 / 325 | `boot_app a=15ms`、`boot_gfx_deferred a=32ms`；无 `recommend_start`/`account_resolved`/`liked_start`；`perf_summary a=0 b=0 c=0` |
| 真实模式可见启动 `--auto-quit-after 4` | — | — | — | — | `gfx_start a=437ms`、`boot_present a=531ms`；显示后才 `recommend_start`，随后 `account_resolved`、`liked_start`、`recommend_ok a=31`、`liked_ok a=760`；`perf_summary a=555 b=555` |

### 3.3 回归测试

- `ctest`（`NeteaseMusic/build`）：**31/32 通过**；唯一失败 `music_cover_resize_queue` 为 1536×864 屏幕下无法达到其 2000×1100 窗口要求的既有环境失败（与 round3 相同）。
- 覆盖：`music_audio_local`（AudioPlayer 改动）、全部 `music_*_ui` 交互测试、`music_client_fixture`、`music_glass_*`、`music_cover_*` 等。
- 普通 `--demo --capture --width 1220 --height 760 --scale 100` 截图正常（1,505 KB BMP，与改动前布局一致）。

---

## 4. 未完成/未验证（如实记录）

1. **真实在线播放的 S7/S8 5 分钟与 S9 后台切歌**：未实测（需要可播流/账号播放；本机进程已由用户退出）。`AudioPlayer` 改动经 `music_audio_local` 回归通过，后台播放路径的 CPU/唤醒/切歌延迟还需真实播放验证。
2. **S10 断网恢复 / S11 真实全屏游戏 / S12 托盘恢复**：遮挡检测与全屏逻辑代码已实现，但未用真实游戏/独占全屏窗口验证；托盘恢复在自定义面板中已有，但未做自动化断言。
3. **全局媒体键**：已注册，但未在真实游戏/独占全屏中验证生效；`RegisterHotKey` 可能被其它播放器占用（记录 `hotkey_fail`）。
4. **SMTC（系统媒体会话）**：未实现（P2 可选项）。
5. **`AppPeakMeter` 新实现**：未单独做运行时采样验证（仅编译 + 逻辑审查；只在真实可见播放时激活）。
6. **字体图集**：静态字符 499→478，但真实图集仍 2048×2048；进一步按字体分集/动态字形批处理未做。
7. **按请求取消（WinHTTP 传输中取消）**：未实现（仍为排队清空 + 结果代次丢弃）；`--data-dir` 隔离 profile、本地 mock API、5 次×S1~S12 自动基准脚本未做。
8. **`--start-hidden` 的真实自动续播**：未实现；隐藏启动后由用户通过托盘/媒体键操作或恢复窗口再播放（现有语义）。
9. **遮挡误判**：逻辑限定“同一显示器 + 前台窗口盖满显示器 + 持续 500ms + 非 shell 类”，测试模式禁用；未做长时间多窗口边界测试。

---

## 5. 复现命令

```powershell
# 构建
cmake --build D:\网易云音乐\vode\NeteaseMusic\build --target NeteaseMusic

# 回归
ctest --test-dir D:\网易云音乐\vode\NeteaseMusic\build --output-on-failure

# demo 隐藏→挂起→恢复→截图（日志在 %LOCALAPPDATA%\NeteaseMusic\logs\neteasemusic-<pid>.log）
戏音.exe --demo --auto-hide-after 3 --auto-restore-after 12 --auto-quit-after 15 --shot-after-restore D:\tmp\restore.bmp --perf-log

# 后台启动懒初始化（不创建图形）
戏音.exe --start-hidden --auto-restore-after 3 --auto-quit-after 6 --shot-after-restore D:\tmp\from_hidden.bmp --perf-log
```

相关文档：`docs/round4_analysis.md`、`docs/round4_optimization_plan.md`、`docs/round4_benchmark.md`。

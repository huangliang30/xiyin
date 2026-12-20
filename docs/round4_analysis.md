# Round 4 只读分析：Background-First 后台轻量音乐播放器

> 阶段：第四轮 **第一阶段（只读分析）**，未修改任何产品源码。
> 日期：2026-12-20
> 环境：Windows 11 10.0.26300，Ryzen 7 8845H（8C/16T），16 GB RAM，Radeon 780M + RTX 4060 Laptop，主屏 1536×864，非管理员。
> 依据：当前工作树源码走读（行号引用为 2026-12-20 04:10 时的源码状态）、`round3_results.md` / `round3_benchmark.md`、`.tooling/round3_*.csv`、本地 diag 日志、对正在运行的已登录实例的一次只读采样。

---

## 0. 本轮开始前的工作树状态（必须知道）

1. 前两轮对话已修改但尚未提交的内容：
   - `CaesarUI/ui/include/ice_glass/dx11.hpp`：`glass()` 着色器把非 edge-only 镜片的折射采样限制在镜片矩形内（修复首页卡片顶边残字）。
   - `NeteaseMusic/src/main.cpp` / `src/view.cpp`：首页“推荐歌曲”网格与“我的喜欢”卡片补齐 `observeGlyph`；`FontPlan::observe()` 预收集首页最多可见的 9 条推荐 + 6 条喜欢，并在数据变化带来新字形时置 `dirty=true`（修复首次进入首页文字显示为 `?`）。
2. `NeteaseMusic/build/NeteaseMusic.exe` 当前是 **2026-12-20 03:47:45、1,793,024 字节** 的版本：包含着色器修复，但**未包含**字形修复（修改源码时该 exe 正被运行中的实例占用，链接失败 `LNK1104`，对象文件已重编译）。本轮分析期间该实例（PID 26012）已经退出，阶段二开工前应先完成一次重新链接，再以新 exe 采基线。
3. 用户运行实例退出前的一次只读观测（不是正式 5 轮基线，见 §3.4）：
   - 隐藏态（`MainWindowHandle=0`），命令行无参数；6 秒内 CPU ≈ 0.00%（单核）。
   - GS：WS 118.3 MB、Private 157.7 MB、**GPU Dedicated 82.4 MB、GPU Shared 0.7 MB**、线程 96、句柄 1026。
   - 其 diag 日志显示本次会话**没有** `play_request` / `audio_state`（没有播放过），`font_atlas a=2048 b=2048`（16 MiB），启动 `boot_gpu=328ms`、`boot_fonts=438ms`、`boot_present=516ms`，启动即请求了 `recommend`（31 首）与 `liked`（760 首）。

---

## 1. 结论摘要（先看这一节）

1. **当前没有真正的前后台双模式**。只有“可见窗口”和“最小化或托盘隐藏”两条路径：
   - 最小化/托盘隐藏：不再执行 `ImGui::NewFrame`/`DrawView`/`Present`，但主循环仍是 **100ms（桌面歌词或托盘面板可见时 40ms）一次的 `MsgWaitForMultipleObjects` 轮询**，隐藏 8 秒后只调用 `Gpu::releaseIdleGlass()` 释放 scene/composite/wallpaper 四类资源。
   - 可见但正在播放：`active` 判定含 `app.v.playing || app.v.buffering`，**游戏全屏盖住播放器窗口时仍以 60fps 持续 `DrawView`+`Present`**（没有任何遮挡/前台窗口检测）。
2. **GPU 资源在后台没有真正释放**。D3D11 Device/Context、SwapChain（实测 11,318 KiB）、glass/ambient/preset 着色器、ImGui DX11 对象、字体图集、封面纹理在隐藏态仍常驻；真实运行日志里字体图集达到 **2048×2048 = 16 MiB**（round3 只测到 1024×2048 = 8 MiB）。隐藏空闲实例实测 GPU Dedicated 82.4 MB，说明需要验证“完全释放 D3D11 Device 能否把驱动侧常驻也降下来”。
3. **后台存在多处“无意义唤醒”**：
   - 主循环隐藏态 10 Hz 轮询（`app.update(true)` + 任务栏更新 + 桌面歌词更新 + `MsgWaitForMultipleObjects` 100ms 超时）。
   - 音频工作线程播放中 **每 30ms** 轮询一次（33 Hz；淡入淡出时 8ms）。
   - `AppPeakMeter` 独立线程在首次播放后**永久存在**，播放中 33ms、非播放 100ms 轮询（WASAPI 峰值，只给 UI 波形用）。
   - 首次 `App::update` 就触发 `save()`（写 `player-v1.txt`，`MOVEFILE_WRITE_THROUGH`），此后**每 12 秒写盘一次**，与是否播放、是否隐藏无关。
4. **后台网络并非 0**：
   - 真实模式启动即在 `App` 构造函数里发 `account()` 与 `recommend()`；账号返回后又触发 `liked()`（实测 760 首）、`createdPlaylists()`/`savedPlaylists()`、必要时 `personalFM()` 电台填充——全部与“启动即后台播放”无关。
   - 每次切歌 `start()` **无条件请求歌词**（`fLyrics=lyricWorker.post(...)`），隐藏/后台也一样。
   - `commentsOpen` 不会随窗口隐藏而关闭；隐藏期间切歌会在 `update()` 末尾继续 `fetchComments()`。
   - `requestRadio` 失败时在一次任务内顺序重试 `personalFM()` 最多 3 次；`recommend()` 失败回退链最多 4~5 次顺序请求。
5. **音频本身与 UI 线程独立**（Media Foundation 在自己的 MTA 工作线程上），隐藏/最小化不会停播；但“播放结束→下一首”的检测依赖主循环轮询 `audio->status()`，隐藏态最坏有 ~100ms 额外延迟；`start()` 的 `playStream` 按需发起（未预取下一首），符合任务书“播放结束后再触发下一首”的方向。
6. **游戏场景体验缺口**：全仓库没有 `RegisterHotKey`/`WM_HOTKEY`（`taskbar_media.hpp:11` 注释明确写着没有全局热键）；媒体键只在自身窗口收到 `WM_APPCOMMAND` 且消息源属于本窗口时生效；没有 SMTC/系统媒体会话；托盘右键菜单只有打开/收起/退出，没有播放控制项。
7. **启动路径仍以“完整客户端”为目标**：窗口 `ShowWindow` 立即显示（A5 的“窗口先出现”），随后无条件执行 `Gpu::init`（D3D11 设备 + 交换链 + glass 着色器编译，实测 266~406ms）与 `FontPlan::make`（首次 109~173ms），再进入首帧（`boot_present` 547~797ms）。即使应用以后要以隐藏/托盘方式启动，这些成本目前也会付出。

---

## 2. 项目结构与模块地图

构建目标（`NeteaseMusic/CMakeLists.txt:8`）只编译下列源文件；`provider.cpp`（QQ 适配）是历史归档，不参与当前构建。

| 文件 | 职责 | Round 4 关注点 |
|---|---|---|
| `src/main.cpp`（~2.9k 行） | `App`（状态、请求、动作、存档）、`Gpu`（D3D11/glass/壁纸/环境光/资源统计）、`FontPlan`、`Covers`、`SharedPool`/`Worker`、`wWinMain` 主循环、窗口过程 | 主战场：生命周期、主循环、GPU 释放、网络调度、启动顺序 |
| `src/view.cpp` / `view.hpp` | ImGui 页面绘制（`DrawView`/`Frame`）；`Local` UI 瞬时状态；`g_animating` | 后台时完全不调用 `DrawView`；恢复时 UI 状态处理；字形观测 |
| `src/audio.cpp` / `audio.hpp` | `AudioPlayer`：独立线程 + Media Foundation `IMFMediaEngine`（AUDIOONLY），Mailbox/Request 异步命令 | 后台唤醒节流、事件通知、暂停空闲等待 |
| `src/netease_provider.cpp` | `NeteaseMusicProvider`：全部网易云 API 调用、会话/二维码登录、播放地址、歌词、评论、歌单、搜索 | 请求入口与重试/取消策略 |
| `src/netease_http.cpp/.hpp` | WinHTTP 封装：线程本地会话复用、手动 Cookie、超时、`stop` 检查 | 无法中途取消阻塞中的 `WinHttpReceiveResponse`；按请求取消的改造点 |
| `src/netease_weapi.cpp` / `netease_json.cpp` / `netease_qr.cpp` | 加密、JSON、二维码生成 | 无后台驻留 |
| `src/cover_disk_cache.hpp` | 压缩图片磁盘 LRU（128 MiB/1024 条可配）；启动不扫描，`get()/usage()/clear()` 时惰性 scan | 后台按需/取消；启动不同步扫描（当前已满足） |
| `src/tray_panel.cpp/.hpp` | 托盘左键面板（GDI+ 绘制到分层窗口，无定时器，按状态变化重绘） | 隐藏态 40ms 仅在其可见时需要 |
| `src/tray_window.hpp` | 托盘图标、右键菜单、`WM_CLOSE`→隐藏 | 游戏场景入口；可加播放控制菜单项 |
| `src/taskbar_media.hpp` | 任务栏缩略图按钮 + `WM_APPCOMMAND` 路由；**无全局热键** | 全局热键/媒体键补齐 |
| `src/desktop_lyrics.cpp/.hpp` | 桌面歌词分层窗口，默认关（`appearance.hpp:11` `desktopLyrics=0`），首次启用才创建窗口 | 默认关闭满足“可选”；启用时隐藏态 40ms 更新 |
| `src/app_peak.hpp` | `AppPeakMeter`：独立 `std::jthread` 轮询本进程音频会话峰值 | 首次播放后常驻；后台/暂停仍轮询 |
| `src/system_fonts.cpp` | 系统字体枚举（按需，仅设置页/字体页调用） | 启动不枚举（已满足） |
| `src/ambient_renderer.hpp` | 播放页动态背景着色器（4 个 GPU 对象，首次 `enqueueAmbient` 时初始化） | 随 Gpu 一起释放 |
| `src/glass_lab.hpp` | 玻璃调试窗口（`open()` 才创建 HWND） | 非默认打开，无后台开销 |
| `src/appearance.hpp` / `app_settings.hpp` | 注册表外观配置默认值 | 新增冷热键/后台策略开关的落点 |
| `src/diag.hpp` | 最多 8000 行事件日志到 `%LOCALAPPDATA%\NeteaseMusic\logs\neteasemusic-<pid>.log`，只写数值 | Round 4 计数器/打点的落点 |

---

## 3. 当前运行架构与资源来源

### 3.1 启动顺序（真实模式实测）

`wWinMain`（`main.cpp:2443`）实际顺序：

1. 解析参数 → `diag::start()` 打开日志（`main.cpp:2533`）。
2. `CreateWindowExW` → **立即 `ShowWindow(hwnd, show)`**（A5，`main.cpp:2548`）。
3. `taskbarMedia.bind(hwnd)`（`main.cpp:2551`）。
4. **无条件** `Gpu::init(hwnd, captureWindow)`：创建 D3D11 Device + 2 缓冲 Flip 交换链 + 编译 `ice_glass` 着色器（`main.cpp:2552`，`Gpu::init` 1709-1717）。
5. `ImGui::CreateContext()` + `ImGui_ImplWin32_Init` + `ImGui_ImplDX11_Init`（`main.cpp:2553-2554`）。
6. `App app(base, sample)`（`main.cpp:2557`；构造函数 698-760）：
   - 读注册表外观、读 `player-v1.txt`（最多 500 首保存队列）；
   - 创建 `CoverDiskCache`（不扫描）、`WinHttpOpen` 封面的会话（`main.cpp:712-715`）；
   - 真实模式：**立即** `fAccount = accountWorker.post(account)` 与 `refresh()`（`main.cpp:741`）。
7. 建立 `TrayPanel` 对象（轻量，无窗口直到 `open()`）、`GlassLab lab`（仅读 profile 文件）、`DesktopLyrics` 对象（轻量；GDI+ 与窗口在启用时才创建）。
8. `app.update()`；`fonts.observe(app.v)`；`fonts.make(...)`（**同步**字体烘焙，`main.cpp:2651`）。
9. 进入主循环（`main.cpp:2673`）。

实测时间线（本机）：

| 事件 | round3 demo（A5 后） | 真实模式日志（9524，21:32） | 当前运行实例日志（26012） |
|---|---|---|---|
| boot_window | 0 ms | 0 ms | 0 ms |
| boot_gpu | 266 ms | 406 ms | 328 ms |
| boot_imgui | 266 ms | 406 ms | 328 ms |
| boot_app | 266 ms | 422 ms | 328 ms |
| boot_fonts | 375 ms | 687 ms | 438 ms |
| boot_present（首帧 Present） | 547 ms | 797 ms | 516 ms |

窗口在第 2 步就已可见，但真正首帧要等到 `boot_present`；中间是空白。启动即进入账号/推荐等网络请求。

### 3.2 主循环的两条路径

`for(int frame=0; !done; frame++)`（`main.cpp:2673`）每轮做：消息泵 → 任务栏/托盘动作 → `app.v.fullscreen=...` → 分支：

**A. 隐藏/最小化分支（`main.cpp:2711-2718`）**：条件 `IsIconic(hwnd) || trayWindow.hidden()`。
- 隐藏 8 秒后执行一次 `gpu.releaseIdleGlass()`（释放 `stage/source/compositeSource/compositeSrv/wallpaperSrv`，置 `wallpaperId=-1`，`main.cpp:2010-2014`）。
- `app.update(true)` → `updateTaskbar()` → `desktop->update(...)` → 若托盘面板可见则更新。
- `MsgWaitForMultipleObjects(0, nullptr, FALSE, (desktopLyrics || trayPanel.visible()) ? 40 : 100, QS_ALLINPUT)`。
- `continue`：**不进入**后面的 `gpu.resize` / `app.update(false)` / 字体重建 / `DrawView` / `Present`。
- 结果：隐藏态 **UI Present = 0**（已满足“后台 UI 持续渲染次数 0”的基本要求），但仍是 10–25 Hz 轮询循环；`App::update(true)` 仍会处理全部 future、`covers.tick(true)`、`sync()`、`colors()`、`audio->status()`、每 12s `save()`，以及 `commentsOpen` 引发的 `fetchComments()`。

**B. 可见路径（`main.cpp:2725` 起）**：
- 每帧 `gpu.resize(...)`（尺寸不变时仅 `makeScene()` 检查）。
- `app.update()`（非 hidden）；`fonts.observe` 若 `fontsChanged`；
- 字体重建判定：`scale` 变、`fonts.dirty`、`glyphGrowth`（pending ≥180ms）、`compact` 变、`forceFontRefresh`、`stableFontChange`（115ms 稳定）。
- 建立 `ViewState` 的 glass/wallpaper/ambient 回调；清屏；`ImGui_ImplDX11_NewFrame()`；`DrawView(app.v)`；`ImGui::Render()`；`gpu.finish(app.v)`（玻璃合成 + `ImGui_ImplDX11_RenderDrawData`）；`Present(1,0)`。
- **空闲门控（A1，`main.cpp:2906-2914`）**：只有 `!captureWindow && !interaction && !labPickTest && !lab.isOpen()` 时生效；`active = sawMessage || app.v.playing || app.v.buffering || app.v.busy || viewDirty || fontsChanged || fonts... || ViewAnimating() || hasPendingWork() || coversBusy() || io.WantTextInput || trayPanel.visible() || !a.type.empty()`；不活跃时 `MsgWaitForMultipleObjects(..., 500, QS_ALLINPUT)`，但**每轮仍会先完成上述整个渲染段**（只是不额外阻塞 500ms）。
- 关键：**`v.playing` 为 true 时 `active` 恒为 true → 可见且播放时始终 60fps 全帧渲染**；被全屏游戏遮挡、被其他窗口完全盖住也一样（无任何遮挡检测）。

### 3.3 退出路径

- 默认 `closeToTray=0`：主窗口 `WM_CLOSE` 未被托盘截获 → 默认过程销毁窗口 → `WM_DESTROY` → `PostQuitMessage` → 主循环退出。
- `closeToTray=1`：`TrayWindow::message` 拦截 `WM_CLOSE` → `hideToTray()`（`tray_window.hpp:157`、83-92）。
- 主循环退出后：`ImGui_ImplDX11_Shutdown` → `ImGui_ImplWin32_Shutdown` → `ImGui::DestroyContext` → `DestroyWindow`（若仍存在）→ 离开 `try` 作用域时 `App` 析构（`~App`: 置 `coverStop`、`audio->pause()`、`saveAppearance`、`provider->cancelLogin()`、`cancelProviderJobs`、`save()`）→ `trayPanel/lab/desktop` 析构 → `gpu` 最后随函数返回析构。
- `SharedPool` 是 Meyer's singleton（`sharedPool()`），析构时 `closing=true`、清队列、join 3 个线程；`Worker` 析构只置 `closing/closing`（不 join，任务若在跑会继续到结束）。WinHTTP 线程本地会话故意不关闭（注释：避免 DLL 卸载/加载器锁；交给进程回收）。

---

## 4. 后台资源占用来源（分项）

### 4.1 GPU / 图形资源

| 资源 | 所属 | 估算/实测大小 | 当前生命周期 | 隐藏时是否释放 |
|---|---|---|---|---|
| D3D11 Device + Immediate Context | `Gpu::device/ctx`（`main.cpp:1671`） | 驱动管理，进程 Dedicated 的大头（round3：自持纹理之外约 45~50 MB 差；当前隐藏实例 Ded 82.4 MB） | 启动创建 → 进程退出 | **否** |
| SwapChain（2 缓冲，FLIP_DISCARD，RGBA8） | `Gpu::swap` | 1525×950 实测 11,318 KiB（≈11.05 MiB） | 启动/尺寸变化时创建/ResizeBuffers | **否**（`releaseIdleGlass` 不含） |
| RTV | `Gpu::rtv` | 绑定交换链缓冲 | 同上 | 否 |
| scene：半分辨率 RT + SRV（`stage/source`） | `Gpu` | 实测 1,413 KiB（≈1.38 MiB @1525×950） | `makeScene()` 按需；`resize`/`releaseIdleGlass` 重置 | 隐藏 8 秒后释放；恢复时 `gpu.resize`→`makeScene` 重建 |
| `compositeSource` + `compositeSrv`（全分辨率拷贝，供玻璃折射） | `Gpu` | 实测 3,564 KiB（≈3.48 MiB @1525×950） | 首次 glass job 时惰性创建；无 job 帧末重置 | 隐藏 8 秒后释放 |
| `glassJobs[24]` / `lenses` | `Gpu` | CPU 侧小对象；`ice_glass::Renderer` 内含 deferred context、VS/PS、cbuffer、sampler、rasterizer、blend ×2 | 启动 `glass.Initialize` 编译 | 否 |
| `presetRenderer`（壁纸预设着色器） | `Gpu` | 惰性（使用预设壁纸时） | 首次 `presetReady()` | 否 |
| `AmbientRenderer`（播放页动态背景） | `Gpu::ambient` | 2 shader + cbuffer + blend + raster（无 RT） | 首次 `enqueueAmbient` 时初始化 | 否 |
| `wallpaperSrv` + `thumbnails[4]` | `Gpu` | scene 分辨率纹理 + 4×176×99；定制壁纸 CPU 侧 `Bitmap` 另存 `App::wallpaperImage/Thumb` | 壁纸变化时重建 | `wallpaperSrv` 隐藏 8s 释放；`thumbnails` **不重置**（小） |
| 字体图集（GPU 纹理） | `ImGui_ImplDX11` 后端，由 `FontPlan::make` 决定尺寸 | round3 demo 1024×2048 = **8 MiB**；真实播放日志 **2048×2048 = 16 MiB** | 启动烘焙；字体/DPI/紧凑模式变化或动态字形增长时整表重建 | **否**（仅在 `ImGui_ImplDX11_InvalidateDeviceObjects()` 时销毁重建） |
| 封面纹理（`Covers::map` 中的 SRV） | `Covers` | 软上限 12 MiB / 硬上限 24 MiB / 隐藏 idle 目标 4 MiB（`main.cpp:288`） | `Covers::upload` 在 UI 线程创建；`trim/sweep` 释放 SRV（CPU 侧仅保留 `palette`/统计） | 隐藏 2s 后 `tick(true)` 把总量 trim 到 4 MiB；**待完成 3 个解码任务仍会跑完并写盘** |
| 品牌 Mark 纹理 | `music::brand::Mark`（捕获在 `v.texture` lambda 中） | ≤256×256 | 首次请求时加载；`device` 变则重载（`music_icon.hpp:69-77`） | 否（极小） |
| `GlassLab` | 栈对象 | 无窗口时仅 profile 数据 | `open()` 才创建 HWND | 不适用 |

**结论**：隐藏态应用自持仍是 SwapChain（~11 MiB）+ 字体图集（8~16 MiB）+ 封面（≤4 MiB，trim 后）+ 若干小纹理 ≈ **23~31 MiB** 的 GPU 显存；更关键的是 **D3D11 Device 与驱动分配从未释放**——这正是当前隐藏实例仍显示 Dedicated 82.4 MB 的原因之一。`releaseIdleGlass` 只处理了约 5 MiB 的 scene/composite/wallpaperSrv，对进程 Dedicated 几乎不可见（round3 已观察到 74.4→74.4 MB）。

另：`Gpu::MemoryReport`（`main.cpp:1978-2009`）统计的是**应用自身纹理估算**（swapchain/scene/composite/font/covers/wallpaper），不是驱动/DWM 的 Dedicated 实际值；`IDXGIAdapter3::QueryVideoMemoryInfo` 的 Local/NonLocal 是**适配器全局**口径，不能当进程占用用（round3 A0 已确认）。下一轮验收必须继续以 `\GPU Process Memory(*)\Dedicated Usage/Shared Usage` 按 PID 聚合为进程级口径，并补充 `\GPU Engine(*)\Utilization Percentage` 与内部统计对照。

### 4.2 线程、定时器与唤醒源

| 唤醒源 | 线程 | 周期/条件 | 证据 | 后台问题 |
|---|---|---|---|---|
| 主循环隐藏分支 | UI 线程 | 100 ms（桌面歌词或托盘面板可见时 40 ms）超时轮询 + 输入消息 | `main.cpp:2711-2717` | 10–25 Hz 空转唤醒（只做 `app.update(true)` 等） |
| 主循环可见分支（空闲 A1） | UI 线程 | 无活动时 500ms 超时 | `main.cpp:2906-2914` | 播放中 `v.playing` 使 `active` 恒真 → 60fps 全帧渲染（即使被游戏遮挡） |
| 主循环可见分支（播放） | UI 线程 | 60fps（Present 带 VSync） | `main.cpp:2889` | 同上；CPU 单核 ~57–61% |
| 音频工作线程 | `AudioPlayer` 线程 | **播放/Opening/Buffering 时 `wait_for(30ms)`**；Envelope 过渡时 8ms；暂停/空闲/结束无限等 | `audio.cpp:406-437`（414 行） | 播放中稳定 33 Hz 唤醒；作为对照，暂停时已正确使用条件变量无限等待（415 行） |
| `Session::finish` 淡出 | 音频线程 | 8ms 循环直到 750ms 淡出结束（退出时） | `audio.cpp:196-203` | 仅退出路径 |
| `AppPeakMeter` | 独立 `std::jthread`（首次播放后创建，永不销毁） | 播放中 33ms、非播放 100ms 轮询 | `app_peak.hpp:45-71`（63 行 sleep） | 后台播放 30 Hz、后台暂停 10 Hz 永久唤醒；`audioEnergy` 只服务 UI 波形 |
| 共享工作池 | 3 个 `std::thread`（`SharedPool(3)`） | 条件变量等待；`Worker::post` 唤醒 | `main.cpp:103-136` | 常驻 3 线程；播放 URLs/歌词/封面/网络请求都在这里排队 |
| Media Foundation / WinRT / WIC / DirectWrite 内部线程 | 系统 | 首次播放后 MF 线程出现（源码注释实测约 6 个）；`IMFMediaEngine` 还可拉起网络字节流线程 | `main.cpp:602-604`、`audio.cpp:400` | 播放必需，但若后台暂停后仍长时间保留可考虑释放引擎（需评估恢复延迟） |
| 封面 `tick` 清扫 | UI 线程调用 | 每 2s 一次 `sweep`；`admit` 16ms 节流（仅可见） | `main.cpp:331-345`、372-404 | 隐藏时 `tick(true)` 仍 2s 清扫/trim（轻量，可接受） |
| 托盘图标重试定时器 | UI 线程 `SetTimer` | 仅 Explorer 重启且注册失败时 250ms×12 次，成功后 `KillTimer` | `tray_window.hpp:62-73,162-165` | 非持续 |
| 登录二维码轮询 | 共享池任务（由 UI 线程每轮 `update` 触发） | `pendingLogin` 时每 **1.8s** 一次 `pollLogin()`，最长 180s 过期 | `main.cpp:1319-1326` | 登录页可见时合理；窗口隐藏后仍会等到过期或取消 |
| 自动存档 | UI 线程 | **首次 update 立即一次**，之后每 **12s** 一次 `save()`（`player-v1.txt` 临时文件 + `MoveFileEx(..., WRITE_THROUGH)`） | `main.cpp:1355`、571-580 | 隐藏/暂停也写盘；`WRITE_THROUGH` 强制落盘 |
| 无操作调度器 | — | 应用没有 `WM_TIMER` 驱动的 UI 刷新；无全局钩子 | 全仓 grep（仅托盘重试 SetTimer） | 主要问题不是定时器，而是上述轮询循环 |

**自有线程合计（首次播放后）**：SharedPool 3 + AudioPlayer 1 + AppPeakMeter 1 = **5 个**（不含系统运行时线程）。隐藏实例总线程 96 左右，大部分来自 MF/WinRT/WIC/DirectWrite/WinHTTP 等运行时，需要后续用线程枚举/ETW 分解（列为待测项）。

### 4.3 进程内存/CPU/GPU 基线数据（来自 round3 与当前观测）

**round3 优化后（A0~A6）中位值（3 次采样，`.tooling/round3_after_samples.csv`）：**

| 场景 | WS MB | Private MB | Commit MB | GPU Ded MB | GPU Shared MB | CPU 单核% | 线程 | 句柄 |
|---|---|---|---|---|---|---|---|---|
| S2 空闲 demo（`--demo`，播放演示曲） | 106.0 | 140.5 | 141.4 | 74.5 | 13.3 | 58.97 | 99 | 860 |
| S2b 真实未登录空闲 | 105.1 | 141.7 | 142.6 | 74.6 | 13.7 | 0.86 | 95 | 967 |
| S3 首页 demo | 95.4 | 134.7 | 135.6 | 74.7 | 13.4 | 60.77 | 87 | 747 |
| S4 搜索页 demo | 96.7 | 133.6 | 134.4 | 71.5 | 12.4 | 59.41 | 87 | 747 |
| S6 喜欢列表 demo | 92.3 | 127.6 | 128.4 | 71.7 | 12.1 | 58.88 | 87 | 747 |
| S7 歌单页 demo | 104.7 | 136.1 | 137.0 | 71.5 | 12.2 | 58.83 | 99 | 862 |
| S8 歌词页 demo | 105.3 | 137.1 | 138.0 | 73.3 | 12.9 | 59.57 | 99 | 862 |
| S9 播放页 demo（`--demo-track 1`） | 105.5 | 138.4 | 139.3 | 74.4 | 12.8 | 56.93 | 99 | 863 |

**round3 登录态（`.tooling/round3_login.csv`，3 次可见 10s 后采样 4s CPU）**：WS 115.1~115.7 MB、Private 145.2~150.7 MB、GPU Ded 74.6~74.8 MB、Shared 13.2~13.7 MB、CPU 单核 4.3 / 27.73 / 30.83%（加载后不同时点）、线程 106、句柄 1064~1068。
**round3 最小化 12s（已登录）**：CPU 单核 0.39%、WS 116.0 MB、GPU Ded 74.4 MB、Shared 13.1 MB、线程 105、句柄 1085。
**round3 冷启动（`.tooling/round3_s1.csv`，`--demo`）**：窗口可见 389/76/78 ms（冷/热/热）；窗口可见瞬间 WS 64.3~70.9 MB、GPU Ded 74.6~74.7 MB、线程 41~57——此时首帧尚未渲染完成（随后 WS 翻倍到 ~95–106 MB）。
**round3 `--freeze-demo` 静止**：5~6% 单核（另一次 18.36% 波动）；真实未登录空闲 0.9%；已登录加载完成后 4.3~30.8% 视采样时点。
**round3 `--demo --gpu-mem-report`（1525×950）**：交换链 11,318 KiB、scene 1,413 KiB、composite 3,564 KiB、字体图集 8,192 KiB（demo 1024×2048）、covers 5,659 KiB（demo 6 首）、应用自持合计 30,147 KiB；系统计数器 Dedicated 74.73 MB，最小化 8s `releaseIdleGlass` 后仍 ~74.7 MB。
**当前隐藏实例只读样本（单次，非 5 轮）**：WS 118.3 MB、Private 157.7 MB、GPU Ded 82.4 MB、GPU Shared 0.7 MB、CPU ≈0.00%（6s，单核）、线程 96、句柄 1026；`font_atlas` 2048×2048；无播放事件。

### 4.4 网络请求来源梳理（真实模式）

| 入口（源码位置） | 触发 | 请求 | 后台是否需要 | 现状问题 |
|---|---|---|---|---|
| `App` 构造 `fAccount=account()`（`main.cpp:741`） | 启动 | `/api/w/nuser/account/get`（若已有会话） | 后台播放**不需要** | 启动即发；即便隐藏启动也会发 |
| `App` 构造 `refresh()`（`main.cpp:741`、805） | 启动 | `/api/v1/discovery/recommend/songs`，失败回退再发同一端点、`/api/personalized/newsong`、`charts()`、`chartTracks()`（最多 4~5 次顺序请求） | 不需要 | 启动即发；失败回退链放大网络请求 |
| `useAccount()` → `fetchLikes()`（`main.cpp:1171`、806） | 账号解析成功 | `liked()`：1 次 ID + 最多 4 次 detail（760 首实测） | 不需要 | 启动后自动拉全量喜欢（760 首） |
| `useAccount()` → `fetchPlaylists()`（838-844） | 账号解析成功 | `createdPlaylists()`（内部一次 `/api/user/playlist?uid&limit=1000` 并缓存 5s） + `savedPlaylists()` 命中缓存 | 不需要 | 启动即发；A3 已把两次并为一次真实网络请求 |
| `useAccount()` → `ensureRadioQueue()` → `requestRadio()`（1008-1012、991-1007） | 账号解析成功且队列低位 | `personalFM()`，循环最多 3 次 | 不需要 | 登录后网络放大；应改为播放到低位/用户触发时按需 |
| `start()` → `fMedia=mediaWorker.post(playStream)`（`main.cpp:1371`） | 播放/切歌/恢复 | `/api/song/enhance/player/url?...` 按音质降级顺序最多 4 次 | **需要** | 只有播放结束/手动切歌才发（无下一首预取），方向正确；`latest=true` 清排队但无法中止在跑请求 |
| `start()` → `fLyrics=lyricWorker.post(lyric)`（`main.cpp:1375`） | 每次切歌 | `/api/song/lyric?...`（`netease_provider.cpp:1170-1182`） | **不需要**（界面/桌面歌词未请求时） | 无条件拉取；后台切歌也拉 |
| `comments-open` → `fetchComments()`（`main.cpp:1036-1056`、1557-1559） | 用户打开评论页 | `/api/v1/resource/comments/...` | 不需要 | `commentsOpen` 不随隐藏关闭；`update()` 末尾（1356 行）在隐藏时切歌仍会为下一首拉评论 |
| `act("interlude-comment")`（1501-1508） | 播放页可见且设置开启（默认 `interludeComments=0`） | 评论接口 | 不需要 | 由 View 每帧/条件触发；后台不绘制所以不触发 |
| 搜索/分类/专辑/歌手/歌单详情/购买 | 用户主动操作 | 对应 API | 不需要 | 仅用户操作触发；`latest` + 结果代次校验；已排队任务在 `Worker::post(latest)` 时清掉，在跑请求无法取消 |
| 登录二维码 `pendingLogin`（1319-1326） | 用户点登录 | `beginLogin()` 1 次 + `pollLogin()` 每 1.8s（最长 180s） | 不需要 | 隐藏后仍继续轮询到过期/取消 |
| 电台补歌 `requestRadio`（991-1007） | 队列不足 3 首/播完/登录后 | `personalFM()` 最多 3 次循环 | 视播放需要 | 可在后台触发（登录后的 `ensureRadioQueue` 与队列低位）；重试次数偏多 |
| 收藏/歌单编辑写操作（`setLiked` 等） | 用户操作 | 写 API | 不需要 | 仅用户操作触发 |
| 封面下载（`Covers` loader，`main.cpp:718-737`） | 仅 UI 绘制调用 `texture()/get()` 且 `!hidden` 才 `admit()`（431 行） | 网易 CDN HTTPS（仅 `*.126.net` 等白名单；`coverRaw`） | 不需要 | 隐藏时不再 admit；但已在跑的 ≤3 个任务会完成解码/写盘（结果不 upload）；`stopFlag` 只在退出时置位 |

其他观察：
- WinHTTP 超时：`netease_http::httpRequest` 默认 15s（连接/发送/接收各 15s，另有总 deadline）；封面 `WinHttpSetTimeouts(h,1500,1500,2000,2000)`（`main.cpp:713`）。
- 重试策略：除上面 recommend 回退链、radio 3 次循环、登录 1.8s 轮询外，没有自动重试循环；电台失败有 15s 冷却（`radioRetryAfter`）。播放失败进入 `AudioState::Error`，由用户重试/切歌，`E_ABORT` 只在初始 seek 探测时重试一次（`audio.cpp:283-301`）。
- 取消：App 用 `Worker::post(..., latest=true)` 清空排队任务 + 结果代次校验（search token、`request`/`detailKey`/`commentMid` 等）；`provider->cancelPending()` 把 `stop` 置 true 且不可恢复，仅在退出时调用（`~App`）。**没有按请求粒度的取消令牌**，在飞请求会占着池线程直到返回/超时。
- `hasPendingWork()`（`main.cpp:681-689`）把任意 future 处于 valid 视为“活跃”，使**可见空闲时加载期间仍保持 60fps 渲染**（网络慢时 CPU 一直高）。
- 启动时的 `liked_ok a=760` 会把 760 条 Track/ViewTrack 同时拷贝进 `v.liked`（`sync()` 重建），并触发 `fontsChanged` 与 `observe()` 预收集；这不是后台必需的。

### 4.5 封面与字体缓存

- 封面：`Covers`（`main.cpp:285-474`）内存 LRU 12/24/4 MiB、3 个 Worker、`admit()` 16ms 节流、`seenSince` 需 ≥55ms 才入队（防止快速滚动时给只是路过的封面下载）、解码与调色板计算在 worker 线程、上传只在 UI 线程且 `!hidden`；`sweep()` 每 2s 释放 70s 未可见纹理、`trim()` 到软/硬/idle 目标；`trayThumb` 96×96 CPU 缩略图从上传时顺带生成。重复解码控制：同 URL thumb/large 各自只入队一次（`pending` 按 tier 标记）；`playback-art:` 前缀优先 CDN `?param=WxH`。**缺口**：设备释放后没有“重新上传/重建 SRV”机制（当前也不释放设备）；`Covers::device` 是裸指针；隐藏启动且从未显示过主窗口时 `trayThumb` 为空（托盘面板无封面），需要按需小图路径。
- 磁盘缓存：`CoverDiskCache` 构造不扫描；`get()` 内 `nextScan_` 到期才 `scan()`（`cover_disk_cache.hpp:260,275`）；默认 128 MiB/1024 条、7 天新鲜/30 天最长、30s 失败冷却；in-flight 去重。**启动不同步扫描（已满足）**。
- 字体：`FontPlan`（`main.cpp:2103-2275`）静态字形集由 CMake 预扫描 5 个源文件（`CMakeLists.txt:33-41`）：`view.cpp` 256 个、`main.cpp` 328 个、`netease_provider.cpp` 175 个、`settings_ui.inc` 185 个、`playlist_ui.inc` 70 个，去重共 **499 个非 ASCII 字符**（含注释、错误文案里的字）。`fixed` 字形集被 `medium/title/hero/playerTrackFont/playerArtistFont/activeLyric/passiveLyric` 7 个字体使用（`make()` 的 `add(..., dynamic=false, ...)`），`body` 使用动态 `live`；`playerTrackFont/playerArtistFont` 用 `playerNameRanges`；歌词用 `lyricRanges`。真实日志显示图集 1024×2048 或 2048×2048（8/16 MiB），且一次会话里多次 `font_atlas` 重建。`FontPlan::make()` 每次重建会从系统字体文件读入（`fontSources`，微软雅黑 TTC 约 19.7 MB + 19.3 MB 级），下次 `ImGui_ImplDX11_NewFrame` 后才 `ClearTexData/ClearInputData/releaseSources` 释放（`main.cpp:2754`）。
- 上次修复后的行为：`observe()` 对新增动态字形置 `dirty=true`（数据变化当帧 `DrawView` 前完成重建）；`DrawView` 里 `observeGlyph` 的增长仍走 180ms `glyphGrowth` 节流。仅预收集首页最多 9 推荐 + 6 喜欢，避免 760 首喜欢一次性进图集。

### 4.6 音频核心生命周期

- `AudioPlayer` 首次需要播放/打开时才创建（`App::aud()`，`main.cpp:606-612`），在此之前不启动 Media Foundation —— 已符合“音频按需初始化”。`run()` 内 `CoInitializeEx(MTA)` + `MFStartup(MF_VERSION)` + `CoCreateInstance(CLSID_MFMediaEngineClassFactory)`，线程退出时 `MFShutdown/CoUninitialize`（`audio.cpp:398-441`）。
- 每首歌/每次 `open()` 生成新 `generation` 并新建一个 `IMFMediaEngine`（`MF_MEDIA_ENGINE_AUDIOONLY`）；`Session::close()` 做 `engine->Shutdown()` + `Reset()`（`audio.cpp:205-212`）。**不会**在隐藏/恢复时销毁重建音频引擎。
- 播放中工作线程 `wait_for(30ms)` 轮询一次 `apply()`：刷新位置/时长/可播区间（seekable 每 1s 或事件时查）、超时检测（Opening/Buffering >25s → Error）、状态机。暂停/空闲/Ended 时进入 `wake.wait` 无超时等待（`audio.cpp:409-415`）→ 暂停态不唤醒（符合“暂停减少后台处理”）。
- `EventNotify`（`audio.cpp:97-120`）：任何 MF 事件（除 VOLUMECHANGE、NOTIFYSTABLESTATE）都置 `pending.event.changed` 并 `wake.notify_one()`；错误事件记录 kind/code。**目前 App 不监听唤醒，只靠主循环 `audio->status()` 轮询**。
- 播放结束：`update()` 检测 `AudioState::Ended` → `step(1, true)` → `start(next)` → 新 `playStream` 请求（`main.cpp:1346`、1377-1399）。隐藏时这个检测发生在 100ms 轮询节拍里 → 下一首请求最多晚 ~100ms 才发出；真实日志里 `stream_reply` 曾出现 **4,838 ms**（一首歌换 URL 4.8 秒）和 ~170–200ms 的样本，网络延迟是切歌间隔的主要来源。
- `AudioStatus` 每次 `status()` 复制含 `std::string error` 的结构；`App::update`（包括 hidden 路径）每轮调用一次。
- `AppPeakMeter`：`v.playing && !audioMeter` 时创建（`main.cpp:1349`），`active(v.playing)`；`peak()` 作为 `v.audioEnergy` 驱动 UI 波形/背景。隐藏/暂停时线程仍在（见 §4.2）。

---

## 5. 与任务书要求的差距对照

| 任务书要求 | 现状 | 差距/备注 |
|---|---|---|
| 主窗口隐藏后停止 UI 渲染 | 最小化/托盘隐藏已停 `DrawView`/`Present` | 但被全屏游戏“遮挡但仍可见”不算隐藏 → 仍 60fps |
| 不持续调用 Present | 隐藏分支 `continue` 不 Present | 可见播放恒 60fps；无遮挡降频 |
| 不运行无意义 UI 定时器 | 无 `WM_TIMER` UI 刷新 | 隐藏分支 100ms 超时轮询、音频 30ms、PeakMeter 33/100ms、12s 存盘、登录 1.8s 仍在跑 |
| 不主动加载封面/歌词/评论/非必要数据 | 封面只在 UI 绘制时 admit（隐藏不 admit）；歌词每次切歌都拉；评论在 `commentsOpen` 时隐藏也拉；启动拉账号/推荐/喜欢/歌单/电台 | 需要延迟/门控 |
| 不进行无意义网络轮询 | 无定期推荐/喜欢轮询；登录轮询有界 | 启动 + 歌词 + 评论 + 电台重试是主要冗余 |
| 释放 RenderTarget/Shader/SwapChain/图形资源 | 隐藏 8s 只释放 scene/composite/wallpaperSrv | SwapChain/RTV/Device/字体图集/封面 SRV/glass/ambient/preset 未释放 |
| 评估完全释放 D3D11 Device | 未评估/未实现 | 本轮 P0 要原型 + 实测 |
| 保留 Win32 消息窗口、托盘、全局快捷键、音频 | HWND/托盘/任务栏/音频均保留 | **没有全局快捷键**；媒体键仅自身焦点时有效 |
| 音频不依赖 UI | 音频独立线程 + MF；隐藏不停播 | 下一首检测依赖 UI 轮询节拍；PeakMeter 依赖 UI 生命周期 |
| 后台按需网络/图片下载 | 封面不 admit；播放 URL 按需 | 启动非播放请求、歌词、评论、电台可再治理 |
| 无操作进入事件等待 | 可见空闲 A1 500ms 自愈等待；暂停音频无限等待 | 隐藏主循环与音频播放线程仍周期轮询 |
| 前台按需初始化 D3D11/UI/字体/封面 | 启动全部初始化（窗口先 Show 后 GPU ~266–406ms、字体 ~109–173ms 再首帧） | 需按需初始化与懒启动路径 |
| 关窗回收资源 / 恢复重建不影响播放 | 关窗默认退出（closeToTray=0）；未实现后台释放/恢复流程 | 本轮 P0 核心 |
| 启动先播放能力后非必要功能 | `App` 构造先恢复队列/位置，但未自动播放；同时发账号/推荐 | 账号/推荐/喜欢/歌单/电台应延后；恢复播放按下 Play 才发 URL（符合“按需”） |
| 全局播放/暂停/上一首/下一首快捷键 | 无 `RegisterHotKey`/`WM_HOTKEY`；`WM_APPCOMMAND` 仅限自身窗口焦点/任务栏按钮 | 需新增 |
| 系统托盘菜单 | 右键菜单：打开/收起/退出；左键面板有播放控制 | 可补播放/切歌/显示歌词项 |
| 不抢占焦点、不强制置顶、无多余通知 | 未置顶；恢复时 `SetForegroundWindow` 失败才 `FlashWindowEx`；无 balloon | 已满足；恢复逻辑需保持 |
| 桌面歌词默认关闭、不影响后台资源 | `appearance.hpp:11` 默认 0；窗口/GDI+ 懒初始化；启用后隐藏态 40ms 更新 | 默认关闭满足；启用时按需刷新即可 |
| 封面 LRU / 小范围后台缓存 / 不下载不可见封面 | 已有 LRU + 隐藏 idle 4 MiB + `admit` 门控 + 只在绘制时 `get()` | 补充：挂起释放 SRV + 托盘小图按需；待处理任务收尾 |
| 字体动态加载、避免一次性加载大量歌单/歌曲 | 动态字形 + 只预收集 9+6；已修首帧字形缺失 | 静态 `fixed` 499 字（含注释/错误文案）可瘦身；图集可达 16 MiB |
| 启动不同步扫描全部封面缓存/字体枚举 | `CoverDiskCache` 惰性 scan；系统字体仅设置页枚举 | 已满足 |
| 非当前播放模块提前初始化 | `TrayPanel`/`GlassLab`/`DesktopLyrics` 在启动即构造（轻量）；`Gpu`/ImGui/字体/`TrayPanel` 的 WinHTTP 封面会话/`coverDisk` 在启动即建 | `Gpu`+ImGui+字体是主要提前成本；WinHTTP 封面会话按需可再评估 |
| 图片并发 ≤3 | `workers.size()==3` | 已满足 |
| Release EXE ≤5MB | 1.79 MB（对象未重链） | 已满足 |
| 音频稳定、不降质、不频繁重建引擎 | 只在切歌/Stop 时重建 MF Engine；不触碰采样率；不销毁重建 | 维持；后台释放 D3D 不能影响音频 |

---

## 6. 可以安全释放 / 不能释放的资源

### 6.1 可以安全释放（前提：窗口隐藏 / 最小化 / 被全屏遮挡超过宽限期，且不在帧渲染中）

| 资源 | 释放方式（设计） | 备注 |
|---|---|---|
| SwapChain + RTV | 释放 RTV、`swap->ResizeBuffers(0,0,0,DXGI_FORMAT_UNKNOWN,0)` 或整体释放交换链；由同一 HWND 恢复时重建 | 只在 `Present` 之后、下一帧开始前做；避免销毁窗口 |
| D3D11 Device + Context | 先释放所有 device-owned 对象（Gpu 全部 ComPtr、`ImGui_ImplDX11_Shutdown`、`Covers` SRV、`Mark` 纹理、`v.texture` 回调清空），再 `ctx->ClearState()`、`Flush()`，Reset 各 ComPtr | 目标是验证驱动分配是否随设备释放；必须实测，不能只靠任务管理器数字下结论 |
| scene/composite/wallpaperSrv/thumbnails | 已部分由 `releaseIdleGlass` 释放；扩展为挂起时全释放 | `thumbnails` 目前未释放 |
| 字体 GPU 纹理 + ImGui DX11 后端对象 | `ImGui_ImplDX11_Shutdown()`（或 Invalidate + 释放）；字体图集 CPU 侧此时已 `ClearTexData/ClearInputData`，恢复时重新 `fonts.make()` | 需保证恢复时 `releasePixels` 流程重新走一遍 |
| glass/preset/ambient 渲染器对象 | 随 `Gpu` 释放或提供 `reset()` | 着色器编译成本（~200–300ms）恢复时一次性付出；可缓存已编译 bytecode 以缩短（P2 可选） |
| 封面 SRV | `Covers::releaseGpu()`：遍历 map `srv.Reset()`、`bytes=0`；**保留** map 条目、`palette`、`touched/visible` 时间 | 恢复后 `get()/admit()` 从内存时钟触发，命中磁盘缓存，不发网络；`trayThumb` 保留 |
| 字体 CPU 源缓存 | 已在每次 bake 后 `releaseSources()` 释放 | 无需额外动作；不要长期持有 TTC 字节 |
| 待上传的封面结果 | 隐藏时 `tick(true)` 已不 upload；可进一步丢弃在飞结果 | 在飞 worker 任务仍会完成 |
| `AppPeakMeter` | 后台且 UI 不可见时 `active(false)` 并让线程在条件变量上等待/或延迟创建 | 波形数据只服务 UI；恢复时重新激活 |
| 可选：CPU 壁纸原图 `wallpaperImage`（最大 1600px，约 10 MB） | 隐藏时释放，恢复时按 `appearance.wallpaperPath` 重新解码；需 worker + 恢复延迟 | 仅自选壁纸；预设壁纸无 CPU 大图 |

### 6.2 不能/不应释放（或必须保留到进程退出）

- **HWND（可隐藏但不要销毁）**：托盘恢复、任务栏按钮、`WM_APPCOMMAND`、`WM_DPICHANGED`/`WM_DISPLAYCHANGE`、热键消息（若注册到主 HWND）、单实例标识。
- **托盘图标/窗口类/菜单**、**任务栏按钮 COM (`ITaskbarList3` + 4 个 HICON)**（轻量，保证游戏内任务栏控制可用）。
- **音频**：`AudioPlayer` 工作线程、Media Foundation 运行时、当前 `IMFMediaEngine` 会话与网络流缓冲（正在播放/暂停的音频）、`queue`、`history`、`queueIndex`、`radioStock`、音量/淡入淡出/平衡设置、`audioVolumePending` 等。**不能**在进入后台时 `audio->stop()`/销毁引擎。
- **播放状态与偏好**：`Pref`（volume/shuffle/repeat/index/position/queue 前 500 首 + track-meta）、`Appearance`、当前曲目元数据（标题/歌手/封面 key/时长/增益/峰值）、`v.current` 等。
- **会话与网络基础设施**：`provider`（含内存中的登录 Cookie/uid），`SharedPool` 3 线程（按需播放 URL/歌词/切歌请求依赖），`coverHttp` WinHTTP 会话（连接池），线程本地 WinHTTP 会话（故意不关闭），`CoverDiskCache` 对象及其磁盘索引（惰性扫描，保留可省去恢复时重扫）。
- **`FontPlan` CPU 状态**（`fixed/live/lyricGlyphs/playerNameGlyphs` 等字形集、`prev*` 配置）：很小，保留可让恢复重建复用已学动态字形。
- **`ImGuiContext` CPU 侧（可选）** 与 `view::Local` UI 状态：若选择保留上下文则恢复后回到原页面/滚动位置；若选择销毁上下文，`DrawView` 已有 `ui.context != GetCurrentContext()` 重置逻辑（`view.cpp:3131-3132`），会回到默认页面（`Page::Home`），需产品确认可接受。
- **`diag` 日志**（可关闭/轮转，但不影响正确性）；**桌面歌词窗口**（若用户启用，它本身就是用户要的前台叠加层，需保留并在后台按位置刷新）。

---

## 7. 潜在稳定性风险与约束

1. **释放 D3D 设备时的生命周期/悬挂指针**
   - `App::covers.device` 是裸指针；`Covers` 的 SRV 必须先于 device 全部 Reset，`Covers::pending` 不能再有 upload 路径。
   - `App` 构造时捕获的 `v.texture` lambda 持有 `mark`（`music::brand::Mark`），`Mark::get` 会在 device 指针变化时自动重载（`music_icon.hpp:72-75`）—— 天然安全，但需保证 release 后到 restore 前不会被调用。
   - `v.compositeGlass/compositeScrollGlass/registerGlass/drawAmbient/wallpaperLuma` 每帧重建捕获 `gpu` 引用（`main.cpp:2743-2750`），挂起后必须清空/置空，避免 ImGui 残留回调在 device 释放后触发。
   - `FontPlan::make()` 重建时会 `io.Fonts->Clear()` 并重新 `AddFontFromMemoryTTF`；`ImGui_ImplDX11_Shutdown/Init` 的顺序必须保证：先关闭旧 DX11 后端 → 释放旧 device/swapchain → 创建新 device/swapchain → `ImGui_ImplDX11_Init` → 置 `fonts.dirty/forceFontRefresh` 触发 `InvalidateDeviceObjects + fonts.make()`（否则 `io.Fonts` 的 InputData 已被 `ClearInputData()` 清空，`GetTexDataAsRGBA32` 会无字形可建）。
   - 可能同时存在 `ImGui_ImplWin32` 平台后端：它与 D3D 无关，可保留；但 `ImGui_ImplDX11_Init` 期望 `io.BackendRendererUserData==nullptr`，需要先 `ImGui_ImplDX11_Shutdown()`。
2. **前后台切换与播放连续性**
   - 只能在帧间（`Present` 后）挂起；不能在 `DrawView`/`gpu.finish` 中途销毁对象。
   - 挂起期间必须在音频结束时仍能推进到下一首：后台等待必须保留“收到音频状态变化/播放 URL future 完成”的唤醒能力；若改为纯 `MsgWaitForMultipleObjects` 无限等而没有唤醒源，会漏掉 `fMedia` 完成、`AudioState::Ended`，导致停播或卡在 Opening。
   - 若隐藏期间用户通过任务栏/媒体键/托盘切歌、播放或暂停，`act()` 可能产生新的 `fMedia`、`fRecs` 等 future；后台调度仍需处理它们（至少 `fMedia`/`fRadioFill` 必须处理）。
   - 恢复时窗口尺寸/DPI 可能已变；`WM_DPICHANGED` 在隐藏窗口上是否到达不确定，恢复后 `gpu.resize(clientRect)` + `scale=GetDpiForWindow/96` 必须重新应用并强制字体重建。
3. **音频线程轮询改事件驱动**
   - `IMFMediaEngine` 的事件集合是否覆盖所有需要的状态跳变（Waiting/CanPlay/Playing/Paused/Ended/Error/TimeUpdate）需在真实流上验证；若事件缺失，必须保留兜底轮询（后台 250–500ms）。
   - `EventNotify` 在 MF 线程回调，`Mailbox` 锁内不调用引擎；worker 线程 `wait_for(30ms)` 谓词是 `quit||dirty`；改成更长等待时，`wake.notify_one()` 已能即时打断等待，但 `apply()` 的结果写回 `box->status` 仍需保持线程安全。
   - `EngineNotify::EventNotify` 目前收到事件只置 `changed=true`，`status.state` 在 `apply()` 里由 `GetReadyState()/IsPaused()/IsEnded()` 推导；若后台把轮询降得太低，状态更新时机会改为“事件到达后”，需验证 `Ended` 事件一定触发 `apply()`。
4. **音频结束检测/切歌延迟**
   - 当前 hidden 主循环 100ms 轮询才有机会发现 `Ended`；即便改成事件唤醒，仍要在 `apply()` 里调用 `IsEnded()` 并写状态，再由 UI 线程 `step()` 发下一首 `playStream`。设计上建议音频线程检测到 Ended 后通过 `PostMessage(hwnd, WM_APP_AUDIO_STATE)`（或 Win32 event + `MsgWaitForMultipleObjects`）立即唤醒主循环，缩短到“事件 → 主循环 → 请求”；实测日志中 `stream_reply` 波动 170ms~4.8s，恢复速度取决于网络，需用本地桩做确定性测试。
5. **后台持久化**
   - 去掉“每 12s 无条件 `save()`”时，需保留：切歌/开始、暂停、seek、音量、退出时的保存，以及播放中每 30–60s 的兜底保存；否则异常退出会丢进度。
   - `pref.save()` 用 `WRITE_THROUGH`（会刷盘）；不要为降 CPU 改成不可靠的异步写；可合并（仅在脏时写）。
6. **遮挡检测（全屏游戏）**
   - 仅凭 `GetForegroundWindow()` 可能误判（alt-tab 到部分覆盖窗口、任务栏/UAC 安全桌面、锁屏、悬浮歌词/录屏工具）。建议：`fg != hwnd && fg 是顶层窗口 && 其窗口矩形覆盖 fg 所在显示器完整矩形（全屏无边框/独占）+ 持续 ≥500ms` 才进入“被遮挡后台”，其余情况保持可见渲染；capture/interaction/lab 模式禁用该逻辑；允许用户配置关闭。
   - 误判后果是“窗口其实可见但不重绘”，需保证任何恢复条件（输入消息、`WM_SHOWWINDOW`、`WM_ACTIVATE`、托盘恢复、窗口可见性变化）都能立刻退出被遮挡状态并重绘一帧。
7. **撤销/回滚与既有行为**
   - A1 的可见空闲门控只在 `!captureWindow && !interaction && !labPickTest && !lab.isOpen()` 生效；重构循环时必须保留该条件，否则所有 `ctest` 交互/截图测试会因进入等待而不推进。
   - `interaction` 测试通过固定帧号注入输入并断言，主循环重构/插入挂起逻辑不能改变其帧序列（测试模式强制走原路径或显式禁用后台挂起）。
   - `music_cover_resize_queue` 在当前 1536×864 环境为既有失败（需 ≥2000×1100 窗口），不是回归；其余 31 项通过是回归底线。本轮改字体/设备重建后需再跑同一套 32 项，并增加设备挂起/恢复的专项测试。
8. **内存目标约束**
   - 不应为了追求 <30 MB 去裁剪 MF/系统运行时或减少音频缓冲；实际 WS ~92–118 MB 主要来自 Windows 运行时/D3D/DWM/WIC/字体；后台释放 D3D 设备与字体图集可减少应用可控部分，但 DWM/驱动残留可能不会立刻下降，需按实测如实报告（round3 的教训）。
9. **日志与磁盘**
   - 真实模式每次启动创建 `%LOCALAPPDATA%\NeteaseMusic\logs\neteasemusic-<pid>.log`（不清理旧文件，单会话最多 8000 行），长时间多次启动会积累小文件；可作为 P2 清理项（但不得影响 diag 可观测性）。

---

## 8. 建议的 Round 4 工作边界（与计划文档对应）

- 本轮先建立**可复现测量工具**（P0-5），再按顺序做：前后台状态机（P0-1）→ 图形资源挂起/恢复（P0-2）→ 音频/主循环事件化（P0-3）→ 网络与启动加载治理（P0-4）→ P1（字体瘦身、封面细节、游戏热键/托盘、启动顺序、请求取消）。
- 每一项都遵循：改动 → 编译 → 32 项 `ctest`（现有基线 31 通过 + 1 既有环境失败）→ 对应 S 场景 5 次采样前后对比 → 更新 `docs/round4_results.md`；任何未实测项在文档中标注“未测”。
- 详细拆分、文件级方案、预期收益、回归测试见同目录 `round4_optimization_plan.md`；基线口径、S1~S12 场景与验收门槛见 `round4_benchmark.md`。

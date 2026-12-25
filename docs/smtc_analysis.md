# 戏音 SMTC 接入只读调查（第一阶段）

> 调查对象：戏音（工程目录 `NeteaseMusic/`，工作区 `D:\网易云音乐\vode`）
> 调查日期：2026-12-25
> 调查性质：**只读分析**。未修改任何业务代码，未编译，未运行 SMTC 集成测试。
> 相关文档：`docs/smtc_implementation_plan.md`

## 1. 结论摘要

1. **当前状态**：全仓没有任何 System Media Transport Controls（SMTC）实现。现有的媒体控制只有三套替代入口：
   - 任务栏缩略图工具栏按钮（`ITaskbarList3::ThumbBarAddButtons`，上一首 / 播放暂停 / 下一首）；
   - 全局媒体键热键（`RegisterHotKey`，`VK_MEDIA_PLAY_PAUSE` / `VK_MEDIA_NEXT_TRACK` / `VK_MEDIA_PREV_TRACK`）；
   - 窗口焦点内的 `WM_APPCOMMAND` 处理。
   Windows 11 音量面板/快速设置媒体卡片、锁屏媒体信息、系统媒体键路由、耳机按键都**不会**显示或控制戏音。
2. **可行性**：**可以直接接入**。戏音是传统 Win32 桌面程序（非打包应用），主线程已经是 STA（`CoInitializeEx(COINIT_APARTMENTTHREADED)`），项目已使用 C++/WinRT（`Windows.Data.Json`），已链接 `windowsapp.lib`、`runtimeobject.lib`。当前 Windows SDK 10.0.26100.0 自带 `winrt/Windows.Media.h`（SMTC 投影）与 `um/SystemMediaTransportControlsInterop.h`（桌面互操作 `GetForWindow`），CMake 不需要新增第三方依赖或 NuGet 包。
3. **推荐 API**：用 `RoGetActivationFactory` 获取 `ISystemMediaTransportControlsInterop`，调用 `GetForWindow(hwnd, ...)` 得到 `Windows.Media.SystemMediaTransportControls`，手动维护 `PlaybackStatus`、`DisplayUpdater`（元数据 + 封面）、`TimelineProperties` 与按钮事件。**不迁移**到 `Windows.Media.Playback.MediaPlayer`，**不重构** `IMFMediaEngine`。
4. **音频架构无需改动**：`IMFMediaEngine` 由 `AudioPlayer` 的独立 MTA 工作线程持有，命令经 `Mailbox` 异步投递。SMTC 只与 UI 线程的 `App` 控制器交互，不直接触碰 `IMFMediaEngine` 或音频线程，也不新建播放状态/播放队列。
5. **现有媒体键冲突**：`RegisterHotKey` 对三个媒体键的全局独占会阻止系统把媒体键路由到 SMTC 会话；`WM_APPCOMMAND` 返回 `TRUE` 也会阻止 `DefWindowProc` 把媒体键交给系统。接入 SMTC 后必须停用这两条路径，仅在 SMTC 不可用或用户关闭 SMTC 时回退。
6. **封面**：现有 `CoverDiskCache` 保存的是**原始压缩图片字节**（文件 `<sha256(url)>.art`，无自定义文件头），`Covers` 通过 `SharedPool` 的 3 个 MTA worker 解码。SMTC 可复用同一缓存与同一 URL 变体规则（播放页 800 变体），在 worker 线程用 WIC 缩到 256 并编码 PNG，再在 MTA 线程创建 `InMemoryRandomAccessStream` → `RandomAccessStreamReference`。不新增网络请求，不阻塞 UI 线程与音频线程。
7. **设置**：`Appearance` 使用 `HKCU\Software\NeteaseMusic\Appearance` 注册表 DWORD 持久化；可新增 `SystemMediaControl`（默认 1），在设置页“播放”分组加开关。无需新增设置页面。
8. **线程模型**：SMTC 对象只在 UI 线程（STA）创建/调用/释放；系统事件回调（线程由系统决定）只做“命令入队 + `PostMessageW` 唤醒”，主循环 drain 队列后调用现有 `App` 逻辑；封面流在 MTA worker 创建，UI 线程只做同步的 `DisplayUpdater.Thumbnail()` / `Update()`。
9. **主要风险**：STA 线程不能阻塞等待 WinRT 异步操作；事件回调不能访问 `App`/音频对象；事件 token 与对象生命周期；Seek 过期与切歌乱序；媒体键重复处理；WebP 等封面格式兼容性；Windows 10 早期版本/非桌面会话需要回退。详见第 9 节。
10. **本阶段边界**：未修改业务代码，未编译，未运行任何 SMTC 集成测试；实施与验收在用户回复“开始实施”后进行。

## 2. 调查方法与证据来源

- 源码静态阅读：
  - `src/main.cpp`（3657 行：`App` 控制器、`Covers`、`wWinMain`、消息循环、媒体键）
  - `src/audio.cpp` / `audio.hpp`（546 行 / 52 行：IMFMediaEngine 音频线程）
  - `src/taskbar_media.hpp`（211 行：任务栏缩略图按钮与 `WM_APPCOMMAND` 解码）
  - `src/tray_window.hpp`（184 行：托盘隐藏/退出）
  - `src/tray_panel.cpp` / `tray_panel.hpp`（托盘面板控制动作）
  - `src/cover_disk_cache.hpp`（372 行：封面磁盘缓存）
  - `src/cover_variants.hpp`（封面变体常量）
  - `src/local_music.cpp` / `local_music.hpp`（本地曲目元数据与 Shell 缩略图）
  - `src/music_provider.hpp`（`Track` 领域模型）
  - `src/view.hpp`（`ViewTrack` / `ViewState`）
  - `src/view.cpp`、`src/settings_ui.inc`（设置项与视图动作）
  - `src/appearance.hpp`（注册表持久化）
  - `src/netease_provider.cpp`、`src/netease_json.cpp`（WinRT 使用先例与线程封装）
  - `src/diag.hpp`（日志约束）
  - `CMakeLists.txt`（目标、编译选项、链接库、ctest 列表）
- 构建产物与运行状态：
  - `build/戏音.exe`（2,491,392 字节，2026-12-22 22:34）正在运行（进程名 `戏音.exe`，PID 3224，调查时存在）。
  - 对该 exe 按 UTF-8 与 UTF-16LE 搜索 `SystemMediaTransportControls`、`GlobalSystemMediaTransportControlsSessionManager`、`Windows.Media.Control` 均无命中，证实当前构建未接入 SMTC。
- SDK / 工具链核对：
  - Windows Kits 10 `Include\10.0.26100.0\cppwinrt\winrt\windows.media.h` 存在，包含 `SystemMediaTransportControls`、`DisplayUpdater`、`MusicDisplayProperties`、`SystemMediaTransportControlsTimelineProperties` 等投影。
  - `Include\10.0.26100.0\um\SystemMediaTransportControlsInterop.h` 存在，声明 `ISystemMediaTransportControlsInterop`（IID `ddb0472d-c911-4a1f-86d9-dc3d71a95f5a`）与 `GetForWindow(HWND, REFIID, void**)`。
  - `Include\10.0.26100.0\cppwinrt\winrt\windows.media.control.h` 存在（`GlobalSystemMediaTransportControlsSessionManager`，可用于外部验证会话，非必需）。
  - 编译器：MSVC 14.44.35207（`build/CMakeCache.txt`）；CMake 4.5.2；Ninja；C++20；`/W4 /EHsc /utf-8`。
- 现有文档记录：`docs/round4_analysis.md:40`、`docs/round4_optimization_plan.md:25,333,442`、`docs/round4_results.md:24,76,124`、`docs/性能优化方案.md:160` 均把 SMTC 列为未实现的 P2 项。

## 3. 音频播放架构

### 3.1 IMFMediaEngine 的创建、销毁与音频线程

- **音频线程**：`AudioPlayer::Impl` 构造时创建 `std::thread worker = std::thread(run, box)`（`audio.cpp:455-461`）。
  - `run()` 入口 `CoInitializeEx(nullptr, COINIT_MULTITHREADED)`、`MFStartup(MF_VERSION)`、`CoCreateInstance(CLSID_MFMediaEngineClassFactory, ...)`（`audio.cpp:400-406`）。
  - 线程循环通过 `std::condition_variable` 等待命令，活跃播放时 30ms 节拍（后台 500ms），淡入淡出时 8ms（`audio.cpp:408-448`）。
  - 退出时 `MFShutdown()` + `CoUninitialize()`（`audio.cpp:450-451`）。
- **引擎创建**：`Session::load()`（`audio.cpp:239-259`）
  - `Microsoft::WRL::Make<EngineNotify>(box, generation)` 作为 `IMFMediaEngineNotify` 回调；
  - `MFCreateAttributes` + `MF_MEDIA_ENGINE_CALLBACK`；
  - `factory->CreateInstance(MF_MEDIA_ENGINE_AUDIOONLY, attrs, &engine)`；
  - `engine->SetSource(bstr)`、`engine->Load()`。
- **引擎销毁**：`Session::close()`（`audio.cpp:207-214`）调用 `engine->Shutdown()` 并 `engine.Reset()`；`Session::reset()`（`audio.cpp:226-238`）在 generation 变化时关闭旧引擎并重置状态。
- **每首歌一个 generation / 一个引擎实例**：`AudioPlayer::open()` 通过 `Impl::replace()`（`audio.cpp:471-491`）递增 generation、清空 pending、设置新 source，并调用 `engine->SetSource` + `Load()`（新引擎）；切歌时 `App::start()` 先 `audio->stop()`，再在新曲目拿到播放地址后 `aud().open()`。
- **音频状态回传**：`EngineNotify::EventNotify()`（`audio.cpp:92-126`）只把事件标记写入 `Mailbox` 并 `signal()`，不直接访问 UI；`Mailbox` 由 mutex + condition_variable + `AudioStatus` + `Request` 组成（`audio.cpp:72-90`）。
- **引擎回调线程**：Media Foundation 在独立工作队列调用 `EventNotify`（`audio.cpp:370-371` 注释），不会在 UI 线程回调。

### 3.2 播放 / 暂停 / 恢复接口

- 公共接口（`audio.hpp:22-50`）：
  - `open(urlOrPath, autoplay, gainDb, peak, startPosition) -> generation`
  - `play()` / `pause()` / `stop()` / `seek(seconds)` / `setVolume()` / `setPlaybackFade()` / `setVolumeBalance()` / `setBackground()`
  - `status() -> AudioStatus`（加锁读取快照）；`wakeEvent()`（自动复位 Win32 事件，每次状态更新 `SetEvent`，`audio.cpp:447`）。
- `play()` / `pause()` 只改 `box->pending.play` 并 `signal()`（`audio.cpp:492-496, 510-511`）；worker 在 `Session::apply()` 中调用 `engine->Play()` / `engine->Pause()`（`audio.cpp:376-385`）。
- 暂停默认带 750ms 淡出（`Envelope::finish` / `fade.target(0, 750, ...)`，`audio.cpp:198-205, 357-369`）；`AudioStatus::fadingOut` 表示“已请求暂停但引擎仍在淡出”，此时 `App` 计算 `v.playing=false`（`main.cpp:1619`）。
- `stop()` 等价于 `replace(nullopt, false)`：generation++、状态回到 Idle、旧引擎在 worker 中关闭（`audio.cpp:471-491, 512`）。

### 3.3 上一首 / 下一首 / 切歌

- 动作入口：`App::act()` 中 `k=="next"||k=="prev"` → `step(k=="next"?1:-1)`（`main.cpp:2104`）；`k=="toggle"` → 播放/暂停（`main.cpp:2098-2103`）；`k=="seek"` → `v.position=...` + `audio->seek()`（`main.cpp:2105-2107`）。
- `App::step(int dir, bool ended, bool fromVipSkip)`（`main.cpp:1683-1714`）：
  - VIP 限制跳过路径（`fromVipSkip`）；
  - `nextQueued` 直接切到下一首；
  - 播放结束且 `repeat==2`（单曲循环）重播当前；
  - `dir<0 && v.position>3 && audioGen`：回到当前曲目开头（`audio->seek(0)`），不切歌；
  - 随机/历史/列表顺序计算 `next`；
  - 在线队列末尾且可续播电台时走 `continueRadio()` / `requestRadio(true)`；
  - 越界按 `v.repeat` 处理；
  - 最终调用 `start(next)`。
- `App::start(int idx, bool autoplay, bool restore, bool fromVipSkip)`（`main.cpp:1647-1682`）：
  - `settleListen("ui")` 结算听歌会话；
  - 更新 `history`、`v.queueIndex`、`v.duration`、`v.position`、`v.error`、`v.lyrics`、`v.playing`、`v.buffering`、`v.seekingEnabled`、`playRequested`、`requestedSeek`、`restorePending`、`lyricsFor`、`saveDirty`；
  - `ensureRadioQueue()`；
  - 非 demo：`if(audio) audio->stop(); audioGen=0; ++request;`
  - 本地曲目：直接 `audioGen = aud().open(t.localPath, playRequested, ...)`；
  - 在线曲目：`listenBegin(t)` 后 `fMedia = mediaWorker.post([p,t,gen,wanted]{ return p->playStream(...) ... })`；
  - `acceptMedia()`（`main.cpp:1394-1407`）校验 `x.request==request` 后 `audioGen = aud().open(x.url, playRequested, ...)`。
- **没有独立 PlayerController 类**：`App` 同时是控制器与状态持有者，所有播放/队列逻辑集中在 `App::act/start/step/update`。SMTC 接入必须复用这些入口，不能新建第二套状态。

### 3.4 当前歌曲信息

- `App` 持有 `std::vector<Track> queue` 与 `int v.queueIndex`（`main.cpp:646, view.hpp:80`）。
- `Track` 字段（`music_provider.hpp:16-24`）：`id, title, artist, album, cover, duration(秒), media, songId, gainDb, peak, albumMid, artistMid, localPath`。
- `App::show(const Track&)` → `ViewTrack{id,title,artist,album,cover,duration,liked,albumMid,artistMid,local}`（`main.cpp:1210`）。
- `App::sync()` 在 `viewDirty` 时把 `queue[v.queueIndex]` 投影到 `v.current`（`main.cpp:1211-1214`），并同步所有列表快照。
- 本地曲目：`local_music.cpp:135-150` `readTrack()` 填 `title`（属性或文件名）、`artist`、`album`、`duration`，`cover = "local:" + UTF-8 路径`（`local_music.cpp:139`）；`localPath` 非空表示本地。
- 在线曲目：`netease_provider.cpp` 解析 JSON，`cover` 经 `normalizeUrl()` 把 `http://` 升级为 `https://`（`netease_provider.cpp:89-92`），典型为 `https://p1.music.126.net/<id>.jpg` 或带 `?param=` 的 URL。

### 3.5 播放状态、进度、总时长

- `AudioStatus`（`audio.hpp:8-17`）：`state`（Idle/Opening/Buffering/Playing/Paused/Ended/Error）、`position`、`duration`、`volume`、`seekable`、`fadingOut`、`outputVolume`、`error`、`generation`、`errorCode`。
- `App::update()` 的音频同步块（`main.cpp:1606-1627`）：
  - 仅当 `audioGen && audio` 且 `s.generation == audioGen` 时接受状态；
  - `v.playing = s.state == Playing && !s.fadingOut`；
  - `v.buffering = s.state == Opening || s.state == Buffering`；
  - `v.seekingEnabled = s.seekable`；
  - `if(s.duration > 0) v.duration = s.duration`；
  - `Playing/Paused/Ended` 时 `v.position = s.position`；
  - `Error` → `settleListen("exception")`、`v.error=...`、`audioGen=0`；
  - `Ended` → `settleListen("playend")`、`audioGen=0`、`step(1,true)`（自动下一首）。
- 主循环在 UI 线程调用 `app.update()`（前台每帧 `main.cpp:3445`；后台 hidden 分支 `main.cpp:3372`，由 `MsgWaitForMultipleObjects` 的 `audioWake` / 1s 超时驱动，`main.cpp:3374-3380`）。
- 后台节拍：`AudioPlayer::setBackground(true)` 时音频 worker 播放中 500ms 轮询、缓冲 250ms（`audio.cpp:420-423`），每次迭代都 `SetEvent(wakeEvent)`（`audio.cpp:447`），主循环因此至少每 ~500ms 醒来一次，足以支撑 1 秒级时间轴同步。
- 现有 `v.duration` 来自 `Track.duration`（`start()` 时先赋值，`main.cpp:1653`），音频元数据可用后被真实 `s.duration` 覆盖。

### 3.6 播放队列管理

- `queue` 是唯一播放队列（`std::vector<Track>`），`v.queueIndex` 是当前索引（`view.hpp:80`）。
- 相关状态：`history`（上一首历史）、`v.shuffle`、`v.repeat`（0 关 / 1 列表循环 / 2 单曲循环）、`radioQueue` / `radioStock` / `radioWaiting`（电台自动续播）、`nextQueued`（下一首插队）、`vipSkip`（VIP 跳过）。
- `ensureRadioQueue()`、`continueRadio()`、`requestRadio()`、`appendRadioBatch()` 维护电台队列。
- 队列操作在 `App::act()`：`play` / `enqueue` / `play-next` / `remove` / `clear-queue` / `move-up` / `move-down` 等（`main.cpp:1919-2140`）。
- `Pref`（`main.cpp:573-620`）把队列与位置持久化到 `%LOCALAPPDATA%\NeteaseMusic\player-v1.txt`（最多 500 首），启动时恢复 `restorePending` / `resumePosition`（`main.cpp:815`）。

### 3.7 音频引擎与 UI 的通信机制

- `AudioPlayer` 的 `Mailbox` 是唯一跨线程状态：UI 线程写 `pending` / `quit` / `background` / 音量等；worker 写 `status` 并 `SetEvent(wakeEvent)`（`audio.cpp:72-90, 433-447`）。
- UI 线程从不直接调用引擎；`AudioPlayer` 的公共方法全部加锁写入 `Mailbox`（`audio.cpp:507-545`）。
- 其他后台任务（`Worker` / `SharedPool`，`main.cpp:116-158`）：
  - `SharedPool` 固定 3 个 MTA 线程（`CoInitializeEx(nullptr, COINIT_MULTITHREADED)`，`main.cpp:122`）；
  - `Worker::post()` 提交 `std::packaged_task`，任务完成后 `PostMessageW(hwnd, WorkerWakeMessage=WM_APP+0x57)` 唤醒主循环；
  - `App` 用 `receive(future, ...)` 在 `update()` 中轮询结果。
- 结论：SMTC 的元数据/状态更新应放在 `App::update()` 的 UI 线程末尾；系统命令必须经消息队列回到 `App::act()`，不能从 WinRT 回调线程直接操作 `AudioPlayer`。

### 3.8 后台与图形释放（对 SMTC 的影响）

- `App::setBackgroundMode(true)` 在窗口隐藏/最小化/被全屏程序遮挡时调用（`main.cpp:3360-3381`）；`audio->setBackground(on && !v.desktopLyrics)`（`main.cpp:846-851`）。
- 后台 2 秒后 `suspendGraphics()` 释放 D3D11 Device、ImGui DX11 后端、封面 GPU 纹理（`main.cpp:3271-3283, 3366`）；`covers.releaseGpu()` 清空纹理与 pending（`main.cpp:336-344`）。
- `Covers::tick(hidden)` 在 `hidden=true` 时**不调用 `admit()`**（`main.cpp:459`），因此后台切歌不会主动加载新封面（除非封面已缓存并在后续前台恢复时加载）。
- 但 `App::update(true)` 仍会执行 `covers.tick(true)`、音频状态同步、`sync()`、`maybeRequestLyrics()`（`main.cpp:1408-1646`），主窗口消息循环仍运行，`PostMessage` 到隐藏窗口仍有效。
- 结论：SMTC 封面准备不能依赖 `Covers` 的 GPU 加载路径；需要独立的、复用 `CoverDiskCache` 的轻量 worker 任务，不依赖 D3D 或窗口可见性。

## 4. Windows 应用架构

### 4.1 传统 Win32 桌面程序

- `CMakeLists.txt:19`：`add_executable(NeteaseMusic WIN32 src/main.cpp ...)`，入口 `wWinMain`（`main.cpp:3029`），无 UWP/打包项目文件，无 `Package.appxmanifest`。
- 窗口：`RegisterClassExW(L"NeteaseMusicMain")`、`CreateWindowExW(... L"戏音" ...)`（`main.cpp:3128-3138`）；窗口过程 `wnd()`（`main.cpp:2597-2653`）。
- 消息循环：`PeekMessageW` + `TranslateMessage` + `DispatchMessageW`（`main.cpp:3313-3319`）；空闲/后台使用 `MsgWaitForMultipleObjects`（`main.cpp:3380, 3640`）。
- 托盘：`TrayWindow` 在 `WM_CLOSE` 且 `closeToTray` 开启时 `hideToTray()`（`tray_window.hpp:83-92, 157`），`ShowWindow(hwnd, SW_HIDE)`，窗口对象仍存在；退出走 `DestroyWindow(hwnd)`（`tray_window.hpp:144-149`）→ `WM_DESTROY` → `PostQuitMessage(0)`（`main.cpp:2645-2649`）。
- 结论：非打包 Win32 桌面程序，满足 `ISystemMediaTransportControlsInterop::GetForWindow(HWND, ...)` 的桌面互操作前提。

### 4.2 Windows SDK / 编译器 / 最低版本

| 项目 | 现状 | 证据 |
|---|---|---|
| 构建系统 | CMake 4.5.2 + Ninja，C++20 | `build/CMakeCache.txt`、`CMakeLists.txt` |
| 编译器 | MSVC 14.44.35207（x64） | `build/CMakeCache.txt:40` |
| Windows SDK | 10.0.26100.0 | `C:\Program Files (x86)\Windows Kits\10\Include\10.0.26100.0`（含 `cppwinrt`、`um`、`winrt`） |
| 编译选项 | `/W4 /EHsc /utf-8`，`NOMINMAX UNICODE _UNICODE WIN32_LEAN_AND_MEAN` | `CMakeLists.txt:53-58`、`build/build.ninja` |
| 链接库 | 已含 `ole32`、`windowsapp`、`runtimeobject`、`windowscodecs`、`propsys`、`shell32`、`winhttp` 等 | `CMakeLists.txt:63-65` |
| 最低系统 | README：Windows 10 / 11 (x64) | `README.md:34` |
| `_WIN32_WINNT` / `WINVER` | 源码与 CMake 未显式定义，使用 SDK 默认（Win10） | 全仓 grep 无定义 |

- SMTC 桌面互操作头文件 `um/SystemMediaTransportControlsInterop.h` 的门槛是 `NTDDI_VERSION >= NTDDI_WINTHRESHOLD`（Windows 10 系列），运行时 `GetForWindow` 需要 Windows 10（1607+）桌面会话；项目 README 已要求 Windows 10/11，且代码已使用 `SetProcessDpiAwarenessContext(PER_MONITOR_AWARE_V2)`（Win10 1703+）与 `DwmSetWindowAttribute(..., 20, ...)`（Win10 20H1 暗色标题栏）等较新 API。**不需要提高最低系统版本，也不需要修改 CMake 的 SDK 配置。**

### 4.3 C++/WinRT 与 WinRT 使用现状

- 项目已经使用 C++/WinRT（来自 Windows SDK 的 `Include\10.0.26100.0\cppwinrt\winrt\`）：
  - `src/netease_json.hpp:4`：`#include <winrt/Windows.Data.Json.h>`；
  - `src/netease_json.cpp:3`：`#include <winrt/Windows.Foundation.Collections.h>`，使用 `winrt::Windows::Data::Json::JsonObject` / `JsonArray` / `JsonValue`；
  - `src/netease_provider.cpp:33`、`src/scrobble_v1.cpp:6` 同样使用 `Windows.Data.Json`。
- 链接：`CMakeLists.txt:63-64` 已链接 `windowsapp` 与 `runtimeobject`（WinRT 激活/字符串基础设施）；现有 `--self-test`、`netease_provider` 等目标均能编译，说明 SDK 自带 C++/WinRT 头文件可用。
- **不需要新增 NuGet 包 / `cppwinrt.exe` 生成步骤**：SMTC 相关头文件 `winrt/Windows.Media.h`、`winrt/Windows.Storage.Streams.h`、`winrt/Windows.Graphics.Imaging.h`（若使用）已在 SDK `cppwinrt/winrt/` 下。
- 注意：SDK 的 C++/WinRT 投影中**没有** `SystemMediaTransportControls::GetForWindow` 静态方法（`grep GetForWindow` 在 `windows.media.h` 无命中），需要通过 `ISystemMediaTransportControlsInterop`（`um/SystemMediaTransportControlsInterop.h`）或 `RoGetActivationFactory` + `QueryInterface` 获取；返回对象可直接作为 C++/WinRT `winrt::Windows::Media::SystemMediaTransportControls` 使用（用 `winrt::capture` / `winrt::attach_abi` 或 `reinterpret_cast` + `winrt::take_ownership_from_abi`）。

### 4.4 COM 初始化与 Apartment

- **UI 主线程**：`wWinMain` 第一行 `CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)`（`main.cpp:3030`），并在返回前通过 `Uninit` 析构执行 `taskbarMedia.shutdown(); CoUninitialize();`（`main.cpp:3030`）。UI 线程是 **STA**。
- **音频线程**：`CoInitializeEx(nullptr, COINIT_MULTITHREADED)`（`audio.cpp:401`）。
- **共享 worker 池**：`SharedPool` 的 3 个线程各自 `CoInitializeEx(nullptr, COINIT_MULTITHREADED)`（`main.cpp:122`）。
- **Provider 线程**：`Apartment` 结构线程局部调用 `CoInitializeEx(nullptr, COINIT_MULTITHREADED)`，容忍 `RPC_E_CHANGED_MODE`（`netease_provider.cpp:48-59`）。
- **结论**：
  - 不需要调整现有 COM 初始化；
  - 主线程已经是 STA，C++/WinRT 对象可以直接使用；**不要**在 STA 线程调用 `winrt::init_apartment()` 默认的 MTA 初始化（会返回 `RPC_E_CHANGED_MODE`）；C++/WinRT 在已 `CoInitializeEx` 的线程上可直接调用 WinRT API（项目现有 `Windows.Data.Json` 在 MTA worker 上就是这样使用的）；
  - 在 MTA worker 线程调用 WinRT 异步 API 并 `.get()` 是安全的（不会 STA 死锁）；在 UI STA 线程阻塞等待 WinRT 异步操作不安全，应避免。

### 4.5 桌面应用 SMTC 互操作能力

- `um/SystemMediaTransportControlsInterop.h`（SDK 10.0.26100.0）：
  ```cpp
  MIDL_INTERFACE("ddb0472d-c911-4a1f-86d9-dc3d71a95f5a")
  ISystemMediaTransportControlsInterop : public IInspectable {
      virtual HRESULT STDMETHODCALLTYPE GetForWindow(HWND appWindow, REFIID riid, void** mediaTransportControl) = 0;
  };
  ```
- 运行时类名：`Windows.Media.SystemMediaTransportControls`。先用 `RoGetActivationFactory(HStringReference(RuntimeClass_Windows_Media_SystemMediaTransportControls).Get(), IID_PPV_ARGS(&interop))` 取得 `ISystemMediaTransportControlsInterop`，再调用 `interop->GetForWindow(hwnd, winrt::guid_of<winrt::Windows::Media::SystemMediaTransportControls>(), winrt::put_abi(smtc))`（C++/WinRT 对象用 `winrt::put_abi`，不是 `IID_PPV_ARGS(&smtc)`）。
- C++/WinRT 投影（`windows.media.h`）提供的成员（已核对头文件）：
  - `IsEnabled(bool)`、`PlaybackStatus(MediaPlaybackStatus)`；
  - `DisplayUpdater()` → `SystemMediaTransportControlsDisplayUpdater`：`AppMediaId(hstring)`、`Type(MediaPlaybackType)`、`MusicProperties()`、`Thumbnail(RandomAccessStreamReference)`、`ClearAll()`、`Update()`；
  - `MusicDisplayProperties`：`Title`、`Artist`、`AlbumArtist`（`IMusicDisplayProperties`）与 `AlbumTitle`、`Genres`、`TrackNumber`（`IMusicDisplayProperties2` 投影到同一类）；
  - `IsPlayEnabled/IsPauseEnabled/IsStopEnabled/IsNextEnabled/IsPreviousEnabled/IsFastForwardEnabled/IsRewindEnabled/...`；
  - 事件：`ButtonPressed(TypedEventHandler<SystemMediaTransportControls, SystemMediaTransportControlsButtonPressedEventArgs>)`；
  - `ISystemMediaTransportControls2`：`UpdateTimelineProperties(SystemMediaTransportControlsTimelineProperties)`、`PlaybackPositionChangeRequested`、`PlaybackRateChangeRequested`、`AutoRepeatMode`、`ShuffleEnabled`、`PlaybackRate`；
  - `SystemMediaTransportControlsTimelineProperties`：`StartTime/EndTime/MinSeekTime/MaxSeekTime/Position`（均为 `Windows.Foundation.TimeSpan`，100ns 单位；C++/WinRT 映射为 `std::chrono::duration<int64_t, ratio<1,10000000>>`）；
  - `MediaPlaybackStatus`：`Closed=0, Changing=1, Stopped=2, Playing=3, Paused=4`；
  - `SystemMediaTransportControlsButton`：`Play=0, Pause=1, Stop=2, Record=3, FastForward=4, Rewind=5, Next=6, Previous=7, ChannelUp=8, ChannelDown=9`；
  - `MediaPlaybackType`：`Unknown=0, Music=1, Video=2, Image=3`。
- **不打包应用也可用**：`GetForWindow` 是专门为桌面应用（Win32 HWND）提供的 SMTC 入口，不需要包标识、不需要 `Package.appxmanifest`、不需要 `MediaPlayer`。

### 4.6 窗口与消息循环（SMTC 生命周期挂钩点）

- 窗口创建：`CreateWindowExW`（`main.cpp:3138`）；随后 `App app(base, sample); app.mainWindow = hwnd;`（`main.cpp:3151`）。
- `sample`（`--demo` / `--capture` / 交互测试）路径不启用托盘/任务栏媒体（`main.cpp:3141, 3145`）；SMTC 同样应只在 `!sample` 时初始化，避免测试/截图/离线演示产生系统媒体会话。
- 退出：`WM_DESTROY` → `unregisterMediaHotkeys(h)` → `PostQuitMessage(0)`（`main.cpp:2645-2649`）；主循环退出后 `App` 在 `try` 块末尾析构（`~App()`，`main.cpp:1307-1318`），随后 `DestroyWindow`（`main.cpp:3655`），最后 `Uninit` 析构执行 `CoUninitialize()`。
- 后台：隐藏/最小化时窗口仍存在，消息循环仍运行（`MsgWaitForMultipleObjects`，`main.cpp:3374-3380`）；`PostMessageW(hwnd, ...)` 对隐藏窗口有效。

## 5. 现有快捷键与媒体控制入口

| 入口 | 实现位置 | 触发条件 | 与 SMTC 的关系 |
|---|---|---|---|
| 全局媒体键热键 | `main.cpp:2589-2594` `registerMediaHotkeys`（`RegisterHotKey(hwnd, id, MOD_NOREPEAT, VK_MEDIA_PLAY_PAUSE / NEXT_TRACK / PREV_TRACK)`） | 仅 `!sample` 时调用（`main.cpp:3141`）；`WM_HOTKEY` 在 `main.cpp:2600-2605` 入队 `taskbarMedia` | **冲突**：注册成功后媒体键被本进程独占，系统不会再把媒体键路由给 SMTC 会话；接入 SMTC 后必须不注册（或仅在 SMTC 不可用/关闭时注册） |
| `WM_APPCOMMAND` | `taskbar_media.hpp:45-50` 解码 `APPCOMMAND_MEDIA_*`；`main.cpp:2599` 处理并返回 `TRUE`；`taskbar_media.hpp:78-81` 仅接受本窗口/子窗口来源 | 应用有焦点、键盘/驱动以 APPCOMMAND 形式发送媒体键 | **冲突**：返回 `TRUE` 阻止 `DefWindowProc` 把 APPCOMMAND 交给系统 shell/SMTC；SMTC 可用时应不处理（返回 `false` 走 `DefWindowProc`），仅在回退模式处理 |
| 任务栏缩略图工具栏按钮 | `taskbar_media.hpp:193-200` `ThumbBarAddButtons` / `ThumbBarUpdateButtons`；`WM_COMMAND` + `THBN_CLICKED` 解码（`taskbar_media.hpp:38-44`）；`main.cpp:3290-3296` 更新状态，`main.cpp:3321-3323` 取动作 | 鼠标悬停任务栏图标时的预览小窗 | 显式 UI 入口，不是系统媒体键；保留。与 SMTC 不重复 |
| 托盘面板播放控制 | `main.cpp:3324-3343`：`TrayPanelAction::TogglePlay/Prev/Next` → `app.act({"toggle"/"prev"/"next"})` | 用户点击托盘面板 | 显式 UI 入口；保留 |
| 托盘右键菜单 | `tray_window.hpp:93-123`：打开/收起/退出 | 用户右键托盘图标 | 无播放控制；不涉及 SMTC |
| 视图内空格键 | `view.cpp:3442`：`ImGuiKey_Space` → `emit("toggle")` | 应用窗口内键盘输入 | 显式 UI 入口；保留 |
| 视图内按钮/歌词点击 | `view.cpp:1730, 3231, 2079, 2937` 等 | 鼠标点击 | 显式 UI 入口；保留 |

补充：
- `activityMessage()`（`main.cpp:2983-2999`）不包含 `WM_HOTKEY`，但 `taskbarMedia.take()` 每轮主循环都会执行（`main.cpp:3321-3323`），因此热键/任务栏按钮动作不依赖渲染唤醒。
- `taskbar_media.hpp:11-12` 的注释仍写“No WM_HOTKEY, global hooks, or media session registration”，与 Round 4 已加入 `WM_HOTKEY` 的现状不完全一致（`taskbar_media.hpp:95-100` 有 `enqueue()`）；本次接入可顺手修正注释。
- **结论**：SMTC 接入后，系统媒体键统一走 SMTC；`RegisterHotKey` 与 `WM_APPCOMMAND` 仅在 SMTC 初始化失败或用户关闭 SMTC 时启用，避免同一次媒体键被处理两次。

## 6. 封面资源

### 6.1 `Covers` 内存/GPU 缓存

- `Covers`（`main.cpp:302-502`）是 D3D11 纹理 LRU 缓存：
  - 尺寸：`thumbSide=192`、`largeSide=480`、`playbackSide=800`（`main.cpp:303`、`cover_variants.hpp:7`）；
  - key：普通 URL，或 `playback-art:<URL>`（播放页专用 800 变体，`main.cpp:304`）；
  - 3 个 `Worker`（`SharedPool` 线程），`admit()` 对同一 URL 的 thumb/large 去重，只发起一次网络/解码任务（`main.cpp:400-432`）；
  - `tick(hidden)` 在 UI 线程收割 future 并上传 D3D 纹理；`hidden=true` 时不 `admit()`（`main.cpp:433-460`）；
  - `releaseGpu()` 在后台 2 秒后释放全部纹理并清空 pending（`main.cpp:336-344`，`main.cpp:3366`）。
- 加载器（`main.cpp:782-807`）：
  - 普通 key：`coverDisk->get(url, fetch)` → `decode(bytes, cap)`；
  - `playback-art:` 前缀：先取原 URL；若包含 `.music.126.net/` 则追加 `?param=WxH`（800 变体），失败再回退原 URL；
  - `local:<path>`：`localmusic::thumbnail(wide(path), side)`；
  - `demo:`：`demoCover()` 生成测试图。

### 6.2 `CoverDiskCache` 磁盘缓存

- 位置：默认 `%LOCALAPPDATA%\NeteaseMusic\cover-cache-v1`（`cover_disk_cache.hpp:246-263`），或用户配置目录下的 `NeteaseMusic-cover-cache`（`cover_disk_cache.hpp:246-263`）。
- 文件：`<sha256(normalized URL)>.art`（`cover_disk_cache.hpp:195-215` digest、`263` path、`275-305` scan），**内容是原始压缩图片字节**（`read()` 直接 `ReadFile` 后 `image()` 校验 JPEG/PNG/GIF/BMP/WebP 魔数，`cover_disk_cache.hpp:181-194, 325-348`），无自定义头、无加密。
- 大小上限：单响应 4 MiB（`maxResponse=4u<<20`），总容量由设置项 `cacheLimit` 控制（64/128/256/512 MiB，默认 128 MiB，`cover_disk_cache.hpp:28-34`）；7 天新鲜期、30 天过期、30 秒失败冷却（`cover_disk_cache.hpp:28-34, 100-122`）。
- 并发：`get(url, fetch)` 对同一 URL 有 `active_` in-flight 合并（`cover_disk_cache.hpp:82-126`）：并发调用者等待同一个 `Flight`，`fetch` 只执行一次；`gate_`/`disk_` 互斥锁保护。**这是 SMTC 与现有 `Covers` 共享缓存、不重复下载的关键。**
- 网络：`fetch` 由 `App` 的 `coverRaw()` 提供（`main.cpp:189-215`）：WinHTTP HTTPS、仅允许 host 以 `.music.126.net` / `.126.net` 结尾、6 秒超时、4 MiB 上限、禁止重定向/Cookie/认证。

### 6.3 图片解码与本地封面

- `decode()`（`main.cpp:161-183`）：WIC `CLSID_WICImagingFactory` → `IWICBitmapDecoder`（`WICDecodeMetadataCacheOnDemand`）→ `IWICBitmapScaler`（`WICBitmapInterpolationModeFant`）→ `IWICFormatConverter` 转 `GUID_WICPixelFormat32bppRGBA` → `Bitmap{w,h,rgba}`；限制最大 4000×4000、3200 万像素、输入 4 MiB（`decode` 默认 cap=4MiB）。
- 本地曲目封面：`localmusic::thumbnail(path, side)`（`local_music.cpp:191-205`）用 `SHCreateItemFromParsingName` + `IShellItemImageFactory::GetImage`（`SIIGBF_THUMBNAILONLY | SIIGBF_BIGGERSIZEOK`，失败回退无 THUMBNAILONLY），`fromBitmap()` 转 RGBA `Image`。现有 `Covers` 的 worker 已在 MTA 线程调用它（`main.cpp:793-795`），说明 MTA 下可用。
- `ViewState::playbackTexture` / `texture` 只是把纹理 key 交给视图；`v.current.cover` 在 `sync()` 更新。播放页封面通过 `s.playbackTexture(s.current.cover, photo.w*scale)`（`view.cpp:2468-2470`）请求 800 变体。

### 6.4 SMTC 缩略图资源可行性

- SMTC 需要 `Windows.Storage.Streams.RandomAccessStreamReference`（`DisplayUpdater.Thumbnail()` 的类型）；不能直接使用 D3D11 纹理或 `Bitmap`。
- 可行路径（推荐）：
  1. 在现有 `SharedPool` 的 MTA worker 中，按与播放页相同的 URL 规则取封面字节：`coverDisk->get(url, fetch)`（命中磁盘缓存/合并 in-flight；不额外下载）；本地曲目走 `localmusic::thumbnail(path, 256)`；
  2. 用 WIC 把图片缩到 256×256 以内并统一编码为 PNG（`CLSID_WICPngEncoder`；`windowscodecs` 已链接）；
  3. 在 MTA worker 中创建 `winrt::Windows::Storage::Streams::InMemoryRandomAccessStream`，写入 PNG 字节（`WriteAsync(...).get()` 在 MTA 安全），调用 `RandomAccessStreamReference::CreateFromStream(stream)`；
  4. 把 `RandomAccessStreamReference`（agile 对象）通过 `shared_ptr`/future 交给 UI 线程；UI 线程只在 serial 匹配时 `DisplayUpdater.Thumbnail(ref)` + `Update()`。
- **不能**在 UI STA 线程阻塞等待 `WriteAsync`/`StoreAsync`（C++/WinRT 的 `.get()` 在 STA 上可能抛 `illegal method call` 或死锁）；**不能**依赖 `Covers` 的后台加载（后台不 admit、GPU 会被释放）。
- 后台封面加载不应新增常驻线程：复用现有 `Worker` + `SharedPool`（3 线程已存在）；任务完成后 `Worker` 自动 `PostMessage` 唤醒主循环。
- 切歌时：立即 `DisplayUpdater.ClearAll()` + 设置新歌标题/歌手/专辑（不带缩略图）+ `Update()`，确保旧封面立即消失；新封面任务带 `serial`，回到 UI 线程时若 `serial != 当前 serial` 丢弃；封面失败/超时保持无封面，不影响播放。
- 本地封面在 worker 线程调用 `localmusic::thumbnail` 是既有做法（`main.cpp:793-795`），风险低；如个别 Shell 扩展要求 STA，失败时返回空，不阻塞播放。

## 7. 设置与持久化

- `Appearance`（`src/appearance.hpp:8-18`）：
  - 注册表键：`HKCU\Software\NeteaseMusic\Appearance`（`appearance.hpp:9`）；
  - 字段均为 `DWORD`（部分为字符串路径），`read()` 用 `RegGetValueW`，缺失时保留字段初值；`save()` 用 `RegSetValueExW`（`appearance.hpp:19-88`）。
  - 现有示例：`PlaybackFade`（默认 1）、`CloseToTray`（默认 0）、`ListenChannel`（默认 0）等。
- 新增 `SystemMediaControl`（默认 1）：
  - `DWORD systemMediaControl=1;`
  - `read()` 中 `bounded(L"SystemMediaControl", systemMediaControl); systemMediaControl=std::min(systemMediaControl,1ul);`（键不存在时保持 1）；
  - `save()` 中 `set(L"SystemMediaControl", systemMediaControl);`。
- 设置页（`src/settings_ui.inc`）：
  - “播放”分组（`settings_ui.inc:289` `if(u.settingsTab==0){ group("播放",Icon::Playback);`）；
  - 开关模式：`toggle("settings-fade", ..., s.playbackFade);`（`settings_ui.inc:276-284` 定义 toggle，`emit(id)` 产生同名 `ViewAction`）；
  - 新增 `ViewState::systemMediaControl`（`view.hpp` bool 区）与 `toggle("settings-system-media", "系统媒体控制", "在 Windows 媒体面板、锁屏和键盘媒体键中控制播放", s.systemMediaControl);`；
  - `App::act()` 新增 `k=="settings-system-media"` 分支：切换 `v.systemMediaControl`、写 `appearance.systemMediaControl`、`markAppearance()`、调用 SMTC 启用/禁用与热键回退切换；
  - 注意：新增设置行会改变设置页纵向布局，现有 `--settings-interaction-test` 使用固定坐标（`main.cpp:3503`）可能受影响，实施时需同步检查/调整测试坐标并运行该 ctest。
- 无设置页重构需求，不新增页面/弹窗。

## 8. 现有文档记录

- `docs/round4_analysis.md:40`：明确记录“全仓库没有 SMTC/系统媒体会话；媒体键只在自身窗口收到 `WM_APPCOMMAND` 且消息源属于本窗口时生效”。
- `docs/round4_optimization_plan.md:25, 333, 442`：R4-12 可选 SMTC，指出 WinRT 依赖/兼容风险，并已链接 `windowsapp.lib`。
- `docs/round4_results.md:24, 76, 124`：SMTC 未实现（P2 可选项）。
- `docs/性能优化方案.md:160`：SMTC 列为 P2，当前只有 `RegisterHotKey` 媒体键 + 任务栏/托盘。
- 本次实现即落地该 P2 项；现有文档无需回改（实施完成后可更新 README 与新增结果文档）。

## 9. 兼容性与线程安全风险清单

| 编号 | 风险 | 影响 | 缓解方案 |
|---|---|---|---|
| R1 | UI 线程（STA）阻塞等待 WinRT 异步操作（`WriteAsync`/`StoreAsync`/`BitmapEncoder`） | 死锁或 `illegal method call` | 所有 WinRT 异步/流创建在 MTA worker 完成；UI 线程只做同步的 `DisplayUpdater.Thumbnail/Update`、`PlaybackStatus`、`UpdateTimelineProperties` |
| R2 | SMTC 事件回调线程不确定（系统线程池） | 回调直接访问 `App`/`AudioPlayer` 会数据竞争/崩溃 | 回调只做 `std::mutex` 队列入队 + `PostMessageW(hwnd, WM_APP+0x58, 0, 0)`；所有命令在主循环 UI 线程 drain 后调用 `App::act`/新方法 |
| R3 | 事件 token / 对象生命周期 | 退出后回调访问已释放对象 | `shutdown()` 在 UI 线程：注销 `ButtonPressed`/`PlaybackPositionChangeRequested` token → `IsEnabled(false)` → `DisplayUpdater.ClearAll()+Update()` → 释放 `smtc_`/缩略图；在 `App::~App()` 开头调用，早于 `audio` 析构与 `CoUninitialize` |
| R4 | 切歌/快速连续切歌导致旧封面或旧 Seek 影响新歌 | 显示旧封面、跳错位置 | 每次切歌递增 `smtcSerial`；封面任务与 Seek 事件都带 serial，UI 线程校验不匹配即丢弃；切歌先清除缩略图；只保留最新封面任务结果 |
| R5 | 媒体键重复处理（`RegisterHotKey` / `WM_APPCOMMAND` + SMTC） | 一次按键暂停又播放/切两次歌 | SMTC 可用时：不注册 `RegisterHotKey`；`taskbar_media` 的 `WM_APPCOMMAND` 分支条件关闭（返回 false 走 `DefWindowProc`）；仅在 SMTC 初始化失败或用户关闭开关时回退注册/启用 |
| R6 | `RegisterHotKey` 独占媒体键阻止系统路由 | 系统媒体键不触发 SMTC | 接入后默认不注册；开关关闭或初始化失败才注册 |
| R7 | 后台/托盘时封面不加载（`Covers` 不 admit、GPU 释放） | 托盘切歌后无封面 | SMTC 封面走独立的 `Worker` 任务，只用 `CoverDiskCache` + WIC，不依赖 D3D/窗口可见性；不新增线程（复用 `SharedPool`） |
| R8 | 重复下载封面 | 额外网络请求 | 使用与播放页相同的 800 变体 URL + `CoverDiskCache::get` in-flight 合并；同一 URL 已有缓存则零请求；SMTC 与播放页共享缓存条目 |
| R9 | 封面格式（WebP 等）WIC 解码失败 | 无封面 | 失败时清除缩略图，不影响播放；不重试网络（沿用缓存失败冷却） |
| R10 | 未知时长/不可 seek 流（直播、在线流 `seekable=false`） | 系统进度条显示错误/Seek 无效 | 已核对 SDK 头文件：`SystemMediaTransportControls` **没有** `IsSeekEnabled` 属性（只有 XAML `MediaTransportControls` 有）；通过时间轴 `MinSeekTime/MaxSeekTime` 约束可拖动范围：不可 seek 时 `MinSeekTime=MaxSeekTime=Position`（或全 0），未知时长时 `EndTime/MaxSeekTime=0`；Seek 事件在主线程再次检查 `v.seekingEnabled` |
| R11 | 非打包应用在旧版 Windows 10 上 `RoGetActivationFactory`/`GetForWindow` 失败 | SMTC 不可用 | `initialize()` 捕获异常/检查 HRESULT 返回 false；自动回退现有热键 + `WM_APPCOMMAND`；不提高最低系统版本、不改变 CMake |
| R12 | 状态显示与实际不一致（缓冲/淡出/失败/结束） | 系统显示 Playing 但实际无声/缓冲 | 定义明确映射（见实施计划第 10 节）；`fadingOut` → Paused；`Opening/Buffering` → Changing；`Error/Ended/Idle` → Stopped；只在变化时更新 |
| R13 | 时间轴每帧更新造成 WinRT 调用/CPU 开销 | 违背低资源设计 | 约 1 秒节流；切歌/播放/暂停/Seek/状态变化时立即更新；后台依赖现有音频 wake/1s wait，不新增 timer/线程 |
| R14 | 设置页新增行影响现有固定坐标 UI 测试 | `music_settings_ui` 可能失败 | 实施时运行该 ctest，必要时调整 `main.cpp:3503` 的点击坐标；新开关放在“播放”组末尾 |
| R15 | `App` 析构与 worker 任务竞争 | 退出崩溃 | SMTC 封面任务只捕获值拷贝与 `shared_ptr`（`coverDisk`/`coverHttp`/`coverStop`），不捕获 `App*`；`~App()` 先 `shutdownSystemMedia()`，再 `coverStop=true` |
| R16 | `WM_ENDSESSION`（关机/注销） | 未走正常析构 | 进程退出后系统自动清理媒体会话；正常退出路径显式 `shutdown()`；不为此改动现有 `WM_ENDSESSION` 行为 |
| R17 | 注释/文档与现状不符（`taskbar_media.hpp:11` 写“No WM_HOTKEY”） | 维护误导 | 实施时更新该注释，不影响逻辑 |

## 10. 可行性结论

1. **可以直接接入 SMTC**：传统 Win32 桌面程序 + 主线程 STA + 已有 C++/WinRT 头文件与 `windowsapp.lib` 链接 + SDK 10.0.26100.0 的 `SystemMediaTransportControlsInterop.h`，无需打包、无需迁移音频引擎、无需新增第三方依赖。
2. **推荐 API**：`ISystemMediaTransportControlsInterop::GetForWindow(hwnd)` 获取 `Windows.Media.SystemMediaTransportControls`；使用 `PlaybackStatus`、`DisplayUpdater`、`MusicDisplayProperties`、`Thumbnail(RandomAccessStreamReference)`、`UpdateTimelineProperties`、`ButtonPressed`、`PlaybackPositionChangeRequested`。
3. **最小改动面**：新增 `smtc.hpp/.cpp`，在 `App` 中接线；修改 `main.cpp`、`view.hpp`、`settings_ui.inc`、`appearance.hpp`、`taskbar_media.hpp`、`CMakeLists.txt`；新增离线测试。`audio.cpp`、`netease_provider.*`、`view.cpp` 核心渲染逻辑不需要改。
4. **需要用户确认的事项**见 `docs/smtc_implementation_plan.md` 第 18 节；本阶段不修改业务代码。

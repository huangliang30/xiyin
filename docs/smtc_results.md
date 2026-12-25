# 戏音 SMTC 接入实施结果与验收记录

> 实施日期：2026-12-25
> 对应计划：`docs/smtc_implementation_plan.md`、`docs/smtc_analysis.md`
> 结论：Windows SMTC 已接入并通过系统媒体会话管理器实测；40 项 ctest 中 39 项通过，唯一失败为既有环境限制 `music_cover_resize_queue`（非本次引入）。

## 1. 修改文件清单

### 新增

| 文件 | 说明 |
|---|---|
| `src/smtc.hpp` | `SmtcManager`、`SmtcCommand`、`SmtcMetadata`、`SmtcPlayback`、`SmtcCapabilities`、`SmtcThumbnail` 前置声明、WIC/纯逻辑函数声明；不暴露 WinRT 头文件 |
| `src/smtc.cpp` | `SmtcManager::Impl`（SMTC 对象、事件 token、命令队列、`PostMessage` 唤醒）；`initialize/shutdown/setEnabled/setMetadata/clearMetadata/setThumbnail/setPlayback/setCapabilities/setTimeline/takeCommand/serial`；`makeSmtcThumbnailFromPng`；`encodePngRgba`/`decodeImageRgba`；纯逻辑函数 |
| `tests/smtc_logic_test.cpp` | 离线单测：状态映射、Seek serial、时间轴节流、空值归一化、封面 URL 变体、WIC PNG 编解码回环、MTA 下 WinRT 流创建 |
| `docs/smtc_results.md` | 本文件 |

### 修改

| 文件 | 说明 |
|---|---|
| `src/main.cpp` | `App` 接入 SMTC：成员、`initSystemMedia/shutdownSystemMedia/systemMediaActive/mediaCapabilities/requestPlayState/requestStop/handleSmtcCommand/drainSmtcCommands/prepareSmtcArtwork/syncSmtc`；`act` 新增 `settings-system-media`、`stop`、seek 置 dirty；`update()` 末尾 `syncSmtc()`；`~App()` 开头 `shutdownSystemMedia()`；`wWinMain` 初始化/设置回调/热键回退；主循环 `drainSmtcCommands()`；`updateTaskbar` 复用 `mediaCapabilities()`；`--backdrop-settings-interaction-test` 坐标适配与细分失败码 |
| `src/taskbar_media.hpp` | 新增 `appCommandEnabled(bool)`；SMTC 活跃时 `WM_APPCOMMAND` 返回 false 交给 `DefWindowProc`；更新注释；`decode/offlineTest` 不变 |
| `src/appearance.hpp` | 新增 `DWORD systemMediaControl=1`，注册表 `SystemMediaControl` 读取/保存（HKCU\Software\NeteaseMusic\Appearance） |
| `src/view.hpp` | `ViewState` 新增 `bool systemMediaControl=true` |
| `src/settings_ui.inc` | “播放”分组新增“系统媒体控制”开关（`settings-system-media`） |
| `CMakeLists.txt` | `NeteaseMusic` 加入 `src/smtc.cpp`；新增 `music_smtc_logic_test` 目标与 `music_smtc_logic` ctest |
| `README.md` | 功能特性补充 SMTC |

### 未改动

`audio.cpp/.hpp`、`netease_provider.*`、`netease_http.*`、`netease_json.*`、`view.cpp` 核心渲染/布局、`tray_window.hpp`、`tray_panel.cpp`、`CaesarUI/` 均未改动。

### 工作区辅助脚本（非业务代码，位于 `.tooling/`）

| 文件 | 用途 |
|---|---|
| `.tooling/build_target.ps1` | 调用 vcvars64 + cmake --build 构建指定目标（本次构建用） |
| `.tooling/smtc_probe.ps1` | 通过 `GlobalSystemMediaTransportControlsSessionManager` 查询系统会话/状态/元数据/缩略图/时间轴 |
| `.tooling/smtc_control.ps1` | 通过系统会话 API 触发 toggle/play/pause/stop/skipnext/skipprev/seek（模拟系统媒体控制按钮） |
| `.tooling/send_media_key.ps1` | `keybd_event` 发送 VK_MEDIA_PLAY_PAUSE/NEXT/PREV（模拟键盘媒体键） |
| `.tooling/win_ctl.ps1` | 对戏音窗口执行最小化/隐藏到托盘/退出消息 |

## 2. SMTC 接入架构

```text
系统媒体面板/锁屏/键盘/耳机
        │ ButtonPressed / PlaybackPositionChangeRequested
        v
SmtcManager（smtc.cpp，pimpl 隐藏 WinRT）
        │ 事件回调（系统线程）：只入队 + PostMessageW(WM_APP+0x58)
        v
主循环 PeekMessage → App::drainSmtcCommands()（UI 线程）
        │ handleSmtcCommand：Play/Pause/Stop/Prev/Next/Seek
        v
App::requestPlayState / requestStop / act("prev"/"next"/"seek")
        │ 复用现有逻辑
        v
AudioPlayer（MTA 线程）→ IMFMediaEngine（未改动）

状态回写：
App::update() → sync() → syncSmtc()
   ├─ 曲目变化：++smtcSerial → SmtcManager::setMetadata（ClearAll + 新文本，清除旧缩略图）
   │              → prepareSmtcArtwork(track, serial)
   ├─ 状态变化：mapSmtcPlayback → setPlayback（仅变化时）
   ├─ 能力变化：mediaCapabilities → setCapabilities（与 taskbarMedia 共用）
   └─ 时间轴：smtcTimelineDue（1 秒节流/dirty 立即）→ setTimeline

封面任务（SharedPool 既有 MTA worker，不新增线程）：
CoverDiskCache::get(800 变体 URL, coverRaw)  // 磁盘缓存 + in-flight 合并
  → decodeImageRgba(256) → encodePngRgba
  → makeSmtcThumbnailFromPng（InMemoryRandomAccessStream → RandomAccessStreamReference）
  → future 回 UI 线程 → serial 匹配才 setThumbnail
```

## 3. Windows API 使用说明

- **获取 SMTC 对象**：`RoGetActivationFactory(HSTRING("Windows.Media.SystemMediaTransportControls"), IID_PPV_ARGS(&ISystemMediaTransportControlsInterop))` → `ISystemMediaTransportControlsInterop::GetForWindow(hwnd, winrt::guid_of<SystemMediaTransportControls>(), winrt::put_abi(smtc))`（`<SystemMediaTransportControlsInterop.h>`，IID `ddb0472d-c911-4a1f-86d9-dc3d71a95f5a`）。
- **会话控制**：`SystemMediaTransportControls::IsEnabled`、`PlaybackStatus(MediaPlaybackStatus)`、`IsPlayEnabled/IsPauseEnabled/IsStopEnabled/IsNextEnabled/IsPreviousEnabled`。
- **元数据**：`DisplayUpdater()` → `ClearAll()`、`AppMediaId(L"戏音")`、`Type(MediaPlaybackType::Music)`、`MusicProperties()`（`Title/Artist/AlbumArtist/AlbumTitle`）、`Thumbnail(RandomAccessStreamReference)`、`Update()`。
- **时间轴**：`ISystemMediaTransportControls2::UpdateTimelineProperties(SystemMediaTransportControlsTimelineProperties)`，`StartTime/EndTime/MinSeekTime/MaxSeekTime/Position`，单位 100ns（`winrt::Windows::Foundation::TimeSpan`）。
- **事件**：`ButtonPressed`（Play/Pause/Stop/Next/Previous）、`PlaybackPositionChangeRequested`（`RequestedPlaybackPosition()` 100ns）。
- **未使用**：`Windows.Media.Playback.MediaPlayer`（不迁移音频引擎）；SDK 无 `IsSeekEnabled` 属性（已核实），Seek 可拖动范围由 `MinSeekTime/MaxSeekTime` 控制。
- **封面流**：`InMemoryRandomAccessStream` + `DataWriter::WriteBytes/StoreAsync/FlushAsync`（MTA worker 内阻塞等待）→ `RandomAccessStreamReference::CreateFromStream`。
- **WIC**：`CLSID_WICImagingFactory`、`IWICBitmapDecoder/Scaler/FormatConverter`、`CLSID_WICPngEncoder`（`windowscodecs` 已链接）。

## 4. 媒体命令映射表（实际实现）

| 系统事件/按钮 | 内部处理 | 幂等/校验 | 实测 |
|---|---|---|---|
| Play | `requestPlayState(true)` | 已播放/正在加载自动播放则忽略；`restorePending` 走现有恢复播放 | 通过（`TryPlayAsync` → Playing） |
| Pause | `requestPlayState(false)` | 已暂停/停止则忽略 | 通过（`TryPauseAsync` → Paused） |
| Stop | `requestStop()`：`settleListen("ui")`、`audio->stop()`、`audioGen=0`、`playRequested=false`、`v.position=0`、`v.seekingEnabled=false`、保留队列/当前曲目 | 已停止则忽略 | 通过（`TryStopAsync` → Stopped 0/196.94；再 Play 从 0.97 开始） |
| Next | `act({"next"})` | 不去重（连按连续切歌） | 通过（`TrySkipNextAsync` 与键盘 next 键） |
| Previous | `act({"prev"})` | 不去重；`v.position>3` 回开头，否则上一首（现有 `step(-1)` 行为） | 通过（两种分支均实测） |
| Seek | `smtcSeekAllowed(eventSerial, smtcSerial, seekingEnabled && duration>0)` → `act({"seek","",-1,clamp(sec)})` | serial 不匹配/不可 seek/无时长则丢弃 | 通过（`TryChangePlaybackPositionAsync(30s)` → 位置 31s） |
| FastForward/Rewind/Record/Channel* | 忽略 | 未启用对应能力 | — |

**媒体键职责切换**：
- SMTC 初始化成功且设置开启：`unregisterMediaHotkeys(hwnd)`；`taskbarMedia.appCommandEnabled(false)`（`WM_APPCOMMAND` 返回 false 交 `DefWindowProc` → 系统路由到 SMTC）。
- SMTC 关闭/初始化失败：`shutdownSystemMedia()`；`taskbarMedia.appCommandEnabled(true)`；`registerMediaHotkeys(hwnd)`（现有 `RegisterHotKey` 回退）。
- 任务栏缩略图按钮、托盘面板、视图空格键保持原样。

## 5. 元数据同步说明

- 来源：`queue[v.queueIndex]`（`Track`）→ `wide()` 转 UTF-16 → 归一化：
  - 标题空/纯空白 → `未知歌曲`；歌手空/纯空白 → `未知歌手`；专辑空/纯空白 → 空字符串（不显示 null/占位符）。
- `smtcMetaKey = id + \x1f + title + \x1f + artist + \x1f + album + \x1f + cover`；变化时递增 `smtcSerial`，调用 `setMetadata`（`ClearAll` → `AppMediaId("戏音")` → `Type(Music)` → 文本 → `Thumbnail(nullptr)` → `Update()`），再启动封面任务。
- 无当前曲目：`clearMetadata(++smtcSerial)`（`ClearAll` + `Update`）、`PlaybackStatus(Stopped)`、能力清空、时间轴清零。
- 实测：切歌后系统会话元数据即时更新为新歌（`无效陪伴 (Live版)`、`等了一个秋天`、`荧光海` 等），无 null/旧歌残留。

## 6. 封面资源处理说明

- 在线封面：`smtcPlaybackCoverUrl(cover)` 与播放页 `playback-art:` 分支一致（含 `.music.126.net/` 追加 `?param=800y800`/`&param=800y800`，其他域名原样）；`coverDisk->get(url, fetch)` 复用 `CoverDiskCache`（原始压缩字节 `.art`、in-flight 合并、30 秒失败冷却），`fetch` 调用现有 `coverRaw`（HTTPS、host 白名单、6s 超时、4MiB 上限）。
- 本地封面：`localmusic::thumbnail(wide(path), 256)`（Shell `IShellItemImageFactory`，现有 `Covers` 已在 MTA worker 使用）。
- 解码/缩放：`decodeImageRgba(bytes, 256, ...)`（WIC，≤4MiB、≤4000×4000、≤32MP）。
- 编码：`encodePngRgba`（WIC PNG 编码器，RGBA；若编码器要求 BGRA/24bpp 则用 `IWICFormatConverter` 转换）。
- WinRT 流：`makeSmtcThumbnailFromPng` 在 MTA worker 内完成 `InMemoryRandomAccessStream` + `DataWriter::WriteBytes` + `StoreAsync().get()` + `FlushAsync().get()` + `RandomAccessStreamReference::CreateFromStream`；UI 线程只做 `DisplayUpdater.Thumbnail()` + `Update()`。
- 乱序：`fSmtcArt` 只保留最新任务（`Worker::post(..., latest=true)`）；结果带 `serial`，UI 线程 `serial != smtcSerial` 丢弃；切歌先 `ClearAll()` 清旧缩略图，新封面到达前显示歌曲信息无封面；失败/空结果保持无封面，不影响播放。
- 实测：每次切歌 `thumb=True`（新封面已加载）；未做逐像素视觉比对。

## 7. 时间轴同步说明

- `setTimeline(position, duration, seekable)`：
  - `duration<=0`：全部置 0（清除旧歌进度条）；
  - `seekable=false && duration>0`：`MinSeekTime=MaxSeekTime=Position`（不可拖动）；
  - `seekable=true`：`Start=MinSeek=0`，`End=MaxSeek=duration`，`Position=clamp(pos,0,duration)`；
  - 单位 100ns；`Impl` 对位置差 <0.05s 且时长/可拖动不变的结果去重。
- 更新时机：`smtcTimelineDirty`（切歌、播放状态变化、Seek、`v.duration` 变化、暂停恢复）立即更新；否则 `smtcTimelineDue` 每 1000ms 更新一次；暂停/停止不周期更新。
- 实测：播放中位置随系统查询前进（例如 185.58→191.87、31.0→31.0）；暂停位置保持（190.89）；恢复后继续（191.87）；Seek 30s → 位置 31s；Stop → 0；切歌位置重置（0.98→2.97）。

## 8. 线程与生命周期安全

- **UI 线程（STA）**：`SmtcManager` 构造/`initialize`/所有 `set*`/`shutdown`/`takeCommand`/`serial`；`DisplayUpdater`、`PlaybackStatus`、`UpdateTimelineProperties` 只在 UI 线程调用。
- **系统事件回调线程**：只读事件参数（枚举/`TimeSpan`）→ 写 `CommandQueue`（mutex，容量 32，满丢最旧）→ `PostMessageW(hwnd, SmtcWakeMessage)`；不访问 `App`、`AudioPlayer` 或 SMTC 对象；`CommandQueue` 由 `weak_ptr` 捕获，`shutdown` 后 `hwnd=nullptr` 不再入队。
- **MTA worker（`SharedPool` 既有 3 线程）**：`CoverDiskCache::get`、`coverRaw`、WIC 解码/编码、`localmusic::thumbnail`、WinRT 流创建（`.get()` 在 MTA 安全）；任务只捕获值拷贝与 `shared_ptr`（`coverDisk/coverHttp/coverStop`），不捕获 `App*`。
- **退出顺序**：`WM_DESTROY` → `unregisterMediaHotkeys` → `PostQuitMessage`；循环退出 → `~App()` 开头 `shutdownSystemMedia()`（注销事件 token → `IsEnabled(false)` → `ClearAll`+`Update` → 释放 `smtc_`/缩略图）→ 其余析构 → `DestroyWindow` → `Uninit` 中 `CoUninitialize`。
- **对象生命周期**：`SmtcManager` pimpl 析构在 UI 线程；事件回调捕获 `weak_ptr<CommandQueue>`，不引用 Impl；`shutdown` 幂等。
- **异常边界**：`initialize`/`set*`/`shutdown` 捕获 `winrt::hresult_error` 与 `...`；初始化失败写 `smtc_init_fail` 数值日志并回退热键；不向 `wWinMain` 抛出。

## 9. 编译结果

- 构建命令：
  ```powershell
  powershell -NoProfile -ExecutionPolicy Bypass -File .tooling/build_target.ps1 -Target NeteaseMusic
  ```
  内部等价于：`vcvars64.bat` → `cmake --build NeteaseMusic/build --target NeteaseMusic`（CMake 4.5.2 / Ninja / MSVC 14.44.35207 / Windows SDK 10.0.26100.0 / C++20）。
- 结果：**成功**；`[2/5] Linking CXX executable 戏音.exe`；产物 `build/戏音.exe` 2,558,464 字节（2026-12-25 04:18）。
- 编译警告：`view.cpp` 因修改 `settings_ui.inc` 重编译时出现既有 C4458 警告（`view.cpp:274/328/441/444/1168/1218/1233/1455/1862`、`settings_ui.inc:35/162`、`view.cpp:2457/3131`，均为原有代码）；`smtc.cpp`、`main.cpp` 及新增代码无编译错误、无新增警告。
- 构建注意：修改 `settings_ui.inc` 后 Ninja 未自动重编译 `view.cpp`（依赖扫描未捕获中文版 `/showIncludes` 的“注意: 包含文件:”输出），本次执行 `touch src/view.cpp` 后重新构建；后续修改 `.inc` 需同样处理或 clean 重建。

## 10. 测试结果

### 10.1 离线 ctest（实际运行）

```
ctest --output-on-failure
98% tests passed, 1 tests failed out of 40
```

- 通过 39 项，包括新增 `music_smtc_logic`（状态映射/Seek serial/时间轴节流/空值归一化/URL 变体/WIC PNG 编解码回环/MTA WinRT 流创建）。
- 相关 6 项单独运行全部通过：`music_tray_window`、`music_client_fixture`、`music_settings_ui`、`music_cover_disk_cache`、`music_audio_local`、`music_smtc_logic`。
- 唯一失败：`music_cover_resize_queue`（退出码 102：`--cover-resize-interaction-test` frame 28 要求窗口放大后 `gpu.w>=2000 && gpu.h>=1100`，当前 1920×1080 屏幕无法满足；README 已记录为已知环境问题，与本次改动无关）。

### 10.2 系统集成手动测试（Windows 11 10.0.26300.9457，1920×1080）

| 编号 | 场景 | 结果 | 证据/说明 |
|---|---|---|---|
| S1 | 启动播放器识别会话 | 通过 | `sessions=1`，`app=戏音.exe` |
| S2 | 播放显示 Playing | 通过 | `TryPlayAsync` → `status=Playing`，位置前进 |
| S3 | 暂停显示 Paused | 通过 | `TryPauseAsync` → `status=Paused`，位置保持 |
| S4 | 系统点击播放 | 通过 | 日志 `audio_state 1→3`（Opening→Playing） |
| S5 | 系统点击暂停 | 通过 | 日志 `audio_state 3→4`（Paused） |
| S6 | 系统点击下一首 | 通过 | `TrySkipNextAsync`：元数据 `无效陪伴 (Live版)`，位置 0.98/212.35 |
| S7 | 系统点击上一首 | 通过 | >3s 回到当前曲目开头；<3s 切到上一首 `相见欢`（现有 `step(-1)` 行为） |
| S8 | 切歌标题/歌手/专辑更新 | 通过 | 多次切歌元数据正确，无 null/占位符 |
| S9 | 切歌封面更新 | 通过 | 切歌后 `thumb=True`；未做逐像素视觉比对 |
| S10 | 暂停后恢复 | 通过 | Paused→Playing，位置继续前进 |
| S11 | 拖动系统进度条 | 通过 | `TryChangePlaybackPositionAsync(30s)` → 位置 31s |
| S12 | 播放中最小化 | 通过 | 最小化后 `sessions=1`、媒体键播放/暂停有效 |
| S13 | 隐藏到系统托盘 | 通过 | `WM_CLOSE` 隐藏后进程存活、`sessions=1`；媒体键播放/暂停/切歌有效、元数据/封面更新 |
| S14 | 全屏播放 | 未单独测试 | 同一窗口/消息循环；未进入全屏做手动验证 |
| S15 | 退出程序清理会话 | 通过 | `WM_QUIT` 正常退出后进程结束、`sessions=0` |
| S16 | 快速连续切歌 | 通过 | 最小化下连续 5 次 next 媒体键：日志连续 `play_request`，最终元数据 `荧光海/尹昔眠`，`thumb=True`，无旧歌残留 |
| S17 | 网络封面加载失败 | 未实测 | 离线单测覆盖 WIC 解码/编码失败返回 false；实际断网/坏 URL 未模拟 |
| S18 | 键盘多媒体键 | 通过 | `keybd_event VK_MEDIA_PLAY_PAUSE` 只切换一次（Playing→Paused→Playing）；`VK_MEDIA_NEXT_TRACK` 切歌一次 |
| S19 | 耳机媒体按键 | 未测试 | 无耳机硬件；与键盘媒体键同一 SMTC `ButtonPressed` 路径 |
| S20 | 关闭设置 + 持久化 + 回退 | 通过 | `SystemMediaControl=0` 重启：无 `smtc_init`、`sessions=0`；媒体键通过 `RegisterHotKey` 回退触发 `play_request`；运行时点击关闭：`sessions=0`、注册表 0、热键回退有效 |
| S21 | 重新开启设置 | 通过 | 运行时点击开启：`smtc_init=1`、`sessions=1`、元数据/封面/时间轴恢复；重启保持 1 |
| S22 | `--start-hidden` 后台启动 | 未单独运行 | 托盘隐藏/最小化已覆盖同一 hidden 路径 |

- 验证方式：`.tooling/smtc_probe.ps1` 通过 `GlobalSystemMediaTransportControlsSessionManager` 查询系统会话；`.tooling/smtc_control.ps1` 通过系统会话 API 触发按钮（等价于系统媒体面板/媒体键的 SMTC 路径）；`.tooling/send_media_key.ps1` 发送真实键盘媒体键；日志来自 `%LOCALAPPDATA%\NeteaseMusic\logs\neteasemusic-<pid>.log`（仅数值事件，如 `smtc_init a=1`、`play_request`、`audio_state`）。
- 实测系统会话样例：
  - `sessions=1 | app=戏音.exe | status=Playing | pos=185.58/260.71 | min=0 max=260.71`
  - `meta: title=相见欢 | artist=祝青 | album=居岸 | thumb=True`
  - 切歌后：`title=无效陪伴 (Live版) | artist=汪苏泷 / 孟慧圆 | album=有歌2024 第10期 | thumb=True`
  - 退出后：`sessions=0`
- 音量面板/锁屏 UI 未做截图验证；系统媒体控制后端（会话注册、状态、元数据、缩略图、时间轴、按钮/Seek 事件）已通过系统会话管理器实测。

## 11. 未解决/未测试项与兼容性限制

1. **未实测项**：S14 全屏播放、S17 真实网络封面失败、S19 耳机硬件按键、S22 `--start-hidden`、Windows 10 环境（当前仅 Windows 11 26300 实测）；音量面板/锁屏 UI 未截图。
2. **既有环境失败**：`music_cover_resize_queue`（退出码 102，屏幕分辨率限制，非本次引入）。
3. **测试适配**：设置页“播放”组新增一行使后续控件下移 62px；`--backdrop-settings-interaction-test` 的“到播放页预览”点击坐标已从 `(1030,618)` 调整为 `(1030,680)`，并把 117 失败码拆分为 201–209 便于定位。
4. **构建依赖**：修改 `settings_ui.inc` 后需 `touch view.cpp` 或 clean 重建（Ninja 未捕获中文 `/showIncludes` 前缀）。
5. **平台要求**：SMTC 桌面互操作需要 Windows 10 1607+ 桌面会话；`RoGetActivationFactory`/`GetForWindow` 失败时自动回退现有 `RegisterHotKey` + `WM_APPCOMMAND`，不提高项目最低 Windows 版本、不改变 SDK/CMake 配置。
6. **未执行 Git Commit/Push**（按用户规则）。

## 12. 与实施计划的差异

- `App::act("toggle")` 保留原逻辑，未改为调用 `requestPlayState`；SMTC 的 Play/Pause 使用独立的幂等 `requestPlayState(bool)`，避免改变缓冲中 `playRequested` 的切换语义。
- 设置开关通过 `App::systemMediaModeChanged` 回调（在 `wWinMain` 中设置）统一处理热键/`WM_APPCOMMAND` 的注册与注销；关闭时先 `shutdownSystemMedia()` 再恢复热键回退（修复了首次实现中关闭开关未注销 SMTC 的问题，已实测）。
- `requestStop()` 调用 `settleListen("ui")` 后 `audio->stop()`，保留队列与当前曲目，位置归零；实测再次 Play 从 0 秒重新开始。
- `SmtcCapabilities::canSeek` 仅作记录；SDK 无 `IsSeekEnabled` 属性，Seek 可拖动范围通过 `MinSeekTime/MaxSeekTime` 控制。
- 新增 `music_smtc_logic` 离线测试（含 WIC PNG 编解码回环与 MTA WinRT 流创建）。

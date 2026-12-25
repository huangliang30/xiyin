# 戏音 SMTC 接入实施方案（第二阶段计划）

> 状态：**待确认，未开始实施**。收到用户明确回复“开始实施”后，按本文档执行。
> 前置调查：`docs/smtc_analysis.md`（第一阶段只读调查结论）
> 目标：让戏音成为 Windows 系统认可的完整媒体播放器：系统媒体会话、音量面板媒体卡片、锁屏/快速设置、键盘多媒体键、耳机媒体按键、托盘后台控制。

## 1. 目标与验收标准

对应需求列表：

1. Windows 能识别当前播放器媒体会话；
2. 系统媒体控制区域显示当前歌曲信息（标题/歌手/专辑）；
3. 显示歌曲封面；
4. 系统按钮播放/暂停；
5. 系统按钮上一首/下一首；
6. 同步播放状态（Playing/Paused/Stopped/Buffering→Changing）；
7. 同步播放进度；
8. 支持系统进度条拖动（受 `seekable` 限制）；
9. 支持键盘多媒体键；
10. 支持耳机及其他硬件媒体按键；
11. 隐藏到系统托盘后仍可控制；
12. 不影响现有后台播放、低资源占用、D3D11 资源释放策略。

约束（必须遵守）：

- 不迁移 `IMFMediaEngine`，不重构音频引擎；
- SMTC 不直接操作 `IMFMediaEngine` / 音频线程；
- 不创建第二套播放器状态或播放队列；
- 系统命令统一经现有 `App` 控制器（`act` / `start` / `step` / 新增的幂等方法）处理；
- 不新增常驻高频线程，不新增无意义轮询；
- 第一阶段只读，本阶段不修改业务代码。

## 2. 架构设计

### 2.1 模块划分

```text
Windows System Media Controls (SMTC)
              ^                     |
              | 元数据/状态/时间轴    | ButtonPressed / PlaybackPositionChangeRequested
              |                     v
         SmtcManager (src/smtc.hpp/.cpp, pimpl 隐藏 WinRT)
              ^                     |
              | 同步调用（UI 线程）    | 命令队列(mutex) + PostMessage(WM_APP+0x58)
              |                     v
         App (UI 线程, main.cpp)  <---- 主循环 drain 命令队列
              |
              | 复用现有
              v
   App::act / requestPlayState / start / step / seek
              |
              v
      AudioPlayer (独立 MTA 线程, 现有 Mailbox)
              |
              v
        IMFMediaEngine (不改动)

封面方向：
App::prepareSmtcArtwork(track, serial)
   -> Worker (SharedPool 既有 MTA 线程)
   -> CoverDiskCache::get(url, coverRaw)  [复用磁盘缓存 + in-flight 合并]
   -> WIC decode -> 256px -> WIC PNG encode
   -> InMemoryRandomAccessStream -> RandomAccessStreamReference (MTA 线程内完成异步写入)
   -> future/shared state 回 UI 线程
   -> App::update() 校验 serial -> SmtcManager::setThumbnail()
```

### 2.2 `SmtcManager` 职责（新增独立模块）

- 初始化系统媒体控制（`ISystemMediaTransportControlsInterop::GetForWindow(hwnd)`）；
- 管理 SMTC 生命周期（初始化、启用/禁用、退出清理）；
- 注册系统媒体控制事件（`ButtonPressed`、`PlaybackPositionChangeRequested`）；
- 更新歌曲元数据（标题/歌手/专辑）；
- 更新封面（`DisplayUpdater.Thumbnail(RandomAccessStreamReference)`）；
- 更新播放状态（`PlaybackStatus`）；
- 更新播放时间轴（`UpdateTimelineProperties`）；
- 接收系统控制指令（事件回调只入队 + `PostMessageW`）；
- 处理应用退出和资源释放（注销 token、禁用、清空 DisplayUpdater、释放对象）。

### 2.3 接口草案（头文件不暴露 WinRT，使用 pimpl）

```cpp
// src/smtc.hpp
#pragma once
#include <windows.h>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace music {

enum class SmtcCommandKind : std::uint32_t { Play, Pause, Stop, Previous, Next, Seek };

struct SmtcCommand {
    SmtcCommandKind kind = SmtcCommandKind::Play;
    std::uint64_t serial = 0;   // 触发时曲目序列；Seek 校验用
    double positionSeconds = 0; // 仅 Seek
};

enum class SmtcPlayback : std::uint32_t { Stopped, Playing, Paused, Changing };

struct SmtcMetadata {
    std::wstring title, artist, album; // 已做空值归一化
    std::uint64_t serial = 0;
};

struct SmtcCapabilities {
    bool canPlay = false, canPause = false, canStop = false;
    bool canPrevious = false, canNext = false, canSeek = false;
};

struct SmtcThumbnail; // pimpl：持有 RandomAccessStreamReference（agile）

class SmtcManager final {
public:
    SmtcManager();
    ~SmtcManager();
    SmtcManager(const SmtcManager&) = delete;
    SmtcManager& operator=(const SmtcManager&) = delete;

    bool initialize(HWND hwnd);       // UI 线程；失败返回 false（回退热键）
    void shutdown();                  // UI 线程；幂等
    bool available() const noexcept;

    void setEnabled(bool enabled);    // 设置开关；禁用时清空会话
    void setMetadata(const SmtcMetadata& meta); // 切歌：更新文本并清除旧缩略图
    void setThumbnail(std::shared_ptr<const SmtcThumbnail> thumb, std::uint64_t serial);
    void setPlayback(SmtcPlayback state);
    void setCapabilities(const SmtcCapabilities& caps);
    void setTimeline(double positionSeconds, double durationSeconds, bool seekable);

    std::uint64_t serial() const noexcept;
    bool takeCommand(SmtcCommand& out); // 仅 UI 线程调用（主循环 drain）

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// worker 线程（MTA）调用：PNG 字节 -> RandomAccessStreamReference 包装。
std::shared_ptr<const SmtcThumbnail> makeSmtcThumbnailFromPng(std::vector<std::uint8_t> png);

// worker 线程（纯同步 WIC）：RGBA -> PNG 编码；压缩图片 -> RGBA 解码缩放。
bool encodePngRgba(const std::uint8_t* rgba, unsigned width, unsigned height,
                   std::vector<std::uint8_t>& png);
bool decodeImageRgba(const std::vector<std::uint8_t>& bytes, unsigned maxSide,
                     std::vector<std::uint8_t>& rgba, unsigned& width, unsigned& height);

// 纯逻辑（可离线单测，不依赖 WinRT）
SmtcPlayback mapSmtcPlayback(bool hasTrack, bool playing, bool buffering,
                             bool stopped, bool error);
bool smtcSeekAllowed(std::uint64_t eventSerial, std::uint64_t currentSerial, bool seekable);
bool smtcTimelineDue(std::int64_t nowMs, std::int64_t lastMs, bool dirty);
std::wstring smtcNormalizeTitle(const std::wstring& title);
std::wstring smtcNormalizeArtist(const std::wstring& artist);
std::wstring smtcNormalizeAlbum(const std::wstring& album);

} // namespace music
```

> 实现细节可在实施时微调，但以下约束不变：头文件不包含 WinRT 头文件；所有 SMTC 对象调用都在 UI 线程；封面流在 MTA worker 创建；事件回调只入队 + `PostMessage`。

### 2.4 命令流与状态流

**命令流（系统 → 播放器）**

```text
系统媒体键/系统按钮/耳机按键
  -> SMTC 事件回调（系统线程）
       ButtonPressed: Button() 枚举
       PlaybackPositionChangeRequested: RequestedPlaybackPosition() (100ns)
  -> SmtcManager::Impl 内部命令队列（std::mutex 保护，固定容量如 32，满则丢弃最旧）
  -> PostMessageW(hwnd, WM_APP+0x58, 0, 0)   // 仅唤醒，不携带数据
  -> 主循环每轮 drain（SmtcManager::takeCommand）
  -> App::handleSmtcCommand(cmd)
       Play/Pause -> requestPlayState(true/false)（幂等，复用现有 toggle 分支）
       Stop       -> requestStop()（停止音频、位置归零、保留队列/当前曲目）
       Previous   -> app.act({"prev"})
       Next       -> app.act({"next"})
       Seek       -> serial 校验 + v.seekingEnabled 检查 -> app.act({"seek","",-1,sec})
  -> 现有 App 逻辑更新 v.playing/v.position/... 与 AudioPlayer
  -> App::update() -> sync() -> syncSmtc() 把新状态回写 SMTC
```

**状态流（播放器 → 系统）**

```text
App::update()（UI 线程）
  -> 现有音频状态同步（main.cpp:1606-1627）
  -> sync()（viewDirty 时更新 v.current）
  -> syncSmtc()：
       1) 检测当前曲目变化（id/cover/title/artist/album/duration）→ smtcSerial++；
          SmtcManager::setMetadata(归一化文本 + serial)（清除旧缩略图）；
          置 smtcTimelineDirty=true；启动封面任务 prepareSmtcArtwork(track, serial)
       2) 检测 v.playing / v.buffering / v.error / audioGen 变化 → setPlayback(mapSmtcPlayback(...))
       3) 能力变化 → setCapabilities（复用 mediaCapabilities()：与 taskbarMedia.update 同一套计算）
       4) 时间轴：切歌/seek/状态变化/播放恢复时立即更新；播放中每 ~1 秒更新一次
       5) 接收 fSmtcArt future：serial 匹配且非空 → setThumbnail(thumb, serial)
```

## 3. Windows API 选型

| 需求 | API | 说明 |
|---|---|---|
| 获取 SMTC 对象 | `ISystemMediaTransportControlsInterop::GetForWindow(HWND, REFIID, void**)`（`<SystemMediaTransportControlsInterop.h>`，IID `ddb0472d-c911-4a1f-86d9-dc3d71a95f5a`） | 先 `RoGetActivationFactory(HStringReference(RuntimeClass_Windows_Media_SystemMediaTransportControls).Get(), IID_PPV_ARGS(&interop))`（`interop` 为 `Microsoft::WRL::ComPtr<ISystemMediaTransportControlsInterop>`），再 `winrt::Windows::Media::SystemMediaTransportControls smtc{nullptr}; winrt::check_hresult(interop->GetForWindow(hwnd, winrt::guid_of<winrt::Windows::Media::SystemMediaTransportControls>(), winrt::put_abi(smtc)));`；非打包 Win32 桌面应用的标准入口；不需要 `MediaPlayer` |
| 会话开关 | `SystemMediaTransportControls::IsEnabled(bool)` | `true` 启用；关闭开关/退出前 `false` |
| 播放状态 | `PlaybackStatus(MediaPlaybackStatus)` | `Closed/Changing/Stopped/Playing/Paused` |
| 元数据 | `DisplayUpdater()` → `ClearAll()`、`AppMediaId(hstring)`、`Type(MediaPlaybackType::Music)`、`MusicProperties()`（`Title`/`Artist`/`AlbumArtist`/`AlbumTitle`）、`Update()` | 切歌先 `ClearAll()` 再重设；封面到达后只设 `Thumbnail` + `Update()` |
| 封面 | `DisplayUpdater::Thumbnail(RandomAccessStreamReference)` | 由 `InMemoryRandomAccessStream` + `RandomAccessStreamReference::CreateFromStream` 创建（MTA worker 内） |
| 按钮事件 | `ButtonPressed(TypedEventHandler<SystemMediaTransportControls, SystemMediaTransportControlsButtonPressedEventArgs>)` | 回调只读 `args.Button()`，入队后 `PostMessageW` |
| 进度拖动 | `PlaybackPositionChangeRequested(TypedEventHandler<..., PlaybackPositionChangeRequestedEventArgs>)` | 回调读 `args.RequestedPlaybackPosition()`（`TimeSpan`，100ns），入队带 serial |
| 时间轴 | `ISystemMediaTransportControls2::UpdateTimelineProperties(SystemMediaTransportControlsTimelineProperties)` | `StartTime=0`、`EndTime=duration`、`MinSeekTime=0`、`MaxSeekTime=duration`、`Position=clamp(pos,0,duration)`；单位 100ns |
| 能力开关 | `IsPlayEnabled/IsPauseEnabled/IsStopEnabled/IsNextEnabled/IsPreviousEnabled`（基础接口） | 与 `v.playing`/`active`/`another`/`v.seekingEnabled` 同步。已核对 SDK 头文件：`SystemMediaTransportControls` **没有** `IsSeekEnabled` 属性（只有 XAML `MediaTransportControls` 有）；Seek 可用性由时间轴 `MinSeekTime/MaxSeekTime` 约束 + `PlaybackPositionChangeRequested` 事件处理 |
| 可选 | `ISystemMediaTransportControls2::AutoRepeatMode` / `ShuffleEnabled` / `PlaybackRate` | 可选同步现有 `v.repeat`/`v.shuffle`；不强制 |
| 可选验证 | `GlobalSystemMediaTransportControlsSessionManager::RequestAsync()`（`windows.media.control.h`） | 仅用于开发期外部验证会话可见性，不作为运行依赖 |

> 注意：实施第一步需在 `smtc.cpp` 中用 `#include <winrt/Windows.Media.h>`、`#include <winrt/Windows.Foundation.h>`、`#include <winrt/Windows.Storage.Streams.h>` 编译验证实际投影成员（`AlbumTitle`、`ClearAll`、`UpdateTimelineProperties`、`PlaybackPositionChangeRequested` 等）。如果某个属性在当前 SDK 投影中不存在，使用对应的扩展接口（`ISystemMediaTransportControls2` / `IMusicDisplayProperties2`）或省略可选能力，不阻塞核心功能。

## 4. C++/WinRT、COM 与线程模型

### 4.1 结论

- **不需要新增 C++/WinRT 依赖**：SDK 10.0.26100.0 的 `Include\10.0.26100.0\cppwinrt\winrt` 已包含 `windows.media.h`、`windows.storage.streams.h`、`windows.foundation.h` 等；现有 `netease_json.cpp` 已在用 `winrt/Windows.Data.Json.h`，构建链已可用。
- **不需要调整 COM 初始化**：
  - UI 线程：`CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)`（`main.cpp:3030`）已经是 STA；不要在该线程调用 `winrt::init_apartment()` 默认 MTA（会 `RPC_E_CHANGED_MODE`）；直接使用 C++/WinRT 类型即可（项目已有 MTA 线程直接使用 WinRT JSON 的先例）。
  - Worker 线程：`SharedPool` 线程已是 `CoInitializeEx(nullptr, COINIT_MULTITHREADED)`（`main.cpp:122`）；SMTC 封面流构建可复用这些线程（`winrt::init_apartment(winrt::apartment_type::multi_threaded)` 可调用并接受 `S_FALSE`，或依赖已初始化的 COM）。
  - 音频线程：不接触 SMTC，不改动。
- **线程归属**：
  - `SmtcManager` 对象、`SystemMediaTransportControls`、`DisplayUpdater`、`MusicDisplayProperties`、`TimelineProperties` 的**所有调用都在 UI 线程**；
  - 事件回调在系统线程：只读取事件参数（值类型）→ 写入 mutex 队列 → `PostMessageW`；不调用 `App`、不调用 `AudioPlayer`、不调用 SMTC 其他方法；
  - `SmtcThumbnail`（`RandomAccessStreamReference`）在 MTA worker 创建并封装，作为 agile 对象传递；UI 线程只把它赋给 `DisplayUpdater.Thumbnail()`；
  - `CoverDiskCache::get` / `coverRaw` / WIC / `localmusic::thumbnail` 都在 worker 线程执行；不阻塞 UI/音频线程。
- **事件回调与 UI 线程的同步**：`PostMessageW` 投递到主窗口消息队列；主循环 `PeekMessageW` 循环会取到 `WM_APP+0x58`，`DispatchMessageW` 交给 `DefWindowProc` 忽略（不改变现有窗口过程）；主循环每轮 `app.drainSmtcCommands()` 读取队列。即使消息被合并，队列仍保留命令。

### 4.2 退出顺序

```text
WM_DESTROY (main.cpp:2645-2649)
  -> unregisterMediaHotkeys(hwnd)（若已注册）
  -> PostQuitMessage(0)
主循环退出
  -> App::~App()（main.cpp:1307-1318）
       -> shutdownSystemMedia()：SmtcManager::shutdown()
            -> 注销 ButtonPressed / PlaybackPositionChangeRequested token
            -> IsEnabled(false)
            -> DisplayUpdater.ClearAll() + Update()
            -> 清空缩略图引用 / 释放 smtc 对象
       -> 现有 coverStop=true、audio->pause()、saveAppearance()、provider 清理...
  -> DestroyWindow(hwnd)（main.cpp:3655）
wWinMain 返回
  -> Uninit::~Uninit()：taskbarMedia.shutdown(); CoUninitialize();
```

- 保证 `SmtcManager::shutdown()` 在 `audio` 析构与 `CoUninitialize()` 之前执行；
- `SmtcManager` 作为 `App` 成员声明在 `audio` 之后（逆序析构时 smtc 先析构），同时在 `~App()` 开头显式 `shutdownSystemMedia()`（幂等）；
- 回调只持有 `HWND` 值与 `std::weak_ptr`/无 `App` 指针；窗口销毁后 `PostMessageW` 失败无害。

## 5. 文件改动清单

### 5.1 新增文件

| 文件 | 内容 |
|---|---|
| `src/smtc.hpp` | `SmtcManager`、`SmtcCommand`、`SmtcMetadata`、`SmtcPlayback`、`SmtcCapabilities`、`SmtcThumbnail` 前置声明、纯逻辑函数声明；不包含 WinRT 头文件 |
| `src/smtc.cpp` | `SmtcManager::Impl`（WinRT 对象、事件 token、命令队列、互斥、PostMessage 唤醒）；`initialize/shutdown/setEnabled/setMetadata/setThumbnail/setPlayback/setCapabilities/setTimeline/takeCommand/serial`；`makeSmtcThumbnailFromPng`；`encodePngRgba` / `decodeImageRgba`（WIC）；纯逻辑函数实现；异常边界（`try/catch (winrt::hresult_error)`，记录数值日志） |
| `tests/smtc_logic_test.cpp` | 离线单测：状态映射、Seek serial 过滤、时间轴节流、空值归一化、PNG 编解码回环（WIC，需 `CoInitializeEx`）、网易封面 800 变体 URL 规则（若提取为共享函数） |
| `docs/smtc_results.md`（实施后新增） | 编译结果、ctest 结果、系统集成手动测试结果、未解决兼容性问题 |

### 5.2 修改文件

| 文件 | 改动 |
|---|---|
| `src/main.cpp` | 1) `#include "smtc.hpp"`；2) `App` 新增成员：`std::unique_ptr<SmtcManager> smtc;`、`Worker smtcArtWorker;`、`std::future<std::shared_ptr<const SmtcThumbnail>> fSmtcArt;`、`uint64_t smtcSerial=0;`、`std::string smtcMetaKey;`、`Clock::time_point smtcNextTimeline{};`、`bool smtcTimelineDirty=false;`、`SmtcPlayback smtcLastPlayback{};`、`SmtcCapabilities smtcLastCaps{};`；3) 新方法：`initSystemMedia()`、`shutdownSystemMedia()`、`setSystemMediaEnabled(bool)`、`mediaCapabilities()`、`syncSmtc()`、`drainSmtcCommands()`、`handleSmtcCommand(const SmtcCommand&)`、`requestPlayState(bool)`、`requestStop()`、`prepareSmtcArtwork(const Track&, uint64_t)`；4) `act` 新增 `"settings-system-media"`、`"stop"`；`toggle` 改调 `requestPlayState(!v.playing)`；`seek` 后置 `smtcTimelineDirty=true`；5) `start()` 后由 `syncSmtc()` 检测曲目变化（不额外改 `start` 状态机）；6) `update()` 末尾 `syncSmtc()`（在 `sync()` 之后）；7) `~App()` 开头 `shutdownSystemMedia()`；8) `wWinMain`：移除 `main.cpp:3141` 的 `registerMediaHotkeys(hwnd)`，改为 `app.mainWindow=hwnd` 后 `if(!sample) app.initSystemMedia();`；主循环每轮 `app.drainSmtcCommands()`；9) `updateTaskbar` 改用 `mediaCapabilities()`（与 SMTC 共用同一套 `active/wrap/another` 计算） |
| `src/taskbar_media.hpp` | 新增 `bool appCommandEnabled_=true;` 与 `void appCommandEnabled(bool on){appCommandEnabled_=on;}`；`message()` 中 `if(message==WM_APPCOMMAND&&!appCommandEnabled_)return false;`（让 `DefWindowProc` 把 APPCOMMAND 交给系统/SMTC）；更新第 11 行陈旧注释；`decode()` / `offlineTest()` 保持纯函数与静态断言不变 |
| `src/appearance.hpp` | 新增 `DWORD systemMediaControl=1;`；`read()` 中读取并 clamp 到 0/1；`save()` 中 `set(L"SystemMediaControl", systemMediaControl);` |
| `src/view.hpp` | `ViewState` 新增 `bool systemMediaControl = true;` |
| `src/settings_ui.inc` | “播放”分组新增 `toggle("settings-system-media","系统媒体控制","在 Windows 媒体面板、锁屏和键盘媒体键中控制播放",s.systemMediaControl);` |
| `CMakeLists.txt` | `add_executable(NeteaseMusic ...)` 加入 `src/smtc.cpp`；新增 `music_smtc_logic_test` 可执行文件与 `add_test(NAME music_smtc_logic COMMAND music_smtc_logic_test)`；链接 `windowscodecs`/`ole32`/`windowsapp`/`runtimeobject`（已存在，若测试独立目标则单独链接） |
| `README.md`（实施后） | 功能特性“桌面体验集成”补充“Windows 系统媒体控制（SMTC）” |
| `docs/smtc_analysis.md` / `docs/smtc_implementation_plan.md` | 本次已输出；实施后如实现细节有出入，追加“实施记录”章节，不删改历史结论 |

### 5.3 不改动的文件

- `src/audio.cpp` / `audio.hpp`：音频引擎、线程、Mailbox 不改；
- `src/netease_provider.*`、`netease_http.*`、`netease_json.*`：不改；
- `src/view.cpp` 的渲染/布局逻辑：除 `settings_ui.inc` 新增一行外不改；不新增视图状态机；
- `src/tray_window.hpp`、`tray_panel.cpp`：不改（托盘动作继续走现有 `app.act`）；
- `CaesarUI/`：不改。

## 6. 媒体命令映射表

| SMTC 事件/按钮 | `SmtcCommandKind` | App 处理 | 幂等/去重 | 备注 |
|---|---|---|---|---|
| `SystemMediaTransportControlsButton::Play` | `Play` | `requestPlayState(true)` | 若已处于播放（`v.playing` 或 `v.buffering && playRequested`）则忽略 | 复用现有 `toggle` 分支逻辑；`restorePending` 时与现有 toggle 一致恢复并播放 |
| `Pause` | `Pause` | `requestPlayState(false)` | 若已暂停/停止则忽略 | 暂停淡出由 `AudioPlayer` 处理（750ms），`fadingOut` 期间重复 Pause 忽略 |
| `Stop` | `Stop` | `requestStop()` | 已停止则忽略 | **语义映射（待确认）**：停止音频（`audio->stop()`）、`audioGen=0`、`playRequested=false`、`v.playing=false`、`v.buffering=false`、`v.position=0`、`v.seekingEnabled=false`、`viewDirty=true`；保留 `queue` 与 `v.queueIndex`；`settleListen("ui")` 结算听歌会话。之后按 Play 时走现有 `else if(v.queueIndex>=0) start(v.queueIndex)`，从当前曲目 0 秒重新开始 |
| `Next` | `Next` | `app.act({"next"})` | 不去重（用户连按下一首应连续切歌） | 复用 `step(1)`、队列/随机/历史/电台逻辑 |
| `Previous` | `Previous` | `app.act({"prev"})` | 不去重 | 复用 `step(-1)`；`v.position>3` 时与现有逻辑一致回到当前曲目开头 |
| `PlaybackPositionChangeRequested` | `Seek` | `app.act({"seek","",-1,seconds})` | `serial == 当前 serial` 且 `v.seekingEnabled` 且 `duration>0` 才执行；否则丢弃 | 回调读取 `RequestedPlaybackPosition()` 100ns → 秒；主线程再次校验 serial 与范围（clamp 0..duration） |
| `FastForward` / `Rewind` / `Record` / `ChannelUp` / `ChannelDown` | 不支持 | 忽略 | — | 不启用对应 `Is*Enabled` |
| 重复事件（系统/驱动重复投递同一按钮） | — | Play/Pause/Stop 幂等；Next/Previous 按用户意图执行 | 不设时间窗去重，避免吞掉快速连按 | 过期事件：Seek 严格按 serial 丢弃；Play/Pause 按当前状态幂等；切歌前触发的旧事件到达时，Seek 丢弃，其余按当前曲目状态执行 |

**与现有媒体键的职责切换**

- `SmtcManager::initialize(hwnd)` 成功且 `v.systemMediaControl == true`：
  - 不调用 `registerMediaHotkeys(hwnd)`；
  - `taskbarMedia.appCommandEnabled(false)`（`WM_APPCOMMAND` 媒体键返回 false → `DefWindowProc` 交给系统 → SMTC 事件）；
  - `RegisterHotKey` 已注册的（例如开关从关到开）先 `unregisterMediaHotkeys(hwnd)`。
- `initialize` 失败或用户关闭“系统媒体控制”：
  - `SmtcManager::setEnabled(false)` / `shutdown()`（若已创建）；
  - `taskbarMedia.appCommandEnabled(true)`；
  - `registerMediaHotkeys(hwnd)`（与现有行为一致）；
  - 播放器功能不受影响。
- 任务栏缩略图按钮、托盘面板、视图空格键保持原样（显式 UI 入口，不属于系统媒体键）。

## 7. 元数据同步说明

- 数据来源：`queue[v.queueIndex]`（`Track`）→ `App::sync()` 投影到 `v.current`（`ViewTrack`）；SMTC 从 `v.current` 读取，确保与界面显示一致。
- 字段映射：

| SMTC 字段 | 来源 | 空值处理 |
|---|---|---|
| `MusicProperties.Title` | `v.current.title`（UTF-8 → UTF-16，复用 `wide()`） | 空 → `L"未知歌曲"` |
| `MusicProperties.Artist` | `v.current.artist` | 空 → `L"未知歌手"` |
| `MusicProperties.AlbumArtist` | `v.current.artist` | 同 Artist |
| `MusicProperties.AlbumTitle` | `v.current.album` | 空 → 空字符串（不显示占位符，不显示 null） |
| `DisplayUpdater.AppMediaId` | 固定 `L"戏音"` | — |
| `DisplayUpdater.Type` | `MediaPlaybackType::Music` | — |
| `DisplayUpdater.Thumbnail` | 见第 8 节 | 无封面 → 不设置（清除） |

- 更新流程（切歌时）：
  1. `syncSmtc()` 检测 `v.current.id` / `cover` / `title` / `artist` / `album` / `duration` 变化，递增 `smtcSerial`；
  2. `SmtcManager::setMetadata(meta)`：`DisplayUpdater.ClearAll()` → `AppMediaId(L"戏音")` → `Type(Music)` → 设置 `Title/Artist/AlbumArtist/AlbumTitle` → `Thumbnail(nullptr)`（清除旧封面）→ `Update()`；
  3. 启动 `prepareSmtcArtwork(v.current, serial)`（异步）；
  4. 封面结果到达：仅当 `serial == 当前 serial` 且非空 → `DisplayUpdater.Thumbnail(ref)` → `Update()`。
- 未切歌但字段变化（例如元数据延迟到达）：`smtcMetaKey` 记录 `id|title|artist|album|cover`，变化时重新 `setMetadata` 并触发封面任务（若 cover 变化）。
- 无当前曲目（`v.queueIndex<0` 或队列为空）：`DisplayUpdater.ClearAll()` + `Update()`，`PlaybackStatus(Stopped)`，`IsEnabled(true)` 保持（系统显示会话但不显示歌曲）；或根据实测在无曲目时 `IsEnabled(false)`（见“待实测项”）。
- 不记录标题/歌手/专辑到日志（遵守 `diag.hpp` 注释：不发送上游 body/URL/token/用户 ID/标题/搜索词/错误文本）；日志只记录数值：`smtc_init`（0/1）、`smtc_init_fail`（HRESULT）、`smtc_state`（枚举）、`smtc_art_fail`（0/1）。

## 8. 封面资源处理说明

### 8.1 数据获取（复用现有缓存，不重复下载）

- 封面来源与现有播放页一致：
  - `v.current.cover` 为空 → 无封面；
  - `local:` 前缀 → 路径 `cover.substr(6)`（UTF-8），worker 中 `localmusic::thumbnail(wide(path), 256)`（Shell 缩略图，现有 Covers 已在 MTA 线程使用）；
  - `https://...` 在线封面 → 使用与播放页相同的 URL 变体规则：若 URL 包含 `.music.126.net/`，追加 `?param=800y800`（或 `&param=800y800`）；否则使用原 URL。**与 `Covers::loader` 的 `playback-art:` 分支一致**，因此：
    - 播放页已加载过该封面 → `CoverDiskCache::get` 命中磁盘缓存（0 网络请求）；
    - 播放页尚未加载 → `CoverDiskCache::get` 下载一次并写入缓存，播放页之后直接命中；
    - 同一 URL 正在被 `Covers` 下载 → `CoverDiskCache::active_` in-flight 合并，只下载一次。
  - `demo:` 前缀（仅 `--demo`，不初始化 SMTC）→ 不处理。
- 网络回调沿用现有 `coverRaw(coverSession, *coverStop, url)`（`main.cpp:189-215`）：HTTPS、host 允许 `.music.126.net` / `.126.net`、6 秒超时、4 MiB 上限；不新增网络代码。
- 复用 `coverDisk`（`std::shared_ptr<CoverDiskCache>`）、`coverHttp`（`std::shared_ptr<Http>`）、`coverStop`（`std::shared_ptr<std::atomic_bool>`）的值拷贝；worker 任务不捕获 `App*`。

### 8.2 解码、缩放与编码（worker 线程，WIC 同步）

- `decodeImageRgba(bytes, 256, rgba, w, h)`：
  - 复制现有 `decode()` 逻辑（`main.cpp:161-183`）：WIC 解码、`IWICBitmapScaler` 缩到最长边 256（保持比例）、`IWICFormatConverter` 转 `GUID_WICPixelFormat32bppRGBA`；
  - 限制：输入 ≤ 4 MiB、源图 ≤ 4000×4000、≤ 3200 万像素（与现有 `decode` 一致）。
- `encodePngRgba(rgba, w, h, png)`：
  - `CLSID_WICImagingFactory` → `CreateStream`（`CreateStreamOnHGlobal(nullptr, TRUE, &stream)`）→ `CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)` → `Initialize(stream, WICBitmapEncoderNoCache)` → `CreateNewFrame` → `SetSize(w,h)` → `SetPixelFormat(GUID_WICPixelFormat32bppRGBA)` → `WritePixels(h, stride=w*4, size, rgba)` → `Commit`；
  - 从 HGLOBAL 读回字节（`GlobalLock`/`GlobalSize`），得到 PNG 字节（通常 < 100 KiB）。
- 本地封面：`localmusic::thumbnail` 返回 RGBA（已是 256 尺寸）→ 直接 `encodePngRgba`。

### 8.3 WinRT 流创建（worker 线程，MTA）

- `makeSmtcThumbnailFromPng(png)`（在 MTA worker 调用）：
  ```cpp
  using namespace winrt::Windows::Storage::Streams;
  InMemoryRandomAccessStream stream;
  DataWriter writer(stream.GetOutputStreamAt(0));
  writer.WriteBytes(png);
  writer.StoreAsync().get();      // MTA 线程阻塞等待，安全
  writer.FlushAsync().get();
  stream.Seek(0);
  auto ref = RandomAccessStreamReference::CreateFromStream(stream);
  return std::make_shared<SmtcThumbnail>(ref); // pimpl 持有 agile 对象
  ```
  > 在 UI STA 线程**禁止**调用 `.get()`；所有上述操作都在 worker 线程完成。`RandomAccessStreamReference`/`InMemoryRandomAccessStream` 为 agile 对象，可在 UI 线程赋给 `DisplayUpdater.Thumbnail()`。
  > 实施时先用最小编译单元验证 `DataWriter::StoreAsync().get()` 在 MTA 线程与 `CreateFromStream` 的可用性；如遇到 C++/WinRT 投影差异，可改用 `IRandomAccessStream::WriteAsync` 或 `CreateRandomAccessStreamOverStream`（`shcore.h`）方案，但不改变“worker 创建、UI 只赋值”的边界。

### 8.4 防乱序与失败处理

- 每次切歌/封面变化：`serial = ++smtcSerial`；`prepareSmtcArtwork` 捕获 `(Track 值拷贝, serial, coverDisk, coverHttp, coverStop)`，不捕获 `App*`。
- `App` 只保留一个 `fSmtcArt` future（新任务替换旧 future；旧任务仍会在 worker 中完成，但结果写入旧 packaged_task 的共享状态，主线程不再读取；`coverStop`/缓存锁保证安全）。
- `App::update()` 收割 `fSmtcArt`：
  - 若 `serial != smtcSerial` → 丢弃；
  - 若结果为空（下载/解码/编码失败）→ `setThumbnail(nullptr, serial)`（清除旧缩略图），不重试网络（`CoverDiskCache` 已有 30 秒失败冷却），不影响播放；
  - 成功 → `setThumbnail(thumb, serial)`。
- 切歌时 `setMetadata` 已先 `ClearAll()` + `Thumbnail(nullptr)`，所以旧封面不会残留；新封面到达前的窗口期显示“歌曲信息 + 无封面”，符合要求。
- 封面任务只在切歌/封面变化时启动一次；播放中不重复请求。

## 9. 时间轴同步说明

- 数据来源：`v.position`（秒，来自 `AudioStatus::position` 或 `act("seek")` 立即写入）与 `v.duration`（秒，`Track.duration` 或 `AudioStatus::duration`）。
- 更新条件：
  - **立即更新**（`smtcTimelineDirty=true`）：切歌、播放状态变化（Playing/Paused/Changing/Stopped）、用户 Seek（`act("seek")`）、系统 Seek 处理完成、播放恢复、`v.duration` 变化；
  - **低频更新**：仅 `v.playing`（Playing）时每 ~1000ms 更新一次（`smtcTimelineDue(nowMs, lastMs, dirty)`）；暂停/停止时不周期更新（位置不变，状态变化时已更新一次）。
- 时间轴字段：
  - `StartTime = 0`；
  - `EndTime = duration > 0 ? duration : 0`；
  - `MinSeekTime = 0`；
  - `MaxSeekTime = duration > 0 ? duration : 0`；
  - `Position = clamp(position, 0, duration>0?duration:0)`；
  - 单位：`std::chrono::duration_cast<winrt::Windows::Foundation::TimeSpan>(std::chrono::duration<double>(seconds))`（100ns）。
- 未知时长/不可 Seek：
  - `duration <= 0` 或 `!v.seekingEnabled`：时间轴按不可拖动处理——`duration<=0` 时全部置 0（切歌时必须调用一次以清除旧歌进度条）；`!v.seekingEnabled` 且 `duration>0` 时 `MinSeekTime=MaxSeekTime=Position`（进度条显示但不可拖动），并忽略 Seek 事件；
  - Seek 事件在主线程再次检查 `v.seekingEnabled && v.duration > 0`，否则忽略。
- 系统 Seek 请求转换：
  - `PlaybackPositionChangeRequested` 回调读取 `RequestedPlaybackPosition()`（100ns）→ `seconds = count / 10'000'000.0`；
  - 入队 `SmtcCommand{Seek, serial=当前原子 serial, positionSeconds}`；
  - 主线程 `drainSmtcCommands()` 校验 `serial == smtcSerial`、`v.seekingEnabled`、`duration>0`，clamp 到 `[0, duration]`，调用 `app.act({"seek","",-1,seconds})`（复用现有 seek 分支：设置 `v.position`、`listenSync.noteSeek`、`audio->seek` 或 `resumePosition`）；
  - 不直接操作 `IMFMediaEngine`。
- 暂停时：`AudioStatus::position` 保持当前值；恢复时立即更新一次并继续 1 秒节流。
- 不每帧更新：`syncSmtc()` 只在上述条件满足时调用 `setTimeline`；`setTimeline` 内部可再做“与上次发送值相同则跳过”的比较（`lastPos/lastDur/lastSeekable`）。

## 10. 播放状态映射

| 条件（优先级从上到下） | `SmtcPlayback` | `MediaPlaybackStatus` | 说明 |
|---|---|---|---|
| 无当前曲目（`v.queueIndex<0` 或队列空） | `Stopped` | `Stopped` | 清空元数据 |
| `v.buffering`（Opening/Buffering，或 `start()` 后等待播放地址） | `Changing` | `Changing` | 缓冲/加载，不显示为正常播放 |
| `v.playing`（`AudioState::Playing && !fadingOut`） | `Playing` | `Playing` | 正常播放 |
| 有曲目且 `v.error` 非空，或音频 `Idle/Ended/Error` | `Stopped` | `Stopped` | 播放失败/播放结束/停止 |
| 有曲目且（`AudioState::Paused` 或 `fadingOut`） | `Paused` | `Paused` | 暂停淡出中按用户意图显示 Paused |
| 其他（有曲目但未播放，如 `start(idx, autoplay=false)`） | `Paused` | `Paused` | 待播放 |

- 纯函数 `mapSmtcPlayback(hasTrack, playing, buffering, stopped, error)` 用于离线测试；`App::syncSmtc()` 负责从现有状态计算输入（`hasTrack = queueIndex 有效`、`playing = v.playing`、`buffering = v.buffering`、`stopped = (audio status 为 Idle/Ended/Error) || !v.error.empty()`、`error = !v.error.empty()`；具体实现时以 `audio->status()` 与 `v.*` 组合，保持与 `App::update` 的 `v.playing/v.buffering` 完全一致）。
- `Error` → `Stopped`；保留当前元数据；用户按 Play 走现有 `toggle` 分支重试（`audioGen==0` → `start(queueIndex)`）。
- `Ended` 且队列末尾无下一首（`step` 返回）→ `Stopped`；`Ended` 后自动切歌 → 新曲目 `Changing/Playing`。
- `fadingOut`（暂停淡出 750ms）→ `Paused`，避免系统显示 Playing 但即将暂停。
- 只在映射值变化时调用 `smtc.setPlayback()`，避免每帧 WinRT 调用。

## 11. 后台播放与系统托盘

- SMTC 对象不依赖窗口可见性、不依赖 D3D11；窗口隐藏/最小化/被全屏遮挡时：
  - `App::update(true)` 继续执行（`main.cpp:3372`），`sync()` 与 `syncSmtc()` 继续同步状态/时间轴；
  - 主循环 `MsgWaitForMultipleObjects` 仍处理窗口消息（`QS_ALLINPUT`），`PostMessageW(WM_APP+0x58)` 会唤醒并处理 SMTC 命令；
  - 现有音频 `wakeEvent` 在后台每 ~500ms 触发（`audio.cpp:420-447`），支撑 1 秒时间轴更新；
  - 不新增 timer、不新增常驻线程、不要求渲染循环运行；
  - `suspendGraphics()` 释放 D3D11/封面 GPU 纹理不影响 SMTC（SMTC 只持有 `RandomAccessStreamReference` 与 WinRT 对象，不持有 D3D 资源）。
- 切歌（包括托盘面板/热键/SMTC 触发）后：`syncSmtc()` 更新元数据并启动封面任务；封面任务走 `CoverDiskCache`，不依赖 `Covers.admit()`（后台不 admit）。
- 托盘图标/托盘面板/桌面歌词逻辑不改；隐藏窗口不销毁 SMTC 会话。
- 退出：见 4.2；`shutdown()` 后系统不再显示该会话。

## 12. 设置与兼容性

- 设置项：设置 → 播放 → **系统媒体控制**（默认开启）。
  - `Appearance::systemMediaControl`（注册表 `SystemMediaControl` DWORD，默认 1）；
  - `ViewState::systemMediaControl`（默认 true）；
  - `settings_ui.inc` 的“播放”分组 `toggle("settings-system-media", ...)`；
  - `App::act` 切换：写 `appearance` + `markAppearance()`；调用 `setSystemMediaEnabled(v.systemMediaControl)`：
    - 开启：若 SMTC 对象未创建且 `!sample`，`initialize(hwnd)`；成功则 `IsEnabled(true)` + 立即 `syncSmtc()` 全量刷新（元数据/状态/能力/时间轴），并停用热键回退；失败则保持热键回退并记录日志；
    - 关闭：`setEnabled(false)`（注销事件可选，保留对象或 `shutdown()`；建议 `shutdown()` 释放对象，重新开启时重新 `initialize`），恢复 `registerMediaHotkeys(hwnd)` 与 `taskbarMedia.appCommandEnabled(true)`；
  - 设置持久化沿用现有 `Appearance::read/save`；
  - 初始化失败（`RoGetActivationFactory`/`GetForWindow`/WinRT 异常）不抛出到 `wWinMain`，不影响播放；记录 `smtc_init_fail` 数值日志。
- 兼容性核对：
  - **最低 Windows 版本**：不提高（项目已要求 Windows 10/11；SMTC 桌面互操作要求 Windows 10 1607+，失败时自动回退）；
  - **Windows SDK**：仍为 10.0.26100.0，不修改 CMake 的 SDK 配置；
  - **C++/WinRT**：使用 SDK 自带头文件，不新增 NuGet/包；
  - **打包/非打包**：非打包 Win32 使用 `ISystemMediaTransportControlsInterop::GetForWindow`，无需包标识；
  - **COM/线程**：不修改 `CoInitializeEx`；主线程 STA、worker MTA；
  - **CMake**：仅增加源文件与测试目标，不新增第三方库；`windowsapp`/`runtimeobject`/`windowscodecs`/`ole32` 已链接。
- 设置页布局变化：新增一行会使其后的设置项下移约 62px；实施时运行 `music_settings_ui`（`main.cpp:3503` 固定坐标）并视需要调整测试坐标/顺序，把新开关放在“播放”组末尾。

## 13. 线程与生命周期安全

| 对象/资源 | 归属线程 | 创建/销毁 | 安全约束 |
|---|---|---|---|
| `SystemMediaTransportControls` / `DisplayUpdater` / `MusicDisplayProperties` / `TimelineProperties` | UI 线程（STA） | `initialize()` 创建；`shutdown()` 释放 | 只在 UI 线程调用；`try/catch(winrt::hresult_error)` 包裹 |
| `ButtonPressed` / `PlaybackPositionChangeRequested` 事件 token | UI 线程注册/注销 | `initialize()` 注册；`shutdown()` 注销 | 注销后不再有新回调；回调只读值参数 |
| 命令队列（`std::mutex` + `std::deque<SmtcCommand>`，容量 32） | 系统线程写；UI 线程读 | `SmtcManager::Impl` 成员 | 满时丢弃最旧；`takeCommand` 仅 UI 线程 |
| `SmtcThumbnail`（`RandomAccessStreamReference`） | MTA worker 创建；UI 线程使用/释放 | `makeSmtcThumbnailFromPng` 创建；`shared_ptr` 引用计数 | agile 对象；UI 线程不阻塞等待异步；析构在 UI 线程安全 |
| 封面任务（`Worker` + `SharedPool` 3 线程） | MTA worker | `smtcArtWorker.post(...)` | 只捕获值拷贝 + `shared_ptr`（`coverDisk`/`coverHttp`/`coverStop`）；不捕获 `App*`；`~App()` 先 `shutdownSystemMedia()`，`coverStop=true` |
| `App` / `AudioPlayer` / 队列 | UI 线程（`AudioPlayer` 内部 Mailbox 加锁） | 现有生命周期 | SMTC 不直接调用 `AudioPlayer`；命令经 `App` |
| 窗口句柄 `HWND` | UI 线程创建/销毁 | `CreateWindowExW` / `DestroyWindow` | 回调只保存 `HWND` 值用于 `PostMessageW`；窗口销毁后失败无害 |

- `SmtcManager` 析构/`shutdown()` 幂等；`available()` 在 `shutdown` 后返回 false；后续 `setMetadata/setThumbnail/setPlayback/setTimeline/setCapabilities` 为 no-op。
- `WM_ENDSESSION`（关机/注销）不强制拦截：进程退出后系统自动清理媒体会话；正常退出路径显式 `shutdown()`。
- 异常边界：`initialize`、`set*`、`shutdown` 内部捕获 `winrt::hresult_error` 与 `std::exception`，记录数值日志，不让异常穿过 `App::update` / `wWinMain`。

## 14. 性能约束对照

| 要求 | 方案 |
|---|---|
| 不创建额外常驻高频线程 | 复用 `SharedPool` 既有 3 个 MTA 线程（`Worker` 只是队列）；SMTC 事件用系统线程池回调，不新建线程 |
| 不影响现有音频线程 | SMTC 不接触 `AudioPlayer`/`IMFMediaEngine`；命令经 `App` 异步调用现有接口 |
| 不在音频线程执行 WinRT 初始化/元数据操作 | 音频线程完全不涉及 WinRT/SMTC |
| 不在 UI 主线程执行耗时封面解码 | WIC 解码/缩放/PNG 编码在 worker；WinRT 流写入在 MTA worker；UI 只做同步属性赋值 |
| SMTC 更新事件驱动 | `App::update()` 检测状态变化后更新；只在变化时调用 `setMetadata/setPlayback/setCapabilities` |
| 时间轴低频更新 | 1 秒节流 + 状态/切歌/Seek 立即更新；`setTimeline` 内部去重 |
| 封面使用现有缓存 | `CoverDiskCache::get` + 同一 800 变体 URL；in-flight 合并；不新增网络请求 |
| 后台无操作不轮询 | 不新增 timer/线程；依赖现有 `MsgWaitForMultipleObjects` + 音频 `wakeEvent` |
| 不影响 D3D11 资源释放 | SMTC 不持有 D3D 资源；`suspendGraphics()`/`releaseGpu()` 不变 |

## 15. 实施步骤（收到“开始实施”后）

1. **建立基线**：确认当前 `git status` 干净；运行一次现有 `ctest`（或至少 `music_audio_local`、`music_settings_ui`、`music_self-test`）记录基线；记录 `戏音.exe` 是否在运行。
2. **新增 `src/smtc.hpp` / `src/smtc.cpp`**：
   - 先实现纯逻辑函数与 WIC `encodePngRgba`/`decodeImageRgba`；
   - 实现 `SmtcManager::Impl`：`RoGetActivationFactory` + `ISystemMediaTransportControlsInterop::GetForWindow`；事件注册/注销；命令队列 + `PostMessageW(WM_APP+0x58)`；`set*` 同步 API；`shutdown`；异常捕获与数值日志。
   - 实现 `makeSmtcThumbnailFromPng`（MTA worker）。
3. **新增 `tests/smtc_logic_test.cpp` 并接入 CMake**：纯逻辑 + WIC 编解码回环；先编译运行该测试。
4. **接入 `App`（main.cpp）**：
   - 成员与 `initSystemMedia/shutdownSystemMedia/syncSmtc/drainSmtcCommands/handleSmtcCommand/requestPlayState/requestStop/mediaCapabilities/prepareSmtcArtwork`；
   - `act` 新增 `settings-system-media`、`stop`；`toggle` 改调 `requestPlayState`；`seek` 置 dirty；
   - `update()` 末尾 `syncSmtc()`；`~App()` 开头 `shutdownSystemMedia()`；
   - `wWinMain`：移除 3141 的 `registerMediaHotkeys(hwnd)`；`app.mainWindow=hwnd` 后 `if(!sample) app.initSystemMedia()`；主循环每轮 `drainSmtcCommands()`；`updateTaskbar` 改用 `mediaCapabilities()`；
   - 接入封面任务（`smtcArtWorker` + `fSmtcArt`），复用 `coverDisk`/`coverHttp`/`coverStop` 与现有 URL 规则。
5. **`taskbar_media.hpp`**：`appCommandEnabled` 条件化 `WM_APPCOMMAND`；更新注释；确认 `offlineTest()` 静态断言仍通过。
6. **设置**：`appearance.hpp`、`view.hpp`、`settings_ui.inc`、`act` 分支；运行 `music_settings_ui` 并处理布局坐标。
7. **构建**：用现有工具链（`.tooling/build_stage2.cmd` 或等价的 vcvars64 + cmake/ninja 命令）构建 Release；修复 `/W4` 警告（项目把警告视为质量要求，不引入新警告）。
8. **测试**：运行全部相关 ctest（至少 `music_smtc_logic`、`music_audio_local`、`music_settings_ui`、`music_self-test`、`music_tray_window`、`music_cover_disk_cache`）；按第 16 节手动验证系统集成场景。
9. **交付**：更新 `docs/smtc_results.md`（编译结果、测试结果、未解决兼容性问题）；更新 README；报告修改文件清单、架构说明、API 使用说明、命令映射表、元数据/封面/时间轴/线程安全说明。不执行 Git Commit/Push（除非用户明确要求）。

## 16. 测试计划

### 16.1 离线测试（实施阶段实际运行）

| 测试 | 内容 | 预期 |
|---|---|---|
| `music_smtc_logic`（新增） | 状态映射（有/无曲目、Playing、Buffering、Paused、fadingOut、Ended、Error）；Seek serial 过滤；时间轴 1 秒节流与 dirty 立即更新；标题/歌手/专辑空值归一化；PNG 编解码回环（WIC，输入 4×4 纯色 RGBA → 编码 → 解码比对）；网易 URL 800 变体规则（若提取为共享函数） | 全部通过 |
| `music_audio_local` | 现有音频本地播放/暂停/Seek/结束行为不被改动 | 通过 |
| `music_settings_ui` | 设置页新增开关后的布局与交互 | 通过（必要时调整固定坐标） |
| `music_self-test` | 现有业务 fixture | 通过 |
| `music_cover_disk_cache` / `music_tray_window` | 缓存与托盘窗口不受影响 | 通过 |
| 编译 | Release 构建无错误、不新增 `/W4` 警告 | 通过 |

> 离线测试不启动真实 SMTC 会话（`--self-test`/`--demo` 路径 `sample=true` 不初始化 SMTC）；系统集成测试需手动执行。

### 16.2 系统集成手动测试矩阵（实施阶段在 Windows 11 上实际执行并记录结果）

| 编号 | 场景 | 预期结果 | 检查点 |
|---|---|---|---|
| S1 | 启动播放器并播放一首歌 | Windows 识别媒体会话 | Windows 11 音量面板/快速设置媒体卡片出现“戏音”与歌曲信息 |
| S2 | 播放歌曲 | 系统显示 Playing | 媒体卡片显示暂停图标/播放中状态 |
| S3 | 暂停歌曲 | 系统显示 Paused | 媒体卡片显示播放图标 |
| S4 | 系统点击播放 | 播放器开始播放 | 界面与音频恢复；状态回到 Playing |
| S5 | 系统点击暂停 | 播放器暂停 | 音频淡出暂停；状态 Paused |
| S6 | 系统点击下一首 | 正常切换歌曲 | 队列索引前进；元数据/封面更新 |
| S7 | 系统点击上一首 | 正常切换歌曲/回到开头 | 与现有 `step(-1)` 行为一致 |
| S8 | 歌曲切换 | 标题/歌手/专辑正确更新 | 无 null/异常占位符 |
| S9 | 歌曲切换 | 封面正确更新 | 新歌封面显示；旧封面不残留 |
| S10 | 暂停后恢复 | 系统状态正确同步 | Playing/Paused 图标与时间轴一致 |
| S11 | 拖动系统进度条 | 尽可能正确跳转 | 播放器位置跳转；不可 seek 流忽略 |
| S12 | 播放过程中最小化 | SMTC 仍有效 | 媒体卡片可控；状态/进度继续更新 |
| S13 | 隐藏到系统托盘 | 媒体控制仍有效 | 托盘隐藏后媒体键/卡片可控；切歌元数据更新 |
| S14 | 全屏播放 | 不影响 SMTC | 全屏播放时媒体键/卡片正常 |
| S15 | 退出程序 | 正确清理媒体会话 | 媒体卡片消失；无残留“戏音”会话 |
| S16 | 快速连续切歌 | 不出现旧歌曲信息/旧封面 | 最终元数据与当前歌曲一致 |
| S17 | 网络封面加载失败 | 播放功能不受影响 | 无封面但歌曲信息/控制正常 |
| S18 | 键盘多媒体键（播放/暂停/上一首/下一首） | 只执行一次操作 | 不出现重复切歌/暂停又播放 |
| S19 | 耳机媒体按键（若可用） | 正常控制 | 同上 |
| S20 | 关闭“系统媒体控制”设置 → 重启应用 | 设置持久化；系统不显示戏音会话；热键回退可用 | 注册表 `SystemMediaControl=0`；媒体键仍可用（回退） |
| S21 | 重新开启设置 | SMTC 重新初始化并显示当前状态/元数据 | 无需重启 |
| S22 | `--start-hidden` 后台启动 | 播放时系统识别会话；无窗口渲染依赖 | 媒体卡片可控 |

- 测试前关闭浏览器/其他音乐播放器的媒体会话，避免媒体键路由歧义；
- 记录每个场景的实际结果（通过/失败/阻塞原因），未实际运行的项明确标注“未运行”；
- Windows 10 环境如可用，补测 S1–S10；不可用则在交付中注明。

## 17. 风险与缓解（实施关注点）

1. **STA 异步死锁**：流写入/编码异步操作只在 MTA worker；UI 线程只做同步调用。
2. **事件回调线程**：只入队 + `PostMessageW`；不访问 App/audio；所有 WinRT 对象操作回 UI 线程。
3. **媒体键重复**：SMTC 可用时禁用 `RegisterHotKey` 与 `WM_APPCOMMAND` 媒体分支；关闭/失败时回退。
4. **旧封面/旧 Seek**：serial 校验 + 切歌先清除缩略图；只保留最新封面任务结果。
5. **后台封面**：不依赖 `Covers.admit`/GPU；复用 `CoverDiskCache` + WIC + 现有 worker 池。
6. **重复下载**：同一 800 变体 URL + `CoverDiskCache::get` in-flight 合并。
7. **设置页测试坐标**：新增一行导致纵向位移，实施时运行 `music_settings_ui` 并调整。
8. **Stop 语义**：现有播放器无 Stop 动作；本方案映射为“停止音频、位置归零、保留队列/当前曲目，Play 时重新开始”；如用户希望不启用 Stop 按钮或改为其他行为，需在实施前确认。
9. **WinRT 投影成员差异**：`AlbumTitle`/`ClearAll`/`UpdateTimelineProperties`/`PlaybackPositionChangeRequested` 等以实际 SDK 头文件为准；缺失时用扩展接口或省略可选能力。已核实 SMTC 无 `IsSeekEnabled` 属性，不调用。
10. **应用退出/系统关机**：正常退出显式 `shutdown()`；`WM_ENDSESSION` 由系统清理；回调只持有 HWND 值。
11. **无曲目时的会话可见性**：`IsEnabled(true)` + `ClearAll()` 时 Windows 是否显示空会话需实测；若不显示，不影响播放时显示（S1 验证）。

## 18. 等待用户确认的事项

请明确回复 **`开始实施`** 后执行。实施前请确认以下默认决策（如无异议按默认执行）：

1. **Stop 语义**：默认映射为“停止音频、位置归零、保留队列/当前曲目，再按播放从头开始”；是否同意？如希望不启用 Stop 按钮，请说明。
2. **设置开关**：默认新增“设置 → 播放 → 系统媒体控制”开关（默认开启、注册表持久化）；是否同意？
3. **媒体键职责**：默认 SMTC 可用时停用 `RegisterHotKey` 与 `WM_APPCOMMAND` 媒体键处理，仅作回退；是否同意？
4. **新增测试目标**：默认新增 `music_smtc_logic` ctest；是否同意？
5. **实施期操作**：实施时需要结束当前正在运行的 `戏音.exe`（PID 3224）并用现有工具链重新构建/运行；是否允许？不执行 Git Commit/Push。
6. **系统集成测试**：S1–S22 需要在本机 Windows 11 上手动点击音量面板/媒体键/耳机按键；请确认可以执行，或指明只做离线构建与单元测试。

## 19. 实施后交付清单（第十阶段）

1. 修改文件清单（新增/修改/未改）；
2. SMTC 接入架构说明（含与 `App`/`AudioPlayer` 的边界）；
3. Windows API 使用说明（`ISystemMediaTransportControlsInterop::GetForWindow`、`SystemMediaTransportControls`、`DisplayUpdater`、`TimelineProperties`、事件）；
4. 媒体命令映射表（Play/Pause/Stop/Previous/Next/Seek 与现有动作）；
5. 元数据同步说明（字段来源、空值处理、切歌流程）；
6. 封面资源处理说明（缓存复用、URL 变体、WIC 编码、serial 防乱序、后台不依赖 GPU）；
7. 时间轴同步说明（1 秒节流、立即更新时机、100ns 单位、未知时长/不可 Seek）；
8. 线程与生命周期安全说明（STA/MTA、事件回调、对象释放、退出顺序）；
9. 编译结果（实际命令与输出摘要）；
10. 实际测试结果（离线 ctest 与 S1–S22 手动结果；未运行项明确标注）；
11. 未解决的兼容性问题（如有）。

---

**本阶段只读调查已完成，业务代码未修改。请回复 `开始实施` 后进入第三阶段开发。**

---

## 实施记录（2026-12-25）

用户回复“开始实施”后已完成第三、四阶段开发与验收，实际实现、编译结果、ctest 与系统集成测试结果见 [`docs/smtc_results.md`](smtc_results.md)。与本文档计划的差异：

- `App::act("toggle")` 保留原逻辑，未改调 `requestPlayState`；SMTC 的 Play/Pause 使用独立的幂等 `requestPlayState(bool)`，避免改变缓冲中 `playRequested` 的切换语义。
- 设置开关通过 `App::systemMediaModeChanged` 回调在 `wWinMain` 中统一处理热键/`WM_APPCOMMAND` 注册与注销；关闭时先 `shutdownSystemMedia()` 再恢复热键回退。
- `requestStop()` 调用 `settleListen("ui")` 后 `audio->stop()`，保留队列与当前曲目，位置归零；再次 Play 从 0 秒重新开始（已实测）。
- SDK 无 `IsSeekEnabled` 属性，Seek 可拖动范围通过 `MinSeekTime/MaxSeekTime` 控制。
- 新增 `music_smtc_logic` 离线测试（含 WIC PNG 编解码回环与 MTA WinRT 流创建）。
- `--backdrop-settings-interaction-test` 因设置页新增一行调整了“到播放页预览”的点击坐标 `(1030,618)` → `(1030,680)`，并将 117 失败码拆分为 201–209。
- 构建注意：修改 `settings_ui.inc` 后需 `touch view.cpp` 或 clean 重建（Ninja 未捕获中文 `/showIncludes` 前缀）。

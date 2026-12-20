# CaesarMusic 架构分析（阶段一：源码审计）

> 审计对象：`CaesarMusic/` @ `1b776f8ee349a5c16af31eddac02575b0c808b9f`（tag `v0.1.1`，2026-12-18）
> 依赖对象：`CaesarUI/` @ `5e62d6dded8ead3f815f9617e6029244b483c1fd`
> 审计性质：**只读分析**。未修改 CaesarMusic / CaesarUI 源码，未进入业务移植。
> 文档日期：2026-12-19

## 1. 结论摘要

1. CaesarMusic 是 **单进程、原生 C++20 + Win32 + Direct3D 11 + Dear ImGui（CaesarUI）** 桌面客户端，无 Electron / CEF / Qt / WebView2 / Node.js 运行时。
2. 代码量约 **15,005 行 / 35 个文件**（`src/`，约 807 KB），集中在 `view.cpp`（3,168 行）、`provider.cpp`（3,100 行）、`main.cpp`（2,738 行）。
3. 业务与 UI 已有一层事实上的解耦：UI 层 `view.cpp` **不包含任何 `Provider` 或 `provider.hpp` 引用**，只消费 `ViewState` 快照并产出 `ViewAction` 动作；`main.cpp` 的 `App` 控制器负责把动作翻译成 `Provider` 调用。
4. 但 `Provider` 是 **QQ 音乐强绑定** 的：`provider.hpp` 的 `Track` / `Playlist` / `CatalogDetail` / `Comment` 以 QQ `MID`、`encUin`、musicu 网关语义为中心，`provider.cpp` 直接写死腾讯域名、QQ 扫码登录、DPAPI + Windows 凭据管理器存储。
5. 现有"Provider 接口"**并非可插拔抽象**：`App` 直接持有 `std::shared_ptr<Provider>` 并调用众多 QQ 专属方法（`purchasedSongs`、`personalFM`、`chartTracks`、`albumDetail(mid)` 等），没有 `IMusicProvider` 抽象基类。需要在保留 UI 契约的前提下抽取接口并实现 `NeteaseMusicProvider`。
6. 编译基线未能在本机完成：当前环境缺少 MSVC、Windows SDK、CMake、Ninja，因此本阶段**没有实测 Release 体积与运行期内存/CPU/GPU 数据**，性能章节给出的是源码推导的基线测试方案与目标，不伪造结果。
7. 许可证：CaesarMusic、CaesarUI、Dear ImGui 均为 **MIT**；项目只引用 Lilt、qq-music-api 作为协议/交互参考，未复制其代码（需在移植时继续保证不复制第三方源码/资源）。品牌资源（图标、wordmark）与 QQ 业务文案需替换。

## 2. 仓库与构建体系

### 2.1 目录结构（实际）

```text
CaesarMusic/
├── CMakeLists.txt            # 唯一构建入口（CMake ≥ 3.22, C++20）
├── LICENSE                   # MIT (c) 2026 Caesar-SDK
├── README.md
├── assets/
│   ├── CaesarMusic.ico       # PNG-backed icon group, iconId=101
│   └── music_icon.rc
├── docs/screenshots/          # 6 张界面截图
├── src/                       # 35 文件，15,005 行
│   ├── main.cpp               # WinMain + App 控制器 + Gpu + Covers + FontPlan + 自测
│   ├── view.cpp / view.hpp    # ImGui 页面渲染（ViewState → ViewAction）
│   ├── provider.cpp/.hpp      # QQ 音乐协议、登录、解析、播放地址（含内嵌 .inc）
│   ├── provider_playlist.inc  # 歌单写操作（被 provider.cpp #include）
│   ├── audio.cpp/.hpp         # Windows Media Foundation (IMFMediaEngine) 音频
│   ├── music_quality.hpp      # 音质档位与 resolve() 降档逻辑（QQ 命名）
│   ├── cover_variants.hpp     # QQ 封面 URL 改写（T002R500 → R800）
│   ├── cover_disk_cache.hpp   # 磁盘 LRU（压缩响应缓存，默认 128 MiB/1024）
│   ├── system_fonts.cpp/.hpp  # DirectWrite 字体枚举与本地字体加载（64 MiB 上限）
│   ├── desktop_lyrics.cpp/.hpp# 独立桌面歌词分层窗口
│   ├── tray_window.hpp / tray_panel.cpp/.hpp # 托盘与托盘快捷面板
│   ├── taskbar_media.hpp      # 任务栏缩略图按钮（ITaskbarList3）
│   ├── appearance.hpp         # 外观/圆角/字体/缓存设置持久化（注册表）
│   ├── glass_profile.hpp / glass_factory.inc # 液态玻璃 18 角色 2 主题参数
│   ├── ambient_renderer.hpp / ambient_frame.hpp # 环境背景 D3D11 全屏三角形
│   ├── glass_lab.hpp          # 玻璃参数调试实验室（F8）
│   ├── chrome.hpp             # 自绘标题栏点击测试
│   ├── app_peak.hpp           # 音频峰值能量（波形进度条用）
│   ├── diag.hpp               # 轻量事件日志（仅数字，不记录敏感数据）
│   ├── wallpaper.hpp          # 壁纸/缓存目录文件选择对话框
│   ├── music_icon.hpp         # 品牌 Mark 图标纹理加载
│   ├── brand_wordmark_data.hpp# wordmark 像素数据
│   ├── dream_backdrop.inc     # 预设背景数据
│   ├── playlist_ui.inc / settings_ui.inc # 页面渲染片段
│   └── ...
├── tests/                     # 4 个独立测试 .cpp，共 494 行
├── tools/                     # NSIS 安装脚本、图标/wordmark 生成、视觉冒烟
└── .github/workflows/release.yml # windows-latest CI，Release + NSIS
```

### 2.2 构建方式与依赖

- **CMake**：`cmake_minimum_required(VERSION 3.22)`，`project(CaesarMusic VERSION 0.1.1 LANGUAGES CXX)`。
- **强制依赖**：相邻目录 `../CaesarUI`（或 `-DCAESARUI_SOURCE_DIR=<path>`），`add_subdirectory` 后链接 `CaesarUI::DX11`。
- **编译选项**：MSVC `/W4 /EHsc`，`UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN`，C++20。
- **系统库**：`d3d11 dwmapi dxgi dwrite windowscodecs winhttp crypt32 bcrypt shell32 advapi32 ole32 mfplat mfuuid oleaut32 shlwapi windowsapp runtimeobject gdiplus gdi32 user32 comctl32 comdlg32`。
- **CaesarUI 传递依赖**：`imgui`（内置 Dear ImGui 1.91.9 源文件）、`d3d11 d3dcompiler dcomp dwmapi`。
- **JSON**：`provider.cpp` 使用 WinRT `Windows.Data.Json`（`winrt/Windows.Data.Json.h`，`RoInitialize` + `windowsapp.lib`）。**不是自研 JSON 解析器**。
- **网络**：WinHTTP（`winhttp.h`）。`provider.cpp` 的 `request()` 每次调用新建 WinHTTP 会话（`WinHttpOpen` → Connect → OpenRequest → Send → Receive → Close），主动禁用自动 Cookie / 重定向 / 认证。图片另有一条 `coverRaw()` 通道（共享 WinHTTP 会话，仅允许固定 HTTPS 封面域名，6 秒总超时，4 MiB 上限）。
- **图标资源**：MSVC + Ninja 时直接调用 `rc.exe` 生成 `music_icon.res`；其它生成器走普通 `.rc` 源文件的 `OBJECT_DEPENDS`。
- **字形预扫描**：CMake 在配置期读取 `view.cpp`、`main.cpp`、`provider.cpp`、`settings_ui.inc`、`playlist_ui.inc` 中的非 ASCII 字符生成 `music_glyphs.inc`，作为运行时基础图集字符集。
- **测试注册**：`enable_testing()` + 32 个 `ctest` 用例，其中绝大多数是 `CaesarMusic --*-interaction-test` 的 UI 自测（无真实网络，使用 demo/夹具数据），另有 `music_tray_window`、`music_system_fonts`、`music_cover_disk_cache`、`music_audio_local` 四个独立可执行测试。
- **CI**：`windows-latest` + `ilammy/msvc-dev-cmd@v1` + Ninja（缺失时 `choco install ninja`）+ NSIS；跑 4 个 core 测试；产出 `CaesarMusic-<tag>-Setup-x64.exe`，安装时携带 5 个 VC++ x64 CRT DLL（`msvcp140.dll`、`msvcp140_atomic_wait.dll`、`vcruntime140.dll`、`vcruntime140_1.dll`、`vcruntime140_threads.dll`）。

### 2.3 本机环境核查（实测）

| 项目 | 结果 |
|---|---|
| 工作区 | `D:\网易云音乐\vode`，空目录，非 Git 仓库 |
| git | 2.56.0.windows.4 可用 |
| CMake | PATH 中不存在 |
| Ninja | PATH 中不存在 |
| MSVC (`cl`) | 不存在 |
| `vswhere.exe` | 无 Visual Studio / Build Tools 安装 |
| Windows Kits | 无 `C:\Program Files (x86)\Windows Kits\10\Include` |
| 包管理器 | 仅 winget 可用（choco/scoop 未发现） |
| OS | Windows 11 Home China 10.0.26300，16 GB RAM |
| CPU | AMD Ryzen 7 8845H（8C/16T） |
| GPU | AMD Radeon 780M + NVIDIA GeForce RTX 4060 Laptop |

**结论**：当前机器可以 git clone 源码并做静态审计，但无法在本阶段编译原版 Release 或采集真实性能数据。按用户要求，本阶段不安装全局依赖、不改系统环境；编译与基线测量应在获得授权并具备 VS 2022 + Windows SDK + CMake + Ninja 的环境（或 CI）后进行。

## 3. 进程与线程模型

### 3.1 进程模型

- 单一 `CaesarMusic.exe`，入口 `wWinMain`（`src/main.cpp:2297`）。
- 无独立后台服务、无本地 Node 进程（仅 Provider 的 `baseUrl` 默认指向 `http://127.0.0.1:3200` 的文件级兼容端点，用于无登录的推荐/旧搜索/歌词兜底；默认路径下大量功能直接访问腾讯网关，不依赖本地 Node）。
- 启动时创建 Win32 窗口 → D3D11 设备 + 2 缓冲 FlipDiscard 交换链 → ImGui 上下文/后端 → `TrayWindow` → `TrayPanel`（懒创建）→ `AudioPlayer` 等工作线程 → `App` 启动异步账号/推荐拉取。

### 3.2 线程清单（源码事实）

| 线程 | 来源 | 职责 |
|---|---|---|
| UI / 渲染线程 | `wWinMain` 主循环 | 消息泵、ImGui 构建、D3D11 提交、`App::update()` 轮询 future、`AudioPlayer` 状态读取 |
| `AudioPlayer` 工作线程 | `audio.cpp:444-454`（`std::thread worker{run, box}`） | `CoInitializeEx(COINIT_MULTITHREADED)` + `MFStartup`，创建 `IMFMediaEngine`，消费邮箱命令，状态回写 |
| 3 × 图片 Worker | `Covers::workers`（`cover_load` 线程池，`main.cpp:279`） | 图片下载/解码/缩略图缩放/取色；最多 3 个并发 |
| `App::worker` | `main.cpp:578` | 推荐等通用阻塞任务（`recommend()`） |
| `App::cacheWorker` | `main.cpp:579` | 封面磁盘缓存 usage/configure/clear/changeDirectory |
| `App::fontCatalogWorker` | `main.cpp:580` | DirectWrite 系统字体枚举 |
| `App::mediaWorker` | `main.cpp:588` | `Provider::playStream()`（获取播放地址） |
| `App::accountWorker` | `main.cpp:589` | 账号刷新、登录轮询、退出 |
| `App::searchWorker` / `likesWorker` / `lyricWorker` | `main.cpp:590-591` | 搜索、喜欢列表、歌词 |
| `App::ownPlaylistWorker` / `savedPlaylistWorker` / `playlistTrackWorker` / `commentWorker` / `likeWriteWorker` / `chartWorker` / `discoverWorker` | `main.cpp:592` | 歌单读取/写操作、评论、榜单、发现 |
| `App::interludeWorker` | `main.cpp:604` | 间奏热评 |
| `App::wallpaperWorker` | `main.cpp:608` | 壁纸图片读取/解码 |
| `App::albumsWorker` / `artistsWorker` / `catalogWorker` / `purchasesWorker` / `artistAlbumsWorker` | `main.cpp:613` | 分类搜索、专辑/歌手详情、已购 |
| `App::radioWorker` | `main.cpp:627` | 私人电台补队列 |
| `App::playlistEditWorker` | `main.cpp:635` | 歌单增删改（独立单线程避免并发写） |
| 桌面歌词分层窗口 | `desktop_lyrics.cpp`（独立 HWND） | 独立更新，未启用时不创建/不刷新 |
| 托盘面板浮窗 | `tray_panel.cpp` | 独立 HWND，打开时每帧刷新，隐藏时停止 |

> 注：`App` 按功能域声明了 **24 个 `Worker` 实例**（`worker/cacheWorker/fontCatalogWorker/mediaWorker/accountWorker/searchWorker/likesWorker/lyricWorker/ownPlaylistWorker/savedPlaylistWorker/playlistTrackWorker/commentWorker/likeWriteWorker/chartWorker/discoverWorker/interludeWorker/wallpaperWorker/albumsWorker/artistsWorker/catalogWorker/purchasesWorker/artistAlbumsWorker/radioWorker/playlistEditWorker`，每个 `Worker` 构造即启动一个 `std::thread`），外加 3 个图片 Worker、1 个音频线程；另可能有桌面歌词/托盘面板窗口线程（系统 UI 线程）与 Media Foundation 内部工作队列。这是当前设计里 **线程/栈内存占用的主要来源**。Windows 默认线程栈 1 MiB 保留（提交按需），24+ 个线程本身不是 20 MiB 提交内存，但会增加工作集、句柄与调度开销，属于后续"线程池化"的首要优化对象（见 `performance_analysis.md`）。

### 3.3 事件驱动与轮询

- 主循环 `for(int frame=0; !done; frame++)`（`main.cpp:2513`）：
  - 每帧 `PeekMessageW(...PM_REMOVE)` 清空消息队列；处理 `WM_QUIT`、F8 玻璃实验室、`Lab` 按键。
  - 消费 `TaskbarMedia::take()`、`TrayPanel::takeAction()`。
  - 可见窗口：`GetClientRect` → `gpu.resize()` → `app.update()` → 字体变更检测 → `gpu.prepareWallpaper()` → 注册玻璃 lens/composite 回调 → `ImGui_ImplDX11_NewFrame` / `Win32_NewFrame` → `DrawView(v)` → `gpu.finish()` → `gpu.swap->Present(1, 0)`。
  - **隐藏/最小化**：不进入渲染路径；`MsgWaitForMultipleObjects(0, nullptr, FALSE, waitMs, QS_ALLINPUT)`，`waitMs = 100`（无桌面歌词/托盘面板）或 `40`（有二者之一）。8 秒后调用 `gpu.releaseIdleGlass()`。
  - `App::update(hidden)` 在每次循环中轮询所有 `std::future` 的 `wait_for(0)`，有结果则 `sync()` 重建 `ViewState`；账号登录期间每 1.8 秒轮询一次二维码状态。
  - `App` 每 12 秒保存一次 `Pref`（队列/进度/音量）到 `%LOCALAPPDATA%\CaesarMusic\player-v1.txt`；外观设置 300ms 防抖写注册表 `HKCU\Software\CaesarMusic\Appearance`。

## 4. 模块分层与依赖方向

```text
┌────────────────────────────── UI 渲染层 ──────────────────────────────┐
│ view.cpp (DrawView) + playlist_ui.inc + settings_ui.inc               │
│  输入: const ViewState&（纯快照）输出: ViewAction（字符串动作）      │
│  依赖: imgui, CaesarUI 头文件, 无 provider.hpp 依赖                   │
└───────────────────────────────▲───────────────────────────────────────┘
                                │ ViewState / ViewAction
┌───────────────────────────────┴───────────────────────────────────────┐
│ App 控制器 (main.cpp)                                                  │
│  - 维护 ViewState、队列、历史、断点续播、播放请求 generation           │
│  - 通过 24 个 Worker 线程异步调用 Provider                           │
│  - 持有 AudioPlayer / Covers / CoverDiskCache / Tray / DesktopLyrics  │
└───────┬──────────────────────────────┬────────────────────────────────┘
        │ Provider (阻塞)              │ AudioPlayer / Covers
┌───────▼────────────────┐    ┌────────▼───────────────────────────────┐
│ 数据适配层 provider.cpp │    │ 音频播放层 audio.cpp                  │
│  - 登录/续期/凭证        │    │  - IMFMediaEngine 独立线程 + 邮箱命令  │
│  - RPC/旧 CGI/HTTP 解析  │    │  - 增益/平衡/淡入淡出/续播 seek       │
│  - Track/Playlist/...   │    └────────────────────────────────────────┘
│  - Windows.Data.Json    │    ┌────────────────────────────────────────┐
└───────┬─────────────────┘    │ 缓存/渲染支撑                          │
        │ WinHTTP              │  Covers(内存 LRU, 3 线程) +            │
┌───────▼─────────────────┐    │  CoverDiskCache(磁盘 LRU) +           │
│ 网络层 (WinHTTP)        │    │  system_fonts(DirectWrite 缓存) +     │
│ provider.cpp request()  │    │  Gpu/ice_glass/AmbientRenderer +      │
│ + main.cpp coverRaw()   │    │  chrome/tray/taskbar/desktop_lyrics   │
└─────────────────────────┘    └────────────────────────────────────────┘
```

### 4.1 UI 层事实

- `ViewState`（`view.hpp:40-125`）是 UI 的唯一输入：推荐/喜欢/搜索结果/队列/歌词/歌单/评论/当前曲目/用户/状态/错误/加载态/进度/音量/音质档位/缓存信息/字体/玻璃参数/壁纸等，以及若干 `std::function` 回调（纹理请求、玻璃注册/合成、环境绘制、滚动观察、壁纸亮度采样）和裸 `ImFont*`。
- `ViewAction`（`view.hpp:140-145`）是 UI 的唯一输出：`type/text/index/value/target/track`，全部由 `App::act()` 解释。动作类型包括 `play/enqueue/play-next/like/search/search-albums/search-artists/open-artist/open-album/open-chart/open-playlist/open-discovery-playlist/personal-fm/purchased/toggle/prev/next/login/cancel-login/logout/refresh/shuffle/repeat/seek/volume/...`。
- UI 层仍然包含 **QQ 业务词汇**：
  - `view.cpp:402` "正在同步到 QQ 音乐…"
  - `view.cpp:1070/1076/1549/1602/1609/2963-2979` 登录/账号/收藏文案
  - `view.cpp:2769-2848` 歌曲右键菜单：用 `m.id` 校验 64 字符 MID，构造 `https://y.qq.com/n/ryqq/songDetail/<mid>` 分享链接；`albumMid/artistMid` 决定"查看专辑/查看歌手"是否出现
  - `view.hpp` 的 `ViewPlaylist` 有 `chart/discovery/album/artist/personalFm/purchased` 标志，`ViewTrack` 有 `albumMid/artistMid` 字段
  - `view.cpp` 的 `Page` 枚举包含 `Purchases`（已购音乐）、`Radio`（私人电台）等 QQ 业务页面
- 这些是替换为网易云业务时 **必须清理或重新映射** 的 UI 耦合点。

### 4.2 控制器层事实（`App`，`main.cpp:558-1608`）

- 状态：`ViewState v`、`Pref pref`（本地播放状态文件）、`Appearance appearance`（注册表）、`recommendations/likes/results/queue/playlistTracks` 等 `std::vector<Track>`、`history`、`likedIds`（`unordered_set`）、`provider`、`audio`、`covers`、`coverDisk`、`coverHttp`、`worker` 系列、`f*` futures、`paletteCover/lastCoverPalette` 等。
- 异步模式：`worker.post([p]{ return p->xxx(); })` 返回 `std::future<T>`；每帧 `receive(f, onOk, onErr)` 检查 `wait_for(0)`；用 `++request` generation 丢弃过期播放结果；搜索用 `cancelSearch` 共享原子计数丢弃过期结果。
- 播放链：`App::start(idx)` → `audio.stop()` → `mediaWorker.post([p,t,gen,wanted]{ p->playStream(t, wanted); })` + `lyricWorker.post(...)` → `receive(fMedia)` 校验 URL 前缀（`https://`/`http://`）→ `audio.open(url, playRequested, gainDb, peak, startPos)`。`App` 会把 `Track.gainDb`/`Track.peak`（QQ 响度）直接传给 `AudioPlayer`。
- 断点续播：`Pref` 保存队列前 500 首 + 当前索引/位置/音量/随机/循环；启动时若 `pref.index` 有效则 `restorePending=true`、`resumePosition=pref.position`；播放时作为 `startPosition` 传入 `audio.open()`。
- 离线演示：`--demo` 走 `demo=true` 分支，`provider=nullptr`，使用内置 6 首 demo 曲目、模拟歌单/评论/歌词，用于无账号截图与 UI 自测。
- 自测：`--self-test` 跑 `parseLrc/decode/ProviderFixtureTests/cover_variant::offlineTest` 与 `App` 的离线动作闭环；CMake 注册了大量 `--*-interaction-test` 自测。

### 4.3 Provider 层事实（`provider.cpp` / `provider_playlist.inc`）

- 类 `Provider`（`provider.hpp:46-98`）持 `std::shared_ptr<State>`，拷贝共享登录状态；所有公开方法均为 **同步阻塞**，注释要求调用方在 UI 线程外分发。异常通过 `std::runtime_error` 抛出，错误字符串为中文展示文案。
- `State`（`provider.cpp:2061-2153`）：`api`（默认兼容端点）、`session`、`challenge`（二维码 qrsig）、`revision`、`accountGen`、`sessionVersion`、`refreshMutex`、`likeWrite`、`playlistWrite`、`stop` 原子标志；`snapshotRaw()` 懒加载 `loadSession()`；`current()` 在会话过期时用 refreshKey/refreshToken 自动 `renew()`；`checkAccount()` 在请求前后校验账号未切换；`rpcRetry()` 在凭证被拒时强制续期并重试一次。
- **登录**：`beginLogin()` 请求 `https://xui.ptlogin2.qq.com/ssl/ptqrshow?...` 得到 PNG 二维码 + `qrsig` Cookie；`pollLogin()` 轮询 `ptqrlogin`，状态 66/67/65/0（`statusFields` 解析 `ptuiCB(...)`），成功后 `exchangeLogin` 走 `graph.qq.com/oauth2.0/login_jump` → `authorize` → `y.qq.com/portal/wx_redirect.html` → `ssl.ptlogin2.graph.qq.com/check_sig` → musicu 登录换取 `musickey` 等；`refreshSession()` 用 refreshKey/refreshToken 调 musicu 续期。`cancelLogin()` 递增 revision 并清空 challenge；`logout()` 清状态并 `CredDeleteW`。
- **凭证存储**：`saveSession()` 序列化会话 JSON → `CryptProtectData`（DPAPI，`CRYPTPROTECT_UI_FORBIDDEN`）→ `CredWriteW` 写入 `CRED_TYPE_GENERIC`、`CRED_PERSIST_LOCAL_MACHINE`、目标名 `CaesarMusic/QQMusic/session-v1`；超限时降级去掉头像重试。`loadSession()` 反向 `CredReadW` + `CryptUnprotectData`。明文序列化缓冲在栈上 `SecureZeroMemory`；QR challenge 与 QQ 登录 Cookie 不持久化、不传 UI。
- **业务接口**（`Provider` 公开方法）：
  - 账号：`account/refreshAccountProfile/beginLogin/pollLogin/cancelLogin/cancelPending/logout`
  - 首页：`recommend()`（登录走 musicu `uniform_get_Dissinfo dirid=202`；未登录走本地兼容 `/getRecommend` + `/getSongListDetail`）
  - 榜单/发现：`charts()`（musicu 榜单目录，过滤 `10005` 类型）、`chartTracks(id)`、`discoverPlaylists()`（musicu 广场信息流）
  - 搜索：`search()`（默认端点走 `searchCatalog`：musicu 网关 + `c.y.qq.com` 旧 CGI；其它 baseUrl 走 `/getSearchByKey`）、`searchAlbums()`、`searchArtists()`（均走 `c.y.qq.com/soso/fcgi-bin/client_search_cp`）
  - 专辑/歌手：`albumDetail(mid)`（`c.y.qq.com/v8/fcg-bin/fcg_v8_album_info_cp.fcg`）、`artistDetail(mid)`、`artistAlbums(mid)`（musicu `music.musichall.AlbumInfo` 等）
  - 我的音乐：`liked()`（musicu `CgiGetDiss dirid=201` 分页，100/页，上限 100000）、`setLiked(track,bool)`（musicu 心形 RPC）、`createdPlaylists()`/`savedPlaylists()`（`PlaylistBaseRead`/`PlaylistFavRead` + 旧 `qzone` CGI）、`createPlaylist/renamePlaylist/deletePlaylist/addToPlaylist/removeFromPlaylist/unfavoritePlaylist`（`provider_playlist.inc`，写后回读校验 + 互斥锁）
  - 播放：`playStream(track, preferred)`（4 档 `standard/exhigh/lossless/hires`，`playback_quality::resolve()` 逐档降级；登录走 musicu `UrlGetVkey`/`CgiGetVkey` + `authorizedUrl()`；未登录走 `/getMusicPlay?songmid=...&quality=128`；Hi-Res 额外抓取文件前 64 KiB 校验 FLAC STREAMINFO）、`playUrl(track)`（等价 `standard`）
  - 歌词：`lyric(track)`（优先本地兼容 `/getLyric?isFormat=0`；登录态成功或本地失败/返回非逐行 LRC 时走 `c.y.qq.com/lyric/.../fcg_query_lyric_new.fcg`，含 base64/压缩/转义解析 `parseLyrics`）
  - 评论：`comments(track, cursor)`（musicu 评论 RPC，游标不透明 JSON 含 `TotalVer` 防串歌；首页含热门评论）
  - 其它：`personalFM()`（15 首批次）、`purchasedSongs()`、`purchasedAlbums()`（QQ 已购，需登录）
- 请求安全策略：`request()` 手动禁 Cookie/重定向/认证；对固定腾讯 HTTPS 域名才允许带登录 Cookie/Referer；`artwork()` 只接受 HTTPS 且主机为 `qpic.y.qq.com/y.qq.com/gtimg.cn/qlogo.cn` 白名单；`authorizedUrl()` 只信任明确签发给当前会话/歌曲的 `purl`；`coverRaw()` 只允许 `y.gtimg.cn/qpic.y.qq.com/y.qq.com/qlogo.cn/*.gtimg.cn/*.qlogo.cn`，端口 443，禁重定向；`validStream()` 拒绝含 `\0`、非 http(s) 的 URL。
- **内嵌夹具自测**：`provider.cpp:2494-3099` 的 `ProviderFixtureTests()` 使用合成 JSON 与假 `Send` 回调，覆盖解析、账号切换、登录跳转白名单、歌单写操作、评论游标等，不访问网络。

### 4.4 音频层事实（`audio.cpp`）

- `AudioPlayer` pimpl；构造即启动 `std::thread worker{run, box}`，线程内 `CoInitializeEx(MT)` + `MFStartup(MF_VERSION)`，`CoCreateInstance(CLSID_MFMediaEngineClassFactory)`，创建 `IMFMediaEngine`（`MF_MEDIA_ENGINE_AUDIOONLY`）。
- 命令通过 `Mailbox`（mutex + condition_variable + `Request` + `dirty`）送达；`Request` 字段：`generation/stop/source/play/seek/volume/playbackFade/gainDb/peak/balanceMode`。`open()` 返回递增 generation，`stop()` 立即失效旧事件。
- 状态机：`Idle → Opening → Buffering → Playing/Paused → Ended/Error`；`AudioStatus` 返回 `position/duration/volume/seekable/fadingOut/outputVolume/error/errorCode/generation`（不含 URL）。
- 增益：`trackGain(gainDb, peak, mode)` 依 `volumeBalance` 模式（0 关 / 1 安静 / 2 标准 / 3 高音量）计算线性增益；`applyGain()` 用 `IMFMediaEngine::SetVolume`。暂停/恢复/退出有 750ms/500ms 淡入淡出（8ms 步进）；`setPlaybackFade(false)` 关闭。
- 续播 seek：`open(..., startPosition)` 先设初始位置，等待 `HAVE_CURRENT_DATA`（或 metadata 后 400ms 宽限）再 `SetCurrentTime`，避免 HTTP 字节流初始 probe 中途 seek 触发 `E_ABORT`；若仍遇 `E_ABORT` 会重新 `load()` 一次。
- 缓冲/打开超时 25s；网络/解码/格式/加密错误映射为中文文案（`errorMessage`）。音频线程在播放/打开/缓冲或正在淡入淡出时每 8/30ms 唤醒一次，空闲时 `wait` 阻塞（事件驱动）。

### 4.5 缓存与渲染层事实

- **内存封面缓存 `Covers`（`main.cpp:260-449`）**：
  - 两级：`thumb`（192px，`get()` 默认 `pixels <= 203.5`）与 `large`（480px，`pixels > 203.5`）；播放页 `playback()` 额外使用 `playback-art:<url>` 键加载 800×800（`cover_variant::playbackSide`），若当前曲目是 QQ T002 规范 URL 会改写为 `R800x800M000`，否则回退原 URL。
  - 预算：`softBytes = 20 MiB`、`hardBytes = 40 MiB`、`idleBytes = 8 MiB`；`trim(target, keep)` 逐出最久未使用的非 live 纹理；`sweep(idle)` 每 2 秒清理：70 秒不可见释放 SRV；2 分钟不可见且非 live 或 map>260 时擦除条目；隐藏后 2 秒起目标降至 8 MiB。
  - 加载：最多 3 个 Worker，16ms 准入间隔；仅对"当前帧可见且持续显示 ≥55ms"的条目发请求，避免快速滚动堆积；每 URL 每档只允许一个 pending；HD 加载期间保留并显示缩略图（`alternate.srv` 回退）。
  - 纹理：`D3D11_USAGE_IMMUTABLE` + `R8G8B8A8_UNORM`，`bytes = w*h*4` 计入预算；上传在 UI 线程，解码/缩放/取色在工作线程。
  - 主色调：`albumPalette()` 在 24 个色相 bin 中加权投票，取主/次色。
- **磁盘封面缓存 `CoverDiskCache`（`cover_disk_cache.hpp`）**：
  - 缓存压缩响应（不是 RGBA），同 URL 的 thumb/large/playback 共享一份原图。
  - 限额：默认 128 MiB / 1024 条；新鲜期 7 天、最长 30 天、失败冷却 30 秒；请求去重（in-flight `Flight` 共享）且不持锁 fetch。
  - 目录：默认 `%LOCALAPPDATA%\CaesarMusic\...`（由 `coverCacheBase` 覆盖），可用设置改为本机普通文件夹；`changeDirectory` 校验安全路径并回滚失败变更。
  - 读：按哈希键 + 大小/时间校验；命中新鲜直接返回；过期则重新抓取并保留 stale 离线兜底；非图片前缀直接拒绝。
- **GPU 渲染 `Gpu`（`main.cpp:1619-1936`）**：
  - `D3D11CreateDeviceAndSwapChain`（HARDWARE，或 `--warp` 用 WARP）；`DXGI_SWAP_EFFECT_FLIP_DISCARD`，2 缓冲，`R8G8B8A8_UNORM`。
  - 玻璃：`ice_glass::dx11::Renderer` 一次性初始化；离屏 `stage` 场景目标为 **窗口分辨率 1/2**（`sceneW=W/2, sceneH=H/2`），承载 `DrawBackdrop`（无壁纸时，仅主题或强调色变化时重绘）或壁纸纹理（预设程序化背景或本地图片 1/2 分辨率上传）；最终 `glass.Draw()` 用 scene SRV 对全屏 `rtv` 做一次 blit + 对每个 `Lens` 做裁剪后的折射镜头绘制（单个 command list，状态恢复）。
  - 局部玻璃：`addGlassJob()` 生成 `GlassJob`（最多 24 个/帧），由 ImGui draw callback 触发 `drawGlassJob()`：先 `CopySubresourceRegion` 把交换链目标上 lens 周围（含 guard 边界）拷贝到全分辨率 `compositeSource`（惰性创建），再 `glass.Draw()` 单 lens 绘制。
  - 环境背景：`AmbientRenderer` 单个全屏三角形 PS（HLSL 内嵌，`D3DCompile` 一次），由 `ViewState::drawAmbient` 回调在 ImGui draw list 中触发。
  - 壁纸亮度：`cacheWallpaperLuma()` 将壁纸纹理拷到 staging 读回，采样 48×27 = 1296 格亮度，供 UI 文字对比度保护；仅在壁纸变化时做一次。
  - 字体：`FontPlan` 每次重建 `io.Fonts->Clear()` + `AddFontFromMemoryTTF`（本地系统字体数据缓存 `fontSources`），由 ImGui DX11 后端重建纹理图集；构建后 `io.Fonts->ClearTexData/ClearInputData()` 释放 CPU 端字形数据。
  - 最小化/托盘：`releaseIdleGlass()` 仅释放 `compositeSrv/compositeSource/wallpaperSrv` 并重置 `wallpaperId`，**不释放** `stage/source` 场景目标和 24 个 `GlassJob` 缓冲（较小但可优化）。
- **桌面歌词**：独立分层窗口（`UpdateLayeredWindow`），`DesktopLyrics::update(frame)` 仅在歌词内容变化时更新。
- **托盘窗口/面板**：`TrayWindow` 仅 `Shell_NotifyIconW` + 菜单；`TrayPanel` 是独立浮窗，`visible()` 时才每帧刷新。

## 5. QQ 音乐业务耦合清单

### 5.1 强耦合（协议/数据模型层）

| 位置 | 内容 |
|---|---|
| `provider.hpp` | `Track.id`（QQ MID）、`Track.media`（media MID）、`Track.songId`（数字评论 ID）、`Track.gainDb/peak`（QQ 响度）、`albumMid/artistMid`；`Playlist.id`（歌单 disstid 或榜单 topId、专辑/歌手 MID）；`CommentPage.next`（QQ 游标）；所有方法命名与语义 |
| `provider.cpp` | 腾讯全部域名与接口（`u.y.qq.com/cgi-bin/musicu.fcg`、`api.tencentmusic.com/tme/trpc/proxy`、`graph.qq.com/oauth2.0/login_jump`、`xui.ptlogin2.qq.com/ssl/ptqrshow|ptqrlogin`、`ssl.ptlogin2.graph.qq.com/check_sig`、`y.qq.com/portal/wx_redirect.html`、`c.y.qq.com/...`、`y.gtimg.cn`、`qpic.y.qq.com`、`isure.stream.qqmusic.qq.com`、`qlogo.cn`）；`Device` 合成 Android 参数、`QimeiRequest` 签名；`Session`（musickey/encUin/openid/refresh_key 等）；`rpc()`/`authenticatedComm()`/`rpcRetry()`；各解析函数（`parseTrack/parseSearch/parseRecommend/recommend/playlist/song comments/catalog/purchased/...`）；`music_quality::formats`（M500/M800/F000/RS01） |
| `provider_playlist.inc` | QQ 歌单模块名（`music.musicasset.PlaylistBaseRead/Write`、`PlaylistDetailWrite`、`PlaylistFavWrite`）与 `GetPlaylistByUin/CgiGetPlaylistFavInfo/CgiGetDiss` 等调用；`editableDirectory` 的 `dirId 1..199` 约束 |
| `music_quality.hpp` | 档位键 `standard/exhigh/lossless/hires` 与 QQ 文件前缀 `M500/M800/F000/RS01`；`rendition()` 文件名规则；`flacLevel()` STREAMINFO 检测 |
| `cover_variants.hpp` | `https://y.gtimg.cn/music/photo_new/T002` 前缀与 `R90x90...R500x500M000` 改写规则 |
| `main.cpp` | 默认 `base="http://127.0.0.1:3200"`；`App` 调用的 QQ 专属方法；`coverRaw()` 封面域名白名单（QQ）；`Covers::loader` 里 QQ 封面 `playbackUrl`；`app_settings.hpp` 的 `playbackQualityKeys` |
| `audio.hpp/.cpp` | 注释与参数 `gainDb/peak` 标注 "QQ per-track loudness"；`trackGain` 的语义来自 QQ `volume.gain/peak` |
| `music_icon.hpp` / `brand_wordmark_data.hpp` / `dream_backdrop.inc` | 品牌图标/wordmark 数据（QQ 业务无关，但"CaesarMusic"品牌需替换为网易云音乐产品品牌） |

### 5.2 弱耦合（UI 文案/页面结构）

- `view.cpp` / `view.hpp`：QQ 登录与账号文案、分享链接 `y.qq.com/n/ryqq/songDetail/<mid>`、`albumMid/artistMid` 菜单判断、`Page::Purchases`（已购）与 `Page::Radio`（私人电台）页面、`ViewPlaylist` 的 `chart/discovery/personalFm/purchased` 语义。
- `settings_ui.inc`：音质选项文案（"标准 128 kbps / 高品质 320 kbps / 无损 FLAC / Hi-Res"）与 QQ 降档提示；缓存档位（0/64/128/256/512 MiB）是通用实现，可复用。
- `tray_window.hpp` / `tray_panel.cpp`：托盘提示"CaesarMusic"、菜单文案；面板内容（封面/标题/播放控制）通用，可复用。
- `desktop_lyrics.cpp`：通用能力，无 QQ 耦合。

### 5.3 可直接继承（与业务无关）

- 全部 UI 渲染与交互框架：`view.cpp`、`playlist_ui.inc`、`settings_ui.inc`（需改文案/音质选项）、`glass_profile.hpp`、`glass_factory.inc`、`chrome.hpp`、`glass_lab.hpp`、`appearance.hpp`。
- 渲染：`ice_glass::dx11::Renderer`（CaesarUI）、`AmbientRenderer`、`Gpu` 的 1/2 分辨率 scene + 逐 lens 合成、壁纸亮度采样、`FontPlan` 动态字形图集、`system_fonts`。
- 缓存：`Covers`（内存 LRU/并发准入/分级）、`CoverDiskCache`（磁盘 LRU/in-flight 去重/目录切换）。
- 音频：`AudioPlayer`（MF 音频线程/邮箱/状态机/淡入淡出/平衡/续播 seek）；`AppPeakMeter`。
- 平台集成：`TrayWindow`、`TrayPanel`、`TaskbarMedia`（任务栏缩略图按钮 + `WM_APPCOMMAND`）、`DesktopLyrics`、`wallpaper` 文件对话框、`diag` 日志。
- 窗口/消息循环：`main.cpp` 的 `wnd`、`PlayerFullscreen`、`FontPlan` 观察逻辑、`App` 的队列/历史/随机/循环/断点续播/状态快照逻辑（需替换 Provider 调用）。

## 6. 可直接复用 / 必须替换 / 需要重新实现

### 6.1 可直接复用的模块（保持代码不变或仅改品牌名/文案）

| 模块 | 文件 | 说明 |
|---|---|---|
| 玻璃渲染与材质系统 | CaesarUI `ui/include/ice_glass/dx11.hpp`、`CaesarMusic/src/glass_profile.hpp`、`glass_factory.inc`、`main.cpp` Gpu 玻璃部分 | MIT，直接链接 CaesarUI::DX11 |
| 封面分级 GPU 缓存 | `main.cpp` `Covers` | 需将 QQ 封面改写钩子抽象为 Provider 提供的 URL 变体函数（或保留通用 `playbackUrl` 钩子） |
| 磁盘封面缓存 | `cover_disk_cache.hpp` | 与业务无关；封面 URL 由 Provider 决定 |
| 音频播放 | `audio.cpp/.hpp` | 与业务无关；`gainDb/peak` 可映射为网易云响度字段或置 0 中性 |
| 系统字体枚举/加载 | `system_fonts.cpp/.hpp` | 直接复用 |
| 托盘/任务栏/桌面歌词 | `tray_window.hpp`、`tray_panel.cpp/.hpp`、`taskbar_media.hpp`、`desktop_lyrics.cpp/.hpp` | 直接复用，仅改产品名 |
| 玻璃实验室/外观设置 | `glass_lab.hpp`、`appearance.hpp`、`chrome.hpp` | 直接复用；注册表键名需改为新产品名 |
| 诊断日志 | `diag.hpp` | 直接复用；日志路径改为新产品 |
| 品牌图标加载框架 | `music_icon.hpp` | 代码可复用，替换 `.ico` 与 `brand_wordmark_data.hpp` 数据 |
| 性能相关测试 | `tests/cover_disk_cache_test.cpp`、`tests/audio_test.cpp`、`tests/system_fonts_test.cpp`、`tests/tray_window_test.cpp` | 直接复用；`--cover-cache-test` 等内嵌自测可复用 |

### 6.2 必须替换的模块

| 模块 | 现状 | 替换目标 |
|---|---|---|
| Provider 实现 | `provider.cpp`、`provider_playlist.inc`（QQ 协议/登录/解析/播放地址/歌词/评论） | 新增 `NeteaseMusicProvider` 实现同一接口；移除/归档旧 QQ 实现（不删除原始仓库，仅在新项目中不编译） |
| JSON 解析 | WinRT `Windows.Data.Json`（`provider.cpp`） | 网易云 JSON 可继续用 WinRT JSON（零新依赖）或原项目若已有更轻解析器；需评估 `windowsapp.lib` 的运行时依赖与 JSON 解析开销 |
| 音质映射 | `music_quality.hpp`（M500/M800/F000/RS01） | 映射网易云音质档位（标准/较高/极高/无损/Hi-Res 等，具体以可用的合法接口能力为准） |
| 封面变体 | `cover_variants.hpp`（T002/R800 改写） | 改为网易云封面 URL 尺寸策略（如 `param=...` 或接口提供多尺寸）；无把握时回退原图 |
| 登录与凭证 | QQ 扫码 + DPAPI + Credential Manager，目标名 `CaesarMusic/QQMusic/session-v1` | 网易云扫码登录 + DPAPI + Credential Manager，新目标名（如 `<Product>/NeteaseMusic/session-v1`）；不得明文保存 Cookie/Token |
| UI 中的 QQ 文案/链接/页面 | `view.cpp` 等 | 替换为网易云音乐产品文案；移除/重映射"已购音乐"等 QQ 专属页面；分享链接改网易云格式 |
| 默认 API 端点与 App 初始化 | `base="http://127.0.0.1:3200"`；`App` 直接 `make_shared<Provider>` | 引入 `IMusicProvider` 与工厂；默认不依赖本地 Node 进程；`--demo` 保留 |
| 品牌 | `CaesarMusic` 名称、图标、wordmark、托盘/安装器/注册表/缓存目录/日志目录 | 新品牌（网易云音乐业务体系）；需注意商标与版权（见 §8） |

### 6.3 需要重新实现的模块

| 模块 | 原因 |
|---|---|
| `IMusicProvider` 抽象与能力接口 | 现 `Provider` 是具体 QQ 类，需抽出纯接口（或按能力拆分的接口），保证 UI/音频不依赖具体协议 |
| `NeteaseMusicProvider` | 网易云登录（含扫码轮询与状态恢复）、加密/签名（若官方接口需要，仅使用合法可用接口）、首页（每日推荐/推荐歌单/私人漫游/新歌速递/排行榜/推荐艺人）、搜索（歌曲/歌手/专辑/歌单/用户，分页+缓存）、歌单/专辑/歌手详情、我的音乐（喜欢/歌单/收藏/最近播放/创建/编辑/收藏）、播放地址解析、歌词（普通/逐字/双语）、评论（歌曲/歌单、热门、分页、点赞）、本地音乐（导入/扫描/元数据/封面） |
| 本地音乐子系统 | 当前 CaesarMusic 只有在线队列 + 本地播放 URL 能力（`AudioPlayer::open` 接受本地路径），没有"本地音乐库/扫描/元数据/封面"业务模块；需新增（可用 Windows Shell 属性系统/WIC 读封面，不引入重量级库） |
| 兼容/离线适配 | `--demo` 可保留；本地 Node `127.0.0.1:3200` 兼容路径不应成为默认依赖，是否保留为可选调试适配器由迁移计划决定 |
| 性能基准工具 | 当前只有内嵌自测和截图测试，无 RAM/GPU/CPU/启动耗时/切页耗时采集脚本；需新增 `tools/perf/`（只读外部测量，不污染产品代码） |

## 7. 第三方组件与许可证清单

| 组件 | 版本/范围 | 许可证 | 位置 | 使用方式/义务 |
|---|---|---|---|---|
| CaesarMusic | `1b776f8`（tag v0.1.1） | MIT（`Copyright (c) 2026 Caesar-SDK`） | `CaesarMusic/LICENSE` | 保留版权与许可声明；分发衍生作品须附 MIT 许可文本 |
| CaesarUI | `5e62d6d`（v0.2.0） | MIT（`Copyright (c) 2026 Caesar-SDK`） | `CaesarUI/LICENSE` | 同上；通过 `CaesarUI::DX11` 链接，使用其 `ice_glass`、ImGui 后端与头文件库 |
| Dear ImGui | 1.91.9 | MIT（`Copyright (c) 2014-2025 Omar Cornut`） | `CaesarUI/third_party/imgui/LICENSE.txt` | 随 CaesarUI 以源码形式引入（`imgui.cpp/draw/widgets/tables` + `backends/imgui_impl_dx11|win32`）；MIT 声明须保留 |
| Windows SDK / D3D11 / D3DCompiler / DWM / DirectWrite / WIC / WinHTTP / Media Foundation / Credential Manager / DPAPI | 系统组件 | Windows SDK 许可 | 宿主提供 | 仅调用系统 API，不随项目分发源码 |
| MSVC C++ 运行库 | VS 2022 x64 | Microsoft Visual C++ Redistributable 许可 | 安装器内嵌 5 个 DLL（CI 中校验 Authenticode 签名并检查 x64） | 再分发需遵守 Microsoft 可再分发代码条款；安装包已做签名校验 |
| NSIS | 3.x（CI 安装） | zlib/libpng 许可 | `tools/CaesarMusic.nsi` | 仅作为构建工具，产物为安装器；不是运行时依赖 |
| Lilt | 参考 | 未在仓库中复制代码 | README 致谢 | 文档声明"整体布局、交互细节、播放体验、登录会话续期机制参考"。迁移时**不得复制**其代码/资源，除非另行确认其许可证并履行 |
| qq-music-api | 参考 | 未在仓库中复制代码 | README 致谢 | 仅接口数据结构/协议字段参考；QQ 业务替换后不再需要 |
| Liquid Glass UI | 视觉参考 | 未分发 React/WebGL 代码 | `CaesarUI/docs/THIRD_PARTY.md` | 仅视觉方向参考 |
| 内置壁纸/预设背景/截图/图标/wordmark | 项目自有 | 随 MIT 项目分发 | `assets/`、`docs/screenshots/`、`brand_wordmark_data.hpp`、`dream_backdrop.inc` | **品牌资源需替换**，不得沿用 "CaesarMusic" 品牌与 QQ 相关素材；截图仅作参考 |
| 网易云音乐接口/内容 | 第三方服务 | 以官方条款为准 | 运行时网络访问 | 只能使用合法可用的授权接口；不得绕过会员、版权、加密保护或伪造数据；用户凭证须安全保存；接口权限不足时如实降级并提示 |

**许可结论**：
- 代码层面（CaesarMusic + CaesarUI + ImGui，MIT）可用于闭源/商业/开源衍生，只需保留版权与许可声明。
- 需新增项目级 `LICENSE`（或 `THIRD_PARTY_NOTICES.md`），列出上述 MIT 组件原文声明。
- 商标/内容风险与代码许可分离：产品名、图标、界面素材、QQ/网易云商标与歌曲/歌词/封面版权归各自权利人；新项目应使用自己的品牌标识与合法内容来源，不复制第三方受版权保护的素材。

## 8. 架构风险与缺口

1. **无编译基线**：本阶段本机缺构建链，无法确认原版 Release 实际 EXE 体积、运行期内存/CPU/GPU 与启动耗时；需要在具备 VS 2022 + Windows SDK + CMake + Ninja 的环境（或 CI）补测，并保留与本机相同设备的对比条件。
2. **线程数量偏多**：`App` 24 个 Worker + 3 图片 Worker + 音频线程；线程栈保留地址空间、句柄与调度开销会拉高 Working Set 和启动成本。迁移时应评估合并为 2~4 个通用线程池（保留"每功能域 latest-only/串行写"语义）。
3. **WinRT JSON 依赖**：`provider.cpp` 依赖 `Windows.Data.Json`（`RoInitialize` + `windowsapp.lib`），会加载 WinRT 运行时组件，且每次 `parse` 构造 `JsonObject` 分配较多；对 30 MB 空闲 RAM 目标有直接影响。需在不引入重量级依赖前提下评估是否换用轻量 JSON 解析（如已有的 `imstb` 风格不可用；需新增 ~1k 行级单头解析器或复用系统 API 的成本对比）。
4. **每请求新建 WinHTTP 会话**：`request()` 每次 `WinHttpOpen` + Connect + Close，增加握手/句柄开销与延迟；迁移后可复用共享会话（注意线程安全与取消语义）。
5. **Provider 同步阻塞 + 大量独立 future**：UI 线程每帧轮询所有 future，接口数量多但均为独立请求无取消令牌（只有全局 `cancelPending` 原子）；迁移时保持"generation/账号版本"语义，避免旧账号数据回写。
6. **UI 文案/页面与 QQ 业务语义耦合**：`view.cpp` 的 QQ 文案、分享链接、`albumMid/artistMid`、`Page::Purchases/Radio` 等必须在迁移时一起改，不能只换 Provider。
7. **平台/API 权限不确定性**：网易云音乐部分接口（私人漫游/FM、评论点赞、部分音质/歌词格式、用户搜索等）可能需登录态、特定客户端版本参数或存在权限限制；实现时必须以**真实可用接口**为准，并在 `api_integration.md` 标注能力矩阵与降级策略，禁止伪造。
8. **本地音乐功能缺失**：当前仓库无本地音乐库/扫描/元数据/封面模块，需新增；需控制范围（仅扫描用户所选目录、不常驻后台、不建重型索引库）。
9. **品牌与素材替换**：`CaesarMusic` 名称散落于 `CMakeLists.txt`、`.rc`、`.nsi`、`appearance.hpp` 注册表键、`prefPath()`、`diag.hpp` 日志目录、`tray_window.hpp`、`taskbar_media` 等；需系统性替换并保留兼容/迁移策略（旧设置是否迁移）。
10. **测试体系**：现有 32 个 ctest 大多依赖 `CaesarMusic.exe --*-interaction-test` 的交互夹具；迁移后需保留这些 UI 自测（确保 ViewState/ViewAction 契约不变），并为网易云 Provider 新增纯解析夹具测试（合成 JSON，不访问网络、不读取真实凭证）。

## 9. 证据索引（关键源码位置）

| 主题 | 位置 |
|---|---|
| Provider 接口 | `CaesarMusic/src/provider.hpp:8-102` |
| App 控制器/状态 | `CaesarMusic/src/main.cpp:558-700` |
| Worker 线程实现 | `CaesarMusic/src/main.cpp:98-111` |
| 内存封面缓存 `Covers` | `CaesarMusic/src/main.cpp:260-449` |
| 内存封面自测（20/40/8 MiB 语义） | `CaesarMusic/src/main.cpp:450-509` |
| 磁盘封面缓存 | `CaesarMusic/src/cover_disk_cache.hpp:25-372` |
| 主消息循环/隐藏降频 | `CaesarMusic/src/main.cpp:2505-2556` |
| 渲染循环/Present(1,0) | `CaesarMusic/src/main.cpp:2563-2726` |
| `Gpu` 初始化/1/2 场景/玻璃合成 | `CaesarMusic/src/main.cpp:1619-1936` |
| `FontPlan` 动态字形图集 | `CaesarMusic/src/main.cpp:2007-2148` |
| 音频播放引擎 | `CaesarMusic/src/audio.cpp:1-522` |
| 音质档位与降档 | `CaesarMusic/src/music_quality.hpp:15-88`、`src/app_settings.hpp:6` |
| QQ 登录/凭证/会话 | `CaesarMusic/src/provider.cpp:389-560,775-865,2061-2259` |
| 播放地址/Hi-Res 校验 | `CaesarMusic/src/provider.cpp:1966-2059,2412-2443` |
| 歌词解析/接口 | `CaesarMusic/src/provider.cpp:1641-1780,2444-2490` |
| 歌单写操作 | `CaesarMusic/src/provider_playlist.inc:1-395` |
| Provider 夹具测试 | `CaesarMusic/src/provider.cpp:2494-3099` |
| 构建/测试注册 | `CaesarMusic/CMakeLists.txt:1-106` |
| 安装脚本 | `CaesarMusic/tools/CaesarMusic.nsi:1-145` |
| CaesarUI 玻璃渲染器 | `CaesarUI/ui/include/ice_glass/dx11.hpp:281-399` |
| CaesarUI ImGui 版本 | `CaesarUI/third_party/imgui/imgui.h:31-32` |
| 第三方许可 | `CaesarUI/docs/THIRD_PARTY.md:1-5`、`CaesarUI/LICENSE`、`CaesarMusic/LICENSE`、`CaesarUI/third_party/imgui/LICENSE.txt` |

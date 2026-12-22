# 戏音

**基于 CaesarMusic（MIT）基础移植的网易云音乐 Windows 原生客户端 · 正式名称：戏音**

> 图标与品牌线稿保持不变。构建产物为 `build\戏音.exe`；工程目录、CMake 目标名（NeteaseMusic）以及注册表、凭据、缓存、日志等内部数据键沿用 `NeteaseMusic`，以保持已有登录、设置、播放队列与缓存兼容。

C++20 · Direct3D 11 · ImGui / CaesarUI · Windows Media Foundation · CMake + Ninja

> 当前状态：**阶段三（网易云音乐业务接入）已完成**。已实现 `NeteaseMusicProvider`（扫码登录与凭证安全存储、首页推荐、搜索、榜单/歌单/专辑/歌手、我的喜欢与歌单管理、播放地址、歌词、评论）与完整 UI 接入；阶段三收尾补齐 **本地音乐**（导入/扫描/元数据/封面/同名歌词/本地曲库）并移除遗留 QQ 适配实现。后续第三/四轮性能优化（前后台双模式、GPU 资源释放、事件驱动音频、按需网络、后台工作集裁剪与降优先级）与 v0.1.4 安装包发布见 `docs/round3_*.md`、`docs/round4_*.md` 与 `docs/性能优化方案.md`。听歌历史/时长同步（`ListenSync`）与听歌统计页见 `docs/listen_sync.md`。
>
> 本项目为非官方个人学习/研究项目，与网易云音乐、腾讯及任何第三方无关联；不提供破解会员、绕过版权限制或付费曲目下载的功能。

## 主要功能

- 原生 C++20 / Win32 / D3D11 / ImGui / Windows Media Foundation 架构，零 Electron / CEF / Qt / WebView2 / Node 运行时。
- 网易云音乐接入：二维码登录（会话 DPAPI + Credential Manager 安全存储）、每日推荐、推荐歌单、榜单、搜索（歌曲/歌手/专辑）、歌单/专辑/歌手详情、我的喜欢、歌单增删改、私人漫游、播放地址（按音质降档）、歌词、评论。
- 听歌历史与时长同步：独立 `ListenSync` 模块基于音频引擎真实播放位置累计（暂停/缓冲/拖动不计时），默认有效播放 ≥90% 才入队；支持 `scrobble_v1`（NCBL 加密上传）与 WebLog（网页接口）双通道、按会话固定通道并可在设置切换，断网/失败持久化重试并按账号隔离。前台「听歌统计」页展示听歌概览（今日播放次数、今日有效播放、今日听歌时长、本周听歌时长）、网易云服务端统计（本周/本月/累计、最近播放、本周排行歌曲）、最近听歌记录（同步状态、进度条、错误详情）与每日统计。本地统计与服务端数据严格区分；接口回执 200 不等于已入账，以服务端数据为准（详见 `docs/listen_sync.md`）。
- **本地音乐**：导入文件或文件夹（MP3/FLAC/WAV/M4A/AAC/OGG/WMA/OPUS），Windows Shell 属性读取标题/歌手/专辑/时长，Shell 缩略图封面，同名 `.lrc` 歌词，本地曲库索引持久化与断点续播；本地曲目不请求在线歌词/红心。
- 液态玻璃材质与折射渲染、跟随封面取色、自定义壁纸；分级封面缓存（内存 LRU + 磁盘 LRU）、3 路图片并发、动态字形图集、离线演示模式 `--demo` 与 UI 交互自测。
- 播放队列、断点续播、双语歌词、桌面歌词、托盘面板、任务栏媒体按钮、全局媒体键、系统字体选择。
- Background-First 前后台双模式：隐藏/最小化/被全屏遮挡时停止 UI 渲染并释放 D3D11 Device 等图形资源，恢复时按需重建；后台低唤醒事件等待。

## 阶段三完成摘要

- `src/netease_provider.cpp/.hpp`、`netease_http.*`、`netease_json.*`、`netease_qr.*`、`netease_weapi.*`：完整网易云 Provider（会话、二维码登录、推荐/榜单/发现/搜索/详情/喜欢/歌单/播放/歌词/评论/电台）。
- `src/main.cpp`、`src/view.cpp`：接入 `IMusicProvider` 工厂；QQ 文案、分享链接与页面语义替换为网易云音乐；隐藏已购音乐入口。
- **本地音乐**：新增 `src/local_music.hpp/.cpp`、`tests/local_music_test.cpp`，`Track`/`ViewTrack` 增加本地标记与路径，`App` 增加本地曲库、导入/扫描 Worker、本地播放分支（直接 `AudioPlayer::open(localPath)`，不请求播放 URL/歌词接口）、本地封面加载（`Covers` 的 `local:` 键走 Shell 缩略图）、队列存档保存 `localPath`。
- **遗留清理**：移除不再参与构建的旧 QQ 适配文件（`provider.cpp/.hpp`、`provider_playlist.inc`，可在 git 历史与上游 CaesarMusic 中追溯）。
- 测试：`ctest` 33 项，32 通过；唯一失败 `music_cover_resize_queue` 为 1536×864 屏幕分辨率限制的既有环境失败。`music_local_music` 覆盖扫描/元数据回退/索引往返/同名歌词/ID 稳定；`music_audio_local` 覆盖本地 WAV 加载、播放、暂停、seek、结束。

## 本地构建与离线体验

### 环境要求
- Windows 10 / 11 (x64)
- Visual Studio 2022（C++ 桌面开发工具链，支持 C++20）
- CMake 3.22+、Ninja
- 相邻目录的 [CaesarUI](https://github.com/Caesar-SDK/CaesarUI) 源码（或通过 `-DCAESARUI_SOURCE_DIR=<path>` 指定路径）

### 构建与测试
在 Visual Studio x64 开发者命令行下执行：

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCAESARUI_SOURCE_DIR=<path-to-CaesarUI>
cmake --build build
ctest --test-dir build --output-on-failure
```

### 离线演示模式
```powershell
.\build\戏音.exe --demo
```

## 目录结构

```text
NeteaseMusic/
├── CMakeLists.txt
├── assets/                   # NeteaseMusic.ico / music_icon.rc（图标保持不变）
├── docs/                     # 架构审计、性能分析、迁移方案、阶段记录与 round3/round4 文档
├── src/
│   ├── main.cpp              # WinMain + App 控制器 + Gpu + Covers + FontPlan
│   ├── view.cpp/.hpp         # ImGui 页面（ViewState → ViewAction）
│   ├── music_provider.hpp    # IMusicProvider 抽象 + 领域模型 + 工厂声明
│   ├── netease_provider.cpp/.hpp # 网易云音乐 Provider
│   ├── netease_http.* / netease_json.* / netease_qr.* / netease_weapi.*
│   ├── local_music.cpp/.hpp  # 本地音乐：扫描/Shell 元数据/封面/歌词/索引
│   ├── listen_sync.cpp/.hpp  # ListenSync：会话采集/统计/待同步队列/服务端数据模型
│   ├── audio.cpp/.hpp        # Windows Media Foundation 音频线程
│   ├── cover_disk_cache.hpp  # 磁盘 LRU
│   ├── ...                   # 其余模块（托盘、桌面歌词、字体、任务栏媒体等）
├── tests/
├── tools/
└── README.md
```

## 开源协议

本项目沿用 [MIT License](LICENSE)（原始版权 `Copyright (c) 2026 Caesar-SDK` 保留）。依赖 CaesarUI（MIT）与 Dear ImGui 1.91.9（MIT）。原项目致谢的 Lilt、qq-music-api 仅作设计/协议参考，未复制其代码；网易云接入只使用合法可用的授权接口，不绕过会员/版权/加密保护。

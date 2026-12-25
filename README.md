# 戏音

**戏音基于 CaesarMusic（MIT）移植的网易云音乐 Windows 原生客户端。**

项目采用 C++20 + Direct3D 11 + ImGui + Windows Media Foundation 构建，完全脱离 Electron、CEF、Qt 或 WebView2 等重型运行时。

产品正式定名为戏音，输出文件为 `build\戏音.exe`；工程目录、CMake 目标名（NeteaseMusic）以及注册表、凭据、缓存和日志键值均沿用 NeteaseMusic，确保旧版用户的登录状态、设置和播放队列无缝继承。

> 声明：本项目为个人学习与技术研究性质的非官方客户端，与网易云音乐、腾讯及任何第三方均无关联。不提供破解会员、绕过版权限制或下载付费曲目的功能。

## 功能特性

- **轻量原生架构**：零第三方 GUI 框架依赖；支持分级封面缓存（内存 + 磁盘 LRU）、3 路图片并发加载、动态字形图集、自定义壁纸及跟随封面取色；内置液态玻璃材质与折射渲染，并提供 `--demo` 离线演示模式与 UI 交互自测。
- **后台极致省电（Background-First）**：窗口隐藏、最小化或被全屏程序遮挡时，主动暂停 UI 渲染并释放 D3D11 Device 等图形资源，后台转为低唤醒事件等待，恢复窗口时按需重建。
- **网易云音乐接入**：支持二维码登录（凭证经 Windows DPAPI 与 Credential Manager 加密存储）、每日推荐、推荐歌单、排行榜、多维度搜索（单曲/歌手/专辑）、详情页、我的喜欢、歌单增删改、私人漫游、按音质自动降档获取播放地址、歌词与评论。
- **精确听歌统计（ListenSync）**：独立模块直接监听音频引擎真实播放位置（暂停、缓冲、拖动均不计入），有效播放 ≥ 90% 自动入队。支持 scrobble_v1（NCBL 加密）与 WebLog 双通道上报（会话内锁定通道，支持设置切换），具备断网持久化重试与账号隔离。前台「听歌统计」页严格区分本地统计与网易云服务端入账数据（接口返回 200 仅代表接收，实际统计以服务端刷新为准，详见 `docs/listen_sync.md`）。
- **本地音乐支持**：支持导入单曲或文件夹（MP3 / FLAC / WAV / M4A / AAC / OGG / WMA / OPUS），通过 Windows Shell 读取音频标签与封面缩略图，自动加载同名 `.lrc` 歌词，支持本地曲库索引持久化与断点续播（本地曲目不发起在线歌词或红心请求）。
- **桌面体验集成**：Windows 系统媒体控制（SMTC，支持系统媒体面板/音量面板/锁屏的歌曲信息与封面、播放/暂停/上一首/下一首/停止/进度拖动、键盘多媒体键与耳机媒体按键）、播放队列、断点续播、双语歌词、独立桌面歌词窗口、系统托盘面板、任务栏媒体控制按钮、全局媒体键回退及系统字体选择。

## 开发进度与测试现状

目前阶段三（网易云音乐核心业务与本地曲库接入）已全部完成，旧版 QQ 音乐适配代码（`provider.cpp/.hpp`、`provider_playlist.inc`）已彻底清理（如需追溯可查看 Git 历史或上游 CaesarMusic 仓库）。

- **核心重构**：实现 NeteaseMusicProvider 及配套的 HTTP、WEAPI 加密、二维码登录与 JSON 解析模块；替换界面文案、分享链接与页面逻辑，隐藏无用的已购音乐入口。
- **本地曲库**：新增 `local_music.cpp/.hpp`，扩展 Track 与 ViewTrack 的本地路径标识，实现独立本地扫描线程与离线播放分支。
- **单元测试**：ctest 共 39 项测试，38 项通过（唯一失败项 `music_cover_resize_queue` 为当前测试机 1536×864 分辨率限制导致的已知环境问题，非代码缺陷）。新增测试已完整覆盖本地扫描、元数据回退、索引序列化、同名歌词匹配及本地 WAV 播放控制。

后续第三、四轮性能优化（前后台双模式、GPU 资源释放、事件驱动音频等）及 v0.1.4 安装包发布记录，详见 `docs/round3_*.md`、`docs/round4_*.md` 与 `docs/性能优化方案.md`。

## 本地构建与运行

### 环境要求

- Windows 10 / 11 (x64)
- Visual Studio 2022（安装 C++ 桌面开发工具链，支持 C++20）
- CMake 3.22+、Ninja
- 位于相邻目录的 [CaesarUI](https://github.com/Caesar-SDK/CaesarUI) 源码（或通过 `-DCAESARUI_SOURCE_DIR=<path>` 指定）

### 编译与测试

在 Visual Studio x64 开发者命令行下运行：

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCAESARUI_SOURCE_DIR=<path-to-CaesarUI>
cmake --build build
ctest --test-dir build --output-on-failure
```

### 离线演示模式

```bash
.\build\戏音.exe --demo
```

## 目录结构

```text
NeteaseMusic/
├── CMakeLists.txt
├── assets/                   # 图标与资源文件（NeteaseMusic.ico / music_icon.rc）
├── docs/                     # 架构设计、性能分析及各阶段文档
├── src/
│   ├── main.cpp              # WinMain 入口、App 控制器、GPU 与封面缓存调度
│   ├── view.cpp/.hpp         # ImGui 页面渲染（ViewState → ViewAction）
│   ├── music_provider.hpp    # IMusicProvider 抽象接口与领域模型
│   ├── netease_provider.*    # 网易云音乐 Provider 核心实现
│   ├── netease_http.* / netease_json.* / netease_qr.* / netease_weapi.*
│   ├── local_music.cpp/.hpp  # 本地扫描、Shell 元数据/封面与索引管理
│   ├── listen_sync.cpp/.hpp  # 听歌时长统计、上报队列与服务端数据模型
│   ├── audio.cpp/.hpp        # Windows Media Foundation 音频线程
│   ├── cover_disk_cache.hpp  # 磁盘 LRU 缓存
│   └── ...                   # 托盘、桌面歌词、字体、任务栏媒体等模块
├── tests/
├── tools/
└── README.md
```

## 开源协议

沿用 MIT License（保留原始版权 Copyright (c) 2026 Caesar-SDK）。依赖 [CaesarUI](https://github.com/Caesar-SDK/CaesarUI)（MIT）与 Dear ImGui 1.91.9（MIT）。原项目致谢的 Lilt、qq-music-api 仅作早期设计与协议参考，未复制任何代码。

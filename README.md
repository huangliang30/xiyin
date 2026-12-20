# 戏音

**基于 CaesarMusic（MIT）基础移植的网易云音乐 Windows 原生客户端 · 正式名称：戏音**

> 图标与品牌线稿保持不变。构建产物为 `build\戏音.exe`；工程目录、CMake 目标名（NeteaseMusic）以及注册表、凭据、缓存、日志等内部数据键沿用 `NeteaseMusic`，以保持已有登录、设置、播放队列与缓存兼容。

C++20 · Direct3D 11 · ImGui / CaesarUI · Windows Media Foundation · CMake + Ninja

> 当前状态：**阶段二（基础移植）**。已完成项目骨架、`IMusicProvider` 抽象与品牌替换；默认仍以 `Legacy QQ Provider` 适配实现跑通原 UI/音频/缓存回归（`provider.hpp/.cpp`）。**网易云音乐业务接入尚未开始（阶段三）**。
>
> 本项目为非官方个人学习/研究项目，与网易云音乐、腾讯及任何第三方无关联；不提供破解会员、绕过版权限制或付费曲目下载的功能。

## 当前包含（继承自 CaesarMusic，阶段二保持）

- 原生 C++20 / Win32 / D3D11 / ImGui / Windows Media Foundation 架构，零 Electron / CEF / Qt / WebView2 / Node 运行时。
- 液态玻璃材质与折射渲染、跟随封面取色、自定义壁纸。
- 分级封面缓存（内存 LRU + 磁盘 LRU）、3 路图片并发、动态字形图集。
- 播放队列、断点续播、双语歌词、桌面歌词、托盘面板、任务栏媒体按钮、系统字体选择。
- 离线演示模式 `--demo` 与 UI 交互自测。

## 阶段二改动摘要

- 新增 `src/music_provider.hpp`：`IMusicProvider` 抽象接口与领域模型（`Track/Playlist/CatalogDetail/Comment/CommentPage/Account/Login`）。
- `Provider`（原 QQ 适配）实现 `IMusicProvider`，并新增 `makeMusicProvider(baseUrl)` 工厂；`App` 只依赖接口与工厂。
- 品牌替换：`CaesarMusic` → `NeteaseMusic`（可执行名、窗口类/标题、托盘、安装器、注册表键、缓存/日志目录、默认资源名、CMake 项目与目标名、CI 脚本）；新增原创品牌图标 `assets/NeteaseMusic.ico` 与简化 wordmark 数据 `src/brand_wordmark_data.hpp`。
- 图标生成脚本与 wordmark 数据结构已随新品牌更新（未沿用原 CaesarMusic 品牌图形）。
- 新增 `docs/stage2_port.md` 记录本阶段变更；审计文档已复制到 `docs/`。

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

> 注：当前环境（本工作报告所在机器）缺少 MSVC / Windows SDK / CMake / Ninja，阶段二代码尚未在本机完成编译与测试验证；需在具备构建链的环境或 CI 中补测（详见 `docs/stage2_port.md` 的“未验证事项”）。

## 目录结构

```text
NeteaseMusic/
├── CMakeLists.txt
├── assets/                   # NeteaseMusic.ico / music_icon.rc
├── docs/                     # 架构审计、性能分析、迁移方案、API 集成设计、stage2_port.md
├── src/
│   ├── main.cpp              # WinMain + App 控制器 + Gpu + Covers + FontPlan
│   ├── view.cpp/.hpp         # ImGui 页面（ViewState → ViewAction）
│   ├── music_provider.hpp    # IMusicProvider 抽象 + 领域模型 + 工厂声明
│   ├── provider.cpp/.hpp     # 现有 QQ 适配实现（阶段三将移出构建/归档）
│   ├── audio.cpp/.hpp        # Windows Media Foundation 音频线程
│   ├── cover_disk_cache.hpp  # 磁盘 LRU
│   ├── ...                   # 其余继承模块
├── tests/
├── tools/
└── README.md
```

## 待办（阶段三及以后）

- 实现 `NeteaseMusicProvider`（登录/凭证安全存储、首页、搜索、歌单/专辑/歌手、我的音乐、播放地址、歌词、评论）。
- 移除/归档 QQ 适配实现，清理 UI 中的 QQ 文案与页面语义。
- 新增本地音乐（导入/扫描/元数据/封面）。
- 性能基线实测（需构建工具链）：见 `docs/performance_analysis.md` 的 S1~S12 场景。
- 安装包/便携版/Release 流程更新与验证。

## 开源协议

本项目沿用 [MIT License](LICENSE)（原始版权 `Copyright (c) 2026 Caesar-SDK` 保留）。依赖 CaesarUI（MIT）与 Dear ImGui 1.91.9（MIT）。原项目致谢的 Lilt、qq-music-api 仅作设计/协议参考，未复制其代码；网易云接入只使用合法可用的授权接口，不绕过会员/版权/加密保护。

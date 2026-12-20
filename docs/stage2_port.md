# 阶段二：性能基线与基础移植记录

> 日期：2026-12-19
> 范围：在 `NeteaseMusic/` 新目录进行基础移植；`CaesarMusic/` 与 `CaesarUI/` 原仓库保持只读、不改动。
> 状态：**基础移植（代码级）完成；本机未编译、未运行测试、未实测性能**（缺少 MSVC / Windows SDK / CMake / Ninja）。

## 1. 本阶段实际完成的工作

### 1.1 新项目基线副本

- 从只读审计样本 `CaesarMusic/`（提交 `1b776f8`）复制到 `NeteaseMusic/`，移除其 `.git`，不修改原 `CaesarMusic/` 与 `CaesarUI/`。
- 构建时仍通过 `CAESARUI_SOURCE_DIR`（默认 `../CaesarUI`）引用 CaesarUI，不复制其源码。
- 将四份审计文档复制到 `NeteaseMusic/docs/`（`architecture_analysis.md`、`performance_analysis.md`、`migration_plan.md`、`api_integration.md`）。

### 1.2 Provider 抽象（IMusicProvider）

新增/修改的文件：

| 文件 | 操作 | 说明 |
|---|---|---|
| `NeteaseMusic/src/music_provider.hpp` | 新增 | `IMusicProvider` 纯虚接口 + 领域模型（`Track/Playlist/CatalogDetail/Comment/CommentPage/Account/Login`）+ `makeMusicProvider()` 工厂声明 + `ProviderFixtureTests()` |
| `NeteaseMusic/src/provider.hpp` | 修改 | `Provider` 改为 `final : public IMusicProvider`，所有公开方法加 `override`，补 `~Provider() override`，删除重复模型定义（改用 `music_provider.hpp`） |
| `NeteaseMusic/src/provider.cpp` | 修改 | 增加 `Provider::~Provider() = default;` 与 `makeMusicProvider()` 工厂实现（当前返回 `Provider`，即阶段二仍为 QQ 适配实现）；`#include "provider.hpp"` 间接获得接口声明 |
| `NeteaseMusic/src/main.cpp` | 修改 | `#include "music_provider.hpp"`；`App::provider` 类型改为 `std::shared_ptr<IMusicProvider>`；构造函数改用 `makeMusicProvider(std::move(base))`；登录状态文案去掉 "QQ" 字样 |

接口方法与现有 `Provider` 一一对应（`account/refreshAccountProfile/beginLogin/pollLogin/cancelLogin/cancelPending/logout/recommend/charts/chartTracks/discoverPlaylists/liked/setLiked/createdPlaylists/savedPlaylists/createPlaylist/renamePlaylist/deletePlaylist/addToPlaylist/removeFromPlaylist/unfavoritePlaylist/playlistTracks/comments/search/searchAlbums/searchArtists/albumDetail/artistDetail/artistAlbums/personalFM/purchasedSongs/purchasedAlbums/playStream/playUrl/lyric`）。未新增旧实现不存在的能力，避免阶段二破坏回归。

> 与审计文档 `migration_plan.md` 中草案的差异：本阶段接口保留既有领域模型字段名（`albumMid/artistMid` 等）以最小化改动；`artists()/recentPlay()` 等新能力留待阶段三实现网易云 Provider 时再扩充接口（届时同步更新 `App`/UI）。

### 1.3 品牌替换

替换规则：产品名 `CaesarMusic` → `NeteaseMusic`；文案 `Caesar Music` → `NeteaseMusic`；测试/demo 中的 `Caesar` 相关命名同步替换；**保留** `CaesarUI`/`CAESARUI_*` 依赖名与 `LICENSE` 中的原始 MIT 版权行。

涉及文件：

- `src/`：`appearance.hpp`（注册表键 `Software\NeteaseMusic\Appearance`）、`cover_disk_cache.hpp`（缓存目录 `NeteaseMusic-cover-cache` / `NeteaseMusic\cover-cache-v1`）、`desktop_lyrics.cpp`（窗口类/标题/注册表键）、`diag.hpp`（日志目录 `%LOCALAPPDATA%\NeteaseMusic\logs`）、`glass_profile.hpp`/`glass_lab.hpp`（glass profile 标识 `NeteaseMusicGlass` 与默认文件名 `NeteaseMusic-Glass.cglass`）、`main.cpp`（窗口类 `NeteaseMusicMain`、标题 `NeteaseMusic`、demo 文案与测试输入）、`provider.cpp`（Credential Manager 目标 `NeteaseMusic/QQMusic/session-v1`、DPAPI 描述、UA 串）、`taskbar_media.hpp`、`tray_panel.cpp`（类名/文案）、`tray_window.hpp`（托盘提示/菜单）、`view.cpp`（登录页品牌字样）、`wallpaper.hpp`（文件对话框标题）、`glass_factory.inc`（注释）。
- `assets/`：删除 `CaesarMusic.ico`；新增原创多尺寸图标 `NeteaseMusic.ico`（Pillow 生成：红色圆角方形底 + 白色原创 “N” 笔画，未使用任何官方品牌素材）；`music_icon.rc` 改为 `101 ICON "NeteaseMusic.ico"`。
- `src/brand_wordmark_data.hpp`：替换为简单原创 “N” 轮廓（10 点单轮廓，保留 `aspect` 与 `outline/contours` 格式，渲染器无需改动）。
- `CMakeLists.txt`：`project(NeteaseMusic ...)`、目标 `NeteaseMusic`、输出名缓存变量 `NETEASEMUSIC_OUTPUT_NAME`（默认 `NeteaseMusic`）、测试命令改为 `NeteaseMusic`。
- `tools/`：`make-icon.ps1` 已重写为 PowerShell 原生生成原创 “N” 图标（16/24/32/48/64/128/256 七尺寸 PNG-in-ICO）；`make-wordmark.ps1` 已重写为输出上述 10 点 “N” 轮廓；`build-setup.ps1`（默认输出 `NeteaseMusic-Setup-x64.exe`、正则 `project\(NeteaseMusic VERSION`、APP_ICON 指向 `assets/NeteaseMusic.ico`、NSIS 脚本名 `NeteaseMusic.nsi`）、`NeteaseMusic.nsi`（由 `CaesarMusic.nsi` 重命名并替换品牌/可执行名/安装目录）、`make-icon.ps1` / `make-wordmark.ps1`（命名空间与注释替换）、`visual-smoke.ps1`（可执行名）。
- `.github/workflows/release.yml`：checkout 路径/构建目录/产物名/Release 标题改为 `NeteaseMusic`（仍保留 `Caesar-SDK/CaesarUI` 依赖仓库与 `CAESARUI_*` 变量）。
- `README.md`：重写为本项目阶段二状态说明（删除原 QQ 功能清单与未经实测的性能宣称）。
- `tests/`：临时目录/窗口类名中的 `CaesarMusic` 替换为 `NeteaseMusic`（`audio_test.cpp`、`cover_disk_cache_test.cpp`、`tray_window_test.cpp`）。
- `docs/`：复制四份审计文档并新增本文件。

> 说明：`view.cpp` 中仍存在 QQ 业务文案（"我的账号"、"登录 QQ 音乐"、分享链接 `y.qq.com/...`、已购/私人电台页面等）与 `provider.cpp` 的 QQ 协议实现；它们属于“QQ 业务模块”，按迁移计划在阶段三逐项替换/移出构建，不在本阶段强行重写，以保持阶段二可回归对比。

## 2. 本阶段未做的事

- 未编译（本机无 MSVC / Windows SDK / CMake / Ninja）。
- 未运行任何 ctest 或 UI 自测。
- 未采集真实性能基线（EXE 体积、Working Set、GPU Dedicated、CPU、启动/切页耗时均未实测）。
- 未实现任何网易云接口或 `NeteaseMusicProvider`；阶段二默认仍用 `Provider`（QQ）跑通旧功能。
- 未改动 `provider.cpp` 内 QQ 协议逻辑，仅加了析构/工厂与品牌字符串替换。
- 未为新接口添加单独的适配器类（旧 `Provider` 直接实现 `IMusicProvider`；阶段三新增 `NeteaseMusicProvider` 时再按需加入 `Legacy` 归档）。
- 未执行 `git commit` 或推送（`NeteaseMusic/` 目前不是 Git 仓库）。

## 3. 验证方式（待构建环境可用后执行）

```powershell
# 在已安装 VS 2022 + Windows SDK + CMake + Ninja 的 x64 开发者命令行中
cmake -S NeteaseMusic -B NeteaseMusic/build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCAESARUI_SOURCE_DIR=<abs path>\CaesarUI
cmake --build NeteaseMusic/build
ctest --test-dir NeteaseMusic/build --output-on-failure
# 重点回归：
#   music_client_fixture (--self-test)
#   music_cover_disk_cache / music_audio_local / music_tray_window / music_system_fonts
#   music_ui_click 等交互自测（--*-interaction-test）应全部与 CaesarMusic 阶段一相同地通过
```

已做的静态检查（本机）：

- `grep` 确认 `src/`、`assets/`、`CMakeLists.txt`、`tools/`、`.github/` 中不再有产品品牌 `CaesarMusic`/`Caesar Music`（`CaesarUI` 依赖名与 `LICENSE` 版权行按许可要求保留）。
- 核对 `main.cpp` 中所有 `provider` 调用方法都在 `IMusicProvider` 中声明；`Provider` 对每个纯虚方法提供了 `override`。
- 核对 ICO 文件用 Pillow 重新打开并验证 7 个尺寸的目录条目（16/24/32/48/64/128/256）。
- 检查 `brand_wordmark_data.hpp` 的 `outline` 点数与 `contours` 长度一致（10 点、单轮廓）。

## 4. 需要用户确认 / 后续阶段

1. 构建环境：是否允许安装 VS 2022 Build Tools / Windows SDK / CMake / Ninja，或由 CI 构建以验证阶段二并补测性能基线。
2. 产品正式名称与品牌资源：当前用 `NeteaseMusic` 作为占位产品名，并生成原创 “N” 图标/wordmark 占位；如需正式名称/视觉标识请提供。
3. 阶段三将新增 `src/providers/netease_*`、`src/network/http_client.*` 等，并开始替换/移出 `provider.cpp`（QQ 实现）与 UI QQ 文案；此过程会改动 `CMakeLists.txt`、`main.cpp`、`view.cpp`、`provider.*` 等文件，请确认后执行。
4. `glass_profile` 标识改为 `NeteaseMusicGlass` 后，旧 `CaesarMusicGlass` profile 文件不自动迁移（如需要，可加只读兼容层）。

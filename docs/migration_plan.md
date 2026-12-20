# 迁移方案：从 CaesarMusic（QQ 音乐）到网易云音乐 Windows 客户端

> 输入：`docs/architecture_analysis.md`、`docs/performance_analysis.md`、`docs/api_integration.md`
> 原则：先复用、后重写；UI 不直接调用网易云 API；所有音乐数据经统一 Provider 接口；性能验收先行；**本方案为待确认计划，确认前不修改 CaesarMusic 原源码**。
> 说明：本文件中 `[目标仓库]`、`[新产品名]` 等为占位符，需在获得确认后替换为实际值。

## 1. 迁移目标与约束

1. 保留 CaesarMusic 的原生 C++20 / Direct3D 11 / Dear ImGui(CaesarUI) / Windows Media Foundation / WinHTTP 架构与轻量化设计，**不引入** Electron、CEF、Qt、WebView 主导 UI、后台常驻服务、重量级数据库、重复功能依赖。
2. 以 CaesarMusic 功能为参照（登录、首页、搜索、播放、我的音乐、歌词、评论、本地音乐）实现网易云音乐业务，但删除/替换 QQ 专属页面（如"已购音乐"）与 QQ 协议实现。
3. 性能优先于视觉效果与非必要功能：迁移中不得通过关闭必要功能虚报性能；所有性能结论以实测为准。
4. 本阶段（审计）已完成，**尚未修改任何原项目文件**。进入开发前需用户确认本方案及"需要用户事先授权的操作"清单（§7）。

## 2. 目标架构与模块边界

### 2.1 分层（在现有分层基础上明确 Provider 抽象）

```text
┌────────────────────────── UI 渲染层 ──────────────────────────┐
│ view.cpp / playlist_ui.inc / settings_ui.inc                  │
│ 输入 ViewState（纯数据快照），输出 ViewAction（纯动作）       │
│ 不 include 任何 Provider/HTTP/协议头文件                      │
└──────────────────────────────────────────────────────────────┘
                            ▲ ViewState / ViewAction
┌────────────────────────── 业务逻辑层 ─────────────────────────┐
│ App 控制器（后续可按文件拆分，但阶段一不强制重构）            │
│ 队列/历史/播放/断点续播/搜索/歌单编辑/评论/缓存/设置          │
│ 仅依赖 IMusicProvider 接口与 ViewState/ViewAction 契约         │
└──────────────────────────────────────────────────────────────┘
                            ▲ IMusicProvider（纯虚接口）
┌────────────────────────── 网易云数据适配层 ───────────────────┐
│ NeteaseMusicProvider                                           │
│ - 登录/会话/续期/凭证（DPAPI + Credential Manager）            │
│ - 首页/搜索/详情/我的音乐/播放地址/歌词/评论/本地音乐接口      │
│ - 纯解析函数：parseXxx(Json) → 领域模型；可离线夹具测试        │
└──────────────────────────────────────────────────────────────┘
        │                                              │
┌───────▼───────────────┐                  ┌───────────▼───────────┐
│ 网络通信层             │                  │ 音频播放层             │
│ WinHTTP 会话复用       │                  │ AudioPlayer(MF)       │
│ 超时/取消/大小上限     │                  │ 独立线程 + 邮箱命令    │
└───────────────────────┘                  └───────────────────────┘
┌─────────────────────── 缓存层 ────────────────────────────────┐
│ Covers(内存 LRU) + CoverDiskCache(磁盘 LRU) + 搜索结果缓存(轻量)│
└───────────────────────────────────────────────────────────────┘
┌─────────────────────── 平台集成层 ────────────────────────────┐
│ TrayWindow / TrayPanel / TaskbarMedia / DesktopLyrics /        │
│ wallpaper / diag / DPI / 窗口消息                             │
└───────────────────────────────────────────────────────────────┘
┌─────────────────────── 性能管理层 ────────────────────────────┐
│ 线程池调度、缓存预算、降频渲染、性能埋点与外部基准脚本         │
└───────────────────────────────────────────────────────────────┘
```

### 2.2 领域模型与接口边界

**核心原则**：
- UI 层继续只消费 `ViewState` / 产出 `ViewAction`（现有契约基本可保留），避免重写 UI。
- `IMusicProvider` 放在 `src/providers/`（新文件），`Provider`（旧 QQ 实现）不再被 `App` 直接引用；阶段一不删除旧文件，仅从构建中移除/归档，保留参考价值与历史对比。
- 接口使用**业务领域类型**而非 QQ MID。建议先在现有 `Track/Playlist/...` 上做最小改动的类型升级：

```cpp
// src/providers/music_provider.hpp（拟新增）
namespace music {
struct Track {
    std::string id;        // Provider 内部稳定 ID（网易云为数字字符串）
    std::string title, artist, album, cover;
    int duration = 0;      // seconds
    std::string songId;    // 评论/资源查询用的数字 ID（网易云可同 id）
    double gainDb = 0, peak = 0; // 可选响度；无则中性 0
    std::string albumId, artistId; // 详情跳转用（网易云数字 ID）
    // 兼容期可保留旧字段别名，迁移完成后移除
};
struct Playlist {
    std::string id, title, cover, creator, description;
    int count = 0;
    bool owned = false;
    bool discovered = false;   // 广场/推荐歌单
    // 需与 UI 对齐：chart/album/artist/personalFm 等语义改为 Kind 枚举或独立结构
};
struct Comment { std::string id, name, avatar, content; std::int64_t timestamp=0; int likes=0; };
struct CommentPage { std::vector<Comment> hot, latest; int total=0; std::string next; };
struct Account { std::string id, name, avatar; };
struct Login { std::vector<unsigned char> png; std::string status; bool done=false, expired=false; };
struct PlaybackStream { std::string url; std::string quality; };
struct PageRequest { int page=1, pageSize=20; };
struct PageResult { std::vector<Track> items; int total=0; bool hasMore=false; };

class IMusicProvider {
public:
    virtual ~IMusicProvider() = default;
    // 账号
    virtual Account account() const = 0;
    virtual Account refreshAccountProfile() const = 0;
    virtual Login beginLogin() = 0;
    virtual Login pollLogin() = 0;
    virtual void cancelLogin() = 0;
    virtual void logout() = 0;
    virtual void cancelPending() noexcept = 0;
    // 首页/发现
    virtual std::vector<Track> dailyRecommendations() const = 0;      // 每日推荐
    virtual std::vector<Playlist> recommendedPlaylists() const = 0;    // 推荐歌单
    virtual std::vector<Track> personalFM() const = 0;                 // 私人漫游（权限允许时）
    virtual std::vector<Track> newSongs() const = 0;                   // 新歌速递
    virtual std::vector<Playlist> charts() const = 0;                  // 官方排行榜
    virtual std::vector<Track> chartTracks(const std::string& id) const = 0;
    virtual std::vector<Playlist> artists() const = 0;                 // 推荐艺人（歌手卡片）
    virtual std::vector<Track> recentPlay() const = 0;                 // 最近播放（服务端）
    // 搜索（分页）
    virtual PageResult searchSongs(const std::string& q, PageRequest p) const = 0;
    virtual PageResult searchArtists(const std::string& q, PageRequest p) const = 0;
    virtual PageResult searchAlbums(const std::string& q, PageRequest p) const = 0;
    virtual PageResult searchPlaylists(const std::string& q, PageRequest p) const = 0;
    virtual PageResult searchUsers(const std::string& q, PageRequest p) const = 0;
    // 详情
    virtual CatalogDetail playlistDetail(const std::string& id) const = 0;
    virtual CatalogDetail albumDetail(const std::string& id) const = 0;
    virtual CatalogDetail artistDetail(const std::string& id) const = 0;
    virtual std::vector<Playlist> artistAlbums(const std::string& id) const = 0;
    // 我的音乐
    virtual std::vector<Track> liked() const = 0;
    virtual void setLiked(const Track&, bool liked) const = 0;
    virtual std::vector<Playlist> createdPlaylists() const = 0;
    virtual std::vector<Playlist> savedPlaylists() const = 0;
    virtual Playlist createPlaylist(const std::string& title) const = 0;
    virtual void renamePlaylist(const Playlist&, const std::string& title) const = 0;
    virtual void deletePlaylist(const Playlist&) const = 0;
    virtual void addToPlaylist(const Playlist&, const std::vector<Track>&) const = 0;
    virtual void removeFromPlaylist(const Playlist&, const std::vector<Track>&) const = 0;
    virtual void unfavoritePlaylist(const Playlist&) const = 0;
    virtual std::vector<Track> recentLocalOrServer() const = 0;        // 最近播放（按实现选择）
    // 播放/歌词/评论
    virtual PlaybackStream playStream(const Track&, std::string_view preferred) const = 0;
    virtual std::string lyric(const Track&) const = 0;                 // LRC/逐字/双语解析为统一结构
    virtual CommentPage comments(const std::string& resourceId, bool playlist, const std::string& cursor) const = 0;
    // 本地音乐（可由独立 LocalMusicProvider 提供，或经组合 Provider 暴露）
    virtual std::vector<Track> scanLocal(const std::vector<std::filesystem::path>& roots) const = 0;
};
}
```

**边界说明**：
- **UI ↔ App**：保留 `ViewState` / `ViewAction` 字符串动作契约（现有 `--*-interaction-test` 自测依赖它们，应保持通过）。仅修改 `ViewState` 字段命名/语义时需同步 `view.cpp` 与自测。
- **App ↔ Provider**：App 只 include `music_provider.hpp` 与数据模型，不再 include `provider.hpp`（QQ 实现）；Provider 工厂根据配置构造 `NeteaseMusicProvider`（或运行 `--demo` 时不构造）。
- **Provider ↔ 网络**：统一 `HttpClient` 抽象（首选 WinHTTP；会话复用；超时、取消、响应大小上限、禁自动重定向/Cookie 策略；固定白名单域名才携带凭证）。
- **凭证**：仅 Provider 内部持有；UI/App 只看到 `Account`（id/name/avatar）。DPAPI + Credential Manager 新目标名，例如 `[新产品名]/NeteaseMusic/session-v1`；旧命名空间不读取也不覆盖。
- **JSON**：短中期可继续用 WinRT `Windows.Data.Json` 以最小化改动；但须评估是否换轻量单头解析器（见 `performance_analysis.md` P0）。迁移设计要求解析函数是**纯函数**，便于夹具测试和后续替换解析器。
- **封面**：`Covers` 保留，但移除 `cover_variants.hpp` 的 QQ 规则；在 `IMusicProvider` 或独立 `IArtworkMapper` 提供 `playbackArtworkUrl(url)`（无可用大图时返回空，`Covers` 回退原图）。
- **音质**：`music_quality.hpp` 的 `resolve()` 思路（按优先级降档、验证实际返回 URL 的 rendition）可保留，但 `Format` 列表与 `rendition()/flacLevel()` 的判定规则要改为网易云可用能力；`preferred` 键与设置页文案同步。
- **本地音乐**：新增 `LocalMusicProvider`（或 `NeteaseMusicProvider` 委托给本地组件）；扫描限定用户选择的目录；元数据用 Windows Shell 属性系统/WIC 读取；不建数据库，最多用轻量内存/JSON 缓存并设上限。

## 3. QQ → 网易云的耦合点替换矩阵

| 现有耦合点 | 文件/位置 | 替换方案 | 风险/测试 |
|---|---|---|---|
| `Provider` 具体类 | `src/provider.hpp`、`provider.cpp`、`provider_playlist.inc` | 新增 `src/providers/music_provider.hpp`（IMusicProvider + 模型）与 `netease_music_provider.cpp/.hpp`；旧 QQ 文件移出构建（保留归档，不删除） | 需保证所有 App 调用都有对应接口；旧文件不再参与编译 |
| QQ 登录/续期 | `provider.cpp:389-560,743-865,2203-2259` | 网易云扫码登录（二维码生成/轮询/状态码）+ 会话恢复/续期；凭证 DPAPI+Credential Manager | 二维码状态机、过期、取消、账号切换；夹具测试 |
| 默认 API 端点 `127.0.0.1:3200` | `provider.cpp:43`、`main.cpp:2302` | 默认不依赖本地 Node；仅保留 `--demo`；如保留调试适配器，必须显式参数开启 | 无本地 Node 时首屏不出现额外失败等待 |
| 音质档位 | `music_quality.hpp`、`app_settings.hpp`、`settings_ui.inc` | 映射网易云实际可用档位（标准/较高/极高/无损/Hi-Res…以接口为准）；设置页文案与 `playbackQualityKeys` 同步 | 无权限/无资源时逐档降级且不夸大实际音质 |
| 封面尺寸改写 | `cover_variants.hpp`、`main.cpp:684-693` | 泛化为 Provider/ArtworkMapper 的 `playbackArtworkUrl()`；移除 QQ T002 规则 | 非规范 URL 不请求不存在的大图 |
| 封面下载白名单 | `main.cpp:147-170`（`gtimg.cn/qlogo.cn/qq.com`） | 改为网易云封面 CDN 白名单（HTTPS、443、禁重定向）与 `artwork()` 校验 | 图片域名白名单测试 |
| UI QQ 文案/分享链接 | `view.cpp:402,1070,1076,1549,1602,1609,2769-2848,2963-2979` | 品牌文案改为 `[新产品名]` / 网易云音乐；分享链接改网易云格式；`albumMid/artistMid` → `albumId/artistId` | 搜索/菜单/登录 UI 自测更新 |
| UI 页面：已购/私人电台 | `view.cpp` `Page::Purchases/Radio`、`ViewPlaylist.personalFm/purchased` | 移除"已购音乐"页面；私人漫游归入发现/首页入口（若接口可用）；更新 `ViewState` 与自测 | 页面导航自测需同步调整 |
| 响度字段 | `Track.gainDb/peak`、`audio.cpp` | 网易云无对应字段时置 0 中性；若有可用响度字段则映射；`AudioPlayer` 无需改 | 音频测试不变 |
| 品牌/路径 | `CMakeLists.txt` 项目名、`assets/CaesarMusic.ico`、`.rc`、`tray_window.hpp`、`appearance.hpp` 注册表键、`prefPath()`、`diag.hpp` 日志目录、`wallpaper` 缓存目录、`tools/CaesarMusic.nsi` | 统一替换为 `[新产品名]`；考虑旧 `CaesarMusic` 设置迁移策略（可选只读迁移，不覆盖已有新设置） | 安装/卸载/注册表/托盘测试 |
| 构建期字形收集 | `CMakeLists.txt:33-43` 文件列表 | 文件列表随新增 UI 源文件更新 | 中文显示检查 |

## 4. 分阶段实施计划（最小改动优先）

> 每阶段结束都需：可独立编译、运行相关测试、记录性能对比；重要修改前按用户规则说明涉及文件并做性能回归。以下阶段在用户确认本方案后启动，**当前不执行**。

### 阶段二：性能基线与基础移植（先建基线，后换品牌）

**目标**：在具备构建链的环境中编译原版 Release、采集真实基线；建立新项目骨架但不破坏 UI 契约。

1. **补测原版基线**（见 `performance_analysis.md` §5）：构建 `1b776f8`，跑 S1~S12，记录真实 EXE 大小、RAM/GPU/CPU/启动/切页/缓存数据，输出 `docs/benchmarks/baseline.md`（新建文件）。
2. **建立性能测量脚本**（新目录 `tools/perf/`）：PowerShell 采集进程计数器（Working Set/Private Bytes/Commit/GPU Dedicated/CPU/线程/句柄），按场景采样输出 CSV/Markdown；外部工具（PresentMon 等）由用户确认后使用。
3. **建立新项目壳**：
   - 保留原目录结构；新增 `src/providers/`、`src/services/`（仅必要时）、`src/network/`（HttpClient 抽象）、`src/cache/`（现有缓存移动或保持原位，优先不迁移以免无意义 churn）。
   - `CMakeLists.txt` 改为新产品名/输出名（例如 `project([新产品名])`），保留 `CaesarUI::DX11` 链接与现有 shader/icon/字形流程。
4. **引入 `IMusicProvider` 并适配 App**：
   - 用接口指针替换 `App` 中的 `std::shared_ptr<Provider>`；先用一个 `LegacyQQProviderAdapter`（包装旧 `Provider`，实现 `IMusicProvider`）验证 UI 契约不变、原版功能仍可编译通过。
   - 这一步是纯重构：不改 UI、不改协议；用原测试（`music_client_fixture`、交互测试）确认无回归。
5. **品牌替换**（与第 4 步可并行但独立提交）：图标、wordmark、窗口标题、托盘、菜单、安装器、注册表/缓存/日志目录；`--demo` 保留。原品牌引用清零（保留第三方许可证要求的版权声明）。
6. **移除 QQ 业务模块出构建**：将 `provider.cpp`、`provider_playlist.inc`、`music_quality.hpp` 的 QQ 内容从 `CMakeLists.txt` 移除（文件保留在仓库历史/归档目录，不删除），此时 `App` 已依赖 `IMusicProvider`，可编译但未接网易云（可用 `--demo` 或调整中）。

**涉及文件（拟）**：`CMakeLists.txt`、`src/providers/music_provider.hpp`、`src/providers/legacy_qq_provider_adapter.*`、`src/main.cpp`（仅将 `Provider` 类型替换为接口指针 + 工厂）、`src/view.hpp`（字段语义更名计划）、`src/appearance.hpp`、`src/tray_window.hpp`、`src/tray_panel.cpp`、`assets/*`、`tools/CaesarMusic.nsi`、`tools/perf/*`。
**验收**：以 `LegacyQQProviderAdapter` 编译并运行原自测通过；基线报告落盘；发布构建体积/内存/启动与原版对比无回退（除品牌资源差异）。

### 阶段三：网易云音乐接入（逐模块，每模块独立测试）

**目标**：实现 `NeteaseMusicProvider` 并逐域接入；每接入一个模块即做性能回归。

1. **P1 网络与解析基础设施**：
   - `HttpClient`（WinHTTP 会话复用、超时、取消、响应上限、禁自动重定向、固定 HTTPS 主机白名单）；先与旧 `request()` 行为对齐，再用夹具测试。
   - JSON 解析策略决定：先用 WinRT `Windows.Data.Json` 实现纯解析函数（单测夹具覆盖），同时以真实歌单/搜索大响应做 CPU/内存对比；若达标则保持，不引入新依赖。
2. **P2 账号系统**：
   - 扫码登录（生成二维码 + 轮询状态 + 取消/过期）、会话恢复/续期、登出、DPAPI + Credential Manager 安全保存；扫码接口以**当前可用且合法的授权接口**为准，不实现任何绕过会员/版权/加密保护的逻辑。
   - 独立测试：`NeteaseLoginFixtureTests`（解析/状态机/凭证序列化往返，用合成数据，不访问真实账号）；真实联调仅用测试账号且不记录敏感日志。
3. **P3 搜索**（歌曲/歌手/专辑/歌单/用户，分页 + 轻量结果缓存）：
   - 统一 `PageRequest/PageResult`；UI 搜索页按 Tab 展示；为搜索响应加有界缓存（例如最近 N 个查询、短 TTL；不引入数据库）。
4. **P4 首页/发现**（每日推荐、推荐歌单、私人漫游、新歌速递、排行榜、推荐艺人、最近播放）：
   - 按接口能力实现；权限不足时返回空并给出如实状态，不伪造数据。首页卡片布局尽量复用 `view.cpp` 现有组件。
5. **P5 歌单/我的音乐**：
   - 我的喜欢、我的歌单、收藏歌单、创建/编辑/删除/增删曲目/取消收藏；写操作串行化（保留 `playlistWrite` 互斥语义）+ 写后回读校验（参照 `provider_playlist.inc` 的严谨做法）。
6. **P6 播放资源与音频接入**：
   - `playStream(track, preferred)`：按网易云实际可用音质/接口逐档请求与校验；无权限时降档并如实上报实际质量；重定向/鉴权参数按合法接口要求处理，不绕过版权/权限限制。`AudioPlayer` 不改（保持 MF 独立线程）。
7. **P7 歌词与评论**：
   - 歌词：普通 LRC、逐字、双语；统一为 `ViewLyric`/纯文本；解析纯函数 + 夹具。
   - 评论：歌曲评论（热门/最新/分页）与歌单评论；点赞按接口权限实现，失败如实提示。
8. **P8 本地音乐**：
   - 导入/扫描用户选定目录（MP3/FLAC/WAV/M4A 等系统可解码格式）；Windows Shell 属性读取元数据；WIC/Shell 读封面；本地列表与播放复用队列；不常驻后台、不扫全盘、建轻量索引（JSON/内存，有上限）。
9. **P9 UI 替换与业务文案**：
   - `view.cpp` 的 QQ 文案、分享链接、页面/字段语义；音质设置项与降档提示；移除/重映射未实现页面。保持 UI 自测全部通过（同步调整夹具期望）。
10. **P10 性能回归与优化**：
    - 每模块后跑 S2/S3/S6/S8/S9；阶段末集中处理 `performance_analysis.md` 的 P0/P1（线程池合并、WinHTTP 复用、默认本地端点移除、`sync()` 增量、释放 scene RT 等），每一步前后对比数据。

**涉及文件（拟）**：`src/providers/music_provider.hpp`、`src/providers/netease_music_provider.cpp/.hpp`、`src/providers/netease_*`（登录/解析/歌单/歌词/评论/本地音乐）、`src/network/http_client.*`、`src/cache/search_cache.*`、`src/main.cpp`、`src/view.cpp`、`src/view.hpp`、`src/settings_ui.inc`、`src/music_quality.hpp`、`src/cover_variants.hpp`、`src/app_settings.hpp`、`tests/` 新增夹具测试、`CMakeLists.txt`。

### 阶段四：功能与视觉完善

- 补齐桌面歌词字体/大小、歌词动画（保持 `ReducedMotion` 与低开销约束）、黑胶唱片/播放页动态封面、液态玻璃材质调优、网易云红色主题强调色。
- 所有视觉新增必须做性能对比（GPU/CPU/FPS），不引入重量级框架；必要时用开关/预算限制，但不得以关闭必要功能冒充达标。

### 阶段五：发布

- Release 优化构建（如 LTCG `/GL` + `/LTCG` 的体积/性能评估、`/O2`、无调试符号随包）；确认 EXE 大小。
- NSIS 安装包（重新品牌化、签名校验 CRT）与便携版（zip/目录形式，说明与安装版的行为差异）。
- 稳定性测试（长时间播放、切歌、网络断开/恢复、账号过期、最小化/托盘、清理缓存、退出保存）。
- 最终资源占用测试（同机同场景对比原版）。
- README/使用说明/许可证与第三方声明；GitHub Release（仅在用户明确要求时执行发布）。

## 5. 测试策略

| 层级 | 测试 | 说明 |
|---|---|---|
| 纯解析夹具 | `NeteaseParseFixtureTests`（新） | 用合成 JSON 覆盖歌曲/歌手/专辑/歌单/用户/歌词/评论/登录状态/播放地址/歌单写操作；不访问网络、不读取真实凭证 |
| Provider 行为夹具 | `NeteaseProviderFixtureTests`（新） | 注入假 HTTP 传输/假时钟，测试登录状态机、续期、账号切换隔离、分页、降级、取消、错误映射 |
| 缓存 | 复用 `cover_disk_cache_test` + 新增搜索缓存测试 | 上限、LRU、去重、失败冷却 |
| 音频 | 复用 `audio_test` | 本地文件播放、暂停/续播、淡入淡出、平衡、错误 |
| 平台 | 复用 `tray_window_test`、`system_fonts_test` | 托盘路由、字体加载 |
| UI 自测 | 保留 `--*-interaction-test` 与 `music_client_fixture` | 调整 QQ 文案/页面期望；确保 `ViewState/ViewAction` 契约回归 |
| 性能回归 | `tools/perf/` 脚本 + 场景表 | 每模块后按 S2/S3/S6/S8/S9 跑，输出对比表 |
| 真实接口联调 | 手动 + 测试账号 | 不上传/不记录凭证；如接口权限受限，如实记录能力矩阵并降级 |

## 6. 风险与缓解

| 风险 | 可能性/影响 | 缓解 |
|---|---|---|
| 网易云接口/参数需特定客户端签名或存在权限限制 | 中/高 | 只采用当前可用、合法的授权接口；能力矩阵明确标注"可用/需登录/受限/未实现"；不绕过会员/版权/加密；降级且如实提示 |
| 登录二维码状态机与 Cookie/Token 过期 | 中/中 | 夹具测试全状态；后台单人续期互斥；敏感日志过滤 |
| 线程池合并破坏 latest-only/串行写语义 | 中/高 | 先加接口级测试锁定行为；分两步（先保留独立 Worker，后按域合并并测） |
| WinRT JSON 内存/CPU 超标 | 中/中 | 基准对比；保留纯解析函数边界，必要时替换轻量解析器 |
| 大歌单/虚拟列表性能 | 中/中 | `sync()` 增量化；仅在变化时重建；实测 1000+ 歌曲列表切页/滚动 |
| UI 文案/字段更名引入自测回归 | 高/低 | 同步修改自测期望并在每模块跑全套 UI 自测 |
| 本地音乐扫描卡顿/范围过大 | 中/中 | 用户显式选目录；后台线程增量扫描；限频/取消；不常驻轮询 |
| 品牌/素材版权 | 中/高 | 使用自有品牌素材；不复制 QQ/网易云受版权保护的图标/图片；README/许可声明合规 |
| 构建工具链缺失阻塞验证 | 高/中 | 请求授权安装/使用构建环境，或先在 CI 产出可下载 Release 进行基线测量 |

## 7. 需要用户确认的事项（进入开发前）

1. **是否确认本迁移方案与接口边界**（`IMusicProvider` 领域模型、Provider 工厂、阶段二~五顺序）。
2. **构建环境**：是否允许在工作区外安装/修改全局依赖（VS 2022 Build Tools、Windows SDK、CMake、Ninja），或提供已有构建环境路径/允许使用 CI 产出 Release 做基线。
3. **新产品名称、图标、wordmark 与安装包标识**（替换 `[新产品名]` 占位符）。
4. **旧 CaesarMusic 设置/缓存/登录数据的处理策略**：不迁移（推荐，最干净）或只读迁移外观/缓存设置（不含 QQ 凭证）。
5. **本阶段审计产出**是否接受；是否有额外希望审计的文件/主题（例如更细的 glass shader 性能、`desktop_lyrics` 渲染、WinRT 依赖替换评估）。
6. **修改计划与授权**：阶段二涉及新增文件、修改 `CMakeLists.txt`/`main.cpp`/`view.cpp` 等（不删除原仓库文件），以及可能的全局依赖安装；按项目规则需逐项明确授权后再执行。

## 8. 最小改动原则下的"不做什么"

- 不重写 UI 框架、不迁移到其它 GUI/渲染库。
- 不引入新第三方依赖（除非有实测证据证明必要且无重量级替代，并获确认）。
- 不移动已有目录（`src/` 保持扁平，新增子目录仅用于 Provider/网络等新模块，避免无意义文件迁移）。
- 不删除原 CaesarMusic/CaesarUI 仓库里的任何文件；旧 QQ 实现仅从新构建中移除/归档，可随时对照。
- 不在没有性能对比数据的情况下宣称达标。

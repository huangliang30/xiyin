# 阶段三：网易云音乐业务接入记录

> 日期：2026-12-19
> 状态：**核心网易云 Provider 已实现并编译通过，真实接口 smoke 验证通过（搜索/榜单/推荐/发现/歌手/专辑/播放/歌词/评论/扫码）**；登录后个人音乐接口（喜欢/歌单增删改）按公开 API 约定实现但**未用真实账号验证**。UI 中 QQ 文案/链接已替换，已购音乐入口隐藏。

## 1. 构建环境（工作区内安装）

用户授权在工作区内安装工具链。实际安装到 `D:\网易云音乐\vode\.tooling\`：

| 组件 | 版本/来源 | 路径 |
|---|---|---|
| VS Build Tools（MSVC x64 + Windows SDK） | 17.x / MSVC 14.44.35207 | `.tooling/vs/`（`vcvars64.bat`） |
| CMake | 4.5.2（GitHub 官方 zip） | `.tooling/cmake/cmake-4.5.2-windows-x86_64/bin/cmake.exe` |
| Ninja | 1.13.2（GitHub 官方 zip） | `.tooling/ninja/ninja.exe` |
| 辅助批处理 | 本机生成 | `.tooling/build2.cmd`、`.tooling/build_original.cmd`、`.tooling/ctest_all.cmd`、`.tooling/ctest2.cmd` 等 |

- 由于工作区含中文路径，批处理使用 `%~dp0` 相对路径调用 `vcvars64.bat` 与 cmake，避免 cmd 代码页问题。
- VS Build Tools 安装位置在工作区内（`--installPath D:\网易云音乐\vode\.tooling\vs`）；Windows SDK 的 OS 组件位于系统目录（VS 安装器放置）。
- 原仓库 `CaesarMusic/`、`CaesarUI/` 未改动；`CaesarMusic/` 也被编译用于对照环境相关测试（`CaesarMusic/build/` 为构建产物，源码树 `git status` 干净）。

## 2. 阶段二编译/测试回归（在阶段三开始前完成）

- 阶段二代码编译成功（MSVC 19.44.35230.0，Release，Ninja），`NeteaseMusic.exe` 约 2.28 MB。
- `ctest` 32 项：**31 通过，1 失败**：
  - 失败项：`music_cover_resize_queue`（返回码 102）。
  - 原因：该测试要求窗口尺寸 ≥ 2000×1100，本机主屏为 1536×864，窗口被屏幕工作区限制。
  - 对照验证：未改动的原版 `CaesarMusic.exe --cover-resize-interaction-test` 同样返回 102，确认是**环境限制，不是移植回归**。
- 原版 `CaesarMusic.exe` Release 体积 2,446,848 字节；阶段二 `NeteaseMusic.exe` 2,281,472 字节。

## 3. 网易云 Provider 实现

### 3.1 新增/修改文件

| 文件 | 说明 |
|---|---|
| `src/netease_http.hpp/.cpp` | WinHTTP 客户端：共享请求函数、超时、取消、响应大小上限、默认禁自动重定向/Cookie/认证、手动 Cookie 处理；`CookieJar` |
| `src/netease_json.hpp/.cpp` | 基于既有 WinRT `Windows.Data.Json` 的 JSON 辅助（复用 `windowsapp.lib`，未引入新第三方依赖） |
| `src/netease_qr.hpp/.cpp` | 精简 QR 编码器（字节模式、ECC L、版本 1~6、掩码惩罚评分、单轮廓）+ 通过 WIC 输出 PNG（复用 `windowscodecs.lib`） |
| `src/netease_provider.hpp/.cpp` | `NeteaseMusicProvider` 实现 `IMusicProvider`；领域模型解析、接口调用、会话/凭证存储、夹具测试 `netease_fixture::run()`、`makeMusicProvider` 工厂、`ProviderFixtureTests` 入口 |
| `src/main.cpp` | 封面域名白名单改为 `*.126.net`/`*.music.126.net`；播放页封面通过 `?param=800y800` 获取高清图；默认 API base 留空（由 Provider 决定 `https://music.163.com`）；QQ 登录状态文案改通用文案 |
| `src/view.cpp` | QQ 文案替换为网易云音乐；分享链接 `https://music.163.com/#/song?id=<id>`；数字 ID 校验；「私人电台」→「私人漫游」；隐藏「已购音乐」导航入口 |
| `CMakeLists.txt` | 主目标加入 `netease_provider.cpp`、`netease_http.cpp`、`netease_json.cpp`、`netease_qr.cpp`；移除 `provider.cpp`（旧 QQ 实现）出构建；字形扫描列表同步 |

> `src/provider.cpp/.hpp`、`provider_playlist.inc`、`music_quality.hpp`、`cover_variants.hpp` 阶段三**不再参与构建**，保留在目录中归档，未删除（`provider.hpp` 仍被旧的 `ProviderFixtureTests` 语义保留，但当前 `makeMusicProvider`/`ProviderFixtureTests` 均由 `netease_provider.cpp` 提供）。

### 3.2 Provider 接口实现概览

| 接口 | 状态 | 说明 |
|---|---|---|
| `account/refreshAccountProfile/logout` | 已实现 | 登录态来自内存/DPAPI+Credential Manager 会话；`/api/w/nuser/account/get` 校验 |
| `beginLogin/pollLogin/cancelLogin` | 已实现 | `/api/login/qrcode/unikey?type=1` → 生成 `https://music.163.com/login?codekey=...` 的 QR PNG；`/api/login/qrcode/client/login` 轮询 801/802/800/803；803 时从 `Set-Cookie`/JSON `cookie` 提取会话并保存 |
| `recommend` | 已实现 | 登录后 `/api/v1/discovery/recommend/songs`；未登录回退 `/personalized/newsong`，再回退榜单曲目 |
| `charts/chartTracks` | 已实现 | `/api/toplist`（66 个榜单）；`/api/v6/playlist/detail?id=&n=1000`；曲目多时尝试 `/api/playlist/track/all`（可能 404，回退 v6 结果） |
| `discoverPlaylists` | 已实现 | `/api/personalized/playlist?limit=12` |
| `search` | 已实现 | `/api/search/get?s=&type=1`（30 条） |
| `searchAlbums/searchArtists` | 已实现 | type=10 / type=100（24 条） |
| `albumDetail` | 已实现 | `/api/album/{id}`（**实测偶发返回风控 `请绑定手机后再试哦~`(-462)**，会如实抛错） |
| `artistDetail/artistAlbums` | 已实现 | `/api/artist/{id}`（热歌 50）；`/api/artist/albums/{id}?limit=50` |
| `playlistTracks` | 已实现 | 复用 `/api/v6/playlist/detail` |
| `personalFM` | 已实现 | `/api/v1/radio/get`（未登录返回 1 首，登录后预计更多） |
| `comments` | 已实现 | `/api/v1/resource/comments/R_SO_4_{id}?limit=20&offset=`；游标 `offset:<n>`；热门/最新/总数/next |
| `playStream/playUrl` | 已实现 | `/api/song/enhance/player/url?id=&ids=[id]&br=`；档位 128000/320000/999000；按服务器返回 `br` 如实标注 `quality`（standard/exhigh/lossless/hires） |
| `lyric` | 已实现 | `/api/song/lyric?id=&lv=-1&kv=-1&tv=-1`，取 `lrc.lyric`（为空时尝试 `yrc.lyric`） |
| `liked/setLiked` | 已实现（未真实账号验证） | `/api/song/like/get?uid=` + `/api/song/detail?ids=[...]`；`/api/song/like?trackId=&userid=&like=` |
| `createdPlaylists/savedPlaylists` | 已实现（未真实账号验证） | `/api/user/playlist?uid=&limit=1000`，按 creator.userId 与 subscribed 区分 |
| `createPlaylist/renamePlaylist/deletePlaylist/addToPlaylist/removeFromPlaylist/unfavoritePlaylist` | 已实现（未真实账号验证） | `/api/playlist/create`、`/update/name`、`/delete`、`/tracks`（op=add/del）、`/unsubscribe`；串行锁 + 状态码校验 |
| `purchasedSongs/purchasedAlbums` | 返回空 | 网易云无同类"已购音乐"公开业务；UI 入口已隐藏 |

### 3.3 凭证安全

- 会话（Cookie 头、uid、昵称、头像）序列化后经 `CryptProtectData`（DPAPI，`CRYPTPROTECT_UI_FORBIDDEN`）加密，写入 `CredWriteW`（`CRED_TYPE_GENERIC`、`CRED_PERSIST_LOCAL_MACHINE`、目标名 `NeteaseMusic/NeteaseCloudMusic/session-v1`）；明文缓冲 `SecureZeroMemory`；失败回滚。
- Cookie 只在 Provider 内部使用，不进入 `ViewState`/UI/日志；`apiGet` 默认禁用自动重定向/Cookie/认证。
- App 日志（`diag`）仍只记录事件与数字。

### 3.4 关键修复记录

1. **WinRT JSON 反复初始化崩溃**：最初每个方法用局部 `Apartment` 做 `CoInitializeEx`/`CoUninitialize`，连续调用时（第一次返回后再解析 85 KB 的榜单 JSON）出现访问冲突 `0xC0000005`。通过把 `Apartment` 改为线程级初始化一次（`thread_local` + `CoInitializeEx(COINIT_MULTITHREADED)`，不配对 `CoUninitialize`）修复；之后全部接口 smoke 正常。
2. `windows.h` 的 `GetObject` 宏污染 WinRT `IJsonValue::GetObject`：在包含后 `#undef GetObject`。
3. WIC `SetPixelFormat` 需要非 const `WICPixelFormatGUID`；`Matrix` 无默认构造函数用 `std::optional` 修复。

## 4. 真实接口 smoke 验证结果（16:xx 本地时间）

未登录状态下使用 `NeteaseMusicProvider` 直接请求（临时测试程序，验证后已删除）：

| 调用 | 结果 |
|---|---|
| `search("晴天 周杰伦")` | 30 条，首条 `晴天 (原唱 周杰伦) / RyaVocal / id=2668397359` |
| `charts()` | 66 个榜单，首个 `19723756 飙升榜` |
| `chartTracks(charts[0])` | 99 首 |
| `recommend()` | 20 首（未登录回退 `personalized/newsong`） |
| `discoverPlaylists()` | 12 个 |
| `searchArtists("周杰伦")` | 24 个；`artistDetail` 50 首；`artistAlbums` 49 个 |
| `searchAlbums("叶惠美")` | 21 个；`albumDetail` 首次触发 `请绑定手机后再试哦~`（-462 风控），此前探测曾成功返回专辑详情（说明该接口**间歇性**要求绑定手机） |
| `personalFM()` | 1 首（未登录） |
| `playStream(first)` | `quality=exhigh`，返回 `https://m701.music.126.net/...` 真实 URL |
| `lyric(first)` | 2623 字节 LRC |
| `comments(first)` | 热评 15 / 最新 20 / total 8161 / next=`offset:20` |
| `account()` | 未登录返回空 |
| `beginLogin()` | 生成 PNG 1557 字节（登录二维码） |
| `pollLogin()` | 返回 `请用网易云音乐 App 扫码`（801） |

## 5. 测试与验证

- 构建：`NeteaseMusic.exe` Release 链接成功，最终 **1,750,016 字节（约 1.67 MiB）**。
- `ctest`（32 项）：**31 通过，1 失败**（`music_cover_resize_queue` 仍为既有 1536×864 屏幕分辨率环境限制，与原版一致）。
- `--self-test`：退出码 0（含新的 `netease_fixture::run()`：歌曲/歌单/评论/歌词/会话 JSON 解析、QR 矩阵 finder pattern 校验）。
- 截图验证：`--demo --capture` 生成 1220×760 UI 截图（`docs/stage3_demo_view.png`，原 BMP 转为 PNG），确认新品牌图标、N wordmark、导航“私人漫游”（不再显示“已购音乐”）、中文界面正常。
- 资源测量（demo 模式，PowerShell 采样一次，非严谨基线）：WorkingSet ≈ 146 MB、PrivateMemorySize ≈ 188 MB、线程 127、句柄 1012。**这是 demo 模式的粗测，不代表空闲/播放场景达标**；完成阶段三后需按 `docs/performance_analysis.md` S1~S12 正式测量（尤其线程池合并在阶段四/优化阶段处理）。

## 6. 已清理 / 已替换的 QQ 耦合

- `view.cpp`：登录/账号/收藏/同步文案 → 网易云音乐；分享链接 → `https://music.163.com/#/song?id=<id>`（数字 ID 校验）；导航「私人电台」→「私人漫游」；隐藏「已购音乐」导航项。
- `main.cpp`：封面域名白名单 → `*.126.net`/`*.music.126.net`；播放页封面追加 `?param=<side>y<side>`；默认服务地址移除 `http://127.0.0.1:3200`；登录状态文案通用化。
- `CMakeLists.txt`：旧 QQ `provider.cpp` 移出构建；新网易云源文件加入。
- 旧 QQ 文件仍保留在 `src/`（未删除）用于对照；`music_quality.hpp`/`cover_variants.hpp` 目前未被主构建使用（仅 `app_settings.hpp` 中 `playbackQualityKeys` 仍用于设置页档位）。

## 7. 未完成 / 需后续处理

1. **真实账号登录与个人音乐接口未验证**：无可用测试账号，`liked/setLiked/createdPlaylists/savedPlaylists/歌单写操作` 按公开 API 约定实现，需用户后续用真实账号联调确认字段/权限；如接口受限需如实降级。
2. **专辑详情风控**：`/api/album/{id}` 实测间歇返回 -462（要求绑定手机）；需在 UI 提示中如实显示，不可绕过。
3. **逐字歌词/双语歌词/评论点赞/歌单评论/用户搜索/新歌速递/推荐艺人/最近播放**：接口层面尚未接入（当前为普通 LRC；UI 逐字/双语显示沿用现有 `parseLrc` 能力）。需在阶段四补齐或用可用接口实现。
4. **本地音乐**：尚未实现（扫描/元数据/封面/本地列表）。
5. **性能优化未做**：线程池合并（当前 App 24 个 Worker）、Worker 重建等未在阶段三修改；demo 模式资源占用偏高，需用正式场景基线评估。
6. **旧 QQ 文件清理**：`provider.cpp` 等已移出构建但仍在目录中，可在发布前归档/移除（需用户确认）。
7. **真实登录二维码渲染校验**：`--open-login` 在真实网络下未走完整 UI 流程验证；QR PNG 生成与 `pollLogin` 已单独验证，但二维码内容是否可被手机 App 识别需实机扫码验证。
8. **默认 API 参数**：`--api` 仍可传入；生产默认 `https://music.163.com`。`netease_http` 仅支持 http/https；`NeteaseMusicProvider` 默认 HTTPS。

## 8. 许可证与来源

- 未引入新的第三方库：JSON 使用现有 WinRT `Windows.Data.Json`（`windowsapp.lib`），QR 编码为自行实现的精简算法，PNG 用 WIC（系统组件），HTTP 用 WinHTTP。
- 图标为 Pillow/PowerShell 生成的原创占位“N”图；wordmark 为原创简化轮廓。
- 代码许可证沿用 MIT（保留 `Copyright (c) 2026 Caesar-SDK`）。

## 9. 阶段三收尾（2026-12-20）

- **本地音乐已实现**（§7 第 4 项）：新增 `src/local_music.hpp/.cpp`（文件/文件夹选择与扫描、Windows Shell 属性元数据、Shell 缩略图封面、同名 `.lrc` 歌词、本地曲库索引）与 `tests/local_music_test.cpp`；`App`/`ViewState`/`Covers`/播放队列接入，本地曲目直接经 `AudioPlayer::open(localPath)` 播放，不请求在线播放 URL / 歌词，列表不显示红心。
- **旧 QQ 文件已清理**（§7 第 6 项）：删除已移出构建的 `src/provider.cpp`、`src/provider.hpp`、`src/provider_playlist.inc`（git 历史与上游 CaesarMusic 可追溯）。
- **真实账号接口**（§7 第 1 项）在后续轮次已联调验证：`created=6/saved=5`、喜欢列表 760 首、歌单写操作等（见 `docs/round3_results.md`）。
- 性能基线/优化（§7 第 5 项）与安装包/Release 流程在第三、四轮完成（`docs/round3_*.md`、`docs/round4_*.md`、`docs/性能优化方案.md`、v0.1.1 Release）。
- README 已同步更新为阶段三完成状态。

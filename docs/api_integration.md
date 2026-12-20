# 网易云音乐 API 集成设计（阶段一：接口边界与能力规划）

> 状态：**设计规划，尚未实现、未联网验证任何网易云接口**。
> 约束：只使用当前可用、合法的授权接口；不绕过会员、版权限制或加密保护；接口权限不足时如实降级并提示，不伪造数据。
> 本文中的接口路径、参数与字段名是**占位/待验证**模式（部分基于社区公开的网易云音乐 API 约定），实施时必须以实际可用接口和真实响应核对后更新本文件，并补充夹具测试样例（脱敏）。

## 1. 集成原则

1. **UI 不直连 API**：所有请求经 `IMusicProvider`（实装 `NeteaseMusicProvider`）→ `HttpClient`；UI 只消费 `ViewState`。
2. **同步阻塞接口 + 后台分发**：与现有 `Provider` 一致，`IMusicProvider` 方法同步阻塞，由 `App` 的工作线程/线程池调用；结果通过 `std::future` 回到 UI 线程。
3. **登录态只在 Provider 内**：Cookie/Token 不进入 `ViewState`、日志或 UI；凭证用 DPAPI 保护后写入 Windows Credential Manager（新目标名，如 `<Product>/NeteaseMusic/session-v1`）。
4. **纯解析函数**：每种响应解析为 `parseXxx(Json)` 的纯函数（输入脱敏 JSON，输出领域模型），可用合成夹具离线单测。
5. **网络边界**：HTTPS 优先；固定官方域名白名单才附带凭证；默认禁用自动重定向/自动 Cookie（除非登录流程确需且在白名单域内）；响应大小上限；超时；取消标志（`cancelPending`）。
6. **降级不伪造**：无权限的音质、无歌词、无评论、受限的私人漫游/推荐等返回明确状态（空/错误原因），不生成假数据，不夸大实际音质。
7. **复用现有缓存**：封面继续走 `Covers` + `CoverDiskCache`；搜索/首页结果用轻量有界内存缓存（可选短 TTL），不新增数据库；不重复缓存同一数据。

## 2. 认证与凭证设计（待验证细节）

### 2.1 登录方式（以可用授权接口为准）

优先顺序：
1. **扫码登录**（与现有 UI 的二维码流程天然匹配）：生成登录二维码（接口返回二维码 PNG 或可渲染内容 + 内部 key/token）→ 轮询扫码状态（等待扫码/已扫码待确认/成功/过期）→ 成功后获取会话凭证（Cookie 集合或 token）。
2. 若扫码接口当前受客户端签名/设备参数限制导致不可用：如实说明并降级为**官方支持的其他合法授权方式**（例如账号密码/手机验证码/邮箱登录，若官方界面/接口提供），在实现前需用户确认交互与 UI 调整；不在本阶段假设其一定可用。

**不实现**：绕过会员、版权、付费曲目、加密保护；伪造客户端签名用于规避权限；使用非授权第三方账号池。

### 2.2 凭证存储

- 仅持久化必要的会话 Cookie/Token 与刷新所需字段；不保存明文；不写入日志/注册表明文。
- 结构：`Session { cookies, uid, nickname, avatar, expiresAt, ... }`；序列化 → `CryptProtectData`（DPAPI，`CRYPTPROTECT_UI_FORBIDDEN`）→ `CredWriteW(CRED_TYPE_GENERIC, CRED_PERSIST_LOCAL_MACHINE, TargetName=<Product>/NeteaseMusic/session-v1)`；读取反向 `CredReadW` + `CryptUnprotectData`。
- 明文序列化缓冲使用 `SecureZeroMemory` 清零；DPAPI 输出 `LocalFree` 前清零。
- `logout()` 清除内存会话并 `CredDeleteW`；删除失败时如实报错（保留现有 `Provider::logout` 的严谨行为）。
- 会话恢复：启动时懒加载；过期前/被拒时刷新（刷新互斥，单飞行）；账号切换用 `accountGen` 隔离，防止旧账号响应回写；`checkAccount()` 在请求前后校验。
- 状态机与夹具测试：`beginLogin/pollLogin/cancelLogin` 的过期、取消、账号切换、续期失败、凭证损坏等全部用合成数据测试。

## 3. 能力矩阵（规划；"接口可用性"需实测后填写）

| 领域 | 功能 | 候选接口/模式（待验证） | 鉴权 | 权限限制/降级 | UI 映射 |
|---|---|---|---|---|---|
| 账号 | 扫码登录二维码 | 登录二维码生成（返回 key + 图片 URL/内容） | 否 | 若接口不可用→降级到其它合法方式，需确认 | 现有登录弹窗 `Login.png` |
| 账号 | 扫码状态轮询 | 轮询接口（800/801/802/800 等状态码常见约定，以实际为准） | 携带登录 key | 过期→刷新二维码；取消→丢弃 | `Login.status/done/expired` |
| 账号 | 账号信息 | 登录后获取用户详情（uid/nickname/avatar） | 是 | 失败保留已有资料 | `Account.id/name/avatar` |
| 账号 | 会话恢复/续期 | 登录状态查询/刷新接口 | 是 | 失败→提示重新登录 | 启动恢复 |
| 首页 | 每日推荐 | 推荐接口（需登录） | 是 | 未登录→提示登录或隐藏 | `ViewState.recommendations` |
| 首页 | 推荐歌单 | 个性化/推荐歌单接口 | 可选 | 未登录→公开推荐/提示 | 首页卡片/发现页 |
| 首页 | 私人漫游 | 漫游/FM 接口 | 是 | 接口受限→如实显示不可用，不伪造 | 电台入口（若保留） |
| 首页 | 新歌速递 | 新歌列表接口 | 可选 | 空列表如实显示 | 首页区块 |
| 首页 | 官方排行榜 | 榜单列表 + 榜单详情 | 可选 | 空/失败状态 | 发现页榜单 |
| 首页 | 推荐艺人 | 歌手列表/推荐接口 | 可选 | 空状态 | 首页艺人卡片 |
| 首页 | 最近播放 | 最近播放记录接口（或本地历史） | 是/本地 | 服务端受限→本地历史（标注来源） | 首页/我的 |
| 搜索 | 歌曲 | 搜索接口 type=1（分页 offset/limit） | 可选 | 无结果/失败状态 | 搜索结果页 |
| 搜索 | 歌手 | type=100 | 可选 | 同上 | 分类 Tab |
| 搜索 | 专辑 | type=10 | 可选 | 同上 | 分类 Tab |
| 搜索 | 歌单 | type=1000 | 可选 | 同上 | 分类 Tab |
| 搜索 | 用户 | type=1002 | 可选 | 权限受限→隐藏/提示 | 分类 Tab（如保留） |
| 搜索 | 分页 | 统一 `offset/limit` 或接口分页字段 | — | 上一页/下一页/加载更多 | 列表底部加载 |
| 详情 | 歌单详情 | 歌单详情接口（含 tracks） | 可选（私密歌单需登录） | 419/权限错误→提示 | 歌单页 |
| 详情 | 专辑详情 | 专辑详情接口 | 可选 | 同上 | 专辑页 |
| 详情 | 歌手详情/热门歌曲 | 歌手详情/歌手歌曲接口 | 可选 | 同上 | 歌手页 |
| 详情 | 歌手专辑 | 歌手专辑分页接口 | 可选 | 同上 | 歌手页 Tab |
| 我的 | 我的喜欢 | 喜欢音乐列表（需登录，分页） | 是 | 未登录→登录提示 | 我的喜欢 |
| 我的 | 歌单收藏/创建 | 用户歌单列表（需登录） | 是 | 未登录→登录提示 | 我的歌单/收藏歌单 |
| 我的 | 创建/编辑/删除歌单 | 歌单创建/更新/删除接口 | 是 | 写后回读校验；失败如实提示 | 歌单编辑 UI |
| 我的 | 歌单增删歌曲/收藏歌单 | 歌单 tracks 更新/收藏接口 | 是 | 同上；`playlistWrite` 互斥 | 歌单 UI |
| 我的 | 歌曲收藏（红心） | 喜欢/取消喜欢接口 | 是 | 未确认→回滚 UI 状态并提示 | 列表心形按钮 |
| 播放 | 获取播放地址 | 歌曲播放 URL 接口（可指定音质档位） | 可选（高音质需登录/权限） | 无权限→逐档降级；实际质量回传 `actualQuality` | `playStream()` |
| 播放 | 音质档位 | 标准/较高/极高/无损/Hi-Res（以实际接口支持为准） | 视档位 | 不支持的档位从 UI 选项中移除或灰显；不伪造 | 设置页音质 |
| 歌词 | 普通歌词 | 歌词接口 | 可选 | 无歌词→`lyricsState=2` | 歌词区 |
| 歌词 | 逐字歌词 | 增强歌词接口（yrc） | 可选 | 无逐字→回退普通 LRC | 逐字动画 |
| 歌词 | 双语歌词 | 翻译歌词接口 | 可选 | 无翻译→仅原文 | 双语显示 |
| 评论 | 歌曲评论（最新/热门/分页） | 评论接口（music 资源） | 可选 | 无评论/失败状态 | 评论面板 |
| 评论 | 歌单评论 | 评论接口（playlist 资源） | 可选 | 同上 | 歌单评论 |
| 评论 | 评论点赞 | 点赞接口 | 是 | 权限受限→不显示/提示；不伪造成功 | 评论点赞按钮 |
| 本地 | 目录扫描/导入 | 本地文件 API（无网络） | 否 | 仅用户选定目录；可取消 | 本地音乐页 |
| 本地 | 元数据/封面 | Windows Shell 属性 + WIC | 否 | 缺失字段回退文件名/默认图 | 本地歌曲列表 |
| 本地 | 本地播放 | `AudioPlayer::open(localPath)` | 否 | 直接复用现有音频层 | 播放队列 |

> 表中"候选接口/模式"仅用于规划接口边界，**实施前必须逐项核实是否存在、是否需要额外参数/签名、是否受权限限制**，并把验证日期、可用性结论、响应样例（脱敏）回填到本文件的能力矩阵。

## 4. 请求/响应与领域模型映射

### 4.1 建议的 Provider 内部模块划分（新增文件）

```text
src/providers/
├── music_provider.hpp            # IMusicProvider + 领域模型（Track/Playlist/Comment/...）
├── netease_music_provider.hpp/.cpp # 门面：组装各子模块，实现 IMusicProvider
├── netease_auth.hpp/.cpp         # 扫码登录、状态机、会话恢复/续期、凭证存取
├── netease_parse.hpp/.cpp        # 纯解析函数：歌曲/歌手/专辑/歌单/用户/歌词/评论/播放地址/搜索
├── netease_catalog.hpp/.cpp      # 首页/推荐/榜单/详情/搜索
├── netease_library.hpp/.cpp      # 喜欢/歌单/写操作/最近播放
├── netease_playback.hpp/.cpp     # 播放地址解析与音质降级
├── netease_comments.hpp/.cpp     # 评论/分页/点赞
└── local_music.hpp/.cpp          # 本地音乐扫描/元数据/封面
src/network/
└── http_client.hpp/.cpp          # WinHTTP 会话复用、超时/取消/上限/白名单策略
```

> 文件可按实际需要合并，避免为了形式完整拆出只调用一次的空壳。

### 4.2 字段映射（QQ 模型 → 网易云模型）

| 现有字段（QQ 语义） | 网易云映射（待验证字段名） | 备注 |
|---|---|---|
| `Track.id`（MID 字符串） | 网易云歌曲数字 ID（字符串保存 64 位整数，避免 JS 精度问题） | 所有内部 ID 用字符串 |
| `Track.songId` | 同 `id`（评论/资源查询用） | 若网易云另有资源 ID，单独字段 |
| `Track.media` | 一般不需要；删除或保留空 | 播放地址仅依赖歌曲 ID、音质等级 |
| `Track.title/artist/album/cover/duration` | 歌曲名 / 歌手列表拼接 " / " / 专辑名 / 封面 URL / 毫秒转秒 | 清理 HTML 实体与高亮标签（如 `<em>`） |
| `Track.albumId/artistId`（原 `albumMid/artistMid`） | 专辑/歌手数字 ID | 用于详情跳转 |
| `Track.gainDb/peak` | 网易云无对应字段时置 0 | `AudioPlayer` 中性处理 |
| `Playlist.id` | 歌单数字 ID | 榜单/推荐歌单也用同一 ID 空间 |
| `Playlist.count/owned/discovered` | 歌曲数 / 是否本人创建 / 是否推荐/广场 | 语义保留 |
| `Comment.id/name/avatar/content/timestamp/likes` | 评论 ID / 昵称 / 头像 / 正文 / 毫秒或秒时间戳→Unix 秒 / 点赞数 | 时间戳统一 Unix 秒 |
| `CommentPage.hot/latest/total/next` | 热门/最新/总数/下一页游标（或 offset） | 游标不透明，绑定资源 ID 防止串歌 |
| `Account.id/name/avatar` | uid / nickname / avatarUrl | 仅资料 |
| `PlaybackStream.url/quality` | 播放 URL / 实际音质标识 | 实际音质以接口返回/文件校验为准，不复制用户偏好 |

### 4.3 歌词模型

- 统一解析结果：
  - `ViewLyric { double seconds; std::string text; }`（现有）用于普通/翻译 LRC；
  - 逐字需扩展（例如 `struct LyricLine { double seconds; std::string text; std::vector<std::pair<double,std::string>> words; }` 或保留 LRC 文本并在 UI 层解析 yrc 时间标签）；**扩展需保持现有 `--*-interaction-test` 的 LRC 夹具可用**。
- 双语：接口返回的翻译 LRC 按时间对齐合并，`ViewState` 保留 `lyrics` + 可选 `translatedLyrics`（新增字段时同步 `view.cpp`）。
- 解析纯函数：`parseLrc()`（现有 `main.cpp` 可移至公共位置或复用）、`parseYrc()`、`mergeTranslation()`；夹具测试覆盖 offset、多时间标签、空行、无效行。

### 4.4 播放地址与音质策略

- 保持 `playback_quality::resolve()` 的思路：
  1. 根据用户偏好（`standard/exhigh/lossless/hires` 等映射）从高到低请求；
  2. 返回空/无权限/不支持时尝试下一档；
  3. 用实际返回 URL/文件头校验实际音质（若接口明确返回等级则直接采信并校验 URL 合法性；FLAC 仍可保留 STREAMINFO 检测 `flacLevel`）；
  4. 最终失败给出明确错误，不跨账号/不切游客降级（保持现有安全语义）。
- URL 校验：仅接受 `https://`（或本地允许的 `http://` 仅限回环测试）；拒绝含 `\0` 的字符串；对允许的 CDN 主机进行白名单处理；不把凭证带到媒体 CDN。
- 不实现：绕过版权/付费权限获取 URL、伪造客户端签名、下载受保护内容。

## 5. 网络层设计（`HttpClient`）

- 复用共享 WinHTTP 会话（`WinHttpOpen` 一次）；每次请求 `WinHttpOpenRequest` → `WinHttpSendRequest` → `WinHttpReceiveResponse`；显式设置超时（连接/发送/接收）；读取循环检查 `cancelPending()` 与总 deadline；响应大小上限（例如 JSON 2~16 MiB、按接口区分）；默认禁用自动重定向/自动 Cookie/自动认证，除非明确需要且主机在登录白名单。
- 请求头：`User-Agent` 使用新客户端标识（或合法要求的公开标识），`Referer` 按接口要求；Cookie 仅在确认的官方域白名单内附带。
- 错误映射：`TransportError`（网络/超时/取消）、`ApiError`（业务码/权限）、`ParseError`（格式异常）分开；UI 层拿到的中文提示不泄露 URL/Token。
- 诊断日志：只记录事件名与数字（沿用 `diag.hpp` 约束），绝不记录 Cookie/Token/URL 查询串/歌词/评论/用户数据。

## 6. 本地音乐集成

- **扫描**：仅对用户通过目录选择器选定的根目录递归扫描；支持常见扩展名（`.mp3 .flac .wav .m4a .aac .ogg .wma` 等，以系统 MF 解码支持为准）；跳过隐藏/系统目录与符号链接；后台 Worker 增量扫描；可取消；结果限制（如最多 N 首，超出提示）避免无界内存。
- **元数据**：优先用 Windows Shell 属性系统（`SHGetPropertyStoreFromParsingName`：Title/Artist/Album/Duration/AlbumArt 等，系统组件，无新依赖）；缺失时回退文件名；封面用 WIC 解码并沿用 `Covers` 的尺寸/预算管理（本地封面键用 `local:` 前缀，避免与在线 URL 冲突；不写入磁盘 LRU 或单独受控）。
- **加密/受保护文件**：无法解码时在列表标记不可播放，不影响其他曲目。
- **本地播放**：`AudioPlayer::open(localPath)` 已支持本地路径（`sourceUrl()` 接受本地文件）；队列/历史/断点续播复用现有 `App` 逻辑。
- **列表模型**：可新建 `LocalTrack`（或复用 `Track` + `localPath` 字段）；为最小改动，建议 `Track` 增加 `std::string localPath`（为空表示在线），UI 列表来源增加 `"local"`。

## 7. 待验证清单（实现阶段必须核实并回填）

1. 网易云扫码登录接口当前是否可用；二维码生成/轮询的确切状态码与返回字段；会话 Cookie 集合与有效期；是否存在官方续期接口。
2. 各搜索类型（歌曲/歌手/专辑/歌单/用户）的真实路径、分页参数、响应字段（尤其封面尺寸参数、歌曲 duration 单位、歌手多值格式）。
3. 首页各接口（每日推荐/推荐歌单/私人漫游/新歌速递/榜单/推荐艺人/最近播放）的可用性、鉴权要求、返回结构。
4. 歌单/专辑/歌手详情与歌手专辑的真实字段；私密歌单权限错误码。
5. 我的喜欢/歌单列表/创建/更新/删除/增删歌曲/收藏歌单/红心的接口与写后确认方式（是否返回可校验结果）。
6. 播放 URL 接口的音质档位参数值、返回字段（br/type/url/size/md5 等）、无版权/无权限时的错误形态（200 空 URL？错误码？）、是否需要额外参数（如 level、encodeType）。
7. 歌词接口（普通/逐字 yrc/翻译）的参数与响应格式（是否压缩/加密/嵌套 JSON），以及是否需要登录。
8. 评论接口（歌曲/歌单）的分页字段（offset/limit/beforeTime 等）、热门评论字段、点赞接口与权限。
9. 本地音乐元数据读取方式（Shell 属性 vs 其它）在各格式上的覆盖度与性能。
10. 上述所有接口的响应样例（脱敏）→ 写入 `tests/` 夹具与本文件附录。

## 8. 与现有 `provider.cpp` 的对应关系（便于迁移）

| 现有 QQ 功能 | 现有位置 | 网易云对应模块 |
|---|---|---|
| `Provider` 门面/状态/会话 | `provider.cpp:2061-2259` | `netease_music_provider.*` + `netease_auth.*` |
| 请求/HTTP/URL 校验 | `provider.cpp:298-384` | `http_client.*`（会话复用） |
| 歌曲/歌单/歌手/专辑解析 | `provider.cpp:867-1417, 1783-1947` | `netease_parse.*` + `netease_catalog.*` |
| 登录/续期/凭证 | `provider.cpp:389-560, 743-865` | `netease_auth.*` |
| 首页/榜单/发现/推荐 | `provider.cpp:1036-1070, 1418-1528, 2260-2286` | `netease_catalog.*` |
| 搜索 | `provider.cpp:975-1035, 1396-1417, 2401-2411` | `netease_catalog.*` |
| 我的喜欢/歌单写操作 | `provider.cpp:1205-1326, 2287-2347`、`provider_playlist.inc` | `netease_library.*` |
| 播放地址/音质降档/Hi-Res 校验 | `provider.cpp:1966-2059, 2412-2443`、`music_quality.hpp` | `netease_playback.*` |
| 歌词 | `provider.cpp:1641-1780, 2444-2490` | `netease_parse.*`（歌词解析）+ 播放资源接口 |
| 评论 | `provider.cpp:1529-1640, 2348-2351` | `netease_comments.*` |
| 已购音乐/私人 FM | `provider.cpp:1881-1946, 2384-2400` | 已购删除；私人漫游按权限实现于 `netease_catalog.*` |
| Provider 夹具测试 | `provider.cpp:2494-3099` | 新增 `netease_*_fixture_tests`（合成 JSON，不联网） |

## 9. 本阶段结论

- 网易云接入的**接口边界已明确**：`IMusicProvider` + `NeteaseMusicProvider` + `HttpClient` + 纯解析函数 + 凭证安全存储 + 轻量缓存 + 本地音乐模块。
- 具体接口路径/参数/权限需在实现阶段逐项核实，**本文件不把未经核实的路径当作可用事实**；能力矩阵中的"候选接口"须在联调后改为"已验证/受限/不可用"并附验证记录。
- 未修改任何源码、未联网调用任何第三方接口、未安装任何依赖；本阶段只读审计完成，等待用户确认迁移方案并授权进入开发阶段。

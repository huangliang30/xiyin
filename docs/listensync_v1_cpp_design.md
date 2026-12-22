# ListenSync 第二阶段：scrobble_v1 C++ 接入设计

- 文档版本：v1.0（设计稿）
- 日期：2026-12-21
- 范围：在现有 `戏音`（C++20 / MSVC / Win32 / CMake + Ninja）中接入 `scrobble_v1`（NCBL + PLV/PLD）所需的模块设计、Windows 兼容性评估、五态同步状态机、幂等/时钟/风控与安全设计
- 协议细节（URL、字段、二进制布局、加密/压缩算法）以 `listensync_v1_protocol_analysis.md` 为唯一来源，本文不重复抄录完整字段表
- 测试与验收以 `listensync_v1_test_plan.md` 为唯一来源
- 本轮性质：只读调查与设计；**未修改现有业务代码、未接入协议、未向网易云账号提交记录**

## 1. 设计目标与硬性原则

1. 听歌记录同步完全独立于音频播放：音频线程不执行网络请求、不执行阻塞磁盘写入；同步失败/账号风控/接口失效不得暂停或影响播放。
2. 上传回执与实际入账严格分开：`UPLOAD_ACCEPTED` 不等于 `SERVER_VERIFIED`；`HTTP 200`/`successfiles` 都不能写成“已同步入账”。
3. 极低后台开销：沿用现有事件驱动的音频状态与共享线程池，不新增轮询线程、不每秒写盘。
4. 本地记录可靠：崩溃、断网、进程重启、账号切换不丢失、不错误合并、不重复生成同一会话。
5. 安全：Cookie/Token 只在内存中使用，不落 ListenSync 队列文件、不写日志、不进代码仓库；不绕过账号安全验证、不伪造播放时长/历史、不规避风控限速。
6. 不引入重量级框架/数据库；新增第三方代码必须体积可控、许可证兼容（MIT）、可审计并固定版本。

## 2. 现有项目可复用能力清单

| 现有模块/位置 | 能力 | 在新方案中的用途 |
|---|---|---|
| `src/listen_sync.hpp/.cpp`（现有 6 态 `ListenSync`） | 会话采集（基于音频位置增量）、本地统计聚合、单文件持久化、待同步队列、重试/账号隔离、崩溃恢复、`Policy` | 演进为五态状态机与 `ListenQueue`；保留现有统计/HTML 无关逻辑；移除/停用旧 `reportPlay/reportPlayStart` 上传路径 |
| `src/main.cpp:120` `sharedPool()`（3 线程）、`:125` `Worker` | 共享线程池与串行任务队列；`Worker::post` 唤醒窗口消息 | 承载压缩/加密/上传与验证查询任务；无需新建线程 |
| `src/main.cpp:721,1624-1693`（`listenWorker`/`listenServerWorker`、`listenBegin/settleListen/observeListen/pumpListenUpload/fetchListenServer`） | 现有 App 侧监听集成、上传调度、服务端读取、账号校验与 UI 状态刷新点 | 作为新 `ScrobbleV1Adapter` 的接入点；事件/状态迁移参考现有实现 |
| `src/main.cpp:1366-1386, 1544-1547, 1568-1580, 1856` | `receive` 结果处理、音频状态（`AudioState`）驱动、`start()` 结算、登出清理 | 音频状态事件驱动计时与结算；账号切换隔离；上传调度 |
| `src/audio.hpp:8` `enum class AudioState { Idle, Opening, Buffering, Playing, Paused, Ended, Error }` | 音频真实状态 | 仅 `Playing` 累计；`Paused/Buffering/Opening` 不计；`Ended/Error` 结算 |
| `src/netease_http.hpp/.cpp`（`HttpRequest`：method/url/body/headers/cookie；`httpRequest(stop,req,maxBody,timeout)`；`netease_http.cpp:62-147`） | WinHTTP、线程复用 session、15s 默认超时、响应上限、无自动重定向/Cookie；手写头发送 | 复用为 multipart 上传传输；**需增强错误分类**（见 §6：当前异常文本通用，未带 WinHTTP 错误码/TLS 分类） |
| `src/netease_provider.cpp:249-351`（`Session`/序列化/DPAPI+Credential Manager 读写/`snapshot`） | 网易云登录会话与 CookieJar；凭据只保存在内存/凭据管理器 | 提供 NCBL 所需的账号上下文（`accountId`、`MUSIC_U`、`__csrf`、`NMTID`、`MUSIC_A_T/R_T` 等）；**不得**将这些字段写入 ListenSync 文件或日志 |
| `src/netease_provider.cpp:1384+` `listenServerData()` | 只读读取最近播放、周排行、今日收听、本周/本月、累计时长、年度报告 | 用于 `SERVER_VERIFIED` 的服务端对账/基线比较；（现有接口已实测可读） |
| `src/netease_weapi.hpp/.cpp` | 现有 CNG（AES/RSA/随机数）实现 | 保留给登录/其它 API；n**不用于 NCBL ChaCha20**；RSA-256 wrap 可直接用 CNG RSA（见 §3.3） |
| `src/diag.hpp:31` `log(event, int64 a,b,c)` | 仅事件名+数值日志（不得记录 URL/Token/标题/搜索词/错误文本） | 同步状态机事件只记录枚举/计数/大小；错误详情仅内存/本地 UI 显示（不含 Cookie） |
| `src/main.cpp:559` `prefPath()` / `%LOCALAPPDATA%\NeteaseMusic` | 现有本地数据目录与文本持久化模式（`.tmp` + `MoveFileExW` 原子替换） | `listen-sync-v1.txt`（或升级后缀）继续放于此目录；必要时与历史/统计分离文件 |
| `src/app_settings.hpp` / `appearance` | 现有配置读取模式 | 有效播放阈值（研究假设 90%）、上传开关/风控冷却等可配置项（默认安全值；不把 90% 当官方规则） |
| `CMakeLists.txt:1-2,47-50`（CMake 3.22、C++20、NuGet 无、直接链接 WinHTTP/BCrypt/CryptoAPI 等系统库） | 构建约定 | 新增 `ncbl.cpp`/`scrobble_v1.cpp`；第三方库以源码 vendoring+固定版本引入，不引入包管理器/重量级框架 |

## 3. Windows 平台/密码学兼容性结论

### 3.1 目标系统与阻塞性结论

- 项目声明支持：Windows 10 / 11 x64（`README.md:34`、`tools/NeteaseMusic.nsi:41`）。
- 本机：Windows 11 家庭版 10.0.26300（SDK 10.0.26100），Node v24.22.3。
- **CNG 支持评估（实测 + 官方文档）**：
  - Windows SDK `10.0.26100.0/shared/bcrypt.h:1002` 仅定义 `BCRYPT_CHACHA20_POLY1305_ALGORITHM L"CHACHA20_POLY1305"`，无原始 ChaCha20 标识。
  - Microsoft Learn《CNG Algorithm Identifiers》（B 级）：CNG 仅提供 **ChaCha20-Poly1305 AEAD**（RFC 8439，Windows 10 起支持）；未列出无 Poly1305 的原始 ChaCha20 流算法。
  - 本机 `BCryptOpenAlgorithmProvider` 实测（A 级本地证据）：`CHACHA20_POLY1305` 成功（0x0），`CHACHA20` / `ChaCha20` 失败 `0xC0000225`（STATUS_NOT_FOUND），`AES` 成功。
  - 结论：**CNG 不能用于 NCBL 的原始 ChaCha20**。即使 CNG 有 AEAD，也不能产生协议要求的“无标签、每帧同一 counter 复用”的原始密钥流（且 CNG AEAD 不接受自定义 counter/不输出裸 key stream 兼容模式）。→ 必须引入独立、审查过的 ChaCha20 实现（方案 A）。
- **压缩兼容性结论**：
  - 本机 Node 24.22.3 实测 `zlib.zstdCompressSync` 存在，`getCompress().name === 'zstd'`；样例帧头 `28 b5 2f fd`。因此当前上游生产路径（Node 24）发送 **zstd**；旧 Node 22.0–22.14 无 zstd 时回退 **gzip**（`ncbl.js:113-118`，gzip 样例头 `1f 8b 08`）。
  - Windows 无系统 gzip/zstd 通用压缩 API（压缩 API 支持 MSZIP/XPRESS/LZMS，不匹配）；项目现有依赖无 zstd/zlib/miniz。
  - 结论：推荐 vendoring **zstd**（官方 Facebook/Meta 源码，BSD License，固定版本）始终生成 zstd 帧；**gzip 作为后续可选（miniz MIT）仅在真实账号验证服务端接受后启用**；不得运行时静默降级。
- **RSA-256 兼容性结论（本机实测）**：
  - 协议要求 `keyB = keyA^65537 mod N`（256-bit 模数 `N`，首字节 0xFD；无填充）。
  - 本机 CNG 实测：`BCryptImportKeyPair(BCRYPT_RSA_ALGORITHM, "RSAPUBLICBLOB", 24 字节 BCRYPT_RSAKEY_BLOB 头 + exp 010001 + 32 字节 N)` 成功；`BCryptEncrypt(key, 32B input, ..., flags=0)` 输出与 Node BigInt 参考 `keyA^65537 mod N` **完全一致**（`6bbe1d33…11719`）；传入 `BCRYPT_PAD_NONE(2)` 返回 `0xC000000D` 失败。
  - 结论：**RSA wrap 可复用现有 CNG**（`BCryptImportKeyPair("RSAPUBLICBLOB")` + `BCryptEncrypt(flags=0)`）；Win10 实机与不同 CNG 版本需在实现前复测（C 级）。若 Win10 不支持 256-bit RSA 导入，备选：仅实现固定 256-bit 公开模幂（公开运算、非机密；用 RFC/Node 向量逐位验证），不引入重型加密库。

### 3.2 ChaCha20 选型评估

| 方案 | 许可证 | 体积/依赖 | 与本协议匹配 | 评估 |
|---|---|---|---|---|
| **Monocypher 4.0.3**（推荐） | BSD-2-Clause OR CC0-1.0（`src/monocypher.c:1-9`；tag `4.0.3` commit `ab2b16dd619ad5f6979a4fbe69cfa324a6fcc35f`） | 单文件 C：`monocypher.c` ≈103 KB / `.h` ≈13 KB；无外部依赖 | 提供 `crypto_chacha20_ietf(out, in, len, key[32], nonce[12], ctr u32)`（`src/monocypher.h:281-286`），即 RFC 8439 原始流（无 Poly1305），可逐帧以相同 counter 调用 | 推荐：小、稳定、许可证 MIT 兼容、含可审计/形式化分析工具链；**须 pin 版本并纳入树内** |
| libsodium | ISC（需复核） | 动态/静态库较大；构建复杂 | `crypto_stream_chacha20_ietf_xor_ic` 可用 | 备选：成熟审计但集成重，不优先 |
| OpenSSL/BoringSSL | Apache-2.0/OpenSSL 等 | 体积大/依赖重 | `EVP_chacha20` 支持原始流 | 不推荐（体积与维护成本高） |
| 自写 ChaCha20 | — | 小 | 理论可行 | **不采用**：违反“不编写不完整自定义加密实现”要求 |

建议：**vendoring Monocypher 4.0.3 单文件（保留许可证头）**；封装在 `NCBLEncoder` 内部，仅暴露 `chacha20_ietf_xor(key32, nonce12, counter, in, len)`；用 RFC 8439 §2.3.2 向量 + 上游 Node 输出交叉验证。随机数用 CNG `BCryptGenRandom`（`BCRYPT_USE_SYSTEM_PREFERRED_RNG`，与现有 `netease_weapi.cpp` 用法一致）。

### 3.3 压缩实现选择

- **首选：zstd 官方源码（BSD-3-Clause）**，固定版本（例如 1.5.x/1.5.7，实现前按上游/许可核对），只编译压缩所需源文件或生成静态库；CMake 内以 `third_party/zstd/`（含 LICENSE）静态链接；固定参数建议与 Node 24 默认一致：level 3（ZSTD 默认）、checksum 关闭、单帧不流式、内容大小写入；具体参数在实现时用 Node 输出对照（只需服务端可解码，非必须逐字节一致）。
- **备选：miniz（MIT）gzip**：仅当真实账号验证 gzip 也被服务端接受时启用；或作为离线测试对照；不默认启用。
- 体积/性能在实现阶段实测（预估 zstd 压缩模块增加数百 KB 以内，待测）；压缩在上传 Worker 线程完成，不阻塞 UI/音频。

### 3.4 multipart / 网络实现

- 纯函数 `buildMultipart(NCBLPayload) → {boundary, fileName, body}`；`body` 为 `std::vector<uint8_t>`/`std::string` 二进制（WinHTTP 发送 `req.body.data()/size()` 已支持二进制）。
- 复用 `netease::httpRequest` 的 TLS/WinHTTP 连接与 15s 超时；但新适配器需自行处理：
  - 设定 `Content-Type: multipart/form-data; boundary=...`、`Referer`、桌面 UA、`Cookie`、`Accept-Encoding/Language`；
  - `validateStatus` 等价：不因 HTTP 非 200 直接抛“网络错误”，要读取响应体分类；
  - 响应体上限（如 256 KiB；上游响应很小）与请求体上限（10 MiB 对齐上游，实际 PLV/PLD 几百字节）。
- `netease_http.cpp` 当前异常为通用中文字符串（`网络连接失败`/`请求发送失败`/`超时`等），无 WinHTTP 错误码与 TLS/代理区分 → 实现阶段新增结构化错误（见 §6），或在 `ScrobbleV1Adapter` 内用 `GetLastError()`/WinHTTP 状态回调分类。

## 4. 模块与文件布局（服从现有扁平 `src/`）

不强行按示例建 `src/services/listen_sync/`；保持项目现状最小改动：

| 文件 | 职责 |
|---|---|
| `src/listen_sync.hpp/.cpp`（演进现有） | `ListenSync`：播放事件接入、会话、五态状态机、调度、`SERVER_VERIFIED` 对账；`ListenRecord` 记录结构；`ListenQueue`：持久化/去重/重试/账号隔离/恢复；本地统计保留 |
| `src/ncbl.hpp/.cpp`（新增） | `NCBLEncoder`：PLV/PLD record 构造、ChaCha20（Monocypher 封装）、RSA-256 wrap（CNG）、压缩（zstd）、NCBL 封装、multipart 构造；纯函数/可注入 RNG（测试用）；不依赖网络/UI |
| `src/scrobble_v1.hpp/.cpp`（新增） | `ScrobbleV1Adapter`：从 Provider 取账号上下文快照、调用 NCBLEncoder 生成 PLV/PLD、经 WinHTTP 上传、解析 `code/successfiles`、映射到统一上传结果与错误分类；不依赖 UI/D3D11/封面 |
| `src/netease_provider.*`（小幅扩展） | 新增 `captureScrobbleContext(accountId)`（仅返回内存快照；不写日志）、保留 `listenServerData()` 只读接口；旧 `reportPlay/reportPlayStart` 停止被 ListenSync 调度（保留或标记 deprecated，后续移除） |
| `src/main.cpp`（接线） | 音频状态事件继续调用 `observeListen`；上传调度改由 ListenSync 状态机驱动；服务端对账改用 `listenServerData` 基线比较；账号切换/退出处理 |
| `third_party/monocypher/`（引入） | `monocypher.c/h` + 许可证；固定 4.0.3 |
| `third_party/zstd/`（引入） | 固定版本 zstd 源码/静态编译子集 + LICENSE（BSD-3-Clause） |
| `tests/listen_sync_test.cpp`（演进）、`tests/ncbl_test.cpp`、`tests/scrobble_v1_mock_test.*`（新增） | 离线向量/队列/Mock 服务端测试；见测试计划 |

模块依赖方向：`main/App` → `ListenSync` → (通过接口注入) `ScrobbleV1Adapter` → `NCBLEncoder`；`ScrobbleV1Adapter` → `netease_http` / `netease_provider`（仅取上下文与读取服务端数据）。**禁止反向依赖**（NCBL/ListenSync 不包含 UI/D3D/封面头文件）。

## 5. 核心接口与数据结构（设计，不落代码）

### 5.1 记录与账号

```text
ListenRecord {
  sessionId: 128-bit random (前缀 ls-), 创建后永不变
  accountKey: SHA-256("xiyin.listen.account|"+uid) 前 8/16 字节 hex（持久化不用明文 uid）
  songId, title, artist, album, sourceId, sourcePlaylist(来源名)
  startedAtUtc, endedAtUtc (ms/秒 UTC),  actualListenMs, durationMs (实际/总时长)
  eligibility: Eligible/Ineligible; 有效策略版本号
  state: LOCAL_RECORDED | UPLOAD_PENDING | UPLOAD_ACCEPTED | SERVER_VERIFIED | UPLOAD_FAILED
  deliveryUnknown: bool（发送后未收到明确响应）
  plvAccepted/pldAccepted: bool; plvFileName/pldFileName
  retryCount, lastErrorClass, lastErrorCode/message(脱敏), lastAttemptAtUtc, nextAttemptAtUtc
  verification: baseline{recentTopId/time, todayCount, weekCount, totalDuration...}, attempts, lastCheckAtUtc, outcome(Unknown/Verified/Unconfirmed)
  createdAtUtc/updatedAtUtc
}
```

- 同步状态机 `state` **严格五态**（见 §7）；`deliveryUnknown`、`verification.outcome` 为辅助标志，不新增第六个上传状态。
- 账号上下文（`AccountContext`，只在内存）：`accountKey/uid`、Cookie 字符串（`MUSIC_U/__csrf/NMTID/...`）、`app/device` 字段；`ScrobbleV1Adapter` 用后即释放；绝不写入队列文件或日志（`diag::log` 只记数值/枚举）。

### 5.2 NCBLEncoder 接口（纯函数）

- `encodeScrobbleRecords(song, source, playedMs, totalMs, nowSec) → {plvBody, pldBody}`（按协议文档的字段/顺序/模板生成，保持 UTF-8 与 `\x01` 分隔）。
- `buildMetaJson(ctx) / buildCookieStr(ctx)`（纯字符串拼装）。
- `encryptNCBL(metaUtf8, bodyUtf8, keyA, uuid, baseSeq) → NcblPayload`（可注入随机源以便确定性测试）。
- `rsaWrap(keyA) → keyB`（CNG；keyA[0] clamp；测试向量校验）。
- `compressBody(body) → zstdFrame`（固定 zstd 参数；失败即报错，不降级）。
- `buildMultipart(payload) → {boundary,fileName,body}`。
- `parseUploadResponse(httpStatus, body) → TypedOutcome`（在 Adapter 或独立纯函数）。

## 6. 错误 / 风控分类与处置

`ScrobbleV1Adapter` 返回统一枚举（不把所有失败叫“网络异常”）：

| 类别 | 检测依据（实现期） | 是否重试 | 状态迁移/处置 |
|---|---|---|---|
| `ProtocolEncoding` | PLV/PLD 字段、NCBL 头/长度、magic 校验失败（本地） | 否 | 本地 bug/数据异常 → `UPLOAD_FAILED`（不发送） |
| `Crypto` | ChaCha/RSA/随机数失败；key 长度/范围错；测试向量不符 | 否（fail closed） | `UPLOAD_FAILED`；禁止降级 AES/自写 |
| `Compression` | zstd 压缩返回错误/空输出 | 否 | `UPLOAD_FAILED` |
| `Multipart` | boundary/CRLF/长度构造校验失败 | 否 | `UPLOAD_FAILED` |
| `TLS` | WinHTTP `ERROR_WINHTTP_SECURE_FAILURE`/证书校验失败（需取 `GetLastError`/状态回调） | 否/有限（配置修正后） | `UPLOAD_PENDING` 等待环境修复或 `UPLOAD_FAILED`（不绕过证书校验） |
| `Proxy` | 代理认证/连接失败（WinHTTP 代理错误码） | 有限退避 | `UPLOAD_PENDING`（退避）/`UPLOAD_FAILED` |
| `Network` | DNS/连接/重置/断网/超时（未发送或明确未收到响应） | 指数退避+抖动 | `UPLOAD_PENDING` |
| `Auth` | 401/登录缺失/`MUSIC_U` 失效（读/上传响应） | 暂停直到重新登录 | 保持 `UPLOAD_PENDING`（不消耗风控退避；登录后恢复调度）；或明确失败待手动重试 |
| `ServerRejected` | HTTP 4xx/NSCode≠200/`successfiles` 不含 fileName/响应格式异常 | 视 code：4xx 否，5xx 是 | 5xx→`UPLOAD_PENDING` 退避；其余→`UPLOAD_FAILED` |
| `RateLimited`/`RiskControl` | 响应 rate 提示/服务端风控码（如 -460 语义；以实际响应为准） | 否/长冷却（不规避限制） | `UPLOAD_FAILED`（显示风控原因，不做频繁重试/绕过） |
| `SilentDrop` | 上传 `UPLOAD_ACCEPTED` 后，在核对窗口内服务端可读数据无变化 | 仅低频核对，不再重发 | 保持 `UPLOAD_ACCEPTED` + `verification=Unconfirmed`（不标 SERVER_VERIFIED，不盲目重传） |
| `Unknown(ResponseLost)` | 请求已完整发送后超时/连接中断（无法判断服务端是否处理） | 先对账；必要时有限重试 | `UPLOAD_PENDING` + `deliveryUnknown=true`；核对到入账→`SERVER_VERIFIED`；未核对到→有限退避重试；说明 at-least-once 不确定性 |

> 所有网络请求在共享 Worker 中执行；每个类别有独立计数与脱敏错误文本；UI 展示“上传失败/待确认/已接受待核对/已核对”等，不展示可能含敏感信息的响应原文。

## 7. 五态同步状态机

| 状态 | 定义 |
|---|---|
| `LOCAL_RECORDED` | 本地播放会话已保存（可能不足有效阈值/未登录/账号无归属）；只参与本地统计 |
| `UPLOAD_PENDING` | 有效播放、账号匹配、等待上传/重试（可带 `deliveryUnknown`） |
| `UPLOAD_ACCEPTED` | PLV 与 PLD 都被服务端接受（`code==200` 且 `successfiles` 均包含对应 fileName）；**等待账号入账核对** |
| `SERVER_VERIFIED` | 只读服务端查询确认该会话已进入账号可见记录/统计 |
| `UPLOAD_FAILED` | 终止失败（编码/加密/压缩/鉴权/服务端拒绝/风控/重试耗尽） |

迁移（触发条件）：

```text
会话结束 → LOCAL_RECORDED（永远先落本地；本地统计与队列可分开）
LOCAL_RECORDED → UPLOAD_PENDING : 满足可配置有效条件 && 有 accountKey && 登录态有效 && 未被去重
UPLOAD_PENDING → UPLOAD_ACCEPTED : PLV 成功 && PLD 成功（successfiles 均含 fileName）; 记录文件名/时间; 触发核对
UPLOAD_PENDING → UPLOAD_PENDING : 可重试失败（网络/5xx/超时）retryCount++、nextAttemptAt=退避；PLV 已接受时仅重传 PLD
UPLOAD_PENDING → UPLOAD_FAILED : 不可重试错误或重试耗尽或风控/鉴权失效
UPLOAD_ACCEPTED → SERVER_VERIFIED : 服务端只读查询匹配（见 §7.1）
UPLOAD_ACCEPTED → UPLOAD_ACCEPTED : 核对失败/无变化 → verification=Unconfirmed（不是失败、不重发）
（可选人工/策略）UPLOAD_FAILED → UPLOAD_PENDING : 用户手动重试或登录恢复后（仅对可重试类）
```

### 7.1 `SERVER_VERIFIED` 判定规则（设计）

- 上传前抓取基线（只读、低频）：`recent` 中目标 songId 是否存在及最大 `playTime`；`todaySongs`/`todaySongCount`；`weekRanking` 中该曲 `playCount`；`weekMinutes/monthMinutes/totalDurationSeconds` 等（来自现有 `listenServerData()`）。
- 上传后核对（不同步阻塞；由低频任务/用户打开统计页时触发）：在 `acceptedAt` 后的合理时间窗内，检测到以下**至少一项**且可归因于本次会话：
  - `recent` 出现目标 songId 且其 `playTime >= startedAtUtc×1000`（或比基线新）；
  - 今日收听列表出现目标歌曲且基线中不存在；或今日歌曲数增加且包含目标；
  - 周排行中目标 `playCount` 相比基线增加（与本次上报时间窗一致）；
  - 周/月/累计时长出现与 PLD `played` 相容的增长（仅作辅助证据，需谨慎，存在其他播放/缓存差异）。
- 若仅有 `successfiles` 但上述均无变化（持续到核对窗口结束）→ 保持 `UPLOAD_ACCEPTED` + `verification=Unconfirmed`；UI 显示“服务端已接受，入账待确认”；不得写 `SERVER_VERIFIED`。
- 无法归因（账号同时在其它客户端播放）时记录“未能归因”并保留 Unconfirmed；需在测试计划中设计隔离窗口。

## 8. 幂等、去重与时钟边界（强制设计）

### 8.1 去重键

- 主键：`(accountKey, sessionId)`；`sessionId` 在首次开始播放时生成（≥128-bit 随机 + UTC + 进程内计数），**首次保存即持久化**；所有重试/恢复/重启复用同一 `sessionId`。
- 次键/指纹：`songId + startedAtUtc`（仅用于异常重复事件的告警/人工排查，不替代 sessionId）。
- 明确：
  - 同会话网络重试 → 同一 `sessionId`，不新增记录；
  - 不同会话播同一首歌（连续/重复/循环）→ 各自新 `sessionId`，不合并；
  - 播放器恢复后“继续同一会话”仅指崩溃恢复出的未完成会话（同 id）；用户重启后再次播放同一首 → 新会话；
  - 服务端响应未知后的重试 → 同 `sessionId` 记录，但服务端无幂等键（NCBL 上传每次随机 payload/文件名），因此只能保证本地不重复生成记录；**不得宣称服务端 exactly-once**。
- `ListenQueue` 入队前以 `(accountKey,sessionId)` 查重；历史/队列载入时同样查重；`history_` 与 `pending_` 状态同步更新（同现有实现模式）。

### 8.2 服务端幂等边界

- NCBL 上传接口没有业务幂等键、没有会话 ID 字段（PLV/PLD JSON 也无 sessionId）；`fileName` 由客户端随机生成、服务端只在 `successfiles` 中回显，不能用于去重查询。
- 因此：
  - 正常路径：本地每条会话最多生成 1 条记录、PLV 成功后才发 PLD（PLV 失败不发送 PLD；PLD 失败不重发 PLV），已上传子状态持久化。
  - 响应丢失：可能已接受但未知 → 标记 `deliveryUnknown`，先通过只读服务端查询核对（§7.1）；未核对到时才有限退避重试；即使如此，仍存在服务端重复入账的理论可能，文档/代码不得承诺严格 exactly-once。

### 8.3 时钟

- **实际播放时长**：使用音频引擎位置增量（Media Foundation 时钟；`observePlayback` 当前实现）作为第一权威；`Playing` 才累计；单步 > 阈值（现有 2.0s）视为 seek/跳变不计；`noteSeek` 重置；每步不超过渲染/唤醒间隔；**不用** `system_clock` 秒表累加。
- **单调时钟**：`std::chrono::steady_clock`（QueryPerformanceCounter）用于分段经过时间/检查点/退避调度（同进程内）；不持久化单调值跨进程比较。
- **UTC 墙上时间**：`startedAtUtc/endedAtUtc/lastAttemptAt` 用系统 UTC 毫秒；请求时间戳由现有 `_plv/_pld` 记录（Unix 秒）使用当前 UTC。
- **跳变检测**：每次检查点同时记录 `steady` 与 `wall`；若 |Δwall − Δsteady| > 阈值（如 5s）标记 `clockAnomaly`；实际时长只信音频位置/单调增量；限制 `actualListenMs ∈ [0, durationMs]` 且非负；时钟回拨不产生负时长/超长时长。
- **崩溃恢复**：只用持久化的 `actualListenMs`（及会话起始 UTC）恢复；不把进程停机时间加入时长；`endedAtUtc` 取最后检查点时间（标注 recovered）；恢复后该会话只结算一次并入队一次。

### 8.4 持久化与批量写

- 继续单文件/少文件方案（升级 `listen-sync-v1.txt` 格式版本；可拆为 `listen-queue`/`listen-history`，但保持轻量、非数据库）；原子写：`.tmp` + `MoveFileExW(REPLACE_EXISTING|WRITE_THROUGH)`（与现有 `ListenSync::save` 模式一致）。
- 写入时机：会话开始/结束/状态迁移/账号切换；活动期间仅按累计播放 15 秒检查点（`policy.checkpointSeconds`），不做每秒写盘；统计聚合与历史裁剪规则沿用现有（历史 1500 条封顶、聚合长期保留）。
- 队列必须保存：会话标识、accountKey（哈希）、歌曲 ID、起止 UTC、实际/总时长、状态（五态）、`deliveryUnknown`、PLV/PLD 接受子状态与文件名、重试次数/错误类/脱敏错误、最近状态更新时间、核对基线/结果、策略版本。
- 崩溃恢复：`load()` 发现未结束活动会话 → 以持久化秒数结算一次（`recovered`），有效则 `UPLOAD_PENDING`，否则 `LOCAL_RECORDED`；上传中(未知响应)状态→`UPLOAD_PENDING`+`deliveryUnknown=true`；所有去重按 §8.1。

## 9. 音频解耦与性能设计

- 现有事件驱动已满足基础：`main.cpp:1544-1547`（AudioState→settle/observe），无统计定时线程；统计页刷新 2s 仅前台显示（`main.cpp` update 尾部）；服务端数据按需读取。
- 新 v1 上传：
  - `NCBLEncoder` 计算量：PLV/PLD 约 1 KB、zstd 压缩 + ChaCha（每帧 32KB）+ RSA-256 模幂（~17 次 256-bit 乘方；极快）+ multipart 拼装 → 在共享 `Worker` 线程执行，预计毫秒级；不进入音频线程；不阻塞 UI。
  - 每次上传 2 个 HTTP 请求（PLV、PLD）；每首歌至多 1 次（加有限重试），开销远低于音频线程。
  - 不做后台高频拉取历史：`SERVER_VERIFIED` 核对仅在会话 `UPLOAD_ACCEPTED` 后低频（如 15s/60s/5min 阶梯，或用户打开统计页/点击刷新时）读取一次 `listenServerData()`；无待核对记录时不读取。
  - 不新增常驻线程；沿用 `sharedPool()`（3 线程）+ `Worker`；若上传与其它任务竞争，可将 `listenWorker` 限定串行（现有）以保证状态机顺序。
  - 退避抖动：网络失败退避（如 5→10→20→40→80→160s，上限 300s，可加 ±20% 抖动）；风控/鉴权不加频。
  - 磁盘：仅状态迁移/15s 活动检查点写盘；无每秒计时落盘。
  - 统计/队列变量在 `UPLOAD_PENDING` 为空时调度器不做轮询（由 `settleListen`/定时检查点事件驱动；后台空闲时零额外唤醒）。

## 10. 安全与隐私设计

- `AccountContext` 仅驻留内存；`ScrobbleV1Adapter` 用完后清空局部副本；不写入 ListenSync 文件；`diag::log` 仅数值/枚举事件（不得记录 Cookie、Token、URL、歌曲名或响应原文）；错误信息在 UI 侧脱敏（例如“上传失败（鉴权）”）。
- 不在仓库/日志/测试数据中出现真实 Cookie/Token；测试使用假 Cookie 字符串。
- 上传必须对应真实播放（实际 `actualListenSeconds`），不做“秒打卡”、不伪造时长/记录、不批量刷量、不绕过会员/版权/账号安全或风控验证。
- 退避/冷却策略防止请求过频；服务端明确风控时停止自动重试并提示用户，不更换身份/伪造设备来规避限制。
- 第三方代码审查：pin 版本（Monocypher 4.0.3 tag commit、zstd 固定 tag），保留许可证文件；构建脚本记录版本来源。
- 失败安全：加密/压缩/编码失败时终止该次上传（不降级到其它算法、不发送半成品）。

## 11. 实施阶段阻塞项/待确认清单

1. **Windows 10 实机**：CNG RSA-256 `RSAPUBLICBLOB` 导入 + flags=0 的兼容性（Win11 26300 已通过）；若失败，采用固定 256-bit 公开模幂 fallback（需用向量验证）。
2. **真实账号入账（C 级，须用户批准）**：`scrobble_v1` 的 `successfiles` 与实际账号历史/统计变化的关系；当前未验证。这是整个功能是否达到最终目标的关键阻塞。
3. **服务端压缩接受度**：NCBL 头无压缩标识；zstd/gzip 任一或两者是否被接受需对照/真实验证；未验证前默认 zstd（与 Node 24 上游一致），gzip 仅作备选。
4. **设备上下文字段**：当前会话无 `deviceId/clientSign/JSESSIONID-WYYY/_ntes_nnid/_ntes_nuid/vipType` 等，上游按空串/默认值输出；是否影响服务端接受或入账需验证；不得自行伪造真实设备身份（如需补齐，应仅使用账号 Cookie 中已有且合法的值，或按真实客户端合法字段；见测试计划）。
5. **抓包对照**：真实 Windows 桌面客户端（当前版本）的 PLV/PLD/NCBL/UA/multipart 细节是否与 4.42.0 实现一致；协议可能随客户端更新，需在实施前复核。
6. **第三方库引入审批**：Monocypher（BSD-2/CC0）与 zstd（BSD-3）源码入库会增大仓库与构建时间/EXE；需在实施前确认（许可证兼容 MIT，无全局依赖安装）。
7. **旧通道下线**：`reportPlay/reportPlayStart` 旧 eapi 路径仅保留兼容或移除；不得再作为同步路径（其 200 不入账已实测）。

## 12. 结论摘要

- 协议可行：全部数据格式/加密/压缩/multipart 已能从 4.42.0 npm 源码完整还原；已生成 RFC/上游向量用于离线自测。
- Windows 实现可行但 **CNG 不可用于 ChaCha20**：唯一需要的第三方密码库是经审查的原始 ChaCha20（推荐 Monocypher 4.0.3），RSA-256 可复用 CNG，压缩推荐 vendoring zstd。
- 设计满足五态状态机、接口回执与账号入账分离、幂等/时钟/账号隔离/错误分类要求；实际入账（SERVER_VERIFIED）必须等用户批准真实账号测试后才能确认，本轮不发送任何记录。
- 在进入代码实现前需确认 §11 的阻塞项（尤其真实账号入账验证方案与第三方库入库）。

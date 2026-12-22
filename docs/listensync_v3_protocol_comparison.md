# ListenSync 第三阶段：两条上报通道对比与双通道架构建议

- 文档版本：v1.0（只读研究与架构设计）
- 日期：2026-12-22
- 依赖文档：
  - `docs/listensync_v3_failure_diagnosis.md`
  - `docs/listensync_v3_scrobble_v1_review.md`
  - `docs/listensync_v3_weblog_review.md`
  - `docs/listensync_v3_test_plan.md`

## 1. 统一对比表

| 对比维度 | scrobble_v1（桌面 NCBL） | WebLog（dsh-music 网页路线） |
|---|---|---|
| 请求域名 | `https://clientlog3.music.163.com` | `https://clientlogusf.music.163.com` |
| 请求路径 | `/api/clientlog/encrypt/upload?multiupload=true` | `/weapi/feedback/weblog` |
| HTTP Method | POST | POST |
| 客户端身份 | 桌面端：UA `...NeteaseMusicDesktop/<appver>`，Cookie `os=pc`、`appver=...`、`channel=netease`；`osver` 等设备字段 | 网页端：桌面 Chrome UA（Chrome/131）；**过滤** Cookie 中 `os`、`appver`、`channel`，保留 `MUSIC_U/__csrf/NMTID` 等 |
| Cookie 要求 | `MUSIC_U` 必须；另有 `__csrf`、`NMTID`、设备信息（可缺省） | `authenticated` + 会话 cookie；`MUSIC_U/__csrf/NMTID`；不带桌面客户端 cookie |
| 请求封装 | `multipart/form-data`，单 `file` 字段，二进制 NCBL payload | `application/x-www-form-urlencoded`，`params` + `encSecKey` |
| 加密方式 | ChaCha20 原始流（keyA 数据帧/keyB 元数据）+ RSA-256 key wrap（教科书 RSA，无填充） | weapi：AES-128-CBC 双层（固定 key + 随机 16 字符 key）+ RSA-1024 无填充 encSecKey（反向 key） |
| 压缩方式 | body 先 zstd（无 zstd 的 Node 回退 gzip）；NCBL 头无压缩标记 | 请求不压缩（weapi 密文/form）；响应由 fetch 自动解压 |
| 播放事件 | PLV（`_plv`）+ PLD（`_pld`） | `startplay` + `play` |
| 时长处理 | `played = min(query.time, total)`；PLD 带 `time/realtime`；PLD `end:"interrupt"` 固定 | `time = max(round(seconds),1)`；`end = ended ? "ui" : "interrupt"`；只有达到 `heard` 阈值才发 `play` |
| 触发时机 | 模块调用时一次构造 PLV/PLD；本项目中由有效听歌会话结束触发（整会话） | 页面首次位置 >0 发 startplay；结束/切歌/错误/清空等发 play（若 heard） |
| 请求验证方式 | `code===200 && data.successfiles.includes(fileName)` | `String(data?.code)==='200'`；不检查 successfiles |
| 响应格式 | 预期业务 JSON（但 C++ 当前未解压原始响应 → `invalid upload response`） | Node fetch 自动解压后 JSON 解析；非 JSON 抛 `BAD_PAYLOAD` |
| 最近播放入账 | 待实测；当前账号未验证入账 | dsh-music 作者声明曾入账最近播放（B 级，需独立复核） |
| 听歌时长/排行入账 | 待实测 | 待实测；无公开独立证据 |
| C++ 实现难度 | 已有完整实现（NCBL/加密/压缩/multipart/Mock）；当前主要修响应解码与分类 | 中等偏低：已有 weapiEncrypt 可复用；需网页 cookie 过滤、表单/UA/响应解码与独立适配器 |
| 当前可靠性 | 代码协议与上游测试向量一致，但真实入账未验证；当前失败定位于响应解析 | 代码简洁、无网络单测完整；作者声称 live 入账；本项目未验证 |

### 1.1 关键“不可混用”点

- 不可把 WebLog 的 `startplay/play` 字段拼进 scrobble_v1 的 PLV/PLD；
- 不可把 scrobble_v1 的 NCBL/ChaCha/RSA-256/zstd 用 WebLog 的 weapi 加密；
- 不可把 WebLog 请求发到 `clientlog3`，也不可把 scrobble_v1 multipart 发到 `clientlogusf`；
- 不可用桌面 UA + `os=pc` Cookie 发 WebLog（dsh-music 明确称会被接收但不入账，B 级作者研究）；
- 不可将 WebLog 的 `code==200` 视为与 scrobble_v1 `successfiles` 同等级别的接受证明，更不能视为账号入账。

### 1.2 已知风险

| 风险 | scrobble_v1 | WebLog |
|---|---|---|
| 静默丢弃 | 旧通道已证实；scrobble_v1 真实入账尚未验证 | 作者称 `music.163.com` / 带桌面 cookie 的请求返回 success 但不入账；`clientlogusf` 路径是否可能被静默丢弃未知 |
| 风控 | 账号若处于风控/限流/`-460`，可能不处理或延迟；不可盲目重试 | 同样可能；代码未处理限频/风控，仅 200/非 200 |
| 响应错误 | 当前未解压响应，直接 JSON 解析；空/HTML 均被归为同一错误 | fetch 自动解压，JSON.parse 失败有明确 `BAD_PAYLOAD`；但 C++ 未来实现仍需处理 |
| 会话关联 | 无服务器 sessionId；PLV/PLD 是两步但无幂等键 | 无 sessionId；startplay/play 只在本地状态机关联；崩溃/重试可能只发了一半 |
| 时长语义 | PLD 发送实际播放秒数（本项目由 `actualListenSeconds` 计算），但 PLV/PLD 服务端入账规则未证实 | off-by-one/seek/pause 语义来自 dsh-music；非官方规则 |
| 幂等 | 无服务端幂等键；不可保证 exactly-once | 无服务端幂等键；短播放规则只抑制 play，不撤回 startplay |
| 时效/延迟 | 上游 YesPlayMusic 说明可能延迟；不能只看一个接口立即断定失败 | 作者称 15-20 秒更新最近播放；其它指标未说明 |
| 依赖 | zstd/ChaCha/RSA 已 vendoring；Windows CNG/RSA 已实测（Win11） | 依赖现有 weapi（CNG AES/CryptoAPI/BCrypt RSA-1024）；Windows CNG 已用于现有 API；无需新增第三方库 |

## 2. 现有代码复用边界

### 2.1 可共享复用（A 级，本项目现有代码）

- `ListenSync` 的本地记录/统计/持久化/五态/核对框架（`src/listen_sync.*`）；
- `PlaySession/ListenRecord` 数据模型与 `sessionId` 去重键；
- `App::pumpListenUpload`/`listenWorker`/`listenServerWorker` 调度与 UI 线程分离；
- `netease::httpRequest`（作为传输层，但必须补充响应 `Content-Encoding` 处理/分类）；
- `netease::Json` 解析工具（需区分空/非 JSON/解压失败）；
- `netease_provider.cpp` 的 `listenAccountSession()`、`listenServerData()`（只读核对）；
- `netease_weapi.*` 的 `weapiEncrypt`（WebLog 可直接复用；A 级：与 dsh-music 的常量/流程一致）；
- `diag` 数值日志/错误分类框架（需扩展脱敏诊断字段）；
- `ViewState` 统计页展示（可增加“通道/阶段”显示，不在本阶段实现）。

### 2.2 通道专属，不可共享

| 组件 | scrobble_v1 | WebLog |
|---|---|---|
| 请求封装 | `NCBLEncoder`（PLV/PLD/ChaCha/RSA-256/zstd/multipart） | `WeblogPayload`（startplay/play JSON + weapi form） |
| Cookie/UA/Header | 桌面身份：`os=pc`、appver、桌面 UA | 网页身份：过滤 `os/appver/channel`，Chrome UA、`Referer/Origin music.163.com` |
| Endpoint | `clientlog3` upload | `clientlogusf/weapi/feedback/weblog` |
| 响应检查 | `code==200` + `successfiles` 含本次 fileName | `code==200`；无 successfiles 校验 |
| 事件语义 | PLV/PLD（`end:"interrupt"` 固定） | startplay/play（`end:ui|interrupt`，阈值过滤） |
| 身份/加密常量 | ChaCha/RSA-256 / NCBL magic/version | weapi AES/RSA-1024 / PRESET_KEY |

## 3. 推荐验证优先级

### 优先级 1：先闭环修复并验证 scrobble_v1 响应解析（最低成本、信息量最大）

理由：

- C++ scrobble_v1 的请求生成/NCBL/加密/压缩/multipart 已有单测与向量验证，唯一已明确的实现差异是响应压缩解码；
- 现有 100% 记录全部在同一解析点失败，先确认/修复即可解释当前现象；
- 不需要引入新通道、新依赖或新协议。

步骤（待用户批准后实施）：

1. 临时诊断日志记录 `Content-Encoding`、`Content-Type`、响应前 32-64 字节十六进制；
2. 在本地 Mock 上增加 gzip/deflate 响应测试（当前 Mock 仅纯 JSON，无法捕获该问题）；
3. 对 scrobble_v1 上传响应做解压（或在请求中去除 `Accept-Encoding`，或使用 WinHTTP 解压选项——需评估跨 Win10/11 与服务端兼容性），加入解压后大小上限（防 zip bomb）；
4. 分类补齐：空响应、HTML/非 JSON、解压失败、JSON 业务错误分别记录，不再统一 `invalid upload response`；
5. 通过独立真实账号验收（需批准）验证 L3/L4；未验证前不得直接进入重试风暴。

### 优先级 2：WebLog 作为独立替代通道验证（先离线/Mock，再受控真实账号）

理由：

- weapi 已有 C++ 实现，工程量小；
- 作者声明显示网页身份+clientlogusf 可能能写入最近播放；
- 但 WebLog 与 scrobble_v1 的后端关系、排行/时长贡献尚未独立验证；不能先替换。

验证顺序：

1. C++ 独立 `WeblogProvider`（不依赖 ListenSync 调用路径）；
2. 用 `weapiEncrypt` + 合成 Cookie 构造请求，本地 Mock 验证 URL/Query/Headers/Cookie 过滤/表单/响应解析；
3. 用户批准后，在独立测试会话中发一次 startplay+play；只读检查最近播放、今日、周排行、时长；记录响应与账号基线；
4. 只有通过 L4 才考虑作为默认/回退通道。

### 推荐结论

- **短期优先**：修好 scrobble_v1 的响应解码/分类并实测；不可因为“WebLog 看起来更简单”就直接弃用现有协议（先定位当前失败的根因）。
- **中期备选**：独立实现 WebLog Provider，使用同一 ListenSync/Queue 框架但独立通道状态；待两条路线分别获得真实账号入账证据后再决定默认通道。
- **不建议**：自动向两个通道同时上报（重复记录、难以归因、可能触发风控）；在原因未确认前盲目重试 scrobble_v1（可能导致 PLV/PLD 部分重复）。

## 4. 双通道适配架构设计（不修改代码，仅设计）

### 4.1 接口（建议）

```cpp
enum class ScrobbleChannel { ScrobbleV1, Weblog };
enum class UploadDisposition { Accepted, Rejected, RetryableFailure, ResultUnknown };

struct UploadResult {
    ScrobbleChannel channel;
    UploadDisposition disposition;
    bool acceptedByProtocol = false; // 协议层接受（如 successfiles/code=200），不等于入账
    bool retryable = false;
    bool responseUnknown = false;
    std::string errorClass;          // 脱敏分类，不入日志敏感值
    std::string errorDetail;         // 本地 UI 用，脱敏
    int httpStatus = 0;
    int serverCode = 0;
    std::string fileName;            // v1 的随机上传文件名（仅本地/脱敏摘要）
};

class IScrobbleProvider {
public:
    virtual ~IScrobbleProvider() = default;
    virtual ScrobbleChannel Channel() const = 0;
    virtual const char* GetProviderName() const = 0;
    virtual UploadResult UploadStart(const ListenRecord& record) = 0;  // v1: PLV; WebLog: startplay
    virtual UploadResult UploadFinish(const ListenRecord& record) = 0; // v1: PLD; WebLog: play
};
```

说明：

- 现有 `scrobblev1::upload` 一次完成 PLV+PLD；为适配统一接口可拆出 `UploadStart`（PLV/仅有 PLV 接受位）与 `UploadFinish`（PLD）；保持现有 PLV 成功后才发 PLD 的约束。
- WebLog 的 `UploadStart` 受 dsh-music 的 `startedId`/首次位置约束；`UploadFinish` 仅在 `heard` 为真时发送 `play`；这些状态需在 ListenRecord/通道子状态记录，不在 Provider 内重复全局会话。
- **Provider 不自行持久化、不访问 UI/音频线程；只在现有 listenWorker 上执行网络。**

### 4.2 记录与通道状态隔离

现有 `PlaySession` 字段保留，新增按通道的子状态（或独立 map）：

```text
sessionId, accountKey, songId, sourceId, startedAtUtc, endedAtUtc,
actualListenSeconds, durationSeconds, endReason("ui"/"interrupt"/...),
localState: LOCAL_RECORDED/UPLOAD_PENDING/... (五态顶层)

channels[ScrobbleV1]:
  startAccepted, finishAccepted, startFileName, finishFileName,
  retryCount, nextAttemptAt, deliveryUnknown, lastErrorClass, lastError,
  acceptedAt, verifiedAt, serverReadBaseline/verifyOutcome
channels[Weblog]:
  startplaySent, playSent, heardEligible, timeSeconds,
  retryCount, nextAttemptAt, deliveryUnknown, lastErrorClass, lastError
```

- `accountKey` 仍使用哈希；`sessionId` 仍为去重主键；重试复用同一 `sessionId`；
- 顶层五态保留：
  - `LOCAL_RECORDED`：本地结算；
  - `UPLOAD_PENDING`：等待所选通道；
  - `UPLOAD_ACCEPTED`：某通道协议接受（不等于入账）；
  - `SERVER_VERIFIED`：只读服务端数据核对通过；
  - `UPLOAD_FAILED`：所选通道终止失败/重试耗尽。
- 若保存多通道结果，顶层展示“当前启用通道”的状态；另一通道状态只作为历史/诊断，不能覆盖当前通道。
- `UPLOAD_ACCEPTED`、`SERVER_VERIFIED` 的定义保持文档前置约束；WebLog 的 `startplay` 接受也不能直接推导 `SERVER_VERIFIED`。

### 4.3 ScrobbleRouter

- 依据用户设置/实验开关选择**单个**通道（默认待确定：建议修复后 scrobble_v1 为默认，WebLog 为可切换备选）；
- `Start(record)` / `Finish(record)` 只调用所选通道一次；**禁止自动同时向两条通道发送**；
- 独立重试：某通道 `retryable` 时仅该通道重试；不把 v1 的错误码/成功条件用于 Weblog；
- 若用户从 A 通道切换至 B 通道：不重放已发送的旧通道步骤；仅从未发送的 Finish 事件的 B 通道开始（需产品规则明确，默认不自动跨通道补偿，避免重复）；
- 持久化：同一 `sessionId` 保存通道名、start/finish 独立状态和未知响应标志；启动后不重复 `startplay`/PLV，除非有明确的可验证幂等策略（当前两者均无服务端幂等键）；
- 验证任务：`SERVER_VERIFIED` 只由只读服务端接口（最近播放/今日/排行/时长）与基线的匹配得出，不由 Provider 返回值决定。

### 4.4 状态流（概念）

```text
会话结束（本地有效）
  → LOCAL_RECORDED + record
  → 选择当前通道（默认/设置）
  → provider.UploadStart(record)  -> UPLOAD_PENDING / UPLOAD_ACCEPTED(start flag)
  → provider.UploadFinish(record) -> UPLOAD_ACCEPTED（若协议接受）
  → 只读核对（延时/多次） -> SERVER_VERIFIED 或保持 UPLOAD_ACCEPTED(unconfirmed)
失败：
  retryable + 无未知 -> 退避后同通道重试（保住 sessionId）
  irreversible/风控/重试耗尽 -> UPLOAD_FAILED
  responseUnknown -> 标记不确定，先只读核对，不盲目重复
```

### 4.5 C++ 实施时的最小改动集合（后续阶段，不在本轮执行）

- 新增 `src/scrobble_channel.hpp`（接口/结果）或把 Provider 接口放 `music_provider.hpp` 旁；
- 新增 `src/weblog_provider.hpp/.cpp`（复用 `netease_weapi`，独立构建 weblog 请求；需要网页 UA、过滤 cookie、response 解压/JSON 解析）；
- 现有 `src/scrobble_v1.cpp` 抽成 `ScrobbleV1Provider` 或适配接口；新增响应解压/分类/诊断日志；
- `src/listen_sync.*` 扩展 `channel` 子状态与路由字段（保留五态）；
- `src/main.cpp` 的 `pumpListenUpload` 改由 Router 选择 Provider；不改变音频线程/Worker 结构；
- `tests/` 增加 Mock gzip/deflate response、WebLog 请求字段/过滤 cookie、Router 隔离与幂等；
- 不改 UI 大布局；统计页可增加“通道/核对状态”文字。

## 5. 结论摘要

1. 两条通道在域名、身份、Cookie、封装、加密、事件和响应检查上均不同，不能混用。
2. scrobble_v1 当前最明确的实现缺陷是 **HTTP 响应解压/分类缺失**（高置信，C 级待响应日志确认）；先修这个比换通道更合理。
3. WebLog 值得作为独立替代路线验证：C++ 可复用 `weapiEncrypt`，工程量低；但只有作者声明最近播放入账，排行/时长入账和静默丢弃情况仍需本项目实测。
4. 建议采用**可选双通道架构**：共享记录/队列底座、按会话选单通道、通道状态隔离、绝不默认同时双发、`UPLOAD_ACCEPTED != SERVER_VERIFIED`。
5. 任何真实账号测试必须先获取用户明确批准，按 `listensync_v3_test_plan.md` 的 L1-L4 和对账流程执行。

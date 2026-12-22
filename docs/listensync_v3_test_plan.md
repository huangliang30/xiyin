# ListenSync 第三阶段：测试与真实账号验收方案

- 文档版本：v1.0（只读测试设计；本阶段不发送真实账号请求）
- 日期：2026-12-22
- 关联文档：
  - `docs/listensync_v3_failure_diagnosis.md`
  - `docs/listensync_v3_scrobble_v1_review.md`
  - `docs/listensync_v3_weblog_review.md`
  - `docs/listensync_v3_protocol_comparison.md`
- 重要原则：**HTTP 2xx / `successfiles` / `code=200` 只代表相应层级的响应；`UPLOAD_ACCEPTED` 不等于 `SERVER_VERIFIED`，本地统计不等于网易云入账。**

## 1. 测试目标与分层

| 层级 | 名称 | 目标 | 是否需要真实账号 |
|---|---|---|---|
| L1 | 本地记录与结算 | 播放会话、时长、有效阈值、去重、恢复、本地统计正确 | 否 |
| L2 | 请求与 HTTP 传输 | 请求构造、编码、上传、超时/断网/响应丢失分类 | 否（本地 Mock） |
| L3 | 协议接受 | Mock 或真实服务返回满足协议的接受条件（scrobble_v1: code=200 + successfiles；Weblog: code=200） | 否（Mock）/需批准（真实服务，但不作为 L4） |
| L4 | 账号真实入账 | 独立只读查询网易云账号的最近播放、排行、今日/周/月/累计数据，与基线对比 | **是；必须用户明确批准** |

> 当前阶段不执行任何 L4 测试，也不自动发送任何真实上报请求。

## 0. 实施记录（2026-12-22）

- 已实现并验证：WinHTTP 自动 gzip 解压（`WINHTTP_OPTION_DECOMPRESSION`，仅协商 gzip）、移除 scrobble_v1 上传请求中无解压配套的显式 `Accept-Encoding: gzip,deflate`、`invalid upload response` 细分为 empty/html/gzip-still-compressed/invalid，并把 HTTP 状态/Content-Type/Content-Encoding/字节数写入错误详情；
- 已实现：`ListenSync::markUploadFailed()` 持久化失败尝试的 HTTP 状态与 server code；
- 已实现独立 `WebLogProvider`（`src/weblog.hpp/.cpp`）及本地 Mock/纯函数测试，尚未接入默认 ListenSync 上传路径或 UI 开关（等待真实账号验证后再决定路由）；
- 测试发现 WinHTTP 的 `WINHTTP_DECOMPRESSION_FLAG_DEFLATE` 只解原始 DEFLATE，不能解常见 zlib 包装的 `Content-Encoding: deflate`；因此当前只协商 gzip，不把 deflate 纳入本次通过标准（R3 保留为后续可选增强）；
- 未执行任何真实账号上报；L4 等待用户明确批准。

## 2. 回归优先：先验证 response 解析修复

### 2.1 必须先复现的缺陷（当前版本）

- 请求带 `Accept-Encoding: gzip,deflate`；
- 本地 Mock 返回 gzip 压缩的 JSON 响应，`Content-Encoding: gzip`；
- 当前 C++ 代码应复现：HTTP 200 → `parseJson` 失败 → `errorDetail="invalid upload response"`、`error=ServerRejected`、`retryable=false`。
- 该测试在**当前代码**下预期失败（证明能捕获线上故障），修复后才应通过。

### 2.2 需要覆盖的响应形态

| 编号 | Mock 响应 | 期望（修复后） |
|---|---|---|
| R1 | HTTP 200，无压缩 JSON `{"code":200,"data":{"successfiles":["<fileName>"],"rate":10000}}` | `accepted=true`，UPLOAD_ACCEPTED |
| R2 | HTTP 200，gzip JSON（`Content-Encoding: gzip`） | 正确解压并解析；与 R1 同结果 |
| R3 | HTTP 200，deflate/zlib JSON（`Content-Encoding: deflate`） | 正确解压并解析（需处理 raw/zlib deflate 两种格式） |
| R4 | HTTP 200，`Content-Encoding: br/zstd`（若不支持） | 明确分类为不支持的编码，不能误报 JSON；不静默发送成功 |
| R5 | `Content-Encoding: gzip` 但响应体是垃圾/截断 | 分类为解压/响应格式失败；不崩溃 |
| R6 | HTTP 200，空 body（Content-Length:0 / 204） | 与压缩失败区分：`empty response` 类，不应写成 `invalid upload response` 泛化文本 |
| R7 | HTTP 200，HTML/纯文本 | 分类为非 JSON/HTML；不能判为 accepted |
| R8 | HTTP 200，JSON 顶层数组或字符串 | 明确 `response_shape` 错误，不假定对象 |
| R9 | HTTP 200，缺少 `data.successfiles` 或文件名不匹配 | 解析成功但业务拒绝（ServerRejected；non-accepted） |
| R10 | HTTP 200，`code:-460/风控`、`code:400`、`code:301` | 风控/拒绝/鉴权分类，不重试风暴 |
| R11 | HTTP 401/403/429/500/502 | 分别归类；5xx 才允许 retryable；401 需登录；429 风控冷却 |
| R12 | 响应体超过上限（压缩前/解压后） | 触发大小上限；解压后必须限制（防 zip bomb） |
| R13 | 响应头含大写 `GZip`/`DEFLATE` | 编码名大小写不敏感处理 |
| R14 | 响应头缺失 `Content-Encoding` 但 body 以 gzip 魔数 `1f 8b` 开头 | 记录诊断提示；是否自动嗅探按实现决定（建议明确策略，不静默猜测业务数据） |

当前 Mock 测试文件 `tests/scrobble_v1_mock_test.cpp:118-120` 仅返回明文 JSON（R1），必须扩充上述测试（实施阶段执行）。

### 2.3 请求侧字段测试

- URL/方法：POST `https://clientlog3.music.163.com/api/clientlog/encrypt/upload?multiupload=true`；
- Headers：`Content-Type: multipart/form-data; boundary=...`、`Referer`、`User-Agent`（NeteaseMusicDesktop）、`Accept-Encoding`、`Accept-Language`；
- Cookie：`os=pc`、`MUSIC_U`、`__csrf`、`NMTID` 等原始值不做 URL 编码；不包含桌面/网页不应有的字段混合；
- Multipart：单 `file` part、随机 `fileName` 符合 `op_<5位>_0_<uint32>`、part `Content-Type: multipart/form-data`、CRLF 精确、payload 以 `NCBL` magic 开始；
- PLV→PLD 顺序：PLV 未成功不得发送 PLD；PLV 已接受只重试 PLD（现有 Mock 已测）；
- `successfiles` 必须包含本次随机 fileName；`code` 必须为 200；
- 响应未解压/解压失败/空/HTML 不得标记 UPLOAD_ACCEPTED。

## 3. L1 本地记录测试

### 3.1 播放时长与事件

| 场景 | 期望 |
|---|---|
| 正常播放到结束 | `actualListenSeconds` 用实际播放位置增量累计，不用 `position` 直接当累计值 |
| 暂停/恢复 | 暂停期间不累计；恢复后从原位置继续，不重复计 |
| 拖动进度（前进/后退） | 跳变不计为已听；`noteSeek` 重置位置基线；不产生负数/超长时长 |
| 缓冲中 | 不累计；不计为 end |
| 切歌 | 先结算当前会话，再开始新会话；不重复上传旧会话 |
| 自然结束 | 记录 `endReason=playend`（映射 provider 的 `ended`/`ui`） |
| 手动切歌/失败/清空 | 记录相应 `endReason`（对应 Weblog `interrupt`）；不谎报自然结束 |
| 程序退出/崩溃恢复 | 活动会话只恢复/结算一次；`recovered=true`；不双发；不把停顿时长计入 |
| 单曲循环/重复同曲 | 每次真实播放会话独立 `sessionId`；不按 songId 去重 |
| 有效阈值 | 默认 `validRatio=0.90` 且 `actual >= minListenSeconds`；不足为 `LocalRecorded`，不上传 |
| 12 秒短播（WebLog 研究阈值） | 不被误判为完整播放；WebLog 是否发送 startplay/是否跳过 play 按独立策略测试 |
| 长歌 seek 到末尾 | 不把 `position` 当作真实听歌时长；有效条件需按实际时长判断 |

### 3.2 现有代码证据与待补测试

- 现 `tests/listen_sync_test.cpp` 覆盖有效/无效阈值、暂停/seek、同曲多会话、账号隔离、五态、PLV/PLD 子状态、响应未知、恢复、时钟异常、旧格式迁移；
- 需新增：截图对应的 48.9% 记录语义验证（`LocalRecorded` + `recovered=true`）、100% 记录在 `invalid upload response` 下应 `UploadFailed` 且不进入核对、不能误显示“已同步/已入账”；
- 需明确 UI 术语：本地统计与账号统计独立；不要在界面用“已同步”描述本地记录。

## 4. L2/L3 网络异常与状态机测试

### 4.1 Mock HTTP 场景

| 场景 | 期望状态/错误分类 | 重试 |
|---|---|---|
| DNS 失败/连接拒绝 | UPLOAD_PENDING（retryable network），带 WinHTTP 错误码，不误判 VIP/风控 | 退避重试 |
| 连接超时/读取超时 | 若可能已发送 → `deliveryUnknown=true`，UPLOAD_PENDING；先只读核对再决定重发 | 有限/退避 |
| 连接中途关闭、无响应 | UPLOAD_PENDING + deliveryUnknown；不写 UPLOAD_ACCEPTED | 同上 |
| HTTP 5xx | 服务器错误，可重试（退避）；不立即 UPLOAD_FAILED | 是 |
| HTTP 4xx（非 401/403/429） | 终止失败；记录 HTTP 状态；不重试风暴 | 否 |
| HTTP 401/403 | Auth；提示重新登录；不自动高频重试 | 暂停到登录恢复 |
| HTTP 429 / -460 / 风险 | RiskControl；不自动重试/不绕过 | 否/长冷却 |
| TLS 证书错误 | TLS 类；不绕过校验 | 否 |
| 响应丢失（服务端已收但未回包） | `deliveryUnknown`；不得直接重发导致重复；先服务端只读核对 | 受控 |
| 空 body/HTML/解压失败 | 明确响应解析错误；不 accepted；不误报网络 | 仅按新分类 |
| HTTP 200 + successfiles 含 fileName | UPLOAD_ACCEPTED（不是 SERVER_VERIFIED） | 不重发 |
| HTTP 200 + successfiles 不含/缺失 | ServerRejected；不得 accepted | 按错误分类 |
| PLV 成功、PLD 失败 | 保留 PLV 子状态；仅重试 PLD（若重试策略允许）；不能重复 PLV | 见上 |
| 上传成功但读取端尚未更新 | 保持 UPLOAD_ACCEPTED + `verifyOutcome=Unconfirmed`（可延时重试核对）；不误标 SERVER_VERIFIED | 只读复核 |

### 4.2 幂等/重试/时钟

- 同一 `sessionId` 多次入队：仅一条记录；
- 同一歌曲不同会话：分别记录；
- 重试复用原 `sessionId`，不生成新会话；
- 服务端响应未知：`deliveryUnknown` 持久化；重启后不自动盲目重发；
- 服务端无幂等键：不得宣称 exactly-once；同一 start/play 在重发时存在重复风险，需明确记录“可能重复”；
- 本地时钟回拨/前跳：实际时长使用音频位置/单调时钟，不出现负值/异常长；UTC 用于事件时间；
- 账号隔离：accountKey 哈希；切换账号后 A 的记录不会被 B 上传；
- 缓存/队列文件损坏：读取失败不影响播放；可重建/降级，不覆盖其他配置。

## 5. Weblog 独立通道测试（不修改当前代码）

### 5.1 离线 Mock 测试（WebLog 实现完成后）

- 请求：POST `clientlogusf.music.163.com/weapi/feedback/weblog`；
- Query：`csrf_token=<__csrf>`；
- Header：`Content-Type: application/x-www-form-urlencoded`、`Referer/Origin: https://music.163.com/`、Chrome UA（或明确的网页 UA）、Cookie **不含** `os/appver/channel`，含 `MUSIC_U/__csrf/NMTID`；
- Body：仅 `params`、`encSecKey`；解密验证 `{logs: JSON.stringify([...]), csrf_token}`；
- `logs`：
  - startplay：`[{"action":"startplay","json":{"id":<id>,"type":"song","content":"id=<id>","mainsite":"1","mainsiteWeb":"1"}}]`；
  - play：`[{"action":"play","json":{"type":"song","wifi":0,"download":0,"id":<id>,"time":<seconds>,"end":"ui"|"interrupt","mainsite":"1","mainsiteWeb":"1","content":"id=<id>"}}]`；
- `time` 最小 1；`heard` 阈值 `max(30s, 25% 时长)`；短播不发送 play（startplay 已发送的行为需单独断言，不能假设未发送）；
- 响应：fetch 自动解压后 JSON；非 JSON/非 200 明确失败；不得接受空/HTML；
- 失败不阻塞播放；不改 UI 音频状态。

### 5.2 WebLog 事件语义测试

| 场景 | 期望 |
|---|---|
| 正常播放结束 | play 的 `end="ui"`，`seconds` 按 duration/1000 对应规则 |
| 手动切歌 | play 的 `end="interrupt"`；不误报 ui |
| 播放错误 | interrupt；是否达到 heard 阈值决定是否发 play |
| 暂停/恢复 | 暂停不结束；恢复仍为同一会话 |
| 拖拉进度到末尾/向前 | 检查 position 是否导致 heard 误判（记录真实行为并评估） |
| 队列替换/清空/单曲重复 | 结束旧 play；新会话独立；不重复旧会话 |
| 登录态失效 | 不发送或发送失败不崩溃；不把 code 200 之外视作成功 |
| 重复 start/play（异常重试） | 不声称幂等；测试本地去重与响应未知策略 |

### 5.3 双通道隔离测试（架构实现后）

- A 通道接受/失败不得改变 B 通道子状态；不得向两个通道同时发送；
- 通过设置关闭某通道后，路由器不发该通道请求；
- 切换默认通道不重发已由旧通道完成的事件（产品规则需在实现前明确）；
- 必须分别显示/记录通道名；错误详情不能包含 Cookie/密钥；
- 任一通道不得绕过 `SERVER_VERIFIED` 只读核对直接标记入账成功。

## 6. L4 真实账号验收（必须用户明确批准）

### 6.1 审批门槛（缺一不可）

1. 用户明确授权测试时间窗、测试账号及允许产生真实听歌历史/统计副作用；
2. 记录测试构建版本与通道（先 scrobble_v1，后 WebLog，不混合）；
3. 只在测试账号/沙箱范围内操作；不自动切换账号/网络出口，不批量；
4. 只做单次、正常播放时长的测试；不伪造时长、不刷量、不绕过风控/会员限制；
5. 不从日志输出完整 Cookie、MUSIC_U、令牌、密钥、完整可重放请求体。

### 6.2 单通道标准步骤（以 scrobble_v1 为例）

1. 只读采集基线：
   - 最近播放 Top（歌曲 ID + playTime）、`total`；
   - 今日歌曲列表/计数；
   - 周排行（目标歌曲 playCount/位置）；
   - 周/月时长（分钟）、累计时长（秒）、年度报告条数。
2. 选择一首**不在基线最近播放/今日/周榜**中的测试歌曲；
3. 正常播放（真实听歌，不伪造；记录实际播放秒数、起止 UTC、会话 ID）；
4. 正常触发一次上传，保存：时间、HTTP 状态、Content-Encoding/Type、原始 body 前 64 字节摘要、是否解压、JSON code、successfiles 是否含本次 fileName；不保存 Cookie；
5. 等待与轮询：
   - 近期播放：+15s、+30s、+60s、+5min、必要时更久；
   - 其他统计指标可能存在独立统计周期/延迟；不能只看一个接口一次结果；
6. 只读复查基线各项；若出现目标记录或相应增量且可归因，记录为 `SERVER_VERIFIED`；若仅协议接受但无入账，记录 `UPLOAD_ACCEPTED/Unconfirmed`；不得写成功；
7. 记录最终结论与原始时间戳、脱敏响应摘要；异常时保留证据并停止，不连续重试。

### 6.3 WebLog 独立验收步骤

1. 与 scrobble_v1 分开测试（不同日期/构建/开关，不在同一次播放同时启用两通道）；
2. 同基线采集；
3. 正常播放结束（`ended`）与手动切歌（`interrupt`）分别准备独立测试会话；短播、重复同曲等按离线验证后再决定是否纳入；
4. 保存请求/响应摘要、startplay/play 是否发送、`time/end`、是否 `code=200`；
5. 只读检查最近播放与其它统计；注意作者只报告最近播放 15-20s 更新（B 级），排行/时长没有历史证据，必须独立验证；
6. 任何“返回 200 但无入账”均记为 `UPLOAD_ACCEPTED/Unconfirmed` 或失败，不得视为成功。

### 6.4 对照用例矩阵（L4，需批准后按序执行）

| 编号 | 场景 | 观察点 |
|---|---|---|
| V1 | scrobble_v1 单曲自然结束 | 最近播放/排行/今日/周/月/累计 |
| V2 | scrobble_v1 中途切歌 | 是否产生 interrupt/是否入账 |
| V3 | scrobble_v1 短播（低于有效阈值） | 不上传/不入账；不误报 |
| V4 | scrobble_v1 暂停后恢复 | 只记一次会话；时长接近实际 |
| V5 | WebLog 正常结束 `ui` | 最近播放，其它统计 |
| V6 | WebLog 手动切歌 `interrupt` | 排行/时长是否变化 |
| V7 | WebLog 短播低于 heard 阈值 | 是否仅 startplay；最近播放入账情况 |
| V8 | 连续重复播放同曲（两次会话） | 是否两次计数/最近播放去重规则 |
| V9 | 网络中断后恢复/响应丢失 | 不盲目重复；不确定状态保留 |
| V10 | 上传被接受但服务端延迟更新 | 延时轮询后最终入账或保持 Unconfirmed |
| V11 | 风控/限流返回 | 停止重试、不绕过；记录错误分类 |

## 7. 诊断日志与安全记录格式

### 7.1 单次上传诊断记录（建议 JSONL，脱敏）

```json
{
  "ts": "2026-12-22T05:00:00Z",
  "channel": "scrobble_v1",
  "phase": "http_received",
  "httpStatus": 200,
  "contentType": "application/json",
  "contentEncoding": "gzip",
  "contentLengthHeader": 123,
  "bytesReceived": 123,
  "rawBodyHeadHex": "1f8b080000...",
  "decode": {"gzip": "ok", "json": "ok"},
  "serverCode": 200,
  "successFilesContains": true,
  "errorClass": "none",
  "accountKey": "hash:xxxxxxxx",
  "sessionId": "ls-...",
  "songId": "..."
}
```

规则：

- `rawBodyHeadHex` 最多固定字节数（建议 32-64B），仅用于协议诊断；不记录完整响应正文（可能含账号/会话信息）；
- 不记录 Cookie 值、Authorization、MUSIC_U、__csrf、密钥、完整可重放请求体；
- `accountKey` 仅哈希/脱敏；`fileName` 可记录为末尾短哈希，避免关联外部日志；
- 日志失败不影响播放/上传；
- 发布版本默认关闭详细原始字节日志，仅本地调试开关启用；诊断结束后可删除。

### 7.2 测试记录字段

每次测试保存：测试 ID、日期 UTC、构建 git SHA、通道、账号哈希、sessionId、歌曲 ID、sourceId、开始/结束 UTC、实际秒数/总时长、是否有效、HTTP 状态、Content-Encoding/Type、解压结果、JSON code、successfiles 是否命中、错误分类、基线/复查结果摘要、最终等级（L1/L2/L3/L4 通过/未确认）。不得保存真实 Cookie/密钥。

## 8. 通过标准与退出条件

- **L1 通过**：本地记录/统计与真实播放时长一致；暂停/seek/切歌/崩溃恢复/去重测试通过；无重复结算。
- **L2 通过**：所有 Mock 网络、响应格式（含 gzip/deflate）、超时、未知响应、TLS/HTTP 分类测试通过；无敏感信息泄露。
- **L3 通过**：协议层接受判定严格符合对应通道（scrobble_v1: code==200 且 successfiles 含 fileName；WebLog: code==200），且不把接受当入账。
- **L4 通过**：用户批准的真实账号测试中，账号可见的对应听歌数据（至少最近播放，或明确目标指标）出现与本次会话一致且可归因的变化；重复/延迟/风控记录清楚。
- 未达到 L4 时：功能只能标记“已实现协议上传/未验证入账”，不得在 UI 或总结中声称网易云听歌历史已同步。
- 任何阶段出现以下情况立即停止真实测试：凭证外泄风险、连续风控/429、无法确认是否已入账、服务端异常 5xx 持续、协议返回与预期不符。

## 9. 当前阶段尚未执行

- 未修改任何业务代码；
- 未向真实账号发送 scrobble_v1 或 WebLog 上报；
- 未执行上述新增 Mock gzip/deflate 测试（属于后续实施工作）；
- 未验证真实账号入账；L4 等待用户明确批准。

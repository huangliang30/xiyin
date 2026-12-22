# ListenSync 第三阶段：scrobble_v1 上传故障诊断

- 文档版本：v1.0（只读诊断，未修改业务代码、未发送真实账号上报）
- 日期：2026-12-22
- 关联文档：
  - `docs/listensync_v3_scrobble_v1_review.md`（协议与 C++ 实现审查）
  - `docs/listensync_v3_weblog_review.md`（dsh-music Weblog 审查）
  - `docs/listensync_v3_protocol_comparison.md`（两条通道对比与双通道架构）
  - `docs/listensync_v3_test_plan.md`（测试与真实验收方案）
- 证据等级：A=项目/上游源码直接证据；B=公开仓库、公开包或官方文档；C=仍需实测确认

## 1. 结论摘要

1. `invalid upload response` 的准确抛出位置是 `NeteaseMusic/src/scrobble_v1.cpp:144`，在 `uploadOne()` 的响应解析阶段。
2. 该字符串只在以下条件同时成立时出现：
   - HTTP 状态码已通过 2xx 检查（非 2xx 在 125-139 行提前返回）；
   - `netease::parseJson(resp.body)`（`scrobble_v1.cpp:121`）抛出异常，`parsed=false`。
3. **最可能根因（高置信度，仍需真实响应日志最终确认）**：客户端发送了 `Accept-Encoding: gzip,deflate`（`scrobble_v1.cpp:85`），但 WinHTTP 读取层没有解压响应，`netease::httpRequest` 也不保存 `Content-Encoding`（`netease_http.cpp:135-174`）；把压缩后的二进制响应当 JSON 解析，必然失败。上游 JS 使用 axios，而 axios 在未显式关闭 `decompress` 时会按 `Content-Encoding` 自动解压 gzip/deflate（见 §5）。这与“本地记录正常、所有上传都报同一 `invalid upload response`、普通读取接口正常”的现象一致。
4. 该错误**不是**网络超时/TLS/HTTP 4xx-5xx，也不是 PLV/PLD 生成、NCBL 封装、ChaCha20、RSA、zstd 或 multipart 的已经证实错误：这些部分有上游向量与本地 Mock 测试通过；错误发生在发送成功并收到 2xx 响应之后。
5. 由于 `uploadOne` 在解析失败后把错误分类为 `ServerRejected`、`retryable=false`（`scrobble_v1.cpp:141-145`），上层 `ListenSync::markUploadFailed` 直接把记录置为 `UPLOAD_FAILED`，不会进行自动重试；PLV 解析失败后也不会继续上传 PLD。
6. 截图中的本地统计正常，是因为每日/累计统计完全在 `ListenSync::finalize()` 中本地结算，与上传响应无关。

## 2. 当前 C++ 调用链

### 2.1 模块与职责

| 模块 | 当前文件/位置 | 职责 |
|---|---|---|
| ListenSync | `src/listen_sync.hpp/.cpp`（五态枚举 `src/listen_sync.hpp:17` 起） | 本地会话、播放时长、五态状态机、队列、服务端核对 |
| ListenRecord/PlaySession | `src/listen_sync.hpp` 的 `PlaySession` | 会话 ID、歌曲/来源、实际播放时长、状态、PLV/PLD 子状态、重试/错误、核对字段 |
| ListenQueue（当前内嵌在 ListenSync） | `src/listen_sync.cpp` 的 `pending_`/`history_`/`save()`/`load()` | 持久化、去重、退避、恢复；当前没有独立文件类 |
| App 调度 | `src/main.cpp`（`pumpListenUpload`、`listenWorker`、`receive(fListenUpload)`） | 事件驱动结算与上传，不在音频线程执行网络 |
| ScrobbleV1Adapter | `src/scrobble_v1.hpp/.cpp` | 构造上下文/PLV/PLD、NCBL、multipart、HTTP、响应判定 |
| NCBLEncoder | `src/ncbl.hpp/.cpp` | PLV/PLD JSON、记录封装、ChaCha20、RSA-256 wrap、zstd、NCBL、multipart |
| HTTP 模块 | `src/netease_http.hpp/.cpp` | WinHTTP 请求、读取原始响应体、超时、响应大小上限 |
| Web 响应 JSON 解析 | `src/netease_json.cpp` | WinRT `JsonObject::Parse`，不负责解压或探测二进制 |
| 状态更新 | `src/listen_sync.cpp` 的 `markUploadProgress()` / `markUploadFailed()` / `markVerificationAttempt()` | 五态与核对状态迁移 |
| 服务端入账核对 | `src/main.cpp` `verifyListenSessions()` + `src/netease_provider.cpp` `listenServerData()` | 只读比对最近播放/今日/周排行；只读，不参与上传判定 |

### 2.2 上传调用顺序（A 级）

```text
App::pumpListenUpload()
  └─ listensync::ListenSync::nextPending()
  └─ listensync::ListenSync::markSending()              // 先持久化投递未知状态
  └─ listenWorker.post(...)
       ├─ provider->listenAccountSession()              // 账户 cookie 只在内存中
       ├─ scrobblev1::makeContext(accountId, cookieHeader)
       └─ scrobblev1::upload(ctx, song, source, playedSec, totalSec,
                             plvAlreadyAccepted, pldAlreadyAccepted)
            ├─ ncbl::buildMetaJson(ctx)
            ├─ ncbl::buildCookieStr(ctx)
            ├─ ncbl::buildRecords(...)                  // PLV / PLD records
            └─ uploadOne(...) (先 PLV；成功后才上传 PLD)
                 ├─ ncbl::randomMaterial()
                 ├─ ncbl::encryptNCBL(metaJson, recordsBody, random)
                 ├─ ncbl::buildMultipart(payload, boundary, fileName)
                 ├─ netease::httpRequest(...)           // WinHTTP 原始字节
                 └─ netease::parseJson(resp.body)      // 失败 -> invalid upload response
  └─ receive(fListenUpload) 在 UI 线程更新 ListenSync / 触发核对
```

主要 C++ 位置（A 级）：

- `src/main.cpp:1773`：`scrobblev1::upload(...)` 在 `listenWorker` 中调用。
- `src/main.cpp:1424-1439`：上传结果的分发与 `markUploadProgress` / `markUploadFailed`。
- `src/scrobble_v1.cpp:53-179`：`uploadOne()` 全部请求/响应逻辑。
- `src/scrobble_v1.cpp:204-...`：`upload()` 的 PLV→PLD 顺序。
- `src/listen_sync.cpp:413-437`：PLV/PLD 接受子状态写入；`439-459`：失败/重试/耗尽处理。
- `src/listen_sync.cpp:264`：本地有效播放才进入 `UploadPending`；无效只进 `LocalRecorded`。

## 3. `invalid upload response` 的准确定位与触发条件

### 3.1 源码（A 级）

`src/scrobble_v1.cpp:118-145`：

```cpp
netease::Json root;
bool parsed = true;
try {
    root = netease::parseJson(resp.body);
} catch (...) {
    parsed = false;
}
if (resp.status == 401 || resp.status == 403) { ... return r; }
if (resp.status == 429) { ... return r; }
if (resp.status < 200 || resp.status >= 300) { ... return r; }
if (!parsed) {
    r.error = UploadErrorClass::ServerRejected;
    r.retryable = false;
    r.errorDetail = "invalid upload response";
    return r;
}
```

因此完整的触发条件为：

1. `netease::httpRequest()` 正常返回（没有抛网络/超时/响应过大异常）；
2. 返回的 HTTP 状态码在 `[200,299]`；
3. `netease::parseJson(resp.body)` 抛出异常，`parsed=false`。

它**不是**以下情况产生的：

- HTTP 非 2xx：会先返回 `server authentication rejected` / `server rate limited` / `HTTP N`；
- 网络失败/超时/TLS：由 `httpRequest()` 异常分支处理（`scrobble_v1.cpp:90-115`）；
- HTTP 响应体超过 `256 KiB`：`httpRequest()` 会抛“服务响应过大”，被当前 catch 归入网络类，不会走到本字符串；
- `successfiles` 缺文件名：只有 JSON 成功解析后才会判断，结果会是 `server code 200` / 其他业务拒绝文本，不会得到 `invalid upload response`。

### 3.2 响应解析器行为（A 级）

`src/netease_json.cpp:10-16`：

```cpp
Json parseJson(std::string_view body) {
    try {
        auto text = winrt::to_hstring(std::string(body));
        return JsonObject::Parse(text);
    } catch (...) {
        throw std::runtime_error("服务返回数据格式异常");
    }
}
```

- 仅支持 JSON **object**（`JsonObject::Parse`）；
- `winrt::to_hstring(std::string(body))` 按 UTF-8 解释原始字节；
- 对 gzip/deflate 二进制、空串、HTML、纯文本、顶层 JSON 数组、非法 UTF-8/BOM 等都会抛异常；
- 没有任何 `Content-Encoding`/gzip/deflate 处理，也没有“空响应/HTML/压缩响应”区分。

## 4. 请求与响应处理流程

### 4.1 请求（A 级，`src/scrobble_v1.cpp:76-92`）

- `POST https://clientlog3.music.163.com/api/clientlog/encrypt/upload?multiupload=true`
- `Content-Type: multipart/form-data; boundary=...`
- `Referer: https://music.163.com/di`
- `User-Agent: Mozilla/5.0 (Windows NT 10.0; WOW64) ... NeteaseMusicDesktop/${ctx.app.version}`（默认 `3.1.35`）
- **`Accept-Encoding: gzip,deflate`**
- `Accept-Language: zh-CN,zh;q=0.8`
- Cookie：`ncbl::buildCookieStr(ctx)`（`os=pc`、`MUSIC_U`、`__csrf`、`NMTID` 等；由 NCBL context 生成）
- `maxBody=256 KiB`，超时默认 15 秒（`scrobble_v1.cpp:92`）
- 请求体为 NCBL 二进制 multipart，完整细节见 `listensync_v3_scrobble_v1_review.md`。

### 4.2 HTTP 读取层（A 级，`src/netease_http.hpp:12-30`、`src/netease_http.cpp:105-174`）

`netease::HttpResponse` 只有 `status / body / location / setCookies`，没有 `Content-Type`、`Content-Encoding`。

`httpRequest()` 关键行为：

- 把调用方传入的 Headers 原样发送（`netease_http.cpp:108-118`）；
- `WinHttpSendRequest` → `WinHttpReceiveResponse`；
- 只查询状态码、`Location`、`Set-Cookie`（`135-158`）；
- 用 `WinHttpReadData` 循环把收到的字节直接 `append` 到 `out.body`（`160-174`）。

**没有任何地方调用 `WinHttpQueryHeaders(WINHTTP_QUERY_CONTENT_ENCODING)`，没有调用 `WinHttpSetOption(WINHTTP_OPTION_DECOMPRESSION, ...)`，也没有 gzip/deflate 解压逻辑。** 请求头还主动告诉服务端“我可以接收 gzip,deflate”。

### 4.3 响应进入业务层（A 级）

- `resp.body` 的原始字节直接交给 `netease::parseJson(resp.body)`（`scrobble_v1.cpp:121`）；
- 解析成功后才检查 `code==200` 与 `data.successfiles.includes(fileName)`（`scrobble_v1.cpp:147-163`）；
- 解析失败 → `ServerRejected / invalid upload response / retryable=false`（`141-145`）；
- App 收到 `retryable=false` → `ListenSync::markUploadFailed` 立即置 `UploadFailed`（`listen_sync.cpp:448-453`），不会重试。

## 5. 可能原因、证据与排序

| 排位 | 可能原因 | 证据 | 置信度/状态 |
|---|---|---|---|
| 1 | **服务端返回 gzip/deflate 压缩 JSON；C++ 未解压直接解析** | ① 请求显式带 `Accept-Encoding: gzip,deflate`（A：`scrobble_v1.cpp:85`）；② `httpRequest()` 只读原始字节且不查 `Content-Encoding`（A：`netease_http.cpp:135-174`、`netease_http.hpp:12-17`）；③ Microsoft 官方文档：`WINHTTP_OPTION_DECOMPRESSION` 需显式启用，“**By default, WinHTTP will deliver compressed responses to the caller unmodified**”（B：Microsoft Learn Option flags）；④ 上游 `ncbl.js:439` 也发送相同 `Accept-Encoding`，但 axios `lib/adapters/http.js:1436-1463` 在 `decompress !== false` 时根据 `content-encoding` 用 zlib 解压 gzip/deflate（B：axios 1.22.0 包源码）；⑤ 现有 Mock 测试只返回未压缩 JSON（A：`tests/scrobble_v1_mock_test.cpp:118-120`），不会发现此问题 | **高置信度主因；最终需真实响应头/前导字节确认（C 级）** |
| 2 | 服务端返回空响应（200/204 无 body） | 空串进入 `parseJson` 必然抛错；上游 axios 对空串得到 `resp.data=""`，不会抛异常，但业务 `successfiles` 判定也会失败；本项目会显示 `invalid upload response` 而不是“空响应” | 可能，但无法解释为何所有上传；C 级 |
| 3 | 服务端返回 HTML/纯文本（WAF、风控页、网关错误页） | 2xx + 非 JSON；C++ 报 invalid；上游会得到字符串而非对象；无当前响应原文证据 | 可能，C 级 |
| 4 | 返回顶层 JSON 数组/JSON 字符串/BOM/非 UTF-8 | `JsonObject::Parse` 仅接受对象；dsh-music/axios 的 `JSON.parse` 可接受数组；没有响应原文证据 | 低到中，C 级 |
| 5 | 响应体被截断 | 只有 `WinHttpReadData` 出错才会抛错（异常分支）；正常读到 0 结束；超过 256 KiB 会直接抛“服务响应过大”，不会成为 `invalid upload response` | 低 |
| 6 | scrobble_v1 请求协议/加密/压缩/multipart 错，导致服务端回非 JSON 错误页 | NCBL 主向量、空 body、多帧向量、RSA、ChaCha 均与上游一致（A 级本地测试；见 `listensync_v3_scrobble_v1_review.md`）；但这不能证明服务端业务接受 | 低；仍需抓包/日志确认 |

### 5.1 为什么不是“上传协议本身已经证实有错”

- C++ `ncbl.cpp` 的 RFC 8439 ChaCha20、RSA-256 wrap、zstd、NCBL 头/帧/空 body/多帧、PLV/PLD 黄金向量、`_addrefer` 均通过对照测试（A 级；`tests/ncbl_test.cpp`、`docs/listensync_v1_protocol_analysis.md`）。
- `scrobble_v1.cpp` 的 URL、Header、Cookie 结构、multipart 结构、PLV→PLD 顺序、`successfiles.includes(fileName)` 判定与上游 4.42.0 对齐（A 级；详见 review 文档）。
- 但“请求格式对齐/服务器收到请求”不等于“服务端业务接受”；响应端问题正好位于发送之后。

## 6. 截图记录映射（A 级推导）

截图背景（用户提供）：第 1 条 `1:27 / 3:00`、49%，状态“本地已记录、异常”；第 2-5 条 100%，状态“上传失败”，错误 `invalid upload response`。

| 记录 | 本地状态解释 | 上传状态解释 |
|---|---|---|
| 第 1 条 1:27/3:00 = 48.9% | `ListenSync::finalize()` 默认 `validRatio=0.90`；低于阈值 → `LocalRecorded`，不进入上传队列（`listen_sync.cpp:259-264`）；“异常”对应 `recovered` 标记（应用退出/崩溃恢复会话时 `load()` 以 `recovered=true` 结算，`listen_sync.cpp` 加载恢复路径；界面 meta `(r.recovered?" · 异常恢复":"")`） | 未上传，不是 `invalid upload response` 责任 |
| 第 2-5 条 100% | 本地有效 → `UploadPending` | `uploadOne()` 收到 2xx 但 `parseJson` 失败 → `invalid upload response`，`retryable=false` → `markUploadFailed` → `UploadFailed`，`retryCount=1`；PLV 失败，PLD 未发送；不会进入 `UPLOAD_ACCEPTED` 或 `SERVER_VERIFIED` |
| 每日统计正常 | `finalize()` 已在本地累计 `actualListenSeconds` 到 `days/songs/artists`（`listen_sync.cpp:273-296`） | 服务端未入账不影响本地统计 |

注意：上述“异常”的界面文案对应 `recovered`（异常恢复）或界面展示摘要；不是上传错误分类。若需要精确确认某条记录的 `recovered/clockAnomaly` 值，应只读查看本机持久化的 `listen-sync-v1.txt`（文档不在此处输出账号数据）。

## 7. 建议的安全诊断日志（后续实施，不在本轮改代码）

在允许实施后，为上传链路增加最小诊断（默认关闭，或仅本地调试开关）：

- 请求：时间、通道名、目标 host/path、HTTP 方法、Content-Type（不含 Cookie）、实际请求体字节数、耗时；
- 响应：HTTP 状态码、Content-Type、Content-Encoding、声明 Content-Length、实际读取字节数、**原始 body 前 32-64 字节的十六进制**（用于判断 `1f 8b` gzip、`78 01/9c/da` zlib/deflate、`28 b5 2f fd` zstd、`{` JSON、`<` HTML）、第一段解码失败原因；
- 阶段标记：`http_received → content_decode → json_parse → business_check`；
- 业务：code、是否有 successfiles、successfiles 数量、是否包含随机 fileName（不记录敏感值）。

禁止记录：`MUSIC_U`、完整 Cookie、`__csrf`、RSA/ChaCha 密钥、完整可重放的加密请求体、账号标识原文（使用哈希/脱敏）。当前结构缺 `Content-Encoding` 字段，后续需在不泄露 header 的前提下记录它的布尔/枚举值。

## 8. 已确认 / 未确认

### 已确认（A 级）

- 错误字符串位于 `src/scrobble_v1.cpp:144`。
- 触发条件：HTTP 2xx 且 `parseJson` 抛异常且不是前三种状态。
- 请求发送 `Accept-Encoding: gzip,deflate`（`scrobble_v1.cpp:85`）。
- `netease::httpRequest()` 不保存/不使用 `Content-Encoding`、不解压；按原始字节 append（`netease_http.cpp:135-174`）。
- `parseJson` 只做 UTF-8→JsonObject 解析，无任何解压。
- 现有 Mock 测试响应为未压缩 JSON，未覆盖压缩响应路径。
- 上游 axios 1.22.0 默认按 `content-encoding` 解压；WinHTTP 默认不解压（B 级官方/库文档）。
- `retryable=false` 会使记录直接 `UploadFailed`；PLV 失败不会发 PLD。

### 未确认（C 级，需真实响应头/前导字节或受控测试确认）

- 实际 `clientlog3.music.163.com` 的该次响应是否带 `Content-Encoding: gzip` 或 `deflate`、实际响应 body 是否压缩。
- 是否存在空响应/HTML/JSON 顶层非 object/BOM 的其它原因。
- 若解压后，业务 `successfiles` 是否能匹配；以及真实账号是否真正入账（见 `listensync_v3_test_plan.md` 的 L3/L4）。
- 该记录在“响应无法解析”时 PLV 是否已在服务端入账（不能仅凭 HTTP 2xx 判断，重试前需谨慎并做只读核对）。

## 9. 最值得先做的下一项检查

在用户批准后做一次**本地可重复的诊断**：给 `httpRequest` 或 `scrobble_v1` 临时（或测试开关）记录响应头 `Content-Encoding/Content-Type/Content-Length` 与 body 前 64 字节十六进制；不需要打印 Cookie/密钥。最直接的对照是：

1. 保持 `Accept-Encoding: gzip,deflate`：若看到 `Content-Encoding: gzip` 且首字节 `1f 8b`，即可确认根因；
2. 仅移除该请求头（或启用 WinHTTP 自动解压）后再次测试：若返回普通 JSON，`invalid upload response` 消失，则闭环验证。

在此之前，不得把当前上传视为协议实现失败或服务端入账成功；也不能盲目重发已发送的 PLV/PLD。

## 10. 本机持久化记录的只读核对（C 级辅助证据）

只读解析本机 `%LOCALAPPDATA%\NeteaseMusic\listen-sync-v1.txt`（v2 格式，不输出账号/Cookie/歌曲标识）得到：

- 待处理队列共 4 条；4 条全部为 `syncState=4`（`UPLOAD_FAILED`）；
- `retryCount=1`；`errorClass=server_rejected`；`errorDetail=invalid upload response`；
- `plvAccepted=0`、`pldAccepted=0`、`deliveryUnknown=0`；
- 完成度分别为 0.999、0.999、1.0、1.0。

这说明线上记录确实在 PLV 响应解析阶段失败并被立即置为最终失败，与 §6 的截图映射一致。注意该文件中的 `uploadHttpStatus=0`、`uploadServerCode=0` **不能解释为没有 HTTP 响应**：`ListenSync::markUploadFailed()` 当前只保存错误分类/文本/重试信息，不写 `uploadHttpStatus/uploadServerCode`（只有 `markUploadProgress()` 才写这两个字段）；而 `invalid upload response` 只在 `resp.status` 为 2xx 的代码路径出现（`scrobble_v1.cpp:125-145`）。这也是后续应修复的诊断信息缺口。

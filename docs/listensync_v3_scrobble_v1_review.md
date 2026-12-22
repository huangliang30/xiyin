# ListenSync 第三阶段：scrobble_v1 上游源码与 C++ 实现审查

- 文档版本：v1.0（只读源码审查）
- 日期：2026-12-22
- 上游包：`@neteasecloudmusicapienhanced/api@4.42.0`（npm `dist-tags.latest=4.42.0`，tarball `https://registry.npmjs.org/@neteasecloudmusicapienhanced/api/-/api-4.42.0.tgz`）
- 本地 C++ 参考：`NeteaseMusic/src/ncbl.cpp`、`src/scrobble_v1.cpp`、`src/listen_sync.cpp`、`src/netease_http.cpp`
- 关联故障诊断：`docs/listensync_v3_failure_diagnosis.md`

## 1. 上游文件与依赖（A 级）

| 文件/字段 | 位置 | 内容 |
|---|---|---|
| 包名/版本 | `package/package.json:2-3` | `@neteasecloudmusicapienhanced/api`，`4.42.0` |
| Node 要求 | `package/package.json:41-43` | `engines.node >= 22` |
| HTTP 依赖 | `package/package.json:64-82` | `axios: ^1.22.0`；无独立 zstd npm 依赖；`fzstd` 存在但 `ncbl.js` 未引用 |
| 入口 | `package/module/scrobble_v1.js`（134 行） | `/scrobble/v1` 业务入口 |
| NCBL 实现 | `package/util/ncbl.js`（481 行） | ChaCha20、RSA-256、NCBL、PLV/PLD、multipart、axios 上传 |

本研究环境 Node 为 `v24.22.3`；`zlib.zstdCompressSync` 可用，因此当前上游分支实际选择 zstd。

## 2. scrobble_v1 调用链（A 级）

```text
/scrobble/v1
  → module/scrobble_v1.js
      参数：id（数字 >0）、time（数字 >0）；total 默认 time；sourceid/sourceId、source；name/artist/bitrate/level/vip
      → cookie 解析，cookieObj.os='pc'（scrobble_v1.js:42-44）
      → extractContext(cookieObj)（ncbl.js:282-321）
      → token = MUSIC_U，缺失返回 401（scrobble_v1.js:47-55）
      → song = {id,name,artist,bitrate:320,level:'exhigh',vip,time:total}（58-66）
      → source = {id: sourceid||String(song.id), type:'track', name: source||'list'}（67-71）
      → metaJson = buildMetaJson(ctx)；cookieStr = buildCookieStr(ctx)（73-74）
      → ts = floor(Date.now()/1000)；played = min(time,total)（76-77）
      → PLV body = buildRecords([{time:ts, action:'_plv', data:buildPlv(...)}])（79-81）
      → PLD body = buildRecords([{time:ts, action:'_pld', data:buildPld(...,played)}])（82-84）
      → doUpload(PLV)：encryptNCBL(meta, plvBody) → multipart → axios POST
      → 仅在 PLV 成功后 doUpload(PLD)
      → 两者成功且 successfiles 均含随机 fileName → code 200
```

要点：

- `scrobble.js`（旧）路径不使用 `ncbl.js`；`scrobble_v1.js` 直接使用 axios，不走 api-enhanced 自有 request 包装（A 级：`scrobble_v1.js:6-16, 86-133`）。
- `doUpload()` 的 `success` 条件是：
  `code === 200 && respBody?.data?.successfiles?.includes?.(fileName)`（A 级：`ncbl.js:451-452`）。
- 旧实现中 `_plv`/`_pld` 是同一调用时间戳构造，但两次上传独立；PLV 上传成功才进行 PLD。

## 3. NCBL、PLV/PLD 与字节布局（A 级，逐行对照）

### 3.1 记录与 PLV/PLD

- `buildRecord`：`[time, action, JSON.stringify(data)].join('\x01')`；`buildRecords` 将多条记录直接拼接，无尾部分隔符（`ncbl.js:183-191`）。
- PLV：`action='_plv'`，字段顺序与值见 `ncbl.js:194-233`：
  - `mode: "circulation"`, `download: 0`, `alg: ""`, `status: "front"`, `id: String(song.id)`, `bitrate`, `type: "song"`, `is_listentogether: 0`, `source: source.name`, `is_heart: 0`, `resource_ratio: ""`, `resource_time: song.time`, `musiceffect_id: ""`, `app_mode: 2`, `bitrate_level`, `_addrefer`, `_multirefers[5]`, `vipType: ctx.auth.vipType`, `fee: 1`, `file: 4`, `rightSource: 0`, `sourceId`, `sourcetype: "track"`, `libra_abt: ""`, `channel`, `curStartChannel: ""`。
  - `_addrefer`（`ncbl.js:196`）：
    `[F:63][{now}#933#{version}#{versionCode}#c9156c3][e][2][23][cell_pc_songlist_song:2|page_pc_songlist_songflow|page_mine_like_music][{song.id}:song:x:x|:::|{source.id}:list::]`
  - `_multirefers`（`197-203`）固定 5 项，其中第三项含 `[我喜欢的音乐:spm::|:::]`。
- PLD：`action='_pld'`，字段见 `ncbl.js:235-279`；在 PLV 基础上包含：
  - `time: played`、`realtime: played`、`musiceffect_id: "1001"`、`app_mode: 1`、`lyriceffect: "default"`、`displayMode: "classic"`、`fee: 8`、`end: "interrupt"`。
  - `_addrefer`（`ncbl.js:237`）：`[F:63][{now}#616#...#c9156c3][e][2][92][btn_pc_cover_play|cell_pc_songlist_song:6|page_pc_songlist_songflow|page_mine_like_music][:::|{song.id}:song:x:x|:::|{source.id}:list::]`
  - `_multirefers`（`238-244`）固定 5 项 `[F:26][s][87/81/75/69/63][_ai]`。
- `played = min(query.time, query.total)`；`song.time` 是总时长（秒）。`song.vip` 在 PLV/PLD 字段中未直接使用，`vipType` 来自 `ctx.auth.vipType`。

### 3.2 NCBL v3 结构

常量（`ncbl.js:107-111`）：magic `NCBL`、version 3、固定头 70 字节、meta type `0x4343`、`maxFrame 0x8000`（32768）。

固定头（全部小端）：

| 偏移 | 长度 | 字段 |
|---|---|---|
| 0 | 4 | `NCBL` |
| 4 | 4 | version = 3（u32 LE） |
| 8 | 2 | headerLen = 70 + metaBlock 长度（u16 LE）；即 trailing 起点 |
| 10 | 16 | uuid（默认 v4 置位；opts.uuid 时不改位） |
| 26 | 32 | keyB = rsaWrap(keyA) |
| 58 | 4 | baseSeq（默认 2 字节随机） |
| 62 | 4 | lastSeq = baseSeq + frameCount - 1 |
| 66 | 4 | trailingLen = 所有 frame 的总字节数 |

- meta block 位于固定头之后（偏移 **70**，不是 headerLen）：`u16 type=0x4343` + `u16 cipherLen` + `ChaCha20(keyB, counter, nonce, metaBuf)`；`headerLen = 70 + 4 + metaCipherLen`（`ncbl.js:139-149`）。
- body：**先压缩**（`ncbl.js:151-152`），再切片；每片 `u16 cipherLen + u32 seq + ChaCha20(keyA, counter, nonce, slice)`；循环条件保证空 body 仍有一个空帧（`ncbl.js:153-168`）。
- 每个数据帧都使用**同一个** `counter`（由 uuid 后 4 字节 LE `>>> 2` 得到）；不是逐帧递增 counter。
- 细节：metadata 用 `keyB`；data frames 用 `keyA`；没有 MAC/签名；`lastSeq = baseSeq + frameCount - 1`。

### 3.3 密钥、RSA 与 ChaCha20

- `keyA`：32 字节随机；若 `keyA[0] >= 0xA3` 则置 `0xA2`（`ncbl.js:125-126`）。`opts.keyA` 注入也会执行 clamp。
- `RSA-256 wrap`（`ncbl.js:70-104`）：
  - `N = 0xfd90bd466ff9bc8a3fec2fbcf263b90d5c564879fa5d7aab89b31c1d5cb4139d`
  - `e = 65537`
  - `keyB = be32(modPow(beToBig(keyA), e, N))`，无填充（教科书 RSA 公钥运算）。
- ChaCha20（`ncbl.js:10-68`）：RFC 8439 原始 IETF 流（32B key、12B nonce、32-bit counter、20 轮、64B block、无 Poly1305）；上游已用 RFC 8439 §2.3.2 向量验证。
- nonce = `uuid[0..11]`；counter = `u32le(uuid[12..15]) >>> 2`；`baseSeq` 为 16-bit 随机扩展为 u32。
- 压缩（`ncbl.js:113-118`）：`zlib.zstdCompressSync` 存在用 zstd，否则 `zlib.gzipSync`；NCBL 头无压缩算法字段；研究环境 Node 24.22.3 使用 zstd。

### 3.4 multipart 与上传

`ncbl.js:356-379`：

- boundary = 去掉 `-` 的 32 位 hex UUID；
- fileName = `op_${10000..99999}_0_${1..4294967295}`；
- 只有一个 form-data part，name=`file`，part 的 `Content-Type` 为 `multipart/form-data`；
- 头尾严格 CRLF，payload 是原始 NCBL 二进制。

`doUpload`（`ncbl.js:426-455`）：

- URL：`https://clientlog3.music.163.com/api/clientlog/encrypt/upload?multiupload=true`；
- POST；headers：multipart Content-Type、`Referer: https://music.163.com/di`、桌面 UA（含 `NeteaseMusicDesktop/${ctx.app.version}`）、**`Accept-Encoding: gzip,deflate`**、`Accept-Language: zh-CN,zh;q=0.8`；Cookie 为 `buildCookieStr`；
- `timeout: 15000`、`maxBodyLength: 10 MiB`、`validateStatus: () => true`；
- 依赖 axios 自动解压响应和 JSON 解析。

## 4. 响应处理差异（关键）

### 4.1 上游 axios

`@neteasecloudmusicapienhanced/api@4.42.0` 依赖 `axios ^1.22.0`（A：`package.json:66`）。实际 `axios@1.22.0` `lib/adapters/http.js`（B：npm 包源码）：

- `decompress` 未显式设为 `false` 时进入解压分支：
  `if (decompress !== false && res.headers['content-encoding'])`（`http.js:1436`）；
- gzip/x-gzip/compress：`zlib.createUnzip(...)`（`1443-1454`）；deflate：ZlibHeaderTransformStream + createUnzip（`1455-1463`）；
- 解压发生在 axios 把 `resp.data` 交给调用方之前。因此上游 `ncbl.js` 的 `respBody` 是解压后的对象。

### 4.2 C++ 当前实现

- `scrobble_v1.cpp:85` 发送 `Accept-Encoding: gzip,deflate`；
- `netease_http.cpp:135-174`：读取 `WinHttpReadData` 得到的**原始字节**，直接 `out.body.append(...)`；不查询 `Content-Encoding`，不设置 `WINHTTP_OPTION_DECOMPRESSION`，无 zlib/gzip/deflate 解码；
- `netease_http.hpp:12-17`：`HttpResponse` 没有 `Content-Encoding`/`Content-Type` 字段；
- `netease_json.cpp:10-16`：`winrt::to_hstring(resp.body)` → `JsonObject::Parse`，把压缩二进制（或空/HTML）直接当 JSON 文本解析，抛异常；
- `scrobble_v1.cpp:141-145`：解析失败 → `ServerRejected`、`retryable=false`、`errorDetail="invalid upload response"`；
- **结论**：这是 C++ 与上游在响应处理层的确定差异；是否就是线上 `invalid upload response` 的直接触发原因，需要在允许实施后用 `Content-Encoding`/原始字节日志确认（C 级）。

### 4.3 其它差异与风险

| 项目 | 上游 JS | C++ | 评估 |
|---|---|---|---|
| 响应压缩 | axios 自动解压 gzip/deflate/br | 原始字节直接给 WinRT JSON | **关键差异，优先确认** |
| 响应空 body | axios `resp.data=''`，不抛；业务检查失败 | `parseJson("")` 抛 → `invalid upload response` | 次级可能；错误分类不够精确 |
| 响应非 JSON（HTML 等） | `resp.data` 为字符串，业务检查失败 | `parseJson` 抛 → 同一错误 | 次级可能；建议区分 bad content |
| JSON 顶层数组/字符串 | JSON.parse 接受，随后字段检查失败 | `JsonObject::Parse` 只接受对象 → 抛 | 低概率；需真实响应确认 |
| 状态码处理 | `validateStatus:()=>true` 后检查成功字段 | 先返回 401/403/429/非 2xx，再解析 JSON | 正确方向；错误分类比上游更细 |
| zstd 实现 | Node 24.22.3 内置 `zlib.zstdCompressSync` | vendored zstd 1.6.0 `ZSTD_compress(level 3)` | 测试向量逐一匹配；通用字节流/服务端接受度仍需真实验证 |
| gzip fallback | Node 无 zstd 时 gzip | C++ 固定 zstd，未实现 gzip fallback | 当前 Node 24 参考路径为 zstd；C 级确认服务端两者接受情况 |
| `time` 时间戳 | 上传调用时 `Math.floor(Date.now()/1000)` | 上传时 `nowMs/1000` | 对齐 |
| `id` 类型 | `String(song.id)`（PLV/PLD JSON） | `jsonStr(std::to_string(song.id))` | 对齐 |
| `sourceId` 空值 | `String(query.sourceid || ... ) || songId` | `source.id` 空则 songId | 对齐（需保持） |
| Cookie 值 | 原样拼接（不 URL decode） | `extractContext`/`buildCookieStr` 保留 raw | 对齐 |
| Cookie/设备字段 | 从 cookie 取 deviceId/clientSign/JSESSIONID 等，可缺省为空串 | 同样取 cookie，缺省为空串（当前账号会话缺 deviceId、clientSign、JSESSIONID-WYYY 等） | 上游实现对齐，但账号是否接受缺省字段 **C 级** |
| `os` | 强制 `pc` | `extractContext` 设 `systemType="pc"` | 对齐 |
| 响应 `successfiles` | 要求数组含本次随机 fileName | 同 | 对齐（在能解析 JSON 的前提下） |
| 内容类型/头部保存 | axios 保留响应头 | HttpResponse 不保留 | 诊断能力缺口，非协议要求 |

## 5. C++ 已对齐项的测试证据（A 级）

- `tests/ncbl_test.cpp`（当前代码）：
  - RFC 8439 ChaCha20 向量通过；
  - RSA-256 wrap 向量 `6bbe1d33...11719` 通过；
  - NCBL 主向量（125B，zstd）、空 body（110B）、多帧（80125B，3 帧：32768/32768/14476，lastSeq=4662）逐字节/哈希通过；
  - PLV/PLD 黄金向量（834B/840B，`_addrefer` 模板含正确 `|:::|`）通过；
  - multipart 头部/尾部的精确 CRLF 与长度通过。
- `tests/scrobble_v1_mock_test.cpp`：
  - 本地 Mock HTTP 返回**未压缩 JSON**，验证 PLV/PLD 顺序、`successfiles` 缺失拒绝、`-460` 风控、连接中断返回未知、PLD 失败仅重试 PLD 等；
  - 该测试没有模拟 `Content-Encoding: gzip`，因此无法发现当前根因。
- `tests/listen_sync_test.cpp`：五态、PLV/PLD 子状态、投递未知、去重、账号隔离、恢复、时钟与旧格式迁移通过。
- 现有 C++ 模拟服务端测试全部以明文 JSON 响应，**不能证明真实服务端响应能被解析**。

## 6. 依赖与版本

| 组件 | 版本/来源 | 用途 |
|---|---|---|
| api-enhanced | `4.42.0`（npm latest；A 级） | 参考实现 |
| axios（上游） | `^1.22.0`；本次核查 1.22.0（B 级） | 自动解压 gzip/deflate |
| Node（研究环境） | `v24.22.3` | 上游 zstd 分支、生成向量 |
| Monocypher（C++ vendored） | 4.0.3，tag `ab2b16dd619ad5f6979a4fbe69cfa324a6fcc35f`，BSD-2-Clause OR CC0-1.0 | 原始 ChaCha20 |
| zstd（C++ vendored） | 1.6.0（`third_party/zstd/zstd.h` 版本宏 1.6.0），BSD License | 压缩 |
| Windows CNG | RSA-256 public wrap 使用 BCrypt；Win11 26300 实测通过；Win10 实机复核 C 级 | RSA keyB |
| 平台 | Windows 10/11 x64；C++20；WinHTTP | 运行环境 |

## 7. 结论

1. **scrobble_v1 的请求数据结构、NCBL 封装、ChaCha20/RSA/zstd、multipart 与现有上游 4.42.0 的关键字节/字段已在测试向量层面一致**（A 级；局部通用性未完全证明）。
2. **明确存在一个响应处理实现差异：C++ 声明 `Accept-Encoding: gzip,deflate` 却不做任何解压，直接按 UTF-8 JSON 解析原始响应；上游 axios 自动解压。** 这是 `invalid upload response` 最可能的直接原因（高置信，C 级需真实响应头/首字节确认）。
3. 另一个明确差异是错误分类粒度：空响应/HTML/非对象 JSON 都被压缩成同一 `invalid upload response` 且 `retryable=false`；后续实施应先修正响应解码与分类，再评估重试策略。
4. 当前不能宣称 scrobble_v1 已经在真实账号入账成功；需要 `listensync_v3_test_plan.md` 的受控验证。

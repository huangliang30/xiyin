# ListenSync 第二阶段：网易云 scrobble_v1 协议分析

- 文档版本：v1.0（研究稿）
- 日期：2026-12-21
- 研究范围：`@neteasecloudmusicapienhanced/api@4.42.0` 的 `module/scrobble_v1.js` 及其依赖的 NCBL/PLV/PLD/加密/压缩/multipart/上传实现
- 不在范围：C++ 类设计（见 `listensync_v1_cpp_design.md`）、完整测试用例（见 `listensync_v1_test_plan.md`）
- 本轮性质：只读调查与方案设计；**未修改业务代码、未向网易云账号提交任何记录**

## 0. 证据等级约定

| 等级 | 含义 |
|---|---|
| **A** | 直接从 npm 包 `@neteasecloudmusicapienhanced/api@4.42.0` 源码确认（含精确文件路径与行号） |
| **B** | 从公开仓库、RFC、官方文档、issue/PR 等公开来源确认 |
| **C** | 仍需真实抓包、本地对照或真实账号验证（明确标注“待抓包确认/待本地对照确认/待真实账号验证”） |

## 1. 上游源码清单与调用链

### 1.1 包与文件（A 级）

- npm 包：`@neteasecloudmusicapienhanced/api`，版本 **4.42.0**（`package/package.json:2-3`，npm registry `dist-tags.latest=4.42.0`）
- tarball：`https://registry.npmjs.org/@neteasecloudmusicapienhanced/api/-/api-4.42.0.tgz`
- 关键文件（提取自 tarball 的 `package/` 目录）：
  - `module/scrobble_v1.js`（134 行）
  - `util/ncbl.js`（481 行）
  - `util/config.json`（27 行：域名与 APP_CONF）
  - `module/scrobble.js`（86 行：旧通道，用于对比）
  - `server.js`（471 行）、`main.js`（61 行：路由与模块加载）
  - `public/docs/home.md`（`/scrobble/v1` 文档，2545-2555 行）
  - `package.json:41-43`：`engines.node >= 22`

### 1.2 路由（A 级）

- `server.js:74-77`：模块路由由文件名去掉 `.js` 后把 `_` 替换为 `/` 得到，因此 `module/scrobble_v1.js` → `/scrobble/v1`。
- `main.js:14-44`：全局加载 `module/*.js`，模块导出签名为 `(query, request)`；`scrobble_v1.js` **不使用**传入的 `request` 函数，而是直接 `axios` 上传（`scrobble_v1.js:6-16, 86-133`）。
- 本地 HTTP 接口文档：`public/docs/home.md:2545-2555`（`/scrobble/v1?id=…&sourceid=…&time=…`）。

### 1.3 完整调用链

```text
/server /scrobble/v1 (query: id, time, total, sourceid/sourceId, source, name, artist, bitrate, level, vip)
  └─ module/scrobble_v1.js
       ├─ 参数校验 (id>0, time>0)
       ├─ 读取 cookie → os='pc' → extractContext(cookieObj)  [util/ncbl.js:282-321]
       ├─ song/source 归一化
       ├─ buildMetaJson(ctx)  [util/ncbl.js:405-424]
       ├─ buildCookieStr(ctx) [util/ncbl.js:381-403]
       ├─ ts=floor(Date.now()/1000); played=min(time,total)
       ├─ PLV: buildRecords([{time:ts, action:'_plv', data:buildPlv(ctx,song,source)}]) [194-233]
       ├─ PLD: buildRecords([{time:ts, action:'_pld', data:buildPld(ctx,song,source,played)}]) [235-279]
       ├─ doUpload(PLV) → encryptNCBL(metaJson, plvBody) → buildMultipart(payload) → axios POST
       │     └─ 成功且成功条件满足后才继续 PLD
       └─ doUpload(PLD) → 同上 → 返回包装 JSON（code=200 或错误） [86-133]
```

## 2. 请求结构（A 级）

### 2.1 外部 HTTP 请求（`doUpload`）

证据：`util/config.json:19`、`util/ncbl.js:426-455`。

| 项 | 值 | 来源 |
|---|---|---|
| 域名 | `https://clientlog3.music.163.com`（`APP_CONF.clDomian3`） | `config.json:19` |
| 方法/路径 | `POST /api/clientlog/encrypt/upload?multiupload=true` | `ncbl.js:427` |
| `Content-Type` | `multipart/form-data; boundary=<32 位小写十六进制>` | `ncbl.js:356-368, 435-436` |
| `Referer` | `https://music.163.com/di` | `ncbl.js:437` |
| `User-Agent` | `Mozilla/5.0 (Windows NT 10.0; WOW64) AppleWebKit/537.36 (KHTML, like Gecko) Safari/537.36 Chrome/91.0.4472.164 NeteaseMusicDesktop/${ctx.app.version}` | `ncbl.js:438` |
| `Accept-Encoding` | `gzip,deflate` | `ncbl.js:439` |
| `Accept-Language` | `zh-CN,zh;q=0.8` | `ncbl.js:440` |
| `Cookie` | `buildCookieStr(ctx)`（见 §2.3；**原样拼接、不做 URL 编码**） | `ncbl.js:381-403, 441` |
| 请求体 | multipart，仅一个 `file` 字段，二进制 NCBL 载荷 | `ncbl.js:356-379` |
| 超时 | 15000 ms | `ncbl.js:445` |
| 请求体上限 | 10 MiB（axios `maxBodyLength`） | `ncbl.js:444` |
| 响应校验 | `validateStatus` 恒为 true（HTTP 状态不直接决定成功） | `ncbl.js:446` |

### 2.2 multipart 结构（A 级，`ncbl.js:356-379`）

- boundary：`randomUUID()` 去掉 `-` 后的 32 位十六进制（`ncbl.js:344-351, 357`）。
- 文件名：`op_${10000..99999}_0_${1..4294967295}`，**无扩展名**（`ncbl.js:358`）。
- 组装（`\r\n` 为 CRLF）：

```text
--{boundary}\r\n
Content-Disposition: form-data; name="file"; filename="{fileName}"\r\n
Content-Type: multipart/form-data\r\n
\r\n
\r\n
<payload 原始二进制 NCBL>
\r\n--{boundary}--\r\n
```

说明：`headerLines` 由 5 个元素以 CRLF 连接（`--boundary`、`Content-Disposition`、`Content-Type`、`''`、`''`），因此头结束处为两个连续 CRLF；part 的 `Content-Type` **就是 `multipart/form-data`**（不是 `application/octet-stream`）；无其他表单项（`ncbl.js:361-377`）。

### 2.3 客户端身份 / Cookie / 加密头（A 级）

`scrobble_v1.js:42-44` 把 `cookieObj.os` 强制设为 `'pc'`，后调用 `extractContext`（`ncbl.js:282-321`）：

| 上下文分组 | 字段 | 来源 / 默认值 |
|---|---|---|
| `app` | `id` / `urs` / `pid` | `cookieObj.appid || ''`；另两个空串 |
| | `nsm` | `cookieObj.WEVNSM || '1.0.0'` |
| | `cid` | `cookieObj.WNMCID || <3B random hex>.<Date.now()>.01.0` |
| | `channel` | `cookieObj.channel || 'netease'` |
| | `version` | `cookieObj.appver || '3.1.35'` |
| | `versionCode` | `cookieObj.versioncode || '205293'` |
| | `buildCode` / `buildType` / `packageId` | `cookieObj.buildver || ''` / `'release'` / `''` |
| `device` | `id` | `cookieObj.deviceId || cookieObj.sDeviceId || ''` |
| | `ti` | `cookieObj.NMTID || ''` |
| | `sign` | `cookieObj.clientSign || ''` |
| | `model` | `cookieObj.mode || cookieObj.mobilename || ''` |
| | `nnid` / `nuid` | `cookieObj._ntes_nnid || ','` / `cookieObj._ntes_nuid || ''` |
| | `csrf` | `cookieObj.__csrf || ''` |
| | `systemType` | `cookieObj.os || 'pc'`（v1 强制为 `pc`） |
| | `systemVersion` | `cookieObj.osver || 'Microsoft-Windows-10-Professional-build-19045-64bit'` |
| `auth` | `id` / `token` / `sessionId` / `vipType` | `uid || ''` / `MUSIC_U || ''` / `JSESSIONID-WYYY || ''` / `vipType || ''` |
| 其他 | `startTime` / `processId` | `Date.now()` / 10000..99999 随机；**在 `ncbl.js` 内仅被生成，未被后续输出使用**（A 级；服务端是否需要参见 §12 C 级） |

- `parseCookie` **不做 URL 解码**；注释明确指出 `MUSIC_U` 中的 `+` 不能 decode（`ncbl.js:323-341`）。
- `buildCookieStr`（`ncbl.js:381-403`）按固定顺序输出：`JSESSIONID-WYYY`, `MUSIC_U`, `NMTID`, `WEVNSM`, `WNMCID`, `__csrf`, `__remember_me=true`, `_iuqxldmzr_=33`, `_ntes_nnid`, `_ntes_nuid`, `appver=${version}.${versionCode}`, `channel`, `clientSign`, `deviceId`, `mode`, `ntes_kaola_ad=1`, `os`, `osver`，以 `; ` 连接，**值原样拼接**。
- `buildMetaJson`（`ncbl.js:405-424`）作为**明文 JSON 字符串**进入 NCBL 元数据块（NCBL 内用 `keyB` 加密）；键集合（顺序）：`JSESSIONID-WYYY, MUSIC_U, NMTID, WEVNSM, WNMCID, __csrf, _iuqxldmzr_, _ntes_nnid, _ntes_nuid, appver, channel, clientSign, deviceId, mode, ntes_kaola_ad, os, osver`。与 Cookie 字符串的差异：meta JSON **没有** `__remember_me`（Cookie 有）、没有 `appver` 分隔差异（两者都是 `version.versionCode`）、`_iuqxldmzr_` 值同为 `'33'`。
- 当前项目本机会话 Cookie 仅包含 `MUSIC_U`、`__csrf`、`NMTID`（以及 `MUSIC_A_T`/`MUSIC_R_T`/空 `MUSIC_SNS`），**没有** `deviceId`、`sDeviceId`、`clientSign`、`JSESSIONID-WYYY`、`_ntes_nnid`、`_ntes_nuid`、`appver`、`osver`、`vipType` 等；按上游代码这些会取空串或默认值（`os=pc`、`appver=3.1.35.205293`、Win10 osver 默认）。这些缺省值是否被服务端接受属于 **C 级：待真实账号验证**。

## 3. PLV / PLD 记录格式（A 级）

### 3.1 记录封装（`ncbl.js:183-191`）

- 字段分隔符：`FIELD_SEP = "\x01"`。
- 单条记录：`[time, action, json].join("\x01")`，即 `unix秒\x01action\x01JSON.stringify(data)`；`time` 为 `Math.floor(Date.now()/1000)`（`scrobble_v1.js:76`）。
- 一个 body 可含多条记录：`records.map(buildRecord).join("")`（**无换行、无分隔符、无长度前缀**，直接首尾相接）。
- 本模块每次上传的 body 只包含 1 条记录：PLV 上传 `action="_plv"`，PLD 上传 `action="_pld"`（`scrobble_v1.js:79-84`）。
- 记录 JSON 为 UTF-8 文本；整个 body 之后被压缩并分帧（§4/§5）。

### 3.2 输入归一化（`scrobble_v1.js:18-84`）

- `id`：`Number(query.id)`，必须 >0 且非 NaN；否则返回 400。
- `time`：`Number(query.time)`，必须 >0；否则返回 400。
- `total`：`Number(query.total) || playTime`（默认等于 `time`）。
- `sourceId`（内部 `source.id`）：`String(query.sourceid || query.sourceId || '')`，若为空则用 `String(songId)`。
- `sourceName`：`query.source || 'list'`。
- `song`：`{id, name||'', artist||'', bitrate||320, level||'exhigh', vip: query.vip===true||'true', time: totalTime}`。
- `source`：`{id: sourceId || String(songId), type:'track', name: sourceName}`。
- `played = Math.min(playTime, totalTime)`；`ts = floor(Date.now()/1000)`。
- 鉴权：解析 cookie 后强制 `os='pc'`；`MUSIC_U` 缺失时返回 `{status:401, code:401, msg:'缺少 MUSIC_U 鉴权令牌'}`（`scrobble_v1.js:35-55`）；不再有 `os=osx`。

### 3.3 PLV 结构（`_plv`，`ncbl.js:194-233`）

`buildPlv` 返回对象，字段顺序即 `JSON.stringify` 输出顺序（C++ 实现时建议保持顺序以保证逐字节一致）：

| 顺序 | 字段 | 值与来源 |
|---|---|---|
| 1 | `mode` | `"circulation"` |
| 2 | `download` | `0` |
| 3 | `alg` | `""` |
| 4 | `status` | `"front"` |
| 5 | `id` | `String(song.id)`（字符串） |
| 6 | `bitrate` | `song.bitrate`（默认 320） |
| 7 | `type` | `"song"` |
| 8 | `is_listentogether` | `0` |
| 9 | `source` | `source.name`（默认 `"list"`） |
| 10 | `is_heart` | `0` |
| 11 | `resource_ratio` | `""` |
| 12 | `resource_time` | `song.time`（总时长秒，`total`） |
| 13 | `musiceffect_id` | `""` |
| 14 | `app_mode` | `2` |
| 15 | `bitrate_level` | `song.level`（默认 `"exhigh"`） |
| 16 | `_addrefer` | 见下方模板 A（使用 `Date.now()` 毫秒时间戳） |
| 17 | `_multirefers` | 5 个字符串数组，见模板 B |
| 18 | `vipType` | `ctx.auth.vipType`（默认 `""`） |
| 19 | `fee` | `1` |
| 20 | `file` | `4` |
| 21 | `rightSource` | `0` |
| 22 | `sourceId` | `source.id`（字符串） |
| 23 | `sourcetype` | `source.type`（`"track"`） |
| 24 | `libra_abt` | `""` |
| 25 | `channel` | `ctx.app.channel` |
| 26 | `curStartChannel` | `""` |

`_addrefer` 模板（`ncbl.js:196`，`now=Date.now()` ms）：

```text
[F:63][{now}#933#{ctx.app.version}#{ctx.app.versionCode}#c9156c3][e][2][23][cell_pc_songlist_song:2|page_pc_songlist_songflow|page_mine_like_music][{song.id}:song:x:x|:::|{source.id}:list::]
```

`_multirefers`（`ncbl.js:197-203`）：

```text
"[F:26][s][18][_ai]"
"[F:26][s][12][_ai]"
"[F:63][{now}#933#{ctx.app.version}#{ctx.app.versionCode}#c9156c3][e][2][8][cell_pc_main_tab_entrance:6|page_pc_main_tab][我喜欢的音乐:spm::|:::]"
"[F:26][s][5][_ai]"
"[F:26][s][0][_ai]"
```

注意：`song.vip` 在 `scrobble_v1.js` 中解析，但 `buildPlv/buildPld` 内**未使用**；`vipType` 来自 `ctx.auth.vipType`。

### 3.4 PLD 结构（`_pld`，`ncbl.js:235-279`）

与 PLV 相同字段中未列出的部分保持同样取值：`mode/download/alg/status/id/type/is_listentogether/source/is_heart/resource_ratio/resource_time/bitrate/bitrate_level/vipType/file/rightSource/sourceId/sourcetype/libra_abt/channel/curStartChannel`。PLD 的独有/差异字段（按源码顺序）：

| 字段 | 值 |
|---|---|
| `time`（位于 `id` 之后） | `played = Math.min(playTime, totalTime)` |
| `realtime`（位于 `is_heart` 之后） | `played` |
| `musiceffect_id` | `"1001"` |
| `app_mode` | `1` |
| `lyriceffect` | `"default"` |
| `displayMode` | `"classic"` |
| `fee` | `8` |
| `end`（位于 `sourcetype` 之后） | `"interrupt"` |
| `_addrefer`（`ncbl.js:237`） | `[F:63][{now}#616#{version}#{versionCode}#c9156c3][e][2][92][btn_pc_cover_play|cell_pc_songlist_song:6|page_pc_songlist_songflow|page_mine_like_music][:::|{song.id}:song:x:x|:::|{source.id}:list::]` |
| `_multirefers`（`ncbl.js:238-244`） | `[F:26][s][87][_ai]`, `[F:26][s][81][_ai]`, `[F:26][s][75][_ai]`, `[F:26][s][69][_ai]`, `[F:26][s][63][_ai]` |

> 语义标注：上游注释与 action 名表明 PLV/PLD 是“仿桌面客户端 PLV/PLD 上报”（`scrobble_v1.js:1-4`、`ncbl.js:193`）。PLV 无 `time/realtime`，PLD 带播放秒数与 `end:'interrupt'`。**服务端如何把 PLV/PLD 转为“最近播放/听歌排行/时长”目前无源码依据，属 C 级（待抓包/真实账号验证）**；文档不把“PLV=开始、PLD=时长”写成已证实事实。

## 4. NCBL 二进制格式（A 级，`ncbl.js:106-181`）

### 4.1 常量（`ncbl.js:106-111`）

| 常量 | 值 |
|---|---|
| `MAGIC` | ASCII `"NCBL"`（4 字节） |
| `NCBL_VERSION` | `3`（u32 LE） |
| `HEADER_FIXED_LEN` | `70` |
| `META_BLOCK_TYPE` | `0x4343`（写为 u16 LE 时为 `43 43`） |
| `DEFAULT_MAX_FRAME` | `0x8000`（32768 字节） |

### 4.2 固定头（前 70 字节，全部小端）

| 偏移 | 长度 | 字段 | 说明 |
|---|---|---|---|
| 0 | 4 | magic | `4E 43 42 4C`（"NCBL"） |
| 4 | 4 | version (u32 LE) | `3` |
| 8 | 2 | headerLen (u16 LE) | `70 + metaBlock.length`，即 **trailing 帧区的起始偏移**（注意：meta block 紧跟固定头，从偏移 **70** 开始，不是从 headerLen 开始） |
| 10 | 16 | uuid | 默认随机 16 字节并设置 UUID v4 位（`uuid[6]=(uuid[6]&0x0f)|0x40`、`uuid[8]=(uuid[8]&0x3f)|0x80`）；若调用方传入 `opts.uuid` 则不改位（`ncbl.js:130-134`） |
| 26 | 32 | keyB | `rsaWrap(keyA)`，大端 32 字节（见 §5.2） |
| 58 | 4 | baseSeq (u32 LE) | 帧序列号起点；默认 `randomBytes(2).readUInt16LE(0)`（0..65535） |
| 62 | 4 | lastSeq (u32 LE) | `baseSeq + frameCount - 1`（`frameCount = seq - baseSeq`） |
| 66 | 4 | trailingLen (u32 LE) | 头部后的帧区总字节数（∑每帧 `6 + cipherLen`） |
| 70 | — | （meta block 起点） | 见 §4.3 |

### 4.3 元数据块（`ncbl.js:139-149`）

| 偏移(相对 meta 起点) | 长度 | 字段 |
|---|---|---|
| 0 | 2 | type = `0x4343`（u16 LE） |
| 2 | 2 | metaCipherLen（u16 LE） |
| 4 | metaCipherLen | `ChaCha20(keyB, counter, nonce, metaBuf)` 的密文 |

`metaBuf = Buffer.from(metaJson,'utf-8')`（`buildMetaJson` 的 JSON 字符串）；流密码，密文长度 == 明文长度；`headerLen = 70 + 4 + metaCipherLen`（`ncbl.js:149, 170-178`）。

### 4.4 数据帧（trailing，`ncbl.js:151-168`）

- 先对 `bodyBuf`（PLV/PLD 记录 body）**压缩**：`compressed = compress(bodyBuf)`（§6）。
- 按 `maxFrame`（默认 32768）切片；循环条件 `for (off = 0; off < compressed.length || off === 0; off += maxFrame)`：压缩长度为 0 时也会产生 **1 个空帧**。
- 每帧结构：

| 偏移 | 长度 | 字段 |
|---|---|---|
| 0 | 2 | cipherLen (u16 LE) = 本次切片长度（流密码不改变长度） |
| 2 | 4 | seq (u32 LE)：`baseSeq + 帧序号`，每帧 +1 |
| 6 | cipherLen | `ChaCha20(keyA, counter, nonce, slice)` 密文 |

- **关键实现细节**：每个数据帧调用 `chacha20(keyA, counter, nonce, slice)` 时传入的 `counter` 都是同一个值（由 uuid 后 4 字节导出，`ncbl.js:135-136, 158`），即每帧都从同一初始 counter 重新生成密钥流（帧间不延续 counter）。C++ 实现必须与上游完全一致以保持协议兼容；这也是该协议并非标准 AEAD 使用方式的地方（§12 C 级）。
- 总长度 = `headerLen + trailingLen`；`frameCount = lastSeq - baseSeq + 1`。
- 空 body 示例（A 级推导 + 本地上游向量验证）：zstd 压缩空串为 9 字节，空帧 `cipherLen=9, seq=baseSeq`，`trailingLen=6+9=15`，总长 110 字节。

## 5. 加密流程（A 级，`ncbl.js:120-181`）

### 5.1 流程顺序（源码唯一路径）

```text
1. metaBuf  = UTF-8(meta JSON字符串)
   bodyBuf  = UTF-8(PLV/PLD records 字符串)
2. keyA    = randomBytes(32)（若 keyA[0] >= 0xA3 则置为 0xA2）；opts.keyA 可注入（同样会 clamp）
3. keyB    = rsaWrap(keyA)                      [32 字节，模幂，无填充]
4. uuid    = randomBytes(16)（按 v4 改位）或 opts.uuid
   nonce   = uuid[0..11]（12 字节）
   counter = uuid.readUInt32LE(12) >>> 2        [32 位，低 30 位有效]
   baseSeq = randomBytes(2).readUInt16LE(0) 或 opts.baseSeq
5. metaCipher = ChaCha20(keyB, counter, nonce, metaBuf)
   metaBlock  = u16(0x4343) || u16(len(metaCipher)) || metaCipher
   headerLen  = 70 + len(metaBlock)
6. compressed  = 压缩(bodyBuf)                  [zstd 或 gzip，见 §6]
7. frames: 每片 compressed（≤32768）→
   cipher = ChaCha20(keyA, counter, nonce, slice)   [每个帧都用同一 counter]
   frame = u16(len(cipher)) || u32(seq) || cipher
   seq++
8. 固定头(70B) || metaBlock || frames（trailing）
```

### 5.2 RSA-256 Key Wrap（A 级，`ncbl.js:70-104`）

- 模数 `N = 0xfd90bd466ff9bc8a3fec2fbcf263b90d5c564879fa5d7aab89b31c1d5cb4139d`（256-bit）。
- 指数 `E = 65537`。
- `rsaWrap(keyA) = bigToBe(beToBig(keyA)^E mod N, 32)`：**教科书式 RSA 公开运算**，无 PKCS#1 填充、无 OAEP，结果固定 32 字节大端。
- 源码注释说 N “已被因式分解，故可直接计算私钥”，但 `ncbl.js` **只实现/使用公开幂运算**，没有任何私钥运算或签名。
- `keyA[0]` 被限制到 ≤`0xA2`（`ncbl.js:125-126`）以保证 `keyA < N`（`N` 首字节 `0xFD`）；即便调用方传入 `opts.keyA` 也会执行该 clamp。
- 没有额外 MAC/签名/校验字段；NCBL 结构中也没有摘要字段（与旧 eapi 的 MD5 签名不同）。

### 5.3 ChaCha20（A 级 `ncbl.js:10-68`；B 级 RFC 8439）

- 使用 IETF ChaCha20（RFC 8439）的原始流：32 字节 key、12 字节 nonce、32 位 counter；状态常量 `"expand 32-byte k"`（0x61707865, 0x3320646e, 0x79622d32, 0x6b206574）；20 轮（10 次双轮）；64 字节块；按块递增 counter（` (counter + (off>>>6)) >>> 0`，32 位回绕）；仅异或密钥流，**不含 Poly1305**、无认证标签、不解密校验。
- `key` 与 `nonce` 按小端读入 state（`readUInt32LE`）；counter 放 state[12]，nonce 放 state[13..15]。
- 上游实现已用 RFC 8439 §2.3.2 测试向量本地比对（结果 `true`，见 `listensync_v1_test_plan.md` 向量表）。
- 两个不同用途：元数据块用 `keyB`；数据帧用 `keyA`。

## 6. 压缩流程（A 级）

- 位置：`ncbl.js:151-152`（NCBL 封装过程中、加密成帧之前），仅对 **bodyBuf**（PLV/PLD 记录）压缩；metaBuf **不压缩**。
- 算法选择（`ncbl.js:113-118`）：

```js
const getCompress = () => {
  if (typeof zlib.zstdCompressSync === 'function')
    return { compress: buf => zlib.zstdCompressSync(buf), name: 'zstd' }
  return { compress: buf => zlib.gzipSync(buf), name: 'gzip' }
}
```

- `package.json:41-43`：`engines.node >= 22`；没有单独 zstd 依赖（依赖 Node 内置 `zlib.zstdCompressSync`；`zlib` 为 Node 内置）。
- `package.json:71` 有 `"fzstd": "^0.1.1"` 依赖，但 `ncbl.js` **未引用**（用于其它模块的解压；不能据此认为压缩走 fzstd）。
- 本机研究环境 Node v24.22.3，`zlib.zstdCompressSync` 存在；`getCompress().name` 实测返回 `zstd`；同一 16 字节样例输出以 `28 b5 2f fd` 开头。
- 强制关闭 zstd 后回退 `gzip`，输出以 `1f 8b 08` 开头。
- **NCBL 头无压缩算法标识字段**。服务端如何区分 zstd/gzip（推断为按压缩流魔数识别）无源码依据 → **C 级：待抓包/待本地对照确认；两种压缩是否都被服务端接受亦待真实账号验证**。上游在 Node 22.0–22.14（无 zstd）时实际会发 gzip，在 Node ≥22.15/24 时发 zstd（包 engines 仅写 `>=22`），说明上游意图兼容两者，但不等同于服务端已验证。

## 7. 上传、响应与错误处理（A 级）

- `doUpload` 顺序：`encryptNCBL(metaJson, body)` → 立即随机新 `keyA/uuid/baseSeq`（**重试不会复用同一加密载荷**）→ `buildMultipart` → axios POST（`ncbl.js:426-455`）。
- 响应 `respBody` 为 axios 解析后的 JSON。成功条件（`ncbl.js:450-452`）：

```js
code === 200 && respBody?.data?.successfiles?.includes?.(fileName)
```

  即：`code` 必须为数字 200，且 `data.successfiles` 数组包含本次上传的随机 `fileName`；否则 `success=false`（HTTP 状态本身不参与成功判定）。
- `scrobble_v1` 流程（`scrobble_v1.js:86-133`）：
  1. 先上传 PLV；失败则直接返回 `{status:200, body:{code: respBody.code || -1, msg:"PLV 上报失败 (rate=…)", details:respBody}}`，不会上传 PLD。
  2. PLV 成功后上传 PLD；失败则 `{code: respBody.code || -1, msg:"PLV 成功但 PLD 失败", details:{plv,pld}}`。
  3. 都成功才返回 `code:200, data:"scrobble_v1 上报成功", details:{plv:{fileName,payloadSize}, pld:{…}}`。
  4. 异常捕获返回 `status:502, body:{code:502, msg:"请求异常: …"}`。
- `rate` 字段：只在失败消息中使用（`scrobble_v1.js:90-93`）；其单位/阈值无源码（C 级）。
- 上传回执不是入账证明：`successfiles` 只表示文件被服务端接受；上游没有做任何入账验证，代码中也没有 `SERVER_VERIFIED` 概念。**账号实际记录/统计是否变化必须另行通过读取接口验证（C 级）**。

## 8. 旧版 `scrobble` 与新版 `scrobble_v1` 对比

| 维度 | 旧版 `/scrobble`（`module/scrobble.js`） | 新版 `/scrobble/v1`（`module/scrobble_v1.js` + `util/ncbl.js`） |
|---|---|---|
| 客户端身份 | Web/旧 eapi：注入 `os=osx`（`scrobble.js:15-27`） | 桌面端 PC：`cookieObj.os='pc'`，`NeteaseMusicDesktop` UA，默认 appver `3.1.35` / versioncode `205293`（`scrobble_v1.js:42-44`；`ncbl.js:282-321, 438`） |
| 域名/路径 | `config.json clDomian` = `https://clientlog.music.163.com`；`/weapi`/eapi 风格 `feedback/weblog`（`util/request` 路由为 `https://clientlog.music.163.com/eapi/feedback/weblog`；`scrobble.js:68-73`） | `config.json clDomian3` = `https://clientlog3.music.163.com`；`POST /api/clientlog/encrypt/upload?multiupload=true`（`ncbl.js:427`） |
| 请求结构 | 表单 `params=<eapi hex>`；两次独立请求：`startplay`、`play`（`logs` JSON） | multipart（单 `file` 字段）二进制 NCBL；两次独立上传：PLV 然后 PLD |
| 数据格式 | `logs` JSON（`action` + `json` 对象；`play` 含 `time/end:'playend'/sourceId/'source':'list'` 等，`scrobble.js:31-66`） | `_plv`/`_pld` 记录：`时间\x01action\x01PLV/PLD JSON`；PLD 带 `time/realtime/end:'interrupt'`（`ncbl.js:183-279`） |
| 加密/压缩 | eapi 加密（AES-ECB+MD5 签名，由 `util/request` 完成）；无压缩/无 multipart | ChaCha20（keyA 数据帧/keyB 元数据）+ RSA-256 key wrap；body 压缩（zstd 或 gzip）；NCBL v3 封装（`ncbl.js:120-181`） |
| 服务端回执 | `code/data`；`data:"success"` 等；`success` 判定宽松 | `code===200 && data.successfiles.includes(fileName)`；分 PLV/PLD 两步判定；错误带 `rate` |
| 入账可靠性（截至 2026-12 研究） | 2026-12-20 本项目实测：Eapi/weapi 多个域组合全部 200/success 但账号端 15+ 分钟零变化；issue #167（B 级）亦报告旧 `feedback/weblog` 静默丢弃 | 上游 4.42.0 新增并由文档标注“NCBL 加密版（仿桌面客户端 PLV/PLD 上报）”；**本项目尚未向该通道发送真实记录，也未验证账号入账（C 级）** |

> 结论：旧版不能作为可靠同步机制（回执 200 不等于入账；且其架构与新版完全不同，不能通过小改字段替换）；新版是独立上传协议，必须按 NCBL/PLV/PLD/multipart 完整实现，并经真实账号验证后才可宣称同步成功。

## 9. 源码证据清单

### A 级（npm 包 `@neteasecloudmusicapienhanced/api@4.42.0`）

- `package/package.json:2-3`（名称/版本）、`:41-43`（node>=22）、`:64-82`（无 zstd npm 依赖，含未在本链路使用的 `fzstd`）
- `package/server.js:68-92`（路由 `_`→`/`），`package/main.js:14-44`（加载 module）
- `package/public/docs/home.md:2533-2555`（`/scrobble` 与 `/scrobble/v1` 参数文档）
- `package/util/config.json:12-27`（`clDomian3`、`APP_CONF`）
- `package/module/scrobble_v1.js:1-134`（参数、上下文、PLV/PLD 构造、两次上传、返回）
- `package/util/ncbl.js`：
  - `:10-68` ChaCha20；`:70-104` RSA-256 wrap；`:106-111` NCBL 常量；`:113-118` 压缩选择；
  - `:120-181` encryptNCBL；`:183-191` 记录封装；`:194-233` PLV；`:235-279` PLD；
  - `:282-321` extractContext；`:326-341` parseCookie（不解码）；`:344-353` UUID/hex；
  - `:356-379` multipart；`:381-403` Cookie；`:405-424` meta JSON；`:426-455` doUpload/成功判定
- `package/module/scrobble.js:1-86`（旧通道实现，用于对比）
- 研究脚本（临时，未入库）：Node v24.22.3 直接 `require` 提取包的 `util/ncbl.js`（仅对 `axios` 提供空 stub 以加载纯函数）生成确定性向量；RFC 8439 ChaCha20 结果与上游 `chacha20` 一致（`match=true`）。

### B 级（公开来源）

- RFC 8439（ChaCha20-Poly1305，§2.3.2 ChaCha20 测试向量）：https://www.rfc-editor.org/rfc/rfc8439
- api-enhanced issue #167（旧 scrobble 200 不入账与 os=osx/eapi 方案及后续再失效反馈）：https://github.com/NeteaseCloudMusicApiEnhanced/api-enhanced/issues/167
- YesPlayMusic PR #2485（旧 weapi 不计账 → clientlog eapi os=osx 方案）：https://github.com/qier222/YesPlayMusic/pull/2485
- 上游代码注释引用的 PC 上报参考仓库：https://github.com/folltoshe/netease-report-listen-song（未逐行复核，仅作来源线索）
- Monocypher（ChaCha20 候选实现，4.0.3 tag commit `ab2b16dd619ad5f6979a4fbe69cfa324a6fcc35f`；BSD-2-Clause OR CC0-1.0）：https://github.com/LoupVaillant/Monocypher
- Zstandard（压缩候选，BSD License）：https://github.com/facebook/zstd
- Microsoft Learn《CNG Algorithm Identifiers》：https://learn.microsoft.com/en-us/windows/win32/seccng/cng-algorithm-identifiers

### C 级（待确认，必须实测后才能定论）

1. **待抓包确认**：真实 Windows 桌面客户端当前的 PC 上报是否与 4.42.0 `ncbl.js` 完全一致（header/UA/appver/deviceId/clientSign/JSESSIONID-WYYY 是否必需；`startTime/processId` 是否被服务端使用；`_addrefer/_multirefers` 模板是否随版本变化）。
2. **待本地对照确认**：NCBL 帧/多帧数量、每帧同 counter 复用的实际兼容性；`maxFrame` 服务端上限；`baseSeq` 从 16 位随机扩展到 u32 的意义；空 body 帧处理。
3. **待本地对照确认**：服务端如何识别 zstd vs gzip（NCBL 头无压缩标识），两者是否都被接受；Node 24 zstd 默认级别（本地实测输出为合法 zstd 帧 `28 b5 2f fd`；级别/参数精确值需对照 Node 源或实抓）。
4. **待真实账号验证**：`successfiles` 包含文件名（UPLOAD_ACCEPTED）是否会使网易云账号的“最近播放 / 今日收听 / 排行 / 累计时长”真实变化（即 SERVER_VERIFIED）。
5. **待真实账号验证**：我们当前会话 Cookie 缺少 `deviceId`、`clientSign`、`JSESSIONID-WYYY`、`_ntes_nnid/_ntes_nuid`、`vipType` 时（按上游默认空串/默认值）能否被服务端接受；是否需要补设备字段，需抓包/实测。
6. **待真实账号验证**：`played`（PLD.time/realtime）应取“实际收听秒数”、阈值/有效播放条件；上游把 `query.time` 直接填入，未规定客户端应在何时调用（不能从源码推断 90% 或任何官方阈值）。
7. **待抓包确认**：`song.vip` 未被上游使用、`vipType` 为空字符串对服务端的影响。
8. **待本地对照确认**：multipart 的 part `Content-Type: multipart/form-data`、无扩展名 fileName 是否为服务端硬性要求。

## 10. 未解决问题（小结）

- 本协议依赖服务端私有密钥解 `keyB`（RSA-256），从公钥模数可推得私钥因子（源码注释），但客户端仅做公开幂运算；该设计的服务器端校验/安全策略未知。
- N 为 256-bit，安全强度不符现代 RSA 标准，但这是协议现状；客户端无法也不应自行换成更大密钥。
- NCBL 无 MAC/签名，无法在客户端侧验证服务端回执是否对应本次载荷；只有 `successfiles` 文件名匹配与后续账号查询可作为间接证据。
- 是否最终能让账号真实入账，仍需按测试计划在用户批准后进行真实验收；本轮不发送任何记录。

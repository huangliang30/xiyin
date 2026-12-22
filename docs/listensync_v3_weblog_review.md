# ListenSync 第三阶段：dsh-music 网页 Weblog 通道审查

- 文档版本：v1.0（公开仓库源码审查，非官方协议说明）
- 日期：2026-12-22
- 仓库：`https://github.com/doitian/dsh-music`
- 审查版本：`main` 分支，commit `aee0390bd2145f7d55fae684e0fe5f26ddeda4b7`（提交时间 `2026-10-16T19:35:05+08:00`，`feat: add standalone music server script`），`package.json` 版本 `1.2.0`（B 级）
- 证据等级：A=本地项目源码/本项目文件；B=公开仓库代码/文档/commit；C=需要实际抓包或真实账号验证

> 注意：`docs/DESIGN.md` 中关于“真实验证”的描述属于项目作者的研究记录（B 级声明），不是网易云官方协议文档，也不是本项目独立验证的结果。

## 1. 源码文件（B 级）

- `lib/scrobble.js`（85 行）：`Scrobbler` 类
- `lib/netease.js`（约 34 KB）：`Netease` 客户端、`weblog()`、Cookie 过滤、请求/响应
- `lib/weapi.js`（58 行）：网页 weapi 加密
- `lib/state.js`（约 21 KB）：播放状态机、`#noteStart/#noteHeard/#finish`、跳过窗口
- `lib/playback.js`（约 13 KB）：页面 `<audio>` 播放器、`ended`/`error` 上报
- `lib/client.js`（约 20 KB）：定时 `/report` 调用
- `lib/router.js`（约 41 KB）：`POST /report` 路由
- `test/scrobble.test.mjs`（156 行）：无网络单元测试
- `test/live/host.test.mjs`：只验证健康状态/开关等，不含自动化真实 Weblog 入账测试（已搜索 `scrobble` 相关断言）
- `docs/DESIGN.md:147-187`：作者对 Listening history 的说明与研究记录

## 2. 完整调用链

### 2.1 页面播放 → host 状态机（B 级）

1. 浏览器 `<audio>` 的 `ended` 事件触发 `report({ended:true})`（`lib/playback.js:297-306`）；`error` 事件触发 `report({error:'audio element error...'})`（`307-311`）。
2. 客户端定时/动作时调用 `createPlayback` 的 `report` 回调；`lib/client.js:254-263` 把
   `{trackId: state.current.id, position: playback.progress().position, duration, playing, ...extra}`
   提交给 host 的 `POST /report`。
3. host 路由 `lib/router.js:570-573` 调用 `this.player.report(body)`。
4. `State.report()`（`lib/state.js:470-505` 附近）：
   - 忽略已切走歌曲的迟到报告（`trackId !== current.id` 直接返回）；
   - 更新 `reported.position/duration/playing`；
   - 调用 `#noteStart({ended})`、`#noteHeard({ended})`；
   - 若 `ended` 或 `error` 则调用 `#finish(...)` 并 `move(1,{auto:true})` 自动下一首。
5. `#finish()`（`lib/state.js:376-389`）：
   - 只在当前歌曲有已打开的 play（`startedId === track.id`）时触发；
   - `heard = heardId === track.id`；
   - `durationMs = reported.duration || track.duration || 0`；
   - `seconds = (ended ? durationMs : reported.position || 0) / 1000`；
   - 清空 `startedId/heardId`，调用 `onFinish(track,{seconds,ended,heard})`。
6. `index.js:257-263` 把 `player.onStart` 接到 `scrobbler.start(track)`、`player.onFinish` 接到 `scrobbler.finish(track, play)`（B 级；行号见仓库 `lib/index.js` 的 Scrobbler hookup）。

### 2.2 `startplay`（B 级，`lib/scrobble.js:32-38`）

- 触发：`state.#noteStart()` 在**首次收到播放位置 > 0 的 report** 或 **ended 事件**时调用，且 `startedId` 保护同一 track 只触发一次（`lib/state.js:355-369`）。
- 载荷（单个日志对象放在 `logs` 数组里，经 weblog 发送）：

```json
{
  "action": "startplay",
  "json": {
    "id": 108640,
    "type": "song",
    "content": "id=108640",
    "mainsite": "1",
    "mainsiteWeb": "1"
  }
}
```

- `Scrobbler.start()` 直接 `void this.#send([...]).catch(()=>{})`（fire-and-forget），不等待结果。
- **没有服务器端会话 ID**；只有本地 `startedId/heardId` 防重（按 track id）。
- 注意：短播放跳过时 `#noteStart` 已可能发过 `startplay`；`finish` 因 `heard=false` 跳过 `play`，因此“短播放不报告”在代码上只保证不发 `play`，不保证撤回已发的 `startplay`（B 级，与 DESIGN.md 第 154 行的概括存在细微差别）。

### 2.3 `play`（B 级，`lib/scrobble.js:46-71`）

- 触发：`State.#finish()` 调用 `onFinish`；`Scrobbler.finish` 仅在 `heard === true` 时发送（`scrobble.js:47`）。
- “heard”阈值（`lib/state.js:33-34, 333-349`）：
  - `SKIP_WINDOW_MS = 30_000`；
  - `SKIP_WINDOW_FRACTION = 0.25`；
  - `skipWindow = max(30,000 ms, duration × 0.25)`；
  - `#noteHeard` 在 `reported.position >= skipWindow` 或 `ended === true` 时把 `heardId` 设为当前 track（仅一次）。
- `time = Math.max(Math.round(seconds), 1)`（秒，最小 1）；
- `end = ended ? 'ui' : 'interrupt'`（`scrobble.js:59`）；
- 载荷：

```json
{
  "action": "play",
  "json": {
    "type": "song",
    "wifi": 0,
    "download": 0,
    "id": 108640,
    "time": 242,
    "end": "ui",
    "mainsite": "1",
    "mainsiteWeb": "1",
    "content": "id=108640"
  }
}
```

- `ui`：`#finish({ended:true})` 仅来自 `report({ended:true})`（音频自然 `ended` 事件）；`#finish` 的其它调用（手动切换、跳转、队列替换/清空、播放错误、其它播放结束）默认 `ended=false` → `interrupt`。注意 `report` 处理 `error` 时先 `#finish`（`ended` 为 false）再 `move`，所以网络/解码错误是 `interrupt` 而不是 `ui`。
- 暂停/恢复：`setPlaying(false)` 不调用 `#finish`；暂停期间 `reported.position` 仍保留（`client.js` 周期上报 `playing:false`），不产生 play；恢复继续同一 play。
- 拖动进度：`position()` 在 seekTarget 期间返回目标位置（`playback.js:279-294`）；若拖到阈值之后，`reported.position` 可使 `#noteHeard` 成立；`#finish` 里 `seconds` 对非 ended 取 `reported.position` 而不是累计“实际听歌时间”。这是 dsh-music 自身的实现选择/局限，不等同于官方规则。
- 连续重复播放同一首：`#finish()` 先关闭上一 play，再 `#noteStart` 开启新的 play；同一 track 会产生新的 `startplay`。客户端/服务端都没有 sessionId。

### 2.4 Weblog 构造函数（B 级，`lib/netease.js:723-...`）

- endpoint：`https://clientlogusf.music.163.com/weapi/feedback/weblog`（`LOG_ORIGIN` 定义在 `netease.js:38` 附近，`weblog()` 见 723 行起）；
- `POST`；Query：`csrf_token=<__csrf>`（`weblog()` 从 jar 取 `__csrf`；`call()` 将其放入 URL query）；
- Cookie 构造（`netease.js:724-729`）：
  - 取 `jar.header()`，按 `; ` 拆分；
  - 过滤 `CLIENT_COOKIES = /^(os|appver|channel)=/`（`netease.js:45`）；
  - 保留 `MUSIC_U`、`__csrf`、`NMTID` 等其它 cookie；
  - 不包含 `os=pc`、`appver=...`、`channel=netease`（jar 默认确有这些，`setCookie/clearCookie` 见 `netease.js:300-309`）。
- 请求头：
  - `Content-Type: application/x-www-form-urlencoded`（`call()`，`netease.js:332`）；
  - `Referer: https://music.163.com/`、`Origin: https://music.163.com`、`User-Agent` 为桌面 Chrome UA（`netease.js` 文件头常量，Chrome/131，非 `NeteaseMusicDesktop`）；
  - Cookie 为上述过滤后的字符串。
- 请求体（`weblog()` 调 `weapiEncrypt({ logs: JSON.stringify(logs), csrf_token: csrf })`）：
  - `params=<base64(AES128CBC(secret, base64(AES128CBC(PRESET, JSON))))>`
  - `encSecKey=<hex(raw RSA(reverse(secret)))>`
  - 使用 `URLSearchParams` 编码（`call()` 行 335）。
- 加密常量/算法（`lib/weapi.js:24-53`）：
  - `PRESET_KEY = "0CoJUm6Qyw8W8jud"`，`IV = "0102030405060708"`；
  - 16 字符随机 `secret`，字符集 `abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789`；
  - RSA 公钥为网易网页 weapi 公开 1024-bit 公钥（`weapi.js:27-29`），RSA_NO_PADDING，输入为反向 secret 左补零到 128 字节；
  - `encSecKey` 为 256 hex 字符。
- 响应处理（`netease.js:316-363`）：
  - 使用全局 `fetch`（Node >=20 undici），`await response.text()`；Node fetch 会自动解压 `Content-Encoding`（标准 fetch 行为）；
  - `JSON.parse(text)`；若非 JSON 抛 `BAD_PAYLOAD`（附前 200 字符）；
  - `weblog()` 要求 `String(data?.code) === '200'`，否则抛 `NeteaseError`（文档称“refused log is an error”）。没有检查更细的 `successfiles` 类字段。

## 3. Cookie/身份差异（B 级）

| 维度 | dsh-music Weblog | scrobble_v1（api-enhanced） |
|---|---|---|
| UA | 桌面浏览器 Chrome/131 | `NeteaseMusicDesktop/<version>` |
| Cookie 客户端标识 | **过滤掉** `os/appver/channel`；请求以网页身份发送 | 强制 `os=pc`，Cookie 含 `os=pc`、`appver=...`、`channel=netease`，桌面 UA |
| 登录态 | `MUSIC_U`、`__csrf`、`NMTID` 等保留 | `MUSIC_U`、`__csrf`、`NMTID` 等保留，另加桌面字段 |
| 域名/路径 | `clientlogusf.music.163.com/weapi/feedback/weblog` | `clientlog3.music.163.com/api/clientlog/encrypt/upload?multiupload=true` |
| 加密/封装 | weapi：AES-128-CBC 双层 + RSA-1024（无填充） | NCBL：ChaCha20 + RSA-256 keyB + zstd/gzip，multipart 二进制 |
| 事件 | `startplay`、`play`（`end: ui/interrupt`） | `_plv`、`_pld`（PLD `end: interrupt`） |
| 响应 | fetch 自动解压 → JSON；检查 code==200 | axios 自动解压 → JSON；检查 code==200 且 `successfiles` 含 fileName |

> 这些结论来自 dsh-music 源码/作者说明（B 级）；“网页 cookie 过滤是必须的”来自其代码行为与 DESIGN.md 的实测记录，但本阶段没有重新做真实账号抓包确认（C 级）。

## 4. 测试覆盖与真实入账缺口（B/C 级）

### 4.1 已有自动测试（`test/scrobble.test.mjs`）

- `weapi` 双 AES + RSA 密钥封装与独立 BigInt 参考值（`test/scrobble.test.mjs:42-50`）；
- 每次请求随机 key（52-57 行）；
- Weblog URL、POST、query `csrf_token`、过滤后的 Cookie 集合 `['MUSIC_U=u','NMTID=n','__csrf=token']`、body 只有 `encSecKey/params`（71-81 行）；
- 业务拒绝 `code=301` 必须 reject，而不是静默成功（83-86 行）；
- `startplay` 载荷与 `play` 载荷/时长/`end=ui|interrupt`（106-131 行）；
- 短播放 `heard=false` 不发送 `play`（133-138 行）；
- 关闭 scrobble 或未登录不发送（140-149 行）；
- 上报失败只记录健康状态、不抛到播放（151-156 行）。

这些测试全部是**无网络单元测试**；`test/live/host.test.mjs` 只验证 `/music/health` 的 scrobble 开关/状态等（约 1029-1051 行），没有自动化验证真实网易云账号的最近播放/排行/时长变化。

### 4.2 作者声明（B 级，不等同于本项目验证）

- `lib/netease.js:715-718` 注释与 `docs/DESIGN.md:184-185` 声称：使用该 Weblog 后，一首《阴天》的 `startplay`+`play` 在 15-20 秒内进入“最近播放”；并称同请求带 `os=pc` 或发往 `music.163.com` 会被接受但不入账。
- 这属于项目作者的研究记录，缺少可核查的原始请求/响应抓包、账号基线和时间序列。
- 仓库未提供真实账号下听歌排行/今日/周/月/累计时长的验证记录；这些维度均 **C 级待验证**。

## 5. 逐项回答可行性问题

| 问题 | 结论 | 证据等级 |
|---|---|---|
| 是否使用网页播放器上报机制？ | 代码声称并实现了网页播放器形式：`clientlogusf` + weapi + `startplay/play`，并过滤桌面客户端 cookie；从源码看是网页风格请求，是否为官方网页播放器“当前唯一机制”未知 | B（代码）/C（官方行为） |
| 是否依赖特定 Cookie/登录态？ | 是：至少需要 `MUSIC_U`/`__csrf`/`NMTID` 等会话 Cookie；`#active()` 要求 authenticated；代码不把 `os/appver/channel` 发给该接口 | B |
| 是否依赖 Web API 加密封装？ | 是：weapi 双层 AES-128-CBC + RSA-1024 无填充；请求体 `params/encSecKey` | B |
| 是否与 scrobble_v1 同一服务端日志系统？ | 不确定。两者都是 `/feedback/weblog` 语义但域名、客户端身份、封装不同；没有服务端源码证据，不能认定同一后端 | C |
| 是否能够写入最近播放？ | dsh-music 代码/作者记录称可以；本项目没有独立真实账号验证。需要自己按测试计划确认 | B（作者声明）/C（待验证） |
| 是否影响排行与听歌时长？ | 未知/待验证；仓库没有排行/时长的对照记录；即使最近播放写入，排行/时长是否计算不可由源码推出 | C |
| 是否存在 200 但未入账？ | 已知存在：`music.163.com/api/feedback/weblog` 与旧 eapi 路径返回 success 但不入账（dsh DESIGN.md:168-171、本项目旧通道实测）；`clientlogusf` 路径是否始终入账未知，仍可能被风控/静默丢弃 | B（已知其它路径）/C（本路径） |
| 是否有公开真实账号验证记录？ | 仓库有作者在 DESIGN.md 的文字声明（15-20 秒），没有可复核的原始记录/自动化 live 测试 | B |
| C++20 是否能独立实现？ | 可以：现有 `netease_weapi.cpp` 已有同算法 `weapiEncrypt`；需要网页 UA、过滤 cookie、独立 endpoint、解压/JSON 响应处理；不需要 Node/额外重型依赖 | A（C++ 现有 weapi）+C（真实验收入账） |

## 6. 对现有 C++ 可复用/不可复用

### 可复用（A 级）

- `netease_weapi.hpp/.cpp` 的 `weapiEncrypt(json, csrfToken)`：
  - 同样的 PRESET_KEY/IV、双层 AES-128-CBC、随机 16 字符 base62 密钥、RSA 反向 key/无填充、hex 输出（`src/netease_weapi.cpp:17-24, 117-136, 192-207`）；
  - 与 dsh-music `lib/weapi.js` 的常量一致（B 级）。
- `netease::httpRequest` 可发送 GET/POST form（但响应需要按统一方式处理压缩）；
- CookieJar / 会话快照（`listenAccountSession()`）；
- ListenSync 的会话/队列/状态/核对底座（需新增 provider 通道字段，见对比/设计文档）。

### 不可直接复用（A/B 级）

- 旧 `reportPlay` / `reportPlayStart`：使用 `clientlog.music.163.com` + `eapiPost`、`os=osx`/desktop cookie/desktop UA，属于旧 eapi 通道；**不可把其中的 eapi cookie/字段拼进 Weblog**（`src/netease_provider.cpp:1350-1395`）。
- `requestCookieHeader()`（`src/netease_provider.cpp:440-...`）：会补 `os=pc`、`appver=2.9.7`、`channel=netease` 等桌面默认 cookie，**不符合 Weblog 过滤规则**；不能直接用于 Weblog。
- `scrobble_v1` 的 NCBL/PLV/PLD、RSA-256、ChaCha20、zstd、multipart：与 Weblog 无关，不能混合（否则既非 scrobble_v1 也非网页 Weblog）。
- 现有 `netease_http` 的原始响应体：Weblog 的 Node fetch 自动解压；若 C++ 复用现有 raw `httpRequest`，也会遇到与前文同样的 gzip 问题；必须统一处理 `Content-Encoding`。

## 7. 风险与待确认项（C 级）

1. 真实 `clientlogusf` 是否对 `os/appver/channel` 过滤有硬性要求；dsh-music 的说明来自作者实测，需独立复现。
2. 网页 WebLog 只记录“最近播放”还是也更新听歌排行、今日/周/月/累计时长；需按 L4 对照。
3. 短播放（`heard=false`）是否留下 startplay；`startplay` 是否影响最近播放而 `play` 影响排行/时长；需要隔离实验。
4. 该通道是否也要求 `Accept-Encoding`/响应格式（fetch 自动解压）；若用 C++ 实现，不能简单把 Weblog 请求发到旧 `clientlog` 或把 Weblog 字段塞进 `scrobble_v1`。
5. 两条通道是否存在服务端限频/互斥/覆盖关系；建议独立实验，不并用。
6. 由于没有服务端 sessionId 或幂等键，重试可能造成重复记录；确切去重能力不可假设。

## 8. 结论

- dsh-music Weblog 是**值得验证的独立替代通道**：实现简单（weapi 已有 C++ 基础）、作者有真实入账文字记录、与 scrobble_v1 的桌面 NCBL 通道技术路线不同。
- 但该路线目前只能确认“源码实现了网页风格 Weblog”，不能仅凭 README/作者声明确认网易云真实入账；尤其排行/时长维度完全尚未证实。
- **禁止混用** Weblog 与 scrobble_v1 的 cookie/字段/域名/加密/封装；两者应作为独立 Provider，用独立开关和独立验收状态来验证。

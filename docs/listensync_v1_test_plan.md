# ListenSync 第二阶段：scrobble_v1 测试与验收计划

- 文档版本：v1.0（测试设计稿）
- 日期：2026-12-21
- 范围：scrobble_v1 / NCBL / PLV-PLD / multipart / 上传成功判定 / ListenQueue 五态状态机 / 幂等与时钟 / 错误与风控分类 / 性能与解耦 / 真实账号人工验收
- 协议字段与格式见 `listensync_v1_protocol_analysis.md`；C++ 模块/状态机设计见 `listensync_v1_cpp_design.md`
- 本轮声明：**未执行任何真实账号上报测试；未修改业务代码。** 真实账号验收需用户另行明确批准（见 §9）

## 1. 测试分层与总体策略

| 层 | 内容 | 网络 | 账号 | 通过标准 |
|---|---|---|---|---|
| L1 离线单元测试 | NCBL/ChaCha/RSA/zstd/PLV-PLD/multipart/响应解析、向量比对 | 无 | 无 | 全部断言通过；逐字节/哈希与向量一致 |
| L2 Mock 服务端测试 | 本地 HTTPS/HTTP Mock 上传接口，覆盖成功/拒绝/异常/响应丢失/重试 | 本地 | 无 | 请求结构符合协议；错误分类/重试/幂等行为符合状态机 |
| L3 队列/状态机集成测试 | ListenQueue、五态、去重、时钟、账号隔离、崩溃恢复 | 无（或 Mock） | 无 | 不丢/不重/不合并不同会话；状态迁移只走允许路径 |
| L4 性能/解耦测试 | 音频线程阻塞、线程/唤醒、磁盘写次数、上传 CPU/内存 | 本地 Mock | 无 | 无音频卡顿；无新增常驻轮询线程；写盘仅状态迁移/检查点 |
| L5 真实账号人工验收 | 用户批准后在真实网易云账号执行 | 真实 | 真实（经批准） | **只有账号端数据实际变化并可归因才可记 `SERVER_VERIFIED`**；仅 `successfiles` 只能记 `UPLOAD_ACCEPTED/Unconfirmed` |

测试数据来源标注规则：
- “RFC 向量”＝RFC 8439 官方测试向量；
- “上游生成向量”＝用 npm 4.42.0 源码在本机 Node v24.22.3 生成的确定性向量（**不是官方测试向量**）；
- “自造合成数据”＝测试专用 Cookie/账号/歌曲数据，全部非真实。

## 2. 离线测试向量

### 2.1 ChaCha20（RFC 8439 §2.3.2，RFC 向量）

| 项 | 值 |
|---|---|
| key (32B) | `000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f` |
| nonce (12B) | `000000000000004a00000000` |
| counter | `1` |
| plaintext (UTF-8) | `Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen would be it.` |
| expected ciphertext | `6e2e359a2568f98041ba0728dd0d6981e97e7aec1d4360c20a27afccfd9fae0bf91b65c5524733ab8f593dabcd62b3571639d624e65152ab8f530c359f0861d807ca0dbf500d6a6156a38e088a22b65e52bc514d16ccf806818ce91ab77937365af90bbf74a35be6b40b8eedf2785e42874d` |

- 上游 `ncbl.js:60-68` 的 `chacha20(key,1,nonce,plain)` 已在 Node 24.22.3 本地运行结果与 expected **完全一致**（`match=true`）。
- C++ 实现（Monocypher `crypto_chacha20_ietf`）必须逐字节等于该向量；另需对长度 0/1/63/64/65/任意长度与多块（>64B）加解密往返测试。

### 2.2 RSA-256 key wrap（上游生成向量 + CNG 交叉验证）

| 项 | 值 |
|---|---|
| keyA | `0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20` |
| N | `0xfd90bd466ff9bc8a3fec2fbcf263b90d5c564879fa5d7aab89b31c1d5cb4139d` |
| E | `65537` |
| expected keyB（32B 大端） | `6bbe1d33edab42781e9413abedb5d845a16ac5cbd798efc8f4bf5c57d8a11719` |

- 来源：上游 `ncbl.js:72-104` 的 `rsaWrap` 在 Node 24.22.3 计算；本机 CNG（`BCryptImportKeyPair("RSAPUBLICBLOB")` + `BCryptEncrypt(flags=0)`）得到同一结果（见设计文档 §3.1）。
- 需测试：`keyA[0] ∈ {0xA2,0xA3,0xFF}` 的 clamp 行为（生成路径 clamp 到 0xA2；注入 `opts.keyA` 同样 clamp）；`keyA < N`；输出固定 32 字节；`BCRYPT_PAD_NONE(2)` 不采用。

### 2.3 NCBL 确定性向量（上游生成，zstd；Node v24.22.3 `zlib.zstdCompressSync`）

公共输入：`keyA = 0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20`；`uuid = 00112233445566778899aabbccddeeff`；`baseSeq = 0x1234 (4660)`；`meta = {"test":"meta","n":1}`（21B）；`body = 68656c6c6f204e43424c20626f6479`（`hello NCBL body`，15B）；`maxFrame=0x8000`。

- 总计 **125 字节**，SHA-256 `87b637db0bf011f70ab6999854970eabdd74b4cc5045aff5effbc5a81dabee52`
- 完整 hex（期望逐字节相同）：

```text
4e43424c030000005f0000112233445566778899aabbccddeeff6bbe1d33edab42781e9413abedb5d845a16ac5cbd798efc8f4bf5c57d8a1171934120000341200001e0000004343150087f1ea08b035034016a8e2e2a2b2fec8c6880fb0d4180034120000f238af125d85cdad3511f1c6fc8f26d68a461da5ef0c3968
```

结构分解（用于断言）：
- 0..69 固定头：magic `NCBL`；version LE `3`；headerLen=95；uuid（16B）；keyB=`6bbe…1719`；baseSeq=4660；lastSeq=4660；trailingLen=30
- 70..94 meta block（25B）：type=0x4343、len=21、cipher 21B（从 `87f1ea08b0350340…` 开始）
- 95..124 frame（30B）：cipherLen=24、seq=4660、cipher 24B

### 2.4 NCBL 空 body 向量（同一 keyA/uuid/meta/baseSeq，zstd）

- 总计 **110 字节**，SHA-256 `1752b5a3b99b5be8abd607b9a91531d7f1fc0bd77b3cb0b4312dc717f63a6fb2`
- 结构：headerLen=95；lastSeq=4660；trailingLen=15（zstd 压缩空串 9B → cipherLen=9 的空帧 `06+9=15`）
- 用途：验证“压缩长度为 0 仍生成 1 个空帧”的循环边界。

### 2.5 NCBL 多帧向量（上游生成，zstd）

- 输入：body 为 80000 字节：依次取 `SHA256("xiyin-ncbl-vector-"+i)`（UTF-8 编码的十进制 i 字符串，i=0,1,2…）拼接并截断到 80000 字节；body SHA-256 `330f2edb5146708c11a035ea75e7655fa5b37dc702239cbadfcc427f91674d73`；其余同 §2.3。
- 结果：总长 **80125 字节**，SHA-256 `3369425540ef7a04876f7f5b9160a079f562621943d905c5dcc5e0e39d0fa660`
- 结构：headerLen=95；baseSeq=4660；lastSeq=4662（3 帧）；trailingLen=80030；meta block 在 70..94（type=0x4343,len=21）；帧表：`[(cipherLen=32768, seq=4660), (32768,4661), (14476,4662)]`；最终解析偏移=80125
- 用途：分帧边界（32768 切片）、多帧同 counter 加密、`lastSeq`/`trailingLen` 计算、帧序列号递增。

### 2.6 强制 gzip 的 NCBL 向量（可选；上游在无 zstd 环境走 gzip）

- 同 §2.3 输入、同一 `uuid/keyA/meta/body/baseSeq`，临时关闭 zlib.zstdCompressSync 后 `encryptNCBL` 结果：**136 字节**，SHA-256 `d759e71e4d307cd506ccf040e25af57b411300a55903b9228a29c2fca94508f0`
- hex：`4e43424c030000005f0000112233445566778899aabbccddeeff6bbe1d33edab42781e9413abedb5d845a16ac5cbd798efc8f4bf5c57d8a117193412000034120000290000004343150087f1ea08b035034016a8e2e2a2b2fec8c6880fb0d4230034120000c50688ef7d8ab4ad35735fe25d29cfcf39772777dc2b975e2923b22754b92f93342295`
- 标记：**gzip 路径是否被服务端接受为 C 级（待真实账号验证）**；单元测试可测其编码结构，生产默认走 zstd。

### 2.7 PLV / PLD 黄金向量（上游生成，冻结 `Date.now()=1700000000000`）

固定上下文（测试专用假数据，非真实 Cookie/Token）：
```json
ctx = {"app":{"id":"","urs":"","pid":"","nsm":"1.0.0","cid":"aabbcc.1700000000000.01.0","channel":"netease","version":"3.1.35","versionCode":"205293","buildCode":"","buildType":"release","packageId":""},"device":{"id":"","ti":"","sign":"","model":"","nnid":",","nuid":"","csrf":"","systemType":"pc","systemVersion":"Microsoft-Windows-10-Professional-build-19045-64bit"},"auth":{"id":"","token":"TEST_TOKEN","sessionId":"","vipType":""},"startTime":0,"processId":12345}
song = {"id":518066366,"name":"Test Song","artist":"Test Artist","bitrate":320,"level":"exhigh","vip":false,"time":291}
source = {"id":"36780169","type":"track","name":"list"}
record time = 1700000000; action = "_plv"/"_pld"; played = 291; total = 291
```

| 项 | 期望 |
|---|---|
| PLV body | 长度 **834 字节**（UTF-8），SHA-256 `9be38870a009f8620cb88f7f868d9705a6c3c651236739c3f8a54846e466ac7f`；开头 `1700000000\x01_plv\x01{"mode":"circulation",…` |
| PLD body | 长度 **840 字节**（UTF-8），SHA-256 `6d9bb769941ddff9cefa887d6b9c1b74be3f8367cce518785cff8b788ea50000` |

- 生成方式：Node 脚本先执行 `Date.now = () => 1700000000000`（`buildPlv/buildPld` 内部使用 `Date.now()` 生成 `_addrefer`），再调用上游 `ncbl.buildRecords([{time:1700000000, action, data}])`；**不冻结时间则哈希不可复现**。
- C++ 需断言：字段集合与顺序、`played=min(play,total)`、`sourceId` 为空回退 `songId`、`end:'interrupt'`、`_addrefer/_multirefers` 模板（含毫秒时间戳与中文“我喜欢的音乐”UTF-8）、记录分隔 `\x01`、单条记录无尾部分隔符、整串 UTF-8 字节长度与哈希。
- 这些是“上游生成向量”，不是官方测试向量。

## 3. 单元测试用例矩阵

### 3.1 NCBLEncoder

| 用例 | 输入/操作 | 通过标准 |
|---|---|---|
| magic/version | 任意非空 body | 0..3=`NCBL`；4..7=3 LE |
| headerLen/trailingLen | 固定向量 §2.3–2.5 | headerLen=70+4+metaCipherLen；trailingLen=Σ(6+cipherLen)；总长一致 |
| meta block | 固定 meta | type=0x4343；len=meta 明文字节数；密文可用 keyB/相同 nonce/counter 解回 meta JSON |
| 空 body | body 空 | 恰好 1 帧、`cipherLen=压缩空串长度`、lastSeq=baseSeq、总长 110（zstd 向量） |
| 帧边界 | 构造压缩长度 32767/32768/32769 | 帧数 1/1/2（32768 恰好 1 帧，32769 → 2 帧） |
| 多帧 | 向量 §2.5 | 帧表、seq+1、lastSeq/trailingLen、总哈希一致 |
| 同 counter 复用 | 用同一 (keyA,nonce,counter) 独立解密每帧 | 每帧解密回对应明文切片；证明实现未随帧递增 counter |
| keyA clamp | keyA[0]=0xA3/0xFF | 写 header 前 keyA[0]=0xA2；keyB 对应 clamp 后 keyA |
| uuid v4 | 默认随机 vs 注入 uuid | 默认设置 v4 位；注入 uuid 不改位；nonce=前 12B；counter=u32LE(后4B)>>>2 |
| baseSeq wrap | baseSeq=65535 多帧 | seq 按 u32 递增（65535、65536…）；lastSeq 正确 |
| 非法输入 | meta 超长/body 空/负值 | 不崩溃；明确错误，不产生越界 |
| 长度溢出防护 | 输入 > 上限（如 10 MiB） | 上传前拒绝并报 ProtocolEncoding/大小超限 |

### 3.2 加密/压缩

- ChaCha20：RFC 向量（§2.1）；往返（同一实现加/解密）；多块与尾部部分块；counter 回绕（0xFFFFFFFF→0）；nonce/key 长度校验。
- RSA：§2.2 向量；CNG 与 Node BigInt 对照；256-bit 输入 < N 检查；Win10/Win11 目标机验证（C 级，需实机或 CI 记录）。
- zstd：固定 body 压缩后可被参考 zstd 解码回原文；空 body 压缩帧与向量一致；压缩失败（注入故障）报错不降级；gzip 备选仅编码测试，不作默认。
- 所有加密/压缩函数不得修改输入缓冲；异常路径不泄露密钥（调试日志不打印 keyA/keyB/Cookie）。

### 3.3 PLV/PLD 与 multipart/响应解析

- PLV/PLD 黄金向量哈希（§2.7）；边界 `playTime > totalTime` → `played=totalTime`；`sourceid` 空 → `source.id=songId`、`content` 对应；`source` 默认 `list`；`bitrate/level` 默认；`name/artist` 中文 UTF-8。
- multipart：boundary 32 hex；`Content-Disposition` 行精确；文件名正则 `^op_\d{5}_0_\d+$`；part 头 `Content-Type: multipart/form-data`；`\r\n\r\n` 头尾；末尾 `\r\n--boundary--\r\n`；载荷二进制原样；无其它表单项。
- 上传响应解析：
  - `{"code":200,"data":{"successfiles":["<fileName>"],"rate":...}}` → `success=true`；
  - `code=200` 但 `successfiles` 不含本次 fileName → `success=false`（分类 `ServerRejected/IdentityMismatch`）；
  - `code=200, data=null`/缺字段/空 body/非 JSON → 明确失败或 `Unknown`（视 transport 情况），不崩溃；
  - `code!=200` → 拒绝，提取 `code`/`message`（脱敏），不当作成功；
  - HTTP 500/429 与 HTTP 200 但业务拒绝分别分类。

## 4. Mock 服务端测试

### 4.1 本地 Mock 服务器

- 实现一个仅测试用本地 HTTP/HTTPS 服务（例如 `tests/mock_scrobble_server.cpp` 或脚本），监听 127.0.0.1 随机端口，暴露：
  - `POST /api/clientlog/encrypt/upload?multiupload=true`：读取 multipart → 记录请求头/边界/文件名/载荷 → 按配置返回不同响应。
  - 可选对上传的 NCBL 做结构校验并回传 `successfiles`；可解密（测试专用）验证 keyA/keyB/ChaCha/解压摘要。
- 测试配置（不得连接真实网易云）：
  1. 正常：`code:200, data:{successfiles:[fileName]}`。
  2. 返回 `successfiles` 空或不含该 fileName → 判定失败。
  3. `code:400/401/-460`（风控/鉴权）→ 分类 `ServerRejected`/`Auth`/`RiskControl`。
  4. HTTP 502/503 → 可重试 `ServerRejected`（5xx）退避。
  5. 连接被关闭（收到请求后不响应）→ `Unknown(ResponseLost)`，`deliveryUnknown`。
  6. 响应延迟超过测试超时（如服务器 sleep 20s，客户端超时 15s）→ 超时分类。
  7. TLS 错误：本地自签名证书（客户端不信任）→ `TLS` 分类，不绕过证书校验；模拟不能建立 TLS。
  8. 请求体大小/响应大小上限触发测试。
- 断言：请求方法 POST、URL 路径/查询串、`Referer`、UA（`NeteaseMusicDesktop/3.1.35` 当默认）、`Accept-Encoding/Language`、`Cookie` 含 `os=pc` 且包含假 `MUSIC_U`（脱敏测试数据）、multipart part 头/文件名/载荷长度；日志中**不得出现**真实或完整测试 Cookie/Token（测试仅验证字段存在，避免打印值）。

### 4.2 上传流程测试

- PLV 成功 + PLD 成功 → 两条 payload 分别上传；`UPLOAD_ACCEPTED`（而不是 SERVER_VERIFIED）；记录两个 fileName。
- PLV 失败 → 不发送 PLD；状态按失败分类（重试/失败）。
- PLV 成功 + PLD 失败 → 重试时**不重发 PLV**，只重发 PLD（PLV 已接受子状态持久化）；两者 accepted 后才 `UPLOAD_ACCEPTED`。
- 上传重试每次生成新的 NCBL 载荷（上游每次 `encryptNCBL` 随机 key/uuid/baseSeq）但**记录仍为同一 sessionId**；不得生成新本地会话。
- 服务端对同一会话连续收到多次 PLD（响应丢失后重试）→ 客户端标记 `deliveryUnknown` 并在核对/重试策略上受限；文档/实现不得承诺服务端仅入账一次。

## 5. ListenQueue / 五态状态机测试

| 场景 | 操作 | 期望 |
|---|---|---|
| 同 sessionId 重复入队 | 同一记录 enqueue 两次 | 队列仅 1 条；状态不重复迁移 |
| 同歌曲不同会话 | 两次 begin/end 同一 songId | 2 条记录、各自 sessionId、各自上传（不按 songId 去重） |
| 连续播放同一首 | 循环/连播 N 次 | N 条独立会话；`played` 各自累计；上传 N 次（除非阈值不满足） |
| 不足有效阈值 | 播放 < 阈值结束 | 仅 `LOCAL_RECORDED`（本地统计），不进入上传队列 |
| 有效阈值 | 达到策略（研究假设 90%，可配置） | `UPLOAD_PENDING`（需已登录且 accountKey 匹配） |
| 网络失败后重试 | Mock 返回连接错误/5xx | `UPLOAD_PENDING`，retryCount+1、退避、最后一次成功→`UPLOAD_ACCEPTED` |
| 重试耗尽 | 持续拒绝超过 maxRetries | `UPLOAD_FAILED`，保留 lastErrorClass/retryCount |
| 服务端接受但响应丢失 | Mock 接收后断开 | `UPLOAD_PENDING`+`deliveryUnknown=true`；核对未命中时不无限重发；核对命中→`SERVER_VERIFIED` |
| 崩溃恢复（播放中） | 活动会话检查点后重启 | 会话只恢复一次，使用持久化秒数；不重复生成/不重复入队 |
| 崩溃恢复（上传中） | `UPLOAD_PENDING`+`deliveryUnknown` 重启 | 保持待确认/受限重试，不新建记录 |
| 账号切换 | A 的待上传记录存在，切到 B | B 不会上传 A 的记录；A 重新登录后可继续；持久化使用 accountKey（非明文 uid） |
| 登出 | 存在 pending | 不丢队列；停止自动上传；记录保留 |
| 墙钟回拨 | 播放中向前/向后调整系统时间 | 实际时长不受影响（来自音频位置/单调时钟）；时间戳/异常标记符合设计；无负时长 |
| 墙钟前跳 | 系统时间 +1 小时 | 不产生超长播放；记录 `clockAnomaly` 或拒绝异常时间戳 |
| 跨日期播放 | 23:59 开始 00:01 结束 | 本地统计归属按约定（startedAt 归日或明确设计），不缺记录；endpoint 时间戳正确 |
| 单调时钟丢失/重启 | 重启后恢复会话 | 不比较跨进程单调值；不把停机时间加入；仅用持久化秒数 |
| 状态机非法迁移 | 直接调用不存在迁移 | 断言/错误码拒绝；不静默跳态 |
| 本地记录始终保留 | 上传失败/离线 | 本地统计/历史不丢失；后续可查/可重试 |

通过标准：所有场景状态序列符合五态允许迁移；无重复会话；`SERVER_VERIFIED` 仅在对账匹配后出现；服务端拒绝/风控/未知响应分类正确且不误报成功。

## 6. 性能与音频解耦测试

- 在 Mock 上传（大 body 多帧向量 + 慢响应）运行时播放音频，记录：
  - 音频线程不执行网络/磁盘写（代码审查 + 运行时线程栈/阻塞检测；`AudioState` 更新与 `observePlayback` 仅做数值运算）；
  - 无新增常驻线程；共享池线程数不变（`sharedPool` 3 + 现有 Worker；新增任务只在共享池执行）；
  - 每首歌的网络请求 ≤ 2（PLV/PLD，不含有限重试）；失败不增加高频重试（退避表验证）。
- 磁盘：活动会话检查点仅在累计 15s 或状态迁移时写；用文件监控/时间戳计数验证无每秒写盘。
- CPU/内存：新增上传任务（zstd + ChaCha + RSA + multipart）在测试机上记录耗时/峰值内存（目标：毫秒级、KB 级；不影响音频）；结果记录到测试报告（本计划不预设硬数字，以“无音频卡顿、无显著额外 CPU 唤醒”为通过标准，并给出实测值）。
- 空闲/后台：无前往上传/核对任务时，主循环等待行为与现有背景优化一致（无新定时器/轮询唤醒）；`listen-server` 只在用户打开统计页/手动刷新或上传后低频核对时读取。

## 7. 错误分类/风控/网络测试

- 用 Mock 或故障注入覆盖：`TLS`（自签证书）、`Proxy`（错误代理）、`Network`（连接拒绝/重置/超时/离线）、`Auth`（401/缺 MUSIC_U）、`ServerRejected`（4xx/5xx、successfiles 不匹配）、`RiskControl`（-460/rate）、`Unknown`（响应丢失）、`ProtocolEncoding/Crypto/Compression/Multipart`（本地故障注入）。
- 断言：每类进入正确的重试/终止/冷却/核对路径；错误信息脱敏；不绕过证书/不更换伪造身份；风控不高频重试；离线时记录保留本地统计/队列。
- 静默丢弃：`UPLOAD_ACCEPTED` 后 Mock 服务端读取接口故意不变化 → 只能停在 `UPLOAD_ACCEPTED/Unconfirmed`，不得转 `SERVER_VERIFIED`。

## 8. 数据记录格式（测试报告）

每条测试记录（JSON Lines 或 Markdown 表格，禁止出现真实 Cookie/Token/完整账号 ID）：

```json
{
  "testId": "L3-006",
  "dateUtc": "2026-12-21T09:00:00Z",
  "build": "xiyin-dev-<git-sha>",
  "accountKey": "hash-8-16hex(only for real test, never raw uid)",
  "sessionId": "ls-...",
  "songId": "518066366",
  "sourceId": "36780169",
  "startedAtUtc": "...", "endedAtUtc": "...",
  "actualListenSeconds": 263.0, "durationSeconds": 291.0, "eligible": true,
  "ncblVersion": 3, "compression": "zstd",
  "plvFileName": "op_...", "pldFileName": "op_...",
  "httpStatus": 200, "serverCode": 200, "successFilesIncludePlv": true, "successFilesIncludePld": true,
  "stateBefore": "UPLOAD_PENDING", "stateAfter": "UPLOAD_ACCEPTED",
  "verification": {"outcome": "Unconfirmed", "baseline": {}, "after": {}, "attempts": 1},
  "errorClass": "", "notes": ""
}
```

真实账号测试报告只记录结构化布尔/计数/时间戳与必要的歌曲/会话标识；**不输出 Cookie、MUSIC_U、NMTID、__csrf 或完整响应原文**。

## 9. 真实账号人工验收清单（必须用户明确批准后才执行）

审批门槛（全部满足才可执行）：
1. 用户明确批准本轮/本次真实账号测试（时间窗、测试账号、可接受副作用：真实听歌记录/统计变化）。
2. 确认测试使用 **scrobble_v1**（NCBL）通道的实现版本；不使用未经批准的自动测试/批量测试。
3. 测试前记录基线、确定测试歌曲（不在基线最近播放/今日/周榜中）；准备测试构建（记录 git SHA）。
4. 仅做一次正常播放 + 一次 v1 上报；不重复刷量、不绕过风控。

步骤：
1. 记录服务端基线（只读 `listenServerData`）：最近播放 Top（songId/playTime）、`recentTotal`、今日歌曲数（todayN）与今日列表是否含目标、周排行（目标 playCount/位置）、周/月时长（分钟）、累计时长（秒）、年度报告数量等。
2. 选择一首未出现在基线的目标歌曲；正常播放（按真实收听时长；不伪造时长），结束后触发一次 PLV+PLD 上传；记录请求元数据与响应（脱敏）：`successfiles` 是否包含两个 fileName、`code/rate`、HTTP 状态、时间。
3. 若上传失败：按错误分类报告，不重试风暴；保留本地记录。
4. 等上传成功后，按时间窗（如 +5s、+60s、+5min，必要时更久；网易云可能延迟显示）只读复查：
   - 最近播放列表是否出现目标 songId 且 playTime 在上传时间窗内；
   - 今日收听是否包含目标、todayN 是否变化；
   - 周排行目标 playCount 是否变化；
   - 周/月/累计时长是否出现可归因变化。
5. 记录实际结果并给结论：
   - **SERVER_VERIFIED**：账号可见数据实际出现/变化且可归因于本次会话；
   - **UPLOAD_ACCEPTED/Unconfirmed**：仅 `successfiles` 接收，账号数据无变化（如旧通道 200 不入账的情况）——**不得宣称同步成功**；
   - **UPLOAD_FAILED**：按分类记录。
6. 不满足验收时输出失败场景报告（回归旧问题/服务端静默丢弃/风控/协议差异），并保留证据时间戳、响应（脱敏）与基线/复查数值。
7. 测试完成后清理测试构建/临时数据；不修改/删除用户账号中非测试产生的任何记录。

真实账号验收通过标准（全部满足）：
- 请求格式/上传符合 scrobble_v1 源码（`UPLOAD_ACCEPTED` 条件满足）；
- 账号可见的至少一项听歌数据（最近播放/今日收听/排行/时长）出现与本次会话一致的、可归因的变化；
- 无重复入账证据（若重复则记录失败/风险）；
- 不出现安全/隐私泄露。

## 10. 总体通过/退出标准与阻塞条件

- L1–L4 全部通过；新增代码不引入对 UI/D3D/封面的依赖；音频/后台性能无回归。
- Win10/Win11 目标环境密码学验证通过（Monocypher 向量、zstd、CNG RSA-256 或验证过的 fallback）。
- 真实账号 L5：需要用户批准并实测得到 `SERVER_VERIFIED` 证据；**未完成前功能只能标记为“接口已接受/入账未验证”，不得对外宣称听歌历史已同步**。
- 阻塞条件（出现任一不得进入正式接入）：无法获得合法/经审查的 ChaCha20 与 zstd 实现；Win10 RSA-256 与 fallback 均不通过；真实账号实测仍不入账且无可行协议修正方向；服务端要求超出上述源码可确认范围且无合法抓包依据。
- 本轮未执行：真实账号测试、真实上报、实际协议代码接入、第三方库安装/入库；文档仅依据 npm 源码、公开资料与本地离线检查。

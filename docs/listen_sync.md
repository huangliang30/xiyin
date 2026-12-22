# 听歌历史与时长同步（ListenSync）

> 对应需求「十二、P0：网易云听歌历史与时长同步」。实现日期：2026-12-20。

## 1. 模块与解耦

- `src/listen_sync.hpp/.cpp`：独立 `music::listensync::ListenSync`，只处理数据与持久化；
  不依赖 UI、D3D11、封面加载、网络实现。
- 对外 API：`beginSession` / `observePlayback` / `noteSeek` / `endSession` / `checkpoint`、
  `startplayReady` / `markStartplaySent`、`nextPending` / `markDispatching` / `markSynced` /
  `markFailed` / `markAccountMismatch`、`stats`、`load` / `save`。
- App 通过 `IMusicProvider` 完成网络调用：`reportPlayStart`（startplay）、`reportPlay`（play）、
  `listenServerData`（服务端历史/统计读取）。
- 数据文件：`%LOCALAPPDATA%\NeteaseMusic\listen-sync-v1.txt`（单文件、纯文本 `std::quoted` 格式、临时文件+原子替换；
  不引入数据库）。

## 2. 实际播放时间计算

- 仅当音频引擎状态为 `Playing` 时，按 **音频位置增量** 累计实际收听秒数（不是墙钟定时累加）。
- `Paused` / `Buffering` / `Opening`：不累计；单步位置增量 > `maxPositionStep`（默认 2.0s）视为 seek/跳变，
  不计入；`noteSeek()` 由 App 在用户拖动时显式重置基准位置。
- 会话结束原因：`playend`（自然播完）/ `ui`（切歌、暂停检查点、退出）/ `exception`（播放错误）/ `interrupt`（崩溃恢复）。
- 暂停不结束会话（只写一次检查点）；切歌 / 自然播完 / 出错 / 退出结算会话。
- 循环/重复播放：每次 `start()` 或开始事件生成新的 `sessionId`，各自独立结算。
- 活动会话每累计 15 秒有效收听（`checkpointSeconds`）写一次检查点；状态切换时写一次，不做每秒写盘。
- 崩溃恢复：启动时 `load()` 将遗留活动会话按最后一次检查点结算一次（`endReason=interrupt`、`recovered=true`）；
  若处于 `Dispatching`（请求已发出但结果未落盘确认），转为 `Failed`（`上次同步中断，结果未知（未自动重试）`），
  不自动重发，避免重复提交。

## 3. 有效播放与上报策略

- 默认策略（`Policy` 可配置）：`validRatio=0.90`、`minListenSeconds=1.0`、
  `fallbackValidSeconds=60.0`（时长为 0 时）、`maxRetries=5`、`checkpointSeconds=15`。
- 完整会话字段：`sessionId, songId, sourceId, accountId, title, artist, album, sourcePlaylist,
  startedAt, endedAt, actualListenSeconds, durationSeconds, completionRatio, syncState, retryCount, lastError, endReason, recovered`。
- 同步状态：`Pending`（等待上报）/ `Synced`（接口回执成功，200）/ `Ineligible`（未达阈值，仅本地统计）/
  `Dispatching`（请求进行中）/ `Failed`（重试耗尽或结果未知）/ `LocalOnly`（未登录账号的有效播放，仅本地）。
- 重试：失败后 `retryCount+1`，记录 `lastError`/`lastAttemptAt`，退避 5/10/20/40/80 秒（上限 300 秒），
  超过 `maxRetries` 标记 `Failed`。
- 账号隔离：会话记录 `accountId`；只上传与当前登录账号一致且派发前再次校验 `provider->account().id` 的会话；
  登录/登出/切换账号时结束当前会话；旧账号待同步记录保留在队列中，不传给新账号。
- 上传队列在一个 `Worker`（共享线程池，不新增常驻线程）中串行处理；不阻塞音频/渲染线程。

## 4. 本地统计（与服务端统计严格分离）

- 今日/本周/本月/累计听歌秒数（本地时区，周一为一周起点；活动会话实时计入）。
- 每日 `played`（播放歌曲数，≥1 秒）/ `valid`（有效播放次数）/ 秒数；保留最近 7 天快照。
- 最近听歌记录（最近 30 条会话，newest first）。
- 最常听歌曲（秒数、播放次数、有效次数）与最常听歌手（秒数、播放次数），聚合按歌曲/歌手长期累计。
- 历史会话保留 1500 条封顶；聚合统计独立于历史裁剪长期保存。

## 5. 网易云服务端接口（实测均返回 code 200）

| 数据 | 接口（实现路径） | 实测结果（2026-12-20） |
|---|---|---|
| 最近播放记录 | `weapi /weapi/play-record/song/list` | `data.total=300`，取前 30 条 |
| 最近一周听歌排行 | `GET /api/v1/play/record?uid=&type=1` | `weekData` 20 条，含 `playCount/score/song` |
| 今日收听歌曲 | `weapi /weapi/content/activity/listen/data/today/song/play/rank` | `data.songDTOs` 16 首 |
| 本周/本月时长 | `weapi /weapi/content/activity/listen/data/realtime/report`（`type=week/month`） | `listenTimeDistributionBlock.playDuration` 单位分钟；54 分 / 1048 分 |
| 累计听歌时长 | `weapi /weapi/content/activity/listen/data/total` | `data.totalDuration=7710942` 秒 |
| 年度听歌报告 | `weapi /weapi/content/activity/listen/data/year/report` | `displayYear=2025`，`yearItems` 6 年（`playNum/playDuration` 秒） |
| 最近常听 | `weapi /weapi/pc/recent/listen/list` | `data.resources` 可用（未在 UI 展示） |
| 上报 startplay/play | **eapi** `https://clientlog.music.163.com/eapi/feedback/weblog` | 回执 `{"code":200,"data":"success","message":""}` |

> 补充：`listen/data/report`（不带 endTime 时返回上一完整周/月，playDuration 分钟）也已探通；`pc/recent/listen/list` 为“最近常听”。
> 旧 weapi `music.163.com/weapi/feedback/weblog` 与 `clientlogusf` weapi 均返回 200 但不计入账号（与 YesPlayMusic#2485 结论一致）。
> 因此最终上报采用官方客户端同款：**clientlog eapi + osx 设备头 + `startplay` 再 `play`**（字段与 `@neteasecloudmusicapienhanced/api`/YesPlayMusic#2485 对齐：logs JSON 字符串、`e_r:false`、`id` 字符串、`time` 数字、`sourceId` 字符串、`content:"id=<sourceId>"`、`mainsite/mainsiteWeb:"1"`）。

## 6. 三层验收结果（如实记录）

### 第 1 层：本地记录/统计 — 通过

- `music_listen_sync` 单测通过（`listen_sync: ok`），覆盖：完整播放、90% 阈值、暂停/缓冲不计时、seek 不计时、
  连续/重复/循环会话、崩溃恢复不重复、派发中断转 Failed、重试/退避/耗尽、账号隔离、未知账号仅本地、
  持久化与聚合一致性。
- `ctest`：34 项测试 33 通过，唯一失败为既有环境限制 `music_cover_resize_queue`（1536×864 屏）。
- App 集成：播放状态事件驱动；无每秒磁盘写；退出时结算并最多等待 1.5s 让上报发出。

### 第 2 层：网易云接口确认接收 — 通过（仅回执）

- 真实会话调用 `reportPlayStart` / `reportPlay`（带歌单 `sourceId`、完整时长 263 秒）：
  `startplay=OK`、`play=OK`；原始回执 `{"code":200,"data":"success","message":""}`。

### 第 3 层：网易云账号实际历史/统计出现记录 — **未通过**

- 基线（2026-12-20 20:14 左右读取）：最近播放 30 条（total=300，最近一条 `playTime=1797754461045`）、
  周排行 20 条、今日收听 16 首、本周 54 分、本月 1048 分、累计 7710942 秒、年度 6 年。
- 目标歌曲（已喜欢、原先不在最近播放前 30/今日/周榜）上报 startplay + play 后：
  - +5s … +100s 轮询：以上所有数值、`recentHasTarget/todayHasTarget/weekRankHasTarget` 均为 0，无变化。
  - 20:56:59 再次只读复查（距最后上报 >15 分钟）：仍与基线完全一致（`todayN=16 / weekMin=54 / monthMin=1048 /
    totalSec=7710942`，最近播放 Top 仍为旧记录）。
- 结论：服务端对本账号/本会话的日志上报只回执成功、**未真正入账**（疑似静默风控或服务端批处理/来源校验）。
  因此本功能目前在账号端不可宣称同步成功；UI 中状态写为“接口已接收”（不写“已同步入账”），
  服务端统计仅显示实时读取到的数据，并在页面标注“接口回执（200）不等于网易云已实际入账，请以服务端数据为准”。

## 7. 失败场景与限制

- 服务端拒绝/网络异常：队列重试 + 退避 + 重试次数/错误原因持久化；耗尽转 Failed（单测覆盖）。
- 服务端读取失败：各读取段独立 try/catch，`ServerData.error` 记录失败项，UI 展示“部分/全部读取失败”。
- 应用异常退出：活动会话检查点恢复；派发中断转 Failed 不自动重发（单测覆盖）。
- 账号切换/登出：旧账号记录不进入新账号上传队列（单测 + 派发前账号校验）。
- 未做：真实断网/恢复的整机 E2E；真实连续播放数分钟的 App 端自动测试；网易云账号实际入账验证（第 3 层失败）。

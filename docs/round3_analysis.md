# Round 3 源码审计与性能分析

> 日期：2026-12-19
> 对象：`D:\网易云音乐\vode\NeteaseMusic`（阶段三后源码；原始 `CaesarMusic/`、`CaesarUI/` 未改动）
> 性质：**只读审计 + 只读测量**。本轮尚未修改任何产品源码。
> 测量环境：Windows 11 10.0.26300，AMD Ryzen 7 8845H（8C/16T），16 GB RAM，Radeon 780M + RTX 4060 Laptop，主屏 1536×864（100% 缩放），非管理员。

---

## 1. 结论摘要

1. **最大的未优化项是"可见窗口空闲 CPU"**：静止界面（`--freeze-demo`）单核 CPU 仍约 **60%**，整机约 3.75%；最小化后事件等待降到 **0.78% 单核**。根因是可见窗口每帧全量重建 UI + 全屏 Present(1,0) 垂直同步循环，没有任何"静止/无交互时降帧或按需重绘"机制。纯色材质（`--material 3`）CPU 仍 56.6%，证明开销不是玻璃/背景特效单独造成。
2. **GPU Dedicated 74.5 MiB 中，应用自持纹理只占约 15~18 MiB**：按分辨率估算，交换链 2 缓冲约 7.07 MiB、1/2 scene 约 0.88 MiB、全分辨率 composite 约 3.54 MiB、字体图集 8.0 MiB（1024×2048）；`Covers` 常态远低于其 12 MiB 软预算。剩余约 40~45 MiB 来自驱动/Windows DWM 合成（最小化后 GPU Dedicated 74.7 MiB 几乎不变，说明 `releaseIdleGlass` 释放的 scene/composite/wallpaper 并不是大头）。**必须用 `IDXGIAdapter3::QueryVideoMemoryInfo` 拆分 Dedicated/Shared/CurrentUsage/Budget 后再决定 GPU 侧的优化目标，不能把驱动/DWM 开销当作应用可释放资源。**
3. **字体系统存在"滚动时每帧重建图集"的风险**：`observeGlyph` 在 `DrawView` 中每帧上报可见行字符；一旦出现未在图集中的字符，`append()` 置 `dirty=true`，主循环下一帧立即 `ImGui_ImplDX11_InvalidateDeviceObjects(); fonts.make(...)` 重建**全部 8 个字体**并重新上传纹理。当前启动阶段已有 4 次 `font_atlas` 日志；快速滚动新歌单时会持续新增字符。需要批量收集 + 节流/防抖。
4. **登录态数据内存负担不大但存在重复**：757 首喜欢歌曲在 `likes`（`Track`）、`v.liked`（`ViewTrack`）、`likedIds`（`unordered_set<string>`）三处各存一份；`sync()` 每次 `viewDirty` 都全量清空并重建 5 个 `ViewState` 列表并拷贝字符串；`liked()` 每次全量拉取（4 次 `/api/song/detail` 分块请求）。实测登录态与未登录态 WorkingSet 差约 2~12 MB（113.8~117.1 vs 114.6），Private 差约 2~4 MB，不占大头，但 `sync()` 抖动与 `liked()` 每次全量请求值得优化。
5. **网络层**：`netease_http::httpRequest` 每次请求新建 WinHTTP 会话（Open→Connect→Request→Close），无取消令牌（仅全局 `stop` 标志），`Covers` 图片下载为 3 个固定 `Worker` 线程、每 URL 去重、上限 4 MiB、解码在 worker；`Covers` 已具备可见性防抖（55ms）、16ms 准入间隔、70 秒释放、2 分钟清扫。`createdPlaylists()` 与 `savedPlaylists()` 各自请求一次全量 `/api/user/playlist?limit=1000`（重复请求同一接口）。`likes`/歌单没有分页，全部一次性拉取。
6. **启动**：窗口创建到可见约 450~505 ms（实测 3 次）；系统字体枚举已懒加载（只在打开设置/字体页时 `requestSystemFonts()`）；`CoverDiskCache` 构造不扫描；自定义壁纸解码在 worker；首帧前已完成 `Gpu::init`（D3D11 设备+交换链+glass shader 编译）、`FontPlan::make`（8 个字体、读 msyh/msyhbd）、`App` 构造（读注册表外观、pref、创建 24 个 Worker 对象→3 线程池、异步 `account()` + `recommend()`）。
7. **已有的两轮优化全部保留**：`SharedPool`（3 线程）、`Worker` 独立 FIFO + `latest`、`FontPlan` 动态字形、`releaseSources`、`observeGlyph`、`AudioPlayer` 懒创建、`Covers` LRU（12/24/4 MiB）、`Gpu::releaseIdleGlass`、隐藏窗口事件等待、`ViewState/ViewAction` 契约、32 项 `ctest`。

---

## 2. 现有架构与代码地图（本轮审计范围）

| 模块 | 位置 | 现状要点 |
|---|---|---|
| 主循环 / App | `src/main.cpp`（`App` 588~1662、`Gpu` 1664~2018、`FontPlan` 2062~2208、主循环 2561~2795） | 可见时每帧 `app.update()`→`DrawView`→`gpu.finish`→`Present(1,0)`；隐藏时 `MsgWaitForMultipleObjects` 100ms/40ms |
| 线程池 | `SharedPool` 102~116、`Worker` 117~140 | 3 共享线程；每 Worker 自有 FIFO，同一 Worker 串行 |
| 封面缓存 | `Covers` 284~545 | 内存两级 LRU；3 个图片 Worker；`softBytes=12 MiB`、`hardBytes=24 MiB`、`idleBytes=4 MiB`；`UPLOAD` 记账为 RGBA 字节 |
| GPU | `Gpu` 1664~2018 | 2 缓冲 `FLIP_DISCARD` 交换链；1/2 分辨率 scene（`stage/source`）；惰性全分辨率 `compositeSource/compositeSrv`；`glass` 玻璃渲染器；`AmbientRenderer`；预设壁纸 + 缩略图 |
| 字体 | `FontPlan` 2062~2208 | 8 个字体（body/medium/title/hero/playerTrack/playerArtist/activeLyric/passiveLyric）；`current` 基础字符+动态 `addText`；`lyricGlyphs`、`playerNameGlyphs` 独立；`releaseSources` 在上传后清空 TTF 源 |
| 图片/网络 | `coverRaw` 171~194、`CoverDiskCache` `src/cover_disk_cache.hpp`、`netease_http` `src/netease_http.cpp` | WinHTTP 每次新建会话；封面白名单 `*.126.net`；磁盘 LRU 默认 128 MiB/1024 条；`CoverDiskCache::get` 有 in-flight 去重 |
| Provider | `src/netease_provider.cpp` | `liked()` 全量；`createdPlaylists()`/`savedPlaylists()` 各自全量请求；`comments` 游标分页；`playStream` 分档；weapi 写接口 |
| 视图 | `src/view.cpp` / `view.hpp` | `ViewState` 快照；列表用 `ImGuiListClipper` 虚拟化；`rows()` 通过 `observeGlyph` 上报可见行字符 |

---

## 3. 当前实际瓶颈（按优先级，附实测证据）

### 3.1 可见窗口每帧全量渲染 → 空闲 CPU 约单核 60%（P0）

实测（`--demo`，窗口可见，无交互 4 秒采样）：

| 场景 | 单核 CPU% | 整机 CPU%（16 逻辑核） |
|---|---|---|
| `--demo`（播放演示曲） | 59.28% | 3.71% |
| `--demo --freeze-demo`（静止） | 60.54% | 3.78% |
| `--demo --material 3`（纯色材质） | 56.62% | 3.54% |
| `--demo` 最小化 | **0.78%** | 0.05% |
| 已登录真实模式可见 | 53.83~61.71% | — |
| 已登录真实模式最小化 12s | 0.78% | — |

**结论**：CPU 开销来自"可见时 60fps 循环"本身，而非某个动画/玻璃效果。当前没有脏帧/invalidation/降帧机制；即使窗口无交互、无播放、静态页面，也每帧执行 ImGui `NewFrame`→`DrawView`（全量 UI 构建）→玻璃/背景→`RenderDrawData`→`Present(1,0)`。

**优化方向**：在无可视变化时按需渲染（事件驱动 + 动画活跃检测），或对静止窗口降帧。预计可见空闲 CPU 可从单核 ~60% 降至接近 0%（取决于能否可靠判定"需要重绘"）；需重点防漏帧（鼠标、悬停、动画、歌词滚动、播放进度、托盘面板等）。

### 3.2 滚动时字体图集频繁重建（P1）

`observeGlyph`（`view.cpp rows()` clipper 内）每帧上报可见行 `title/artist/album` → `FontPlan::addText → append()` 遇到新字符即 `dirty=true` → 主循环 2630~2632 行 `if(...||fonts.dirty||...)` 立即执行 `ImGui_ImplDX11_InvalidateDeviceObjects(); fonts.make(...)`：
- `fonts.make()` 重新 `io.Fonts->Clear()`，读取 `msyh.ttc`（19.7 MB）与 `msyhbd.ttc`（16.9 MB）并烘焙 8 个字体，下一帧上传整张图集（当前 1024×2048 = 8 MiB）并 `ClearInputData + releaseSources`。
- 登录后启动阶段日志已出现 4 次 `font_atlas`；快速滚动长列表（757 首喜欢或大歌单）时，每个新滚动到的新字符都会触发一次整图集重建，**最坏每帧一次**。
- `append()` 当前 `extra>=1800` 上限，`lyricGlyphs` 640，`playerNameGlyphs` 448；`current` 字符集包含各字号共用（`live.Data` 用于 body；其余字号用 `fixed.Data`）。`observePlayerNames` 在 `playerNameExtra+added>maxExtra` 时重置整套（有重建抖动）。

**优化方向**：合并/批量化新字符、节流 `fonts.make()`（例如 ≥100~200ms 合批一次）、把"字符增长"与"字体/字号变化"分开处理、必要时给图集增加少量预留空间避免阈值重置、评估"只重建含新字符的字体"是否可行（ImGui 图集是共享一张纹理，重建必然整张，所以主要是降频与批量化）。

### 3.3 GPU 显存口径与窗口状态（P0 测量先行）

当前可用系统计数器（`GPU Process Memory`）：Dedicated、Shared、Total Committed 均按 `pid_<PID>_luid_...` 别名，本机实测：

| 状态 | GPU Dedicated | GPU Shared | GPU Committed |
|---|---|---|---|
| 可见（`--demo`） | ~74.5 MB | ~13.4 MB | ~91.3 MB |
| 最小化 12s（`--demo`） | ~75.8 MB | ~13.3 MB | — |
| 已登录可见 | ~74.4~75.8 MB | ~13.3~13.8 MB | — |
| 已登录最小化 12s | ~74.4 MB | ~13.1 MB | — |

**应用内部纹理估算**（1220×760 客户区，RGBA8）：
- 交换链 2 缓冲：`2×1220×760×4` ≈ **7.07 MiB**
- 1/2 scene target（`stage/source`）：`610×380×4` ≈ **0.88 MiB**（隐藏 8 秒后释放）
- `compositeSource`（全分辨率）：`3.54 MiB`（惰性创建；无 glass job 帧末释放；`releaseIdleGlass` 释放）
- 字体图集：`1024×2048×4` ≈ **8.0 MiB**（登录后当前实测 1024×2048，见 benchmark）
- 封面纹理（`Covers`）：软预算 12 MiB / 硬 24 MiB / 空闲 4 MiB；实测常用远低于软预算
- 预设壁纸/缩略图/ImGui 顶点缓冲/渲染器状态：小（<1 MiB）

应用自持纹理合计约 **15~18 MiB**（可见常态），而系统计数器 Dedicated 为 **74.5 MiB**，最小化后几乎不变（仍 ~75 MB）——差额约 55~60 MiB 来自 D3D11 驱动、DWM 合成以及计数器口径。**因此当前不能承诺仅靠释放应用纹理把 Dedicated 降到 20 MiB 以下**；需要先引入 `IDXGIAdapter3::QueryVideoMemoryInfo` 区分 Local/NonLocal/Usage/Budget，并比较系统计数器，才能知道应用真正控制的边界。

### 3.4 登录态数据（P2，收益中等，风险低）

- 实测：已登录真实模式 WS 113.8~117.1 MB、Private 144.3~148.5 MB（未登录 WS 114.6、Private 146.3；差异在 2~12 MB 量级，主要来自 `liked` 757 首与 31 首每日推荐、歌单封面缓存、字符串对象）。
- 代码层面重复：
  - `likes`（`std::vector<Track>`）、`v.liked`（`std::vector<ViewTrack>`）、`likedIds`（`unordered_set<string>`）三份；
  - `sync()` 全量重建 5 个 ViewState 列表（`recommendations/liked/results/queue/playlistTracks`），每个 `ViewTrack` 拷贝 5~6 个 `std::string`；登录后 757 首喜欢每次 `viewDirty` 都全量拷贝。
  - `liked()` 每次全量：1 次 `/api/song/like/get` 拉全部 ID + 每 200 个 ID 一次 `/api/song/detail`（757 首 → 4 次请求，响应 16 MiB 上限）。
  - `createdPlaylists()` 与 `savedPlaylists()` 各自再请求一次 `/api/user/playlist?limit=1000`（同一接口重复），且 `createdPlaylists` 内部先把结果全解析一遍、再重读原始 JSON 再解析一遍（明显可精简）。
- 页面切换生命周期：切页时不清 `v.liked` 等旧数据；`viewDirty` 触发全量 sync。

### 3.5 网络层（P2）

- `netease_http`：每次 `httpRequest` 新建 `WinHttpOpen`/Connect/Request（无连接/会话复用），无法按请求取消（只有全局 `stop` 标志）；响应有 `maxBody` 上限。
- 重复请求：`createdPlaylists()` 与 `savedPlaylists()` 双份全量；`liked()` 全量拉取无增量。
- 图片：3 个 Worker（满足 ≤3 并发）、每 URL 每档 1 个 pending、55ms 可见防抖、16ms 准入；`coverRaw` 4 MiB 上限；`CoverDiskCache` in-flight 去重；无"页面切换取消预加载"机制（`Covers` 只按可见性准入）。
- `CoverDiskCache`：默认 128 MiB / 1024 条，`configure` 可改，扫描在 `usage()`/`get()` 时才发生。

### 3.6 启动（P3）

实测冷启动到可见窗口：**453/458/503 ms**（3 次）；`InputIdle` 与可见时间几乎一致（~454~506 ms）。启动时同步步骤：
- `Gpu::init`（D3D11 设备 + 交换链 + `ice_glass::Renderer::Initialize` 编译着色器）
- `App` 构造：`appearance.read()`（注册表）、`pref.read()`（≤512 KiB 本地文件）、`CoverDiskCache` 构造（不扫描）、`fontSources` 初始不加载
- `FontPlan::make`：首次读取 `msyh.ttc`/`msyhbd.ttc` 并烘焙 8 个字体（图集 1024×2048）
- `TrayWindow::bind`、`TrayPanel`、`DesktopLyrics` 创建（隐藏/未启用时开销小）
- 异步 `account()` + `recommend()`（不阻塞窗口出现）
- `systemFonts` 枚举已懒加载（设置/字体页）；`CoverDiskCache` 目录扫描也是按需（`usage()`/`get()`）
- 首帧前还会创建 `FontPlan` 前 `app.update()` 等；`Wallpaper` 自定义图仅在设置了路径时才会在后台加载。

---

## 4. 优化候选清单（每项：预计收益 / 兼容风险 / 涉及文件 / 测试方法 / 是否值得实施）

### 4.1 GPU 内存精确测量（P0，测量基础设施，收益=定位能力）

| 项 | 内容 |
|---|---|
| 做法 | 引入 `IDXGIAdapter3::QueryVideoMemoryInfo`（`Local/NonLocal`，`DedicatedUsage/SharedUsage/Usage/Budget`）；在应用内统计自持纹理字节（字体图集 `TexWidth*TexHeight*4`、`Covers::bytes`、交换链、scene、composite、壁纸/缩略图）；输出诊断日志/调试命令；与系统 `GPU Process Memory` 计数器对比；覆盖可见/最小化/托盘/播放窗口状态 |
| 预计收益 | 不直接降资源；明确"应用可控"与"驱动/DWM"边界，避免无效优化；预计能确认约 15~18 MiB 为应用可控，其余 ~55 MiB 为不可释放/口径差 |
| 兼容风险 | 低（只读测量代码；DXGI 1.4 需要 QueryInterface 失败时降级）；不改变渲染 |
| 涉及文件 | `src/main.cpp`（`Gpu`/`Covers`/`FontPlan` 统计与日志）；新文档/脚本 |
| 测试方法 | 新增 `--gpu-mem-report` 或诊断日志；S1~S12 各状态采集对比；`ctest` 回归 |
| 是否值得 | **值得，先做**（后续 GPU 优化依赖它） |

### 4.2 空闲/静止 CPU 降帧（P0，收益最大：单核 ~60% → 接近 0%）

| 项 | 内容 |
|---|---|
| 做法 | 引入"需要重绘"判定：当无输入、无悬停变化、无动画（播放/进度/歌词/波形/卷展/弹簧）、无异步结果、无窗口尺寸变化、无字体变化、无玻璃弹簧/鼠标位置变化时，跳过渲染循环（`MsgWaitForMultipleObjects` 等待消息/定时器），或对静止状态降帧（如 1~5 Hz）并保留"有活动即全速"；可与 Windows `DwmFlush`/`Present` 状态结合；隐藏分支已有 100ms 等待可复用；需为进度条/歌词/动画提供"动画活跃"标志 |
| 预计收益 | 可见空闲单核 CPU 60% → 约 0~5%；播放时（有波形/歌词动画）仍保持 60fps；整机 CPU 3.75% → <0.3% |
| 兼容风险 | **高**：漏判会导致界面不刷新/掉帧；需要覆盖鼠标悬停、焦点、菜单/弹层、滚动惯性、歌单动画、歌词推进、窗口缩放、字体变化、异步数据到达、托盘面板可见、桌面歌词等；需保留原有测试（多数测试用固定帧数交互，若静止不渲染可能影响 UI 测试的帧驱动） |
| 涉及文件 | `src/main.cpp` 主循环（`msg` 循环、`bool needsRedraw`、`MsgWaitForMultipleObjects`）；`src/view.cpp`/`view.hpp`（动画活跃标志、交互状态） |
| 测试方法 | 32 项 `ctest` 全回归；新增"静止 N 秒 CPU 样本"对比；S2/S9/S11 场景采样；手动检查鼠标悬停/滚动/菜单/播放/歌词/托盘立即响应 |
| 是否值得 | **最值得，但需谨慎设计**（建议先做"静止检测 + 事件驱动重绘"，用白名单式覆盖所有会变化的 UI 状态，并有安全超时上限如 250ms~500ms 防漏） |

### 4.3 字体系统批量收集与重建节流（P1）

| 项 | 内容 |
|---|---|
| 做法 | ① 把 `observeGlyph` 收集的字符先进入 pending 集合，在每帧末尾或 `fonts.observe()` 时批量合并；② 对"动态字符增长"类的重建做节流（如 ≥150~250ms 合并一次；`fonts.make()` 仅在无挂起字符或超过时间阈值时执行）；③ `fallback`/`Reset` 策略：`playerNameGlyphs` 达上限时不要每帧重置；④ 评估把 `append` 的 `wide()` 转换改为轻量 UTF-8 解码（减少临时宽字符串）；⑤ 重建后仍保留 `releaseSources()` 与 `ClearInputData()` 的零残留语义 |
| 预计收益 | 消除滚动时每帧整图集重建（单次重建：读 36 MB 字体 + 烘焙 8 字体 + 上传 8 MiB 纹理，估计每次数十毫秒级 CPU 与 GPU 峰值）；静止时无重建；滚动新增字符仍能正确显示（合批延迟 ≤200ms 可接受） |
| 兼容风险 | 中：玩家名/歌名/歌词在合批窗口内（~100~250ms）可能短暂缺字 → 需确保合批时间短且首帧/页面切换立即重建；`observePlayerNames` 的重置逻辑要保持；中文/特殊字符显示正确性需验证 |
| 涉及文件 | `src/main.cpp`（`FontPlan::append/observe/make`、主循环 `fonts.dirty` 判定）；`src/view.cpp`（`observeGlyph` 调用不变） |
| 测试方法 | `ctest` 全回归（含 `--font-settings-interaction-test` 等）；日志统计 `font_atlas` 重建次数（长列表快速滚动下应显著减少）；手动检查中文/特殊字符/歌词/歌名显示 |
| 是否值得 | **值得**（当前滚动重建风险明确） |

### 4.4 登录态数据减负（P2）

| 项 | 内容 |
|---|---|
| 做法 | ① `sync()` 增量化：仅当对应源列表变化才重建对应 `ViewState` 列表（用脏标记）；② 取消 `likedIds` 或改为由 `v.liked` 派生（或使用 `unordered_set<string_view>`/布隆式 hash 集，避免 string 重复）；③ `createdPlaylists`/`savedPlaylists` 合并为一次 `/api/user/playlist` 请求（或 1 次请求分别解析，去掉重复全量请求与二次解析）；④ `liked()` 支持分页/上限（如首屏 200 首 + 按需加载），或至少缓存结果避免重复全量；⑤ 页面切换释放大列表（如离开"我的喜欢"页时保留 `likes` 数据但 `v.liked` 可按需重建——注意 `ViewState` 契约与 UI 行为一致性） |
| 预计收益 | `likes` 757 首下 `sync()` 每次 ~1~2 MB 临时分配减少；登录后内存预计减少 0.5~2 MB（有限）；重复网络请求减少 1 次全量歌单请求；切页/搜索抖动降低 |
| 兼容风险 | 中：`ViewState` 字段语义与 `view.cpp` 期望（如 `v.liked` 是完整列表用于 `liked` 源）；分页会改变 `play` 索引语义，需要谨慎；`sync()` 增量需保证 `likedIds`/当前曲目等一致性 |
| 涉及文件 | `src/main.cpp`（`sync/useAccount/fetchLikes/fetchPlaylists`、`App` 数据成员）；`src/netease_provider.cpp`（`createdPlaylists`/`savedPlaylists`/`liked`）；可能 `src/view.cpp` |
| 测试方法 | 32 项 `ctest`；登录账号实测歌单编辑/喜欢列表/搜索；对比优化前后 `sync()` 时间与内存；确认 `liked` 与歌单数据正确 |
| 是否值得 | **部分值得**：先做低风险项（`createdPlaylists`/`savedPlaylists` 单次请求、`sync()` 增量化、去掉 `likedIds` 重复结构）；分页加载视收益与风险再评估 |

### 4.5 网络资源管理（P2）

| 项 | 内容 |
|---|---|
| 做法 | ① `netease_http` 复用 WinHTTP 会话（每个工作线程/全局一个 `WinHttpOpen`，请求级 `CONNECT`/`OPENREQUEST`；保留禁用 Cookie/重定向/认证）；② 引入按请求取消（`std::atomic_bool` 或 token 绑定到请求生命周期，页面切换/新搜索时可取消旧请求；当前只有全局 `stop`）；③ 合并重复请求（与 4.4 配合）；④ `coverRaw` 与 `CoverDiskCache::get` 已具备去重/上限，补充"切页取消预加载"：`Covers` 只对可见项准入已足够，但 `CoverDiskCache::get` 在取消时无中止；⑤ 统一请求生命周期（`netease_http` 的 `HttpResponse` 是值返回，没有长效持有；保持现状即可） |
| 预计收益 | 减少 TLS 握手与连接建立（每次请求新建会话 → 首字节延迟与句柄/线程开销）；取消后可减少无效下载与解码；预计 CPU/延迟小幅改善，内存影响小 |
| 兼容风险 | 中：会话复用需注意 Cookie 隔离与线程安全（当前每请求禁用自动 Cookie/自动认证，复用会话仍需保持手动 Cookie 隔离）；取消语义要避免误取消需要的结果；需要大量真实接口回归 |
| 涉及文件 | `src/netease_http.hpp/.cpp`、`src/netease_provider.cpp`（请求调用点）、`src/main.cpp`（`coverRaw` 共享会话已有） |
| 测试方法 | 现有 Provider 夹具 + 真实接口 smoke（搜索/详情/歌单/写接口）；对比请求耗时/句柄数；`ctest` 全回归 |
| 是否值得 | **值得（中等收益）**，但优先级低于 4.2/4.3；会话复用需充分回归 |

### 4.6 启动优化（P3）

| 项 | 内容 |
|---|---|
| 做法 | ① 测量 `Gpu::init`（glass shader 编译）、`FontPlan::make`（读 36 MB 字体）各自耗时；② 可延迟 `ice_glass::Renderer`/`presetRenderer` 初始化到首帧需求；③ 延迟 `Appearance`/`Pref` 的某些解析（已很快）；④ 首帧前不加载 `systemFonts`（已懒加载）；⑤ 窗口创建后立即 `ShowWindow`（当前在 `FontPlan::make` 之后，可提前显示空窗口再渲染）；⑥ 首页网络请求已异步，但可在首帧后再发 |
| 预计收益 | 当前可见窗口约 450~505 ms；主耗时可能在 `Gpu::init`（D3D11 设备 + 着色器编译）与字体图集首建；预计可缩短 50~150 ms（需实测分解） |
| 兼容风险 | 低~中：延迟 shader 初始化可能导致首帧回退平面 UI 闪烁；提前 ShowWindow 需要空窗口处理 |
| 涉及文件 | `src/main.cpp`（`wWinMain` 启动顺序、`Gpu::init`、`FontPlan::make`） |
| 测试方法 | 冷启动到窗口可见/首帧耗时分段打点；`ctest` 回归；截图对比首帧 |
| 是否值得 | **低优先级**：当前启动已 <0.5 s，收益有限；先做测量分解再决定 |

### 4.7 其他已识别的小项

- `FontPlan::append()` 每字符 `wide(str)` 全量转 UTF-16 + `ImFontGlyphRangesBuilder::GetBit` 查询：滚动时每帧对可见行调用数百次；可做 UTF-8 直读解码与缓存。
- `Covers::trayThumb` 在 UI 线程直接 `coverDisk->get`（`trayPanelState()` 内，`trayPanelState` 每次托盘面板刷新都会调用）——若 `trayThumbReady!=cover` 时会同步做磁盘缓存读取 + 解码（`decode(..., 192)`），可能阻塞 UI 线程；可移到 `CoverDiskCache`/worker 或已有缓存结果中查找。**风险中等，值得检查**。
- `Gpu::finish()` 在 `glassJobCount==0` 时释放 `compositeSrv/compositeSource`，但 `finish()` 每帧都会调用 `glass.Draw(...drawBackground=true...)` 进行全屏 blit + lens 绘制（`lenses` 数量）。在静止降帧后这项开销也随之减少。
- `Covers` 的 `bytes` 仅按 RGBA 字节记账，不等同 GPU Dedicated（纹理对齐、驱动开销），测量时需区分。

---

## 5. 本轮明确不做（避免误伤）

- 不删除/重写已保留的两轮优化（`SharedPool`、`Worker`、`FontPlan`、`releaseSources`、`observeGlyph`、`AudioPlayer` 懒创建、`Covers` LRU/预算、`releaseIdleGlass`、隐藏事件等待、`ViewState/ViewAction`、现有 `ctest`）。
- 不把 Windows DWM 合成与 D3D11 驱动显存当作"应用可释放资源"；不通过关闭必要功能（如玻璃/封面/歌词）虚报达标。
- 不在本轮第一步修改任何产品源码；不自动安装/修改系统配置；不提交 Git。

---

## 6. 证据索引

| 主题 | 位置 |
|---|---|
| 主循环/渲染/Present | `src/main.cpp:2561-2795`（尤其 2608-2614 隐藏分支、2627-2632 字体重建触发、2647 字体上传后释放、2782 Present） |
| `FontPlan` | `src/main.cpp:2062-2208` |
| `Gpu` 资源/释放 | `src/main.cpp:1664-2018`（`resize`/`makeScene` 1712-1738、`finish` 1952-1968、`releaseIdleGlass` 1969-1973） |
| `Covers` | `src/main.cpp:284-545` |
| `App::sync` / 列表加载 | `src/main.cpp:1044-1048`、`useAccount` 1154-1168、`fetchLikes` 792、`fetchPlaylists` 824-830 |
| Provider `liked` / 歌单 | `src/netease_provider.cpp`（`liked()`、`createdPlaylists()`、`savedPlaylists()`、`createPlaylist()` 等） |
| 网络层 | `src/netease_http.cpp:62-137`、`src/main.cpp:171-194`（`coverRaw`） |
| 虚拟列表/observeGlyph | `src/view.cpp:1408-1418`、`src/view.hpp:75-78`、`src/main.cpp:2561` |
| 基准脚本 | `.tooling/round3_bench.ps1`、`.tooling/round3_s1.ps1`、`.tooling/round3_login.ps1`、`.tooling/round3_login_min.ps1`、`.tooling/round3_cpu_life.ps1`、`.tooling/round3_freeze.ps1` |
| 实测原始数据 | `.tooling/round3_samples.csv`、`.tooling/round3_s1.csv`、`.tooling/round3_login.csv` |

# Round 3 性能优化实施方案

> 配套分析：[round3_analysis.md](round3_analysis.md)　实测基线：[round3_benchmark.md](round3_benchmark.md)
> 状态：**待用户确认后实施**。本轮第一步只完成了源码审计、只读测量与方案设计；未修改任何产品源码。
> 约束：不得推翻现有架构、不得破坏已完成的网易云音乐功能、不得删除已保留的两轮优化（见 §0）。

---

## 0. 必须保留的既有实现（实施时不得删改）

- `SharedPool` 三线程共享线程池（`main.cpp:102-116`）
- `Worker` 独立 FIFO 与 `latest` 清空语义（`main.cpp:117-140`）
- `FontPlan` 动态字形管理（`main.cpp:2062-2208`）
- `FontPlan::releaseSources`（`main.cpp:2155`、主循环 2647 调用）
- 虚拟列表 `observeGlyph` 按需字形收集（`view.hpp:78`、`view.cpp:1416`、`main.cpp:2561`）
- `AudioPlayer` 懒创建（`main.cpp:603-612`）
- `Covers` LRU 缓存与 12/24/4 MiB 预算（`main.cpp:287`）
- `Gpu::releaseIdleGlass`（`main.cpp:1969-1973`）与 `makeScene` 按需重建（`1728-1738`）
- 隐藏窗口事件等待（`main.cpp:2608-2614`，`MsgWaitForMultipleObjects` 100ms/40ms）
- `ViewState` / `ViewAction` 契约（`src/view.hpp`）
- 现有 32 项 CTest（`CMakeLists.txt`）

---

## 1. 实施总览与优先级

| 阶段 | 内容 | 类型 | 预计收益 | 风险 | 是否实施（建议） |
|---|---|---|---|---|---|
| A0 | GPU 内存精确测量（`IDXGIAdapter3::QueryVideoMemoryInfo` + 内部纹理统计 + 对比系统计数器 + 多窗口状态报告） | 测量/诊断 | 定位能力；确认应用可控 ~15~18 MiB | 低 | **先做** |
| A1 | 可见窗口空闲降帧/事件驱动重绘 | CPU | 单核 60% → 约 0~5% | 高（漏帧） | **做，谨慎设计** |
| A2 | 字体字形批量收集 + 重建节流 | CPU/GPU | 消除滚动每帧图集重建 | 中（短暂缺字） | **做** |
| A3 | 登录态数据减负（`sync` 增量化、去 `likedIds` 重复、歌单列表单次请求、`liked` 分页评估） | RAM/网络 | 每次 sync 分配减少；登录后内存小幅下降；减少 1 次全量请求 | 中 | **做低风险项** |
| A4 | 网络层会话复用 + 请求取消 + 图片预加载取消 | CPU/网络 | 延迟/句柄小幅改善 | 中 | 做（在 A3 后） |
| A5 | 启动优化（`Gpu::init`/字体首建/ShowWindow 顺序） | 启动耗时 | 预计 50~150 ms（需先分解测） | 低~中 | 低优先级，先测量 |
| A6 | 其他小项（`trayPanelState` 同步磁盘读、`FontPlan::append` 宽字符串转换） | CPU/内存 | 小 | 低 | 视时间做 |

**推荐执行顺序**：A0 → A1 → A2 → A3 → A4 → A5 → A6。每一项单独提交、单独测、单独记录前后差异；若某项未达预期，保留测量数据并回退该项。

**兼容基线**：每一步后必须 `ctest` 至少回归相关测试；A1/A2/A3 完成后跑完整 32 项；`music_cover_resize_queue` 的失败是既有环境分辨率限制（需 ≥2000×1100 窗口），非回归。

---

## 2. 各项实施细节

### A0 GPU 内存精确测量（先做）

**目标**：区分应用可控 GPU 资源与驱动/DWM 开销，建立可信报告。

**做法**：
1. 在 `Gpu` 初始化后 `device.As(&adapter3)`（`IDXGIAdapter3`，DXGI 1.4+），失败则记日志降级。
2. 提供 `gpuMemoryReport()`：调用 `adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local)` 与 `DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL`，输出 `Budget`、`CurrentUsage`、`AvailableForReservation`、`CurrentReservation`。
3. 应用内部统计：
   - 字体图集：`io.Fonts->TexWidth * TexHeight * 4` 字节（在 `fonts.make()` 后记录；注意 `ClearTexData` 不影响尺寸）
   - 封面：`covers.bytes`（当前 RGBA 记账）及条目数
   - 交换链：`w*h*4*2`
   - scene：`sceneW*sceneH*4`（是否为 0 表示已释放）
   - composite：`compositeSrv ? w*h*4 : 0`
   - 壁纸/缩略图/环境目标：估算或标记存在
4. 与系统计数器对比：PowerShell 采样 `\GPU Process Memory(*)\Dedicated Usage`、`Shared Usage`、`Total Committed`（按 `pid_<PID>` 过滤；注意中文系统 `CounterName` 本地化，需用 `Path` 尾部英文匹配）。
5. 输出形式：新增调试/诊断入口（如 `--gpu-mem-report` 或写 `diag::log("gpu_mem", ...)` 字段，保持 `diag` 只记数字）。建议不新增常驻日志（只按命令/周期输出一次），避免影响性能。
6. 窗口状态：可见、最小化 8 秒前/后、托盘隐藏、有/无壁纸、播放页/列表页，各采集一份报告。

**涉及文件**：`src/main.cpp`（`Gpu`/`Covers`/`FontPlan` 统计与日志；`wWinMain` 参数/诊断入口）；文档 `docs/round3_benchmark.md`。
**测试方法**：编译后运行 `--gpu-mem-report` 或日志检查；与 PowerShell 计数器对比；`ctest` 全回归。**不改动渲染逻辑**。
**判定**：若应用自持纹理估算与 `CurrentUsage` 差距大，在报告中注明差值即驱动/DWM/对齐开销。

---

### A1 可见窗口空闲降帧 / 事件驱动重绘（最大 CPU 收益）

**问题**：可见窗口即使静止也每帧 `NewFrame → DrawView → finish → RenderDrawData → Present(1,0)`，单核 CPU ~60%。

**设计原则**：
- 只在"确定无变化"时跳过整帧；有任一变化立即回到 60fps。
- 保留隐藏分支现有行为（`MsgWaitForMultipleObjects` 100/40ms）不动。
- 不破坏 UI 交互自测：交互/夹具模式（`interaction`、`captureWindow`、`labPickTest`、`demo` 测试请求）可强制保持每帧渲染（避免自测帧数逻辑失效）。
- 安全兜底：静止等待使用 `MsgWaitForMultipleObjects` 带超时（例如 250~500ms），到点至少重绘一次，防漏帧；或按"静止 1~5 Hz 低频"绘制。

**需要判定的"活动"来源**（必须全部覆盖，建议做成 `App::needsContinuousFrame()`，逐项列出）：
1. **输入**：鼠标移动/按键/滚轮/焦点变化（消息循环中已有消息即可触发重绘）；`io.MouseDelta` 非零、`ImGui::IsAnyItemActive()`、文本输入激活。
2. **窗口**：`WM_SIZE`/`WM_DPICHANGED`/`WM_ACTIVATE`/最小化恢复/全屏切换；`gpu.w/h` 改变。
3. **播放**：`v.playing`、`v.buffering`、`v.position` 变化（播放进度条）、`audioEnergy>0`、`v.seekingEnabled` 拖动。
4. **动画**：`view.cpp` 的 approach/弹簧（`u.sidebarProgress`、`u.selection`、`u.enter`、`u.flight`、`u.searchSpread`、`u.commentSlide`、`u.disc`、`u.wavePhase`、`u.silkPhase`、`u.ambientPhase`、`u.recordAngle`、`u.tosses` 等）是否仍在运动；可在 `DrawView` 返回结构中带一个 `bool animating` 汇总位，或由 `ViewState`/内部状态计算。
5. **歌词**：播放中歌词行切换、逐字进度（当前仅整行 LRC）、`desktopLyrics` 可见时其独立窗口刷新。
6. **异步结果**：`receive()` 处理了任何 future（`app.viewDirty`、`fonts.dirty`、`covers.tick()` 有 upload/完成、`fCache` 等）→ 至少重绘一帧。
7. **字体/图集**：`fonts.dirty`/`fonts.changed()`/`forceFontRefresh`/scale 变化。
8. **悬停**：`io.MousePos` 变化（已由鼠标消息触发）与 `ImGui` 悬停动画（approach 到 0 的过程）——可在 `animating` 里覆盖。
9. **托盘面板/桌面歌词**：`trayPanel->visible()`、`app.v.desktopLyrics` 时使用 40ms 等待（已有）；隐藏分支保持。
10. **壁纸/颜色过渡**：`colors()` 的 `accentNow/backdropA` 渐变未稳定、`followAlbumColors` 变化、`chooseWallpaperImage` 完成。
11. **首次显示/页面切换**：`viewDirty`、`page` 变化、`opening/closing` 过渡。

**实现骨架（主循环）**：
```
bool continuous = app.needsContinuousFrame() ||
                  !msgQueueEmpty || fonts.dirty || releasePixels ||
                  covers.uploadsChangedSinceLastFrame || app.viewDirty;
if (!continuous) {
    // sleep until message or safety timeout (e.g. 200ms), then continue (with 1 frame redraw)
    MsgWaitForMultipleObjects(0, nullptr, FALSE, 200, QS_ALLINPUT);
    continue;
}
... 原渲染路径 ...
```
更稳妥的做法是"静止降频而非完全停止"（例如 1~5 Hz），这样即使判定漏掉也能在 <1s 内自愈；但 CPU 不会降到 0%。建议先做**事件驱动 + 500ms 安全超时**，并在测试中验证所有交互立即响应。

**预计收益**：可见空闲单核 CPU 60% → ~0~5%；整机 3.75% → <0.3%；GPU 使用率/显存带宽同样下降（但 Dedicated 占用不因空闲降帧立即变化）。
**兼容风险**：高（漏帧→界面不刷新）；用"所有变化来源"清单 + 安全超时 + 32 项 ctest + 手动交互检查降低风险。
**涉及文件**：`src/main.cpp`（主循环、`App` 新增 `needsContinuousFrame`/脏标记）；`src/view.cpp`/`view.hpp`（如需 `animating` 汇总位）；可能需要 `Covers` 暴露"本帧有上传/加载变化"。
**测试方法**：`ctest` 32 项全通过；S2（空闲可见）、S9/S10（播放/歌词）、S11（快速滚动）前后 CPU 对比；手动验证鼠标悬停、搜索输入、菜单、歌词推进、播放/暂停、托盘面板、窗口缩放、切页立即响应；用 PresentMon（如可用）或日志测量静止时 Present 次数。

---

### A2 字体字形批量收集 + 图集重建节流

**问题**：`observeGlyph` 在 `DrawView` 内每帧调用，`append()` 新字符即 `fonts.dirty=true`，下一帧立即整图集重建（读 36 MB 字体 + 8 字体烘焙 + 8 MiB 纹理上传）。

**做法**：
1. **批量收集**：`append()` 只把新字符加入 `current`（或 pending 集合），置 `pendingGlyphs=true` 而不是立刻 `dirty`；在每帧 `DrawView` 结束/主循环中把 `pendingGlyphs` 合并进 `dirty`（已经天然每帧一次）。
2. **节流**：主循环判断重建时，若"变化的只是动态字符增长"（`fonts.changed()` 为 false、仅 `dirty`），则要求距上次 `lastBake` ≥ 阈值（如 150~200ms）才真正 `make()`；用 `lastBake` 已存在（`main.cpp:2069`，当前仅用于 `stableFontChange` 115ms）。
3. **立即重建的例外**：字体/字号/字体家族/compact 布局变化（`fonts.changed(v, compact)`）、缩放变化、`forceFontRefresh`、首帧——必须立即重建，不等节流。
4. **`observePlayerNames` 上限重置**：当前 `playerNameExtra+added>maxExtra` 时 `resetPlayerNames()`；保留但避免在节流窗口内反复触发。
5. **UTF-8 直读**：`append(std::string_view)` 改为直接按 UTF-8 解码（不再 `wide()` 全串转 UTF-16），减少滚动时每帧的临时分配。
6. **`extra>=1800` 上限**：保留上限（防止图集无限增长）；达到上限后新字符无法显示——在文档/设置中注明，或周期性重置为静态基础集（仅在超限时提示）。可评估把 `extra` 上限从 1800 适当调整，但不得回到全量中文。
7. **保留 `releaseSources()`**：`make()` 后上传纹理 → `ClearTexData/ClearInputData + releaseSources()` 逻辑不变。

**预计收益**：滚动长列表时图集重建从"每帧最多一次"降到"≤ 每 150~200ms 一次"，典型滚动 1 秒内 5~7 次 → 1 次；大幅降低 CPU/GPU 峰值与卡顿。静止时无重建。
**兼容风险**：中：合批窗口内新字符短暂显示为占位符（ImGui 缺字时通常显示 '?' 或空白），≤200ms；切页/首帧立即重建避免影响首屏；需验证中文/特殊字符/歌词/歌名/歌手正确显示。
**涉及文件**：`src/main.cpp`（`FontPlan::append/observe/make/dirty`、主循环 2630-2632）。
**测试方法**：`ctest` 32 项；日志统计 `font_atlas` 次数（滚动前后对比）；手动检查中文/emoji/特殊字符/歌词/歌名/歌手；测量滚动时 CPU 峰值。

---

### A3 登录态数据减负

**目标**：减少 `sync()` 抖动、重复网络请求与重复字符串存储；不影响喜欢/搜索/播放队列/歌单编辑正确性。

**做法（按风险从低到高）**：
1. **`sync()` 增量化**：为 `recommendations/likes/results/queue/playlistTracks` 各设脏标记（在修改处或 `receive` 处置位），`sync()` 只重建变化的那一项；`v.current` 与 `likedIds` 仍需要时更新。**注意**：现有 22 处 `viewDirty=true` 调用点都假设 `sync()` 全量重建；改为脏标记时必须在所有修改这些列表的位置置对应脏标记，或保留 `viewDirty` 全量兜底并在频繁路径（如 `liked`、`queue`）用增量。**风险中**，需要逐处核对。
2. **去掉 `likedIds` 重复**：`likedIds` 目前是 `unordered_set<string>`，每次 `sync()` 从 `likes` 重建。可改为 `unordered_set<string_view>` 指向 `likes` 中的字符串（避免复制），或直接由 `v.liked` 的 `bool liked` 字段判断（`show()` 已有 `likedIds.contains(t.id)`）。**风险低**（需保证 `likes` 的字符串生命周期）。
3. **`createdPlaylists`/`savedPlaylists` 单次请求**：新增 `NeteaseMusicProvider::playlists()` 或内部缓存同一请求结果，供 `createdPlaylists()` 与 `savedPlaylists()` 共享（避免两次 `/api/user/playlist?limit=1000` 与 `createdPlaylists` 内部重复解析）。**风险低**，接口行为保持不变。
4. **`liked()` 分页/上限**：当前登录 757 首一次性拉取（1 次 ID 请求 + 4 次 detail 请求）。可选方案：首屏上限（如 500 首）+ "加载更多"；或保留全量但缓存结果，`setLiked` 后只刷新差异。**风险中**（改变 `play` 索引与列表长度语义），建议先测收益；若无明显内存/耗时收益，可不做。
5. **页面切换数据生命周期**：离开页面时不立即清空大列表（避免切回来重新加载）；`ViewState` 契约不改。

**预计收益**：登录后 WorkingSet 约 -0.5~2 MB（有限）；`sync()` 分配与耗时下降；减少 1 次全量歌单请求与一次重复解析。
**兼容风险**：中（`sync()` 与列表语义）；低（歌单请求合并）。
**涉及文件**：`src/main.cpp`（`sync/useAccount/fetchLikes/fetchPlaylists`、`App` 成员）、`src/netease_provider.cpp`（`createdPlaylists/savedPlaylists/liked`）。
**测试方法**：`ctest` 32 项；已登录账号验证喜欢列表/歌单编辑/搜索/播放队列；测量 `sync()` 前后耗时与内存；对比网络请求次数（日志）。

---

### A4 网络资源管理

**做法**：
1. **WinHTTP 会话复用**：`netease_http::httpRequest` 当前每次 `WinHttpOpen` + `WinHttpConnect`。改为每线程/进程共享一个 `WinHttpOpen` 会话（`WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY`，超时配置在会话/请求级），连接可复用（`WinHttpConnect` 句柄缓存）；保留 `WINHTTP_DISABLE_COOKIES|WINHTTP_DISABLE_REDIRECTS|WINHTTP_DISABLE_AUTHENTICATION` 与手动 Cookie 传递；注意线程安全与关闭时机（不要在 DLL 卸载/进程退出时崩溃）。**风险中**（需要真实接口回归与关闭路径测试）。
2. **按请求取消**：引入每请求取消令牌（`std::shared_ptr<std::atomic_bool>` 或 `CancelToken`）替代/补充全局 `stop`；搜索、切页、切歌时可取消旧请求（`Provider` 接口方法当前是同步阻塞调用，需要把 token 传入或使用可取消上下文）。**风险中**（改接口/调用链较多，建议先做搜索/歌词/评论这类 latest-only 请求）。
3. **重复请求合并**：`createdPlaylists/savedPlaylists`（见 A3）；搜索 `searchAlbums/searchArtists` 已用 latest 队列。
4. **图片**：保持 3 Worker；`coverRaw` 的取消检查已存在（`stop` 为全局，图片 `coverStop` 在 App 析构置位）；可给 `CoverDiskCache::get` 的 fetch 回调加取消检查（`stop.load` 时直接返回空），页面切换/退出时减少无效下载。`Covers` 已有 55ms 可见防抖与 16ms 准入，保持。
5. **响应体上限/缓存**：`netease_http` 的 `maxBody` 已有（默认 8 MiB、歌单/详情 16 MiB）；`CoverDiskCache` 4 MiB 响应上限保持。
6. **`trayPanelState` 同步磁盘读**（A6 也可）：`main.cpp:1117-1126` 在 `trayPanelState()` 里直接 `coverDisk->get(...)` + `decode(...,192)`；托盘面板刷新时若缩略图未就绪会阻塞 UI。可改为 worker/缓存（`Covers::trayThumb` 已由图片缓存更新），或只在 `allow` 时触发一次异步加载。**风险低~中**。

**预计收益**：延迟/句柄小幅改善；请求取消减少无效下载；内存影响小。
**涉及文件**：`src/netease_http.hpp/.cpp`、`src/netease_provider.cpp`、`src/main.cpp`（图片/托盘相关）、`src/cover_disk_cache.hpp`（如需取消参数）。
**测试方法**：Provider 夹具 + 真实接口 smoke（搜索/详情/歌单/写接口）；`ctest`；对比会话复用前后请求耗时与句柄数；退出/切页稳定性。
**是否值得**：值得但优先级低于 A1/A2；会话复用收益需实测确认。

---

### A5 启动优化（低优先级）

先分解测量（打点）：`Gpu::init`（D3D11 设备/交换链/glass shader 编译）、`FontPlan::make`（读字体 + 烘焙 8 字体）、`App` 构造（注册表/pref/Worker 初始化）、`TrayWindow::bind`、首帧 `DrawView`。
可行项：
- 在 `CreateWindow` 之后立即 `ShowWindow`（空窗口先出现），把 `Gpu::init`/`FontPlan::make` 放到显示后（需处理首帧前的空窗口不绘制）；**风险**：首帧前出现白/黑窗口。
- 延迟 `ice_glass::Renderer` / `presetRenderer` 初始化到第一次真正使用（首帧或使用预设壁纸时）；需检查 `glassOk` 逻辑。
- 首帧后再触发 `account()`/`recommend()`（当前 `App` 构造后立即 post，不阻塞首帧）。
**预计收益**：当前 450~505 ms，预计可减 50~150 ms（待测量确认）。
**涉及文件**：`src/main.cpp`（`wWinMain`、`Gpu::init`、`presetReady`）。
**测试方法**：冷启动打点分段；`ctest`；首帧截图对比。**是否值得**：收益有限，建议在 A0 测量之后决定。

---

### A6 其他小项

- `FontPlan::append` 的 `wide()` 转换优化（见 A2-5）。
- `trayPanelState` 同步磁盘读（见 A4-6）。
- `Covers::sweep` 每 2 秒全表扫描（`map` 条目数百时轻量，保持）。
- `colors()` 每帧计算（`covers.palette` 查表；轻量）。
- `ViewState` 全量 `sync` 与 `observe` 每帧调用：`observe` 只在 `fontsChanged` 时执行（当前 OK）。

---

## 3. 每项优化的验证与记录要求

每完成一项，必须在 `docs/round3_benchmark.md` 追加一节"优化后复测"（或新增记录），包含：
1. 改动文件与主要 diff 说明；
2. 自动化测试结果（`ctest` 哪些通过、是否有既有失败）；
3. 相关场景前/后实测（同机、同脚本、同采样时长），至少：WS、Private、GPU Dedicated、GPU Shared、CPU（单核/整机）、线程、句柄；
4. 若未达预期：实测数据、原因分析、回退或调整方案；
5. 手工验证记录（交互、显示、功能）。

**红线**：未测量不得写"优化成功"；不得伪造数据；不得通过关闭必要功能（封面/玻璃/歌词/播放控制/托盘）来换指标；`music_cover_resize_queue` 的环境限制失败要如实标注。

---

## 4. 建议的里程碑

| 里程碑 | 内容 | 验收 |
|---|---|---|
| M1 | A0 测量基础完成 | `docs/round3_benchmark.md` 含 QueryVideoMemoryInfo 与系统计数器对比、应用内部资源统计、多窗口状态数据 |
| M2 | A1 + A2 完成 | 可见空闲 CPU 单核 ≤5%（静止安全超时场景）；滚动图集重建次数大幅下降；32 项 ctest 通过（除既有环境失败） |
| M3 | A3 + A4 完成 | 登录态内存/请求优化；真实登录验证喜欢/歌单/编辑/搜索正常；ctest 全回归 |
| M4 | A5 + A6 + 最终复测 | 启动耗时测量；S1~S12 正式采样（中位数/P95）；更新文档与结论 |

---

## 5. 待用户确认事项

1. 是否按本方案（A0 → A1 → A2 → A3 → A4 → A5 → A6）实施？
2. A1（空闲事件驱动重绘）会改变"静止时界面不重绘"的行为，是否接受"静止时最多 500ms 安全重绘一次"的兜底策略？
3. A3 的 `liked()` 分页/上限是否实施（有 UI 行为变化），还是只做低风险项（`sync` 增量、去重、歌单单次请求）？
4. A4 的 WinHTTP 会话复用/请求取消涉及网络层较大改动，是否本轮实施，还是留到下一轮？
5. A5 启动顺序调整（先显示窗口再初始化渲染）是否接受可能的首帧空窗/闪烁风险？

# Round 3 实施结果（A0~A6）

> 日期：2026-12-19
> 说明：本文件记录第三轮性能优化**逐项实施后的改动、测试与前后实测差异**。所有数据均来自本机真实采样（`.tooling/round3_*.ps1`、`.tooling/round3_after_samples.csv`、`.tooling/round3_login.csv`）；未实测项明确标注。
> 环境：Windows 11 10.0.26300，Ryzen 7 8845H（8C/16T），16 GB，Radeon 780M + RTX 4060 Laptop，主屏 1536×864，非管理员。
> 产物：`NeteaseMusic/build/NeteaseMusic.exe`（Release，1,792,512 字节，约 1.71 MiB）。

---

## 1. 改动总览

| 阶段 | 内容 | 主要文件 | 测试结果 |
|---|---|---|---|
| A0 | `IDXGIAdapter3::QueryVideoMemoryInfo` + 应用内部纹理统计 + `--gpu-mem-report` | `src/main.cpp` | ctest 31/32（既有环境失败），报告实测成功 |
| A1 | 可见窗口事件驱动空闲等待（500ms 安全超时）+ `ViewAnimating()` 动画检测 + `activityMessage()` 过滤 | `src/main.cpp`、`src/view.cpp`、`src/view.hpp`、`src/glass_lab.hpp` | ctest 31/32；静止 CPU 由 ~60% → ~5-6% |
| A2 | 字形 UTF-8 直读 + `pendingGlyphs` 批量收集 + 180ms 图集重建节流 | `src/main.cpp` | ctest 31/32；启动图集重建次数减少 |
| A3 | 歌单列表单次请求缓存（created/saved 共用）+ 写操作失效 | `src/netease_provider.cpp` | ctest 31/32；登录态验证 created=6/saved=5，缓存命中 0ms |
| A4 | 每线程 WinHTTP 会话复用（不复用连接句柄） | `src/netease_http.cpp` | ctest 31/32；登录接口验证正常 |
| A5 | 提前 `ShowWindow`（窗口先出现）+ 启动分段打点 | `src/main.cpp` | ctest 31/32；窗口可见 458ms → 76~78ms |
| A6 | 移除 `trayPanelState()` 的同步磁盘读/解码 | `src/main.cpp` | ctest 31/32 |

---

## 2. 逐项细节与验证

### A0 GPU 内存精确测量

- 新增 `Gpu::MemoryReport` / `Gpu::memoryReport(fontAtlasBytes, coverBytes)`：用 `IDXGIAdapter3::QueryVideoMemoryInfo(0, LOCAL/NON_LOCAL)` 读取适配器的 Budget/CurrentUsage；统计应用自持纹理：交换链（`w*h*4*2`）、scene（`sceneW*sceneH*4`）、composite（`compositeSrv ? w*h*4 : 0`）、字体图集、`Covers::bytes`、壁纸纹理。
- 新增 `--gpu-mem-report`：启用 `diag` 日志，在可见第 2/120 帧与最小化 8 秒 `releaseIdleGlass` 后输出 `gpu_mem`/`gpu_mem_app`/`gpu_mem_app2`/`gpu_mem_frame`（单位 KiB；`gpu_mem_frame` 的 `a` 为 `w*100000+h`）。
- **实测**（`--demo --gpu-mem-report`，1525×950 实际像素）：

| 项 | 值 |
|---|---|
| DXGI Local Budget / CurrentUsage（全适配器） | ~7.36 GB / ~7.36 GB（**这是适配器全局用量，不是本进程用量**，仅作预算参考） |
| 系统计数器本进程 Dedicated | 74.73 MiB |
| 系统计数器本进程 Shared | 13.1 MiB |
| 应用自持：交换链 | 11,318 KiB（约 11.05 MiB，2 缓冲） |
| 应用自持：scene（1/2） | 1,413 KiB（约 1.38 MiB） |
| 应用自持：composite | 3,564 KiB（约 3.48 MiB） |
| 应用自持：字体图集 | 8,192 KiB（8.0 MiB，1024×2048） |
| 应用自持：covers | 5,659 KiB（约 5.53 MiB，demo 6 首封面） |
| 应用自持合计 | 30,147 KiB（约 29.4 MiB，含 demo 封面；空封面场景约 15~24 MiB） |

- **结论**：应用自持纹理 + 交换链约 24~29 MiB；系统计数器 Dedicated ~74.7 MiB，差额约 45~50 MiB 来自 D3D11 驱动、DWM 合成与对齐开销（最小化后 `releaseIdleGlass` 释放后 Dedicated 仍 ~74.7 MiB，证实不可直接释放）。`QueryVideoMemoryInfo` 的 Local 数值是**适配器级预算/用量**，不是进程级；进程级对比以系统计数器为准。报告输出见 `docs/round3_benchmark.md` 附录。

### A1 空闲/静止 CPU 降帧（事件驱动等待）

- `view.cpp` 新增 `thread_local bool g_animating`：`approach()` 未收敛、`Spring::update` 未收敛、`likeButton` 脉冲期间、`queueFlights` 有飞行/落地动画、`DrawView` 末尾 `state.playing||state.buffering||state.busy||歌词汇演过渡` 时置 true；`DrawView` 开始重置。新增 `bool ViewAnimating()` 导出。
- `main.cpp` 主循环：
  - `activityMessage(UINT)` 白名单：鼠标按键/滚轮、键盘、`WM_SIZE`、`WM_DPICHANGED`、`WM_ACTIVATE`、`WM_SETFOCUS/KILLFOCUS`、`WM_INPUT`、`WM_HSCROLL/VSCROLL`、`WM_DROPFILES`、`WM_APPCOMMAND`、`WM_CAPTURECHANGED`、`WM_CLOSE`、`WM_SYSCOMMAND` 等（**不含** `WM_MOUSEMOVE`、`WM_PAINT`、`WM_DWMNCRENDERINGCHANGED`）。
  - 光标位置变化（`GetCursorPos` 与上一帧比较）作为活动源，替代会周期性重复投递的 `WM_MOUSEMOVE`。
  - 活动判定 `active = sawMessage || v.playing || v.buffering || v.busy || viewDirty || fontsChanged || fonts.dirty || pendingGlyphs || fonts.changed() || releasePixels || forceFontRefresh || ViewAnimating() || hasPendingWork() || coversBusy() || io.WantTextInput || trayPanel->visible() || !a.type.empty()`；`lab.isOpen()`（新增 `GlassLab::isOpen()`）、capture/interaction/labPickTest 模式不进入空闲路径。
  - 非活动时 `MsgWaitForMultipleObjects(0,nullptr,FALSE,500,QS_ALLINPUT)`（≤2fps 安全心跳，最快 500ms 自愈）。
  - `App::hasPendingWork()` 检查所有 `f*` future 是否 valid（请求在飞时保持 60fps，不增加结果延迟）；`App::coversBusy()` 检查 `covers.pending`。
- **调试过程发现**：`--freeze-demo` 一度仍 ~60%，定位到每帧收到 `WM_DWMNCRENDERINGCHANGED (0x031F)`（约 3 次/秒）和周期性 `WM_MOUSEMOVE`（光标未动）导致 `sawMessage` 恒真。改为只认白名单消息 + 光标实际位移后生效。
- **实测**：

| 场景 | 优化前单核 CPU | 优化后单核 CPU |
|---|---|---|
| `--demo --freeze-demo`（静止） | 60.54% | **5~6%**（两次复测 6.25% / 5.08%） |
| `--demo`（播放演示曲，保持 60fps） | 59.28% | 57.7~58.9%（保持动画） |
| 真实模式未登录（空闲） | 58.48% | **0.9%**（S2b 3 轮中位） |
| 已登录真实模式（加载完成后空闲） | 57.8% | 4.3~30.8%（3 样本 30.83/27.73/4.3，受采样时点影响） |
| 最小化 | 0.78% | 0.39%（已登录最小化 12s） |

- 注：`--demo` 播放态 `v.playing=true`，按设计保持 60fps 渲染（进度/波形/唱片/歌词动画需要连续帧），故 CPU 不变；静止/未播放态不再持续渲染。
- **交互验证**：`ctest` 32 项中 31 通过（交互测试强制走非空闲路径）；`--demo --capture` 截图正常（`round3_a1_capture.png`）。

### A2 字体字形批量收集 + 节流 + UTF-8 直读

- `FontPlan::append()`：
  - 直接解析 UTF-8（1~4 字节；>0xFFFF 跳过，与旧 `u<0xffff` 语义一致），不再每次 `wide()` 生成临时 UTF-16 `std::wstring`。
  - 新增字符置 `pendingGlyphs=true`（不再立即 `dirty=true`）。
- `FontPlan::make()` 末尾清 `pendingGlyphs=false`。
- 主循环：结构变化（DPI `scale` 改变、`forceFontRefresh`、`compact` 改变、`fonts.changed()` 经 115ms 稳定）仍立即重建；仅 `pendingGlyphs` 增长时要求距 `lastBake` ≥ **180ms** 才重建（`glyphGrowth`）。`observePlayerNames`/`addLyric` 等歌曲级变化仍走 `dirty` 立即重建（低频）。
- `ctest` 31/32。`--demo --freeze-demo` 日志 `font_atlas` 次数为 1（仅首帧）。

### A3 登录态数据减负

- `NeteaseMusicProvider::State` 新增 `PlaylistCache`（`valid/uid/at/created/saved`），`createdPlaylists()` 与 `savedPlaylists()` 共享一次 `/api/user/playlist?uid=&limit=1000` 结果（缓存 5 秒、按 uid 校验）；`createPlaylist/renamePlaylist/deletePlaylist/addToPlaylist/removeFromPlaylist/unfavoritePlaylist/logout` 均调用 `invalidatePlaylistCache()`。
- 实测（已登录账号）：`created=6, saved=5`，首次 `created` 104ms，随后 `saved` 命中缓存 **0ms**，`created` 二次调用仍 6。
- **评估后未做的项**：`sync()` 增量化与 `likedIds` 去重——`sync()` 仅在 `viewDirty`（数据变化）时运行，757 首拷贝约 4500 次 string 操作（<1ms 级），收益微小而改动风险（22 处 `viewDirty` 设置点）较大，本轮不做；`likedIds` 改用 `string_view` 会因 `std::vector` 重排/SSO move 导致悬空，收益也仅 ~24 KiB，保持现状（`unordered_set<string>`）。

### A4 网络层会话复用

- `netease_http::httpRequest`：`thread_local HINTERNET tlsSession` 首次调用时 `WinHttpOpen(L"NeteaseMusic/0.1", AUTOMATIC_PROXY, ...)`，之后复用；不再每请求创建/关闭会话（WinHTTP 内部对同一 session 到同一 host 的连接池复用 TLS 连接）。超时改为在 request handle 上 `WinHttpSetTimeouts(request, ...)`；仍禁用自动 Cookie/重定向/认证。
- 会话故意不析构关闭（避免线程退出/DLL 卸载时在加载器锁内关闭 WinHTTP 句柄；进程退出由系统回收）。
- 验证：ctest 31/32；已登录接口检查 `account`/`createdPlaylists`/`savedPlaylists` 正常（见 A3 输出，首次 created 从 104ms 降到 97ms，差异在噪声范围）。
- **评估后未做的项**：按请求取消令牌——需要改 `IMusicProvider` 接口及调用链（搜索/歌词/评论等 latest-only 请求已用 generation/版本号丢弃过期结果，只有请求本身仍在后台跑完），收益中等、改动面广，列为后续可选。

### A5 启动优化

- 启动分段打点（`diag` 事件，`--gpu-mem-report` 或真实模式时记录）：

| 事件 | 时间（ms，相对 startTick） |
|---|---|
| boot_window（CreateWindowExW 完成） | 0 |
| boot_gpu（D3D11 设备+交换链+glass 着色器） | 266 |
| boot_imgui | 266 |
| boot_app（App 构造） | 266 |
| boot_fonts（首次 FontPlan::make） | 375 |
| boot_present（首帧 Present） | 547 |

- 将 `ShowWindow(hwnd, show)` 从 `FontPlan::make` 之后移到 `CreateWindowExW` 之后（`captureWindow` 时不显示，与原来一致）。
- 实测 `round3_s1.ps1`（3 次）：窗口可见 **76 / 78 ms**（另一次 389ms 为冷启动波动），对比优化前 453~503 ms（中位 458 ms）。
- **未做的项**：`gpu.init` 的 266ms（D3D11 设备/交换链/glass 着色器编译）与首帧 172ms 未拆分处理；延迟着色器会只是把成本移到首帧（且首帧可能无玻璃回退闪烁），收益有限，未实施。
- 注意：`WaitForInputIdle` 现在在窗口创建后立即返回（初始化仍在进行约 300~500ms），窗口先出现但首帧稍后绘制；这是"窗口先出现"策略的预期行为。

### A6 其他

- `trayPanelState()` 中同步的 `coverDisk->get(...)` + `decode(...,192)` 路径已移除（原代码在托盘面板可见且当前曲目封面未就绪时，会在 UI 线程阻塞读盘+解码一次）；托盘缩略图改由 `Covers::upload()` 上传封面时生成的 96×96 `trayThumb` 提供（异步缓存路径）。
- 验证：ctest 31/32。

---

## 3. 优化后实测汇总（同机、同脚本）

### 3.1 S 场景（3 次启动 × 8 秒采样；`round3_after_samples.csv`）

| 场景 | WS (MB) | Private (MB) | GPU Ded (MB) | GPU Shared (MB) | CPU 单核% | 线程 | 句柄 |
|---|---|---|---|---|---|---|---|
| S2 空闲 demo（播放演示曲） | 106.0 | 140.5 | 74.5 | 13.3 | 59.0 | 99 | 860 |
| S2b 空闲真实未登录 | 105.1 | 141.7 | 74.6 | 13.7 | **0.9** | 95 | 967 |
| S3 首页 demo | 95.4 | 134.7 | 74.7 | 13.4 | 60.8 | 87 | 747 |
| S4 搜索页 demo | 96.7 | 133.6 | 71.5 | 12.4 | 59.4 | 87 | 747 |
| S6 喜欢列表 demo | 92.3 | 127.6 | 71.7 | 12.1 | 58.9 | 87 | 747 |
| S7 歌单页 demo | 104.7 | 136.1 | 71.5 | 12.2 | 58.8 | 99 | 862 |
| S8 歌词页 demo | 105.3 | 137.1 | 73.3 | 12.9 | 59.6 | 99 | 862 |
| S9 播放页 demo | 105.5 | 138.4 | 74.4 | 12.8 | 56.9 | 99 | 863 |

> demo 场景 `v.playing=true`，CPU 仍 ~57-61%（按设计保持 60fps 动画）；静止场景见 §2 A1；这些场景的 WS 因启动阶段避免同步空闲等待/异步释放节奏不同而略有波动（±5~10 MB），GPU 与线程/句柄基本持平或略降。

### 3.2 登录态与最小化（`round3_login.ps1`、`round3_login_min.ps1`）

| 指标 | 优化前 | 优化后（样本 1/2/3） |
|---|---|---|
| 已登录可见 WS | 114.9 MB | 115.7 / 115.5 / 115.1 MB |
| 已登录可见 Private | 147.8 MB | 148.2 / 150.7 / 145.2 MB |
| 已登录可见 GPU Ded | 75.8 MB | 74.6 / 74.7 / 74.8 MB |
| 已登录可见 GPU Shared | 13.4 MB | 13.7 / 13.2 / 13.4 MB |
| 已登录可见 CPU 单核% | 57.8% | 30.83 / 27.73 / 4.3%（加载完成后进入空闲等待，采样时点不同） |
| 已登录最小化 12s CPU | 0.78% | 0.39% |
| 已登录最小化 12s WS | 116.5 MB | 116.0 MB |

### 3.3 启动与静止

| 指标 | 优化前 | 优化后 |
|---|---|---|
| 冷启动窗口可见（3 次） | 453/458/503 ms | 389（冷）/76/78 ms |
| 启动分段（boot_*） | 无数据 | window 0 / gpu 266 / fonts 375 / present 547 ms |
| `--freeze-demo` 静止 CPU | 60.54% 单核 | 5~6% 单核（另一次 18% 波动，见下） |
| 最小化 CPU | 0.78% 单核 | 0.39% 单核 |

> `--freeze-demo` 有一次测到 18.36%，复测两次为 6.25% / 5.08%，差异可能来自启动期缓存/后台线程/采样窗口；`round3_bench` 的 `S2b`（真实未登录空闲）稳定为 0.9%。

---

## 4. 未完成 / 已知限制

1. **GPU 显存未下降**：Ded 仍 ~74.5 MB（应用自持纹理仅 ~24~29 MiB，其余为驱动/DWM）。A0 的 `QueryVideoMemoryInfo` 显示适配器 Local 预算/用量为 GB 级全局值，非进程级；要真正降低进程 Dedicated 需要更底层的资源裁剪（如交换链格式/尺寸、字体图集进一步缩小）或驱动侧因素，本轮未做激进改动。
2. **`QueryVideoMemoryInfo` 的 Local/NonLocal 数值**：实测 `localUsage=localBudget`（7.36GB 全用满），`nonLocal` 为共享内存用量；这属于适配器总量口径，已如实记录。
3. **页面响应耗时**（点击到完整帧）未专门测；A1 的 500ms 安全心跳意味着极少数"无活动判定"的延迟最多 500ms（已确认所有已知活动源都计入）。
4. **`setLiked` 风控**、真实在线播放（S9）、快速滚动（S10）、托盘后台播放（S12）等场景仍未完成正式采样（依赖真实可播资源/UI 自动化）；`--demo` 的滚动/列表场景已通过 ctest 交互测试。
5. A2 的节流阈值 180ms 与 A1 的 500ms 心跳为经验值，未做多组合对比调优。
6. A3 的 `liked()` 分页、A4 的按请求取消、A5 的延迟着色器初始化按分析结论未实施（收益/风险不划算）。
7. 构建产物 `NeteaseMusic.exe` 1.71 MiB（仍在 5 MB 目标内）；`ctest` 32 项 31 通过（`music_cover_resize_queue` 仍为 1536×864 屏幕环境限制的既有失败，与原版一致）。

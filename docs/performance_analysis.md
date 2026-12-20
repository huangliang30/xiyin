# CaesarMusic 性能分析（阶段一：源码审计）

> 审计对象：`CaesarMusic/` @ `1b776f8ee349a5c16af31eddac02575b0c808b9f`；依赖 `CaesarUI/` @ `5e62d6dded8ead3f815f9617e6029244b483c1fd`
> 审计方式：只读源码分析 + 本机环境核查
> 重要声明：**本阶段未测得任何运行期性能数据**。本机缺少 MSVC/Windows SDK/CMake/Ninja，未能编译原版 Release，也未运行 `CaesarMusic.exe`。下文中"预算""估算"均为源码常量与逻辑推导，不是实测结果；所有"目标"来自项目任务书，未伪造达标结论。

## 1. 结论摘要

1. 源码中已有一组 **明确且可复用的资源治理实现**：
   - 内存封面缓存 `Covers`：20 MiB 软预算 / 40 MiB 硬预算 / 隐藏后 8 MiB 空闲预算，LRU 逐出 + 70 秒不可见释放 SRV + 3 路下载并发 + 55ms 可见性防抖 + 16ms 准入间隔。
   - 磁盘封面缓存 `CoverDiskCache`：默认 128 MiB / 1024 条，压缩响应缓存、in-flight 去重、7 天新鲜/30 天最长、30 秒失败冷却。
   - 音频：`IMFMediaEngine` 独立工作线程 + 邮箱事件驱动；空闲时阻塞等待，无空转定时器；播放中 30ms（淡入淡出 8ms）唤醒。
   - 渲染：可见窗口 `Present(1,0)` 垂直同步；最小化/托盘后**停止 Present**，`MsgWaitForMultipleObjects` 100ms（桌面歌词/托盘面板 40ms）事件等待；8 秒后释放玻璃合成目标、壁纸纹理；玻璃离屏场景为窗口 **1/2 分辨率**；`FontPlan` 只把静态 UI + 当前可见内容/歌词用到的字形烘焙进小图集，并在上传后 `ClearTexData/ClearInputData` 释放 CPU 侧数据。
2. **与极低内存目标冲突的最大结构性问题**：`App` 按功能域声明了 **24 个常驻 Worker 线程**（`main.cpp:578-635`，每个 `Worker` 构造即启动 `std::thread`），外加 3 个图片 Worker、音频线程、桌面歌词线程；每个线程的栈保留地址空间、TEB、句柄与线程池队列会推高 Working Set/提交内存与启动成本。需在迁移阶段合并为少量通用线程池，同时保留各域"latest-only/串行写"语义。
3. **WinRT JSON（`Windows.Data.Json`）是第二高风险点**：每个响应构造 `JsonObject` 树，触发 WinRT 组件加载与大量小分配；对"空闲 <30 MB / 播放 <60 MB"目标有直接压力。需在迁移阶段基准对比（WinRT JSON vs 轻量解析器）。
4. **WinHTTP 每请求新建会话**：`provider.cpp request()` 每次 `WinHttpOpen/Connect/OpenRequest/.../Close`，无连接复用；对延迟与句柄/内存都有成本。图片通道已使用共享会话（`coverHttp`），可参考推广。
5. **GPU 显存预算无法静态断言**：`Covers` 字节预算不等于 GPU Dedicated Memory；D3D11 驱动会为 `IMMUTABLE` 纹理、交换链、场景 RT、字体图集、玻璃中间目标分配额外显存。需用 `IDXGIAdapter3::QueryVideoMemoryInfo` / Performance Counters 实测。
6. **目标与现实的初步判断（待实测）**：当前源码在"空闲"与"播放"状态下有较多常驻数据（24 个 App Worker + 3 个图片 Worker + 音频线程 + 字体图集 + 玻璃/ImGui 纹理 + 封面 LRU 最多 40 MiB 的 CPU 侧纹理字节 + 磁盘缓存不常驻内存），**空闲 RAM <30 MB 与空闲 GPU <20 MiB 属于需要持续优化的挑战目标，不能凭源码常量宣称可达**。Release EXE <5 MB 从源码规模（约 1.6 万行 + 静态链接 ImGui）看有希望，但未实测。

## 2. 已确认的性能优化实现（可继承）

### 2.1 内存与生命周期

| 实现 | 源码位置 | 机制与资源效果 |
|---|---|---|
| RAII 句柄封装 | `provider.cpp:298-303` `Handle`；`main.cpp:139-146` `Http`；`cover_disk_cache.hpp:158-162` `File` | 析构自动 `WinHttpCloseHandle/CloseHandle`，异常路径不泄漏 |
| 会话共享与账号切换 | `provider.cpp:2061-2153` `Provider::State` | 拷贝 `Provider` 共享 `shared_ptr<State>`；`accountGen/revision/sessionVersion` 防止旧账号数据回写；`~Provider` 前 `cancelPending()` |
| 启动横幅 | `main.cpp:2403` `io.IniFilename=nullptr` | 禁用 ImGui .ini 持久化 I/O |
| 启动时字体像素释放 | `main.cpp:2587` | 字体图集上传后 `ClearTexData()` + `ClearInputData()`，避免 CPU 侧字形像素长期驻留 |
| 壁纸/封面解码上限 | `main.cpp:119-138` `decode()` | `maxInput=4000`、像素上限 `32,000,000`、输入字节上限（默认 4 MiB）、缩放目标 `maxSide` |
| 动态封面解码尺寸 | `main.cpp:371` | 列表 192px、大图 480px、播放页 800px（仅对 QQ 规范封面改写；其它来源不放大） |
| 图片缓存字节计入 | `main.cpp:330-341` | 每次上传按 `w*h*4` 计入 `Covers::bytes`，`trim()` 逐出最久未用非 live 条目；新条目超过 `hardBytes` 直接拒绝 |
| 不可变纹理 | `main.cpp:337` | 封面纹理 `D3D11_USAGE_IMMUTABLE`、无 mip、无 MSAA |
| 磁盘缓存仅存压缩字节 | `cover_disk_cache.hpp:22-24` | 不落盘 RGBA；thumb/large/playback 共享一份原图；`maxResponse=4 MiB` |
| 缓存资产释放 | `main.cpp:1916-1918` | 隐藏 8 秒后释放 `compositeSource/compositeSrv/wallpaperSrv` |
| 临时缓冲零化 | `provider.cpp:508,538` | 会话 JSON 缓冲 `SecureZeroMemory`；DPAPI 输出释放前清零 |
| 字体数据缓存上限 | `system_fonts.cpp:23` `kLimit=64 MiB` | 单个系统字体文件读取上限 64 MiB；只读取 DirectWrite 本地字体引用 |

### 2.2 CPU 与调度

| 实现 | 源码位置 | 机制 |
|---|---|---|
| 音频邮箱事件驱动 | `audio.cpp:406-437` | 空闲 `wake.wait` 阻塞；播放/打开/缓冲 30ms、淡入淡出 8ms `wait_for`；无高频 UI 轮询 |
| 音频状态读取 | `audio.cpp:517-521` | `status()` 仅加锁拷贝 `AudioStatus`（POD + 小字符串） |
| UI 每帧轮询 future | `main.cpp:1134-1306` | `wait_for(0)` 非阻塞；只处理就绪结果；用 generation 丢弃过期播放/搜索结果 |
| 搜索/列表 latest-only | `main.cpp:106-110` `Worker::post(..., latest=true)` | 入队前清空旧任务，避免快速输入堆积 |
| 图像加载去抖 | `main.cpp:353-355` | 可见 55ms 后才准入；每 URL 只允许一个 pending；HD 加载时复用缩略图不重复请求 |
| 图像并发限制 | `main.cpp:279` | 3 个 Worker；准入间隔 16ms（约 ≤60 张/秒理论，实际受网络/解码约束） |
| 封面缓存清扫周期 | `main.cpp:306-320` | 每 2 秒 `sweep`（不是高频定时器）；70 秒不可见释放；2 分钟/260 条擦除 map |
| 托盘/最小化降频 | `main.cpp:2548-2555` | 停止渲染与 Present；`MsgWaitForMultipleObjects` 100ms（或 40ms 若桌面歌词/托盘面板可见）；8 秒后释放玻璃空闲资源 |
| 登录二维码轮询 | `main.cpp:1275` | 1.8 秒一次 `pollLogin()`，非 60Hz |
| 封面磁盘缓存扫描节流 | `cover_disk_cache.hpp:174-179` | `nextScan_` 控制目录扫描频率；文件系统操作只在缓存 Worker 线程 |
| 系统字体枚举 | `main.cpp:1021-1025` | 仅设置页需要时在 `fontCatalogWorker` 懒加载，不阻塞首屏 |
| 歌词不可见暂停动画 | `view.cpp:2447` | `continuous = !manual && !ReducedMotion() && idx>=0 && lyricLine>=0 && ...`；无可见活动歌词时不持续做逐字/高亮动画 |
| 减少动态效果 | `view.cpp` 多处 `caesarui::ReducedMotion()` | 用户/系统要求时跳过弹簧、圆盘旋转、波浪等 |
| 构建期字形收集 | `CMakeLists.txt:31-43` | 预扫描静态界面字符生成 `music_glyphs.inc`，运行时只追加动态内容字符 |

### 2.3 GPU 与渲染

| 实现 | 源码位置 | 机制 |
|---|---|---|
| 垂直同步 | `main.cpp:2722` `Present(1,0)` | 可见窗口上限 60Hz（显示器刷新率），不空转 Present |
| 隐藏时不渲染 | `main.cpp:2548-2555` | 最小化/托盘后跳过整个帧渲染；仅等待消息或 40/100ms |
| 1/2 分辨率玻璃场景 | `main.cpp:1676-1684` | `sceneW=Width/2, sceneH=Height/2`，减少背景模糊/折射采样像素量 |
| 玻璃背景按需重绘 | `main.cpp:1904-1907` | 无壁纸时仅在主题或强调色变化时 `DrawBackdrop()`；壁纸存在时只上传/准备一次 |
| 局部玻璃裁剪 | `ice_glass/dx11.hpp:387-396` | 每个 lens 设 scissor 矩形；不绘制整窗背景（`drawBackground=false`） |
| 局部合成回退边界 | `main.cpp:1796-1806` | 仅拷贝 lens 矩形 + guard 区域到 `compositeSource`，再绘制单 lens，避免全屏 copy |
| 单 command list 提交 | `ice_glass/dx11.hpp:333-399` | deferred context 录制后一次 `Submit`，恢复调用方状态 |
| 玻璃 lens 数量上限 | `main.cpp:1670` | 24 个 `GlassJob`/帧上限，`lenses` 最多 64 |
| 玻璃/环境着色器一次性编译 | `ice_glass/dx11.hpp:303-313`；`ambient_renderer.hpp:89-110` | `Initialize` 时 `D3DCompile(D3DCOMPILE_OPTIMIZATION_LEVEL3)`；失败时回退平面 UI |
| 环境背景单三角形 | `ambient_renderer.hpp:111-122` | 无顶点缓冲、全屏 3 顶点，常量缓冲一次 `UpdateSubresource` |
| 壁纸亮度低分辨率 | `main.cpp:1846-1870` | 48×27 采样一次，读回 staging 仅壁纸变化时执行 |
| 动态字形图集上限 | `main.cpp:2043,2065,2089` | 额外字符上限：通用 1800、歌名/歌手 448、歌词 640；超出后重置/跳过，避免图集无限膨胀 |
| 玻璃调试实验室按需 | `main.cpp:2516` | F8 打开；`Lab` 关闭时不工作 |

## 3. 资源占用推导（源码常量，非实测）

### 3.1 常驻内存结构

| 项 | 来源/常量 | 说明 |
|---|---|---|
| 封面 GPU 缓存（CPU 侧字节预算） | `Covers`：soft 20 MiB / hard 40 MiB / idle 8 MiB | 注意这是 `bytes` 变量对 RGBA 解码后纹理字节的记账；GPU Dedicated Memory 通常还要加上驱动/对齐开销，且与 CPU Working Set 不完全一致（上传后源 `std::vector` 由 `ready.pixels` 释放） |
| 壁纸纹理 | 场景 1/2 分辨率；自定义壁纸工作图最长边 1600px，缩略图 176×99 | 本地壁纸读取/解码使用 32 MiB 输入上限与 9200 尺寸上限；1/2 场景纹理字节约为 `(W/2)*(H/2)*4`（1220×760 → 约 0.9 MB） |
| 交换链 | 2 缓冲，`R8G8B8A8_UNORM`，窗口像素 | 1220×760×4×2 ≈ 7.4 MB（不含驱动开销） |
| `compositeSource` | 全分辨率窗口纹理，惰性创建 | 1220×760×4 ≈ 3.7 MB；隐藏 8 秒后释放；存在局部玻璃 job 时保留到帧末（当帧无 job 也释放） |
| 字体图集 | ImGui 动态图集（尺寸可变，`FontPlan::extra` 上限约束字符数） | 未在源码中固定像素上限，需实测（`diag::log("font_atlas", TexWidth, TexHeight, fonts.extra)` 已埋点） |
| 线程栈 | 每线程默认 1 MiB 保留（提交按需） | 约 22+ 线程；提交量取决于调用深度与栈使用 |
| WinRT JSON 解析临时对象 | 每次响应 | 峰值取决于响应体大小（搜索 2 MiB、歌单 16 MiB 上限、默认 8 MiB、登录 64 KiB） |
| 队列/歌单数据 | `Pref` 最多 500 首持久化；内存中队列不限（`--self-test` 用 15 首电台夹具） | 每首 `Track` 约 9 个 `std::string` + 3 个 double + int（含 SSO/堆分配差异）；大歌单（如 1000 首）会带来数千次字符串分配 |
| 播放器/音频 | MF Media Engine 内部缓冲 | 由 Media Foundation 管理，音频线程独立；不在 `Covers` 预算内 |

### 3.2 启动路径成本点

1. `Provider` 构造：仅设 `state_`，`loadSession()` 延迟到首次 `current()`；`App` 构造后立即 `accountWorker.post(account)` + `refresh()`（推荐请求）→ 至少 2 个并发网络/凭证调用。
2. `appearance.read()` + `pref.read()`：注册表读取 + 本地文件读取（≤512 KiB）。
3. `chooseWallpaperImage`（若 `appearance.wallpaperPath` 非空）：在 `wallpaperWorker` 解码最长边 1600px 的自定义壁纸（CPU + 内存峰值）。
4. 字体 `FontPlan` 初始 `make()`：创建 8 个字体（body/medium/title/hero/playerTrackFont/playerArtistFont/activeLyric/passiveLyric），每次 `io.Fonts->Clear()` 后重建图集；系统字体首次 `loadSystemFont` 会读取字体文件（≤64 MiB）。
5. `CoverDiskCache` 构造不扫描目录，首次 `usage()/get()` 才扫描；`App` 设置 `coverHttp` 共享 WinHTTP 会话。
6. `TrayWindow::bind()` 注册托盘图标；`TrayPanel` 懒创建。
7. `create` D3D11 设备/交换链 + `ice_glass::Renderer::Initialize`（编译多段 HLSL）+ `AmbientRenderer::initialize`（编译 2 个着色器，首次 `drawAmbient` 时）。

### 3.3 播放状态成本点

- 播放链：`playStream()` 网络请求（逐档降级可能 1~4 次 musicu RPC + 可选 Hi-Res 64 KiB 探测）→ `audio.open()` → MF 引擎加载（HTTP 流缓冲）→ 播放中音频线程 30ms 唤醒。
- 歌词链：`lyric()` 先本地 `/getLyric`（1 次 HTTP，默认监听 127.0.0.1:3200），失败/非逐行再走 QQ 歌词 HTTPS；每曲最多 2 次网络调用。**注意**：当前默认 `baseUrl=http://127.0.0.1:3200` 路径下，即使本地 Node 未运行，也会先尝试本地连接并记录 `lyric_api_unavailable` 后 60 秒内跳过本地重试（`provider.cpp:2452-2470`）——这会造成首次切歌的失败等待，是迁移时应去掉的默认本地依赖。
- 播放页 800×800 封面：额外 1 张 2.56 MB RGBA 纹理（`800*800*4`）及其磁盘/网络下载。
- UI 动画：播放中圆盘旋转、波形进度条、环境背景、局部/整窗玻璃均在 Present 循环中；隐藏后全部停止（除非桌面歌词/托盘面板可见）。
- 桌面歌词（可选）：独立分层窗口，每次更新 `UpdateLayeredWindow`，在隐藏状态下会将等待周期从 100ms 降至 40ms。

## 4. 性能风险清单（按优先级）

| 优先级 | 风险 | 证据 | 影响 | 建议（迁移阶段执行，需授权后改代码） |
|---|---|---|---|---|
| P0 | 24 个常驻 App Worker 线程 | `main.cpp:578-635` | Working Set、句柄、线程创建耗时、调度开销 | 合并为少量（2~4）通用线程池；对"串行写"（歌单编辑、点赞）保留单飞行队列；保留 latest-only 语义 |
| P0 | WinRT `Windows.Data.Json` 依赖 | `provider.cpp:11-12, 227-266` | 启动加载 WinRT、解析分配多、峰值内存高 | 以合成大响应做基准，比较轻量 JSON 解析器；若改用，保持 `ProviderFixtureTests` 覆盖 |
| P1 | 每请求新建 WinHTTP 会话 | `provider.cpp:321-384` | 延迟、句柄、TLS 握手重复 | 改为共享会话 + 每请求 `WinHttpOpenRequest`；保留禁重定向/禁 Cookie 策略；注意取消与线程安全 |
| P1 | 默认依赖 127.0.0.1:3200 本地兼容路径 | `provider.cpp:43, 2154-2161, 2268, 2405, 2429, 2452` | 无本地服务时首次推荐/搜索/歌词多一次失败连接与 60s 跳过窗口 | 新 Provider 默认直连合法官方接口，不以本地 Node 存在为前提 |
| P1 | 大歌单/队列的全量 `Track` 字符串 | `main.cpp:999-1002` `sync()` 每次 viewDirty 全量重建 5 个 `ViewState` 列表 | 大歌单切页/翻页时分配抖动 | 仅在列表实际变化时重建；对 `ViewTrack` 使用引用/索引或增量更新；测量 `sync()` 耗时 |
| P1 | 全分辨率 `compositeSource` 常驻 | `main.cpp:1788-1795, 1914` | 约 3.7 MB（1220×760）GPU/CPU 资源 | 可改为按需 1/2 分辨率或仅保留当前帧；隐藏时一并释放 |
| P1 | `stage/source` 1/2 场景 RT 在隐藏 8 秒后未释放 | `main.cpp:1916-1918` | 约 0.9 MB；虽小但属于可回收 | 在 `releaseIdleGlass()` 一并 `stage.Reset()/source.Reset()`，恢复时重建（`resize()` 可复用） |
| P2 | 字体图集全量重建 | `main.cpp:2572, 2097-2146` | 字体变化/字号变化时 `Clear()` 后重新烘焙所有字号，短暂卡顿 | 可只重建变化字体；实测字体图集尺寸与烘焙耗时 |
| P2 | `Pref` 包含 `Track` 多字符串与 12 秒周期写盘 | `main.cpp:1304, 510-549` | 周期 I/O（12s）与字符串拷贝 | 仅脏时保存；减少字段；测量写盘时长 |
| P2 | 玻璃 `lenses` 最多 64、`GlassJob` 最多 24 | `main.cpp:1670-1672` | 每帧 lens 数多时像素开销线性增长（每个 lens 一个 scissor 绘制） | 实测帧时间与 lens 数；非可见区域/折叠侧栏时提前跳过（已有部分跳过） |
| P2 | 每帧轮询所有 future | `main.cpp:1134-1306` | ~30 个 `wait_for(0)`/帧，开销小但存在 | 可改为完成回调（发布到 UI 线程队列）降低每帧固定开销；实测后决定 |
| P2 | `ambient` 全屏 PS 与玻璃背景如同时使用 | `main.cpp` / `ambient_renderer.hpp` | 多一次全屏/区域 pass | 检查 `backdropMode` 与壁纸/玻璃是否叠加；必要时互斥 |
| P3 | 隐藏时桌面歌词 40ms 唤醒 | `main.cpp:2554` | 40ms 而非 100ms 的唤醒频率 | 保持（桌面歌词需要及时更新），但可改为事件驱动/定时器对齐歌词时间 |
| P3 | `audio.cpp` 淡入淡出 8ms 忙等 | `audio.cpp:199-202` | 仅暂停/退出 750ms 内 | 可接受；保持现状 |

## 5. 性能基线测试方案（待执行）

> 前置条件：需要具备 MSVC 2022 + Windows SDK 10 + CMake ≥3.22 + Ninja 的构建环境（本机或 CI）。若需在本机安装 VS Build Tools / CMake / Ninja，属于全局依赖安装，须另行授权。

### 5.1 构建基线

```powershell
# 在 developer 命令行（x64）中
git -C CaesarMusic rev-parse HEAD            # 记录 1b776f8...
git -C CaesarUI rev-parse HEAD               # 记录 5e62d6d...
cmake -S CaesarMusic -B CaesarMusic/build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCAESARUI_SOURCE_DIR=<abs path to CaesarUI>
cmake --build CaesarMusic/build
ctest --test-dir CaesarMusic/build --output-on-failure -R "^(music_tray_window|music_system_fonts|music_cover_disk_cache|music_audio_local|music_client_fixture)$"
```

记录：
- `CaesarMusic.exe` 文件大小（字节）与所在目录总大小。
- 编译器版本（`cl 2>&1` 首行）、CMake/Ninja 版本、Windows SDK 版本。
- 链接方式（是否静态链接 CRT：当前 `CMakeLists.txt` 未设置 `/MT`，默认 `/MD`，即依赖 VC++ 运行时 DLL；Release 体积对比需注明）。
- 如有条件，记录 PDB 是否随包（当前 `tools/CaesarMusic.nsi` 只打包 EXE + 5 个 CRT DLL，不打包 PDB）。

### 5.2 统一测试场景（同一设备、同一 Windows、同一背景进程）

| 编号 | 场景 | 操作 | 样本时长 |
|---|---|---|---|
| S1 | 冷启动到首帧 | 结束进程后启动（非 `--demo`，已登录、有缓存；另记录无缓存路径） | 启动至首帧显示（可用 ETW/Process Monitor 或 `diag` 时间戳） |
| S2 | 空闲（可见窗口、未播放） | 启动后静置，无鼠标移动 | 60 s |
| S3 | 正常播放（可见窗口、播放页） | 播放一首在线歌曲，停留播放页 | 120 s |
| S4 | 歌词页 | 播放页停留歌词区域 | 60 s |
| S5 | 列表滚动 | 首页/歌单列表持续滚动并加载封面 | 60 s |
| S6 | 最小化（任务栏） | 点击最小化按钮 | 60 s |
| S7 | 托盘隐藏 | 关闭到托盘（`closeToTray` 开） | 60 s，且 ≥8 s 后采样玻璃资源释放后的值 |
| S8 | 后台播放 + 托盘隐藏 | 播放中收起托盘 | 120 s |
| S9 | 页面切换耗时 | 首页 → 搜索 → 歌单 → 播放页 → 我的音乐 → 设置，每步记录点击到下一帧完整绘制 | 每步 ≥10 次取中位数 |
| S10 | 冷缓存/热缓存对比 | 清空封面磁盘缓存后重复 S5 | 60 s |
| S11 | 专辑取色/玻璃动画 | 播放页持续可见，跟随封面取色开 | 60 s |
| S12 | 桌面歌词（可选） | 桌面歌词开启前后对比 S3/S8 | 各 60 s |

### 5.3 指标采集方法（外部测量，只读）

| 指标 | 采集命令/来源 | 说明 |
|---|---|---|
| Working Set | `Get-Counter "\Process(CaesarMusic*)\Working Set - Private"` 或 `Get-Process CaesarMusic \| Select WorkingSet64,PrivateMemorySize64,HandleCount,Threads` | 区分进程 Working Set 与私有字节；采样间隔 1s，报告中位数/P95/峰值 |
| Private Bytes | `PrivateMemorySize64`（等同 Performance Counter `Working Set - Private` 近似私有提交）或 `\Process(...)\Private Bytes` | 不要与 Working Set 混用 |
| Commit Size | `Get-Counter "\Process(CaesarMusic*)\Private Bytes"` / `\Process(...)\Virtual Bytes` | 说明 Pagefile-backed 与系统缓存区别 |
| GPU Dedicated Memory | `Get-Counter "\GPU Process Memory(CaesarMusic*)\Dedicated Usage"`（任务管理器 GPU 引擎性能计数器，按进程名匹配） | 需 Windows 10 1709+；记录 Dedicated/Shared/Total |
| GPU Shared / 专用查询 | 辅助：`IDXGIAdapter3::QueryVideoMemoryInfo` 或 `dxdiag` | 不与进程 Working Set 混淆 |
| CPU 使用率 | `Get-Counter "\Process(CaesarMusic*)\% Processor Time"`（多核归一化后除以核数） | 采样 1s；报告均值/峰值 |
| GPU 使用率 | `Get-Counter "\GPU Engine(*)\Utilization Percentage"` 过滤 `pid_<PID>`（含 3D/VideoDecode 等引擎） | 汇总该进程所有引擎 |
| FPS | 用 PresentMon（外部工具）按 `CaesarMusic.exe` 采集 `Present` 间隔；或使用项目已有 `diag` 埋点 + 帧计数 | 需注明显示器刷新率与 vsync（当前 Present(1,0)） |
| 启动耗时 | Process Monitor / ETW 或 `tools/` 中新增计时脚本（从进程创建到首帧 Present，可用现有 `diag` 日志时间戳 + 外部 PowerShell 记录） | 冷启动与热启动分开；注明磁盘缓存状态 |
| 页面切换耗时 | 在 UI 自动化点击前后加 `diag` 时间戳或外部截图/事件时间差（中位数 10 次） | 需允许在迁移阶段加只读埋点 |
| 图片缓存占用 | 应用设置页读取 `CoverDiskCache::usage()`（字节/条目）+ `Covers::bytes`（可在诊断中输出）；外部看 `%LOCALAPPDATA%\CaesarMusic\cover-cache` 目录大小 | 区分磁盘字节与内存/GPU 占用 |
| 线程数/句柄 | `Get-Process CaesarMusic \| Select Threads,HandleCount` | 佐证线程池优化效果 |
| 字体图集尺寸 | `diag.log("font_atlas", TexWidth, TexHeight, extra)`（需用 `--log` 或默认日志文件查看） | `diag` 默认写 `%LOCALAPPDATA%\CaesarMusic\logs\caesarmusic-<pid>.log` |

### 5.4 对照与验收

- **设备与环境记录**：CPU/GPU/内存/OS 版本/驱动版本/显示器分辨率与缩放/电源模式（插电/性能模式）/背景程序清单；原版与新客户端必须同机同场景。
- **对比基线**：原版 `CaesarMusic.exe`（`1b776f8`） vs 新客户端（相同版本号策略、相同测试场景）。
- **任务书目标（作为验收参照，不得伪造）**：

| 指标 | 目标 |
|---|---|
| Release EXE | 尽量 ≤5 MB |
| 空闲 RAM | <30 MB |
| 正常播放 RAM | <60 MB |
| 空闲 GPU 显存 | <20 MiB |
| 托盘 GPU 显存 | <10 MiB |
| 图片下载并发 | ≤3 路 |
| 后台 CPU | 尽量接近 0% |

- 报告格式：每个场景给出 **中位数 / P95 / 峰值**，并注明测量工具、命令、采样时长、样本数；若某项未达标，给出实测值、瓶颈归因（源码证据 + 测量证据）和优化建议，不允许通过关闭必要功能或伪造数据来达标。
- 回归门槛（建议）：迁移每完成一个模块，至少重复 S2/S3/S6/S8/S9 五项；若 Working Set、Dedicated GPU、CPU 或切页耗时相较基线上涨超过约定阈值（建议 10%），先定位再合入。

## 6. 尚未验证事项与下一步

1. **未编译、未实测**：本机缺工具链，所有目标均未验证；下一步需授权安装/使用包含 VS 2022、Windows SDK、CMake、Ninja 的构建环境，或先由 CI 产出 Release 进行基线测量。
2. **未测项目**：Release EXE 体积、S1~S12 全部场景、字体图集实际尺寸、`Covers` 实际驻留字节与 GPU Dedicated Memory 对应关系、WinRT JSON 峰值分配、线程池合并后的收益、页面切换耗时。
3. **需验证的假设**：
   - 将 App Worker 合并为 2~4 个线程池可降低 Working Set/句柄/启动成本且不破坏 latest-only/串行写语义。
   - 轻量 JSON 解析器（或优化后的解析路径）能显著降低内存与 CPU 峰值。
   - WinHTTP 会话复用能降低首次响应延迟与句柄数。
   - `stage/source` 在隐藏时释放不会造成恢复卡顿（需测恢复首帧时间）。
4. **仍需用户确认的事项（进入开发前）**：是否允许在工作区外安装构建工具链（VS Build Tools、CMake、Ninja）；是否保留 `--demo` 与本地兼容端点；新客户端的产品名/图标/wordmark；旧 CaesarMusic 设置/缓存是否需要迁移。

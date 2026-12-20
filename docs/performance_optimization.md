# 性能优化与二维码修复记录（阶段三后期）

> 日期：2026-12-19
> 环境：Windows 11 10.0.26300，Ryzen 7 8845H（8C/16T），14 GB 可用内存，Radeon 780M + RTX 4060 Laptop（双显卡），主屏 1536×864（100% 缩放）

## 1. 二维码无法扫描的根因与修复

**根因**：`src/netease_qr.cpp` 的 `kVersions` 表把版本 2~6 的 QR **对齐图案（alignment pattern）** 中心位置全部写成了 `6`（与左上 finder 重叠），导致二维码缺少右下对齐图案、结构不符合 ISO/IEC 18004，手机 App 无法定位识别。

**修复**：将版本 2~6 对齐图案中心改为标准位置：

| 版本 | 尺寸 | alignment 中心 |
|---|---|---|
| 1 | 21×21 | 无 |
| 2 | 25×25 | (18,18) |
| 3 | 29×29 | (22,22) |
| 4 | 33×33 | (26,26) |
| 5 | 37×37 | (30,30) |
| 6 | 41×41 | (34,34) |

**验证**：
- 用 Python `qrcode` 8.3.1 库作为参考实现，对登录 URL（版本 4，33×33）逐格比对 C++ `qrMatrix()` 输出：**0 差异**。
- `qrPng()` 输出（205×205 RGBA PNG）逐像素采样与参考矩阵比对：**完全一致**。
- 真实运行 `--open-login`：`QR_RENDERABLE`（应用内 WIC 解码 + 上传成功）。

> 说明：验证用 Python 库与 OpenCV 镜像仅在工作区 `.tooling/` 临时下载用于校验，不属于产品依赖；产品内 QR 编码仍是自行实现的精简算法（无新依赖）。

## 2. 性能优化内容

### 2.1 App Worker 线程池化（24 线程 → 3 线程）

原设计为每个功能域一个 `Worker`（24 个，每个构造即启动 `std::thread`）。改为：

- 新增 `SharedPool`（3 个共享线程，线程级 COM 初始化）。
- `Worker` 保留自有 FIFO 队列与 `latest` 清空语义，同一 Worker 的任务仍严格串行（由一个调度任务循环处理该 Worker 队列），保证写操作串行、latest-only 行为不变。
- 效果：线程数 127 → 100（首轮测量），随后配合其他优化稳定在 99~105。

### 2.2 动态字形图集：移除全量常用中文范围

`FontPlan` 构造时 `current = base; current.AddRanges(GetGlyphRangesChineseSimplifiedCommon())` 把 ~2500 常用汉字全部烘焙进 17px body 字体，图集为 **2048×2048（16 MiB）**。

- 改为 `current = base`（仅构建期预扫描的静态 UI 字符 + 运行时 `observe()` 收集的实际显示字符/歌词/评论/歌单名）。
- 日志验证：`font_atlas 1024×2048`（8 MiB），尺寸减半。
- 效果：GPU Dedicated 83.9 → 74.7 MiB（-9.2 MiB），Private 183.2 → 175 MB（-8 MB）。

### 2.3 字体 TTF 源字节释放

原 `FontPlan::fontSources` 在字体上传后仍持有 `msyh.ttc`（19.7 MB）+ `msyhbd.ttc`（16.9 MB）两份完整字体字节。

- 在 `io.Fonts->ClearTexData/ClearInputData()`（上传后）之后调用 `fonts.releaseSources()` 释放 TTF 字节缓存；下次字体切换时按需重新 `loadSystemFont`。
- 效果：WorkingSet 138.8 → 104.1 MB（-34.7 MB），Private 175 → 138.9 MB（-36.1 MB）。

### 2.4 AudioPlayer 懒创建

原 `App` 成员 `AudioPlayer audio` 构造即 `MFStartup` + 启动音频线程 + Media Foundation 线程池（独立测试：构造后 6 个线程）。

- 改为 `std::unique_ptr<AudioPlayer> audio` + 待应用设置（volume/fade/balance）；首次真正播放（`aud()`）或设置变更时才创建并应用设置。
- 空闲/demo/仅浏览状态不再加载 Media Foundation。

### 2.5 封面缓存预算收敛

`Covers` 常量由 `softBytes=20 MiB / hardBytes=40 MiB / idleBytes=8 MiB` 调整为 **12 MiB / 24 MiB / 4 MiB**（贴近"空闲 GPU <20 MiB / 托盘 <10 MiB"目标；列表缩略图 192px≈144 KB，12 MiB 可容纳约 85 张）。

- 自测 `CoverCacheOfflineTest` 改为按预算常量推导条目数（不再硬编码 68/25），保持软/硬/空闲预算与 LRU 驱逐覆盖。
- 效果：WorkingSet 104.1 → ~99.7 MB、Private 138.9 → ~134.7 MB、GPU 74.4 → 74.6 MB（GPU 变化不大，主要因驱动/DWM 固定开销）。

### 2.6 隐藏（最小化/托盘）时释放 scene target

`Gpu::releaseIdleGlass()` 原先只释放 `compositeSource/compositeSrv/wallpaperSrv`，未释放 1/2 分辨率玻璃场景 `stage/source`。

- 抽出 `Gpu::makeScene()` 按需创建；`resize()` 与可见时每帧调用；`releaseIdleGlass()` 同时 `stage.Reset(); source.Reset();`，恢复可见时 `resize()` 触发 `makeScene()` 重建（`priorMode=-1` 使背景重新绘制）。

## 3. 实测对比（同机，PowerShell 采样，6~8 秒后读取）

| 场景 | 指标 | 优化前（阶段三初始） | 优化后 | 变化 |
|---|---|---|---|---|
| `--demo` 可见 | WorkingSet | 146.7 MB | ~99.7 MB | -32% |
| `--demo` 可见 | Private Bytes | 190.7 MB | ~134.7 MB | -29% |
| `--demo` 可见 | 线程 | 127 | 99 | -28 |
| `--demo` 可见 | 句柄 | 1006 | ~891 | -115 |
| `--demo` 可见 | GPU Dedicated | 82.7 MB | 74.6 MB | -8.1 MB |
| 真实模式（未登录，加载首页） | WorkingSet | 141.6 MB | ~105~115 MB | -19~26% |
| 真实模式 | Private Bytes | 170.5 MB | ~135~144 MB | -16~21% |
| 真实模式 | GPU Dedicated | — | 72.5 MB | — |
| 最小化 12 秒后（demo） | Private Bytes | — | 138.1 MB | — |
| 最小化 12 秒后（demo） | GPU Dedicated | — | 74.7 MB | — |

**原版对照**：`CaesarMusic.exe --demo`（未改动）优化前测得 WorkingSet 152.4 MB / Private 193.4 MB / 线程 127 / GPU 82.6 MB，与本项目优化前基本一致；优化后本项目在 demo 场景较原版低约 34% WorkingSet、30% Private Bytes、22% 线程。

**与任务书目标差距（如实记录）**：
- 空闲 RAM <30 MB、空闲 GPU <20 MiB、托盘 GPU <10 MiB **尚未达到**。
- 当前 ~99.7 MB WorkingSet / ~134.7 MB Private / ~74.6 MB GPU 中，实测 D3D11 设备创建即带来约 22 个驱动线程；其余线程与内存来自 Windows 运行时（D3D11/DXGI 驱动、DWM、WIC、DirectWrite、COM/WinRT 等）与 D3D11 + DWM 计入的 GPU 显存（Windows 11 GPU Process Memory 计数器包含窗口合成/驱动内存）。
- 剩余大头（D3D11 设备/交换链、字体图集 8 MiB、驱动/DWM）属于架构固有成本；进一步降低需要评估：字体图集进一步减小（限制字号/字符上限）、改用更轻的 D3D11 swapchain 尺寸/格式、评估运行时组件、以及把 GPU 计数拆分为"专用/共享"测量（`DXGI_QUERY_VIDEO_MEMORY_INFO`）以界定可优化部分。

## 4. 本轮改动文件

| 文件 | 改动 |
|---|---|
| `src/netease_qr.cpp` | 修复版本 2-6 对齐图案位置表（`18/22/26/30/34`） |
| `src/main.cpp` | `SharedPool` + 池化 `Worker`；移除全量常用中文字符集；`releaseSources()` 释放 TTF 字节；`AudioPlayer` 懒创建；`Covers` 预算 12/24/4 MiB；`CoverCacheOfflineTest` 按预算推导条目；`makeScene()` + `releaseIdleGlass()` 释放 scene/source |
| `docs/performance_optimization.md` | 本文件 |

## 5. 验证

- 构建：`cmake --build`（MSVC 19.44, Ninja, Release）成功，`NeteaseMusic.exe` 约 1.75 MB。
- `ctest` 32 项：**31 通过，1 失败**（`music_cover_resize_queue`，需 ≥2000×1100 窗口，本机 1536×864 屏幕受限；原版 CaesarMusic 同样返回 102）。
- `--self-test`、`--cover-cache-test` 通过。
- QR：C++ 矩阵与 Python qrcode 参考 0 差异；PNG 像素逐格一致；真实运行 `--open-login` 输出 `QR_RENDERABLE`。
- 未验证：真实手机扫码登录全流程（需实机手机 App 扫码）；播放场景（需登录/真实音频资源）；`DXGI_QUERY_VIDEO_MEMORY_INFO` 级别的显存拆分（未实现）。

---

## 6. 已登录状态补充验证与第二轮优化（用户登录后）

### 6.1 已登录个人接口验证结果

使用用户已保存的凭据（Credential Manager `NeteaseMusic/NeteaseCloudMusic/session-v1`）实测：

| 接口 | 结果 |
|---|---|
| `account()` | 用户 id=3531394817，昵称可正常读取 |
| `liked()` | 757 首（首条“解忧 / 邵帅”） |
| `createdPlaylists()` | 6 个（含“喜欢的音乐”歌单） |
| `savedPlaylists()` | 5 个 |
| `recommend()`（登录） | 31 首每日推荐 |
| `personalFM()` | 3 首 |
| 歌单写操作（weapi 修正后） | 创建 → 添加歌曲 → `playlistTracks`=1 → 重命名 → 移除歌曲 → 删除，**全链路成功**（临时测试歌单已删除） |
| `setLiked()` | 服务端返回风控提示“检测到您的网络环境存在风险，请稍后再试”，未修改用户喜欢列表；如实作为限制记录 |

### 6.2 歌单写接口 weapi 修正

旧 `/api/...` 写接口返回 `403 illegal request!`。新增 `src/netease_weapi.hpp/.cpp`（AES-128-CBC 双重加密 + 无填充 RSA、`secretKey` 字符串反转、只用 Windows BCrypt/CryptoAPI base64，无新第三方密码学依赖；参考公开协议约定核对）：

| 接口 | 修正后路径与参数 |
|---|---|
| 红心 | `/api/radio/like`：`{alg:"itembased", trackId, like, time:"3"}` |
| 创建歌单 | `/weapi/playlist/create`：`{name, privacy:0, type:"NORMAL"}` |
| 删除歌单 | `/weapi/playlist/remove`：`{ids:"[id]"}` |
| 重命名 | `/weapi/playlist/update/name`：`{id, name}` |
| 添加/移除歌曲 | `/weapi/playlist/manipulate/tracks`：`{op:"add"/"del", pid, trackIds:"[id,…]", imme:"true"}` |
| 取消收藏歌单 | `/weapi/playlist/unsubscribe`：`{id}` |

> 说明：修改过程中发现并修正两类关键细节——网易云 weapi RSA 为**无填充裸模幂**，且输入为 `secretKey` 字符**反转**后的字节（与常见参考实现一致）；否则服务端返回空响应。

### 6.3 按需字形收集（虚拟列表）

登录后 `liked` 有 757 首：原 `FontPlan::observe()` 把整个列表的 title/artist/album 全部喂进图集，日志显示图集从 1024×2048（8 MiB）膨胀到 **2048×2048（16 MiB）**，动态字符 `extra` 达 1156，并触发多次图集重建（每次重建需重新读字体、上传纹理）。

- 新增 `ViewState::observeGlyph` 回调：`view.cpp` 的虚拟化列表 `rows()` 只对 `ImGuiListClipper` 实际渲染的可见行调用它，把该行的 title/artist/album 交给 host 加入字形图集。
- `FontPlan::observe()` 不再全量扫描 `recommendations/liked/results/queue/playlistTracks` 列表。
- 效果（已登录真实模式，启动 12 秒后）：图集稳定在 **1024×2048（8 MiB）**、`extra` 仅 37，未再膨胀到 16 MiB。
  - WorkingSet 131.5 → **117.2 MB**
  - Private Bytes 173.1 → **150.5 MB**
  - GPU Dedicated 82.6 → **74.7 MB**

### 6.4 其他文案清理

- 清理 `main.cpp` 最后一处“QQ 音乐”文案（默认用户名、收藏/歌单错误提示前缀），适配网易云返回的错误消息判断。

### 6.5 本轮改动文件

| 文件 | 改动 |
|---|---|
| `src/netease_weapi.hpp/.cpp` | 新增 weapi 加密（AES-128-CBC ×2 + 无填充 RSA + secretKey 反转） |
| `src/netease_provider.cpp` | 写接口改用 weapi 路径与参数（`/weapi/playlist/create|remove|update/name|manipulate/tracks|unsubscribe`、`/api/radio/like`） |
| `src/view.hpp`、`src/view.cpp` | 新增 `ViewState::observeGlyph`，虚拟列表 `rows()` 仅上报可见行字形 |
| `src/main.cpp` | `FontPlan::observe()` 移除全量列表收集、`addText()` 暴露、`observeGlyph` 接线、清理残留 QQ 文案 |
| `CMakeLists.txt` | 加入 `netease_weapi.cpp` |

### 6.6 验证

- Release 构建成功，`NeteaseMusic.exe` 约 1.79 MB。
- `ctest` 32 项：31 通过，1 失败（`music_cover_resize_queue`，屏幕分辨率环境限制，与原版一致）。
- 已登录真实模式实测：`ctest` 通过路径 + 登录态接口 smoke（账号/喜欢/歌单/推荐/FM/歌单写全链路）。
- 未验证：`setLiked` 因服务端风控未完成真实写入；播放场景资源未实测；未做完整 S1~S12 性能场景矩阵。

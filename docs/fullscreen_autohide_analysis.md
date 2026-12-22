# 全屏沉浸模式与鼠标闲置自动隐藏：现状分析

- 文档版本：v1.0（只读调查报告）
- 日期：2026-12-22
- 适用范围：`戏音`（网易云音乐 Windows 客户端）全屏播放界面、鼠标输入、窗口消息、ImGui/D3D11 渲染循环、播放器 UI 与配置系统
- 调查方式：只读代码审查；未修改任何业务代码
- 关联计划文档：`docs/fullscreen_autohide_plan.md`

## 1. 结论摘要

1. 项目目前**没有**全屏鼠标自动隐藏、闲置检测或控制栏淡出机制，也没有 `ShowCursor`、`GetLastInputInfo`、`WM_SETCURSOR` 相关逻辑。
2. 全屏模式由 `main.cpp` 的 `PlayerFullscreen` 通过 WS_POPUP + 覆盖当前显示器矩形实现；进入/退出由 `player-fullscreen` 动作驱动；`v.fullscreen` 已同步到 ViewState。
3. 窗口消息入口是 `wnd()`，之后交给 `ImGui_ImplWin32_WndProcHandler`；输入消息循环目前用 `GetCursorPos` 差异 + `activityMessage()` 决定是否唤醒空闲渲染循环。
4. 全屏播放页由 `view.cpp::player()` 绘制（顶部收起/全屏控件、歌曲信息、歌词、封面），底部 `transport()` 无条件绘制在 `[H-bar, H]` 区域。
5. 现有 `fadeSince()`（顶点透明度淡出）、`approach()`/`ViewAnimating()`（全局动画标志）、`u.flight`（播放页展开动画）可作为自动隐藏动画的实现基础。
6. 主循环已有较完善的事件驱动空闲机制：`sawMessage`、`app.v.playing`、`ViewAnimating()` 等决定是否跳过 60fps；背景状态 2 秒后挂起 D3D11/ImGui 资源。
7. 设置持久化使用 `Appearance` 结构操作 `HKCU\Software\NeteaseMusic\Appearance` 注册表；设置 UI 位于 `settings_ui.inc`，通过 `emit` 动作更新。
8. 最关键的风险是 Windows 光标状态：本项目应优先使用窗口级 `WM_SETCURSOR` + `SetCursor(nullptr)`，避免 `ShowCursor` 计数器与全局影响；窗口失焦/退出全屏/销毁时必须恢复。

## 2. 当前全屏模式实现结构

### 2.1 状态对象

`main.cpp:2485-2519` 定义 `PlayerFullscreen`：

- `active`：是否处于播放器全屏。
- `style` / `placement` / `previous` / `visible`：保存原窗口样式、位置与可见性。
- `enter(HWND)`：
  - 取当前显示器 `monitorRect`；
  - 保存 `GWL_STYLE`、窗口放置与窗口矩形；
  - 去掉 `WS_OVERLAPPEDWINDOW|WS_MAXIMIZE|WS_MINIMIZE`，加上 `WS_POPUP`；
  - `fit()` 将窗口设为整个显示器矩形。
- `exit(HWND)`：
  - 恢复原窗口样式；
  - `SetWindowPlacement` 恢复位置/大小（不可见时只恢复尺寸）。

### 2.2 进入/退出调用链

- 视图发出动作：`view.cpp:2587-2588` 的全屏按钮 `emit("player-fullscreen")`；`view.cpp:3294-3295` 的 Esc 在播放页全屏时 `emit("player-exit-fullscreen")`，否则收起播放页。
- 宿主处理动作：`main.cpp:3491-3497`
  - `a.type == "player-fullscreen"` 且 `playerChrome` 时，`playerFullscreen` 在 `enter/exit` 之间切换；
  - `a.type == "player-exit-fullscreen"` 或 `!playerChrome` 时退出；
  - 将 `playerFullscreen.active` 同步到 `app.v.fullscreen`。
- `playerChrome` 由视图回调 `s.updatePlayerChrome(u.player || u.flight > 0.f)` 设置（`view.cpp:3360`），用于宿主决定使用播放器专用窗口 chrome。
- `playerFullscreen.active` 时：
  - `playerFrameHit()` 返回 `HTCLIENT`（`main.cpp:2520-2524`）；
  - `wnd()` 对 `WM_GETMINMAXINFO`、`WM_DPICHANGED`、`WM_DISPLAYCHANGE` 做全屏适配（`main.cpp:2552-2561`）；
  - `app.v.fullscreen` 同步后，视图在全屏时隐藏播放页标签（`view.cpp:2582-2584`）、改变全屏按钮文案/图形（`view.cpp:2587-2594`），并阻止桌面歌词（`main.cpp:1243` 中 `desktopLyrics && !v.fullscreen`）。
- 全屏测试 fixture：`--fullscreen-interaction-test` 使用 `fullscreenTest` 标志在帧 6/13/14/15/26/36/55/95 检查全屏/退出状态（`main.cpp:3443-3453`）。

### 2.3 与焦点/最小化/背景的关系

- 全屏只是窗口样式与尺寸变化；`IsIconic` / `IsWindowVisible` / `trayWindow.hidden()` 决定后台状态（`main.cpp:3266-3294`）。
- 主循环在后台模式下：
  - `app.setBackgroundMode(true)`；
  - 2 秒后挂起图形（`suspendGraphics()`，`main.cpp:3185-3197`、`3278`）；
  - 内存裁剪 + 降低进程优先级（`main.cpp:3279-3283`）。
- 没有针对全屏的焦点专用逻辑；窗口失焦仅通过 `WM_ACTIVATE`/`WM_SETFOCUS`/`WM_KILLFOCUS` 列入 `activityMessage()` 唤醒空闲循环（`main.cpp:2899-2914`）。
- 存在 `foregroundFullscreenCovers(hwnd)`（`main.cpp:2919-2936`）用于检测其他前台全屏窗口覆盖本窗口（背景/遮挡判断）。

## 3. 窗口消息与鼠标输入调用链

### 3.1 窗口过程

`main.cpp:2539-2569` 的 `wnd(HWND,UINT,WPARAM,LPARAM)` 顺序：

1. `trayWindow.message(...)`、`taskbarMedia.message(...)`；
2. `WM_HOTKEY` 媒体热键；
3. `WM_NCHITTEST` 自定义窗口 chrome 命中；
4. `playerFullscreen` 的 `WM_GETMINMAXINFO`/`WM_DPICHANGED`/`WM_DISPLAYCHANGE`；
5. `frameChrome.message(...)`；
6. `WM_DPICHANGED` 设置尺寸；`WM_DESTROY` 清理热键并 `PostQuitMessage`；
7. `WM_GETMINMAXINFO` 最小尺寸；
8. `ImGui_ImplWin32_WndProcHandler(h,m,w,l)`；
9. `DefWindowProcW`。

要点：

- 当前**没有** `WM_MOUSEMOVE`、鼠标按键、滚轮、`WM_SETCURSOR`、焦点切换的自定义处理；
- 鼠标输入由 ImGui 的 Win32 后端直接喂给 ImGui IO；
- 窗口类 `c.hCursor = LoadCursorW(nullptr, IDC_ARROW)`（`main.cpp:3044`）；
- `wnd()` 在所有自身逻辑之前调用 tray/taskbar，之后才到 ImGui，因此新增自动隐藏输入钩子可放在 `wnd()` 靠前、ImGui 后端调用前，且不能吞掉原有消息。

### 3.2 主消息循环

`main.cpp:3223-3233` 每轮：

- 用 `GetCursorPos(&cur)` 与 `lastCursor` 比较，若位置变化则 `sawMessage=true`；
- `PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)` 取队列消息；
- 用 `activityMessage(msg.message)` 判断该消息是否唤醒空闲渲染；
- `TranslateMessage` / `DispatchMessageW` 把消息送入 `wnd()`。

`activityMessage()`（`main.cpp:2899-2915`）包含所有鼠标按键（左/右/中/X/非客户区）、`WM_MOUSEWHEEL`、`WM_MOUSEHWHEEL`、键盘消息、`WM_INPUT`、窗口尺寸/DPI、`WM_ACTIVATE`、`WM_SETFOCUS`、`WM_KILLFOCUS` 等；**不包含 `WM_MOUSEMOVE`**（移动由上述 `GetCursorPos` 差异逻辑覆盖）。

主循环空闲等待：

- 前台且无工作：`active = sawMessage || app.v.playing || app.v.buffering || app.viewDirty || fonts... || releasePixels || ViewAnimating() || io.WantTextInput || trayPanel可见 || !a.type.empty()`（`main.cpp:3505-3513`）；不活跃时 `MsgWaitForMultipleObjects(0,nullptr,FALSE,500,QS_ALLINPUT)`。
- 后台：`periodic = desktopLyrics || trayPanel可见`；`waitMs = periodic ? 40 : (app.hasPendingWork() ? 50 : 1000)`；`MsgWaitForMultipleObjects(audioWake, waitMs, QS_ALLINPUT)`（`main.cpp:3286-3292`）。

因此自动隐藏应：

- 从 `wnd()` 的真实鼠标输入消息（或等价的实际输入事件）记录活动时间，**不要**靠渲染帧或 `GetLastInputInfo`；
- 在 `Update()` 中使用 `steady_clock` 单调时间；
- 在动画期间让主循环的 `active` 包含控制器“正在动画”状态，以避免空闲等待跳过淡入淡出帧；
- 隐藏静止状态下不要制造新的高频轮询；现有输入等待 + 500ms 安全心跳即可恢复输入；若要严格控制 3 秒阈值，可把等待超时与下一次状态截止时间结合。

## 4. ImGui / D3D11 渲染与 UI 组织

### 4.1 渲染循环

- 主循环持续运行（`main.cpp:3223-3516`），可见时 `app.update()` → `DrawView(app.v)` → `ImGui::NewFrame/Render` → `gpu.finish`/`Present(1,0)`（`main.cpp:3435-3437`、`3487`）。
- 帧循环有 60fps 上限（`Present(1,0)`）与事件驱动空闲跳过；没有额外鼠标检测线程。
- 资源：`suspendGraphics()` 在后台挂起 D3D11/ImGui；`gpu` 还有封面/壁纸等纹理缓存；新增功能不应请求新纹理或字体。
- 已有动画：
  - `view.cpp:21-36` 的 `g_animating`、`approach()`、`fadeSince()`、`sat()`、`smooth()` 等；
  - `ViewAnimating()` 返回 `g_animating`（`view.cpp:3427`），宿主在空闲判定里使用（`main.cpp:3508`）；
  - `u.flight` 驱动窗口/播放页切换动画与 `libraryOpacity`、`details`（`view.cpp:3298-3324`）；
  - `caesarui::ReducedMotion()` 已存在于多个动画函数中（例如 `approach()`、播放页歌词动画）。

### 4.2 全屏播放页的 UI 组织

`view.cpp::render()`（`3262-3366`）顺序：

1. `titleSurface()`（仅 `customChrome`，全屏播放页 `u.flight=1` 时其透明度已被 `fadeSince(titleStart, 1-smooth(u.flight/.61))` 降到 0）。
2. 当 `libraryOpacity>0` 时绘制 `sidebar/toolbar/content`（全屏播放页 `u.flight=1` 时 `libraryOpacity=0`，不绘制库页面）。
3. `u.flight>0` 时绘制 `player()`，随后 `fadeSince(first, smooth(u.flight/.61))`。
4. `transport()` 永远绘制在底部 `transport-layer`（`H-bar` 高度）中；`u.flight==0` 时还绘制 `sharedCover()`。
5. `u.flight>0` 时 `sharedCover()` 在 `transport-layer` 外部单独绘制。
6. `overlay()`（Panel）、`showSongMenu()`、`showPlaylistMenu()`、`playlistDialogOverlay()` 等弹层。

`player()`（`2572-…`）的关键元素：

- 顶部控制：
  - `collapse`（收起播放页）按钮及 icon（`2577-2581`）；
  - `playerTabs(controlY)`（全屏时明确不绘制，`2584`）；
  - 全屏/退出全屏按钮及图形（`2585-2595`）；
  - 这些控件都使用 `noDrag(...)` 与 `small(...)` 命中区域。
- 核心内容：`stageArt()` 封面布局、歌曲名/歌手（`2622-2647`）、歌词（`2650` 起，含 `u.manualLine`、`u.verseStarted` 等动画）、间奏评论、`commentsPane`。
- 全屏时 `player()` 在 `W/H` 全窗口按 `available=H-bar` 布局歌词列；底部 `bar` 仍然预留高度。
- 封面 `sharedCover()` 在 `render()` 中独立于 `transport()` 绘制，是核心内容，自动隐藏不能隐藏它。

`transport()`（`2090-…`）：

- 底部整条玻璃/色带、迷你封面、歌曲信息、喜欢按钮、播放/暂停、上一首/下一首、进度条/音量等；
- 当前无透明度参数，始终可交互；
- `u.player` 为真时 `compactSong` 分支的边界条件变化，但 `transport()` 本身仍执行。
- 自动隐藏需要把它作为整体淡出/禁用交互；不能通过删除它改变布局高度（会引发布局跳动/歌词重排）。

### 4.3 现有“淡出”机制

- `fadeSince(int firstVertex, float opacity)` 按当前 draw list 顶点范围对透明度乘系数；
- `approach(value,to,rate)` 做指数逼近并设置 `g_animating=true`；
- `ViewAnimating()` 被宿主空闲判断使用；
- 没有现成的“控件组透明度 float”或“全屏鼠标闲置”状态。

## 5. 设置系统与配置持久化

### 5.1 设置页面

- `settings_ui.inc:223-...` 的 `settingsPage()`：
  - 当前 tabs：`{"播放","字体与歌词","封面缓存"}`；
  - `settingsTab==0`（播放）已有：音质、音量平衡、播放淡入淡出、进度条波浪、播放页背景、关闭到托盘等；
  - 控件 helper：`toggle(...)`、`option(...)`、`row(...)`，均通过 `emit(action, {}, index)` 发事件；
  - 页面本身位于可滚动 content 区域内；新增行需注意总高度与滚动。

### 5.2 宿主设置动作

- `main.cpp:1880-1942`：如 `settings-fade`、`settings-backdrop`、`settings-close-to-tray` 等分支更新 `v` 字段与 `appearance` 字段，调用 `markAppearance()`；
- `markAppearance()`（`main.cpp:1239`）：`appearanceDirty=true; appearanceSave=now+300ms`；
- `update()` 内当 `appearanceDirty && now>=appearanceSave` 调用 `saveAppearance()`（`main.cpp:1400`）；
- 析构时 `saveAppearance()`；因此新增配置可沿用同一持久化节流路径。

### 5.3 持久化结构

`appearance.hpp`：

- `struct Appearance` 的 `key = L"Software\\NeteaseMusic\\Appearance"`；
- 字段类型为 `DWORD` / `std::wstring`；
- `read()` 用 `RegGetValueW` 读取，缺失时保留默认值，并对枚举/范围做 `std::min`/`clamp`；
- `save()` 用 `RegCreateKeyExW` + `RegSetValueExW` 写回；
- 已有默认值字段示例：`musicQuality=1`、`waveProgress=1`、`dynamicBackdrop=1`、`playbackFade=1`、`volumeBalance=2`、`closeToTray=0`。

新增设置建议沿用此模式（例如 `fullscreenAutoHide=1`、`fullscreenIdleIndex=2`、`fullscreenHideScope=2`、`fullscreenHideAnimation=0`），缺省时保持默认，非法值 clamp。

## 6. 关键风险与发现

1. **不能依赖 `GetLastInputInfo`**：它反映系统级最后输入，会把游戏中的键盘/鼠标操作当成播放器活动；应仅以本窗口收到的真实鼠标消息/实际输入为准。
2. **`ShowCursor` 风险**：项目当前完全未使用 ShowCursor，且桌面歌词/托盘窗口各自处理 `WM_SETCURSOR`（`desktop_lyrics.cpp:410-411`、`tray_panel.cpp:726-728`）。新功能不得使用全局 ShowCursor 计数；应限制在本窗口 `WM_SETCURSOR`。
3. **ImGui 光标覆盖**：ImGui Win32 后端可能按 hover 控件调用 `SetCursor` 改变形状；隐藏光标期间必须注意 `io.ConfigFlags_NoMouseCursorChange` 或等价隔离，且退出/恢复时还原原标志，不能长期改变 ImGui 全局设置。
4. **焦点/其他窗口**：全屏状态可能与本窗口失焦、游戏全屏覆盖同时存在；隐藏光标与拦截 `WM_SETCURSOR` 前必须验证窗口是前台、未最小化、焦点在本窗口，且不跨其他程序生效。
5. **输入与动画状态机**：`HIDING`/`SHOWING` 过程中必须可被新的鼠标移动/按键/滚轮打断并立即反向；退出全屏、失焦、禁用设置时应立即取消动画并恢复控件透明度/光标。
6. **空闲调度**：当前主循环在没有 `playing` 等活跃项时每 500ms 醒来一次；动画期间需要让 `active` 包含自动隐藏动画状态，否则可能把 300ms 淡出/淡入“睡过去”。`player()`/`transport()` 的隐藏不得影响音乐播放与背景资源释放。
7. **布局稳定**：`player()` 使用 `available=H-bar`、歌曲标题位置等固定布局；隐藏底部 `transport()` 若删除其高度会导致歌词位置跳动，应保持布局占用、只淡出/禁用交互。
8. **交互与点击**：隐藏时不得让不可见控件继续吞点击或执行逻辑；隐藏后首次鼠标移动应唤醒并允许随后点击；状态从 `HIDDEN` 唤醒的当帧需要使控件恢复可交互（但需避免误触）。
9. **面板/菜单/文本输入**：`overlay()` 的 Account/Queue/Appearance 面板、歌曲/歌单右键菜单、搜索文本输入（`io.WantTextInput`）打开时若继续自动隐藏会干扰操作；应在这些状态暂停计时或保持显示。
10. **设置页长度**：设置 "播放" tab 已经有 6 项以上，新增 4 项需要确认滚动区域可见，不改变现有布局风格/其他 tab 行为。
11. **全屏交互测试 fixture**：`--fullscreen-interaction-test` 依赖帧号检查全屏/退出；新增自动隐藏不得因主循环 idle wait 改变该测试节奏，且要能正确处理测试中快速进入/退出。
12. **缩放/DPI/多显示器**：全屏窗口会在 `WM_DPICHANGED`/`WM_DISPLAYCHANGE` 重新 fit；控制器应以当前显示器/窗口矩形为准，不隐藏时若光标已移出窗口则不拦截。

## 8. 调查结论（用于确认）

- 接入位置：在 `WndProc` 层增加鼠标消息/光标管理钩子；在全屏状态切换点调用 `OnEnterFullscreen/OnExitFullscreen`；主循环驱动 `Update()` 与动画活跃标志；视图层根据新的 ViewState 透明度字段对 `player()` 顶部控制组与 `transport()` 整体淡出/禁用；设置写 `Appearance` + `settings_ui.inc` + 宿主 `act` 分支；新增独立 `FullscreenAutoHideController` 模块。
- 不需要修改音频线程、D3D11 资源管线、播放队列或收听统计逻辑；不需新增线程/纹理/字体；不动旧配置字段。
- 后续实施前请确认计划文档 `docs/fullscreen_autohide_plan.md` 中的接口、状态机、Windows 光标方案与设置项设计。

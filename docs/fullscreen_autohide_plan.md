# 全屏沉浸模式与鼠标闲置自动隐藏：实施计划

- 文档版本：v1.1（已确认，进入实施）
- 日期：2026-12-22
- 依据：`docs/fullscreen_autohide_analysis.md` 的只读调查
- 范围：新增 `FullscreenAutoHideController`、接入全屏/鼠标事件/渲染循环、全屏控件淡入淡出、Windows 窗口级光标管理、设置界面与持久化、测试计划

## 1. 总体方案

新增一个不依赖 UI/D3D/音频的纯状态控制器：

```text
src/fullscreen_autohide.hpp
src/fullscreen_autohide.cpp
```

控制器只负责：

- 全屏启用状态与设置；
- 基于 `std::chrono::steady_clock` 的鼠标闲置计时；
- VISIBLE / WAITING / HIDING / HIDDEN / SHOWING 五态 + DISABLED 总开关；
- 控制栏透明度（0..1）与是否接受交互；
- 是否需要光标隐藏（窗口级）；
- 全屏退出、焦点变化、异常恢复。

不新增线程、定时器线程、D3D 纹理或字体；所有更新由现有窗口消息循环与主渲染循环驱动。

## 2. 拟修改文件清单

| 文件 | 计划修改 |
|---|---|
| `src/fullscreen_autohide.hpp`（新增） | `FullscreenAutoHideController` 类、状态枚举、设置结构、查询/输入/生命周期接口、可测试时钟注入 |
| `src/fullscreen_autohide.cpp`（新增） | 状态机、闲置阈值、300ms 透明度动画、反向恢复、范围/动画模式、测试友好更新函数 |
| `src/main.cpp` | `wnd()` 增加鼠标/焦点/`WM_SETCURSOR` 钩子；全屏 enter/exit 调用控制器；主循环调用 Update 并同步 ViewState；空闲判定加入动画状态；接入新设置动作；`sync()` 复制设置到 ViewState |
| `src/view.hpp` | `ViewState` 新增全屏控件透明度/可交互字段；必要时增加 UI 忙状态回调（用于暂停自动隐藏） |
| `src/view.cpp` | `player()` 顶部控制组与 `transport()` 的透明淡出/禁用；不隐藏封面、歌词；不改变布局高度 |
| `src/settings_ui.inc` | 设置“播放”页新增“全屏沉浸模式”分组与四个选项（主开关、闲置时间、隐藏范围、动画） |
| `src/appearance.hpp` | 新增 4 个 DWORD 配置字段与注册表读写、默认值、范围校验 |
| `CMakeLists.txt` | 编译 `fullscreen_autohide.cpp`；新增 `music_fullscreen_autohide_test` 测试目标 |
| `.github/workflows/release.yml` | 核心测试正则加入新测试（若该工作流筛选核心测试） |
| `tests/fullscreen_autohide_test.cpp`（新增） | 控制器状态机、时间/动画、输入重置、焦点/全屏、范围/动画模式、边界测试 |
| `src/main.cpp` 的 `sync()` / 设置 action 分支 | 与 `appearance`、ViewState、控制器同步 |
| 既有 `--fullscreen-interaction-test` | 保持现有全屏/退出行为；必要时补充自动隐藏 fixture 检查 |

## 3. Controller 接口（适配现有命名与风格）

```cpp
namespace music::autohide {

enum class State { Disabled, Visible, Waiting, Hiding, Hidden, Showing };
enum class HideScope : int { CursorOnly = 0, ControlsOnly = 1, CursorAndControls = 2 };
enum class HideAnimation : int { SmoothFade = 0, Instant = 1 };

struct Options {
    bool enabled = true;
    std::chrono::milliseconds idleTimeout{3000}; // 1/2/3/5/8/10s 可选
    HideScope scope = HideScope::CursorAndControls;
    HideAnimation animation = HideAnimation::SmoothFade;
    std::chrono::milliseconds fadeDuration{300}; // 固定默认 300ms
};

class FullscreenAutoHideController {
public:
    explicit FullscreenAutoHideController(ClockFunction clock = steady_clock::now);
    void SetOptions(const Options& options); // 设置变化立即生效并约束当前状态
    const Options& Options() const;

    void OnEnterFullscreen(); // 重新进入：VISIBLE/WAITING，重置活动时间
    void OnExitFullscreen();  // DISABLED，强制透明度 1、光标/控件恢复
    void OnFocusChanged(bool focused); // 失焦立即恢复并暂停计时；重获焦点后从当前起算
    void OnMouseMove(int x, int y);
    void OnMouseButton();
    void OnMouseWheel();
    void OnWindowHidden(); // 最小化/托盘隐藏/被其他全屏遮挡：恢复显示并暂停计时
    void OnWindowShown();

    void Update(); // 由主循环调用；使用单调时钟推进；不创建线程
    bool IsAnimating() const;
    State state() const;
    bool CursorShouldHide() const;    // 窗口级光标隐藏判断
    bool ControlsInteractive() const; // HIDING/HIDDEN 为 false；唤醒后立即 true
    float ControlsOpacity() const;    // 0..1；范围仅鼠标时不参与
    bool CursorHiddenNow() const;

    // 测试/宿主用：当前全屏、焦点等上下文由 On... 接口维护。
};

} // namespace music::autohide
```

说明：

- 接口形式参考需求建议，但以现有 `main.cpp` 全局状态/回调风格适配；不强行改造现有架构。
- 鼠标活动只用**真实窗口输入消息**（`WM_MOUSEMOVE` 位置有效变化、鼠标按键、滚轮）触发；`Update()`、渲染、歌词/进度更新都不会调用这些方法。
- 所有动画基于 `steady_clock`，不使用帧数累计；测试可注入伪单调时钟，不使用 `Sleep`。

## 4. 状态机设计

### 4.1 状态与含义

| 状态 | 含义 |
|---|---|
| `DISABLED` | 非全屏、设置关闭、窗口不可见/严重失焦等；强制显示并停止动画 |
| `VISIBLE` | 鼠标/控件正常显示，交互可用；最近有鼠标活动 |
| `WAITING` | 全屏且可见，鼠标静止，正在等待闲置阈值 |
| `HIDING` | 达到阈值，控件透明度从当前值向 0 淡出（或立即到 0）；鼠标可立即反向 |
| `HIDDEN` | 透明度 0；光标在窗口内隐藏；不再绘制/交互控件 |
| `SHOWING` | 鼠标活动/点击/滚轮/设置变化导致恢复；透明度向 1 动画；交互立即恢复 |

### 4.2 迁移

- 初始化或 `OnEnterFullscreen()`：`VISIBLE`（鼠标与控件正常显示），记录 `lastMouseActivity=now`；随后 `Update()` 无新活动则转 `WAITING`。
- `VISIBLE/WAITING` 且 `now - lastMouseActivity >= idleTimeout`：
  - 平滑动画 → `HIDING`，记录动画起点透明度与起始时间；
  - 立即隐藏 → 直接 `HIDDEN`。
- `HIDING` 完成（300ms 或当前透明度到 0）→ `HIDDEN`。
- 任意非 `DISABLED` 状态收到有效鼠标移动/按键/滚轮：
  - 更新 `lastMouseActivity=now`；
  - 若当前 `HIDING/HIDDEN` → 转 `SHOWING`，记录起点透明度与时间，**立即反向**；
  - 若当前 `VISIBLE/WAITING` → 保持 `VISIBLE`，重置计时；
  - `SHOWING` 内再次移动 → 仍 `SHOWING`，从当前透明度继续向 1（不跳变）。
- `SHOWING` 透明度到 1 → `VISIBLE`（保留最后活动时间；到阈值后再转 `WAITING`）。
- `OnExitFullscreen()` / 设置关闭 → 强制 `DISABLED`，`ControlsOpacity=1`，光标恢复，不保留隐藏状态。
- `OnFocusChanged(false)` 或 `OnWindowHidden()`：
  - 立即强制显示控件/光标（当前窗口不拦截/隐藏光标）；
  - 停止闲置计时（失焦期间不进入隐藏）；
  - 不调用 `ShowCursor`，不修改其他窗口状态。
- `OnFocusChanged(true)`：若仍全屏且启用，进入 `VISIBLE` 并重置 `lastMouseActivity=now`（从重获焦点开始重新等待阈值），之后正常自动隐藏。
- `SetOptions()`：
  - 关闭自动隐藏 → 强制 `VISIBLE`/`DISABLED` 行为；
  - 改变阈值/范围/动画 → 更新参数，重新评估当前状态；已隐藏且新范围不含某部分时立即恢复相应部分（例如从“两者”改为“仅指针”，控件透明度立即为 1）。

### 4.3 透明度与动画

- 控件透明度 `opacity ∈ [0,1]`；
- 平滑动画固定 300ms（需求默认），从当前 `opacity` 线性或 ease-out 过渡到目标值；
  - HIDING：`1→0` 或从当前中途值→0；
  - SHOWING：`0→1` 或从当前中途值→1；
  - 中断时不做“先归零/归一再开始”，必须从当前值反向，避免闪跳。
- 立即隐藏模式：设置变化/超时时直接把 `opacity` 设为目标（0 或 1），无动画；
- `ControlsOpacity` 仅在 `HideScope` 包含控制栏时生效；仅隐藏光标时控件透明度恒为 1；
- `CursorShouldHide()` 仅在 `HideScope` 包含光标且状态到 `HIDING` 完成后的隐藏阶段（或立即隐藏时）为真；HIDING 进行中可按“指针立即隐藏、控件淡出”或“一起淡出”策略实现，计划采用指针在 HIDING 开始时隐藏（符合“同时隐藏”语义，且不闪烁）；
- `ReducedMotion()` 可在动画模式为平滑时按既有辅助语义做即时处理（实施时确认与 `caesarui::ReducedMotion` 一致）。

### 4.4 全屏退出/焦点/遮挡恢复

- 全屏退出（`playerFullscreen.exit` 之后或动作结果处理时）调用 `OnExitFullscreen()`；
- 窗口失焦、最小化、被其他前景全屏窗口覆盖：`OnFocusChanged(false)` / `OnWindowHidden()`；恢复后 `OnFocusChanged(true)` / `OnWindowShown()`；
- 应用退出/窗口销毁：`Shutdown()` 只清理状态、不修改系统全局光标计数器；因为本方案不使用 `ShowCursor`，只需在窗口仍存活且光标位于本窗口时恢复箭头/默认光标。

## 5. Windows 光标处理方案（核心）

### 5.1 方案选择

**采用窗口级 `WM_SETCURSOR`**，不使用 `ShowCursor`：

- 不改变 Windows 内部光标显示计数，不会遗留“永久隐藏”；
- 不影响其他程序/全屏游戏；
- 只在本窗口处于全屏、前台、聚焦、可见且状态要求隐藏光标时拦截；
- 窗口外/失焦时完全交还系统处理。

### 5.2 具体规则

在 `main.cpp::wnd()` 中（在 `ImGui_ImplWin32_WndProcHandler` 之前）：

```text
WM_SETCURSOR:
  if (LOWORD(lParam) == HTCLIENT
      && fullscreenActive && controller.CursorShouldHide()
      && hwnd == GetForegroundWindow()
      && GetFocus() == hwnd
      && !IsIconic(hwnd) && IsWindowVisible(hwnd)) {
      SetCursor(nullptr);
      return TRUE;
  }
  // 其余情况走默认窗口类光标（IDC_ARROW）或 ImGui 后端
  break/DefWindowProc
```

相关配合：

- 进入隐藏状态时，如当前光标位于本窗口客户区，主动 `SetCursor(nullptr)` 一次（仅本窗口前台时），保证不需要等下一次移动；
- 恢复/退出全屏/失焦时，如光标位于本窗口，主动恢复 `LoadCursorW(nullptr, IDC_ARROW)` / 让 `WM_SETCURSOR` 走默认；
- 隐藏期间设置 `ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange`，并避免 `io.MouseDrawCursor`/`SetMouseCursor` 覆盖空光标；恢复后还原该标志之前值（不能永久改变）；
- 不改 `ShowCursor` 计数器；不做系统级 `SetSystemCursor`/`GetLastInputInfo`；
- 若其他程序窗口在前台（游戏等），`GetForegroundWindow()!=hwnd`，不拦截、不调用 `SetCursor`；
- `WM_KILLFOCUS` / `WM_ACTIVATE(WA_INACTIVE)`：控制器立即强制显示并停止计时，避免失焦时仍保持隐藏；
- `WM_DESTROY`/退出全屏：恢复状态并清理控制器；
- `WM_SIZE`、`WM_DPICHANGED`、`WM_DISPLAYCHANGE`：全屏重排后重置活动/状态不变量（必要时重新 `OnEnterFullscreen` 逻辑但不把用户设置重置）。

### 5.3 不以鼠标轮询为主

- 主循环顶部已有的 `GetCursorPos` 差异可作为输入唤醒兜底，但控制器主路径必须由窗口消息 `WM_MOUSEMOVE`/按键/滚轮触发；
- 不使用 `GetLastInputInfo`（系统级最后输入会受游戏键盘/鼠标影响，不能代表当前播放器窗口）；
- 不在音频线程或渲染循环中轮询鼠标。

## 6. Host 接入设计（`main.cpp`）

1. 在全局窗口状态附近定义 `FullscreenAutoHideController g_fullscreenAutoHide;`（或通过 `std::unique_ptr`/`shared` 便于 WndProc 访问；WndProc 为静态全局函数已有 tray/taskbar/frameChrome/playerFullscreen 全局对象，沿用此模式）。
2. `wnd()` 增加：
   - `WM_MOUSEMOVE`：仅当 `h == mainWindow` 且坐标在客户区、窗口全屏、前台聚焦时 `OnMouseMove(x,y)`；同时注意 `GetCursorPos` 差异/重复事件；
   - `WM_LBUTTONDOWN/UP/DBLCLK`、右/中/X 键、`WM_MOUSEWHEEL/WM_MOUSEHWHEEL`：`OnMouseButton()`/`OnMouseWheel()`；
   - `WM_ACTIVATE`、`WM_SETFOCUS`、`WM_KILLFOCUS`：`OnFocusChanged`；
   - `WM_SETCURSOR`：按 §5 处理；
   - `WM_SIZE`/`WM_DPICHANGED`/`WM_DISPLAYCHANGE`：全屏状态通知/重新适配；
   - `WM_DESTROY`：`OnExitFullscreen`/`Shutdown` 清理；
   - 不吞掉原有消息，不破坏 `ImGui_ImplWin32_WndProcHandler`。
3. 全屏 enter/exit 调用链（`main.cpp:3491-3497` 附近）：
   - `playerFullscreen.enter(hwnd)` 成功后 `g_fullscreenAutoHide.OnEnterFullscreen()`；
   - `playerFullscreen.exit(hwnd)` 后 `g_fullscreenAutoHide.OnExitFullscreen()`；
   - 由于 `!playerChrome`/`player-exit-fullscreen` 也走 exit，确保所有退出路径统一通知。
4. 主循环（`main.cpp:3223` 起）：
   - 每轮读取设置并同步到控制器（`SetOptions`，只在值变化时调用/内部自行检测）；
   - 调用 `Update()`（每帧/循环一次，O(1)）；
   - 将 `controller.ControlsOpacity()` / `ControlsInteractive()` 写入 `app.v` 后调用 `DrawView`；
   - 空闲判定 `active` 加入 `controller.IsAnimating()`（以及必要时 `controller.IsWaitingForIdle()` 的截止时间，避免 500ms 心跳导致阈值误差；至少保证动画不被睡眠跳过）；
   - 不新开线程、不新增高频定时器；后台 `suspendGraphics()` 路径保持不变，并确保后台/失焦时控制器强制显示。
5. 全屏丢失（`foregroundFullscreenCovers` 检测到其他全屏游戏/窗口、`background`、`suspendGraphics`）：
   - 调用 `OnWindowHidden()` 或等效暂停；恢复后 `OnWindowShown()`；避免在游戏全屏时争抢鼠标。
6. 退出清理：
   - `wWinMain` 收尾在 `DestroyWindow` 前调用 `OnExitFullscreen()/Shutdown`；
   - 析构/异常路径同样不遗留隐藏光标（方案本身无全局计数器）。

## 7. View 层淡出与交互控制（`view.hpp` / `view.cpp`）

### 7.1 ViewState 新增字段

```cpp
float fullscreenControlsOpacity = 1.f; // 0..1；非全屏或范围仅指针时为 1
bool fullscreenControlsInteractive = true; // HIDING/HIDDEN 为 false；若点击唤醒则先置 true
bool fullscreenAutoHideEnabled = true;  // 可选：仅用于视图判断/调试
```

（字段名可按现有风格确定；值由 host 在 `DrawView` 前写入。）

### 7.2 需要淡出的 UI 组

1. **`player()` 顶部控制组**：
   - `collapse` 按钮（图标/命中）、全屏切换按钮及图形；
   - 全屏模式本来就不显示 `playerTabs`；
   - 应用 `fadeSince(first, opacity)`（记录 draw-list 起始索引），并在 `!fullscreenControlsInteractive` 时禁用点击/悬停/命中（不注册可点击 `small()`，或使用不可交互绘制，避免隐藏控件被点击）。
2. **`transport()` 底部控制栏**：
   - 整条底栏（玻璃底、迷你封面、喜欢、播放/暂停、上一首/下一首、进度条、音量等）整体应用透明度；
   - 隐藏状态下不提交控件命中/不发 action；透明度为 0 时不绘制顶点，避免 hidden UI 继续消耗与误触；
   - 保持 `H-bar` 高度和 `available=H-bar` 布局常量，不改变歌词/舞台几何位置，避免淡出/隐藏时跳版。
3. **`titleSurface()`**：现有全屏播放页 `u.flight=1` 已通过 `fadeSince(..., 1-smooth(...))` 隐藏标题表面；无需额外删除，但需验证全屏按钮所在顶部控制组按本方案淡出。
4. **`sharedCover()` 与歌词/舞台**：完全保留绘制，不受 `fullscreenControlsOpacity` 影响；歌词自动更新、进度/封面动画不触碰控制器输入时间。
5. **`overlay()` / 菜单/弹窗**：打开账户、队列、外观面板、歌曲/歌单右键菜单、文本输入时，建议暂停自动隐藏并保持显示/可交互；可通过 `ViewState` 回调/`fullscreenUiBusy` 标志让控制器知道（见 §8）。
6. **错误/通知条**：仍独立显示（`!s.error.empty()` 的底部 Notice 不在 transport 内），不被隐藏；若隐藏期间出现新错误，可按既有机制显示。

### 7.3 交互策略

- `fullscreenControlsInteractive` 由控制器状态决定：
  - `VISIBLE/WAITING/SHOWING`：可交互；
  - `HIDING/HIDDEN`：不可交互；若此时收到鼠标移动/按键/滚轮，控制器在同帧消息处理中转 `SHOWING`，本帧 DrawView 前即可恢复可交互（满足“点击立即唤醒并正常操作”）。
- 隐藏期间不渲染 hit target，不发送 action；不能通过“透明但仍接收点击”的控件误触。
- 用户手动切歌、歌词更新、播放进度更新、封面动画、网络回调都不调用 `OnMouseMove/OnMouseButton/OnMouseWheel`，不会重置计时。
- `caesarui::ReducedMotion()` 时可选将动画设为即时（与现有 reduced motion 语义一致）。

## 8. 设置界面与持久化

### 8.1 `Appearance` 新增字段（注册表 `HKCU\Software\NeteaseMusic\Appearance`）

| 字段 | 注册表值名 | 默认 | 允许值 |
|---|---|---|---|
| `fullscreenAutoHide` | `FullscreenAutoHide` | `1` | 0/1 |
| `fullscreenIdleIndex` | `FullscreenIdleIndex` | `2`（3 秒） | 0..5 → `{1,2,3,5,8,10}` 秒 |
| `fullscreenHideScope` | `FullscreenHideScope` | `2` | 0 仅指针 / 1 仅控件 / 2 指针+控件 |
| `fullscreenHideAnimation` | `FullscreenHideAnimation` | `0` | 0 平滑淡出 / 1 立即隐藏 |

- `read()`：读取失败或缺失保留默认；越界 clamp；
- `save()`：写入 DWORD；不删除或改动旧值；
- 复用 `markAppearance()` 的 300ms 防抖与 `saveAppearance()`；
- 配置结构增加后，`main.cpp` 初始化/同步时默认值与读取后的 clamp 结果写入 ViewState。

### 8.2 `ViewState` 镜像字段

- 新增 `int fullscreenIdleIndex=2, fullscreenHideScope=2, fullscreenHideAnimation=0; bool fullscreenAutoHide=true;`（由 `sync()` 从 `appearance` 复制）；
- settings UI 使用 `s.fullscreen...` 显示当前值；宿主 `act` 处理动作后同步更新 `v`、`appearance`、控制器。

### 8.3 Settings UI（`settings_ui.inc`）

在现有 `settingsPage()` 的“播放”页（`settingsTab==0`）中增加分组及条目：

- `group("全屏沉浸模式", ...)`；
- `toggle("settings-fullscreen-autohide","全屏自动隐藏","全屏播放时，鼠标静止后自动隐藏鼠标和控制栏", s.fullscreenAutoHide)`；
- `option("settings-fullscreen-idle","鼠标闲置时间","达到该时间后开始隐藏", {"1 秒","2 秒","3 秒","5 秒","8 秒","10 秒"}, 6, s.fullscreenIdleIndex)`；
- `option("settings-fullscreen-scope","隐藏范围","选择鼠标指针、控制栏或两者", {"仅隐藏鼠标指针","仅隐藏播放控制栏","鼠标指针 + 播放控制栏"}, 3, s.fullscreenHideScope)`；
- `option("settings-fullscreen-animation","隐藏动画","选择平滑淡出或立即隐藏", {"平滑淡出","立即隐藏"}, 2, s.fullscreenHideAnimation)`。

对应 `main.cpp` 新 action：

- `settings-fullscreen-autohide`：切换 bool；
- `settings-fullscreen-idle` / `-scope` / `-animation`：取 `a.index` 并 clamp；
- 更新 `v`、`appearance` 字段，调用 `markAppearance()`，并立即 `g_fullscreenAutoHide.SetOptions(...)`；
- 关闭开关时强制恢复控制栏/光标（控制器进入非隐藏状态）。

用户要求的路径“设置 → 播放与显示 → 全屏沉浸模式”在当前 UI 中对应现有设置页的“播放”页（无独立“播放与显示”tab）；计划在“播放”页内新增可见分组“全屏沉浸模式”，不改动现有 tab 结构以避免布局回归；若需要把 tab 文案也改为“播放与显示”，可在确认时调整（会影响现有设置页文案/测试）。

## 9. 特殊场景处理清单

| 场景 | 方案 |
|---|---|
| 进入全屏 | `OnEnterFullscreen` 调用 → VISIBLE，activity=now；光标和控件全显 |
| 鼠标静止 3s | WAITING → HIDING → HIDDEN；指针隐藏、控件透明度 0 |
| 鼠标移动 | `OnMouseMove` → 立即 SHOWING（从当前透明度反向）；指针/控件恢复 |
| 鼠标点击/滚轮 | `OnMouseButton`/`OnMouseWheel` 重置活动并唤醒；点击消息继续交给 ImGui；HIDDEN/HIDING 中不拦截消息 |
| 歌词持续更新 | 不调用输入事件；控制器只由窗口真实输入驱动 |
| 自动切歌 | 不写控制器；不重置活动时间、不唤醒 |
| 隐藏动画中移动 | 从当前 opacity 立即转 SHOWING，无跳变/不卡死 |
| 退出全屏 | `OnExitFullscreen` → DISABLED、opacity=1、光标/控件恢复、无全局 ShowCursor 残留 |
| 窗口失焦 | `OnFocusChanged(false)` 强制显示并停止计时；不调用 ShowCursor/系统光标 API |
| 重新聚焦 | 进入 VISIBLE/WAITING，重置计时；光标/控件正常 |
| 暂停播放 | 仅音频状态变化；计时器由鼠标/全屏/焦点驱动，不受 paused/playing 影响 |
| 关闭客户端 | Shutdown/OnExitFullscreen；无 ShowCursor 计数，不会永久隐藏；恢复默认光标 |
| 游戏全屏运行 | 仅前台/本窗口 focus 时拦截 `WM_SETCURSOR`；其他窗口/游戏覆盖时暂停自动隐藏；不抢焦点、不置顶、不捕获输入 |
| 自动隐藏设置关闭 | SetOptions 关闭 → 强制可见/禁用状态，不再隐藏 |
| 隐藏范围仅指针 | 控件始终可见可交互，仅隐藏光标 |
| 隐藏范围仅控件 | 光标始终可见，仅淡出控件 |
| 立即隐藏动画 | 超时/设置变化直接切换目标 opacity，不做 300ms 过渡 |
| 面板/菜单/文本输入 | 暂停自动隐藏并保持显示，关闭后重新按活动时间计时 |
| 最小化/托盘/被遮挡 | OnWindowHidden 强制恢复/暂停；不修改系统全局光标 |

## 10. 测试计划（实施后执行）

### 10.1 单元测试（新增 `music_fullscreen_autohide_test`）

使用可注入单调时钟，避免真实 `Sleep`：

- 初始 Disabled/进入全屏 Visible；
- 静止 2.999s 仍 Visible；3.000s 转 Hiding；300ms 后 Hidding→Hidden，opacity 0；
- 鼠标移动在 Hiding 中途打断，立即 Showing 并从当前 opacity 增长回 1，无闪烁/负值/卡死；
- 鼠标按键/滚轮与 OnMouseMove 相同重置活动并唤醒；
- Update()/歌词进度更新/切歌不重置鼠标活动；
- 退出全屏、失焦、关闭开关立即恢复 opacity=1 并停止隐藏；
- 重获焦点后从新活动时间重算阈值；
- 1/2/3/5/8/10 秒各档阈值；立即隐藏模式；
- 三种隐藏范围（仅指针/仅控件/两者）的 CursorShouldHide/ControlsInteractive/Opacity 输出；
- 重复进入全屏/重复失焦/重复输入无重复触发/无状态死锁；
- 动画完成后 `IsAnimating()==false`（避免后台持续唤醒）。

### 10.2 集成/回归

- 保留并运行既有 `music_player_fullscreen`、UI 交互、音频/本地音乐、托盘/后台测试；
- 增加/运行 `--fullscreen-interaction-test`：进入/退出全屏流程仍通过；
- 关键检查：隐藏状态下暂停后鼠标移动能唤醒界面但不会取消暂停状态或改变播放进度；
- 全屏播放时封面/歌词仍绘制且歌词时间推进正常；
- 隐藏状态不产生额外 UI 动画/无效绘制；动画期间主循环活跃标志包含控制器状态，动画结束后恢复原空闲策略；
- 检查源码中无 `ShowCursor` 调用；只有窗口级 `WM_SETCURSOR`/受控 `SetCursor`；无 `GetLastInputInfo` 依赖；无新增线程/纹理/字体；无新增 D3D 资源；
- 手动验证（需要用户操作）：真实非全屏/全屏、游戏全屏覆盖、Alt-Tab 失焦/恢复、多显示器/DPI 切换、托盘最小化恢复、设置持久化重启、所有设置选项。

### 10.3 性能/资源验收

- 不新增常驻线程/定时器线程；
- `Update()` O(1)，仅在主循环调用；
- 动画期间才保持连续帧；动画结束/静止隐藏后由现有 `MsgWaitForMultipleObjects(500ms)`/事件驱动空闲；
- 不新增字体/纹理/着色器/D3D 资源，不触碰音频线程与后台挂起策略；
- `suspendGraphics()` 后台路径仍工作，失焦/最小化时控制器强制显示，不阻止图形挂起。

## 11. 风险点与需要在实施前确认的决策

1. **光标方案**：计划采用 `WM_SETCURSOR` + `SetCursor(nullptr)`，不使用 `ShowCursor`；隐藏期间配合 `ImGuiConfigFlags_NoMouseCursorChange`，恢复时还原原标志。若你希望使用其他方案需确认。
2. **隐藏的控件范围**：默认只淡出全屏播放器的顶部控制组（收起/全屏按钮等）与底部 `transport()`；保留歌曲标题/歌手、封面、歌词、背景和错误提示。若希望标题/歌手也随控件淡出，请在确认时说明。
3. **“点击即执行”语义**：隐藏状态下若鼠标无移动直接点击，先在消息阶段唤醒控制器；DrawView 同帧看到 `SHOWING` 后控制栏恢复可交互，点击可正常落到对应控件；若点击位置在淡入前尚未出现新按钮，行为按 ImGui 命中自然处理。不需要额外模拟点击。
4. **设置位置与文案**：在现有“设置 → 播放”页内增加“全屏沉浸模式”分组（不新增 tab，以免改动现有设置布局/测试）。若必须把 tab 标题改为“播放与显示”需确认。
5. **UI 忙状态暂停隐藏**：面板/右键菜单/文本输入/弹出窗口打开时暂停自动隐藏；计划通过 ViewState 回调或宿主可见状态（`frameChrome.modal`、`WantTextInput` 等）实现，具体字段在实施时按现有回调风格落地。
6. **测试 fixture 稳定性**：现有 `--fullscreen-interaction-test` 的帧号检查不能被新增动画/空闲等待破坏；实施后用完整 CTest 回归，必要时补充显式 fixture 测试。

## 12. 确认请求

请确认：

- 采用 `WM_SETCURSOR` 窗口级光标方案（无 `ShowCursor`）；
- 同意在现有“播放”设置页增加“全屏沉浸模式”分组与上述四项配置；
- 同意默认隐藏顶部全屏控制组 + 底部 `transport()`，保留封面、歌词、标题/歌手与背景。

确认后再进入第三阶段实施开发。

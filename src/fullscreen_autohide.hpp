#pragma once
// Fullscreen immersion auto-hide controller (no UI/D3D/audio dependencies).
#include <chrono>
#include <functional>

namespace music::autohide {

enum class State { Disabled, Visible, Waiting, Hiding, Hidden, Showing };
enum class HideScope : int { CursorOnly = 0, ControlsOnly = 1, CursorAndControls = 2 };
enum class HideAnimation : int { SmoothFade = 0, Instant = 1 };

struct Options {
    bool enabled = true;
    std::chrono::milliseconds idleTimeout{3000};
    HideScope scope = HideScope::CursorAndControls;
    HideAnimation animation = HideAnimation::SmoothFade;
    std::chrono::milliseconds fadeDuration{300};
};

class FullscreenAutoHideController {
public:
    using TimePoint = std::chrono::steady_clock::time_point;
    explicit FullscreenAutoHideController(std::function<TimePoint()> clock = [] {
        return std::chrono::steady_clock::now();
    });

    void SetOptions(const Options& options);
    const Options& options() const { return options_; }

    void OnEnterFullscreen();
    void OnExitFullscreen();
    void OnFocusChanged(bool focused);
    void OnWindowHidden();
    void OnWindowShown();
    void OnMouseMove(int x, int y);
    void OnMouseButton();
    void OnMouseWheel();
    void SetUiBusy(bool busy);

    void Update();
    void UpdateAt(TimePoint now);

    State state() const { return state_; }
    bool IsAnimating() const { return state_ == State::Hiding || state_ == State::Showing; }
    bool CursorShouldHide() const;
    bool ControlsInteractive() const;
    float ControlsOpacity() const;
    std::chrono::milliseconds NextDeadlineIn() const;
    void Shutdown();

private:
    void Activity(TimePoint now);
    void BeginHide(TimePoint now);
    void BeginShow(TimePoint now);
    void ForceShown(State nextState);
    bool Active() const { return options_.enabled && fullscreen_ && focused_ && windowVisible_; }
    bool ControlsInScope() const {
        return options_.scope == HideScope::ControlsOnly || options_.scope == HideScope::CursorAndControls;
    }
    bool CursorInScope() const {
        return options_.scope == HideScope::CursorOnly || options_.scope == HideScope::CursorAndControls;
    }

    std::function<TimePoint()> clock_;
    Options options_{};
    State state_ = State::Disabled;
    bool fullscreen_ = false;
    bool focused_ = false;
    bool windowVisible_ = true;
    bool uiBusy_ = false;
    TimePoint lastActivity_{};
    TimePoint animStart_{};
    float animFrom_ = 1.0f;
    float opacity_ = 1.0f;
    int lastMouseX_ = 0;
    int lastMouseY_ = 0;
    bool hasMousePosition_ = false;
};

} // namespace music::autohide

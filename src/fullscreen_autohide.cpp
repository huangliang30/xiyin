#include "fullscreen_autohide.hpp"
#include <algorithm>
#include <cmath>
#include <utility>

namespace music::autohide {
namespace {
float ease(float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}
} // namespace

FullscreenAutoHideController::FullscreenAutoHideController(std::function<TimePoint()> clock)
    : clock_(std::move(clock)) {
    if (!clock_) clock_ = [] { return std::chrono::steady_clock::now(); };
}

void FullscreenAutoHideController::ForceShown(State nextState) {
    opacity_ = 1.0f;
    animFrom_ = 1.0f;
    state_ = nextState;
}

void FullscreenAutoHideController::SetOptions(const Options& options) {
    options_ = options;
    if (options_.idleTimeout.count() < 1) options_.idleTimeout = std::chrono::milliseconds(1);
    if (options_.fadeDuration.count() < 0) options_.fadeDuration = std::chrono::milliseconds(0);
    if (!options_.enabled || !Active()) {
        ForceShown(State::Disabled);
        return;
    }
    if (state_ == State::Disabled) {
        ForceShown(State::Visible);
        lastActivity_ = clock_();
    }
    if (options_.animation == HideAnimation::Instant) {
        if (state_ == State::Hiding) {
            opacity_ = 0.0f;
            state_ = State::Hidden;
        } else if (state_ == State::Showing) {
            opacity_ = 1.0f;
            state_ = State::Visible;
        }
    }
}

void FullscreenAutoHideController::OnEnterFullscreen() {
    fullscreen_ = true;
    hasMousePosition_ = false;
    if (Active()) {
        ForceShown(State::Visible);
        lastActivity_ = clock_();
    } else {
        ForceShown(State::Disabled);
    }
}

void FullscreenAutoHideController::OnExitFullscreen() {
    fullscreen_ = false;
    hasMousePosition_ = false;
    ForceShown(State::Disabled);
}

void FullscreenAutoHideController::OnFocusChanged(bool focused) {
    if (focused_ == focused) return;
    focused_ = focused;
    if (!focused) {
        hasMousePosition_ = false;
        ForceShown(State::Disabled);
        return;
    }
    if (Active()) {
        ForceShown(State::Visible);
        lastActivity_ = clock_();
        hasMousePosition_ = false;
    } else {
        ForceShown(State::Disabled);
    }
}

void FullscreenAutoHideController::OnWindowHidden() {
    if (!windowVisible_) return;
    windowVisible_ = false;
    hasMousePosition_ = false;
    ForceShown(State::Disabled);
}

void FullscreenAutoHideController::OnWindowShown() {
    if (windowVisible_) return;
    windowVisible_ = true;
    hasMousePosition_ = false;
    if (Active()) {
        ForceShown(State::Visible);
        lastActivity_ = clock_();
    } else {
        ForceShown(State::Disabled);
    }
}

void FullscreenAutoHideController::OnMouseMove(int x, int y) {
    if (!Active()) return;
    if (hasMousePosition_ && x == lastMouseX_ && y == lastMouseY_) return;
    hasMousePosition_ = true;
    lastMouseX_ = x;
    lastMouseY_ = y;
    Activity(clock_());
}

void FullscreenAutoHideController::OnMouseButton() {
    if (!Active()) return;
    Activity(clock_());
}

void FullscreenAutoHideController::OnMouseWheel() {
    if (!Active()) return;
    Activity(clock_());
}

void FullscreenAutoHideController::SetUiBusy(bool busy) {
    if (uiBusy_ == busy) return;
    uiBusy_ = busy;
    if (!Active()) return;
    ForceShown(State::Visible);
    lastActivity_ = clock_();
}

void FullscreenAutoHideController::Activity(TimePoint now) {
    lastActivity_ = now;
    if (state_ == State::Hiding || state_ == State::Hidden) {
        BeginShow(now);
    } else if (state_ != State::Disabled) {
        state_ = State::Visible;
        opacity_ = 1.0f;
    }
}

void FullscreenAutoHideController::BeginHide(TimePoint now) {
    if (options_.animation == HideAnimation::Instant) {
        opacity_ = 0.0f;
        state_ = State::Hidden;
        return;
    }
    animStart_ = now;
    animFrom_ = opacity_;
    state_ = State::Hiding;
}

void FullscreenAutoHideController::BeginShow(TimePoint now) {
    if (options_.animation == HideAnimation::Instant) {
        opacity_ = 1.0f;
        state_ = State::Visible;
        return;
    }
    animStart_ = now;
    animFrom_ = opacity_;
    state_ = State::Showing;
}

void FullscreenAutoHideController::Update() { UpdateAt(clock_()); }

void FullscreenAutoHideController::UpdateAt(TimePoint now) {
    if (!Active()) {
        if (state_ != State::Disabled || opacity_ != 1.0f) ForceShown(State::Disabled);
        return;
    }
    if (uiBusy_) {
        if (state_ != State::Visible) ForceShown(State::Visible);
        lastActivity_ = now;
        return;
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastActivity_);
    switch (state_) {
    case State::Disabled:
        ForceShown(State::Visible);
        lastActivity_ = now;
        break;
    case State::Visible:
        if (elapsed >= options_.idleTimeout) BeginHide(now);
        else state_ = State::Waiting;
        break;
    case State::Waiting:
        if (elapsed >= options_.idleTimeout) BeginHide(now);
        break;
    case State::Hiding: {
        const auto fadeMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - animStart_).count();
        const float total = float(options_.fadeDuration.count());
        if (fadeMs >= total) {
            opacity_ = 0.0f;
            state_ = State::Hidden;
        } else {
            const float t = total <= 0.0f ? 1.0f : float(fadeMs) / total;
            opacity_ = animFrom_ * (1.0f - ease(t));
        }
        break;
    }
    case State::Hidden:
        opacity_ = 0.0f;
        break;
    case State::Showing: {
        const auto fadeMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - animStart_).count();
        const float total = float(options_.fadeDuration.count());
        if (fadeMs >= total) {
            opacity_ = 1.0f;
            state_ = State::Visible;
        } else {
            const float t = total <= 0.0f ? 1.0f : float(fadeMs) / total;
            opacity_ = animFrom_ + (1.0f - animFrom_) * ease(t);
        }
        break;
    }
    }
}

bool FullscreenAutoHideController::CursorShouldHide() const {
    return Active() && CursorInScope() && (state_ == State::Hiding || state_ == State::Hidden);
}

bool FullscreenAutoHideController::ControlsInteractive() const {
    if (!Active() || !ControlsInScope()) return true;
    return state_ != State::Hiding && state_ != State::Hidden;
}

float FullscreenAutoHideController::ControlsOpacity() const {
    if (!Active() || !ControlsInScope()) return 1.0f;
    return opacity_;
}

std::chrono::milliseconds FullscreenAutoHideController::NextDeadlineIn() const {
    if (!Active() || uiBusy_) return std::chrono::milliseconds(500);
    if (state_ == State::Visible || state_ == State::Waiting) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(clock_() - lastActivity_);
        const auto remaining = options_.idleTimeout - elapsed;
        return remaining > std::chrono::milliseconds(0) ? remaining : std::chrono::milliseconds(1);
    }
    return std::chrono::milliseconds(500);
}

void FullscreenAutoHideController::Shutdown() {
    fullscreen_ = false;
    hasMousePosition_ = false;
    ForceShown(State::Disabled);
}

} // namespace music::autohide

#include "fullscreen_autohide.hpp"
#include <chrono>
#include <cmath>
#include <iostream>
#include <stdexcept>

using namespace music::autohide;

namespace {
void require(bool cond, const char* why) { if (!cond) throw std::runtime_error(why); }
bool near(float a, float b, float eps = 0.01f) { return std::fabs(a - b) <= eps; }

struct Fixture {
    using C = std::chrono::steady_clock;
    C::time_point now{};
    FullscreenAutoHideController ctrl{[this] { return now; }};
    Fixture() {
        now = C::time_point{} + std::chrono::seconds(100);
        ctrl.OnFocusChanged(true);
        ctrl.UpdateAt(now);
    }
    void advance(int ms) {
        now += std::chrono::milliseconds(ms);
        ctrl.UpdateAt(now);
    }
};
} // namespace

int main() try {
    // 1) Enter fullscreen, exact 3s threshold, 300ms fade, reverse during fade.
    {
        Fixture f;
        require(f.ctrl.state() == State::Disabled, "not fullscreen -> disabled");
        f.ctrl.OnEnterFullscreen();
        require(f.ctrl.state() == State::Visible, "enter fullscreen -> visible");
        require(near(f.ctrl.ControlsOpacity(), 1.f) && f.ctrl.ControlsInteractive(), "controls shown on enter");
        require(!f.ctrl.CursorShouldHide() && !f.ctrl.IsAnimating(), "cursor visible and no animation");
        f.advance(10);
        require(f.ctrl.state() == State::Waiting, "idle -> waiting");
        f.advance(2980);
        require(f.ctrl.state() == State::Waiting && near(f.ctrl.ControlsOpacity(), 1.f), "before 3s stays waiting");
        f.advance(10);
        require(f.ctrl.state() == State::Hiding, "3s -> hiding");
        require(f.ctrl.CursorShouldHide(), "cursor hides when hiding");
        require(!f.ctrl.ControlsInteractive(), "controls not interactive while hiding");
        require(f.ctrl.IsAnimating(), "hiding is animating");
        f.advance(150);
        const float mid = f.ctrl.ControlsOpacity();
        require(mid > 0.2f && mid < 0.8f, "mid fade opacity partial");
        require(f.ctrl.state() == State::Hiding, "still hiding at 150ms");
        // Reverse mid-fade via real mouse movement.
        f.ctrl.OnMouseMove(20, 30);
        require(f.ctrl.state() == State::Showing, "mouse move during hiding -> showing");
        require(f.ctrl.ControlsInteractive(), "interactive after wake");
        const float reverseStart = f.ctrl.ControlsOpacity();
        f.advance(50);
        require(f.ctrl.ControlsOpacity() > reverseStart, "opacity rises after reverse");
        f.advance(300);
        require(f.ctrl.state() == State::Visible && near(f.ctrl.ControlsOpacity(), 1.f), "fade-in completes");
        require(!f.ctrl.IsAnimating() && !f.ctrl.CursorShouldHide(), "animation ends visible");

        // 2) Hidden state + button/wheel wake.
        f.advance(3010);
        require(f.ctrl.state() == State::Hiding, "idle again starts hiding");
        f.advance(310);
        require(f.ctrl.state() == State::Hidden && near(f.ctrl.ControlsOpacity(), 0.f), "fade completed -> hidden");
        require(f.ctrl.CursorShouldHide() && !f.ctrl.ControlsInteractive(), "hidden disables controls");
        f.ctrl.OnMouseButton();
        require(f.ctrl.state() == State::Showing, "button wakes hidden");
        f.advance(310);
        require(f.ctrl.state() == State::Visible && near(f.ctrl.ControlsOpacity(), 1.f), "button show completes");
        f.advance(3010);
        f.advance(310);
        require(f.ctrl.state() == State::Hidden, "hidden again");
        f.ctrl.OnMouseWheel();
        require(f.ctrl.state() == State::Showing, "wheel wakes hidden");
    }

    // 3) Same-position mouse move / Update only do not reset idle timer.
    {
        Fixture f;
        f.ctrl.OnEnterFullscreen();
        f.ctrl.OnMouseMove(10, 10);
        f.advance(2000);
        f.ctrl.OnMouseMove(10, 10);
        f.advance(1010); // 3.01s since last effective activity
        require(f.ctrl.state() == State::Hiding, "same position does not reset idle");
        f.advance(400);
        require(f.ctrl.state() == State::Hidden, "hidden after same-position moves");
    }

    // 4) Exit fullscreen and focus/window visibility restore immediately.
    {
        Fixture f;
        f.ctrl.OnEnterFullscreen();
        f.advance(3010);
        require(f.ctrl.state() == State::Hiding, "hiding starts");
        f.ctrl.OnExitFullscreen();
        require(f.ctrl.state() == State::Disabled && near(f.ctrl.ControlsOpacity(), 1.f), "exit restores UI");
        require(!f.ctrl.CursorShouldHide() && f.ctrl.ControlsInteractive(), "exit restores cursor/input");

        f.ctrl.OnEnterFullscreen();
        f.advance(3020);
        f.advance(320);
        require(f.ctrl.state() == State::Hidden, "hidden");
        f.ctrl.OnFocusChanged(false);
        require(f.ctrl.state() == State::Disabled && near(f.ctrl.ControlsOpacity(), 1.f), "focus loss forces visible");
        require(!f.ctrl.CursorShouldHide(), "focus loss restores cursor");
        f.ctrl.OnFocusChanged(true);
        require(f.ctrl.state() == State::Visible && near(f.ctrl.ControlsOpacity(), 1.f), "focus regain shows UI");
        f.advance(3010);
        require(f.ctrl.state() == State::Hiding, "idle timing restarts after focus regain");

        f.ctrl.OnWindowHidden();
        require(f.ctrl.state() == State::Disabled && near(f.ctrl.ControlsOpacity(), 1.f), "window hidden restores");
        f.ctrl.OnWindowShown();
        require(f.ctrl.state() == State::Visible, "window shown reactivates");
    }

    // 5) Hide scope: controls-only and cursor-only behavior.
    {
        Fixture f;
        Options o;
        o.scope = HideScope::CursorOnly;
        f.ctrl.SetOptions(o);
        f.ctrl.OnEnterFullscreen();
        f.advance(3010);
        f.advance(320);
        require(f.ctrl.state() == State::Hidden, "cursor-only hidden");
        require(f.ctrl.CursorShouldHide(), "cursor-only hides cursor");
        require(near(f.ctrl.ControlsOpacity(), 1.f) && f.ctrl.ControlsInteractive(), "cursor-only keeps controls visible");
        Options o2;
        o2.scope = HideScope::ControlsOnly;
        f.ctrl.SetOptions(o2);
        require(!f.ctrl.CursorShouldHide(), "controls-only shows cursor");
        require(near(f.ctrl.ControlsOpacity(), 0.f) && !f.ctrl.ControlsInteractive(), "controls-only hides controls");
    }

    // 6) Instant animation mode and disabled auto-hide.
    {
        Fixture f;
        Options instant;
        instant.animation = HideAnimation::Instant;
        f.ctrl.SetOptions(instant);
        f.ctrl.OnEnterFullscreen();
        f.advance(3000);
        require(f.ctrl.state() == State::Hidden && near(f.ctrl.ControlsOpacity(), 0.f), "instant hide");
        f.ctrl.OnMouseMove(50, 60);
        require(f.ctrl.state() == State::Visible && near(f.ctrl.ControlsOpacity(), 1.f), "instant show");
        Options off;
        off.enabled = false;
        f.ctrl.SetOptions(off);
        require(f.ctrl.state() == State::Disabled && near(f.ctrl.ControlsOpacity(), 1.f), "disable option shows controls");
        f.advance(5000);
        require(f.ctrl.state() == State::Disabled && !f.ctrl.CursorShouldHide(), "disabled never hides");
        f.ctrl.Shutdown();
        require(f.ctrl.state() == State::Disabled, "shutdown disables");
    }

    // 7) Custom idle timeout (1s / 10s) and repeated safe updates.
    {
        Fixture f;
        Options o;
        o.idleTimeout = std::chrono::seconds(1);
        f.ctrl.SetOptions(o);
        f.ctrl.OnEnterFullscreen();
        f.advance(1000);
        require(f.ctrl.state() == State::Hiding, "1s timeout hides");
        f.advance(300);
        require(f.ctrl.state() == State::Hidden, "hidden after fade");
        f.advance(1000);
        require(f.ctrl.state() == State::Hidden && near(f.ctrl.ControlsOpacity(), 0.f), "repeated update stays hidden");
        Options slow;
        slow.idleTimeout = std::chrono::seconds(10);
        f.ctrl.SetOptions(slow);
        f.ctrl.OnExitFullscreen();
        f.ctrl.OnEnterFullscreen();
        f.advance(9000);
        require(f.ctrl.state() == State::Waiting, "10s timeout still waiting at 9s");
        f.advance(1000);
        require(f.ctrl.state() == State::Hiding, "10s timeout hides");
    }
    // 8) UI busy suspends hiding and resets the idle wait afterwards.
    {
        Fixture f;
        f.ctrl.OnEnterFullscreen();
        f.advance(10);
        const auto deadline = f.ctrl.NextDeadlineIn();
        require(deadline.count() > 2900 && deadline.count() <= 3000, "next deadline follows idle timeout");
        f.ctrl.SetUiBusy(true);
        f.advance(4000);
        require(f.ctrl.state() == State::Visible && near(f.ctrl.ControlsOpacity(), 1.f), "ui busy keeps controls visible");
        f.ctrl.SetUiBusy(false);
        f.advance(3000);
        require(f.ctrl.state() == State::Hiding, "hiding resumes after ui busy ends");
    }
    std::cout << "fullscreen_autohide: ok\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << "fullscreen_autohide test failed: " << e.what() << "\n";
    return 1;
}

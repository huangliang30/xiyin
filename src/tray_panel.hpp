#pragma once

#include <windows.h>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace music {

struct TrayPanelState {
    std::string title, artist;
    std::string coverKey;
    std::vector<std::uint8_t> coverRgba;
    unsigned coverW = 0, coverH = 0;
    unsigned accentRgb = 0xff7697;
    double volume = 0.7;
    bool hasTrack = false;
    bool playing = false;
    bool shuffle = false;
    int repeat = 0; // 0: off, 1: repeat all, 2: repeat one
    bool desktopLyrics = false, desktopLyricLocked = true;
    bool windowHidden = false;
    bool operator==(const TrayPanelState&) const = default;
};

struct TrayPanelAction {
    enum class Kind {
        None,
        Restore,
        Exit,
        TogglePlay,
        Prev,
        Next,
        CycleMode,
        SetVolume,
        ToggleDesktopLyrics,
        ToggleDesktopLyricsLock
    };
    Kind kind = Kind::None;
    double value = 0.0;
};

// Standalone layered dark-glass flyout matching the in-app play queue surface.
// Works whether the primary window is visible, minimized, or hidden in the tray.
class TrayPanel final {
public:
    explicit TrayPanel(HWND owner);
    ~TrayPanel();
    TrayPanel(const TrayPanel&) = delete;
    TrayPanel& operator=(const TrayPanel&) = delete;

    void open(POINT anchor, const TrayPanelState& state);
    void update(const TrayPanelState& state);
    void close();
    bool visible() const;
    TrayPanelAction takeAction();

private:
    friend bool TrayPanelOfflineTest(const wchar_t*);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

bool TrayPanelOfflineTest(const wchar_t* pngPath = nullptr);

} // namespace music

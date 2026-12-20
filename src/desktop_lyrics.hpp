#pragma once

#include <windows.h>
#include <memory>
#include <string>

namespace music {

struct DesktopLyricFrame {
    std::string current, next; // UTF-8; empty current hides the overlay
    unsigned accentRgb = 0xff7697;
    bool enabled = false, locked = true, playing = false;
    unsigned fontFamily=0, fontPercent=100;
    std::wstring systemFontFamily;
    bool operator==(const DesktopLyricFrame&) const = default;
};

enum class DesktopLyricAction { None, Lock, Close };

// Call from the UI thread, also while the primary window is minimized. The
// monitor hint is not a Win32 owner: minimizing it must not hide the lyrics.
class DesktopLyrics final {
public:
    explicit DesktopLyrics(HWND owner);
    ~DesktopLyrics();
    DesktopLyrics(const DesktopLyrics&) = delete;
    DesktopLyrics& operator=(const DesktopLyrics&) = delete;
    DesktopLyricAction update(const DesktopLyricFrame& frame);
private:
    friend bool DesktopLyricsOfflineTest(const wchar_t*);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// The test popup remains hidden. Optional PNG comes from the transparent
// in-memory drawing surface, not the desktop. No preferences are read or saved.
bool DesktopLyricsOfflineTest(const wchar_t* pngPath = nullptr);

} // namespace music

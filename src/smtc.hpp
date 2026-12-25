#pragma once
#include <windows.h>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace music {

// Private wake-up message posted by SMTC event callbacks (system threads).
// The main loop drains SmtcManager::takeCommand() and ignores the message itself.
inline constexpr UINT SmtcWakeMessage = WM_APP + 0x58;

enum class SmtcCommandKind : std::uint32_t { Play, Pause, Stop, Previous, Next, Seek };

struct SmtcCommand {
    SmtcCommandKind kind = SmtcCommandKind::Play;
    std::uint64_t serial = 0;   // track serial captured when the event fired
    double positionSeconds = 0; // Seek only
};

enum class SmtcPlayback : std::uint32_t { Stopped, Playing, Paused, Changing };

struct SmtcMetadata {
    std::wstring title, artist, album; // already normalized by the caller
    std::uint64_t serial = 0;
};

struct SmtcCapabilities {
    bool canPlay = false, canPause = false, canStop = false;
    bool canPrevious = false, canNext = false, canSeek = false;
    bool operator==(const SmtcCapabilities&) const = default;
};

// Opaque holder for a RandomAccessStreamReference (agile WinRT object).
struct SmtcThumbnail;

// Owned and used only by the UI thread. Event callbacks never touch the App:
// they enqueue a command and post SmtcWakeMessage to the window.
class SmtcManager final {
public:
    SmtcManager();
    ~SmtcManager();
    SmtcManager(const SmtcManager&) = delete;
    SmtcManager& operator=(const SmtcManager&) = delete;

    bool initialize(HWND hwnd); // UI thread; false means callers should use the legacy media keys
    void shutdown();            // UI thread; idempotent
    bool available() const noexcept;

    void setEnabled(bool enabled);
    void setMetadata(const SmtcMetadata& meta); // replaces text and clears the old thumbnail
    void clearMetadata(std::uint64_t serial);
    void setThumbnail(std::shared_ptr<const SmtcThumbnail> thumb, std::uint64_t serial);
    void setPlayback(SmtcPlayback state);
    void setCapabilities(const SmtcCapabilities& caps);
    void setTimeline(double positionSeconds, double durationSeconds, bool seekable);

    std::uint64_t serial() const noexcept;
    bool takeCommand(SmtcCommand& out); // UI thread only

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Worker thread (MTA) only: encode PNG bytes into an SMTC thumbnail holder.
std::shared_ptr<const SmtcThumbnail> makeSmtcThumbnailFromPng(std::vector<std::uint8_t> png);

// Worker threads (synchronous WIC): RGBA -> PNG; compressed image -> scaled RGBA.
bool encodePngRgba(const std::uint8_t* rgba, unsigned width, unsigned height,
                   std::vector<std::uint8_t>& png);
bool decodeImageRgba(const std::vector<std::uint8_t>& bytes, unsigned maxSide,
                     std::vector<std::uint8_t>& rgba, unsigned& width, unsigned& height);

// Pure helpers shared with the offline test.
SmtcPlayback mapSmtcPlayback(bool hasTrack, bool playing, bool buffering,
                             bool stopped, bool error);
bool smtcSeekAllowed(std::uint64_t eventSerial, std::uint64_t currentSerial, bool seekable);
bool smtcTimelineDue(std::int64_t nowMs, std::int64_t lastMs, bool dirty);
std::wstring smtcNormalizeTitle(const std::wstring& title);
std::wstring smtcNormalizeArtist(const std::wstring& artist);
std::wstring smtcNormalizeAlbum(const std::wstring& album);
// Same 800x800 variant the player page requests, so both paths share the disk cache entry.
std::string smtcPlaybackCoverUrl(const std::string& cover);

} // namespace music

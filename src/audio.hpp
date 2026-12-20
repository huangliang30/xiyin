#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace music {
enum class AudioState { Idle, Opening, Buffering, Playing, Paused, Ended, Error };

struct AudioStatus {
    AudioState state = AudioState::Idle;
    double position = 0.0, duration = 0.0; // seconds; 0 duration = not yet known
    float volume = 0.75f;
    bool seekable = false;
    bool fadingOut = false; // pause requested, engine still easing to silence
    double outputVolume = 0; // engine gain after balance and fades, not a VU meter
    std::string error; // display-safe, never includes the source URL
    std::uint64_t generation = 0;
    std::uint32_t errorCode = 0; // Raw HRESULT, never URL or metadata.
};

// Commands are asynchronous. open() and stop() invalidate every older event.
// All operations may be called from the UI without COM initialization.
class AudioPlayer final {
public:
    AudioPlayer();
    ~AudioPlayer();
    AudioPlayer(const AudioPlayer&) = delete;
    AudioPlayer& operator=(const AudioPlayer&) = delete;
    // QQ per-track loudness: dB gain and peak amplitude. (0,0) = unmeasured.
    std::uint64_t open(std::string urlOrPath, bool autoplay = true,
                       double gainDb = 0, double peak = 0,
                       double startPosition = 0.0);
    void play();
    void pause();
    void stop();
    void seek(double seconds); // also valid while opening; ignored on live streams
    void setVolume(float normalized); // 0..1
    void setPlaybackFade(bool enabled); // pause, resume and quit; stop() is immediate
    void setVolumeBalance(int mode); // 0 off, 1 quiet, 2 normal, 3 high
    // Round 4: while the host window is in the background, poll Media Engine
    // state less often (events still wake the worker immediately).
    void setBackground(bool on);
    // Auto-reset Win32 event signalled after each status update; valid until
    // the player is destroyed. May be null if CreateEventW failed.
    void* wakeEvent() const;
    [[nodiscard]] AudioStatus status() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace music

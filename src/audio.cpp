#include "audio.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mfapi.h>
#include <mfmediaengine.h>
#include <shlwapi.h>
#include <wrl.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace music {
namespace {
using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

std::wstring sourceUrl(const std::string& name) {
    if (name.empty() || name.size() > 65535 || name.find('\0') != std::string::npos)
        return {};
    std::wstring input(name.size(), L'\0');
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(),
        static_cast<int>(name.size()), input.data(), static_cast<int>(input.size()));
    if (!length) return {};
    input.resize(length);
    if (!_wcsnicmp(input.c_str(), L"https://", 8) ||
        !_wcsnicmp(input.c_str(), L"http://", 7)) return input;
    // Local paths are for user-selected files; never treat an arbitrary URI as a file.
    if (input.find(L"://") != std::wstring::npos ||
        input.starts_with(L"\\\\") || input.starts_with(L"//")) return {};
    std::wstring path(32768, L'\0');
    const auto n = GetFullPathNameW(input.c_str(), static_cast<DWORD>(path.size()),
        path.data(), nullptr);
    if (n == 0 || n >= path.size() || path.starts_with(L"\\\\")) return {};
    DWORD size = static_cast<DWORD>(n * 4 + 64);
    std::wstring url(size, L'\0');
    if (FAILED(UrlCreateFromPathW(path.c_str(), url.data(), &size, 0))) return {};
    url.resize(size);
    return url;
}

struct Notification {
    bool changed = false;
    bool failed = false;
    DWORD errorKind = 0;
    HRESULT code = S_OK;
};

struct Request {
    std::optional<std::string> source;
    std::optional<double> seek;
    std::optional<bool> play;
    Notification event;
    std::uint64_t generation = 0;
    float volume = 0.75f;
    bool stop = false;
    bool playbackFade = true;
    int balanceMode = 2;
    double gainDb = 0, peak = 0;
};

// Each generation gets a new Media Engine. This mailbox is shared with its
// callback; no callback holds a raw AudioPlayer pointer or touches the UI.
struct Mailbox {
    std::mutex mutex;
    std::condition_variable wake;
    AudioStatus status;
    Request pending;
    bool dirty = false;
    bool quit = false;
    bool playbackFade = true;
    int balanceMode = 2;
    bool background = false;
    HANDLE wakeEvent = nullptr;

    void signal() {
        dirty = true;
        wake.notify_one();
    }
};

class EngineNotify final
    : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<
          Microsoft::WRL::ClassicCom>, IMFMediaEngineNotify> {
public:
    EngineNotify(const std::shared_ptr<Mailbox>& box, std::uint64_t id)
        : box_(box), id_(id) {}

    HRESULT STDMETHODCALLTYPE EventNotify(DWORD type, DWORD_PTR p1, DWORD p2) override {
        if (type == MF_MEDIA_ENGINE_EVENT_NOTIFYSTABLESTATE) {
            if (p1) SetEvent(reinterpret_cast<HANDLE>(p1));
            return S_OK;
        }
        // Self-generated volume events would otherwise retrigger a fade
        // on every callback instead of its scheduled 8 ms worker cadence.
        if (type == MF_MEDIA_ENGINE_EVENT_VOLUMECHANGE) return S_OK;
        if (auto box = box_.lock()) {
            std::lock_guard lock(box->mutex);
            if (box->quit || box->status.generation != id_) return S_OK;
            auto& event = box->pending.event;
            event.changed = true;
            if (type == MF_MEDIA_ENGINE_EVENT_ERROR ||
                type == MF_MEDIA_ENGINE_EVENT_STREAMRENDERINGERROR) {
                event.failed = true;
                event.errorKind = type == MF_MEDIA_ENGINE_EVENT_ERROR ?
                    static_cast<DWORD>(p1) : 0;
                event.code = static_cast<HRESULT>(p2);
            }
            box->signal();
        }
        return S_OK;
    }
private:
    std::weak_ptr<Mailbox> box_;
    std::uint64_t id_;
};

const char* errorMessage(DWORD kind) {
    switch (kind) {
    case MF_MEDIA_ENGINE_ERR_NETWORK: return "网络中断，无法读取音频";
    case MF_MEDIA_ENGINE_ERR_DECODE: return "音频解码失败";
    case MF_MEDIA_ENGINE_ERR_SRC_NOT_SUPPORTED: return "音频地址不可用或格式不支持";
    case MF_MEDIA_ENGINE_ERR_ENCRYPTED: return "无法播放受保护的音频";
    default: return "播放失败，请检查音频输出设备";
    }
}

// Only the MTA worker owns these envelopes. Reversing a partial fade
// starts at its current gain; there is no delayed pause callback to cancel.
struct Envelope {
    double from = 1.0, to = 1.0;
    Clock::time_point start{};
    double ms = 0.0;
    bool active() const { return ms > 0; }
    void snap(double value) { from = to = value; ms = 0; }
    double sample(Clock::time_point now) {
        if (!active()) return to;
        const double t = std::chrono::duration<double, std::milli>(now-start).count() / ms;
        if (t >= 1) { snap(to); return to; }
        return from + (to-from) * (0.5 - 0.5 * std::cos(3.141592653589793 * t));
    }
    void target(double value, double duration, Clock::time_point now, bool scale = false) {
        if (to == value) return;
        from = sample(now);
        to = value;
        start = now;
        ms = duration * (scale ? std::abs(to-from) : 1.0);
    }
};

    // The provider supplies a signed dB adjustment and a linear peak. No measurements
// means unity, never a guessed per-song boost or a change to the UI slider.
double trackGain(double gainDb, double peak, int mode) {
    if (mode < 1 || mode > 3 || !std::isfinite(gainDb) || !std::isfinite(peak) ||
        std::abs(gainDb) > 60 || peak < 0 || (gainDb == 0 && peak == 0)) return 1.0;
    const double preamp = mode == 1 ? 1.0 : mode == 2 ? 4.0 : 7.0;
    const double factor = std::pow(10.0, (gainDb + preamp) / 20.0);
    return peak > 0 ? std::min(factor, 1.0 / peak) : factor;
}

struct Session {
    ComPtr<IMFMediaEngine> engine;
    AudioStatus status;
    bool wanted = false;
    std::string currentSource;
    bool initialSeekApplied = false;
    bool retriedAbort = false;
    std::optional<double> pendingSeek;
    Clock::time_point waitingSince{};
    Clock::time_point metadataSince{};
    Clock::time_point lastRanges{};

    Envelope fade, balance;
    int mode = 2;
    double gainDb = 0, peak = 0, applied = -1;

    bool ramping() const { return engine && (fade.active() || balance.active()); }
    HRESULT applyGain(Clock::time_point now) {
        const double level = std::clamp(status.volume * balance.sample(now), 0.0, 1.0) * fade.sample(now);
        if (level == applied) return S_OK;
        const auto hr = engine->SetVolume(level);
        if (SUCCEEDED(hr)) {
            applied = level;
            status.outputVolume = engine->GetVolume();
        }
        return hr;
    }
    void finish() {
        if (!engine || engine->IsPaused() || status.state != AudioState::Playing || applied <= 0) return;
        fade.target(0, 750, Clock::now(), true);
        while (fade.active()) {
            if (FAILED(applyGain(Clock::now()))) break;
            if (fade.active()) std::this_thread::sleep_for(8ms);
        }
    }

    ~Session() { close(); }
    void close() {
        if (engine) engine->Shutdown();
        engine.Reset();
        applied = -1;
        status.fadingOut = false;
        status.outputVolume = 0;
    }
    void fail(const char* reason, HRESULT hr = S_OK) {
        status.state = AudioState::Error;
        status.seekable = false;
        status.error = reason; status.errorCode = static_cast<std::uint32_t>(hr);
        if (FAILED(hr)) {
            char suffix[24];
            std::snprintf(suffix, sizeof(suffix), " (0x%08lX)", static_cast<unsigned long>(hr));
            status.error += suffix;
        }
        close();
    }
    void reset(std::uint64_t generation) {
        close();
        status = {};
        status.generation = generation;
        wanted = false;
        currentSource.clear();
        initialSeekApplied = false;
        retriedAbort = false;
        waitingSince = Clock::now();
        metadataSince = {};
        lastRanges = {};
        pendingSeek.reset();
    }
    HRESULT load(IMFMediaEngineClassFactory* factory, const std::shared_ptr<Mailbox>& box,
                 const std::string& source) {
        auto url = sourceUrl(source);
        if (url.empty()) return E_INVALIDARG;
        auto notify = Microsoft::WRL::Make<EngineNotify>(box, status.generation);
        if (!notify) return E_OUTOFMEMORY;
        ComPtr<IMFAttributes> attrs;
        HRESULT hr = MFCreateAttributes(&attrs, 1);
        if (SUCCEEDED(hr)) hr = attrs->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, notify.Get());
        if (SUCCEEDED(hr)) hr = factory->CreateInstance(MF_MEDIA_ENGINE_AUDIOONLY, attrs.Get(), &engine);
        if (SUCCEEDED(hr)) hr = applyGain(Clock::now());
        if (SUCCEEDED(hr)) hr = engine->SetPreload(MF_MEDIA_ENGINE_PRELOAD_AUTOMATIC);
        if (SUCCEEDED(hr)) {
            BSTR bstr = SysAllocStringLen(url.c_str(), static_cast<UINT>(url.size()));
            if (!bstr) return E_OUTOFMEMORY;
            hr = engine->SetSource(bstr);
            SysFreeString(bstr);
        }
        if (SUCCEEDED(hr)) hr = engine->Load();
        return hr;
    }
    void apply(const Request& request, const std::shared_ptr<Mailbox>& box,
               IMFMediaEngineClassFactory* factory, HRESULT startup) {
        if (status.generation != request.generation) reset(request.generation);
        if (request.stop) return;
        if (request.source) {
            status.state = AudioState::Opening;
            status.volume = request.volume;
            currentSource = *request.source;
            initialSeekApplied = false;
            retriedAbort = false;
            metadataSince = {};
            gainDb = request.gainDb;
            peak = request.peak;
            mode = request.balanceMode;
            balance.snap(trackGain(gainDb,peak,mode));
            // Keep the beginning of a new track intact. Resuming from a
            // saved position or paused load starts at silence instead.
            const bool resume = request.playbackFade && request.seek.value_or(0) > 0;
            fade.snap(request.play.value_or(false) && !resume ? 1.0 : 0.0);
            if (request.seek && *request.seek > 0) status.position = *request.seek;
            if (FAILED(startup)) return fail("Windows 媒体组件不可用", startup);
            const auto hr = load(factory, box, *request.source);
            if (FAILED(hr)) return fail("无法打开音频", hr);
        }
        if (!engine) return;
        if (request.event.failed) {
            // Media Foundation's HTTP byte stream can raise E_ABORT when an
            // initial resume seek interrupts the probe read on a CDN stream.
            // Retry once cleanly before surfacing an error to the UI.
            if (request.event.code == E_ABORT && !retriedAbort && !currentSource.empty() &&
                status.state != AudioState::Playing) {
                retriedAbort = true;
                if (initialSeekApplied) pendingSeek.reset();
                initialSeekApplied = false;
                metadataSince = {};
                waitingSince = Clock::now();
                close();
                if (SUCCEEDED(load(factory, box, currentSource))) {
                    status.state = AudioState::Opening;
                    return;
                }
            }
            return fail(errorMessage(request.event.errorKind), request.event.code);
        }
        status.volume = request.volume;
        if (mode != request.balanceMode) {
            mode = request.balanceMode;
            balance.target(trackGain(gainDb,peak,mode), 200, Clock::now());
        }
        // A long pause must not consume the timeout budget for the next
        // resume or seek. Only consecutive load/buffering time counts.
        if (status.state != AudioState::Opening && status.state != AudioState::Buffering)
            waitingSince = Clock::now();
        if (request.play) {
            wanted = *request.play;
            if (wanted && engine->IsEnded()) pendingSeek = 0;
        }
        if (request.seek) pendingSeek = request.seek;

        const auto ready = engine->GetReadyState();
        const auto now = Clock::now();
        if (ready >= MF_MEDIA_ENGINE_READY_HAVE_METADATA) {
            if (metadataSince == Clock::time_point{}) metadataSince = now;
            auto d = engine->GetDuration();
            if (std::isfinite(d) && d > 0) status.duration = d;
            if (request.event.changed || pendingSeek || now - lastRanges >= 1s) {
                lastRanges = now;
                ComPtr<IMFMediaTimeRange> ranges;
                status.seekable = status.duration > 0 &&
                    SUCCEEDED(engine->GetSeekable(&ranges)) && ranges && ranges->GetLength() > 0;
            }
            // Wait for HAVE_CURRENT_DATA (or a brief grace period at HAVE_METADATA)
            // before issuing an initial seek while still paused, avoiding E_ABORT
            // from interrupting the initial HTTP probe read mid-header.
            const bool readyToSeek = ready >= MF_MEDIA_ENGINE_READY_HAVE_CURRENT_DATA ||
                (now - metadataSince >= 400ms);
            if (pendingSeek && status.seekable && readyToSeek) {
                const auto pos = std::clamp(*pendingSeek, 0.0, status.duration);
                pendingSeek.reset();
                if (status.state == AudioState::Opening) initialSeekApplied = true;
                if (FAILED(engine->SetCurrentTime(pos))) status.seekable = false;
            } else if (!status.seekable && ready >= MF_MEDIA_ENGINE_READY_HAVE_CURRENT_DATA) {
                pendingSeek.reset();
            }
        }
        if (engine->IsEnded() && !engine->IsSeeking() && !request.seek &&
            !request.play.value_or(false)) {
            // A pause in the last part of a track must not auto-advance.
            status.state = (wanted || status.state == AudioState::Ended) ? AudioState::Ended : AudioState::Paused;
            wanted = false;
            status.fadingOut = false;
            fade.snap(0);
            balance.snap(balance.to);
            (void)applyGain(now);
            if (status.duration > 0) status.position = status.duration;
            return;
        }
        // Delay Pause until the last fade-out step. A new Play reverses it
        // immediately. A seek during pause must not leak audio at the new point.
        const bool canFadeOut = status.state == AudioState::Playing && !engine->IsPaused() &&
            !request.seek && status.volume > 0 && ready >= MF_MEDIA_ENGINE_READY_HAVE_FUTURE_DATA;
        if (!request.playbackFade) fade.snap(wanted ? 1.0 : 0.0);
        else if (!wanted) {
            if (canFadeOut) fade.target(0, 750, now, true);
            else fade.snap(0);
        } else if (ready >= MF_MEDIA_ENGINE_READY_HAVE_FUTURE_DATA || status.fadingOut) {
            fade.target(1, 500, now, true);
        }
        if (auto hr = applyGain(now); FAILED(hr)) return fail("无法调整音量", hr);
        status.fadingOut = !wanted && fade.active();
        // Never hold the mailbox lock across an engine call; MF invokes
        // EventNotify on a separate work queue, including during Shutdown.
        // Do not start playback before an initial resume seek finishes, or MF's
        // HTTP byte stream can abort with E_ABORT when switching byte ranges.
        const bool deferPlayForSeek = pendingSeek.has_value() ||
            (initialSeekApplied && status.state == AudioState::Opening && engine->IsSeeking());
        if (wanted && !deferPlayForSeek && engine->IsPaused()) {
            {
                std::lock_guard lock(box->mutex);
                if (box->quit || box->status.generation != request.generation ||
                    box->pending.play == false) return;
            }
            if (auto hr = engine->Play(); FAILED(hr)) return fail("无法开始播放", hr);
        } else if (!wanted && !status.fadingOut && !engine->IsPaused()) {
            if (auto hr = engine->Pause(); FAILED(hr)) return fail("无法暂停音频", hr);
        }
        const auto position = engine->GetCurrentTime();
        if (pendingSeek && status.state == AudioState::Opening) status.position = *pendingSeek;
        else if (std::isfinite(position) && position >= 0) status.position = position;
        if (ready < MF_MEDIA_ENGINE_READY_HAVE_METADATA) status.state = AudioState::Opening;
        else if (!wanted && !status.fadingOut) status.state = AudioState::Paused;
        else if (engine->IsSeeking() || ready < MF_MEDIA_ENGINE_READY_HAVE_FUTURE_DATA ||
                 engine->IsPaused()) status.state = AudioState::Buffering;
        else status.state = AudioState::Playing;
        if (status.state == AudioState::Opening || status.state == AudioState::Buffering) {
            if (now - waitingSince > 25s) fail("等待音频超时，请重试");
        }
    }
};

void run(std::shared_ptr<Mailbox> box) {
    const auto com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const auto mf = SUCCEEDED(com) ? MFStartup(MF_VERSION) : com;
    {
        ComPtr<IMFMediaEngineClassFactory> factory;
        auto startup = SUCCEEDED(mf) ? CoCreateInstance(CLSID_MFMediaEngineClassFactory,
            nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)) : mf;
        Session session;
        for (;;) {
            Request next;
            {
                std::unique_lock lock(box->mutex);
                const auto active = session.status.state == AudioState::Playing ||
                    session.status.state == AudioState::Opening ||
                    session.status.state == AudioState::Buffering;
                if (active || session.ramping()) {
                    // Foreground progress needs the 30ms cadence; a hidden
                    // player only needs state changes (Ended/Error/buffering),
                    // which EngineNotify signals immediately. Keep a bounded
                    // fallback in case an engine event is missed.
                    auto waitMs = session.ramping() ? 8ms : 30ms;
                    if (!session.ramping() && box->background)
                        waitMs = session.status.state == AudioState::Playing ? 500ms : 250ms;
                    box->wake.wait_for(lock, waitMs, [&] { return box->quit || box->dirty; });
                }
                else box->wake.wait(lock, [&] { return box->quit || box->dirty; });
                if (box->quit) {
                    const bool fade = box->playbackFade && box->status.volume > 0 &&
                        session.status.generation == box->status.generation && !box->pending.stop;
                    lock.unlock();
                    if (fade) session.finish();
                    break;
                }
                next = std::exchange(box->pending, Request{});
                next.generation = box->status.generation;
                next.volume = box->status.volume;
                next.playbackFade = box->playbackFade;
                next.balanceMode = box->balanceMode;
                box->dirty = false;
            }
            session.apply(next, box, factory.Get(), startup);
            std::lock_guard lock(box->mutex);
            if (box->status.generation == next.generation) {
                const float volume = box->status.volume;
                box->status = session.status;
                box->status.volume = volume;
            }
            if (box->wakeEvent) SetEvent(box->wakeEvent);
        }
    }
    if (SUCCEEDED(mf)) MFShutdown();
    if (SUCCEEDED(com)) CoUninitialize();
}
} // namespace

struct AudioPlayer::Impl {
    std::shared_ptr<Mailbox> box = std::make_shared<Mailbox>();
    std::thread worker;
    Impl() {
        box->wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        worker = std::thread(run, box);
    }
    ~Impl() {
        {
            std::lock_guard lock(box->mutex);
            box->quit = true;
            box->signal();
        }
        worker.join();
        if (box->wakeEvent) CloseHandle(box->wakeEvent);
    }
    std::uint64_t replace(std::optional<std::string> source, bool autoplay, double gainDb = 0, double peak = 0, double startPosition = 0.0) {
        std::lock_guard lock(box->mutex);
        const auto id = box->status.generation + 1;
        const float volume = box->status.volume;
        box->status = {};
        box->status.generation = id;
        box->status.volume = volume;
        box->status.state = source ? AudioState::Opening : AudioState::Idle;
        box->pending = {};
        box->pending.stop = !source;
        box->pending.source = std::move(source);
        box->pending.play = autoplay;
        if (box->pending.source && std::isfinite(startPosition) && startPosition > 0.0) {
            box->pending.seek = startPosition;
            box->status.position = startPosition;
        }
        box->pending.gainDb = gainDb;
        box->pending.peak = peak;
        box->signal();
        return id;
    }
    void setPlaying(bool play) {
        std::lock_guard lock(box->mutex);
        box->pending.play = play;
        box->signal();
    }
    void setBackground(bool on) {
        std::lock_guard lock(box->mutex);
        if (box->background == on) return;
        box->background = on;
        box->signal();
    }
};

AudioPlayer::AudioPlayer() : impl_(std::make_unique<Impl>()) {}
AudioPlayer::~AudioPlayer() = default;
std::uint64_t AudioPlayer::open(std::string source, bool autoplay, double gainDb, double peak, double startPosition) {
    return impl_->replace(std::move(source), autoplay, gainDb, peak, startPosition);
}
void AudioPlayer::play() { impl_->setPlaying(true); }
void AudioPlayer::pause() { impl_->setPlaying(false); }
void AudioPlayer::stop() { impl_->replace(std::nullopt, false); }
void AudioPlayer::seek(double seconds) {
    if (!std::isfinite(seconds)) return;
    auto& box = *impl_->box;
    std::lock_guard lock(box.mutex);
    box.pending.seek = std::max(0.0, seconds);
    box.signal();
}
void AudioPlayer::setVolume(float normalized) {
    if (!std::isfinite(normalized)) return;
    auto& box = *impl_->box;
    std::lock_guard lock(box.mutex);
    box.status.volume = std::clamp(normalized, 0.0f, 1.0f);
    box.signal();
}
void AudioPlayer::setPlaybackFade(bool enabled) {
    auto& box = *impl_->box;
    std::lock_guard lock(box.mutex);
    box.playbackFade = enabled;
    box.signal();
}
void AudioPlayer::setVolumeBalance(int mode) {
    auto& box = *impl_->box;
    std::lock_guard lock(box.mutex);
    box.balanceMode = std::clamp(mode, 0, 3);
    box.signal();
}
void AudioPlayer::setBackground(bool on) { impl_->setBackground(on); }
void* AudioPlayer::wakeEvent() const { return impl_->box->wakeEvent; }
AudioStatus AudioPlayer::status() const {
    auto& box = *impl_->box;
    std::lock_guard lock(box.mutex);
    return box.status;
}
} // namespace music

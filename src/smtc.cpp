#include "smtc.hpp"
#include "diag.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <roapi.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <SystemMediaTransportControlsInterop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Media.h>
#include <winrt/Windows.Storage.Streams.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace music {

// Opaque holder declared in smtc.hpp. Agile WinRT object created on an MTA worker.
struct SmtcThumbnail {
    winrt::Windows::Storage::Streams::RandomAccessStreamReference ref{nullptr};
};

namespace {

using Microsoft::WRL::ComPtr;
using winrt::Windows::Media::MediaPlaybackStatus;
using winrt::Windows::Media::MediaPlaybackType;
using winrt::Windows::Media::PlaybackPositionChangeRequestedEventArgs;
using winrt::Windows::Media::SystemMediaTransportControls;
using winrt::Windows::Media::SystemMediaTransportControlsButton;
using winrt::Windows::Media::SystemMediaTransportControlsButtonPressedEventArgs;
using winrt::Windows::Media::SystemMediaTransportControlsTimelineProperties;
using winrt::Windows::Storage::Streams::DataWriter;
using winrt::Windows::Storage::Streams::InMemoryRandomAccessStream;
using winrt::Windows::Storage::Streams::RandomAccessStreamReference;

struct CommandQueue {
    std::mutex mutex;
    std::deque<SmtcCommand> commands;
    std::atomic<HWND> hwnd{nullptr};
    std::atomic<std::uint64_t> serial{0};
};

// Called from system event threads: no App, no audio, no WinRT objects touched.
void enqueue(const std::shared_ptr<CommandQueue>& q, SmtcCommandKind kind, double position = 0.0) {
    if (!q || !q->hwnd.load(std::memory_order_acquire)) return;
    SmtcCommand command;
    command.kind = kind;
    command.serial = q->serial.load(std::memory_order_acquire);
    command.positionSeconds = position;
    {
        std::lock_guard lock(q->mutex);
        if (q->commands.size() >= 32) q->commands.pop_front();
        q->commands.push_back(command);
    }
    if (HWND hwnd = q->hwnd.load(std::memory_order_acquire)) PostMessageW(hwnd, SmtcWakeMessage, 0, 0);
}

winrt::Windows::Foundation::TimeSpan toTimeSpan(double seconds) {
    if (!std::isfinite(seconds) || seconds <= 0.0) return winrt::Windows::Foundation::TimeSpan{};
    return std::chrono::duration_cast<winrt::Windows::Foundation::TimeSpan>(
        std::chrono::duration<double>(seconds));
}

winrt::hstring hstr(const std::wstring& text) {
    return winrt::hstring(text.c_str(), static_cast<std::uint32_t>(text.size()));
}

} // namespace

struct SmtcManager::Impl {
    std::shared_ptr<CommandQueue> queue = std::make_shared<CommandQueue>();
    SystemMediaTransportControls smtc{nullptr};
    winrt::event_token buttonToken{};
    winrt::event_token positionToken{};
    bool buttonRegistered = false;
    bool positionRegistered = false;
    bool available = false;
    bool enabled = false;
    int lastPlayback = -1;
    SmtcCapabilities lastCaps{};
    bool capsValid = false;
    double lastTimelinePos = -1.0;
    double lastTimelineDur = -1.0;
    bool lastTimelineSeekable = false;
    bool timelineValid = false;
    std::shared_ptr<const SmtcThumbnail> lastThumb;
};

SmtcManager::SmtcManager() : impl_(std::make_unique<Impl>()) {}
SmtcManager::~SmtcManager() { shutdown(); }

bool SmtcManager::initialize(HWND hwnd) {
    if (!impl_) return false;
    if (impl_->available) return true;
    if (!hwnd || !IsWindow(hwnd)) return false;
    try {
        ComPtr<ISystemMediaTransportControlsInterop> interop;
        winrt::hstring className(L"Windows.Media.SystemMediaTransportControls");
        HRESULT hr = RoGetActivationFactory(reinterpret_cast<HSTRING>(winrt::get_abi(className)),
                                           IID_PPV_ARGS(interop.GetAddressOf()));
        if (FAILED(hr) || !interop) {
            diag::log("smtc_init_fail", static_cast<std::int64_t>(hr), 1, 0);
            return false;
        }
        SystemMediaTransportControls smtc{nullptr};
        hr = interop->GetForWindow(hwnd, winrt::guid_of<SystemMediaTransportControls>(), winrt::put_abi(smtc));
        if (FAILED(hr) || !smtc) {
            diag::log("smtc_init_fail", static_cast<std::int64_t>(hr), 2, 0);
            return false;
        }
        impl_->smtc = smtc;
        const std::weak_ptr<CommandQueue> weak = impl_->queue;
        impl_->buttonToken = smtc.ButtonPressed(
            [weak](SystemMediaTransportControls const&, SystemMediaTransportControlsButtonPressedEventArgs const& args) {
                SmtcCommandKind kind;
                switch (args.Button()) {
                case SystemMediaTransportControlsButton::Play: kind = SmtcCommandKind::Play; break;
                case SystemMediaTransportControlsButton::Pause: kind = SmtcCommandKind::Pause; break;
                case SystemMediaTransportControlsButton::Stop: kind = SmtcCommandKind::Stop; break;
                case SystemMediaTransportControlsButton::Next: kind = SmtcCommandKind::Next; break;
                case SystemMediaTransportControlsButton::Previous: kind = SmtcCommandKind::Previous; break;
                default: return;
                }
                if (auto q = weak.lock()) enqueue(q, kind);
            });
        impl_->buttonRegistered = true;
        impl_->positionToken = smtc.PlaybackPositionChangeRequested(
            [weak](SystemMediaTransportControls const&, PlaybackPositionChangeRequestedEventArgs const& args) {
                const double seconds = static_cast<double>(args.RequestedPlaybackPosition().count()) / 10000000.0;
                if (auto q = weak.lock()) enqueue(q, SmtcCommandKind::Seek, seconds);
            });
        impl_->positionRegistered = true;
        smtc.IsEnabled(true);
        smtc.IsPlayEnabled(true);
        smtc.IsPauseEnabled(true);
        smtc.IsStopEnabled(false);
        smtc.IsNextEnabled(false);
        smtc.IsPreviousEnabled(false);
        smtc.PlaybackStatus(MediaPlaybackStatus::Stopped);
        auto updater = smtc.DisplayUpdater();
        updater.AppMediaId(L"戏音");
        updater.Type(MediaPlaybackType::Music);
        updater.Update();
        impl_->queue->hwnd.store(hwnd, std::memory_order_release);
        impl_->available = true;
        impl_->enabled = true;
        diag::log("smtc_init", 1, 0, 0);
        return true;
    } catch (const winrt::hresult_error& e) {
        diag::log("smtc_init_fail", static_cast<std::int64_t>(e.code().value), 3, 0);
    } catch (...) {
        diag::log("smtc_init_fail", 0, 4, 0);
    }
    shutdown();
    return false;
}

void SmtcManager::shutdown() {
    if (!impl_) return;
    if (impl_->smtc) {
        try {
            if (impl_->buttonRegistered) impl_->smtc.ButtonPressed(impl_->buttonToken);
            if (impl_->positionRegistered) impl_->smtc.PlaybackPositionChangeRequested(impl_->positionToken);
            impl_->smtc.IsEnabled(false);
            auto updater = impl_->smtc.DisplayUpdater();
            updater.ClearAll();
            updater.Update();
        } catch (...) {}
    }
    impl_->buttonRegistered = false;
    impl_->positionRegistered = false;
    impl_->smtc = nullptr;
    impl_->available = false;
    impl_->enabled = false;
    impl_->lastPlayback = -1;
    impl_->capsValid = false;
    impl_->timelineValid = false;
    impl_->lastThumb.reset();
    impl_->queue->hwnd.store(nullptr, std::memory_order_release);
    {
        std::lock_guard lock(impl_->queue->mutex);
        impl_->queue->commands.clear();
    }
}

bool SmtcManager::available() const noexcept { return impl_ && impl_->available; }

void SmtcManager::setEnabled(bool enabled) {
    if (!impl_ || !impl_->smtc) return;
    try {
        impl_->smtc.IsEnabled(enabled);
        impl_->enabled = enabled;
        if (!enabled) {
            auto updater = impl_->smtc.DisplayUpdater();
            updater.ClearAll();
            updater.Update();
            impl_->lastThumb.reset();
            impl_->timelineValid = false;
        }
    } catch (...) {}
}

void SmtcManager::setMetadata(const SmtcMetadata& meta) {
    if (!impl_) return;
    impl_->queue->serial.store(meta.serial, std::memory_order_release);
    if (!impl_->smtc || !impl_->enabled) return;
    try {
        auto updater = impl_->smtc.DisplayUpdater();
        updater.ClearAll();
        updater.AppMediaId(L"戏音");
        updater.Type(MediaPlaybackType::Music);
        auto music = updater.MusicProperties();
        music.Title(hstr(meta.title));
        music.Artist(hstr(meta.artist));
        music.AlbumArtist(hstr(meta.artist));
        music.AlbumTitle(hstr(meta.album));
        updater.Thumbnail(RandomAccessStreamReference{nullptr});
        updater.Update();
        impl_->lastThumb.reset();
        impl_->timelineValid = false;
        impl_->capsValid = false;
    } catch (...) {
        diag::log("smtc_meta_fail", 0, 0, 0);
    }
}

void SmtcManager::clearMetadata(std::uint64_t serial) {
    if (!impl_) return;
    impl_->queue->serial.store(serial, std::memory_order_release);
    if (!impl_->smtc || !impl_->enabled) return;
    try {
        auto updater = impl_->smtc.DisplayUpdater();
        updater.ClearAll();
        updater.Update();
        impl_->lastThumb.reset();
        impl_->timelineValid = false;
        impl_->capsValid = false;
    } catch (...) {}
}

void SmtcManager::setThumbnail(std::shared_ptr<const SmtcThumbnail> thumb, std::uint64_t serial) {
    if (!impl_ || !impl_->smtc || !impl_->enabled) return;
    if (serial != impl_->queue->serial.load(std::memory_order_acquire)) return;
    try {
        auto updater = impl_->smtc.DisplayUpdater();
        updater.Thumbnail(thumb ? thumb->ref : RandomAccessStreamReference{nullptr});
        updater.Update();
        impl_->lastThumb = std::move(thumb);
    } catch (...) {
        diag::log("smtc_thumb_fail", 0, 0, 0);
    }
}

void SmtcManager::setPlayback(SmtcPlayback state) {
    if (!impl_ || !impl_->smtc || !impl_->enabled) return;
    const int value = static_cast<int>(state);
    if (value == impl_->lastPlayback) return;
    MediaPlaybackStatus status = MediaPlaybackStatus::Stopped;
    switch (state) {
    case SmtcPlayback::Stopped: status = MediaPlaybackStatus::Stopped; break;
    case SmtcPlayback::Playing: status = MediaPlaybackStatus::Playing; break;
    case SmtcPlayback::Paused: status = MediaPlaybackStatus::Paused; break;
    case SmtcPlayback::Changing: status = MediaPlaybackStatus::Changing; break;
    }
    try {
        impl_->smtc.PlaybackStatus(status);
        impl_->lastPlayback = value;
    } catch (...) {}
}

void SmtcManager::setCapabilities(const SmtcCapabilities& caps) {
    if (!impl_ || !impl_->smtc || !impl_->enabled) return;
    if (impl_->capsValid && impl_->lastCaps == caps) return;
    try {
        impl_->smtc.IsPlayEnabled(caps.canPlay);
        impl_->smtc.IsPauseEnabled(caps.canPause);
        impl_->smtc.IsStopEnabled(caps.canStop);
        impl_->smtc.IsNextEnabled(caps.canNext);
        impl_->smtc.IsPreviousEnabled(caps.canPrevious);
        impl_->lastCaps = caps;
        impl_->capsValid = true;
    } catch (...) {}
}

void SmtcManager::setTimeline(double positionSeconds, double durationSeconds, bool seekable) {
    if (!impl_ || !impl_->smtc || !impl_->enabled) return;
    double dur = (std::isfinite(durationSeconds) && durationSeconds > 0.0) ? durationSeconds : 0.0;
    double pos = (std::isfinite(positionSeconds) && positionSeconds > 0.0) ? positionSeconds : 0.0;
    if (dur <= 0.0) pos = 0.0;
    else if (pos > dur) pos = dur;
    const bool canSeek = seekable && dur > 0.0;
    if (impl_->timelineValid && std::fabs(pos - impl_->lastTimelinePos) < 0.05 &&
        dur == impl_->lastTimelineDur && canSeek == impl_->lastTimelineSeekable) return;
    try {
        SystemMediaTransportControlsTimelineProperties props;
        const winrt::Windows::Foundation::TimeSpan start{};
        const auto end = toTimeSpan(dur);
        const auto position = toTimeSpan(pos);
        props.StartTime(start);
        props.EndTime(end);
        props.Position(position);
        props.MinSeekTime(canSeek ? start : position);
        props.MaxSeekTime(canSeek ? end : position);
        impl_->smtc.UpdateTimelineProperties(props);
        impl_->lastTimelinePos = pos;
        impl_->lastTimelineDur = dur;
        impl_->lastTimelineSeekable = canSeek;
        impl_->timelineValid = true;
    } catch (...) {}
}

std::uint64_t SmtcManager::serial() const noexcept {
    return impl_ ? impl_->queue->serial.load(std::memory_order_acquire) : 0;
}

bool SmtcManager::takeCommand(SmtcCommand& out) {
    if (!impl_) return false;
    std::lock_guard lock(impl_->queue->mutex);
    if (impl_->queue->commands.empty()) return false;
    out = impl_->queue->commands.front();
    impl_->queue->commands.pop_front();
    return true;
}

std::shared_ptr<const SmtcThumbnail> makeSmtcThumbnailFromPng(std::vector<std::uint8_t> png) {
    if (png.empty()) return nullptr;
    try {
        InMemoryRandomAccessStream stream;
        DataWriter writer(stream.GetOutputStreamAt(0));
        writer.WriteBytes(png);
        writer.StoreAsync().get();
        writer.FlushAsync().get();
        stream.Seek(0);
        auto ref = RandomAccessStreamReference::CreateFromStream(stream);
        auto thumb = std::make_shared<SmtcThumbnail>();
        thumb->ref = ref;
        return thumb;
    } catch (...) {
        return nullptr;
    }
}

bool encodePngRgba(const std::uint8_t* rgba, unsigned width, unsigned height,
                   std::vector<std::uint8_t>& png) {
    png.clear();
    if (!rgba || !width || !height || std::uint64_t(width) * height > 32000000ull) return false;
    ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&factory)))) return false;
    ComPtr<IStream> stream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream))) return false;
    ComPtr<IWICBitmapEncoder> encoder;
    if (FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder))) return false;
    if (FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache))) return false;
    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(encoder->CreateNewFrame(&frame, nullptr))) return false;
    if (FAILED(frame->Initialize(nullptr))) return false;
    if (FAILED(frame->SetSize(width, height))) return false;
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppRGBA;
    if (FAILED(frame->SetPixelFormat(&format))) return false;
    const std::uint8_t* pixels = rgba;
    UINT stride = width * 4;
    std::vector<std::uint8_t> converted;
    if (!IsEqualGUID(format, GUID_WICPixelFormat32bppRGBA)) {
        UINT bytesPerPixel = 0;
        if (IsEqualGUID(format, GUID_WICPixelFormat32bppBGRA) || IsEqualGUID(format, GUID_WICPixelFormat32bppRGBA))
            bytesPerPixel = 4;
        else if (IsEqualGUID(format, GUID_WICPixelFormat24bppBGR) || IsEqualGUID(format, GUID_WICPixelFormat24bppRGB))
            bytesPerPixel = 3;
        else return false;
        ComPtr<IWICBitmap> bitmap;
        if (FAILED(factory->CreateBitmapFromMemory(width, height, GUID_WICPixelFormat32bppRGBA, width * 4,
                width * height * 4, const_cast<BYTE*>(rgba), &bitmap))) return false;
        ComPtr<IWICFormatConverter> converter;
        if (FAILED(factory->CreateFormatConverter(&converter)) ||
            FAILED(converter->Initialize(bitmap.Get(), format, WICBitmapDitherTypeNone, nullptr, 0,
                                         WICBitmapPaletteTypeCustom))) return false;
        converted.resize(static_cast<size_t>(width) * height * bytesPerPixel);
        if (FAILED(converter->CopyPixels(nullptr, width * bytesPerPixel,
                                         static_cast<UINT>(converted.size()), converted.data()))) return false;
        pixels = converted.data();
        stride = width * bytesPerPixel;
    }
    if (FAILED(frame->WritePixels(height, stride, static_cast<UINT>(static_cast<size_t>(stride) * height),
                                  const_cast<BYTE*>(pixels)))) return false;
    if (FAILED(frame->Commit())) return false;
    if (FAILED(encoder->Commit())) return false;
    STATSTG stat{};
    if (FAILED(stream->Stat(&stat, STATFLAG_NONAME))) return false;
    if (stat.cbSize.HighPart || !stat.cbSize.LowPart || stat.cbSize.LowPart > (64u << 20)) return false;
    const ULONG size = stat.cbSize.LowPart;
    LARGE_INTEGER zero{};
    if (FAILED(stream->Seek(zero, STREAM_SEEK_SET, nullptr))) return false;
    png.resize(size);
    ULONG read = 0;
    if (FAILED(stream->Read(png.data(), size, &read)) || read != size) {
        png.clear();
        return false;
    }
    return true;
}

bool decodeImageRgba(const std::vector<std::uint8_t>& bytes, unsigned maxSide,
                     std::vector<std::uint8_t>& rgba, unsigned& width, unsigned& height) {
    rgba.clear();
    width = 0;
    height = 0;
    if (bytes.empty() || bytes.size() > (4u << 20) || !maxSide) return false;
    ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&factory)))) return false;
    ComPtr<IWICStream> stream;
    if (FAILED(factory->CreateStream(&stream))) return false;
    if (FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(bytes.data()),
                                            static_cast<DWORD>(bytes.size())))) return false;
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand,
                                                &decoder))) return false;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) return false;
    UINT w = 0, h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || !w || !h || w > 4000 || h > 4000 ||
        std::uint64_t(w) * h > 32000000ull) return false;
    ComPtr<IWICBitmapSource> source = frame;
    if (w > maxSide || h > maxSide) {
        const double z = double(maxSide) / double(std::max(w, h));
        w = std::max(1u, static_cast<UINT>(w * z));
        h = std::max(1u, static_cast<UINT>(h * z));
        ComPtr<IWICBitmapScaler> scaler;
        if (FAILED(factory->CreateBitmapScaler(&scaler)) ||
            FAILED(scaler->Initialize(frame.Get(), w, h, WICBitmapInterpolationModeFant))) return false;
        source = scaler;
    }
    ComPtr<IWICFormatConverter> converter;
    if (FAILED(factory->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(source.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone,
                                     nullptr, 0, WICBitmapPaletteTypeCustom))) return false;
    rgba.resize(static_cast<size_t>(w) * h * 4);
    if (FAILED(converter->CopyPixels(nullptr, w * 4, static_cast<UINT>(rgba.size()), rgba.data()))) {
        rgba.clear();
        return false;
    }
    width = w;
    height = h;
    return true;
}

SmtcPlayback mapSmtcPlayback(bool hasTrack, bool playing, bool buffering,
                             bool stopped, bool error) {
    if (!hasTrack) return SmtcPlayback::Stopped;
    if (buffering) return SmtcPlayback::Changing;
    if (playing) return SmtcPlayback::Playing;
    if (error || stopped) return SmtcPlayback::Stopped;
    return SmtcPlayback::Paused;
}

bool smtcSeekAllowed(std::uint64_t eventSerial, std::uint64_t currentSerial, bool seekable) {
    return seekable && eventSerial != 0 && eventSerial == currentSerial;
}

bool smtcTimelineDue(std::int64_t nowMs, std::int64_t lastMs, bool dirty) {
    return dirty || lastMs < 0 || nowMs - lastMs >= 1000;
}

namespace {
bool blank(const std::wstring& s) { return s.find_first_not_of(L" \t\r\n") == std::wstring::npos; }
}

std::wstring smtcNormalizeTitle(const std::wstring& title) {
    return blank(title) ? L"未知歌曲" : title;
}

std::wstring smtcNormalizeArtist(const std::wstring& artist) {
    return blank(artist) ? L"未知歌手" : artist;
}

std::wstring smtcNormalizeAlbum(const std::wstring& album) {
    return blank(album) ? std::wstring{} : album;
}

std::string smtcPlaybackCoverUrl(const std::string& cover) {
    if (cover.empty()) return {};
    std::string hd = cover;
    if (hd.find(".music.126.net/") != std::string::npos) {
        hd += (hd.find('?') == std::string::npos ? "?" : "&");
        hd += "param=800y800";
    }
    return hd;
}

} // namespace music

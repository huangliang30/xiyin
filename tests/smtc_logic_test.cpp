#include "smtc.hpp"
#include <windows.h>
#include <objbase.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

using namespace music;

static int failures = 0;
static void check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

int main() {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    check(mapSmtcPlayback(false, false, false, false, false) == SmtcPlayback::Stopped, "no track -> stopped");
    check(mapSmtcPlayback(true, true, false, false, false) == SmtcPlayback::Playing, "playing");
    check(mapSmtcPlayback(true, false, false, false, false) == SmtcPlayback::Paused, "paused");
    check(mapSmtcPlayback(true, false, true, false, false) == SmtcPlayback::Changing, "buffering");
    check(mapSmtcPlayback(true, false, false, true, false) == SmtcPlayback::Stopped, "stopped");
    check(mapSmtcPlayback(true, false, false, false, true) == SmtcPlayback::Stopped, "error");
    check(mapSmtcPlayback(true, true, true, false, false) == SmtcPlayback::Changing, "buffering beats playing");

    check(smtcSeekAllowed(5, 5, true), "seek match");
    check(!smtcSeekAllowed(4, 5, true), "seek stale");
    check(!smtcSeekAllowed(5, 5, false), "seek disabled");
    check(!smtcSeekAllowed(0, 0, true), "seek serial 0");

    check(smtcTimelineDue(5000, -1, false), "first timeline");
    check(smtcTimelineDue(5000, 4500, true), "dirty timeline");
    check(!smtcTimelineDue(5000, 4500, false), "throttled timeline");
    check(smtcTimelineDue(6000, 5000, false), "1s timeline");
    check(!smtcTimelineDue(5999, 5000, false), "just under 1s");

    check(smtcNormalizeTitle(L"") == L"未知歌曲", "title empty");
    check(smtcNormalizeTitle(L"  \t") == L"未知歌曲", "title blank");
    check(smtcNormalizeTitle(L"歌") == L"歌", "title kept");
    check(smtcNormalizeArtist(L"") == L"未知歌手", "artist empty");
    check(smtcNormalizeArtist(L"人") == L"人", "artist kept");
    check(smtcNormalizeAlbum(L"") == L"", "album empty");
    check(smtcNormalizeAlbum(L"专辑") == L"专辑", "album kept");

    const std::string u = "https://p1.music.126.net/abc.jpg";
    check(smtcPlaybackCoverUrl(u) == u + "?param=800y800", "cover url query");
    check(smtcPlaybackCoverUrl(u + "?x=1") == u + "?x=1&param=800y800", "cover url amp");
    check(smtcPlaybackCoverUrl("https://example.com/a.jpg") == "https://example.com/a.jpg", "cover url other host");
    check(smtcPlaybackCoverUrl("").empty(), "cover url empty");

    std::vector<std::uint8_t> rgba(4 * 4 * 4);
    for (int i = 0; i < 16; ++i) {
        rgba[size_t(i) * 4 + 0] = 255;
        rgba[size_t(i) * 4 + 1] = 0;
        rgba[size_t(i) * 4 + 2] = 0;
        rgba[size_t(i) * 4 + 3] = 255;
    }
    std::vector<std::uint8_t> png;
    check(encodePngRgba(rgba.data(), 4, 4, png), "encode png");
    check(png.size() > 8 && png[0] == 0x89 && png[1] == 'P' && png[2] == 'N' && png[3] == 'G', "png magic");
    std::vector<std::uint8_t> out;
    unsigned w = 0, h = 0;
    check(decodeImageRgba(png, 256, out, w, h), "decode png");
    check(w == 4 && h == 4, "decoded size");
    if (out.size() == 64)
        check(out[0] == 255 && out[1] == 0 && out[2] == 0 && out[3] == 255, "decoded pixel rgba");

    std::vector<std::uint8_t> big(64 * 32 * 4, 200);
    std::vector<std::uint8_t> bigPng;
    check(encodePngRgba(big.data(), 64, 32, bigPng), "encode big");
    std::vector<std::uint8_t> scaled;
    unsigned sw = 0, sh = 0;
    check(decodeImageRgba(bigPng, 16, scaled, sw, sh), "decode scaled");
    check(sw == 16 && sh == 8, "scaled size");

    // Create and release the WinRT stream reference on its own MTA thread, before
    // CoUninitialize: releasing it after COM teardown crashes on some CI runners.
    bool thumbOk = false;
    std::thread winrtThread([&] {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE) {
            auto thumb = makeSmtcThumbnailFromPng(png);
            thumbOk = (thumb != nullptr);
            thumb.reset();
        }
        if (SUCCEEDED(hr)) CoUninitialize();
    });
    winrtThread.join();
    check(thumbOk, "winrt thumbnail from png");

    if (SUCCEEDED(com)) CoUninitialize();
    if (failures) {
        std::printf("%d failure(s)\n", failures);
        return 1;
    }
    std::printf("smtc_logic ok\n");
    return 0;
}

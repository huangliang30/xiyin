#pragma once
#include <array>
#include <string>
#include <string_view>
#include <utility>

namespace music {
struct PlaybackStream {
    std::string url;
    // QQ's delivered rendition, never a copy of the user's preference.
    // Empty for an opaque URL. An unverified stream must not get a badge.
    std::string quality;
};

namespace playback_quality {
using std::string_view;
struct Format { string_view key, prefix, extension; };
inline constexpr std::array<Format, 4> formats{{
    {"standard", "M500", ".mp3"},
    {"exhigh",   "M800", ".mp3"},
    {"lossless", "F000", ".flac"},
    {"hires",    "RS01", ".flac"}
}};
constexpr int rank(string_view level) {
    for (int i = 0; i < static_cast<int>(formats.size()); ++i)
        if (formats[i].key == level) return i;
    return -1;
}

constexpr string_view rendition(string_view url) {
    // Never infer quality from a query string (which includes a signed URL).
    auto path = url.substr(0, url.find_first_of("?#"));
    auto name = path.substr(path.rfind('/') + 1);
    for (const auto& f : formats)
        if (name.starts_with(f.prefix) && name.ends_with(f.extension)) return f.key;
    return {};
}

// STREAMINFO is the first FLAC metadata block, optionally preceded by ID3.
// This only needs the first 42 bytes following the tag. A malformed header
// or a tag larger than our read limit is not evidence of a Hi-Res stream.
constexpr string_view flacLevel(string_view bytes) {
    const auto b = [&](size_t i) { return static_cast<unsigned char>(bytes[i]); };
    if (bytes.starts_with("ID3")) {
        if (bytes.size() < 10 || b(3) < 2 || b(3) > 4) return {};
        size_t size = 0;
        for (size_t i = 6; i < 10; ++i) {
            if (b(i) & 0x80) return {};
            size = (size << 7) | b(i);
        }
        size += 10 + (b(3) == 4 && (b(5) & 0x10) ? 10 : 0);
        if (size > bytes.size()) return {};
        bytes.remove_prefix(size);
    }
    if (bytes.size() < 42 || !bytes.starts_with("fLaC") || (b(4) & 0x7f) != 0 ||
        b(5) || b(6) || b(7) != 34) return {};
    const int minBlock = b(8) * 256 + b(9), maxBlock = b(10) * 256 + b(11);
    const int rate = (b(18) << 12) | (b(19) << 4) | (b(20) >> 4);
    const int bits = 1 + (((b(20) & 1) << 4) | (b(21) >> 4));
    if (minBlock < 16 || minBlock > maxBlock || !rate || bits < 4) return {};
    return bits >= 24 && rate >= 44100 ? "hires" : "lossless";
}

// Empty answers denote unavailable renditions. Network, session and protocol
// errors deliberately escape instead of retrying with a different identity.
// lookup() returns an already validated URL; it is never rewritten to guess
// another rendition. Each requested file needs its own permission.
template<class Lookup, class Inspect>
PlaybackStream resolve(string_view preferred, bool authenticated, Lookup&& lookup, Inspect&& inspect) {
    int start = authenticated ? rank(preferred) : 0;
    if (start < 0) start = rank("exhigh");
    PlaybackStream best;
    for (int i = start; i >= 0; --i) {
        if (rank(best.quality) >= i) break;
        auto url = lookup(formats[i]);
        if (url.empty()) continue;
        auto level = rendition(url);
        // If the server already returned a lower rendition, remember it
        // while still checking any higher intermediate options in order.
        if (rank(level) > i || rank(level) < rank(best.quality)) continue;
        if (level == "hires" && inspect(url) != "hires") continue;
        if (level.empty() && i >= rank("lossless")) continue;
        best = {std::move(url), std::string(level)};
        if (level.empty()) break;
    }
    return best;
}
} // namespace playback_quality
} // namespace music

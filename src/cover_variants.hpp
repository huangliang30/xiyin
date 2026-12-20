#pragma once
#include <string>
#include <string_view>

namespace music::cover_variant {

inline constexpr unsigned playbackSide=800;

inline constexpr std::string_view albumPrefix="https://y.gtimg.cn/music/photo_new/T002";
inline constexpr std::string_view playbackSize="R800x800M000";

inline constexpr bool albumMidChar(char c) noexcept {
    return (c>='0'&&c<='9')||(c>='A'&&c<='Z')||(c>='a'&&c<='z');
}

// Only rewrite QQ's canonical T002 album-art endpoint. Image URLs from
// other endpoints can be signed, user-supplied or already optimal.
inline std::string playbackUrl(std::string_view url) {
    if(url.size()>154||!url.starts_with(albumPrefix))return {};
    const auto rest=url.substr(albumPrefix.size());
    constexpr std::string_view sizes[]={
        "R90x90M000","R150x150M000","R300x300M000","R500x500M000"
    };
    for(const auto size:sizes) {
        if(!rest.starts_with(size))continue;
        const auto suffix=rest.substr(size.size());
        const auto ext=suffix.find(".jpg");
        if(ext==suffix.npos||ext==0||ext>64)return {};
        for(const char c:suffix.substr(0,ext))if(!albumMidChar(c))return {};
        if(suffix.size()>ext+4) {
            constexpr std::string_view key="?max_age=";
            const auto query=suffix.substr(ext+4);
            if(!query.starts_with(key))return {};
            const auto value=query.substr(key.size());
            if(value.empty()||value.size()>10)return {};
            for(const char c:value)if(c<'0'||c>'9')return {};
        }
        std::string out;
        out.reserve(albumPrefix.size()+playbackSize.size()+suffix.size());
        out.append(albumPrefix).append(playbackSize).append(suffix);
        return out;
    }
    return {};
}

inline bool offlineTest() {
    constexpr auto source="https://y.gtimg.cn/music/photo_new/T002R500x500M000003T00abc.jpg?max_age=2592000";
    constexpr auto expected="https://y.gtimg.cn/music/photo_new/T002R800x800M000003T00abc.jpg?max_age=2592000";
    return playbackUrl(source)==expected &&
        playbackUrl("https://y.gtimg.cn/music/photo_new/T002R90x90M000a1.jpg")==
            "https://y.gtimg.cn/music/photo_new/T002R800x800M000a1.jpg" &&
        playbackUrl(expected).empty() &&
        playbackUrl("http://y.gtimg.cn/music/photo_new/T002R500x500M000a1.jpg").empty() &&
        playbackUrl("https://y.gtimg.cn.example.com/music/photo_new/T002R500x500M000a1.jpg").empty() &&
        playbackUrl("https://y.gtimg.cn/music/photo_new/T001R500x500M000a1.jpg").empty() &&
        playbackUrl("https://y.gtimg.cn/music/photo_new/T002R500x500M000mid%2F.jpg").empty() &&
        playbackUrl("https://y.gtimg.cn/music/photo_new/T002R500x500M000mid.jpg?max_age=1&token=sig").empty() &&
        playbackUrl("https://y.gtimg.cn/music/photo_new/T002R500x500M000mid.jpg#frag").empty() &&
        playbackUrl("https://y.gtimg.cn/music/photo_new/T002R500x500M000.jpg").empty();
}

} // namespace music::cover_variant

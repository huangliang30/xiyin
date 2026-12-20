#pragma once
#include <array>
#include <string_view>
namespace music {
inline constexpr std::array<int,5> cacheSizesMiB{0,64,128,256,512};
inline constexpr std::array<std::string_view,4> playbackQualityKeys{"standard","exhigh","lossless","hires"};
inline constexpr std::array<int,5> lyricFontSizes{85,100,115,130,145};
inline constexpr std::array<const wchar_t*,3> fontFamilies{L"Microsoft YaHei UI",L"SimHei",L"SimSun"};
inline constexpr std::array<const char*,3> fontFiles{"msyh.ttc","simhei.ttf","simsun.ttc"};
}


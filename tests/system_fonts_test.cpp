#include "system_fonts.hpp"
#include <chrono>
#include <cstdio>
#include <string>
#include <unordered_set>

// Build the test with CaesarUI/third_party/imgui on its include path to
// check the exact bundled ImGui font parser as well as the DirectWrite API.
#if __has_include("imstb_truetype.h")
#define STB_TRUETYPE_IMPLEMENTATION
#ifdef _MSC_VER
#pragma warning(push,0)
#endif
#include "imstb_truetype.h"
#ifdef _MSC_VER
#pragma warning(pop)
#endif
#endif

using namespace music;
static bool readable(const std::shared_ptr<SystemFontData>& data) {
    if (!data || data->bytes.empty() || data->bytes.size()>64ull*1024*1024 || data->faceIndex<0) return false;
#ifdef STB_TRUETYPE_IMPLEMENTATION
    auto raw=data->bytes.data();
    int offset=stbtt_GetFontOffsetForIndex(raw,data->faceIndex);
    stbtt_fontinfo face{};
    if (offset<0 || !stbtt_InitFont(&face,raw,offset)) return false;
    (void)stbtt_FindGlyphIndex(&face,'M');
    (void)stbtt_FindGlyphIndex(&face,0x97f3);
#endif
    return true;
}

int main(int argc,char** argv) {
    const bool all=argc>1 && std::string_view(argv[1])=="--all";
    auto started=std::chrono::steady_clock::now();
    auto fonts=enumerateSystemFonts();
    auto ms=std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-started).count();
    std::printf("local families=%zu enum=%lldms\n",fonts.size(),static_cast<long long>(ms));
    if (fonts.empty()) return 1;
    if (loadSystemFont("") || loadSystemFont("C:\\Windows\\Fonts\\arial.ttf") ||
        loadSystemFont("\\\\test.invalid\\file") || loadSystemFont("../file") ||
        loadSystemFont(std::string(4000,'a')) || loadSystemFont(std::string("Arial\0bad",9))) return 2;
    size_t nonzero=0,checked=0,aliases=0;
    std::unordered_set<std::string> ids;
    for (const auto& f:fonts) {
        if (f.name.empty() || f.id.empty() || f.aliases.empty() || !ids.insert(f.id).second) return 3;
        if (!all && checked>=3 && f.id!="Microsoft YaHei" && f.id!="Microsoft YaHei UI" &&
            f.id!="Microsoft JhengHei UI" && f.id!="Segoe UI" && f.id!="Arial") continue;
        auto regular=loadSystemFont(f.id);
        if (!readable(regular) || !readable(loadSystemFont(f.id,true))) {std::printf("load failure at #%zu\n",checked); return 4;}
        if (regular->faceIndex!=0) ++nonzero;
        if (regular!=loadSystemFont(f.id)) return 5;
        if (f.aliases.size()>1 && loadSystemFont(f.name)==regular) ++aliases;
        ++checked;
    }
    std::printf("checked=%zu nonzero_ttc=%zu localized_aliases=%zu\n",checked,nonzero,aliases);
    return checked?0:6;
}

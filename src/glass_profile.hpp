#pragma once
#include <array>
#include <algorithm>
#include <cstddef>
#include <istream>
#include <ostream>
#include <string>
#include <string_view>

namespace music {
enum class GlassRole { Home, Transport, Queue, Sidebar, Song, QueueSong, HeroButton,
    Previous, Play, Next, Shuffle, Repeat, Seek, Volume, Cover, ActiveLyric, ViewAll, Search, Count };
inline constexpr size_t glassRoles=static_cast<size_t>(GlassRole::Count);
enum GlassField { BendPx, PointerPx, PointerRadius, Clarity, Gloss, Blend, OrbitPx, FieldCount };
inline constexpr size_t MaterialMode=FieldCount;
struct GlassSlider { const wchar_t* name; int low,high; };
inline constexpr GlassSlider glassSliders[]={
    {L"基础折射（px）",-90,90},{L"鼠标折射（px）",-60,60},{L"鼠标影响半径（px）",12,280},
    {L"透光度（%）",0,100},{L"边缘光泽（%）",0,250},{L"效果混合（%）",0,100},{L"双点折射（px）",0,24}};
struct GlassComponent {
    const char* key; const wchar_t* name;

    float clarityResponse, accent;
    bool neutral;
};
inline constexpr GlassComponent glassComponents[]={
    {"home",L"首页 · 每日推荐",.16f,0,true},
    {"transport",L"底部 · 播放控制栏",.16f,0,true},
    {"queue",L"浮层 · 播放队列",.28f,.23f,false},
    {"sidebar",L"侧栏 · 彩色选中",.13f,.23f,false},
    {"song",L"歌曲列表 · 彩色选中",.13f,.23f,false},
    {"queueSong",L"播放队列 · 彩色选中",.13f,.23f,false},
    {"heroButton",L"每日推荐 · 播放全部按钮",.16f,0,true},
    {"previous",L"底部 · 上一首",.20f,.23f,false},
    {"play",L"底部 · 播放 / 暂停",.20f,.23f,false},
    {"next",L"底部 · 下一首",.20f,.23f,false},
    {"shuffle",L"底部 · 随机播放",.20f,.23f,false},
    {"repeat",L"底部 · 循环模式",.20f,.23f,false},
    {"seek",L"底部 · 进度滑钮",.10f,.23f,false},
    {"volume",L"底部 · 音量滑钮",.10f,.23f,false},
    {"cover",L"播放页 · 唱片玻璃罩",.023f,0,true},
    {"activeLyric",L"播放页 · 当前歌词",.17f,0,true},
    {"viewAll",L"列表 · 查看全部按钮",.13f,0,true},
    {"search",L"顶部 · 搜索框",.20f,0,true},
};
static_assert(std::size(glassComponents)==glassRoles);
using GlassValues=std::array<int,FieldCount+1>;
#include "glass_factory.inc"
struct GlassProfiles {
    using Values=GlassValues;
    std::array<std::array<Values,glassRoles>,2> themes=glassFactory;

    const Values& forRole(GlassRole role,bool dark)const{return themes[dark?0:1][static_cast<size_t>(role)];}
    int material(GlassRole r,bool dark,int fallback) const {
        const int m=forRole(r,dark)[MaterialMode];
        constexpr int choices[]={0,0,4,2,1,3};
        return m==0?fallback:choices[m];
    }
    bool write(std::ostream& out) const {
        out<<"NeteaseMusicGlass 2\n";
        for(size_t theme=0;theme<themes.size();++theme)for(size_t i=0;i<glassRoles;++i){
            out<<(theme==0?"dark":"light")<<' '<<glassComponents[i].key;
            const auto& values=themes[theme][i];
            for(size_t field=0;field<OrbitPx;++field)out<<' '<<values[field];
            out<<' '<<values[MaterialMode]<<' '<<values[OrbitPx];
            out<<'\n';
        }
        return bool(out);
    }
    bool read(std::istream& in) {
        GlassProfiles next;
        std::array<std::array<bool,glassRoles>,2> seen{};
        std::string key,theme; int version=0;
        if(!(in>>key>>version)||key!="NeteaseMusicGlass"||(version!=1&&version!=2))return false;
        constexpr size_t oldRoles=static_cast<size_t>(GlassRole::Cover)+1;
        const size_t roles=version==1?oldRoles:glassRoles;
        for(size_t row=0;row<2*roles;++row){
            if(!(in>>theme>>key))return false;
            int t=theme=="dark"?0:theme=="light"?1:-1;
            size_t r=0;while(r<roles&&glassComponents[r].key!=key)++r;
            if(t<0||r==roles||seen[t][r])return false;
            seen[t][r]=true;
            for(size_t i=0;i<OrbitPx;++i){
                int v=0;if(!(in>>v)||v<glassSliders[i].low||v>glassSliders[i].high)return false;
                next.themes[t][r][i]=v;
            }
            int material=0;if(!(in>>material)||material<0||material>5)return false;
            next.themes[t][r][MaterialMode]=material;
            if(version==2){
                int orbit=0;
                if(!(in>>orbit)||orbit<glassSliders[OrbitPx].low||orbit>glassSliders[OrbitPx].high)return false;
                if(r!=static_cast<size_t>(GlassRole::Cover)&&orbit!=0)return false;
                next.themes[t][r][OrbitPx]=orbit;
            }
        }
        in>>std::ws;if(!in.eof())return false;
        *this=next;return true;
    }
};
}


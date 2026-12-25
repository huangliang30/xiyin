#pragma once
#include <windows.h>
#include <cstdint>
#include <algorithm>
#include <string>
#include <iterator>
namespace music {
struct Appearance {
    static constexpr auto key=L"Software\\NeteaseMusic\\Appearance";
    DWORD material=0, color=0xff7697, transparency=100, refraction=50, gloss=55;
    DWORD collapsed=0, desktopLyrics=0, desktopLyricLocked=1, wallpaper=0, followAlbumColors=0, glassDebug=0;
    DWORD glassDefaultsV2=0;
    DWORD cacheLimit=2, interfaceFont=0, lyricFont=0, lyricSize=1, musicQuality=1;
    DWORD waveProgress=1, dynamicBackdrop=1, playbackFade=1, volumeBalance=2, interludeComments=0;
    DWORD fullscreenAutoHide=1, fullscreenIdleIndex=2, fullscreenHideScope=2, fullscreenHideAnimation=0;
    DWORD listenChannel=0, systemMediaControl=1;
    DWORD interfaceFontPercent=100,lyricFontPercent=100,closeToTray=0;
    std::wstring wallpaperPath,coverCacheBase,interfaceFontFamily,lyricFontFamily;
    void read(){
        DWORD b=sizeof(DWORD);
        RegGetValueW(HKEY_CURRENT_USER,key,L"Accent",RRF_RT_REG_DWORD,nullptr,&color,&b);
        const auto bounded=[&](const wchar_t* name,DWORD& n){DWORD size=sizeof(DWORD);RegGetValueW(HKEY_CURRENT_USER,key,name,RRF_RT_REG_DWORD,nullptr,&n,&size);n=std::min(n,100ul);};
        bounded(L"Transparency",transparency);bounded(L"Refraction",refraction);bounded(L"Gloss",gloss);
        b=sizeof(DWORD);RegGetValueW(HKEY_CURRENT_USER,key,L"GlassDefaultsV2",RRF_RT_REG_DWORD,nullptr,&glassDefaultsV2,&b);
        if(glassDefaultsV2==0&&transparency==65)transparency=100;
        bounded(L"SidebarCollapsed",collapsed);bounded(L"DesktopLyrics",desktopLyrics);bounded(L"DesktopLyricLocked",desktopLyricLocked);bounded(L"Wallpaper",wallpaper);bounded(L"FollowAlbumColors",followAlbumColors);bounded(L"GlassDebug",glassDebug);wallpaper=std::min(wallpaper,4ul);
        bounded(L"CoverCacheLimit",cacheLimit);cacheLimit=std::min(cacheLimit,4ul);
        bounded(L"InterfaceFont",interfaceFont);interfaceFont=std::min(interfaceFont,2ul);
        bounded(L"LyricFont",lyricFont);lyricFont=std::min(lyricFont,2ul);
        bounded(L"LyricSize",lyricSize);lyricSize=std::min(lyricSize,4ul);
        static constexpr DWORD oldSizes[]{85,100,115,130,145};
        lyricFontPercent=oldSizes[lyricSize];
        const auto percent=[&](const wchar_t* name,DWORD& value,DWORD lo,DWORD hi){
            DWORD len=sizeof(value);
            RegGetValueW(HKEY_CURRENT_USER,key,name,RRF_RT_REG_DWORD,nullptr,&value,&len);
            value=std::clamp(value,lo,hi);
        };
        percent(L"InterfaceFontPercent",interfaceFontPercent,80,130);
        percent(L"LyricFontPercent",lyricFontPercent,75,175);
        const auto family=[&](const wchar_t* name,std::wstring& value,DWORD old){
            const wchar_t* legacy[]={L"",L"SimHei",L"SimSun"};
            wchar_t raw[257]{};
            DWORD size=sizeof(raw);
            const LONG r=RegGetValueW(HKEY_CURRENT_USER,key,name,RRF_RT_REG_SZ,nullptr,raw,&size);
            value=r==ERROR_SUCCESS?std::wstring(raw,wcsnlen_s(raw,std::size(raw))):
                r==ERROR_FILE_NOT_FOUND?legacy[std::min(old,2ul)]:L"";
        };
        family(L"InterfaceFontFamily",interfaceFontFamily,interfaceFont);
        family(L"LyricFontFamily",lyricFontFamily,lyricFont);
        bounded(L"MusicQuality",musicQuality);musicQuality=std::min(musicQuality,3ul);
        bounded(L"WaveProgress",waveProgress);bounded(L"DynamicBackdrop",dynamicBackdrop);dynamicBackdrop=std::min(dynamicBackdrop,3ul);
        bounded(L"InterludeComments",interludeComments);bounded(L"CloseToTray",closeToTray);closeToTray=std::min(closeToTray,1ul);
        bounded(L"PlaybackFade",playbackFade);bounded(L"VolumeBalance",volumeBalance);volumeBalance=std::min(volumeBalance,3ul);
        bounded(L"FullscreenAutoHide",fullscreenAutoHide);fullscreenAutoHide=std::min(fullscreenAutoHide,1ul);
        bounded(L"FullscreenIdleIndex",fullscreenIdleIndex);fullscreenIdleIndex=std::min(fullscreenIdleIndex,5ul);
        bounded(L"FullscreenHideScope",fullscreenHideScope);fullscreenHideScope=std::min(fullscreenHideScope,2ul);
        bounded(L"FullscreenHideAnimation",fullscreenHideAnimation);fullscreenHideAnimation=std::min(fullscreenHideAnimation,1ul);
        bounded(L"ListenChannel",listenChannel);listenChannel=std::min(listenChannel,1ul);
        bounded(L"SystemMediaControl",systemMediaControl);systemMediaControl=std::min(systemMediaControl,1ul);
        DWORD cb=0;if(RegGetValueW(HKEY_CURRENT_USER,key,L"WallpaperPath",RRF_RT_REG_SZ,nullptr,nullptr,&cb)==ERROR_SUCCESS&&cb>=sizeof(wchar_t)&&cb<=65536){std::wstring path(cb/sizeof(wchar_t),L'\0');if(RegGetValueW(HKEY_CURRENT_USER,key,L"WallpaperPath",RRF_RT_REG_SZ,nullptr,path.data(),&cb)==ERROR_SUCCESS){path.resize(wcsnlen_s(path.c_str(),path.size()));wallpaperPath=std::move(path);}}
        cb=0;if(RegGetValueW(HKEY_CURRENT_USER,key,L"CoverCacheBase",RRF_RT_REG_SZ,nullptr,nullptr,&cb)==ERROR_SUCCESS&&cb>=sizeof(wchar_t)&&cb<=65536){
            std::wstring path(cb/sizeof(wchar_t),L'\0');
            if(RegGetValueW(HKEY_CURRENT_USER,key,L"CoverCacheBase",RRF_RT_REG_SZ,nullptr,path.data(),&cb)==ERROR_SUCCESS){path.resize(wcsnlen_s(path.c_str(),path.size()));coverCacheBase=std::move(path);}
        }
        material=0;color&=0xffffff;
    }
    void save()const{
        HKEY h{};
        if(RegCreateKeyExW(HKEY_CURRENT_USER,key,0,nullptr,0,KEY_SET_VALUE,nullptr,&h,nullptr)==ERROR_SUCCESS){
            const DWORD liquidOnly=0, defaultsV2=1;
            RegSetValueExW(h,L"Material",0,REG_DWORD,reinterpret_cast<const BYTE*>(&liquidOnly),sizeof(liquidOnly));
            RegSetValueExW(h,L"GlassDefaultsV2",0,REG_DWORD,reinterpret_cast<const BYTE*>(&defaultsV2),sizeof(defaultsV2));
            RegSetValueExW(h,L"Accent",0,REG_DWORD,reinterpret_cast<const BYTE*>(&color),sizeof(color));
            const auto set=[&](const wchar_t* name,const DWORD& n){RegSetValueExW(h,name,0,REG_DWORD,reinterpret_cast<const BYTE*>(&n),sizeof(n));};
            set(L"Transparency",transparency);set(L"Refraction",refraction);set(L"Gloss",gloss);
            set(L"SidebarCollapsed",collapsed);set(L"DesktopLyrics",desktopLyrics);set(L"DesktopLyricLocked",desktopLyricLocked);set(L"Wallpaper",wallpaper);set(L"FollowAlbumColors",followAlbumColors);set(L"GlassDebug",glassDebug);
            set(L"CoverCacheLimit",cacheLimit);set(L"InterfaceFont",interfaceFont);set(L"LyricFont",lyricFont);
            set(L"LyricSize",lyricSize);set(L"MusicQuality",musicQuality);set(L"WaveProgress",waveProgress);
            set(L"DynamicBackdrop",dynamicBackdrop);
            set(L"InterludeComments",interludeComments);set(L"CloseToTray",closeToTray);
            set(L"PlaybackFade",playbackFade);set(L"VolumeBalance",volumeBalance);
            set(L"FullscreenAutoHide",fullscreenAutoHide);set(L"FullscreenIdleIndex",fullscreenIdleIndex);
            set(L"FullscreenHideScope",fullscreenHideScope);set(L"FullscreenHideAnimation",fullscreenHideAnimation);
            set(L"ListenChannel",listenChannel);
            set(L"SystemMediaControl",systemMediaControl);
            set(L"InterfaceFontPercent",interfaceFontPercent);set(L"LyricFontPercent",lyricFontPercent);
            const auto putFamily=[&](const wchar_t* name,const std::wstring& value){
                RegSetValueExW(h,name,0,REG_SZ,reinterpret_cast<const BYTE*>(value.c_str()),DWORD((value.size()+1)*sizeof(wchar_t)));
            };
            putFamily(L"InterfaceFontFamily",interfaceFontFamily);putFamily(L"LyricFontFamily",lyricFontFamily);
            RegSetValueExW(h,L"WallpaperPath",0,REG_SZ,reinterpret_cast<const BYTE*>(wallpaperPath.c_str()),DWORD((wallpaperPath.size()+1)*sizeof(wchar_t)));
            RegSetValueExW(h,L"CoverCacheBase",0,REG_SZ,reinterpret_cast<const BYTE*>(coverCacheBase.c_str()),DWORD((coverCacheBase.size()+1)*sizeof(wchar_t)));
            RegCloseKey(h);
        }
    }
};
}

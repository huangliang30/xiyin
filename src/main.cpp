#include <windows.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <wincodec.h>
#include <winhttp.h>
#include <wrl/client.h>
#include <imgui.h>
#include <imgui_impl_win32.h>
#include <imgui_impl_dx11.h>
#include <algorithm>
#include <atomic>
#include <array>
#include <chrono>
#include <ctime>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <future>
#include <optional>
#include <sstream>
#include <fstream>
#include <iomanip>
#include <memory>
#include <malloc.h>
#include <mutex>
#include <random>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include "view.hpp"
#include "ambient_renderer.hpp"
#include "diag.hpp"
#include "appearance.hpp"
#include "tray_window.hpp"
#include "tray_panel.hpp"
#include "app_settings.hpp"
#include "glass_lab.hpp"
#include "wallpaper.hpp"
#include "cover_disk_cache.hpp"
#include "cover_variants.hpp"
#include "landscape.hpp"
#include "app_peak.hpp"
#include "desktop_lyrics.hpp"
#include "chrome.hpp"
#include "music_icon.hpp"
#include "taskbar_media.hpp"
#include <ice_glass/dx11.hpp>
#include <ice_glass/ice_glass.hpp>
#include "music_provider.hpp"
#include "netease_provider.hpp"
#include "scrobble_v1.hpp"
#include "weblog.hpp"
#include "playback_queue.hpp"
#include "fullscreen_autohide.hpp"
#include "audio.hpp"
#include "local_music.hpp"
#include "smtc.hpp"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND,UINT,WPARAM,LPARAM);
using Microsoft::WRL::ComPtr;
using namespace music;
namespace {
using Clock=std::chrono::steady_clock;
struct ListenUploadOutcome {
    bool accepted=false, plvAccepted=false, pldAccepted=false, responseUnknown=false, retryable=false, accountMismatch=false;
    std::string plvFileName,pldFileName,errorClass,error;
    int httpStatus=0, serverCode=0;
};
autohide::FullscreenAutoHideController g_fullscreenAutoHide;
std::wstring wide(std::string_view s) {
    if(s.empty()) return {};
    int n=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,s.data(),int(s.size()),nullptr,0);
    if(!n) return {};
    std::wstring r(n,L'\0'); MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,s.data(),int(s.size()),r.data(),n);
    return r;
}
std::string utf8(std::wstring_view s) {
    if(s.empty()) return {};
    int n=WideCharToMultiByte(CP_UTF8,0,s.data(),int(s.size()),nullptr,0,nullptr,nullptr);
    std::string r(n,'\0'); WideCharToMultiByte(CP_UTF8,0,s.data(),int(s.size()),r.data(),n,nullptr,nullptr);
    return r;
}
std::vector<ViewLyric> parseLrc(const std::string& s) {
    std::vector<ViewLyric> out; std::istringstream is(s); std::string line;
    std::optional<double> offset;
    while(std::getline(is,line) && out.size()<5000) {
        if(!line.empty()&&line.back()=='\r')line.pop_back();
        if(line.rfind("\xef\xbb\xbf",0)==0)line.erase(0,3);
        if(line.rfind("[offset:",0)==0) {
            auto p=line.find(']'); if(p!=line.npos) try{offset=std::clamp(std::stod(line.substr(8,p-8))*.001,-120.,120.);}catch(...){} continue;
        }
        std::vector<double> times; size_t p=0;
        while(p<line.size()&&line[p]=='[' && times.size()<16) {
            auto e=line.find(']',p); if(e==line.npos)break;
            auto t=line.substr(p+1,e-p-1); auto c=t.find(':');
            if(c==t.npos) break;
            try {
                size_t a=0,b=0; double m=std::stod(t.substr(0,c),&a), sec=std::stod(t.substr(c+1),&b);
                if(a!=c||b!=t.size()-c-1 || !std::isfinite(m)||!std::isfinite(sec)||m<0||m>720||sec<0||sec>=60)break;
                times.push_back(m*60+sec); p=e+1;
            } catch(...) {break;}
        }
        if(p<line.size())for(double t:times)out.push_back({t,line.substr(p)});
    }
    for(auto& row:out)row.seconds=std::max(0.,row.seconds+offset.value_or(0));
    std::stable_sort(out.begin(),out.end(),[](auto& a,auto& b){return a.seconds<b.seconds;}); return out;
}
// Shared worker threads for App's blocking calls. Each Worker keeps its own FIFO and at most one
// task per Worker runs at a time, so previous per-domain ordering/latest-only semantics hold while
// the process no longer starts ~24 dedicated threads.
struct SharedPool {
    std::mutex m; std::condition_variable cv; std::deque<std::function<void()>> jobs; bool closing=false;
    std::vector<std::thread> threads;
    explicit SharedPool(unsigned n=3) {
        threads.reserve(n);
        for (unsigned i=0;i<n;++i) threads.emplace_back([this]{
            CoInitializeEx(nullptr,COINIT_MULTITHREADED);
            for(;;){std::function<void()> f; {std::unique_lock l(m);cv.wait(l,[this]{return closing||!jobs.empty();});if(closing)break; f=std::move(jobs.front());jobs.pop_front();} f();}
            CoUninitialize();
        });
    }
    ~SharedPool(){ {std::lock_guard l(m);closing=true;jobs.clear();} cv.notify_all(); for(auto& t:threads)t.join(); }
    void submit(std::function<void()> f){ {std::lock_guard l(m);jobs.push_back(std::move(f));} cv.notify_one(); }
};
inline SharedPool& sharedPool(){ static SharedPool pool(3); return pool; }
// Round 4: worker completion wakes the visible idle wait (A1) instead of
// keeping the 60fps render loop alive while a request/cover decode is pending.
inline std::atomic<HWND> g_workerWakeHwnd{nullptr};
inline constexpr UINT WorkerWakeMessage=WM_APP+0x57;
struct Worker {
    std::mutex m; std::deque<std::function<void()>> jobs; bool scheduled=false; bool closing=false;
    Worker()=default;
    ~Worker(){{std::lock_guard l(m);closing=true;jobs.clear();}}
    template<class F> auto post(F&& f,bool latest=false) {
        using R=std::invoke_result_t<F>;
        auto t=std::make_shared<std::packaged_task<R()>>(std::forward<F>(f)); auto r=t->get_future();
        bool needSubmit=false;
        {std::lock_guard l(m); if(latest)jobs.clear(); jobs.push_back([t]{(*t)(); if(HWND w=g_workerWakeHwnd.load(std::memory_order_relaxed))PostMessageW(w,WorkerWakeMessage,0,0);}); if(!scheduled&&!closing){scheduled=true;needSubmit=true;} }
        if(needSubmit) sharedPool().submit([this]{
            for(;;){
                std::function<void()> f;
                {std::lock_guard l(m); if(closing||jobs.empty()){scheduled=false;return;} f=std::move(jobs.front());jobs.pop_front();}
                f();
            }
        });
        return r;
    }
};
template<class T,class F,class E> void receive(std::future<T>& f,F fn,E err) {
    if(!f.valid()||f.wait_for(std::chrono::seconds(0))!=std::future_status::ready)return;
    try {if constexpr(std::is_void_v<T>){f.get();fn();}else fn(f.get());}
    catch(const std::exception& e){if constexpr(std::is_invocable_v<E,const char*>)err(e.what());else err();}
    catch(...){if constexpr(std::is_invocable_v<E,const char*>)err("客户端无法读取服务回包");else err();}
}
struct Bitmap {UINT w=0,h=0;std::vector<uint8_t> rgba;};
Bitmap decode(std::vector<uint8_t> bytes,UINT maxSide=480,size_t cap=(4u<<20),UINT maxInput=4000) {
    if(bytes.empty()||bytes.size()>cap)return {};
    ComPtr<IWICImagingFactory> factory;ComPtr<IWICStream> s;ComPtr<IWICBitmapDecoder> d;ComPtr<IWICBitmapFrameDecode> f;
    if(FAILED(CoCreateInstance(CLSID_WICImagingFactory,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&factory)))||
       FAILED(factory->CreateStream(&s))||FAILED(s->InitializeFromMemory(bytes.data(),DWORD(bytes.size())))||
       FAILED(factory->CreateDecoderFromStream(s.Get(),nullptr,WICDecodeMetadataCacheOnDemand,&d))||
       FAILED(d->GetFrame(0,&f)))return {};
    UINT w=0,h=0; if(FAILED(f->GetSize(&w,&h))||!w||!h||w>maxInput||h>maxInput||uint64_t(w)*h>32000000u)return {};
    ComPtr<IWICBitmapSource> src=f;
    if(w>maxSide||h>maxSide) {
        double z=double(maxSide)/std::max(w,h);w=std::max(1u,UINT(w*z));h=std::max(1u,UINT(h*z));ComPtr<IWICBitmapScaler> sc;
        if(FAILED(factory->CreateBitmapScaler(&sc))||FAILED(sc->Initialize(f.Get(),w,h,WICBitmapInterpolationModeFant)))return {};
        src=sc;
    }
    ComPtr<IWICFormatConverter> c; if(FAILED(factory->CreateFormatConverter(&c))||
        FAILED(c->Initialize(src.Get(),GUID_WICPixelFormat32bppRGBA,WICBitmapDitherTypeNone,nullptr,0,WICBitmapPaletteTypeCustom)))return {};
    Bitmap b{w,h,std::vector<uint8_t>(size_t(w)*h*4)};
    if(FAILED(c->CopyPixels(nullptr,w*4,UINT(b.rgba.size()),b.rgba.data())))return {};
    return b;
}
struct Http {
    HINTERNET h=nullptr;
    explicit Http(HINTERNET p):h(p){}
    Http(const Http&)=delete;
    Http& operator=(const Http&)=delete;
    ~Http(){if(h)WinHttpCloseHandle(h);}
    operator HINTERNET()const{return h;}
};
std::vector<uint8_t> coverRaw(HINTERNET ses,const std::atomic_bool& stop,const std::string& url) {
    if(!ses||stop.load(std::memory_order_relaxed))return {};
    auto u=wide(url); if(u.empty()||u.size()>2048)return {};
    URL_COMPONENTSW parts{}; parts.dwStructSize=sizeof(parts);
    parts.dwHostNameLength=parts.dwUrlPathLength=parts.dwExtraInfoLength=DWORD(-1);
    if(!WinHttpCrackUrl(u.c_str(),DWORD(u.size()),0,&parts)||parts.nScheme!=INTERNET_SCHEME_HTTPS||parts.nPort!=443)return {};
    std::wstring host(parts.lpszHostName,parts.dwHostNameLength);
    std::transform(host.begin(),host.end(),host.begin(),[](wchar_t c){return (c>=L'A'&&c<=L'Z')?wchar_t(c+(L'a'-L'A')):c;});
    if(!host.ends_with(L".music.126.net")&&!host.ends_with(L".126.net"))return {};
    std::wstring path(parts.lpszUrlPath,parts.dwUrlPathLength);if(parts.dwExtraInfoLength)path.append(parts.lpszExtraInfo,parts.dwExtraInfoLength);
    Http con(WinHttpConnect(ses,host.c_str(),443,0));if(!con||stop.load(std::memory_order_relaxed))return {};
    Http req(WinHttpOpenRequest(con,L"GET",path.c_str(),nullptr,nullptr,WINHTTP_DEFAULT_ACCEPT_TYPES,WINHTTP_FLAG_SECURE));if(!req)return {};
    DWORD no=WINHTTP_DISABLE_REDIRECTS|WINHTTP_DISABLE_COOKIES|WINHTTP_DISABLE_AUTHENTICATION;
    if(!WinHttpSetOption(req,WINHTTP_OPTION_DISABLE_FEATURE,&no,sizeof(no)))return {};
    if(stop.load(std::memory_order_relaxed)||!WinHttpSendRequest(req,WINHTTP_NO_ADDITIONAL_HEADERS,0,nullptr,0,0,0)||
       stop.load(std::memory_order_relaxed)||!WinHttpReceiveResponse(req,nullptr))return {};
    DWORD status=0,n=sizeof(status);if(!WinHttpQueryHeaders(req,WINHTTP_QUERY_STATUS_CODE|WINHTTP_QUERY_FLAG_NUMBER,nullptr,&status,&n,nullptr)||status!=200)return {};
    std::vector<uint8_t> bytes;std::array<uint8_t,16384> scratch{};
    auto deadline=Clock::now()+std::chrono::seconds(6);
    while(!stop.load(std::memory_order_relaxed)&&Clock::now()<deadline) {DWORD got=0;if(!WinHttpReadData(req,scratch.data(),DWORD(scratch.size()),&got))return {};
        if(!got)return bytes;if(bytes.size()+got>(4u<<20))return {};
        bytes.insert(bytes.end(),scratch.begin(),scratch.begin()+got);}
    return {};
}
Bitmap demoCover(size_t key,UINT side=480) {
    struct Palette { std::array<float,3> sky, deep, sun; };
    const std::array<Palette,6> colors{{
        {{.81f,.50f,.39f},{.20f,.09f,.16f},{1.f,.83f,.57f}},
        {{.22f,.47f,.56f},{.07f,.15f,.26f},{.48f,.91f,.84f}},
        {{.39f,.40f,.74f},{.12f,.11f,.32f},{.79f,.84f,1.f}},
        {{.81f,.54f,.29f},{.28f,.15f,.11f},{1.f,.82f,.48f}},
        {{.51f,.34f,.66f},{.20f,.10f,.29f},{.93f,.65f,.90f}},
        {{.28f,.47f,.68f},{.11f,.19f,.36f},{.66f,.88f,1.f}}
    }};
    const auto& c=colors[key%colors.size()];
    Bitmap b{side,side,std::vector<uint8_t>(size_t(side)*side*4)};
    const double sunX=std::array{.64,.35,.56,.65,.42,.58}[key%6];
    const double sunY=std::array{.38,.39,.26,.50,.43,.31}[key%6];
    const auto ease=[](double v){v=std::clamp(v,0.,1.);return v*v*(3-2*v);};
    for(UINT y=0;y<side;++y)for(UINT x=0;x<side;++x) {
        const double u=(x+.5)/side,v=(y+.5)/side;
        const double r=std::hypot(u-sunX,v-sunY);
        const double phase=.6*double(key);
        const double ridgeline=.63+.075*std::sin(u*7.3+phase)+.036*std::sin(u*16.8-2*phase)+.011*std::cos(u*47.);
        const double close=.84+.067*std::sin(u*8.-phase)+.032*std::sin(u*19.+phase);
        const double rim=ease((v-ridgeline)*465.);
        const double nearSilhouette=ease((v-close)*465.);
        const double sunDisc=1.-ease((r-(.122+.012*(key%3)))*400.);
        const double halo=std::exp(-r*r*15.);
        const double shore=rim*(1.-nearSilhouette);
        const double water=shore*.07*(.5+.5*std::sin(140*v+std::sin(6*u)))*
            std::max(0.,1.-std::abs(u-sunX)/(0.11+.4*std::max(0.,v-.55)));
        const uint32_t n=(uint32_t((x+31)*199903) ^ uint32_t((y+7)*184571))*213731u;
        const double grain=double((n^(n>>13))&255)/255.-.5;
        const auto i=(size_t(y)*side+x)*4;
        for(int j=0;j<3;++j){
            double val=c.deep[j]+(c.sky[j]-c.deep[j])*std::clamp(.44+v*.44+halo*.33,0.,1.);
            val=val*(1.-sunDisc)+c.sun[j]*sunDisc;
            val=val*(1.-rim)+rim*(c.deep[j]*(.94 + water)+water*c.sun[j]);
            val=val*(1.-nearSilhouette)+nearSilhouette*c.deep[j]*.65;
            b.rgba[i+j]=uint8_t(std::clamp((val+grain*.027)*255.,0.,255.));
        }
        b.rgba[i+3]=255;
    }return b;
}
Bitmap fillCrop(const Bitmap& in,UINT w,UINT h) {
    if(!in.w||!in.h||!w||!h)return {};
    Bitmap out{w,h,std::vector<uint8_t>(size_t(w)*h*4)};
    const float z=std::min(float(in.w)/w,float(in.h)/h);
    const float xo=(float(in.w)-w*z)*.5f,yo=(float(in.h)-h*z)*.5f;
    for(UINT y=0;y<h;++y){
        const float sy=std::clamp(yo+(y+.5f)*z-.5f,0.f,float(in.h-1));const UINT y0=UINT(sy),y1=std::min(y0+1,in.h-1);
        const float fy=sy-y0;
        for(UINT x=0;x<w;++x){
            const float sx=std::clamp(xo+(x+.5f)*z-.5f,0.f,float(in.w-1));const UINT x0=UINT(sx),x1=std::min(x0+1,in.w-1);
            const float fx=sx-x0;
            const auto a=(size_t(y0)*in.w+x0)*4,b=(size_t(y0)*in.w+x1)*4,c=(size_t(y1)*in.w+x0)*4,d=(size_t(y1)*in.w+x1)*4,t=(size_t(y)*w+x)*4;
            for(UINT k=0;k<3;++k){
                auto sample=[&](size_t p){const float u=in.rgba[p+3]/255.f;return in.rgba[p+k]*u+20.f*(1.f-u);};
                out.rgba[t+k]=uint8_t(std::clamp(std::lerp(std::lerp(sample(a),sample(b),fx),std::lerp(sample(c),sample(d),fx),fy),0.f,255.f)+.5f);
            }
            out.rgba[t+3]=255;
        }
    }
    return out;
}
unsigned packRgb(float r,float g,float b){
    const auto b8=[](float x){return unsigned(std::lround(std::clamp(x,0.f,255.f)));};
    return (b8(r)<<16)|(b8(g)<<8)|b8(b);
}
struct AlbumPalette { unsigned primary=0,secondary=0; };
AlbumPalette albumPalette(const Bitmap& b) {
    if(b.rgba.empty())return {};
    struct Bin{float vote=0,r=0,g=0,b=0;};std::array<Bin,24> bins{};
    const auto step=std::max(1u,std::min(b.w,b.h)/48u);
    for(UINT y=0;y<b.h;y+=step)for(UINT x=0;x<b.w;x+=step){
        const auto i=(size_t(y)*b.w+x)*4;float r=b.rgba[i],g=b.rgba[i+1],p=b.rgba[i+2];
        const float hi=std::max({r,g,p}),lo=std::min({r,g,p}),chroma=hi-lo;
        if(b.rgba[i+3]<190||chroma<22.f||hi<46.f)continue;
        float hue=hi==r?(g-p)/chroma:hi==g?2.f+(p-r)/chroma:4.f+(r-g)/chroma;
        if(hue<0)hue+=6;
        auto& bin=bins[std::min(23,int(hue*4.f))];
        float weight=.2f+.8f*(chroma/255.f);
        bin.vote+=weight;bin.r+=r*weight;bin.g+=g*weight;bin.b+=p*weight;
    }
    int first=0,second=-1;
    for(int i=1;i<24;++i)if(bins[i].vote>bins[first].vote)first=i;
    if(bins[first].vote<1)return {};
    for(int i=0;i<24;++i){int d=std::abs(first-i);d=std::min(d,24-d);if(d>=3&&bins[i].vote>bins[first].vote*.12f&&(second<0||bins[i].vote>bins[second].vote))second=i;}
    const auto color=[](const Bin& n){const float r=n.r/n.vote,g=n.g/n.vote,b=n.b/n.vote;
        const float gain=std::clamp(203.f/std::max({r,g,b}),.87f,1.65f);return packRgb(r*gain,g*gain,b*gain);};
    return {color(bins[first]),second<0?0:color(bins[second])};
}
struct Covers {
    static constexpr UINT thumbSide=192,largeSide=480,playbackSide=cover_variant::playbackSide;
    static constexpr std::string_view playbackPrefix="playback-art:";
    static constexpr size_t softBytes=12u<<20,hardBytes=24u<<20,idleBytes=4u<<20;
    static constexpr uint64_t liveFrames=3;
    using Load=std::function<Bitmap(const std::string&,UINT)>;
    struct Entry {
        ComPtr<ID3D11ShaderResourceView> srv;
        bool pending=false;
        uint64_t touched=0,visible=0;
        Clock::time_point seenSince{},visibleAt{},retry{};
        size_t bytes=0;
        AlbumPalette palette{};
    };
    struct Art {Entry thumb,large;};
    struct Image {Bitmap pixels;AlbumPalette palette;};
    struct Job {std::string url;bool large=false;size_t worker=0;std::future<Image> result;};
    std::unordered_map<std::string,Art> map;
    std::vector<Job> pending;
    std::array<Worker,3> workers;
    Load loader;
    uint64_t clock=0,frame=0,uploads=0,loads=0;
    size_t bytes=0;
    Clock::time_point stamp=Clock::now(),nextAdmission{},nextSweep{},idleSince{};
    ID3D11Device* device=nullptr;
    static Entry& tier(Art& art,bool large){return large?art.large:art.thumb;}
    bool live(const Entry& e) const {return e.touched!=0&&frame-e.visible<=liveFrames;}
    void touch(Entry& e){
        if(!e.touched||frame-e.visible>1)e.seenSince=stamp;
        e.touched=++clock;e.visible=frame;e.visibleAt=stamp;
    }
    void release(Entry& e){e.srv.Reset();bytes-=e.bytes;e.bytes=0;}
    // Round 4: drop every GPU texture while keeping the tiny URL->palette /
    // timestamp metadata so a foreground restore can reload from disk.
    void releaseGpu(){
        for(auto& [url,art]:map){
            release(art.thumb);release(art.large);
            art.thumb.pending=false;art.large.pending=false;
        }
        pending.clear();
        bytes=0;
        idleSince={};
    }
    void trim(size_t target,const Entry* keep=nullptr){
        while(bytes>target){
            Entry* cold=nullptr;
            for(auto& [url,art]:map){
                if(url=="account-qr")continue;
                for(auto* e:{&art.thumb,&art.large}){
                    if(e==keep||!e->srv||e->pending||live(*e))continue;
                    if(!cold||e->touched<cold->touched)cold=e;
                }
            }
            if(!cold)break;
            release(*cold);
        }
    }
    void sweep(bool idle){
        if(stamp<nextSweep)return;
        nextSweep=stamp+std::chrono::seconds(2);
        for(auto i=map.begin();i!=map.end();){
            auto& art=i->second;
            if(i->first=="account-qr"){++i;continue;}
            for(auto* e:{&art.thumb,&art.large})
                if(e->srv&&!e->pending&&!live(*e)&&stamp-e->visibleAt>std::chrono::seconds(70))release(*e);
            const auto recent=std::max({art.thumb.visibleAt,art.large.visibleAt,art.thumb.retry,art.large.retry});
            if(!art.thumb.srv&&!art.large.srv&&!art.thumb.pending&&!art.large.pending&&
               !live(art.thumb)&&!live(art.large)&&(map.size()>260||stamp-recent>std::chrono::minutes(2)))i=map.erase(i);
            else ++i;
        }
        trim(idle?idleBytes:softBytes);
    }
    std::string trayThumbWant, trayThumbReady, trayThumbChecked;
    Bitmap trayThumb;
    bool upload(const std::string& url,const Bitmap& b,bool large=false,const AlbumPalette* decodedColors=nullptr) {
        if(!device||!b.w||!b.h||b.rgba.empty()||b.rgba.size()>hardBytes)return false;
        if(!trayThumbWant.empty()&&(url==trayThumbWant||url==std::string(playbackPrefix)+trayThumbWant)&&trayThumbReady!=trayThumbWant){
            trayThumb=fillCrop(b,96,96);
            trayThumbReady=trayThumbWant;
        }
        auto& e=tier(map[url],large);
        const size_t held=e.bytes,newBytes=b.rgba.size();
        if(newBytes>held){
            const size_t extra=newBytes-held;
            trim(hardBytes-extra,&e);
            if(bytes>hardBytes-extra)return false;
        }
        D3D11_TEXTURE2D_DESC d{};d.Width=b.w;d.Height=b.h;d.ArraySize=d.MipLevels=1;d.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count=1;d.Usage=D3D11_USAGE_IMMUTABLE;d.BindFlags=D3D11_BIND_SHADER_RESOURCE;
        const D3D11_SUBRESOURCE_DATA init{b.rgba.data(),b.w*4,0};ComPtr<ID3D11Texture2D> tx;
        ComPtr<ID3D11ShaderResourceView> srv;
        if(FAILED(device->CreateTexture2D(&d,&init,&tx))||FAILED(device->CreateShaderResourceView(tx.Get(),nullptr,&srv)))return false;
        bytes=bytes-e.bytes+newBytes;e.bytes=newBytes;e.srv=std::move(srv);
        e.palette=decodedColors?*decodedColors:albumPalette(b);
        if(!e.touched)touch(e);
        ++uploads;
        return true;
    }
    void admit(){
        if(!loader||pending.size()>=workers.size()||stamp<nextAdmission)return;
        nextAdmission=stamp+std::chrono::milliseconds(16);
        struct Want {const std::string* url;Entry* e;bool large;};
        // Keep the best candidate for each URL. Thumb and player never queue duplicate network work.
        std::vector<Want> wants;
        auto wanted=[&](Entry& e){
            return e.touched&&frame-e.visible<=1&&stamp-e.seenSince>=std::chrono::milliseconds(55)&&
                   !e.srv&&!e.pending&&stamp>=e.retry;
        };
        for(auto& [url,art]:map){
            if(url=="account-qr"||url.starts_with("demo:")||art.thumb.pending||art.large.pending)continue;
            if(wanted(art.large))wants.push_back({&url,&art.large,true});
            else if(!art.large.srv&&wanted(art.thumb))wants.push_back({&url,&art.thumb,false});
        }
        std::sort(wants.begin(),wants.end(),[](const Want& a,const Want& b){
            if(a.large!=b.large)return a.large>b.large;
            return a.e->seenSince!=b.e->seenSince?a.e->seenSince<b.e->seenSince:a.e->touched<b.e->touched;
        });
        std::array<bool,3> busy{};
        for(auto& job:pending)busy[job.worker]=true;
        size_t i=0;
        for(size_t w=0;w<workers.size()&&i<wants.size();++w)if(!busy[w]){
            const auto& want=wants[i++];
            const UINT size=want.url->starts_with(playbackPrefix)?playbackSide:want.large?largeSide:thumbSide;
            auto future=workers[w].post([f=loader,url=*want.url,size]{
                auto b=f(url,size);auto colors=albumPalette(b);
                return Image{std::move(b),colors};
            });
            want.e->pending=true;++loads;
            pending.push_back({*want.url,want.large,w,std::move(future)});
        }
    }
    void tick(bool hidden=false,Clock::time_point now=Clock::now()) {
        ++frame;stamp=now;
        if(hidden){if(idleSince==Clock::time_point{})idleSince=stamp;}
        else idleSince={};
        const bool idle=hidden&&stamp-idleSince>=std::chrono::seconds(2);
        for(size_t i=0;i<pending.size();) {
            auto& job=pending[i];
            if(job.result.wait_for(std::chrono::milliseconds(0))!=std::future_status::ready){++i;continue;}
            auto it=map.find(job.url);
            if(it!=map.end()){
                auto& e=tier(it->second,job.large);
                try {
                    auto ready=job.result.get();
                    // Decode and palette work was off-thread. Outdated results
                    // are already cached on disk, so skip their GPU allocation.
                    if(ready.pixels.w){
                        if(!hidden&&live(e)&&!upload(job.url,ready.pixels,job.large,&ready.palette))
                            e.retry=stamp+std::chrono::seconds(3);
                    }else e.retry=stamp+std::chrono::seconds(20);
                }catch(...){e.retry=stamp+std::chrono::seconds(20);}
                e.pending=false;
            }
            pending.erase(pending.begin()+i);
        }
        trim(idle?idleBytes:softBytes);
        sweep(idle);
        if(!hidden)admit();
    }
    ImTextureID resident(const std::string& url,bool large=false) {
        const auto it=map.find(url);
        if(it==map.end())return 0;
        auto& e=tier(it->second,large);
        if(!e.srv)return 0;
        touch(e);return reinterpret_cast<ImTextureID>(e.srv.Get());
    }
    ImTextureID get(const std::string& url,float pixels=0.f) {
        if(url.empty())return 0;
        if(url=="account-qr")return resident(url);
        const bool playback=url.starts_with(playbackPrefix);
        const std::string_view base=playback?std::string_view(url).substr(playbackPrefix.size()):std::string_view(url);
        const bool large=playback||pixels>float(thumbSide)*1.06f;
        auto& art=map[url];
        auto& active=tier(art,large);
        touch(active);
        if(active.srv)return reinterpret_cast<ImTextureID>(active.srv.Get());
        auto& alternate=tier(art,!large);
        if(base.starts_with("demo:")){
            if(stamp>=active.retry&&!upload(url,demoCover(base.size()>5?unsigned(base[5]-'0'):0,playback?playbackSide:large?largeSide:thumbSide),large))
                active.retry=stamp+std::chrono::seconds(3);
            if(active.srv)return reinterpret_cast<ImTextureID>(active.srv.Get());
        }
        // Pin and display the decoded thumb while a larger render is fetching.
        if(alternate.srv){touch(alternate);return reinterpret_cast<ImTextureID>(alternate.srv.Get());}
        return 0;
    }
    ImTextureID playback(const std::string& url,float pixels) {
        if(url.empty())return 0;
        auto key=std::string(playbackPrefix)+url;
        if(auto tex=get(key,pixels))return tex;
        // Retain an already visible normal cover without scheduling an extra
        // network request while the high-resolution version is on its way.
        if(auto tex=resident(url,true))return tex;
        return resident(url);
    }
    AlbumPalette palette(const std::string& url) const {
        auto it=map.find(url);
        if(it==map.end())return {};
        return it->second.large.palette.primary?it->second.large.palette:it->second.thumb.palette;
    }
};
bool CoverCacheOfflineTest(){
    // Full-size covers used to exceed the old 20 MiB limit after 22 entries.
    // Exercise a larger working set on D3D without HTTP or the user's data.
    ComPtr<ID3D11Device> device;
    constexpr D3D_FEATURE_LEVEL feature=D3D_FEATURE_LEVEL_11_0;
    if(FAILED(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_WARP,nullptr,0,&feature,1,D3D11_SDK_VERSION,&device,nullptr,nullptr)))return false;
    Covers cache;cache.device=device.Get();
    const auto thumb=demoCover(0,Covers::thumbSide),large=demoCover(1,Covers::largeSide);
    std::vector<std::pair<std::string,ImTextureID>> drawn;
    auto add=[&](std::string key,const Bitmap& b){
        cache.touch(cache.map[key].thumb);
        if(!cache.upload(key,b))return false;
        drawn.emplace_back(key,cache.resident(key));return drawn.back().second!=0;
    };
    auto stable=[&]{
        for(auto& [key,tex]:drawn)if(cache.resident(key)!=tex)return false;
        return true;
    };
    // Derive the working set from the configured budgets instead of fixed counts, so the test
    // keeps exercising the soft/hard/idle transitions when the budgets are tuned.
    const size_t thumbSize=size_t(thumb.w)*thumb.h*4, largeSize=size_t(large.w)*large.h*4;
    const size_t nThumb=std::max<size_t>(4,Covers::softBytes/thumbSize+6);
    const size_t largeBudget=std::max<size_t>(largeSize*4,Covers::hardBytes-Covers::softBytes-2*largeSize);
    const size_t nLarge=std::max<size_t>(2,largeBudget/largeSize);
    for(size_t i=0;i<nThumb;++i)if(!add("thumb-"+std::to_string(i),thumb))return false;
    for(size_t i=0;i<nLarge;++i)if(!add("large-"+std::to_string(i),large))return false;
    if(cache.bytes<=Covers::softBytes||cache.bytes>Covers::hardBytes)return false;
    for(int i=0;i<9;++i){cache.tick();if(!stable())return false;}
    // Admission stops at the hard limit instead of cycling through the art
    // already visible in the sidebar, content and queue.
    bool saturated=false;
    for(int i=0;i<30&&!saturated;++i)saturated=!add("extra-"+std::to_string(i),large);
    if(!saturated||cache.bytes>Covers::hardBytes||!stable())return false;
    // Once the views are closed, normal eviction returns to the soft budget.
    for(int i=0;i<8;++i)cache.tick();
    if(cache.bytes>Covers::softBytes)return false;
    std::atomic_uint calls{0},requestSize{0};Covers demand;demand.device=device.Get();
    demand.loader=[&](const std::string&,UINT size){++calls;requestSize=size;return Bitmap{2,2,std::vector<uint8_t>(16,255)};};
    auto t=Clock::now();
    for(int i=0;i<50;++i){
        t+=std::chrono::milliseconds(12);demand.tick(false,t);
        demand.get("test-fast-"+std::to_string(i),55.f);
    }
    if(demand.loads||calls.load())return false;
    const std::string kept="test-both-tiers";
    for(int i=0;i<8;++i){t+=std::chrono::milliseconds(12);demand.tick(false,t);demand.get(kept,55.f);demand.get(kept,420.f);}
    if(demand.loads!=1||demand.pending.size()>1)return false;
    if(!demand.pending.empty()&&demand.pending.front().result.wait_for(std::chrono::seconds(2))!=std::future_status::ready)return false;
    demand.tick(false,t+std::chrono::milliseconds(17));
    const auto a=demand.get(kept,55.f),b=demand.get(kept,420.f);
    if(!a||a!=b||calls.load()!=1||requestSize.load()!=Covers::largeSide)return false;
    if(demand.playback(kept,660.f)!=a)return false; // Keep the normal SRV during upgrade.
    auto hdKey=std::string(Covers::playbackPrefix)+kept;
    for(int i=2;i<10;++i){
        demand.tick(false,t+std::chrono::milliseconds(17*i));
        demand.playback(kept,660.f);
    }
    if(demand.loads!=2||demand.pending.size()>1)return false;
    if(!demand.pending.empty()&&demand.pending.front().result.wait_for(std::chrono::seconds(2))!=std::future_status::ready)return false;
    demand.tick(false,t+std::chrono::milliseconds(180));
    if(!demand.resident(hdKey,true)||demand.playback(kept,660.f)==a||calls.load()!=2||
       requestSize.load()!=Covers::playbackSide||demand.get(kept,55.f)!=a)return false;
    const size_t prior=cache.bytes;
    for(int i=0;i<4;++i)cache.tick(true,t+std::chrono::seconds(i));
    return prior>Covers::idleBytes&&cache.bytes<=Covers::idleBytes;
}
std::filesystem::path prefPath() {
    wchar_t buf[32768]{}; auto n=GetEnvironmentVariableW(L"LOCALAPPDATA",buf,DWORD(std::size(buf)));
    return n>0&&n<std::size(buf)?std::filesystem::path(buf)/L"NeteaseMusic"/L"player-v1.txt":std::filesystem::path{};
}
struct Pref {
    bool dark=true,shuffle=false;int repeat=0,index=-1;double volume=.70,position=0;
    std::vector<Track> savedTracks;
    std::filesystem::path path=prefPath();
    void read(){
        if(path.empty())return;std::error_code e; auto n=std::filesystem::file_size(path,e);
        if(e||n>524288)return;std::ifstream in(path,std::ios::binary);
        int ver=0;size_t count=0;if(!(in>>ver>>dark>>volume>>shuffle>>repeat>>index>>position>>count)||ver!=1||count>500){*this={};return;}
        volume=std::isfinite(volume)?std::clamp(volume,0.,1.):.7;repeat=std::clamp(repeat,0,2);
        position=std::isfinite(position)?std::clamp(position,0.,72000.):0.;
        for(size_t i=0;i<count;i++){
            Track t;
            if(!(in>>std::quoted(t.id)>>std::quoted(t.title)>>std::quoted(t.artist)>>std::quoted(t.album)>>std::quoted(t.cover)>>t.duration>>std::quoted(t.media))){savedTracks.clear();break;}
            if(!t.id.empty())savedTracks.push_back(std::move(t));
        }
        size_t metadata=0;std::string section;
        if(savedTracks.size()==count&&(in>>section>>metadata)&&section=="track-meta-1"&&metadata==count){
            for(auto& t:savedTracks){
                std::string id,sid,albumMid,artistMid;double gain=0,peak=0;
                if(!(in>>std::quoted(id)>>std::quoted(sid)>>std::quoted(albumMid)>>std::quoted(artistMid)>>gain>>peak))break;
                if(id!=t.id)break;
                t.songId=std::move(sid);t.albumMid=std::move(albumMid);t.artistMid=std::move(artistMid);
                if(std::isfinite(gain)&&std::isfinite(peak)&&peak>=0&&peak<=8&&std::abs(gain)<=45){t.gainDb=gain;t.peak=peak;}
            }
        }
        size_t locals=0;std::string localSection;
        if(in>>localSection>>locals&&localSection=="track-local-1"&&locals<=savedTracks.size()){
            for(size_t i=0;i<locals;i++){
                std::string id,localPath;
                if(!(in>>std::quoted(id)>>std::quoted(localPath)))break;
                for(auto& t:savedTracks)if(t.id==id&&t.localPath.empty()){t.localPath=std::move(localPath);break;}
            }
        }
    }
    void save()const{
        if(path.empty())return;std::error_code ec;std::filesystem::create_directories(path.parent_path(),ec);if(ec)return;
        auto temp=path;temp+=L".tmp";std::ofstream out(temp,std::ios::binary|std::ios::trunc);
        const auto count=std::min<size_t>(500,savedTracks.size());
        out<<1<<' '<<dark<<' '<<volume<<' '<<shuffle<<' '<<repeat<<' '<<index<<' '<<position<<' '<<count<<'\n';
        for(size_t i=0;i<count;i++){const auto& t=savedTracks[i];out<<std::quoted(t.id)<<' '<<std::quoted(t.title)<<' '<<std::quoted(t.artist)<<' '<<std::quoted(t.album)<<' '<<std::quoted(t.cover)<<' '<<t.duration<<' '<<std::quoted(t.media)<<'\n';}
        out<<"track-meta-1 "<<count<<'\n';
        for(size_t i=0;i<count;++i){const auto& t=savedTracks[i];out<<std::quoted(t.id)<<' '<<std::quoted(t.songId)<<' '<<std::quoted(t.albumMid)<<' '<<std::quoted(t.artistMid)<<' '<<t.gainDb<<' '<<t.peak<<'\n';}
        size_t locals=0;for(size_t i=0;i<count;++i)if(!savedTracks[i].localPath.empty())++locals;
        out<<"track-local-1 "<<locals<<'\n';
        for(size_t i=0;i<count;++i){const auto& t=savedTracks[i];if(!t.localPath.empty())out<<std::quoted(t.id)<<' '<<std::quoted(t.localPath)<<'\n';}
        out.close();if(out)MoveFileExW(temp.c_str(),path.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH);
    }
};
std::vector<Track> demoTracks() {
    return {{"demo0","海边日落","声场档案","云的边界","demo:0",246},{"demo1","蓝色房间","Sora Valley","Blue Hour","demo:1",202},
            {"demo2","月光公路","North Pier","Slow Signals","demo:2",223},{"demo3","夏末的风","林间电台","晚风穿过街道","demo:3",233},
            {"demo4","透明的夜","Nocturne Studio","Ultraviolet","demo:4",198},{"demo5","天亮之前","白昼计划","长途列车","demo:5",257}};
}
template<class P> void cancelProviderJobs(P& p){ if constexpr(requires {p.cancelPending();})p.cancelPending(); }
template<class V> void setPlainLyrics(V& v,std::string s){if constexpr(requires {v.unsyncedLyrics;})v.unsyncedLyrics=std::move(s);}
struct App {
    struct Media {uint64_t request;std::string url,quality;double gainDb=0,peak=0;PlaybackErrorKind errorKind=PlaybackErrorKind::None;};
    bool fontsChanged=true;bool viewDirty=true; std::unordered_set<std::string> likedIds;
    bool demo=false,pendingLogin=false,playRequested=true,restorePending=false,accountChanging=false;
    // Round 4 background-first state.
    bool uiShown=false;        // first foreground display: UI-only data loads start here
    bool uiBackground=false;   // window hidden/minimized/occluded: no UI rendering, no UI-only requests
    bool lyricsVisible=false;  // player/lyrics page is on screen (reported by the view)
    bool saveDirty=false;      // pref state changed since the last save
    std::string lyricsFor;     // track id whose lyrics were requested/loaded in this session
    std::unordered_map<std::string,std::string> lyricCache; // last few lyric bodies, bounded
    bool requestedSeek=false,nextQueued=false; double resumePosition=0;
    uint64_t request=0,audioGen=0,loggedGen=0;
    playback::VipSkipState vipSkip;
    AudioState loggedState=AudioState::Idle;
    Clock::time_point playStarted{}, firstClockAt{}; bool clockAdvanced=false;
    Clock::time_point nextPoll{},nextSave{};
    ViewState v;Pref pref;Appearance appearance;bool appearanceDirty=false;Clock::time_point appearanceSave{};
    std::vector<Track> recommendations,likes,results,queue;
    std::vector<Track> localTracks;
    std::future<std::vector<Track>> fLocalScan;
    Worker localWorker;
    bool localScanning=false,localPlayback=false;
    std::vector<int> history;
    std::shared_ptr<IMusicProvider> provider;
    // Windows SMTC (system media controls). UI-thread only; see smtc.hpp.
    struct SmtcArtworkResult { std::uint64_t serial=0; std::shared_ptr<const SmtcThumbnail> thumb; };
    std::unique_ptr<SmtcManager> smtc;
    Worker smtcArtWorker;
    std::future<SmtcArtworkResult> fSmtcArt;
    std::uint64_t smtcSerial=0;
    std::string smtcMetaKey;
    std::int64_t smtcLastTimelineMs=-1;
    bool smtcTimelineDirty=true, smtcInitFailed=false;
    SmtcPlayback smtcLastPlayback=SmtcPlayback::Stopped;
    std::function<void(bool)> systemMediaModeChanged;
    // Created on first actual playback/settings use: constructing it starts Media Foundation
    // worker threads (measured ~6 threads), which idle/demo sessions do not need.
    std::unique_ptr<AudioPlayer> audio;
    float audioVolumePending=.7f; bool audioFadePending=true; int audioBalancePending=2;
    AudioPlayer& aud(){
        if(!audio){
            audio=std::make_unique<AudioPlayer>();
            audio->setVolume(audioVolumePending);audio->setPlaybackFade(audioFadePending);audio->setVolumeBalance(audioBalancePending);
            audio->setBackground(uiBackground);
        }
        return *audio;
    }
    bool hasAudio() const{return audio!=nullptr;}
    void* audioWakeEvent() const{return audio?audio->wakeEvent():nullptr;}
    std::unique_ptr<AppPeakMeter> audioMeter; bool meterObserved=false;
    // Shared WinHTTP session owned outside thread_local so WinHttpCloseHandle
    // never runs under DLL_THREAD_DETACH / OS loader lock during shutdown.
    std::shared_ptr<Http> coverHttp;
    std::shared_ptr<std::atomic_bool> coverStop=std::make_shared<std::atomic_bool>(false);
    Covers covers;
    Worker worker;
    Worker cacheWorker;
    Worker fontCatalogWorker;
    std::future<std::vector<SystemFontFamily>> fSystemFonts;
    bool fontCatalogLoaded=false,forceFontRefresh=false;
    std::vector<std::string> fontLabelSamples;
    std::shared_ptr<CoverDiskCache> coverDisk;
    std::future<CoverDiskCache::Usage> fCache;
    std::future<std::pair<std::wstring,CoverDiskCache::Usage>> fCacheDirectory;
    bool cacheWasClear=false;
    Worker mediaWorker;
    Worker accountWorker;
    Worker searchWorker,likesWorker;
    Worker lyricWorker;
    Worker ownPlaylistWorker,savedPlaylistWorker,playlistTrackWorker,commentWorker,likeWriteWorker,chartWorker,discoverWorker;
    struct LikeResult {Track track;bool on=false;};
    std::future<LikeResult> fLikeWrite;
    std::future<std::vector<Playlist>> fOwnPlaylists,fSavedPlaylists,fCharts,fDiscover;
    std::future<std::pair<std::string,std::vector<Track>>> fPlaylistTracks;
    std::future<std::pair<std::string,CommentPage>> fComments;
    std::vector<Playlist> ownPlaylists,savedPlaylists,charts,discoverPlaylists;
    std::string detailKey;
    std::vector<Track> playlistTracks;
    std::vector<ViewComment> hotComments,latestComments;
    std::string commentMid,commentCursor;
    bool commentsOpen=false;
    Worker interludeWorker;
    std::future<std::pair<std::string,CommentPage>> fInterlude;
    std::future<std::vector<Track>> fRecs,fLikes;
    struct WallpaperLoad { std::filesystem::path path;Bitmap bitmap;Bitmap thumb;uint64_t request;bool activate=true; };
    HWND mainWindow=nullptr;Worker wallpaperWorker;std::future<WallpaperLoad> fWallpaper;Bitmap wallpaperImage,wallpaperThumbImage;uint64_t wallpaperRevision=0,wallpaperThumbRevision=0,wallpaperRequest=0;bool wallpaperLoadActivates=false;
    std::array<float,3> accentNow{},secondaryNow{},backdropA{},backdropB{};bool initialColors=true;Clock::time_point lastColorTick=Clock::now();
    std::string paletteCover;
    AlbumPalette lastCoverPalette{};
    std::future<std::pair<std::string,std::vector<Track>>> fSearch;
    Worker albumsWorker,artistsWorker,catalogWorker,purchasesWorker,artistAlbumsWorker;
    std::future<std::vector<Playlist>> fSearchAlbums,fSearchArtists,fPurchasedAlbums;
    std::future<std::pair<std::string,std::vector<Playlist>>> fArtistAlbums;
    std::string artistAlbumMid;
    struct CatalogResult {std::string key;CatalogDetail detail;};
    std::future<CatalogResult> fCatalog;
    std::string albumQuery,artistQuery;
    bool radioQueue=false;
    bool radioWaiting=false;
    bool radioAutoSuppressed=false;
    Clock::time_point radioRetryAfter{};
    std::vector<Track> radioStock;
    static constexpr int radioBatchSize=5;
    std::future<std::vector<Track>> fRadioFill;
    Worker radioWorker;
    std::future<Media> fMedia;
    std::future<std::pair<uint64_t,std::string>> fLyrics;

    std::future<Login> fLogin;
    std::future<Account> fAccount,fProfile;
    std::future<void> fLogout;
    struct PlaylistEdit {std::string op,id;};
    Worker playlistEditWorker;
    std::future<PlaylistEdit> fPlaylistEdit;
    Worker listenWorker;
    Worker listenServerWorker;
    listensync::ListenSync listenSync;
    listensync::ServerData serverListenData;
    std::future<ListenUploadOutcome> fListenUpload;
    std::future<listensync::ServerData> fListenServer;
    std::string listenUploadingId;
    std::string listenWeblogStartSession;
    std::string listenAccountId;
    std::string listenAccountKey;
    std::string playContextLabel="播放队列", playContextId;
    Clock::time_point nextListenUpload{}, nextListenStats{}, listenServerFetchedAt{}, nextListenVerify{};
    // A1: keep rendering at full rate while any async request is in flight so results arrive
    // at the same latency as before. Returns true if any watched future is valid.
    bool hasPendingWork() const {
        return fSystemFonts.valid()||fCache.valid()||fCacheDirectory.valid()||fLikeWrite.valid()||
               fOwnPlaylists.valid()||fSavedPlaylists.valid()||fCharts.valid()||fDiscover.valid()||
               fPlaylistTracks.valid()||fComments.valid()||fInterlude.valid()||fRecs.valid()||fLikes.valid()||
               fWallpaper.valid()||fSearch.valid()||fSearchAlbums.valid()||fSearchArtists.valid()||
               fPurchasedAlbums.valid()||fArtistAlbums.valid()||fCatalog.valid()||fRadioFill.valid()||
               fMedia.valid()||fLyrics.valid()||fLogin.valid()||fAccount.valid()||fProfile.valid()||
               fLogout.valid()||fPlaylistEdit.valid()||fLocalScan.valid()||fListenUpload.valid()||fListenServer.valid();
    }
    // True while the Covers worker pool still has image decodes/uploads in flight.
    std::unordered_map<std::string,std::vector<Track>> demoPlaylistOverrides;
    std::string editVisibleId;
    unsigned demoPlaylistSerial=0;
    Clock::time_point libraryNoticeUntil{};
    std::string searchText;
    std::shared_ptr<std::atomic_uint64_t> cancelSearch=std::make_shared<std::atomic_uint64_t>(0);
    explicit App(std::string base,bool sample):demo(sample),provider(sample?nullptr:makeMusicProvider(std::move(base))){
        if(!demo){
            appearance.read();
            v.cacheLimit=int(appearance.cacheLimit);v.interfaceFont=int(appearance.interfaceFont);v.lyricFont=int(appearance.lyricFont);
            v.interfaceFontFamily=utf8(appearance.interfaceFontFamily);v.lyricFontFamily=utf8(appearance.lyricFontFamily);
            v.interfaceFontPercent=int(appearance.interfaceFontPercent);v.lyricFontPercent=int(appearance.lyricFontPercent);
            v.lyricSize=int(appearance.lyricSize);v.musicQuality=int(appearance.musicQuality);v.waveProgress=appearance.waveProgress!=0;
            v.backdropMode=int(appearance.dynamicBackdrop);
            v.interludeComments=appearance.interludeComments!=0;
            v.playbackFade=appearance.playbackFade!=0;v.volumeBalance=int(appearance.volumeBalance);
            audioFadePending=v.playbackFade;audioBalancePending=int(v.volumeBalance);if(audio){audio->setPlaybackFade(v.playbackFade);audio->setVolumeBalance(v.volumeBalance);}
            v.cacheFolder=utf8(appearance.coverCacheBase);
            auto disk=coverDisk=std::make_shared<CoverDiskCache>(std::uintmax_t(cacheSizesMiB[v.cacheLimit])<<20,
                                                                std::filesystem::path(appearance.coverCacheBase));
            if(HINTERNET h=WinHttpOpen(L"NeteaseMusic/0.1",WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,nullptr,nullptr,0)){
                if(WinHttpSetTimeouts(h,1500,1500,2000,2000))coverHttp=std::make_shared<Http>(h);
                else WinHttpCloseHandle(h);
            }
            HINTERNET coverSession=coverHttp?coverHttp->h:nullptr;
            auto stopFlag=coverStop;
            covers.loader=[disk,coverSession,stopFlag](const std::string& key,UINT side){
                const auto file=[&](const std::string& url,UINT cap){
                    if(stopFlag->load(std::memory_order_relaxed))return Bitmap{};
                    auto bytes=disk->get(url,[&]{return coverSession?coverRaw(coverSession,*stopFlag,url):std::vector<uint8_t>{};});
                    if(bytes.empty())return Bitmap{};
                    auto b=decode(std::move(bytes),cap);
                    if(!b.w)disk->invalidate(url);
                    return b;
                };
                std::string_view localKey=key;
                if(localKey.starts_with(Covers::playbackPrefix))localKey.remove_prefix(Covers::playbackPrefix.size());
                if(localKey.starts_with("local:")){
                    auto image=localmusic::thumbnail(wide(std::string(localKey.substr(6))),side);
                    return image.w?Bitmap{image.w,image.h,std::move(image.rgba)}:Bitmap{};
                }
                if(!key.starts_with(Covers::playbackPrefix))return file(key,side);
                const auto original=key.substr(Covers::playbackPrefix.size());
                // Netease image CDN supports a ?param=WxH resize parameter.
                std::string hd = original;
                if (hd.find(".music.126.net/") != std::string::npos) {
                    hd += (hd.find('?') == std::string::npos ? "?" : "&");
                    hd += "param=" + std::to_string(side) + "y" + std::to_string(side);
                }
                if (!hd.empty() && hd != original) if (auto b = file(hd, side); b.w) return b;
                return file(original, side); // Other sources retain their natural resolution.
            };
            pref.read();v.material=0;appearance.material=0;v.accentRgb=v.manualAccentRgb=appearance.color;v.followAlbumColors=appearance.followAlbumColors!=0;v.wallpaper=int(appearance.wallpaper);v.wallpaperCustomAvailable=!appearance.wallpaperPath.empty();if(!appearance.wallpaperPath.empty())chooseWallpaperImage(appearance.wallpaperPath,v.wallpaper==4);v.glassTransparency=int(appearance.transparency);v.glassRefraction=int(appearance.refraction);v.glassGloss=int(appearance.gloss);v.sidebarCollapsed=appearance.collapsed!=0;v.desktopLyrics=appearance.desktopLyrics!=0;v.desktopLyricLocked=appearance.desktopLyricLocked!=0;v.dark=true;v.glassDebug=false;v.closeToTray=appearance.closeToTray!=0;v.systemMediaControl=appearance.systemMediaControl!=0;v.volume=pref.volume;v.shuffle=pref.shuffle;v.repeat=pref.repeat;
            v.fullscreenAutoHide=appearance.fullscreenAutoHide!=0;
            v.fullscreenIdleIndex=int(appearance.fullscreenIdleIndex);
            v.fullscreenHideScope=int(appearance.fullscreenHideScope);
            v.fullscreenHideAnimation=int(appearance.fullscreenHideAnimation);
            v.listenChannel=int(appearance.listenChannel);
            audioVolumePending=float(v.volume);if(audio)audio->setVolume(float(v.volume));queue=pref.savedTracks;
            if(pref.index>=0&&pref.index<int(queue.size())){v.queueIndex=pref.index;restorePending=true;resumePosition=pref.position;v.duration=queue[pref.index].duration;v.position=resumePosition;v.seekingEnabled=v.duration>0;}
            loadLocalLibrary();
            {
                auto f=listenSyncFile();
                if(!f.empty()){listenSync.configure(f);listenSync.load();}
                v.listenStats=listenSync.stats(std::time(nullptr),10);
            }
            // Round 4: account/recommend/likes/playlists are UI data. They are
            // requested by startUiData() the first time the main window is
            // actually shown, so a background-only start makes no requests.
        } else {
            recommendations=demoTracks();likes={recommendations[1],recommendations[3],recommendations[4]};
            ownPlaylists={{"101","海风来信",recommendations[0].cover,"戏音","适合在傍晚打开的歌单",4,true},{"102","深夜耳机",recommendations[1].cover,"戏音","夜深的时候听",3,true}};
            savedPlaylists={{"201","城市放映室",recommendations[2].cover,"戏音","街灯、车窗和一点点雨",5,false}};
            charts={{"31","流行指数榜",recommendations[0].cover,"每日更新","大家最近在听的歌",4,false},{"26","热歌榜",recommendations[1].cover,"每周更新","流行歌曲榜单",5,false}};
            discoverPlaylists={{"302","听见夏天",recommendations[3].cover,"戏音","清爽的吉他与鼓点",5,false},{"303","夜晚慢一点",recommendations[4].cover,"戏音","把时间放慢一点",4,false}};
            v.chartsState=v.discoverState=LoadState::Ready;syncDiscovery();
            syncPlaylists();
            results={recommendations[0],recommendations[2],recommendations[3]};queue=recommendations;v.queueIndex=0;
            v.canLike=true;v.signedIn=true;v.user="戏音";v.status="本地预览";v.position=83;v.duration=246;v.volume=.64;v.playing=true;
            v.lyrics=parseLrc("[00:58]街灯照亮了空着的站台\n[01:08]风从窗边经过\n[01:16]慢一点，别急着离开\n[01:23]天与海交叠在最后的微光里\n[01:31]把没有说完的话留给晚风\n[01:40]城市在远处安静地亮起来\n[01:48]下一站仍有一整片天空");
        }
        if(demo)v.ownPlaylistsState=v.savedPlaylistsState=LoadState::Ready;
        bindTextures();
    }
    void startUiData(){
        if(demo||uiShown)return;
        uiShown=true;
        if(!fAccount.valid()&&!v.signedIn){auto p=provider;fAccount=accountWorker.post([p]{return p->account();});}
        refresh();
    }
    void setBackgroundMode(bool on){
        if(uiBackground==on)return;
        uiBackground=on;
        if(on)lyricsVisible=false;
        if(audio)audio->setBackground(on&&!v.desktopLyrics);
    }
    void setPlayerVisible(bool on){lyricsVisible=on;if(on)maybeRequestLyrics();}
    bool needsLyrics() const{return v.desktopLyrics||lyricsVisible;}
    void maybeRequestLyrics(){
        if(demo||fLyrics.valid()||!needsLyrics())return;
        if(v.queueIndex<0||v.queueIndex>=int(queue.size()))return;
        const auto& t=queue[v.queueIndex];
        if(t.id.empty()||lyricsFor==t.id)return;
        lyricsFor=t.id;
        if(!t.localPath.empty()){
            // Local files: only a same-name .lrc sidecar is used; no online lyric request.
            std::string lrc;
            if(localmusic::readSidecarLyric(t.localPath,lrc)){
                v.lyrics=parseLrc(lrc);
                setPlainLyrics(v,v.lyrics.empty()?std::string(lrc):std::string{});
                v.lyricsState=v.lyrics.empty()?2:0;
            }else{v.lyrics.clear();setPlainLyrics(v,{});v.lyricsState=2;}
            fontsChanged=true;return;
        }
        auto cached=lyricCache.find(t.id);
        if(cached!=lyricCache.end()){
            v.lyrics=parseLrc(cached->second);
            setPlainLyrics(v,v.lyrics.empty()?std::string(cached->second):std::string{});
            v.lyricsState=cached->second.empty()?2:0;fontsChanged=true;return;
        }
        v.lyricsState=1;
        auto p=provider;auto gen=request;
        diag::log("lyrics_start",gen);
        fLyrics=lyricWorker.post([p,t,gen]{return std::pair{gen,p->lyric(t)};},true);
    }
    void bindTextures(){
        v.texture=[this,mark=music::brand::Mark{}](const std::string& k,float px) mutable -> ImTextureID {
            if(k=="brand:glass")return mark.get(covers.device,px);
            return covers.get(k,px);
        };
        v.playbackTexture=[this](const std::string& k,float physicalSize){return covers.playback(k,physicalSize);};
    }
    void unbindTextures(){v.texture={};v.playbackTexture={};}
    std::filesystem::path localLibraryFile() const{
        auto p=prefPath();
        return p.empty()?std::filesystem::path{}:p.parent_path()/L"local-library-v1.txt";
    }
    void loadLocalLibrary(){
        auto file=localLibraryFile();if(file.empty())return;
        localTracks.clear();localmusic::loadIndex(file.wstring(),localTracks);viewDirty=true;
    }
    void saveLocalLibrary(){
        auto file=localLibraryFile();if(file.empty())return;
        localmusic::saveIndex(file.wstring(),localTracks);
    }
    void importLocalFiles(bool folder){
        if(demo||fLocalScan.valid())return;
        std::vector<std::wstring> files;std::wstring root;
        if(folder){root=localmusic::pickFolder(mainWindow);if(root.empty())return;}
        else{files=localmusic::pickAudioFiles(mainWindow);if(files.empty())return;}
        v.localScanning=true;v.localNotice="正在扫描本地音乐…";viewDirty=true;
        fLocalScan=localWorker.post([folder,files=std::move(files),root=std::move(root)]{
            return folder?localmusic::scanFolder(root):localmusic::scanFiles(std::move(files));
        });
        diag::log("local_scan_start",folder?1:0);
    }
    void chooseWallpaperImage(std::filesystem::path path,bool activate=true){
        if(path.empty())return;
        const auto wallpaperTicket=++wallpaperRequest;
        wallpaperLoadActivates=activate;
        fWallpaper=wallpaperWorker.post([path=std::move(path),wallpaperTicket,activate]{
            auto pixels=decode(wallpaper::readFile(path),activate?1600u:360u,32u<<20,9200);
            auto thumb=pixels.w?fillCrop(pixels,176,99):Bitmap{};
            return WallpaperLoad{path,activate?std::move(pixels):Bitmap{},std::move(thumb),wallpaperTicket,activate};
        },true);
    }
    void chooseWallpaper(int id) {
        id=std::clamp(id,0,4);
        if(id==4){
            if(!appearance.wallpaperPath.empty())chooseWallpaperImage(appearance.wallpaperPath,true);
            return;
        }
        if(wallpaperLoadActivates){++wallpaperRequest;wallpaperLoadActivates=false;}
        v.wallpaper=id;appearance.wallpaper=DWORD(id);wallpaperImage={};++wallpaperRevision;markAppearance();
    }
    void colors(){
        const auto now=Clock::now();const float dt=demo?1.f/60.f:std::clamp(std::chrono::duration<float>(now-lastColorTick).count(),0.f,.08f);lastColorTick=now;
        if(paletteCover!=v.current.cover){paletteCover=v.current.cover;lastCoverPalette={};}
        const bool backdropUsesArt=v.backdropMode>=2;
        const bool needsPalette=v.followAlbumColors||backdropUsesArt;
        auto palette=needsPalette?covers.palette(v.current.cover):AlbumPalette{};
        if(needsPalette){
            if(!palette.primary&&!v.current.cover.empty())palette=covers.palette(std::string(Covers::playbackPrefix)+v.current.cover);
            if(palette.primary)lastCoverPalette=palette;else palette=lastCoverPalette;
        }
        const auto main=v.followAlbumColors&&palette.primary?palette.primary:v.manualAccentRgb;
        const auto other=palette.secondary?palette.secondary:main;
        const auto advance=[&](std::array<float,3>& out,unsigned goal,float response){
            const float a=initialColors||response<=0.f?1.f:(1.f-std::exp(-dt*response));
            for(int i=0;i<3;++i){float t=float((goal>>(16-8*i))&255u);out[i]+=(t-out[i])*a;}
            return packRgb(out[0],out[1],out[2]);
        };
        v.accentRgb=advance(accentNow,main,v.followAlbumColors?7.f:0.f);
        v.albumSecondary=v.followAlbumColors?advance(secondaryNow,other,7.f):0;
        // Background palette is independent of the chosen UI accent. A neutral
        // cover (or no cached artwork yet) gets a cool, desaturated fallback.
        v.backdropPrimary=advance(backdropA,palette.primary?palette.primary:0x7782a0,backdropUsesArt?3.f:0.f);
        v.backdropSecondary=advance(backdropB,palette.secondary?palette.secondary:palette.primary?palette.primary:0x505970,backdropUsesArt?3.f:0.f);
        initialColors=false;
    }
    void refresh(){if(demo||fRecs.valid())return;auto p=provider;diag::log("recommend_start",v.signedIn);fRecs=worker.post([p]{return p->recommend();});}
    void fetchLikes(){if(demo||fLikes.valid()||!v.signedIn)return;auto p=provider;diag::log("liked_start");fLikes=likesWorker.post([p]{return p->liked();});}
    static ViewPlaylist show(const Playlist& p){return {p.id,p.title,p.cover,p.creator,p.description,p.count};}
    static ViewComment show(const Comment& c){return {c.id,c.name,c.content,c.avatar,c.likes,c.timestamp};}
    void syncPlaylists(){
        v.ownPlaylists.clear();v.savedPlaylists.clear();
        for(const auto& q:ownPlaylists)v.ownPlaylists.push_back(show(q));
        for(const auto& q:savedPlaylists)v.savedPlaylists.push_back(show(q));
        fontsChanged=true;
    }
    void syncDiscovery(){
        v.charts.clear();v.discoverPlaylists.clear();
        for(const auto& row:charts){auto card=show(row);card.chart=true;v.charts.push_back(std::move(card));}
        for(const auto& row:discoverPlaylists){auto card=show(row);card.discovery=true;v.discoverPlaylists.push_back(std::move(card));}
        fontsChanged=true;
    }
    void fetchDiscovery(bool refresh){
        if(demo){syncDiscovery();return;}
        auto p=provider;
        if(!fCharts.valid()&&(refresh||v.chartsState==LoadState::Idle)){
            v.chartsState=LoadState::Loading;fCharts=chartWorker.post([p]{return p->charts();},true);
        }
        if(!fDiscover.valid()&&(refresh||v.discoverState==LoadState::Idle)){
            v.discoverState=LoadState::Loading;fDiscover=discoverWorker.post([p]{return p->discoverPlaylists();},true);
        }
    }
    void clearPlaylists(){
        fPlaylistEdit={};v.playlistWriting=false;v.libraryNotice.clear();
        fOwnPlaylists={};fSavedPlaylists={};fPlaylistTracks={};fCatalog={};fPurchasedAlbums={};resetRadio();
        v.purchasedAlbums.clear();v.purchasedAlbumsState=LoadState::Idle;
        ownPlaylists.clear();savedPlaylists.clear();playlistTracks.clear();syncPlaylists();
        v.ownPlaylistsState=v.savedPlaylistsState=v.playlistState=LoadState::Idle;v.selectedPlaylist={};detailKey.clear();viewDirty=true;
    }
    void fetchPlaylists(){
        if(demo){v.ownPlaylistsState=v.savedPlaylistsState=LoadState::Ready;syncPlaylists();return;}
        if(!v.signedIn)return;
        auto p=provider;
        if(!fOwnPlaylists.valid()){v.ownPlaylistsState=LoadState::Loading;fOwnPlaylists=ownPlaylistWorker.post([p]{return p->createdPlaylists();},true);}
        if(!fSavedPlaylists.valid()){v.savedPlaylistsState=LoadState::Loading;fSavedPlaylists=savedPlaylistWorker.post([p]{return p->savedPlaylists();},true);}
    }
    void openPlaylist(const std::string& id,int origin=0){
        if(origin==0&&!v.signedIn)return;
        const Playlist* found=nullptr;
        const auto find=[&](const std::vector<Playlist>& list){
            const auto p=std::find_if(list.begin(),list.end(),[&](const Playlist& row){return row.id==id;});
            if(p!=list.end())found=&*p;
        };
        if(origin==1)find(charts);else if(origin==2)find(discoverPlaylists);
        else {find(ownPlaylists);if(!found)find(savedPlaylists);}
        if(!found)return;
        fCatalog={};
        const auto key=std::to_string(origin)+":"+id;
        if(detailKey==key&&(v.playlistState==LoadState::Loading||v.playlistState==LoadState::Ready))return;
        detailKey=key;v.selectedPlaylist=show(*found);
        v.selectedPlaylist.chart=origin==1;v.selectedPlaylist.discovery=origin==2;
        playlistTracks.clear();viewDirty=true;
        if(demo){
            if(auto edited=demoPlaylistOverrides.find(id);edited!=demoPlaylistOverrides.end()){
                playlistTracks=edited->second;v.playlistState=LoadState::Ready;return;
            }
            const size_t first=found->owned?0:1;
            const size_t n=std::min(size_t(found->count),recommendations.size()-first);
            playlistTracks.assign(recommendations.begin()+first,recommendations.begin()+first+n);v.playlistState=LoadState::Ready;
            return;
        }
        auto p=provider;v.playlistState=LoadState::Loading;
        fPlaylistTracks=playlistTrackWorker.post([p,playlist=*found,origin,key]{
            return std::pair{key,origin==1?p->chartTracks(playlist.id):p->playlistTracks(playlist)};
        },true);
    }
    void searchCategory(bool album,const std::string& query) {
        if(query.empty())return;
        auto& target=album?v.searchAlbums:v.searchArtists;
        auto& state=album?v.searchAlbumsState:v.searchArtistsState;
        if(query.size()>240){state=LoadState::Failed;target.clear();return;}
        auto& last=album?albumQuery:artistQuery;
        auto& future=album?fSearchAlbums:fSearchArtists;
        if(query==last&&(state==LoadState::Loading||state==LoadState::Ready))return;
        last=query;target.clear();
        if(demo){
            target.push_back({album?"demoAlbum":"demoArtist", album?"云的边界":"声场档案","demo:1",
                album?"声场档案":"热门歌曲","样例搜索结果",3});
            target.back().album=album;target.back().artist=!album;state=LoadState::Ready;fontsChanged=true;return;
        }
        state=LoadState::Loading;
        auto p=provider;
        future=(album?albumsWorker:artistsWorker).post([p,album,query]{
            return album?p->searchAlbums(query):p->searchArtists(query);
        },true);
    }
    void showCategory(std::vector<Playlist> rows,int type) {
        auto& target=type==2?v.purchasedAlbums:type==0?v.searchAlbums:v.searchArtists;
        auto& state=type==2?v.purchasedAlbumsState:type==0?v.searchAlbumsState:v.searchArtistsState;
        target.clear();target.reserve(rows.size());
        for(auto& row:rows){auto card=show(row);card.album=type!=1;card.artist=type==1;card.purchased=type==2;target.push_back(std::move(card));}
        state=LoadState::Ready;fontsChanged=true;
    }
    void fetchArtistAlbums(const std::string& id) {
        if(id.empty())return;
        if(artistAlbumMid==id&&(v.artistAlbumsState==LoadState::Loading||v.artistAlbumsState==LoadState::Ready))return;
        artistAlbumMid=id;v.artistAlbums.clear();
        if(demo){
            ViewPlaylist album{"demoAlbum","云的边界","demo:1","声场档案","",6};
            album.album=true;v.artistAlbums.push_back(std::move(album));v.artistAlbumsState=LoadState::Ready;fontsChanged=true;return;
        }
        v.artistAlbumsState=LoadState::Loading;
        auto p=provider;
        fArtistAlbums=artistAlbumsWorker.post([p,id]{return std::pair{id,p->artistAlbums(id)};},true);
    }
    void openCatalog(int type,const std::string& id={}) {
        const bool radio=type==2,purchases=type==3;
        if((radio||purchases)&&!v.signedIn)return;
        if(!radio&&!purchases&&id.empty())return;
        if(type==1)fetchArtistAlbums(id);
        const auto key=std::string("catalog/")+std::to_string(type)+"/"+id;
        if(detailKey==key&&(v.playlistState==LoadState::Loading||(!radio&&!purchases&&v.playlistState==LoadState::Ready)))return;
        fPlaylistTracks={};
        detailKey=key;v.selectedPlaylist={};
        v.selectedPlaylist.id=radio?"personal-radio":purchases?"purchased":id;
        v.selectedPlaylist.title=radio?"个性电台":purchases?"已购音乐":type==0?"专辑":"歌手";
        v.selectedPlaylist.album=type==0;v.selectedPlaylist.artist=type==1;
        v.selectedPlaylist.personalFm=radio;v.selectedPlaylist.purchased=purchases;
        if(type<2) {
            for(auto list:{&v.searchAlbums,&v.searchArtists,&v.purchasedAlbums,&v.artistAlbums}) {
                auto row=std::find_if(list->begin(),list->end(),[&](auto const& x){return x.id==id;});
                if(row!=list->end()){v.selectedPlaylist=*row;break;}
            }
        }
        playlistTracks.clear();viewDirty=true;v.playlistState=LoadState::Loading;
        if(demo){
            playlistTracks=recommendations;v.playlistState=LoadState::Ready;
            if(purchases)showCategory({{"demoAlbum","云的边界","demo:1","声场档案","",6,false}},2);
            return;
        }
        auto p=provider;
        const Playlist placeholder={v.selectedPlaylist.id,v.selectedPlaylist.title,v.selectedPlaylist.cover,
            v.selectedPlaylist.creator,v.selectedPlaylist.description,v.selectedPlaylist.tracks};
        fCatalog=catalogWorker.post([p,type,key,id,placeholder]{
            if(type==0)return CatalogResult{key,p->albumDetail(id)};
            if(type==1)return CatalogResult{key,p->artistDetail(id)};
            return CatalogResult{key,{placeholder,type==2?p->personalFM():p->purchasedSongs()}};
        },true);
        if(purchases&&!fPurchasedAlbums.valid()) {v.purchasedAlbumsState=LoadState::Loading;
            fPurchasedAlbums=purchasesWorker.post([p]{return p->purchasedAlbums();},true);}
    }
    void resetRadio(bool enabled=false){
        if(radioWaiting){v.buffering=false;viewDirty=true;}
        radioQueue=enabled;radioWaiting=false;radioAutoSuppressed=false;
        radioRetryAfter={};radioStock.clear();fRadioFill={};
    }
    bool canAutoFillRadio() const {
        return !localPlayback&&v.signedIn&&!accountChanging&&!radioAutoSuppressed&&
               !queue.empty()&&v.queueIndex>=0&&v.queueIndex<int(queue.size());
    }
    bool queueLowOnTracks() const {
        return !queue.empty()&&v.queueIndex>=0&&int(queue.size())-v.queueIndex<=2;
    }
    int appendRadioBatch(){
        if(radioStock.empty())return 0;
        std::unordered_set<std::string> existing;
        for(const auto& t:queue)if(!t.id.empty())existing.insert(t.id);
        std::vector<Track> chosen;
        chosen.reserve(radioBatchSize);
        auto it=radioStock.begin();
        while(it!=radioStock.end()&&int(chosen.size())<radioBatchSize){
            if(!it->id.empty()&&existing.insert(it->id).second)chosen.push_back(std::move(*it));
            it=radioStock.erase(it);
        }
        if(chosen.empty())return 0;
        if(queue.size()+chosen.size()>500){
            const size_t excess=queue.size()+chosen.size()-500;
            const size_t maxTrim=v.queueIndex>0?size_t(v.queueIndex):0;
            const size_t trim=std::min(excess,maxTrim);
            if(trim>0){
                queue.erase(queue.begin(),queue.begin()+trim);
                v.queueIndex-=int(trim);history.clear();
            }
            if(queue.size()+chosen.size()>500)chosen.resize(500-queue.size());
        }
        if(chosen.empty())return 0;
        const int added=int(chosen.size());
        queue.insert(queue.end(),std::make_move_iterator(chosen.begin()),std::make_move_iterator(chosen.end()));
        viewDirty=true;
        diag::log("radio_append",added,queue.size());
        return added;
    }
    void requestRadio(bool force=false){
        if(demo||!v.signedIn||accountChanging||fRadioFill.valid())return;
        if(!force&&Clock::now()<radioRetryAfter)return;
        std::unordered_set<std::string> seen;
        for(const auto& t:queue)if(!t.id.empty())seen.insert(t.id);
        for(const auto& t:radioStock)if(!t.id.empty())seen.insert(t.id);
        const size_t needed=radioBatchSize;
        auto p=provider;
        fRadioFill=radioWorker.post([p,seen=std::move(seen),needed]() mutable {
            std::vector<Track> result;
            // One batch per request; failures are retried by the 15s radio
            // cooldown instead of tripling the network calls here.
            for(auto& t:p->personalFM())
                if(!t.id.empty()&&seen.insert(t.id).second)result.push_back(std::move(t));
            (void)needed;
            return result;
        },true);
    }
    void ensureRadioQueue(){
        if(!canAutoFillRadio()||!queueLowOnTracks())return;
        appendRadioBatch();
        if(queueLowOnTracks()||radioStock.size()<size_t(radioBatchSize))requestRadio(false);
    }
    bool continueRadio(){
        const int first=int(queue.size());
        if(appendRadioBatch()<=0)return false;
        const bool autoplay=!radioWaiting||playRequested;
        radioWaiting=false;
        start(first,autoplay,false);
        return true;
    }
    void radioLoadFailed(){
        radioRetryAfter=Clock::now()+std::chrono::seconds(15);
        if(!radioWaiting)return;
        radioWaiting=false;v.buffering=false;
        libraryMessage("私人电台暂时没有新歌，点「下一首」重试。");
        viewDirty=true;
    }
    void syncComments(){
        v.songComments=v.commentsHot?hotComments:latestComments;
        v.commentsHasMore=!commentCursor.empty();fontsChanged=true;
    }
    void closeComments(){
        commentsOpen=false;commentMid.clear();commentCursor.clear();hotComments.clear();latestComments.clear();
        fComments={};v.commentsLoadingMore=false;v.commentsTotal=0;v.commentsState=LoadState::Idle;syncComments();
    }
    void fetchComments(bool more=false){
        if(!commentsOpen||uiBackground||v.queueIndex<0||v.queueIndex>=int(queue.size()))return;
        const auto t=queue[v.queueIndex];if(t.id.empty())return;
        if(!t.localPath.empty())return; // local files have no online comment thread
        if(more&&(commentCursor.empty()||fComments.valid()||commentMid!=t.id))return;
        if(!more){
            commentMid=t.id;commentCursor.clear();hotComments.clear();latestComments.clear();
            v.commentsTotal=0;v.commentsState=LoadState::Loading;v.commentsLoadingMore=false;syncComments();
        }else v.commentsLoadingMore=true;
        if(demo){
            if(!more){
                hotComments={{"c1","晚风收音机","戴上耳机，前奏一响，房间好像就安静了。","",286,1732813200},
                             {"c2","小岛来信","我总在下班路上听这首。等红灯的时候，抬头刚好能看到日落。","",129,1732986000}};
                latestComments={{"c3","雨停后","今天也来打个卡。","",4,1765353600},
                                {"c4","听海的人","最后一段真的很适合夜里听。","",2,1765267200}};
                commentCursor="fixture-more";v.commentsTotal=3;
            }else {latestComments.push_back({"c5","北港","留一条评论，下次再回来听。","",1,1765180800});commentCursor.clear();}
            v.commentsState=LoadState::Ready;v.commentsLoadingMore=false;syncComments();return;
        }
        auto p=provider;
        fComments=commentWorker.post([p,t,cursor=more?commentCursor:std::string{}]{return std::pair{t.id,p->comments(t,cursor)};},true);
    }
    ViewTrack show(const Track& t){return {t.id,t.title,t.artist,t.album,t.cover,double(t.duration),likedIds.contains(t.id),t.albumMid,t.artistMid,!t.localPath.empty()};}
    void sync(){ if(!viewDirty)return;viewDirty=false;fontsChanged=true;likedIds.clear();for(const auto& t:likes)likedIds.insert(t.id);
        const auto fill=[&](const auto& from,auto& dest){dest.clear();dest.reserve(from.size());for(const auto& t:from)dest.push_back(show(t));};
        fill(recommendations,v.recommendations);fill(likes,v.liked);fill(results,v.results);fill(queue,v.queue);fill(playlistTracks,v.playlistTracks);fill(localTracks,v.localTracks);
        v.current=(v.queueIndex>=0&&v.queueIndex<int(queue.size()))?show(queue[v.queueIndex]):ViewTrack{};
        v.listenStats=listenSync.stats(std::time(nullptr),10);
        v.listenServer=serverListenData;
    }
    void manageCache(bool clear=false,bool configure=false){
        if(v.cacheBusy&&!clear&&!configure)return;
        v.cacheNotice.clear();
        if(demo){
            v.cacheAvailable=true;v.cacheBytes=clear?0:22u<<20;v.cacheEntries=clear?0:48;
            if(clear)v.cacheNotice="图片缓存已清除";
            return;
        }
        if(!coverDisk)return;
        cacheWasClear=clear;
        v.cacheBusy=true;
        const auto bytes=std::uintmax_t(cacheSizesMiB[v.cacheLimit])<<20;
        auto disk=coverDisk;
        fCache=cacheWorker.post([disk,clear,configure,bytes]{
            return clear?disk->clear():configure?disk->configure(bytes):disk->usage();
        },true);
    }
    void requestSystemFonts() {
        if(fontCatalogLoaded||fSystemFonts.valid())return;
        v.fontsLoading=true;
        fSystemFonts=fontCatalogWorker.post([]{return enumerateSystemFonts();});
    }
    void chooseCacheFolder(bool reset){
        if(demo||v.cacheBusy||!coverDisk)return;
        const auto path=reset?std::filesystem::path{}:wallpaper::selectCacheFolder(mainWindow);
        if(!reset&&path.empty())return;
        v.cacheBusy=true;v.cacheNotice.clear();
        auto disk=coverDisk;
        fCacheDirectory=cacheWorker.post([disk,path]{return std::pair{path.wstring(),disk->changeDirectory(path)};});
    }
    void markAppearance(){if(!demo){appearanceDirty=true;appearanceSave=Clock::now()+std::chrono::milliseconds(300);}}
    void saveAppearance(){if(appearanceDirty){appearance.save();appearanceDirty=false;}}
    DesktopLyricFrame desktopFrame() const {
        DesktopLyricFrame f;
        f.enabled=v.desktopLyrics&&!v.fullscreen;
        f.fontFamily=unsigned(v.lyricFont);f.fontPercent=unsigned(v.lyricFontPercent);
        f.systemFontFamily=wide(v.lyricFontFamily);f.locked=v.desktopLyricLocked;f.playing=v.playing;f.accentRgb=v.accentRgb;
        if(f.enabled&&!v.lyrics.empty()) {
            const auto next=std::upper_bound(v.lyrics.begin(),v.lyrics.end(),v.position,
                [](double t,const ViewLyric& row){return t<row.seconds;});
            if(next!=v.lyrics.begin())f.current=std::prev(next)->text;
            if(next!=v.lyrics.end())f.next=next->text;
        }else if(f.enabled&&!v.current.id.empty()&&v.lyricsState==3){
            f.current="歌词加载失败";
            f.playing=false; // Status stays neutral, not karaoke-highlighted.
        }
        return f;
    }
    void updateDesktop(DesktopLyrics& desktop) {
        switch(desktop.update(desktopFrame())) {
        case DesktopLyricAction::Lock: if(!v.desktopLyricLocked)act({"desktop-lyrics-lock"});break;
        case DesktopLyricAction::Close: if(v.desktopLyrics)act({"desktop-lyrics"});break;
        default:break;
        }
    }
    TrayPanelState trayPanelState(bool windowHidden) {
        TrayPanelState s;
        const bool hasTrack=v.queueIndex>=0&&v.queueIndex<int(queue.size())&&!v.current.id.empty();
        s.hasTrack=hasTrack;
        if(hasTrack){
            s.title=v.current.title;
            s.artist=v.current.artist;
            s.coverKey=v.current.cover;
            if(!v.current.cover.empty()){
                if(covers.trayThumbWant!=v.current.cover){
                    covers.trayThumbWant=v.current.cover;
                    if(covers.trayThumbReady!=v.current.cover){covers.trayThumb={};covers.trayThumbChecked.clear();}
                }
                // A6: no synchronous disk read/decode here. The tray thumbnail is produced by
                // Covers::upload (96px) when the current artwork texture is loaded/uploaded by
                // the image workers, so trayPanelState() stays non-blocking on the UI thread.
                if(covers.trayThumbReady==v.current.cover&&covers.trayThumb.w&&covers.trayThumb.h){
                    s.coverW=covers.trayThumb.w;
                    s.coverH=covers.trayThumb.h;
                    s.coverRgba=covers.trayThumb.rgba;
                }
            }
        }
        s.accentRgb=v.accentRgb;
        s.volume=v.volume;
        s.playing=v.playing;
        s.shuffle=v.shuffle;
        s.repeat=v.repeat;
        s.desktopLyrics=v.desktopLyrics;
        s.desktopLyricLocked=v.desktopLyricLocked;
        s.windowHidden=windowHidden;
        return s;
    }
    void save(){if(demo)return;pref.dark=true;pref.volume=v.volume;pref.shuffle=v.shuffle;pref.repeat=v.repeat;pref.index=v.queueIndex;pref.position=v.position;const auto first=queue.size()>500&&pref.index>=500?std::min(size_t(pref.index)-250,queue.size()-500):size_t(0);pref.index-=int(first);pref.savedTracks.assign(queue.begin()+first,queue.begin()+std::min(queue.size(),first+500));pref.save();}
    ~App(){
        shutdownSystemMedia();
        if(!demo){
            settleListen("ui");
            listenSync.save();
            if(fListenUpload.valid())fListenUpload.wait_for(std::chrono::milliseconds(1500));
        }
        if(coverStop)coverStop->store(true,std::memory_order_relaxed);
        if(audio)audio->pause();
        audioMeter.reset();
        saveAppearance();
        if(!demo){provider->cancelLogin();cancelProviderJobs(*provider);}
        save();
    }
    // ---- Windows SMTC (system media controls), UI thread only ----
    bool systemMediaActive() const{return smtc&&smtc->available();}
    bool initSystemMedia(){
        if(demo||!mainWindow||!v.systemMediaControl||smtcInitFailed)return false;
        if(systemMediaActive())return true;
        auto manager=std::make_unique<SmtcManager>();
        if(!manager->initialize(mainWindow)){smtcInitFailed=true;return false;}
        smtc=std::move(manager);
        smtcMetaKey.clear();smtcLastTimelineMs=-1;smtcTimelineDirty=true;smtcLastPlayback=SmtcPlayback::Stopped;
        syncSmtc();
        return true;
    }
    void shutdownSystemMedia(){
        if(!smtc)return;
        smtc->shutdown();smtc.reset();
        smtcMetaKey.clear();smtcLastTimelineMs=-1;smtcTimelineDirty=true;smtcLastPlayback=SmtcPlayback::Stopped;
    }
    struct MediaCapabilities{bool active=false,canPrev=false,canToggle=false,canNext=false;};
    MediaCapabilities mediaCapabilities() const{
        MediaCapabilities c;
        c.active=v.queueIndex>=0&&v.queueIndex<int(queue.size());
        const bool wrap=v.repeat==1||v.shuffle;
        const bool another=c.active&&((v.queueIndex+1)<int(queue.size())||(wrap&&queue.size()>1)||radioQueue);
        c.canPrev=c.active;c.canToggle=c.active;c.canNext=another;
        return c;
    }
    void requestPlayState(bool play){
        if(demo){v.playing=play;return;}
        if(restorePending&&v.queueIndex>=0){if(play)start(v.queueIndex,true,true);return;}
        if(v.buffering){
            if(playRequested==play)return;
            playRequested=play;
            if(audioGen){if(play)aud().play();else if(audio)audio->pause();}
            return;
        }
        if(play){
            if(v.playing)return;
            if(audioGen)aud().play();else if(v.queueIndex>=0)start(v.queueIndex);
        }else{
            if(!v.playing)return;
            listenSync.checkpoint(std::time(nullptr),true);
            if(audio)audio->pause();
        }
    }
    void requestStop(){
        if(demo){v.playing=false;v.position=0;return;}
        if(!audioGen&&!v.playing&&!v.buffering&&v.position==0.0)return;
        settleListen("ui");
        if(audio)audio->stop();
        audioGen=0;playRequested=false;restorePending=false;
        v.playing=false;v.buffering=false;v.position=0;v.seekingEnabled=false;
        smtcTimelineDirty=true;viewDirty=true;
    }
    void handleSmtcCommand(const SmtcCommand& c){
        if(demo)return;
        switch(c.kind){
        case SmtcCommandKind::Play: requestPlayState(true);break;
        case SmtcCommandKind::Pause: requestPlayState(false);break;
        case SmtcCommandKind::Stop: requestStop();break;
        case SmtcCommandKind::Previous: act({"prev"});break;
        case SmtcCommandKind::Next: act({"next"});break;
        case SmtcCommandKind::Seek:
            if(!smtcSeekAllowed(c.serial,smtcSerial,v.seekingEnabled&&v.duration>0.0))break;
            act({"seek","",-1,std::clamp(c.positionSeconds,0.0,v.duration)});
            break;
        }
    }
    bool drainSmtcCommands(){
        if(!smtc)return false;
        bool any=false;SmtcCommand c;
        while(smtc->takeCommand(c)){any=true;handleSmtcCommand(c);}
        return any;
    }
    void prepareSmtcArtwork(const Track& t,std::uint64_t serial){
        if(!systemMediaActive())return;
        const std::string cover=t.cover;
        if(cover.empty()){smtc->setThumbnail(nullptr,serial);return;}
        if(cover.starts_with("local:")){
            const std::string path=cover.substr(6);
            fSmtcArt=smtcArtWorker.post([path,serial]{
                SmtcArtworkResult r;r.serial=serial;
                if(path.empty())return r;
                const auto img=localmusic::thumbnail(wide(path),256);
                if(img.w&&img.h&&!img.rgba.empty()){
                    std::vector<std::uint8_t> png;
                    if(encodePngRgba(img.rgba.data(),img.w,img.h,png))r.thumb=makeSmtcThumbnailFromPng(std::move(png));
                }
                return r;
            },true);
            return;
        }
        auto disk=coverDisk;
        if(!disk)return;
        auto http=coverHttp;
        auto stop=coverStop;
        const std::string url=smtcPlaybackCoverUrl(cover);
        if(url.empty())return;
        fSmtcArt=smtcArtWorker.post([url,serial,disk,http,stop]{
            SmtcArtworkResult r;r.serial=serial;
            const HINTERNET session=http?http->h:nullptr;
            const auto bytes=disk->get(url,[session,stop,url]{return session?coverRaw(session,*stop,url):std::vector<std::uint8_t>{};});
            if(bytes.empty()||stop->load(std::memory_order_relaxed))return r;
            std::vector<std::uint8_t> rgba,png;unsigned w=0,h=0;
            if(!decodeImageRgba(bytes,256,rgba,w,h))return r;
            if(!encodePngRgba(rgba.data(),w,h,png))return r;
            r.thumb=makeSmtcThumbnailFromPng(std::move(png));
            return r;
        },true);
    }
    void syncSmtc(){
        if(demo||!systemMediaActive())return;
        const bool hasTrack=v.queueIndex>=0&&v.queueIndex<int(queue.size());
        if(!hasTrack){
            if(smtcMetaKey!="\x01none"){
                smtcMetaKey="\x01none";++smtcSerial;
                smtc->clearMetadata(smtcSerial);
                smtc->setPlayback(SmtcPlayback::Stopped);
                smtc->setCapabilities({});
                smtc->setTimeline(0,0,false);
                smtcLastTimelineMs=-1;smtcTimelineDirty=true;smtcLastPlayback=SmtcPlayback::Stopped;
            }
            return;
        }
        const auto& t=queue[size_t(v.queueIndex)];
        const std::string metaKey=t.id+"\x1f"+t.title+"\x1f"+t.artist+"\x1f"+t.album+"\x1f"+t.cover;
        if(metaKey!=smtcMetaKey){
            smtcMetaKey=metaKey;++smtcSerial;
            SmtcMetadata m;m.serial=smtcSerial;
            m.title=smtcNormalizeTitle(wide(t.title));
            m.artist=smtcNormalizeArtist(wide(t.artist));
            m.album=smtcNormalizeAlbum(wide(t.album));
            smtc->setMetadata(m);
            smtcLastTimelineMs=-1;smtcTimelineDirty=true;
            prepareSmtcArtwork(t,smtcSerial);
        }
        const bool stopped=!v.error.empty()||(!restorePending&&audioGen==0&&!v.buffering&&!v.playing);
        const auto state=mapSmtcPlayback(true,v.playing,v.buffering,stopped,!v.error.empty());
        if(state!=smtcLastPlayback){smtcLastPlayback=state;smtcTimelineDirty=true;}
        smtc->setPlayback(state);
        const auto caps=mediaCapabilities();
        SmtcCapabilities sc;
        sc.canPlay=caps.canToggle;sc.canPause=caps.canToggle;sc.canStop=caps.active;
        sc.canPrevious=caps.canPrev;sc.canNext=caps.canNext;
        sc.canSeek=v.seekingEnabled&&v.duration>0.0;
        smtc->setCapabilities(sc);
        const auto nowMs=std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
        if(smtcTimelineDue(nowMs,smtcLastTimelineMs,smtcTimelineDirty)){
            smtcLastTimelineMs=nowMs;smtcTimelineDirty=false;
            smtc->setTimeline(v.position,v.duration,v.seekingEnabled&&v.duration>0.0);
        }
        if(fSmtcArt.valid()&&fSmtcArt.wait_for(std::chrono::milliseconds(0))==std::future_status::ready){
            try{
                auto art=fSmtcArt.get();
                if(art.serial==smtcSerial)smtc->setThumbnail(std::move(art.thumb),art.serial);
            }catch(...){}
        }
    }
    void useAccount(Account a) {
        diag::log("account_resolved",!a.id.empty());
        if(a.id.empty())return;
        if(listenAccountId!=a.id){
            if(!demo)settleListen("ui");
            listenAccountId=a.id;listenAccountKey=listensync::accountKeyFor(a.id);
            nextListenUpload=Clock::now();nextListenVerify={};
            v.listenServerState=LoadState::Idle;listenServerFetchedAt={};
        }
        const bool incomplete=a.avatar.empty()||a.name.empty()||a.name==a.id;
        v.signedIn=true;v.canLike=true;
        v.user=a.name.empty()||a.name==a.id?"网易云音乐":std::move(a.name);
        v.avatar=std::move(a.avatar);
        if(incomplete) {
            auto p=provider;
            fProfile=accountWorker.post([p]{return p->refreshAccountProfile();});
        }
        fetchLikes();fetchPlaylists();ensureRadioQueue();
    }
    // Keep the comment loop out of the already large update routine; MSVC 14.43
    // can fail with C1001 when optimizing the inlined future callback.
    __declspec(noinline) void acceptCommentPage(const std::pair<std::string,CommentPage>& x){
        if(!commentsOpen||x.first!=commentMid)return;
        const auto& p=x.second;
        if(!v.commentsLoadingMore){v.commentsTotal=p.total;hotComments.clear();for(const auto& c:p.hot)hotComments.push_back(show(c));}
        for(const auto& c:p.latest){
            if(latestComments.size()>=300)break;
            if(std::none_of(latestComments.begin(),latestComments.end(),[&](const auto& row){return row.id==c.id;}))latestComments.push_back(show(c));
        }
        commentCursor=latestComments.size()>=300?std::string{}:p.next;v.commentsState=LoadState::Ready;v.commentsLoadingMore=false;syncComments();
    }
    // Same MSVC C1001 workaround as acceptCommentPage: keep this merge out of update().
    __declspec(noinline) void acceptLocalScan(const std::vector<Track>& list){
        localScanning=false;v.localScanning=false;
        size_t added=0;
        for(const auto& t:list){
            if(localTracks.size()>=localmusic::MaxTracks)break;
            if(std::none_of(localTracks.begin(),localTracks.end(),[&](const Track& x){return x.localPath==t.localPath;})){
                localTracks.push_back(t);++added;
            }
        }
        v.localNotice=list.empty()?"没有找到可导入的音频文件":
            added?("已添加 "+std::to_string(added)+" 首本地歌曲"):"所选歌曲已在本地音乐中";
        if(added){saveLocalLibrary();viewDirty=true;fontsChanged=true;}
        diag::log("local_scan_done",added,localTracks.size());
    }
    void resetVipSkipState(){
        vipSkip.reset();
    }
    void finishVipSkip(){
        v.buffering=false;v.playing=false;v.error=kPlaybackVipRestrictedMessage;
        playRequested=false;audioGen=0;
        vipSkip.finish();
        if(!demo)settleListen("exception");
        diag::log("vip_skip_exhausted",request,queue.size());
        viewDirty=true;
    }
    void onVipRestricted(std::uint64_t req){
        if(req!=request)return;
        v.buffering=false;
        if(!playRequested){v.playing=false;vipSkip.finish();return;}
        if(!vipSkip.beginFailure(req,true))return; // duplicate failure callback for this request
        diag::log("stream_vip_restricted",req);
        if(queue.empty()||v.queueIndex<0||v.queueIndex>=int(queue.size())){finishVipSkip();return;}
        vipSkip.noteSkipped(queue[size_t(v.queueIndex)]);
        if(!vipSkip.next(queue,v.queueIndex,v.repeat,v.shuffle)){
            finishVipSkip();return;
        }
        step(1,false,true);
        // start() clears v.error, so re-apply the single VIP notice afterwards;
        // it stays visible while the next (playable) track starts and never flashes repeatedly.
        v.error=kPlaybackVipRestrictedMessage;
        viewDirty=true;
    }
    void acceptMedia(const Media& x){
        if(x.request!=request)return;
        diag::log("stream_reply",x.request,std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now()-playStarted).count());
        if(x.errorKind==PlaybackErrorKind::VipRestricted){onVipRestricted(x.request);return;}
        if(x.errorKind!=PlaybackErrorKind::None){
            v.buffering=false;diag::log("stream_fail",request,int(x.errorKind));v.error="获取播放地址失败。";return;
        }
        if(!x.url.starts_with("https://")&&!x.url.starts_with("http://")){
            v.buffering=false;diag::log("stream_empty",request);v.error="这首歌没有可用播放地址。";return;
        }
        v.actualQuality=x.quality;
        const double startPos=requestedSeek?resumePosition:0.0;requestedSeek=false;
        audioGen=aud().open(x.url,playRequested,x.gainDb,x.peak,startPos);
    }
    void update(bool hidden=false) {
        covers.tick(hidden);if(appearanceDirty&&Clock::now()>=appearanceSave)saveAppearance();
        if(!v.libraryNotice.empty()&&Clock::now()>=libraryNoticeUntil)v.libraryNotice.clear();
        receive(fSystemFonts,[&](auto list){
            v.systemFonts=std::move(list);fontCatalogLoaded=true;v.fontsLoading=false;fontsChanged=true;
        },[&]{v.fontsLoading=false;});
        if(demo){v.audioEnergy=v.playing?.70f:0.f;sync();if(!hidden&&commentsOpen&&commentMid!=v.current.id)fetchComments();if(!hidden)colors();return;}
        receive(fWallpaper,[&](auto x){if(x.request!=wallpaperRequest)return;wallpaperLoadActivates=false;if(!x.thumb.w){if(x.activate){v.error="这张图片无法打开，请选一张较小的 PNG、JPEG 或 BMP。";if(v.wallpaper==4&&!wallpaperImage.w)v.wallpaper=0;}else if(!wallpaperThumbImage.w)v.wallpaperCustomAvailable=false;return;}wallpaperThumbImage=std::move(x.thumb);++wallpaperThumbRevision;v.wallpaperCustomAvailable=true;if(x.activate){wallpaperImage=std::move(x.bitmap);v.wallpaper=4;appearance.wallpaper=4;appearance.wallpaperPath=x.path.wstring();++wallpaperRevision;markAppearance();}},[&]{const bool wasActivate=wallpaperLoadActivates;wallpaperLoadActivates=false;if(wasActivate)v.error="背景图片读取失败。";});
        const auto fail=[&](const char* s){v.error=s;};
        receive(fCacheDirectory,[&](auto result){
            v.cacheBusy=false;
            if(!result.second.available){v.cacheNotice="不能使用这个目录，请选本机上的普通文件夹";return;}
            appearance.coverCacheBase=std::move(result.first);v.cacheFolder=utf8(appearance.coverCacheBase);markAppearance();
            v.cacheBytes=result.second.bytes;v.cacheEntries=result.second.entries;v.cacheAvailable=true;v.cacheNotice="缓存目录已更新";
        },[&]{v.cacheBusy=false;v.cacheNotice="无法切换缓存目录";});
        receive(fCache,[&](auto use){
            v.cacheBusy=false;v.cacheAvailable=use.available;v.cacheBytes=use.bytes;v.cacheEntries=use.entries;
            if(cacheWasClear)v.cacheNotice=!use.available?"未能访问缓存目录":use.entries?"有图片正在使用，稍后再清理":"图片缓存已清除";
        },[&]{v.cacheBusy=false;v.cacheNotice="暂时无法整理缓存";});
        receive(fListenUpload,[&](const ListenUploadOutcome& out){
            const auto nowSec=std::time(nullptr);
            if(!listenUploadingId.empty()){
                if(out.accountMismatch){
                    listenSync.markAccountMismatch(listenUploadingId,nowSec);
                    diag::log("listen_upload_skip");nextListenUpload=Clock::now()+std::chrono::seconds(30);
                }else if(out.accepted){
                    listenSync.markUploadProgress(listenUploadingId,out.plvAccepted,out.pldAccepted,out.plvFileName,out.pldFileName,out.httpStatus,out.serverCode,nowSec);
                    diag::log("listen_upload_accepted");nextListenUpload=Clock::now();nextListenVerify={};
                }else{
                    if(out.plvAccepted||out.pldAccepted)
                        listenSync.markUploadProgress(listenUploadingId,out.plvAccepted,out.pldAccepted,out.plvFileName,out.pldFileName,out.httpStatus,out.serverCode,nowSec);
                    listenSync.markUploadFailed(listenUploadingId,out.errorClass,out.error,nowSec,out.retryable,out.responseUnknown,
                                                out.httpStatus,out.serverCode);
                    diag::log("listen_upload_fail",out.retryable?1:0,out.httpStatus,out.serverCode);
                    nextListenUpload=Clock::now()+std::chrono::seconds(2);
                }
            }
            listenUploadingId.clear();viewDirty=true;
        },[&]{
            if(!listenUploadingId.empty()){
                listenSync.markUploadFailed(listenUploadingId,"client_exception","上传任务异常",std::time(nullptr),true,true);
                listenUploadingId.clear();
            }
            nextListenUpload=Clock::now()+std::chrono::seconds(5);viewDirty=true;
        });
        receive(fListenServer,[&](auto data){
            serverListenData=std::move(data);
            v.listenServerState=(serverListenData.loggedIn&&serverListenData.ok)?LoadState::Ready:LoadState::Failed;
            listenServerFetchedAt=Clock::now();viewDirty=true;
            diag::log("listen_server_ready",serverListenData.ok?1:0);
            verifyListenSessions(serverListenData);
        },[&](const char* detail){
            serverListenData={};serverListenData.error=detail;
            v.listenServerState=LoadState::Failed;listenServerFetchedAt=Clock::now();viewDirty=true;
            diag::log("listen_server_fail");
        });
        receive(fLocalScan,[&](const std::vector<Track>& list){acceptLocalScan(list);},[&]{
            localScanning=false;v.localScanning=false;v.localNotice="本地音乐扫描失败";viewDirty=true;
            diag::log("local_scan_fail");
        });
        receive(fRecs,[&](auto x){diag::log("recommend_ok",x.size());recommendations=std::move(x);viewDirty=true;},[&]{diag::log("recommend_fail");fail("推荐加载失败，可稍后重试。");});
        receive(fLikes,[&](auto x){if(v.signedIn&&!accountChanging){diag::log("liked_ok",x.size());likes=std::move(x);}viewDirty=true;},[&]{if(v.signedIn){diag::log("liked_fail");fail("暂时无法读取账号收藏。");}});
        receive(fAccount,[&](auto x){if(!accountChanging)useAccount(std::move(x));},[]{});
        receive(fProfile,[&](auto x){
            if(!v.signedIn||accountChanging||x.id.empty())return;
            if(!x.name.empty()&&x.name!=x.id)v.user=std::move(x.name);
            if(!x.avatar.empty())v.avatar=std::move(x.avatar);
            diag::log("account_avatar_available",!v.avatar.empty());
        },[]{diag::log("account_profile_unavailable");});
        receive(fLikeWrite,[&](auto x){
            v.likePendingId.clear();
            if(!v.signedIn||accountChanging)return;
            auto found=std::find_if(likes.begin(),likes.end(),[&](const auto& row){return row.id==x.track.id;});
            if(x.on&&found==likes.end())likes.insert(likes.begin(),std::move(x.track));
            else if(!x.on&&found!=likes.end())likes.erase(found);
            viewDirty=true;fLikes={};fetchLikes();
        },[&](const char* detail){
            v.likePendingId.clear();
            if(!v.signedIn||accountChanging)return;
            const std::string_view error=detail;
            const bool stale=error.starts_with("歌曲信息不一致")||error.starts_with("这首歌的编号无效");
            const bool rejected=error.starts_with("网易云音乐拒绝")||error.find("风险")!=error.npos||error.find("拒绝")!=error.npos;
            const bool throttled=error.find("风险")!=error.npos||error.find("频繁")!=error.npos||
                error.find("460")!=error.npos||error.find("405")!=error.npos;
            const bool unsent=error.find("未修改「我喜欢」")!=error.npos;
            const bool syncing=error.starts_with("网易云音乐已收到请求");
            v.error=stale?"歌曲信息已变化，没有修改收藏。":
                unsent?"暂时读不到歌曲或收藏状态，没有修改收藏。":
                throttled?"网易云风控或操作频繁，收藏未生效；请约 30 秒后再试。":
                rejected?"网易云音乐没有接受这次收藏操作。":
                syncing?"网易云音乐已收到请求，正在刷新「我的喜欢」。":
                "收藏结果还不确定，正在重新读取「我的喜欢」。";
            if(!stale&&!unsent){fLikes={};fetchLikes();}
        });
        receive(fPlaylistEdit,[&](auto x){
            v.playlistWriting=false;
            if(!v.signedIn||accountChanging)return;
            libraryMessage("歌单已更新");
            const bool removed=x.op=="playlist-delete"||x.op=="playlist-unfavorite";
            if(v.selectedPlaylist.id==x.id){
                if(removed){detailKey.clear();v.selectedPlaylist={};v.playlistState=LoadState::Idle;playlistTracks.clear();viewDirty=true;}
                else {detailKey.clear();openPlaylist(x.id);}
            }
            fOwnPlaylists={};fSavedPlaylists={};fetchPlaylists();
        },[&](const char* detail){
            v.playlistWriting=false;
            if(!v.signedIn||accountChanging)return;
            const std::string_view reason(detail);
            libraryMessage(reason.starts_with("歌单")||reason.starts_with("网易云")?std::string(reason):"操作未确认，正在刷新歌单");
            if(!editVisibleId.empty()&&v.selectedPlaylist.id==editVisibleId){detailKey.clear();openPlaylist(editVisibleId);}
            fOwnPlaylists={};fSavedPlaylists={};fetchPlaylists();
        });
        receive(fOwnPlaylists,[&](auto x){if(v.signedIn){ownPlaylists=std::move(x);v.ownPlaylistsState=LoadState::Ready;syncPlaylists();}},[&]{v.ownPlaylistsState=LoadState::Failed;});
        receive(fSavedPlaylists,[&](auto x){if(v.signedIn){savedPlaylists=std::move(x);v.savedPlaylistsState=LoadState::Ready;syncPlaylists();}},[&]{v.savedPlaylistsState=LoadState::Failed;});
        receive(fCharts,[&](auto x){charts=std::move(x);v.chartsState=LoadState::Ready;syncDiscovery();},[&]{v.chartsState=LoadState::Failed;});
        receive(fDiscover,[&](auto x){discoverPlaylists=std::move(x);v.discoverState=LoadState::Ready;syncDiscovery();},[&]{v.discoverState=LoadState::Failed;});
        receive(fPlaylistTracks,[&](auto x){if(v.selectedPlaylist.id.size()&&detailKey==x.first){playlistTracks=std::move(x.second);v.playlistState=LoadState::Ready;viewDirty=true;}},[&]{if(!detailKey.starts_with("catalog/"))v.playlistState=LoadState::Failed;});
        receive(fArtistAlbums,[&](auto x){
            if(x.first!=artistAlbumMid)return;
            v.artistAlbums.clear();
            for(auto& row:x.second){auto card=show(row);card.album=true;v.artistAlbums.push_back(std::move(card));}
            v.artistAlbumsState=LoadState::Ready;fontsChanged=true;
        },[&]{v.artistAlbumsState=LoadState::Failed;});
        receive(fSearchAlbums,[&](auto x){showCategory(std::move(x),0);},[&]{v.searchAlbumsState=LoadState::Failed;});
        receive(fSearchArtists,[&](auto x){showCategory(std::move(x),1);},[&]{v.searchArtistsState=LoadState::Failed;});
        receive(fPurchasedAlbums,[&](auto x){if(v.signedIn)showCategory(std::move(x),2);},[&]{if(v.signedIn)v.purchasedAlbumsState=LoadState::Failed;});
        receive(fCatalog,[&](auto x){
            if(x.key!=detailKey)return;
            auto card=show(x.detail.info);
            card.album=v.selectedPlaylist.album;card.artist=v.selectedPlaylist.artist;
            card.personalFm=v.selectedPlaylist.personalFm;card.purchased=v.selectedPlaylist.purchased;
            if(card.title.empty())card.title=v.selectedPlaylist.title;
            if(card.cover.empty())card.cover=v.selectedPlaylist.cover;
            if(card.creator.empty())card.creator=v.selectedPlaylist.creator;
            if(!card.id.empty())v.selectedPlaylist=std::move(card);
            playlistTracks=std::move(x.detail.tracks);v.playlistState=LoadState::Ready;viewDirty=true;
        },[&]{if(detailKey.starts_with("catalog/"))v.playlistState=LoadState::Failed;});
        receive(fInterlude,[&](auto x){
            if(v.interludeRequested!=x.first||v.current.id!=x.first)return;
            if(!x.second.hot.empty())v.interludeComment=show(x.second.hot.front());
            fontsChanged=true;
        },[]{});
        receive(fComments,[&](const std::pair<std::string,CommentPage>& x){acceptCommentPage(x);},[&]{
            if(!commentsOpen)return;
            // On page failure keep rows already read. The Load more button can retry this cursor.
            if(!v.commentsLoadingMore)v.commentsState=LoadState::Failed;
            v.commentsLoadingMore=false;
        });
        
        receive(fSearch,[&](auto x){
            if(x.first!=searchText)return;
            diag::log("search_ok",x.second.size());results=std::move(x.second);
            v.searchState=SearchState::Ready;v.searchNotice.clear();viewDirty=true;
        },[&](const char* error){
            diag::log("search_fail");v.searchState=SearchState::Failed;
            const std::string_view message=error;
            v.searchNotice=message.find("60")!=message.npos&&message.starts_with("搜索词太长")
                ?"搜索词太长，请缩短到 60 个字以内。":"暂时无法获取搜索结果，稍后再试。";
        });
        receive(fRadioFill,[&](auto batch){
            if(!v.signedIn||accountChanging)return;
            std::unordered_set<std::string> seen;
            for(const auto& t:queue)if(!t.id.empty())seen.insert(t.id);
            for(const auto& t:radioStock)if(!t.id.empty())seen.insert(t.id);
            int fresh=0;
            for(auto& t:batch)
                if(!t.id.empty()&&seen.insert(t.id).second){radioStock.push_back(std::move(t));++fresh;}
            if(fresh==0)radioRetryAfter=Clock::now()+std::chrono::seconds(15);
            else radioRetryAfter={};
            if(radioWaiting){
                if(!continueRadio())radioLoadFailed();
            }else if(canAutoFillRadio()&&queueLowOnTracks()){
                appendRadioBatch();
                if(radioStock.size()<size_t(radioBatchSize)&&fresh>0)requestRadio(false);
            }
        },[&]{radioLoadFailed();});
        receive(fMedia,[&](const Media& x){acceptMedia(x);},[&]{v.buffering=false;diag::log("stream_fail",request);v.error="获取播放地址失败。";});
        receive(fLyrics,[&](auto x){
            if(x.first!=request)return;
            v.lyrics=parseLrc(x.second);fontsChanged=true;v.lyricsState=x.second.empty()?2:0;
            setPlainLyrics(v,v.lyrics.empty()?std::string(x.second):std::string{});
            if(v.queueIndex>=0&&v.queueIndex<int(queue.size())&&!queue[v.queueIndex].id.empty()){
                const auto& id=queue[v.queueIndex].id;
                lyricsFor=id;
                if(lyricCache.size()>=24)lyricCache.erase(lyricCache.begin());
                lyricCache[id]=x.second;
            }
            diag::log("lyrics_ok",x.first,v.lyrics.size());
        },[&]{v.lyricsState=3;diag::log("lyrics_fail",request);});
        receive(fLogin,[&](auto x){
            if(!pendingLogin)return;
            v.status=x.status;if(x.done)diag::log("qr_session_ok");else if(x.expired)diag::log("qr_expired");
            if(!x.png.empty()) {covers.upload("account-qr",decode(std::move(x.png)));diag::log("qr_image_ready");v.qr="account-qr";if(GetEnvironmentVariableW(L"NETEASEMUSIC_QR_STATUS",nullptr,0)){wchar_t log[MAX_PATH]{};if(GetEnvironmentVariableW(L"NETEASEMUSIC_QR_STATUS",log,MAX_PATH)<MAX_PATH){std::ofstream o(std::filesystem::path(log),std::ios::trunc);o<<(covers.get(v.qr)?"QR_RENDERABLE":"QR_DECODE_FAILED");}}}
            if(x.expired||x.done){pendingLogin=false;v.qr.clear();if(x.done){auto p=provider;fAccount=accountWorker.post([p]{return p->account();});fRecs={};refresh();}}
            else nextPoll=Clock::now()+std::chrono::milliseconds(1800);
        },[&](const char* reason){pendingLogin=false;v.qr.clear();diag::log("qr_fail");fail(reason);if(GetEnvironmentVariableW(L"NETEASEMUSIC_QR_STATUS",nullptr,0)){wchar_t log[MAX_PATH]{};if(GetEnvironmentVariableW(L"NETEASEMUSIC_QR_STATUS",log,MAX_PATH)<MAX_PATH){std::ofstream o(std::filesystem::path(log),std::ios::trunc);o<<"QR_REQUEST_FAILED: "<<reason;}}});
        if(pendingLogin&&!uiBackground&&!fLogin.valid()&&Clock::now()>=nextPoll){auto p=provider;fLogin=accountWorker.post([p]{return p->pollLogin();});}
        v.busy=fRecs.valid()||fSearch.valid()||fLikes.valid()||pendingLogin;
        if(audioGen&&audio){
            const auto s=audio->status();
            if(s.generation==audioGen){
                if(loggedGen!=audioGen||loggedState!=s.state){
                    loggedGen=audioGen;loggedState=s.state;
                    diag::log("audio_state",request,static_cast<int>(s.state),s.errorCode);
                    if(s.state==AudioState::Playing)firstClockAt=Clock::now();
                }
                if(s.state==AudioState::Playing&&!clockAdvanced&&s.position>.12){
                    clockAdvanced=true;
                    diag::log("audio_clock_running",request,std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now()-playStarted).count(),
                        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now()-firstClockAt).count());
                }
                v.playing=s.state==AudioState::Playing&&!s.fadingOut;v.buffering=s.state==AudioState::Opening||s.state==AudioState::Buffering;
                v.seekingEnabled=s.seekable;if(s.duration>0)v.duration=s.duration;
                if(s.state==AudioState::Playing||s.state==AudioState::Paused||s.state==AudioState::Ended)v.position=s.position;
                
                if(s.state==AudioState::Error){settleListen("exception");v.error="无法播放这首歌。可重试或切换下一首。";audioGen=0;}
                if(s.state==AudioState::Ended){settleListen("playend");audioGen=0;step(1,true);}
                else observeListen(s.state,s.position);
            }
        }
        if(!hidden&&v.playing&&!audioMeter)audioMeter=std::make_unique<AppPeakMeter>();
        if(audioMeter){
            audioMeter->active(!hidden&&v.playing);
            if(!hidden){
                v.audioEnergy=audioMeter->peak();
                if(!meterObserved&&v.audioEnergy>.005f){meterObserved=true;diag::log("music_peak_available");}
            }
        }
        if(nextSave==Clock::time_point{})nextSave=Clock::now()+std::chrono::seconds(30);
        if(Clock::now()>=nextSave&&(saveDirty||v.playing)){
            save();saveDirty=false;
            nextSave=Clock::now()+std::chrono::seconds(v.playing?30:60);
        }
        pumpListenUpload();
        pumpListenVerification();
        if(!hidden&&Clock::now()>=nextListenStats){nextListenStats=Clock::now()+std::chrono::seconds(2);v.listenStats=listenSync.stats(std::time(nullptr),10);}
        sync();if(!hidden&&commentsOpen&&commentMid!=v.current.id)fetchComments();if(!hidden)colors();
        maybeRequestLyrics();
        syncSmtc();
    }
    void start(int idx,bool autoplay=true,bool restore=false,bool fromVipSkip=false) {
        if(idx<0||idx>=int(queue.size()))return;
        if(!fromVipSkip)resetVipSkipState();
        settleListen("ui");
        nextQueued=false;radioWaiting=false;radioAutoSuppressed=false;
        if(v.queueIndex>=0&&v.queueIndex!=idx)history.push_back(v.queueIndex);
        viewDirty=true;v.queueIndex=idx;auto t=queue[idx];localPlayback=!t.localPath.empty();v.duration=t.duration;v.position=restore?resumePosition:0;
        v.error.clear();v.lyrics.clear();setPlainLyrics(v,{});v.lyricsState=0;v.playing=demo;v.buffering=!demo;v.seekingEnabled=demo;
        playRequested=autoplay;requestedSeek=restore&&resumePosition>0;restorePending=false;lyricsFor.clear();saveDirty=true;

        ensureRadioQueue();
        if(demo){fontsChanged=true;v.lyrics=parseLrc("[00:00]让音乐从这里开始\n[00:06]波光映在城市的窗上\n[00:18]夜晚慢一点\n[00:28]我听见天亮之前的风");return;}
        if(audio)audio->stop();audioGen=0;playStarted=Clock::now();clockAdvanced=false;auto p=provider;auto gen=++request;
        if(!t.localPath.empty()){
            // Local music: no network request, no quality tiers; AudioPlayer already accepts files.
            diag::log("local_play",gen,idx,queue.size());
            v.actualQuality="本地文件";
            const double pos=requestedSeek?resumePosition:0.0;requestedSeek=false;
            audioGen=aud().open(t.localPath,playRequested,t.gainDb,t.peak,pos);
            return;
        }
        listenBegin(t);
        diag::log("play_request",gen,idx,queue.size());
        v.actualQuality.clear();
        const auto wanted=playbackQualityKeys[size_t(v.musicQuality)];
        fMedia=mediaWorker.post([p,t,gen,wanted]{
            try{
                auto stream=p->playStream(t,wanted);
                Media m; m.request=gen; m.url=std::move(stream.url); m.quality=std::move(stream.quality); m.gainDb=t.gainDb; m.peak=t.peak; return m;
            }catch(const PlaybackError& e){
                Media m; m.request=gen; m.gainDb=t.gainDb; m.peak=t.peak; m.errorKind=e.kind(); return m;
            }catch(...){
                Media m; m.request=gen; m.gainDb=t.gainDb; m.peak=t.peak; m.errorKind=PlaybackErrorKind::UnknownError; return m;
            }
        },true);
    }
    void step(int dir,bool ended=false,bool fromVipSkip=false){
        if(queue.empty())return;
        if(fromVipSkip){
            if(v.queueIndex<0||v.queueIndex>=int(queue.size())){finishVipSkip();return;}
            vipSkip.noteSkipped(queue[size_t(v.queueIndex)]);
            const auto next=vipSkip.next(queue,v.queueIndex,v.repeat,v.shuffle);
            if(!next){finishVipSkip();return;}
            vipSkip.noteSkipped(queue[size_t(*next)]);
            start(*next,true,false,true);
            return;
        }
        if(dir>0&&nextQueued&&v.queueIndex+1<int(queue.size())){start(v.queueIndex+1);return;}
        int next=v.queueIndex+dir;
        if(ended&&v.repeat==2){start(v.queueIndex);return;}
        if(dir<0&&v.position>3&&audioGen){if(audio)audio->seek(0);return;}
        if(!radioQueue&&v.shuffle&&queue.size()>1&&dir>0){
            static std::mt19937 g(std::random_device{}());
            next=int(std::uniform_int_distribution<size_t>(0,queue.size()-2)(g));if(next>=v.queueIndex)++next;
        } else if(!radioQueue&&v.shuffle&&dir<0&&!history.empty()){
            next=history.back();history.pop_back();v.queueIndex=-1;
        }
        if(dir>0&&next>=int(queue.size())&&!localPlayback&&v.signedIn&&!accountChanging&&(!demo||radioQueue||!radioStock.empty())){
            radioAutoSuppressed=false;
            if(!continueRadio()&&!radioWaiting){
                requestRadio(true);
                if(fRadioFill.valid()){radioWaiting=true;playRequested=true;v.buffering=true;viewDirty=true;}
            }
            return;
        }
        if(next<0||next>=int(queue.size())) {if(v.repeat!=1)return;next=next<0?int(queue.size())-1:0;}
        start(next);
    }
    const std::vector<Track>& source(const std::string& s) const {
        if(s=="liked")return likes;if(s=="results")return results;if(s=="queue"||s=="current")return queue;if(s=="playlist")return playlistTracks;if(s=="local")return localTracks;return recommendations;
    }
    std::filesystem::path listenSyncFile() const{
        auto p=prefPath();return p.empty()?std::filesystem::path{}:p.parent_path()/L"listen-sync-v1.txt";
    }
    void listenBegin(const Track& t){
        if(demo||!t.localPath.empty()||t.id.empty())return;
        listensync::SessionInput in;
        in.songId=t.id;in.title=t.title;in.artist=t.artist;in.album=t.album;
        in.sourceId=playContextId;in.sourcePlaylist=playContextLabel;
        in.accountKey=listenAccountKey;in.durationSeconds=double(t.duration);
        in.uploadChannel=v.listenChannel;
        listenSync.beginSession(in,std::time(nullptr));
        listenWeblogStartSession.clear();
        if(v.listenChannel==int(listensync::UploadChannel::Weblog)&&v.signedIn&&!listenAccountKey.empty()){
            long long id=0;
            try{id=std::stoll(t.id);}catch(...){id=0;}
            if(id>0){
                listenWeblogStartSession=listenSync.activeSession().sessionId;
                auto p=provider;const auto key=listenAccountKey;
                (void)listenWorker.post([p,id,key]{
                    try{
                        const auto session=p->listenAccountSession();
                        if(!session.accountId.empty()&&listensync::accountKeyFor(session.accountId)==key)
                            weblog::uploadStart(id,session.cookieHeader);
                    }catch(...){}
                });
            }
        }
        v.listenStats=listenSync.stats(std::time(nullptr),10);
    }
    void settleListen(const char* reason){
        if(demo)return;
        auto ended=listenSync.endSession(reason,std::time(nullptr));
        if(ended)diag::log("listen_settle",int(ended->syncState),int64_t(std::llround(ended->actualListenSeconds)));
        v.listenStats=listenSync.stats(std::time(nullptr),10);
        nextListenUpload=Clock::now();
        pumpListenUpload();
        viewDirty=true;
    }
    void observeListen(AudioState state,double position){
        if(demo||!listenSync.active())return;
        const auto nowSec=std::time(nullptr);
        listenSync.observePlayback(state==AudioState::Playing,position,v.duration,nowSec);
        listenSync.checkpoint(nowSec,false);
    }
    void pumpListenUpload(){
        if(demo||!v.signedIn||listenAccountKey.empty()||fListenUpload.valid()||Clock::now()<nextListenUpload)return;
        const auto nowSec=std::time(nullptr);
        auto s=listenSync.nextPending(listenAccountKey,nowSec);
        if(!s){nextListenUpload=Clock::now()+std::chrono::seconds(2);return;}
        const int totalSec=std::max(1,int(std::llround(s->durationSeconds)));
        const int playedSec=std::clamp(int(std::llround(s->actualListenSeconds)),1,totalSec);
        long long songIdNum=0;
        try{songIdNum=std::stoll(s->songId);}catch(...){songIdNum=0;}
        if(songIdNum<=0){
            listenSync.markUploadFailed(s->sessionId,"protocol","歌曲 ID 无效",nowSec,false,false);
            diag::log("listen_upload_fail",0,0);
            nextListenUpload=Clock::now()+std::chrono::seconds(2);return;
        }
        listenUploadingId=s->sessionId;
        listenSync.markSending(s->sessionId,nowSec);
        ncbl::SongInfo song;
        song.id=songIdNum;song.name=s->title;song.artist=s->artist;song.bitrate=320;song.level="exhigh";song.timeSeconds=totalSec;
        ncbl::SourceInfo source;
        source.id=s->sourceId.empty()?s->songId:s->sourceId;source.type="track";source.name="list";
        const bool plvAccepted=s->plvAccepted,pldAccepted=s->pldAccepted;
        const std::string expectedKey=listenAccountKey;
        const int channel=s->uploadChannel;
        const std::string endReason=s->endReason;
        const bool weblogStarted=channel==int(listensync::UploadChannel::Weblog)&&listenWeblogStartSession==s->sessionId;
        auto p=provider;
        diag::log("listen_upload_start",playedSec,songIdNum);
        fListenUpload=listenWorker.post([p,song,source,playedSec,totalSec,plvAccepted,pldAccepted,expectedKey,channel,endReason,songIdNum,weblogStarted]{
            ListenUploadOutcome out;
            try{
                const auto session=p->listenAccountSession();
                if(session.accountId.empty()||listensync::accountKeyFor(session.accountId)!=expectedKey){
                    out.accountMismatch=true;return out;
                }
                if(channel==int(listensync::UploadChannel::Weblog)){
                    auto copyError=[&](const weblog::UploadResult& r){
                        out.errorClass=r.errorClass;out.error=r.errorDetail;out.retryable=r.retryable;
                        out.responseUnknown=r.responseUnknown;out.httpStatus=r.httpStatus;out.serverCode=r.serverCode;
                    };
                    if(!plvAccepted&&!weblogStarted){
                        const auto start=weblog::uploadStart(songIdNum,session.cookieHeader);
                        if(!start.accepted){copyError(start);return out;}
                    }
                    out.plvAccepted=true;
                    const auto finish=weblog::uploadFinish(songIdNum,playedSec,endReason=="playend",session.cookieHeader);
                    if(!finish.accepted){copyError(finish);return out;}
                    out.pldAccepted=true;out.accepted=true;
                    return out;
                }
                const auto ctx=scrobblev1::makeContext(session.accountId,session.cookieHeader);
                const auto rep=scrobblev1::upload(ctx,song,source,playedSec,totalSec,plvAccepted,pldAccepted,ncbl::kClientlogHost,15);
                out.accepted=rep.accepted;out.plvAccepted=rep.plvAccepted;out.pldAccepted=rep.pldAccepted;
                out.responseUnknown=rep.responseUnknown;out.retryable=rep.retryable;
                out.plvFileName=rep.plvFileName;out.pldFileName=rep.pldFileName;
                out.errorClass=scrobblev1::errorClassName(rep.error);out.error=rep.errorDetail;
                out.httpStatus=rep.httpStatus;out.serverCode=rep.serverCode;
            }catch(const std::exception& e){
                out.errorClass="client_exception";out.error=e.what();out.retryable=true;out.responseUnknown=true;
            }
            return out;
        });
    }
    void fetchListenServer(bool force=false){
        if(demo)return;
        if(!v.signedIn){v.listenServerState=LoadState::Idle;viewDirty=true;return;}
        if(fListenServer.valid())return;
        const auto now=Clock::now();
        if(!force&&listenServerFetchedAt!=Clock::time_point{}&&now-listenServerFetchedAt<std::chrono::seconds(60))return;
        v.listenServerState=LoadState::Loading;viewDirty=true;diag::log("listen_server_start");
        auto p=provider;
        fListenServer=listenServerWorker.post([p]{return p->listenServerData();});
    }
    static bool serverMatchesListenSession(const listensync::PlaySession& s,const listensync::ServerData& d){
        const std::int64_t startMs=s.startedAt*1000;
        auto hit=[&](const listensync::ServerSong& x){
            if(x.songId!=s.songId||x.playTime<=0)return false;
            if(x.playTime>=100000000000LL)return x.playTime>=startMs-5000;
            return x.playTime>=s.startedAt-5;
        };
        if(d.recentOk)for(const auto& x:d.recent)if(hit(x))return true;
        if(d.todayOk)for(const auto& x:d.todaySongs)if(hit(x))return true;
        return false;
    }
    void verifyListenSessions(const listensync::ServerData& d){
        if(!d.loggedIn||!d.ok)return;
        const auto nowSec=std::time(nullptr);
        const auto cands=listenSync.verificationCandidates(nowSec);
        if(cands.empty())return;
        for(const auto& s:cands){
            if(serverMatchesListenSession(s,d))listenSync.markVerificationAttempt(s.sessionId,true,nowSec);
            else if(d.recentOk||d.todayOk||d.weekRankOk)listenSync.markVerificationAttempt(s.sessionId,false,nowSec);
        }
        v.listenStats=listenSync.stats(nowSec,10);viewDirty=true;
    }
    void pumpListenVerification(){
        if(demo||!v.signedIn||fListenServer.valid()||Clock::now()<nextListenVerify)return;
        nextListenVerify=Clock::now()+std::chrono::seconds(15);
        const auto nowSec=std::time(nullptr);
        const auto cands=listenSync.verificationCandidates(nowSec);
        if(cands.empty())return;
        const auto now=Clock::now();
        if(listenServerFetchedAt!=Clock::time_point{}&&now-listenServerFetchedAt<std::chrono::seconds(10)){
            verifyListenSessions(serverListenData);return;
        }
        fetchListenServer(true);
    }
    void libraryMessage(std::string text){v.libraryNotice=std::move(text);libraryNoticeUntil=Clock::now()+std::chrono::seconds(4);}
    void editPlaylist(const ViewAction& a) {
        if(!v.signedIn||accountChanging||fPlaylistEdit.valid())return;
        const auto op=a.type;
        const bool create=op=="playlist-create", saved=op=="playlist-unfavorite";
        const bool rename=op=="playlist-rename", del=op=="playlist-delete";
        const bool add=op=="playlist-add-track", remove=op=="playlist-remove-track";
        if(add&&a.text=="current"&&a.index!=v.queueIndex)return;
        if(!create&&!saved&&!rename&&!del&&!add&&!remove)return;
        auto& collection=saved?savedPlaylists:ownPlaylists;
        auto where=std::find_if(collection.begin(),collection.end(),[&](const Playlist& p){return p.id==a.target;});
        if(!create&&where==collection.end()){libraryMessage("歌单已变化，请重新打开");return;}
        if((create||rename)&&(a.text.find_first_not_of(" \t\r\n")==std::string::npos||a.text.size()>240))return;
        Track song;
        if(add||remove){
            if(remove&&(a.text!="playlist"||v.selectedPlaylist.id!=a.target))return;
            const auto& items=source(a.text);
            if(a.index<0||a.index>=int(items.size())||items[a.index].id!=a.track){libraryMessage("歌曲列表已变化，请重新选择");return;}
            song=items[a.index];
        }
        if(demo){
            if(create){auto id="demo-list-"+std::to_string(++demoPlaylistSerial);collection.push_back({id,a.text,"","戏音","",0,true});demoPlaylistOverrides.emplace(id,std::vector<Track>{});}
            else if(rename)where->title=a.text;
            else if(del||saved){if(v.selectedPlaylist.id==a.target){playlistTracks.clear();v.selectedPlaylist={};v.playlistState=LoadState::Idle;detailKey.clear();}collection.erase(where);demoPlaylistOverrides.erase(a.target);}
            else {
                auto found=demoPlaylistOverrides.find(a.target);
                if(found==demoPlaylistOverrides.end()){
                    auto count=std::min(size_t(std::max(0,where->count)),recommendations.size());
                    found=demoPlaylistOverrides.emplace(a.target,std::vector<Track>(recommendations.begin(),recommendations.begin()+count)).first;
                }
                auto& rows=found->second;
                if(add&&std::none_of(rows.begin(),rows.end(),[&](auto& t){return t.id==song.id;}))rows.push_back(song);
                if(remove)std::erase_if(rows,[&](auto& t){return t.id==song.id;});
                where->count=int(rows.size());
                if(v.selectedPlaylist.id==a.target)playlistTracks=rows;
            }
            syncPlaylists();viewDirty=true;libraryMessage("歌单已更新");return;
        }
        auto p=provider;auto row=create?Playlist{}:*where;
        v.playlistWriting=true;editVisibleId=a.target;
        libraryMessage("正在更新歌单");
        fPlaylistEdit=playlistEditWorker.post([p,row=std::move(row),song=std::move(song),op,name=a.text]{
            if(op=="playlist-create")return PlaylistEdit{op,p->createPlaylist(name).id};
            if(op=="playlist-rename")p->renamePlaylist(row,name);
            else if(op=="playlist-delete")p->deletePlaylist(row);
            else if(op=="playlist-add-track")p->addToPlaylist(row,{song});
            else if(op=="playlist-remove-track")p->removeFromPlaylist(row,{song});
            else if(op=="playlist-unfavorite")p->unfavoritePlaylist(row);
            return PlaylistEdit{op,row.id};
        });
    }
    void act(const ViewAction& a) {
        const auto& k=a.type;
        if(k.empty())return; if(k!="seek"&&k!="volume")viewDirty=true;
        if(k=="seek"||k=="volume"||k=="toggle"||k=="next"||k=="prev"||k=="shuffle"||k=="repeat"||
           k=="play"||k=="enqueue"||k=="play-next"||k=="clear-queue"||k=="remove"||k=="move-up"||k=="move-down")saveDirty=true;
        if(k=="theme")return;
        if(k=="local-import"){importLocalFiles(false);return;}
        if(k=="local-import-folder"){importLocalFiles(true);return;}
        if(k=="playlist-create"||k=="playlist-rename"||k=="playlist-delete"||k=="playlist-add-track"||k=="playlist-remove-track"||k=="playlist-unfavorite"){editPlaylist(a);return;}
        else if(k=="settings-open"){manageCache();requestSystemFonts();}
        else if(k=="fonts-open")requestSystemFonts();
        else if(k=="interface-font"||k=="lyric-font"){
            const auto chosen=std::find_if(v.systemFonts.begin(),v.systemFonts.end(),[&](const auto& row){return row.id==a.text;});
            if(!a.text.empty()&&chosen==v.systemFonts.end())return;
            auto& family=k=="interface-font"?v.interfaceFontFamily:v.lyricFontFamily;
            auto& saved=k=="interface-font"?appearance.interfaceFontFamily:appearance.lyricFontFamily;
            family=a.text;saved=wide(family);forceFontRefresh=true;markAppearance();
        }
        else if(k=="interface-font-percent"||k=="lyric-font-percent"){
            const bool ui=k=="interface-font-percent";
            if(!std::isfinite(a.value))return;
            const auto n=int(std::lround(std::clamp(a.value,ui?80.:75.,ui?130.:175.)));
            (ui?v.interfaceFontPercent:v.lyricFontPercent)=n;
            (ui?appearance.interfaceFontPercent:appearance.lyricFontPercent)=DWORD(n);
            forceFontRefresh=forceFontRefresh||a.index==1;markAppearance();
        }
        else if(k=="settings-cache-clear"&&!v.cacheBusy)manageCache(true);
        else if(k=="settings-cache-folder"||k=="settings-cache-default")chooseCacheFolder(k=="settings-cache-default");
        else if(k=="settings-cache"&&!v.cacheBusy&&a.index>=0&&a.index<int(cacheSizesMiB.size())){
            v.cacheLimit=a.index;appearance.cacheLimit=DWORD(a.index);markAppearance();manageCache(false,true);
        }
        else if((k=="settings-ui-font"||k=="settings-lyric-font")&&a.index>=0&&a.index<int(fontFamilies.size())){
            if(k=="settings-ui-font"){
                v.interfaceFont=a.index;v.interfaceFontFamily=a.index?utf8(fontFamilies[size_t(a.index)]):"";
                appearance.interfaceFontFamily=wide(v.interfaceFontFamily);
            }else{
                v.lyricFont=a.index;v.lyricFontFamily=a.index?utf8(fontFamilies[size_t(a.index)]):"";
                appearance.lyricFontFamily=wide(v.lyricFontFamily);
            }
            forceFontRefresh=true;
            appearance.interfaceFont=DWORD(v.interfaceFont);appearance.lyricFont=DWORD(v.lyricFont);markAppearance();
        }
        else if(k=="settings-lyric-size"&&a.index>=0&&a.index<int(lyricFontSizes.size())){
            v.lyricSize=a.index;appearance.lyricSize=DWORD(a.index);
            v.lyricFontPercent=lyricFontSizes[size_t(a.index)];appearance.lyricFontPercent=DWORD(v.lyricFontPercent);
            forceFontRefresh=true;markAppearance();
        }
        else if(k=="settings-quality"&&a.index>=0&&a.index<int(playbackQualityKeys.size())){
            v.musicQuality=a.index;appearance.musicQuality=DWORD(a.index);markAppearance();
        }
        else if(k=="settings-interlude"){v.interludeComments=!v.interludeComments;appearance.interludeComments=v.interludeComments;markAppearance();}
        else if(k=="interlude-comment"&&v.interludeComments&&a.text==v.current.id&&a.text!=v.interludeRequested&&v.queueIndex>=0&&v.queueIndex<int(queue.size())){
            const auto& t=queue[v.queueIndex];
            if(!t.localPath.empty()){v.interludeRequested=t.id;v.interludeComment={};return;}
            v.interludeRequested=t.id;v.interludeComment={};
            if(commentMid==t.id&&v.commentsState==LoadState::Ready){
                if(!hotComments.empty())v.interludeComment=hotComments.front();
            }else if(demo){v.interludeComment={"demo","戏音","很喜欢这里，旋律突然安静下来。","",0,0};}
            else {auto p=provider;fInterlude=interludeWorker.post([p,t]{return std::pair{t.id,p->comments(t,{})};},true);}
            fontsChanged=true;
        }
        else if(k=="settings-fade"){v.playbackFade=!v.playbackFade;appearance.playbackFade=v.playbackFade;
            if(!demo){audioFadePending=v.playbackFade;if(audio)audio->setPlaybackFade(v.playbackFade);}markAppearance();}
        else if(k=="settings-balance"&&a.index>=0&&a.index<4){v.volumeBalance=a.index;appearance.volumeBalance=DWORD(a.index);
            if(!demo){audioBalancePending=a.index;if(audio)audio->setVolumeBalance(a.index);}markAppearance();}
        else if(k=="settings-wave"){v.waveProgress=!v.waveProgress;appearance.waveProgress=v.waveProgress;markAppearance();}
        else if(k=="settings-close-to-tray"){v.closeToTray=!v.closeToTray;appearance.closeToTray=DWORD(v.closeToTray);markAppearance();}
        else if(k=="settings-system-media"){
            v.systemMediaControl=!v.systemMediaControl;appearance.systemMediaControl=v.systemMediaControl;markAppearance();
            if(v.systemMediaControl)smtcInitFailed=false;
            if(systemMediaModeChanged)systemMediaModeChanged(v.systemMediaControl);
        }
        else if(k=="settings-fullscreen-autohide"){v.fullscreenAutoHide=!v.fullscreenAutoHide;appearance.fullscreenAutoHide=DWORD(v.fullscreenAutoHide);markAppearance();}
        else if(k=="settings-fullscreen-idle"&&a.index>=0&&a.index<6){v.fullscreenIdleIndex=a.index;appearance.fullscreenIdleIndex=DWORD(a.index);markAppearance();}
        else if(k=="settings-fullscreen-scope"&&a.index>=0&&a.index<3){v.fullscreenHideScope=a.index;appearance.fullscreenHideScope=DWORD(a.index);markAppearance();}
        else if(k=="settings-fullscreen-animation"&&a.index>=0&&a.index<2){v.fullscreenHideAnimation=a.index;appearance.fullscreenHideAnimation=DWORD(a.index);markAppearance();}
        else if(k=="settings-listen-channel"&&a.index>=0&&a.index<2){v.listenChannel=a.index;appearance.listenChannel=DWORD(a.index);markAppearance();}
        else if(k=="settings-backdrop"){v.backdropMode=std::clamp(a.index,0,3);appearance.dynamicBackdrop=DWORD(v.backdropMode);markAppearance();}
        else if(k=="glass-debug-toggle"){v.glassDebug=!v.glassDebug;appearance.glassDebug=v.glassDebug;markAppearance();}
        else if(k=="material"){v.material=0;appearance.material=0;}
        else if(k=="accent"){v.accentRgb=v.manualAccentRgb=unsigned(std::clamp(a.value,0.,16777215.));appearance.color=v.manualAccentRgb;v.followAlbumColors=false;appearance.followAlbumColors=0;markAppearance();}
        else if(k=="album-colors"){v.followAlbumColors=!v.followAlbumColors;appearance.followAlbumColors=v.followAlbumColors;markAppearance();}
        else if(k=="wallpaper"){chooseWallpaper(int(a.value));}
        else if(k=="wallpaper-file"&&!demo){auto path=wallpaper::selectFile(mainWindow);if(!path.empty())chooseWallpaperImage(std::move(path));}
        else if(k=="glass-transparency"||k=="glass-refraction"||k=="glass-gloss"||k=="glass-reset"){
            const auto n=DWORD(std::clamp(std::lround(a.value),0l,100l));
            if(k=="glass-reset"){appearance.transparency=100;appearance.refraction=50;appearance.gloss=55;}
            if(k=="glass-transparency")appearance.transparency=n;
            if(k=="glass-refraction")appearance.refraction=n;
            if(k=="glass-gloss")appearance.gloss=n;
            v.glassTransparency=int(appearance.transparency);v.glassRefraction=int(appearance.refraction);v.glassGloss=int(appearance.gloss);markAppearance();
        }
        else if(k=="sidebar"){v.sidebarCollapsed=!v.sidebarCollapsed;appearance.collapsed=v.sidebarCollapsed;markAppearance();}
        else if(k=="desktop-lyrics"){v.desktopLyrics=!v.desktopLyrics;appearance.desktopLyrics=v.desktopLyrics;markAppearance();if(audio)audio->setBackground(uiBackground&&!v.desktopLyrics);}
        else if(k=="desktop-lyrics-lock"||k=="desktop-lyrics-unlock"){
            v.desktopLyricLocked=k=="desktop-lyrics-unlock"?false:!v.desktopLyricLocked;
            appearance.desktopLyricLocked=v.desktopLyricLocked;markAppearance();
        }
        else if(k=="refresh"){v.error.clear();refresh();fetchLikes();fetchPlaylists();}
        else if(k=="playlists-refresh")fetchPlaylists();
        else if(k=="discover-open"||k=="discover-refresh")fetchDiscovery(k=="discover-refresh");
        else if(k=="search-albums")searchCategory(true,a.text);
        else if(k=="search-artists")searchCategory(false,a.text);
        else if(k=="open-album")openCatalog(0,a.text);
        else if(k=="open-artist")openCatalog(1,a.text);
        else if(k=="artist-albums"&&v.selectedPlaylist.artist&&v.selectedPlaylist.id==a.text)fetchArtistAlbums(a.text);
        else if(k=="personal-fm")openCatalog(2);
        else if(k=="purchased")openCatalog(3);
        else if(k=="purchased-albums"){
            if(v.signedIn&&!demo&&!fPurchasedAlbums.valid()){
                v.purchasedAlbumsState=LoadState::Loading;auto p=provider;
                fPurchasedAlbums=purchasesWorker.post([p]{return p->purchasedAlbums();},true);
            }
        }
        else if(k=="open-playlist")openPlaylist(a.text);
        else if(k=="open-chart")openPlaylist(a.text,1);
        else if(k=="open-discovery-playlist")openPlaylist(a.text,2);
        else if(k=="playlist-retry")openPlaylist(a.text.empty()?v.selectedPlaylist.id:a.text,v.selectedPlaylist.chart?1:v.selectedPlaylist.discovery?2:0);
        else if(k=="comments-open"){
            commentsOpen=true;v.commentsHot=a.value!=0;fetchComments();
        }
        else if(k=="comments-close")closeComments();
        else if(k=="comments-hot"||k=="comments-latest"){v.commentsHot=k=="comments-hot";syncComments();}
        else if(k=="comments-more")fetchComments(true);
        else if(k=="login"&&!demo){if(fLogin.valid())return;v.qr.clear();v.error.clear();pendingLogin=true;diag::log("qr_begin");v.status="正在获取登录二维码…";auto p=provider;fLogin=accountWorker.post([p]{return p->beginLogin();});}
        else if(k=="cancel-login"&&!demo){pendingLogin=false;v.qr.clear();provider->cancelLogin();diag::log("qr_cancel");fLogin={};}
        else if(k=="logout"&&!demo){
            settleListen("ui");listenAccountId.clear();listenAccountKey.clear();serverListenData={};v.listenServerState=LoadState::Idle;
            listenServerFetchedAt={};nextListenVerify={};fListenServer={};viewDirty=true;
            resetRadio();pendingLogin=false;accountChanging=true;v.signedIn=false;v.canLike=false;fLikeWrite={};v.likePendingId.clear();v.user.clear();v.avatar.clear();v.qr.clear();likes.clear();recommendations.clear();clearPlaylists();closeComments();fRecs={};fAccount={};fProfile={};fLogin={};fLikes={};try{provider->logout();accountChanging=false;refresh();}catch(...){accountChanging=false;v.error="退出账号未完成，请重试。";}}
        else if(k=="search"){
            const auto start=a.text.find_first_not_of(" \t\r\n");
            if(start==std::string::npos)return;
            searchText=a.text.substr(start,a.text.find_last_not_of(" \t\r\n")-start+1);
            if(albumQuery!=searchText){albumQuery.clear();fSearchAlbums={};v.searchAlbums.clear();v.searchAlbumsState=LoadState::Idle;}
            if(artistQuery!=searchText){artistQuery.clear();fSearchArtists={};v.searchArtists.clear();v.searchArtistsState=LoadState::Idle;}
            v.searchNotice.clear();results.clear();viewDirty=true;
            if(demo){
                for(const auto& t:recommendations)
                    if(t.title.find(searchText)!=std::string::npos||t.artist.find(searchText)!=std::string::npos)results.push_back(t);
                v.searchState=SearchState::Ready;
            }else{
                v.searchState=SearchState::Loading;
                auto p=provider;auto token=cancelSearch;auto version=++*token;
                fSearch=searchWorker.post([p,q=searchText,token,version]{
                    return std::pair{q,token->load()==version?p->search(q):std::vector<Track>{}};
                },true);
            }
        }
        else if(k=="play"||k=="enqueue"||k=="play-next"){
            const auto& rows=source(a.text);if(a.index<0||a.index>=int(rows.size())||(a.text=="current"&&a.index!=v.queueIndex))return;
            if(k=="play-next"){
                const bool moving=a.text=="queue";
                if((!moving&&queue.size()>=500)||(moving&&a.index==v.queueIndex))return;
                if(moving&&a.index==v.queueIndex+1){nextQueued=true;return;}
                auto track=rows[a.index];
                if(moving){
                    queue.erase(queue.begin()+a.index);
                    if(a.index<v.queueIndex)--v.queueIndex;
                }
                if(v.queueIndex<0){queue.insert(queue.begin(),std::move(track));start(0);}
                else {queue.insert(queue.begin()+std::min<size_t>(queue.size(),size_t(v.queueIndex+1)),std::move(track));history.clear();nextQueued=true;radioAutoSuppressed=false;ensureRadioQueue();}
            }else if(k=="enqueue"){if(queue.size()<500){queue.push_back(rows[a.index]);radioAutoSuppressed=false;ensureRadioQueue();}}
            else {if(a.text!="queue"&&a.text!="current"){
                auto digitId=[](const std::string& id){if(id.empty())return std::string{};for(char c:id)if(c<'0'||c>'9')return std::string{};return id;};
                if(a.text=="playlist"){playContextId=digitId(v.selectedPlaylist.id);playContextLabel=v.selectedPlaylist.title.empty()?(v.selectedPlaylist.artist?"歌手":v.selectedPlaylist.album?"专辑":"歌单"):v.selectedPlaylist.title;}
                else if(a.text=="liked"){playContextId.clear();playContextLabel="我的喜欢";}
                else if(a.text=="results"){playContextId.clear();playContextLabel="搜索结果";}
                else if(a.text=="recommendations"){playContextId.clear();playContextLabel="推荐歌曲";}
                else{playContextId.clear();playContextLabel="播放队列";}
                resetRadio(a.text=="playlist"&&v.selectedPlaylist.personalFm);
                if(radioQueue){
                    const auto first=(a.index/radioBatchSize)*radioBatchSize;
                    const auto last=std::min(rows.size(),size_t(first+radioBatchSize));
                    queue.assign(rows.begin()+first,rows.begin()+last);
                    std::unordered_set<std::string> seen;
                    for(const auto& t:queue)seen.insert(t.id);
                    for(auto i=last;i<rows.size();++i)
                        if(!rows[i].id.empty()&&seen.insert(rows[i].id).second)radioStock.push_back(rows[i]);
                    history.clear();v.queueIndex=-1;start(a.index-first);return;
                }
                queue=rows;history.clear();v.queueIndex=-1;
            }start(a.index);}
        }
        else if(k=="toggle"){
            if(demo){v.playing=!v.playing;return;}
            if(restorePending&&v.queueIndex>=0){start(v.queueIndex,true,true);return;}
            if(v.buffering){playRequested=!playRequested;if(audioGen){if(playRequested)aud().play();else if(audio)audio->pause();}return;}
            if(v.playing){if(!demo)listenSync.checkpoint(std::time(nullptr),true);if(audio)audio->pause();}else if(audioGen)aud().play();else if(v.queueIndex>=0)start(v.queueIndex);
        }
        else if(k=="stop")requestStop();
        else if(k=="next"||k=="prev")step(k=="next"?1:-1);
        else if(k=="seek"){
            if(v.seekingEnabled||demo){v.position=std::max(0.,a.value);if(!demo)listenSync.noteSeek(v.position);if(restorePending)resumePosition=v.position;else if(!demo&&audio)audio->seek(v.position);smtcTimelineDirty=true;}
        }
        else if(k=="volume"){v.volume=std::clamp(a.value,0.,1.);audioVolumePending=float(v.volume);if(!demo&&audio)audio->setVolume(float(v.volume));}
        else if(k=="shuffle"){v.shuffle=!v.shuffle;history.clear();}
        else if(k=="repeat")v.repeat=(v.repeat+1)%3;
        else if(k=="remove"&&a.index>=0&&a.index<int(queue.size())&&a.index!=v.queueIndex){
            queue.erase(queue.begin()+a.index);if(a.index<v.queueIndex)--v.queueIndex;history.clear();ensureRadioQueue();
        }
        else if(k=="clear-queue"){
            resetRadio();radioAutoSuppressed=true;nextQueued=false;
            if(v.queueIndex>=0&&v.queueIndex<int(queue.size())){
                auto t=queue[v.queueIndex];queue={std::move(t)};v.queueIndex=0;
            }else queue.clear();
            history.clear();
        }
        else if(k=="move-up"||k=="move-down"){
            const int to=a.index+(k=="move-up"?-1:1);
            if(a.index>=0&&a.index<int(queue.size())&&to>=0&&to<int(queue.size())){
                std::swap(queue[a.index],queue[to]);
                if(v.queueIndex==a.index)v.queueIndex=to;else if(v.queueIndex==to)v.queueIndex=a.index;
                history.clear();
            }
        }
        else if(k=="like"){
            if(!v.signedIn||fLikeWrite.valid())return;
            const auto old=std::find_if(likes.begin(),likes.end(),[&](const auto& r){return r.id==a.text;});
            const bool on=old==likes.end();
            std::optional<Track> track;
            if(!on)track=*old;
            else for(auto sourceName:{"recommendations","results","queue","playlist"}){
                const auto& rows=source(sourceName);
                const auto hit=std::find_if(rows.begin(),rows.end(),[&](const auto& r){return r.id==a.text;});
                if(hit!=rows.end()){track=*hit;break;}
            }
            if(!track)return;
            if(!track->localPath.empty())return; // local files have no online like state
            if(demo){if(on)likes.insert(likes.begin(),*track);else likes.erase(old);}
            else{
                v.likePendingId=a.text;
                auto providerCopy=provider;
                fLikeWrite=likeWriteWorker.post([providerCopy,t=*track,on]{
                    providerCopy->setLiked(t,on);return LikeResult{t,on};
                });
            }
        }
        else if(k=="listen-stats-open"){fetchListenServer(false);}
        else if(k=="listen-stats-refresh"){fetchListenServer(true);}
        else if(k=="listen-record-retry"){
            const auto nowSec=std::time(nullptr);
            if(listenSync.requeueFailed(a.text,listenAccountKey,nowSec)){
                v.listenStats=listenSync.stats(nowSec,10);
                nextListenUpload=Clock::now();
                viewDirty=true;
            }
        }
        else if(k=="clear-error")v.error.clear();
    }
};

struct Gpu {
    ComPtr<ID3D11Device> device;ComPtr<ID3D11DeviceContext> ctx;ComPtr<IDXGISwapChain> swap;ComPtr<ID3D11RenderTargetView> rtv;
    int w=0,h=0;
    ice_glass::dx11::Renderer glass; bool glassOk=false;
    ComPtr<ID3D11RenderTargetView> stage; ComPtr<ID3D11ShaderResourceView> source; UINT sceneW=0,sceneH=0;
    ComPtr<ID3D11Texture2D> compositeSource;
    ComPtr<ID3D11ShaderResourceView> compositeSrv;
    struct GlassJob {
        Gpu* owner=nullptr;
        ice_glass::dx11::Lens lens;
        ImU32 accent=0;
    };
    std::array<GlassJob,24> glassJobs{};
    size_t glassJobCount=0;
    std::vector<ice_glass::dx11::Lens> lenses; int priorMode=-1; ImU32 priorAccent=0;
    struct Motion { ice_glass::Spring x,y,hover,down; bool set=false; };
    std::array<Motion,24> lightMotion{};int motionSlots=0;
    ice_glass::dx11::Renderer presetRenderer;bool presetTried=false,presetOk=false;
    ComPtr<ID3D11ShaderResourceView> wallpaperSrv;std::array<ComPtr<ID3D11ShaderResourceView>,4> thumbnails;
    static constexpr UINT lumaCols=48,lumaRows=27;
    std::array<float,lumaCols*lumaRows> wallpaperLuma{};
    bool lumaReady=false;
    AmbientRenderer ambient;
    AmbientFrame ambientFrame;
    bool ambientDrawn=false;
    bool enqueueAmbient(ImDrawList* dl,const AmbientFrame& p) {
        if(!ambient.initialize(device.Get()))return false;
        ambientFrame=p;
        dl->AddCallback([](const ImDrawList*,const ImDrawCmd* cmd){
            auto& gpu=*static_cast<Gpu*>(cmd->UserCallbackData);
            const auto& clip=cmd->ClipRect;
            const auto bound=[](float value,int upper){return LONG(std::clamp(value,0.f,float(upper)));};
            const D3D11_RECT r{bound(clip.x,gpu.w),bound(clip.y,gpu.h),bound(clip.z,gpu.w),bound(clip.w,gpu.h)};
            gpu.ambient.draw(gpu.ctx.Get(),gpu.ambientFrame,r);gpu.ambientDrawn=true;
        },this);
        dl->AddCallback(ImDrawCallback_ResetRenderState,nullptr);
        return true;
    }
    int wallpaperId=-1;bool wallpaperDark=true;uint64_t wallpaperRevision=~uint64_t(0),thumbRevision=~uint64_t(0);
    bool init(HWND hwnd,bool warp){
        DXGI_SWAP_CHAIN_DESC d{};d.BufferDesc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;d.SampleDesc.Count=1;d.BufferUsage=DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.BufferCount=2;d.OutputWindow=hwnd;d.Windowed=TRUE;d.SwapEffect=DXGI_SWAP_EFFECT_FLIP_DISCARD;
        const D3D_FEATURE_LEVEL f=D3D_FEATURE_LEVEL_11_0;
        if(FAILED(D3D11CreateDeviceAndSwapChain(nullptr,warp?D3D_DRIVER_TYPE_WARP:D3D_DRIVER_TYPE_HARDWARE,nullptr,0,&f,1,D3D11_SDK_VERSION,&d,&swap,&device,nullptr,&ctx)))return false;
        glassOk=SUCCEEDED(glass.Initialize(device.Get()));
        if(!glassOk)diag::log("glass_renderer_fallback");
        lenses.reserve(24);return true;
    }
    bool resize(int x,int y){
        if(rtv&&w==x&&h==y){makeScene();return true;}
        if(x<=0||y<=0)return false;
        ctx->OMSetRenderTargets(0,nullptr,nullptr);rtv.Reset();
        if(FAILED(swap->ResizeBuffers(0,UINT(x),UINT(y),DXGI_FORMAT_UNKNOWN,0)))return false;
        ComPtr<ID3D11Texture2D> b;
        if(FAILED(swap->GetBuffer(0,IID_PPV_ARGS(&b)))||FAILED(device->CreateRenderTargetView(b.Get(),nullptr,&rtv)))return false;
        w=x;h=y;priorMode=-1;stage.Reset();source.Reset();compositeSource.Reset();compositeSrv.Reset();wallpaperSrv.Reset();wallpaperId=-1;lightMotion={};
        if(glassOk){
            D3D11_TEXTURE2D_DESC desc{};b->GetDesc(&desc);sceneW=desc.Width=std::max(1u,desc.Width/2);sceneH=desc.Height=std::max(1u,desc.Height/2);
        }
        makeScene();
        return true;
    }
    // Creates the half-resolution glass scene target on demand. Background suspension
    // releases it through Gpu::releaseAll(); the first visible frame rebuilds it.
    void makeScene(){
        if(!glassOk||!swap||!w||!h||(stage&&source))return;
        ComPtr<ID3D11Texture2D> b; if(FAILED(swap->GetBuffer(0,IID_PPV_ARGS(&b))))return;
        D3D11_TEXTURE2D_DESC desc{};b->GetDesc(&desc);sceneW=desc.Width=std::max(1u,desc.Width/2);sceneH=desc.Height=std::max(1u,desc.Height/2);desc.BindFlags=D3D11_BIND_RENDER_TARGET|D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> scene;
        if(FAILED(device->CreateTexture2D(&desc,nullptr,&scene))||
           FAILED(device->CreateRenderTargetView(scene.Get(),nullptr,&stage))||
           FAILED(device->CreateShaderResourceView(scene.Get(),nullptr,&source))){
            stage.Reset();source.Reset();diag::log("glass_target_fallback");
        } else priorMode=-1;
    }
    bool glassReady() const {return glassOk&&stage&&source;}
    void lens(float x,float y,float ww,float hh,int role,const ViewState& v) {
        if(!glassReady()||v.material==3||ww<=0||hh<=0||lenses.size()>=64)return;
        // With a photo/preset the light-theme readability veil is drawn by the UI.
        // Do not apply a second, full-window glass (and its fixed tint) to the scene.
        if(role==0&&!v.dark&&v.wallpaperVisible)return;
        const float z=v.scale;
        if(x+ww<0||y+hh<0||x*z>=w||y*z>=h)return;
        ice_glass::dx11::Lens l{};
        l.x=x*z;l.y=y*z;l.w=ww*z;l.h=hh*z;
        l.radius=(role==2?20.f:role==4?std::min(ww,hh)*.49f:role==1?11.f:0.f)*z;
        l.scale=z;l.light=v.dark?0.f:1.f;l.style=role==2?.33f:role==4?.38f:.14f;
        const auto m=ImGui::GetIO().MousePos;
        const bool over=role!=0&&std::isfinite(m.x)&&std::isfinite(m.y)&&m.x>=l.x&&m.x<=l.x+l.w&&m.y>=l.y&&m.y<=l.y+l.h;
        l.mouseX=over?m.x:l.x+l.w*.5f;l.mouseY=over?m.y:l.y+l.h*.5f;
        l.hover=over?.67f:0.f;l.down=over&&ImGui::IsMouseDown(0)?.57f:0.f;
        if(v.material==0){l.bend=(role==2?17.f:12.f)*z;l.tint=.35f;l.gloss=.80f;l.opacity=.89f;}
        if(v.material==1){l.bend=3.5f*z;l.tint=.83f;l.gloss=.11f;l.opacity=.96f;}
        if(v.material==2){l.bend=6.f*z;l.tint=.62f;l.gloss=.32f;l.opacity=.97f;}
        const float transparency=std::clamp(v.glassTransparency,0,100)*.01f;
        const float refract=std::clamp(v.glassRefraction,0,100)*.02f;
        const float sheen=std::clamp(v.glassGloss,0,100)/55.f;
        l.bend*=refract*(role==4?1.30f:1.f);
        l.tint=std::clamp(l.tint+(0.65f-transparency)*.55f,0.f,1.f);
        l.opacity=std::clamp(l.opacity+(0.65f-transparency)*.48f,.27f,1.f);
        const float rimStrength=role==4?1.24f:role==2?.62f:.24f;
        l.gloss=std::clamp(l.gloss*sheen*rimStrength,0.f,1.6f);
        if(role==0||role==1||role==3){l.opacity*=.72f;l.bend*=.63f;}
        lenses.push_back(l);
    }
    void addGlassJob(ImDrawList* dl,float x,float y,float ww,float hh,float radius,float strength,GlassRole role,const ViewState& v,const GlassProfiles& profile,bool scrollThumb=false){
        const int material=scrollThumb?0:profile.material(role,v.dark,v.material);
        if(!glassReady()||material==3||glassJobCount>=glassJobs.size())return;
        const float z=v.scale;
        auto& job=glassJobs[glassJobCount++];
        job={};job.owner=this;
        job.accent=IM_COL32((v.accentRgb>>16)&255,(v.accentRgb>>8)&255,v.accentRgb&255,255);
        auto& l=job.lens;
        l.x=x*z;l.y=y*z;l.w=ww*z;l.h=hh*z;l.radius=radius*z;
        l.scale=z;l.light=v.dark?0.f:1.f;l.style=.23f;
        l.mouseX=l.x+l.w*.25f;l.mouseY=l.y+l.h*.18f;
        const auto& component=glassComponents[static_cast<size_t>(role)];
        const auto& p=profile.forRole(role,v.dark);
        const float clarity=std::clamp(v.glassTransparency,0,100)*.01f;
        const bool neutral=p[MaterialMode]==1||p[MaterialMode]==3||p[MaterialMode]==4||(p[MaterialMode]==0&&component.neutral);
        if(neutral)job.accent=IM_COL32(128,128,128,255);
        l.style=neutral?0.f:p[MaterialMode]==2?.70f:component.accent;
        l.tint=std::clamp((100-p[Clarity])*.01f+(.65f-clarity)*component.clarityResponse
            +(material==1?.25f:material==2?.095f:material==4?.11f:0.f),0.f,1.f);
        if(!v.dark){
            // A clear component has no intrinsic white coating. The per-component
            // setting still sets its density, but global transparency can lighten it.
            const float personal=float(p[Clarity])*.01f;
            const float lightWash=(1.f-personal)*(.55f+.45f*(1.f-clarity));
            const float finish=(material==1?.25f:material==2?.095f:material==4?.11f:0.f)*(1.f-personal);
            l.tint=std::clamp(lightWash+finish+std::max(0.f,.65f-clarity)*component.clarityResponse,0.f,1.f);
        }
        const float amount=std::clamp(v.glassRefraction,0,100)/50.f*(material==1?.35f:material==2?.67f:1.f);
        l.opacity=strength*p[Blend]*.01f;
        l.bend=float(p[BendPx])*z*amount;
        if(role==GlassRole::Cover){
            // These are fixed optical zones in the lens pass. Artwork alone rotates beneath them.
            l.pairedAngle=-2.35619449f;
            l.pairedBend=2.f*float(p[OrbitPx])*z*amount;
        }
        l.gloss=float(p[Gloss])*.01f*(material==1?.30f:material==2?.66f:1.f)*std::clamp(v.glassGloss/55.f,0.f,1.8f);
        const auto m=ImGui::GetIO().MousePos;
        if(ImGui::IsMousePosValid(&m)){
            const float radiusPx=std::min(l.radius,std::min(l.w,l.h)*.5f);
            const float dx=std::abs(m.x-l.x-l.w*.5f)-l.w*.5f+radiusPx;
            const float dy=std::abs(m.y-l.y-l.h*.5f)-l.h*.5f+radiusPx;
            const float d=std::hypot(std::max(dx,0.f),std::max(dy,0.f))+std::min(std::max(dx,dy),0.f)-radiusPx;
            // Hovering deep inside a plate should not warp its face.
            const float edge=std::clamp(std::min(ww,hh)*.35f,4.f,25.f);
            const float nearInside=std::clamp((edge+d/z)/std::max(3.f,edge*.55f),0.f,1.f);
            const float activation=std::clamp((6.f-d/z)/9.f,0.f,1.f)*nearInside;
            const float hover=activation*activation*(3.f-2.f*activation);
            if(hover>.001f){
                l.mouseX=m.x;l.mouseY=m.y;l.hover=hover*.36f;
                l.pointerRadius=float(p[PointerRadius])*z;
                l.pointerBend=hover*std::clamp(float(p[PointerPx])*amount,-60.f,60.f)*z;
            }
        }
        if(scrollThumb) {
            // Clear edge optics, not the volume knob's tint or white bevel.
            l.style=0.f;l.tint=.025f;l.gloss=0.f;l.opacity=strength;
            l.bend=ww*.72f*z*std::clamp(amount,0.f,1.5f);
            l.pointerBend=std::min(l.hover,.36f)*ww*.42f*z*std::clamp(amount,0.f,1.5f);
            l.pointerRadius=ww*2.f*z;
            job.accent=IM_COL32(128,128,128,255);
        }
        dl->AddCallback([](const ImDrawList*,const ImDrawCmd* cmd){
            const auto& data=*static_cast<GlassJob*>(cmd->UserCallbackData);
            data.owner->drawGlassJob(data,cmd->ClipRect);
        },&job);
    }
    void drawGlassJob(const GlassJob& job,ImVec4 clip){
        auto l=job.lens;
        l.clipLeft=clip.x;l.clipTop=clip.y;l.clipRight=clip.z;l.clipBottom=clip.w;
        if(l.x+l.w<clip.x||l.x>clip.z||l.y+l.h<clip.y||l.y>clip.w)return;
        ComPtr<ID3D11Resource> target;
        rtv->GetResource(&target);
        if(!compositeSrv){
            D3D11_TEXTURE2D_DESC info{};
            info.Width=UINT(w);info.Height=UINT(h);info.MipLevels=1;info.ArraySize=1;
            info.Format=DXGI_FORMAT_R8G8B8A8_UNORM;info.SampleDesc.Count=1;
            info.BindFlags=D3D11_BIND_SHADER_RESOURCE;
            if(FAILED(device->CreateTexture2D(&info,nullptr,&compositeSource))||
               FAILED(device->CreateShaderResourceView(compositeSource.Get(),nullptr,&compositeSrv)))return;
        }
        const float guard=std::abs(l.bend)+std::abs(l.pointerBend)*1.3f+2.f*std::abs(l.pairedBend)+8*l.scale+3;
        const auto bound=[](float value,int upper){return UINT(std::clamp(value,0.f,float(upper)));};
        const D3D11_BOX bounds{bound(std::floor(std::max(l.x,clip.x)-guard),w),bound(std::floor(std::max(l.y,clip.y)-guard),h),0,
            bound(std::ceil(std::min(l.x+l.w,clip.z)+guard),w),bound(std::ceil(std::min(l.y+l.h,clip.w)+guard),h),1};
        if(bounds.left>=bounds.right||bounds.top>=bounds.bottom)return;
        ctx->OMSetRenderTargets(0,nullptr,nullptr);
        ctx->CopySubresourceRegion(compositeSource.Get(),0,bounds.left,bounds.top,0,target.Get(),0,&bounds);
        auto* rt=rtv.Get();ctx->OMSetRenderTargets(1,&rt,nullptr);
        // The deferred renderer restores ImGui's viewport, shaders and buffers.
        glass.Draw(ctx.Get(),rt,compositeSrv.Get(),UINT(w),UINT(h),&l,1,false,job.accent);
    }
    bool presetReady(){
        if(presetTried)return presetOk;
        presetTried=true;
        // Same scene as CaesarUI-Chrome-2, without the gallery card's clip.
        std::string shader(caesar_gallery::landscapeSource);
        auto replace=[&](std::string_view a,std::string_view b){
            const auto i=shader.find(a);if(i==shader.npos)return false;shader.replace(i,a.size(),b);return true;
        };
        bool ok=replace("    if (canvas.z>1.5) return float4(0,0,0,1);",
            "    float variant=canvas.z;");
        ok=replace("float d=sdRound((p-.5)*rect.zw,rect.zw*.5,rect.w*.092);","float d=-2.;")&&ok;
        ok=replace("return float4(lerp(base,saturate(c),1.-smoothstep(-.65,.65,d)),1);",
            "if(variant>.5 && variant<1.5)c=lerp(c,c*float3(1.27,.88,.72)+float3(.08,.02,.014),.69);"
            "if(variant>1.5){float glimmer=.14*exp(-pow((p.y-.18-.055*sin(x*9.6))*10.,2.));"
            "c=lerp(c,c*float3(.67,1.10,1.34)+float3(.001,.065,.10),.76)+glimmer*float3(.05,.80,.76);}"
            "return float4(saturate(c),1.);")&&ok;
        presetOk=ok&&SUCCEEDED(presetRenderer.Initialize(device.Get(),nullptr,shader.c_str()));
        return presetOk;
    }
    ComPtr<ID3D11ShaderResourceView> uploadBitmap(const Bitmap& b){
        if(!b.w||!b.h||b.rgba.empty())return {};
        D3D11_TEXTURE2D_DESC d{};d.Width=b.w;d.Height=b.h;d.ArraySize=d.MipLevels=1;d.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count=1;d.Usage=D3D11_USAGE_IMMUTABLE;d.BindFlags=D3D11_BIND_SHADER_RESOURCE;
        const D3D11_SUBRESOURCE_DATA data{b.rgba.data(),b.w*4,0};
        ComPtr<ID3D11Texture2D> t;ComPtr<ID3D11ShaderResourceView> view;
        if(SUCCEEDED(device->CreateTexture2D(&d,&data,&t)))device->CreateShaderResourceView(t.Get(),nullptr,&view);
        return view;
    }
    ComPtr<ID3D11ShaderResourceView> drawPreset(int id,UINT ww,UINT hh) {
        if(!presetReady()||!ww||!hh)return {};
        D3D11_TEXTURE2D_DESC d{};d.Width=ww;d.Height=hh;d.ArraySize=d.MipLevels=1;d.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count=1;d.BindFlags=D3D11_BIND_RENDER_TARGET|D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> t;ComPtr<ID3D11ShaderResourceView> view;ComPtr<ID3D11RenderTargetView> target;
        if(FAILED(device->CreateTexture2D(&d,nullptr,&t))||FAILED(device->CreateRenderTargetView(t.Get(),nullptr,&target))||
           FAILED(device->CreateShaderResourceView(t.Get(),nullptr,&view)))return {};
        ImU32 colors[]={IM_COL32(135,93,221,255),IM_COL32(236,119,58,255),IM_COL32(37,170,157,255)};
        if(FAILED(presetRenderer.DrawBackdrop(ctx.Get(),target.Get(),ww,hh,float(id-1),colors[id-1],{0,0,float(ww),float(hh)})))return {};
        return view;
    }
    void cacheWallpaperLuma(){
        lumaReady=false;
        if(!wallpaperSrv)return;
        ComPtr<ID3D11Resource> resource;ComPtr<ID3D11Texture2D> image,readback;
        wallpaperSrv->GetResource(&resource);
        if(FAILED(resource.As(&image)))return;
        D3D11_TEXTURE2D_DESC d{};image->GetDesc(&d);
        d.Usage=D3D11_USAGE_STAGING;d.BindFlags=0;d.CPUAccessFlags=D3D11_CPU_ACCESS_READ;d.MiscFlags=0;
        if(FAILED(device->CreateTexture2D(&d,nullptr,&readback)))return;
        ctx->CopyResource(readback.Get(),image.Get());
        D3D11_MAPPED_SUBRESOURCE map{};
        if(FAILED(ctx->Map(readback.Get(),0,D3D11_MAP_READ,0,&map)))return;
        for(UINT y=0;y<lumaRows;++y)for(UINT x=0;x<lumaCols;++x){
            unsigned sums[3]{};
            for(UINT j=0;j<3;++j)for(UINT i=0;i<3;++i){
                const UINT u=std::min(d.Width-1,(6*x+2*i+1)*d.Width/(6*lumaCols));
                const UINT v=std::min(d.Height-1,(6*y+2*j+1)*d.Height/(6*lumaRows));
                const auto* p=static_cast<const uint8_t*>(map.pData)+size_t(v)*map.RowPitch+4*u;
                for(int k=0;k<3;++k)sums[k]+=p[k];
            }
            const size_t idx=size_t(y)*lumaCols+x;
            wallpaperLuma[idx]=(.2126f*sums[0]+.7152f*sums[1]+.0722f*sums[2])/(9.f*255.f);
        }
        ctx->Unmap(readback.Get(),0);lumaReady=true;

    }
    float sampleWallpaper(float x,float y) const {
        const float u=std::clamp(x*lumaCols-.5f,0.f,float(lumaCols-1));
        const float v=std::clamp(y*lumaRows-.5f,0.f,float(lumaRows-1));
        const UINT i=UINT(u),j=UINT(v),r=std::min(i+1,lumaCols-1),b=std::min(j+1,lumaRows-1);
        return std::lerp(std::lerp(wallpaperLuma[j*lumaCols+i],wallpaperLuma[j*lumaCols+r],u-i),
                         std::lerp(wallpaperLuma[b*lumaCols+i],wallpaperLuma[b*lumaCols+r],u-i),v-j);
    }
    void prepareWallpaper(const ViewState& v,const Bitmap& custom,uint64_t revision){
        if(v.wallpaper==0||!glassReady()){wallpaperSrv.Reset();wallpaperId=0;lumaReady=false;return;}
        if(v.wallpaper==wallpaperId&&v.dark==wallpaperDark&&revision==wallpaperRevision)return;
        wallpaperId=v.wallpaper;wallpaperDark=v.dark;wallpaperRevision=revision;wallpaperSrv.Reset();
        const UINT ww=std::max(1u,sceneW),hh=std::max(1u,sceneH);
        if(wallpaperId>=1&&wallpaperId<=3)wallpaperSrv=drawPreset(wallpaperId,ww,hh);
        if(wallpaperId==4&&custom.w)wallpaperSrv=uploadBitmap(fillCrop(custom,ww,hh));
        lumaReady=false;
        cacheWallpaperLuma();
    }
    ImTextureID wallpaperThumb(int id,const Bitmap& custom,uint64_t revision){
        if(id<1||id>4)return 0;
        auto& slot=thumbnails[size_t(id-1)];
        if(id==4&&revision!=thumbRevision){slot.Reset();thumbRevision=revision;}
        if(!slot){
            if(id==4){if(custom.w)slot=uploadBitmap(custom.w==176&&custom.h==99?custom:fillCrop(custom,176,99));}
            else slot=drawPreset(id,176,99);
        }
        return reinterpret_cast<ImTextureID>(slot.Get());
    }
    void finish(const ViewState& v) {
        if(glassReady()&&(v.material!=3||wallpaperSrv)){
            const int mode=v.dark?0:1;
            const auto a=IM_COL32((v.accentRgb>>16)&255,(v.accentRgb>>8)&255,v.accentRgb&255,255);
            bool ok=true;
            if(!wallpaperSrv&&(mode!=priorMode||a!=priorAccent)){
                if(SUCCEEDED(glass.DrawBackdrop(ctx.Get(),stage.Get(),sceneW,sceneH,float(mode),a))){
                    priorMode=mode;priorAccent=a;
                }else ok=false;
            }
            if(ok&&FAILED(glass.Draw(ctx.Get(),rtv.Get(),wallpaperSrv?wallpaperSrv.Get():source.Get(),UINT(w),UINT(h),lenses.data(),lenses.size(),true,a)))
                diag::log("glass_frame_fallback");
        }
        auto* rt=rtv.Get();ctx->OMSetRenderTargets(1,&rt,nullptr);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        if(!glassJobCount){compositeSrv.Reset();compositeSource.Reset();}
    }
    // A0: GPU memory accounting. Queries the DXGI adapter's local/non-local video memory
    // budget/usage and reports the sizes of the textures this app owns, so app-controlled
    // memory can be separated from driver/DWM overhead.
    struct MemoryReport {
        bool dxgiOk=false;
        std::uint64_t localBudget=0, localUsage=0, nonLocalBudget=0, nonLocalUsage=0;
        std::uint64_t appSwapchain=0, appScene=0, appComposite=0, appFontAtlas=0, appCovers=0, appWallpaper=0;
        std::uint64_t appTotal() const {return appSwapchain+appScene+appComposite+appFontAtlas+appCovers+appWallpaper;}
    };
    MemoryReport memoryReport(std::uint64_t fontAtlasBytes, std::uint64_t coverBytes) const {
        MemoryReport r;
        ComPtr<IDXGIDevice> dxgiDevice;
        if(SUCCEEDED(device.As(&dxgiDevice))){
            ComPtr<IDXGIAdapter> adapter;
            if(SUCCEEDED(dxgiDevice->GetAdapter(&adapter))){
                ComPtr<IDXGIAdapter3> adapter3;
                if(SUCCEEDED(adapter.As(&adapter3))){
                    DXGI_QUERY_VIDEO_MEMORY_INFO local{}, nonLocal{};
                    if(SUCCEEDED(adapter3->QueryVideoMemoryInfo(0,DXGI_MEMORY_SEGMENT_GROUP_LOCAL,&local))&&
                       SUCCEEDED(adapter3->QueryVideoMemoryInfo(0,DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL,&nonLocal))){
                        r.dxgiOk=true;
                        r.localBudget=local.Budget; r.localUsage=local.CurrentUsage;
                        r.nonLocalBudget=nonLocal.Budget; r.nonLocalUsage=nonLocal.CurrentUsage;
                    }
                }
            }
        }
        r.appSwapchain=rtv?std::uint64_t(w)*h*4*2:0;
        r.appScene=(stage&&source)?std::uint64_t(sceneW)*sceneH*4:0;
        r.appComposite=compositeSrv?std::uint64_t(w)*h*4:0;
        r.appFontAtlas=fontAtlasBytes;
        r.appCovers=coverBytes;
        r.appWallpaper=wallpaperSrv?std::uint64_t(sceneW)*sceneH*4:0;
        return r;
    }
    // Round 4: full background teardown. Caller must have shut down the ImGui
    // DX11 backend, released Covers textures and cleared ViewState GPU
    // callbacks first. The Win32 window, App state and audio stay alive.
    void releaseAll(){
        ambient=AmbientRenderer{};
        presetRenderer=ice_glass::dx11::Renderer{};
        glass=ice_glass::dx11::Renderer{};
        glassOk=false;presetTried=false;presetOk=false;
        compositeSrv.Reset();compositeSource.Reset();stage.Reset();source.Reset();wallpaperSrv.Reset();
        for(auto& t:thumbnails)t.Reset();
        rtv.Reset();swap.Reset();
        if(ctx){ctx->ClearState();ctx->Flush();}
        ctx.Reset();device.Reset();
        w=h=0;sceneW=sceneH=0;priorMode=-1;priorAccent=0;wallpaperId=-1;wallpaperDark=true;
        wallpaperRevision=~uint64_t(0);thumbRevision=~uint64_t(0);lumaReady=false;ambientDrawn=false;
        glassJobCount=0;lenses.clear();motionSlots=0;lightMotion={};
    }
    bool capture(const std::filesystem::path& path) {
        ctx->OMSetRenderTargets(0,nullptr,nullptr);
        ComPtr<ID3D11Texture2D> b,t; if(FAILED(swap->GetBuffer(0,IID_PPV_ARGS(&b))))return false;
        D3D11_TEXTURE2D_DESC x{};b->GetDesc(&x);x.Usage=D3D11_USAGE_STAGING;x.BindFlags=x.MiscFlags=0;x.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
        if(FAILED(device->CreateTexture2D(&x,nullptr,&t)))return false;
        ctx->CopyResource(t.Get(),b.Get());D3D11_MAPPED_SUBRESOURCE m{};
        if(FAILED(ctx->Map(t.Get(),0,D3D11_MAP_READ,0,&m)))return false;
        std::ofstream o(path,std::ios::binary);BITMAPINFOHEADER a{};BITMAPFILEHEADER f{};
        f.bfType=0x4d42;f.bfOffBits=sizeof(a)+sizeof(f);f.bfSize=f.bfOffBits+DWORD(w*h*4);
        a.biSize=sizeof(a);a.biWidth=w;a.biHeight=-h;a.biPlanes=1;a.biBitCount=32;
        o.write(reinterpret_cast<char*>(&f),sizeof(f));o.write(reinterpret_cast<char*>(&a),sizeof(a));
        std::vector<unsigned char> row(size_t(w)*4);
        for(int y=0;y<h;y++){const auto* p=static_cast<unsigned char*>(m.pData)+size_t(y)*m.RowPitch;
            for(int i=0;i<w;i++){row[4*i]=p[4*i+2];row[4*i+1]=p[4*i+1];row[4*i+2]=p[4*i];row[4*i+3]=255;}
            o.write(reinterpret_cast<const char*>(row.data()),std::streamsize(row.size()));}
        ctx->Unmap(t.Get(),0);return o.good();
    }
};
HICON appIcon(int n) {return music::brand::windowIcon(n);}
bool captureWindow=false,playerChrome=false;
music::chrome::Chrome frameChrome;
struct PlayerFullscreen {
    bool active=false;
    LONG_PTR style=0;
    WINDOWPLACEMENT placement{sizeof(WINDOWPLACEMENT)};
    RECT previous{};
    bool visible=false;
    static RECT monitorRect(HWND h,HMONITOR monitor=nullptr){
        MONITORINFO info{sizeof(info)};
        return GetMonitorInfoW(monitor?monitor:MonitorFromWindow(h,MONITOR_DEFAULTTONEAREST),&info)?info.rcMonitor:RECT{};
    }
    static bool fit(HWND h,RECT r){
        return r.right>r.left&&r.bottom>r.top&&SetWindowPos(h,nullptr,r.left,r.top,r.right-r.left,r.bottom-r.top,
                         SWP_FRAMECHANGED|SWP_NOZORDER|SWP_NOOWNERZORDER|SWP_NOACTIVATE);
    }
    bool enter(HWND h){
        if(active)return true;
        const RECT target=monitorRect(h);
        if(target.right<=target.left||!GetWindowPlacement(h,&placement)||!GetWindowRect(h,&previous))return false;
        style=GetWindowLongPtrW(h,GWL_STYLE);
        visible=IsWindowVisible(h)!=FALSE;
        active=true;
        SetWindowLongPtrW(h,GWL_STYLE,(style&~LONG_PTR(WS_OVERLAPPEDWINDOW|WS_MAXIMIZE|WS_MINIMIZE))|WS_POPUP);
        if(fit(h,target))return true;
        exit(h);return false;
    }
    void exit(HWND h){
        if(!active)return;
        active=false;
        SetWindowLongPtrW(h,GWL_STYLE,style);
        if(visible){
            SetWindowPlacement(h,&placement);
            SetWindowPos(h,nullptr,0,0,0,0,SWP_FRAMECHANGED|SWP_NOMOVE|SWP_NOSIZE|SWP_NOZORDER|SWP_NOOWNERZORDER|SWP_NOACTIVATE);
        }else fit(h,previous);
    }
} playerFullscreen;
int playerFrameHit(HWND h,POINT p){
    if(playerFullscreen.active)return HTCLIENT;
    const int hit=frameChrome.hit(h,p);
    return playerChrome&&(hit==HTMINBUTTON||hit==HTMAXBUTTON||hit==HTCLOSE)?HTCLIENT:hit;
}
TaskbarMedia taskbarMedia;
TrayWindow trayWindow;
// Round 4: global media keys, effective while the window is hidden and while
// a fullscreen game owns the foreground. Registration failures (another app
// already owns a key) are logged, never fatal.
enum : int { HotkeyPlayPause=0xcb01, HotkeyNext=0xcb02, HotkeyPrev=0xcb03 };
void registerMediaHotkeys(HWND hwnd){
    if(!RegisterHotKey(hwnd,HotkeyPlayPause,MOD_NOREPEAT,VK_MEDIA_PLAY_PAUSE))diag::log("hotkey_fail",HotkeyPlayPause,GetLastError(),0);
    if(!RegisterHotKey(hwnd,HotkeyNext,MOD_NOREPEAT,VK_MEDIA_NEXT_TRACK))diag::log("hotkey_fail",HotkeyNext,GetLastError(),0);
    if(!RegisterHotKey(hwnd,HotkeyPrev,MOD_NOREPEAT,VK_MEDIA_PREV_TRACK))diag::log("hotkey_fail",HotkeyPrev,GetLastError(),0);
}
void unregisterMediaHotkeys(HWND hwnd){
    UnregisterHotKey(hwnd,HotkeyPlayPause);UnregisterHotKey(hwnd,HotkeyNext);UnregisterHotKey(hwnd,HotkeyPrev);
}
LRESULT CALLBACK wnd(HWND h,UINT m,WPARAM w,LPARAM l){
    if(trayWindow.message(h,m,w,l))return 0;
    if(taskbarMedia.message(h,m,w,l))return m==WM_APPCOMMAND?TRUE:0;
    if(m==WM_HOTKEY){
        if(w==HotkeyPlayPause)taskbarMedia.enqueue(TaskbarMedia::Action::Toggle);
        else if(w==HotkeyNext)taskbarMedia.enqueue(TaskbarMedia::Action::Next);
        else if(w==HotkeyPrev)taskbarMedia.enqueue(TaskbarMedia::Action::Previous);
        return 0;
    }
    if(m==WM_SETFOCUS)g_fullscreenAutoHide.OnFocusChanged(true);
    else if(m==WM_KILLFOCUS)g_fullscreenAutoHide.OnFocusChanged(false);
    else if(m==WM_ACTIVATE)g_fullscreenAutoHide.OnFocusChanged(LOWORD(w)!=WA_INACTIVE);
    if(m==WM_SETCURSOR&&LOWORD(l)==HTCLIENT&&playerFullscreen.active&&
       g_fullscreenAutoHide.CursorShouldHide()&&h==GetForegroundWindow()&&GetFocus()==h&&
       !IsIconic(h)&&IsWindowVisible(h)){
        SetCursor(nullptr);
        return TRUE;
    }
    if(playerFullscreen.active){
        if(m==WM_MOUSEMOVE){
            const POINT pt{GET_X_LPARAM(l),GET_Y_LPARAM(l)};
            g_fullscreenAutoHide.OnMouseMove(pt.x,pt.y);
        }else if(m==WM_LBUTTONDOWN||m==WM_LBUTTONUP||m==WM_LBUTTONDBLCLK||
                 m==WM_RBUTTONDOWN||m==WM_RBUTTONUP||m==WM_RBUTTONDBLCLK||
                 m==WM_MBUTTONDOWN||m==WM_MBUTTONUP||m==WM_MBUTTONDBLCLK||
                 m==WM_XBUTTONDOWN||m==WM_XBUTTONUP||m==WM_XBUTTONDBLCLK){
            g_fullscreenAutoHide.OnMouseButton();
        }else if(m==WM_MOUSEWHEEL||m==WM_MOUSEHWHEEL){
            g_fullscreenAutoHide.OnMouseWheel();
        }
    }
    if(m==WM_NCHITTEST&&frameChrome.enabled){
        POINT p{GET_X_LPARAM(l),GET_Y_LPARAM(l)};ScreenToClient(h,&p);return playerFrameHit(h,p);
    }
    if(playerChrome&&m==WM_NCLBUTTONDBLCLK&&w==HTCAPTION)return 0;
    if(playerFullscreen.active){
        if(m==WM_GETMINMAXINFO){
            DefWindowProcW(h,m,w,l);auto* p=reinterpret_cast<MINMAXINFO*>(l);
            const RECT r=PlayerFullscreen::monitorRect(h);
            p->ptMaxPosition={0,0};p->ptMaxSize={r.right-r.left,r.bottom-r.top};return 0;
        }
        if(m==WM_DPICHANGED||m==WM_DISPLAYCHANGE){
            const HMONITOR screen=m==WM_DPICHANGED?MonitorFromRect(reinterpret_cast<const RECT*>(l),MONITOR_DEFAULTTONEAREST):nullptr;
            PlayerFullscreen::fit(h,PlayerFullscreen::monitorRect(h,screen));return 0;
        }
    }
    LRESULT result{}; if(frameChrome.message(h,m,w,l,result))return result;
    if(m==WM_DPICHANGED){const auto& r=*reinterpret_cast<const RECT*>(l);SetWindowPos(h,nullptr,r.left,r.top,r.right-r.left,r.bottom-r.top,SWP_NOZORDER|SWP_NOACTIVATE);return 0;}
    if(m==WM_DESTROY){
        if(g_fullscreenAutoHide.CursorShouldHide()&&h==GetForegroundWindow())SetCursor(LoadCursorW(nullptr,IDC_ARROW));
        g_fullscreenAutoHide.Shutdown();
        g_workerWakeHwnd.store(nullptr);unregisterMediaHotkeys(h);PostQuitMessage(0);return 0;
    }
    if(m==WM_GETMINMAXINFO&&!captureWindow){auto* p=reinterpret_cast<MINMAXINFO*>(l);const UINT z=GetDpiForWindow(h);p->ptMinTrackSize={MulDiv(640,z,96),MulDiv(460,z,96)};return 0;}
    if(ImGui::GetCurrentContext()&&ImGui_ImplWin32_WndProcHandler(h,m,w,l))return 1;
    return DefWindowProcW(h,m,w,l);
}
struct FontPlan {
    ImVector<ImWchar> fixed, live, lyricRanges, playerNameRanges;
    ImFontGlyphRangesBuilder base, current, lyricGlyphs, playerNameGlyphs;
    size_t playerNameExtra=0;
    bool dirty=false;
    bool pendingGlyphs=false; // dynamic glyph growth awaiting a throttled atlas rebuild
    int prevInterfaceSize=0,prevLyricSize=0;
    std::string prevInterfaceFamily,prevLyricFamily;
    Clock::time_point lastBake{};
    std::unordered_map<std::string,std::shared_ptr<SystemFontData>> fontSources;
    std::string lyricSong;
    bool prevCompact=false;
    bool changed(const ViewState& v,bool compact) const {
        return prevInterfaceSize!=v.interfaceFontPercent||prevLyricSize!=v.lyricFontPercent||
            prevInterfaceFamily!=v.interfaceFontFamily||prevLyricFamily!=v.lyricFontFamily||prevCompact!=compact;
    }
    FontPlan(){
        base.AddRanges(ImGui::GetIO().Fonts->GetGlyphRangesDefault());
        base.AddText(
#include "music_glyphs.inc"
        );
        for(int c : {0x2026,0x2192,0x266b})base.AddChar(static_cast<ImWchar>(c));
        base.BuildRanges(&fixed);
        // On-demand glyph atlas: start from the static UI characters collected at build time and
        // add glyphs for data that is actually displayed (see observe()); do NOT bake the full
        // common-CJK range into the body font, which made the atlas 2048x2048 (~16 MiB VRAM).
        current=base;
        lyricGlyphs.AddRanges(ImGui::GetIO().Fonts->GetGlyphRangesDefault());
        lyricGlyphs.AddChar(0x2026);
        resetPlayerNames();
    }
    void resetPlayerNames(){
        playerNameGlyphs.Clear();
        playerNameGlyphs.AddRanges(ImGui::GetIO().Fonts->GetGlyphRangesDefault());
        playerNameGlyphs.AddText("未知歌手…");
        playerNameExtra=0;
    }
    void observePlayerNames(const ViewTrack& song){
        // Small atlas at the actual display size, kept across tracks so switching
        // between songs with covered glyphs does not re-upload the whole atlas.
        constexpr size_t maxExtra=448, maxPerLabel=216;
        const auto title=wide(song.title),artist=wide(song.artist);
        const auto gather=[&](auto& added){
            for(const auto* word:{&title,&artist}){
                size_t taken=0;
                for(const auto ch:*word){
                    if(taken++>=maxPerLabel)break;
                    const auto u=static_cast<unsigned>(ch);
                    if(u>=32&&(u<0xd800||u>0xdfff)&&u<0xffff&&!playerNameGlyphs.GetBit(u)&&
                       std::find(added.begin(),added.end(),ImWchar(u))==added.end())
                        added.push_back(static_cast<ImWchar>(u));
                }
            }
        };
        std::vector<ImWchar> added;gather(added);
        if(playerNameExtra+added.size()>maxExtra){resetPlayerNames();added.clear();gather(added);}
        for(auto ch:added)if(!playerNameGlyphs.GetBit(ch)){playerNameGlyphs.AddChar(ch);++playerNameExtra;dirty=true;}
    }
    void append(std::string_view str) {
        // A2: decode UTF-8 directly (no temporary UTF-16 std::wstring per label) and mark
        // glyph growth as pending so the host can batch/throttle atlas rebuilds instead of
        // rebuilding the whole 8-font atlas on every frame of a fast list scroll.
        const auto* p=reinterpret_cast<const unsigned char*>(str.data());
        const size_t n=str.size();
        for(size_t i=0;i<n;){
            unsigned u;size_t len;
            const unsigned char c=p[i];
            if(c<0x80){u=c;len=1;}
            else if((c&0xE0)==0xC0&&i+1<n&&(p[i+1]&0xC0)==0x80){u=((c&0x1F)<<6)|(p[i+1]&0x3F);len=2;}
            else if((c&0xF0)==0xE0&&i+2<n&&(p[i+1]&0xC0)==0x80&&(p[i+2]&0xC0)==0x80){u=((c&0x0F)<<12)|((p[i+1]&0x3F)<<6)|(p[i+2]&0x3F);len=3;}
            else if((c&0xF8)==0xF0&&i+3<n&&(p[i+1]&0xC0)==0x80&&(p[i+2]&0xC0)==0x80&&(p[i+3]&0xC0)==0x80){u=0x10000;len=4;}
            else {++i;continue;}
            i+=len;
            if(u<32||u>=0xffff||current.GetBit(u)||extra>=1800)continue;
            current.AddChar(static_cast<ImWchar>(u));pendingGlyphs=true;++extra;
        }
    }
    void observe(const ViewState& v) {
        const size_t glyphsBefore=extra;
        append(v.user);append(v.error);append(v.status);append(v.libraryNotice);append(v.interludeComment.author);append(v.interludeComment.text);
        for(const auto& family:v.systemFonts)
            if(family.id==v.interfaceFontFamily||family.id==v.lyricFontFamily){append(family.name);append(family.english);}
        for(const auto* group:{&v.ownPlaylists,&v.savedPlaylists,&v.charts,&v.discoverPlaylists,&v.searchAlbums,&v.searchArtists,&v.purchasedAlbums,&v.artistAlbums})for(const auto& row:*group){append(row.title);append(row.creator);}
        append(v.selectedPlaylist.title);append(v.selectedPlaylist.creator);append(v.selectedPlaylist.description);
        for(const auto& row:v.songComments){append(row.author);append(row.text);}
        // Row glyphs are collected on demand from the virtualized lists (ViewState::observeGlyph)
        // so a logged-in 700+ liked-song list no longer bloats the atlas to 16 MiB.
        observePlayerNames(v.current);
        // The transport strip (and tooltips) draw the current title/artist with
        // the body font's live ranges, while playerNameRanges only feeds the
        // expanded player page. Seed the current track into the live set too so
        // a restored saved-queue track or an auto-advanced queue track never
        // renders '?' there on its first frame.
        append(v.current.title);append(v.current.artist);append(v.current.album);
        // Home paints its recommendation grid and liked cards directly (not through rows()),
        // so seed the bounded set it can show before DrawView runs. Otherwise those glyphs
        // miss the first frame that has the new data and render as '?' until a later rebuild.
        for(size_t i=0;i<v.recommendations.size()&&i<9;++i){
            append(v.recommendations[i].title);append(v.recommendations[i].artist);
        }
        for(size_t i=0;i<v.liked.size()&&i<6;++i){
            append(v.liked[i].title);append(v.liked[i].artist);
        }
        if((!v.lyrics.empty()||!v.unsyncedLyrics.empty())&&lyricSong!=v.current.id){
            lyricSong=v.current.id;lyricGlyphs.Clear();
            lyricGlyphs.AddRanges(ImGui::GetIO().Fonts->GetGlyphRangesDefault());
            lyricGlyphs.AddChar(0x2026);lyricExtra=0;dirty=true;
        }
        const auto addLyric=[&](std::string_view text){
            append(text);
            auto ws=wide(text);
            for(const auto ch:ws){
                const auto u=static_cast<unsigned>(ch);
                if(u<32||(u>=0xd800&&u<=0xdfff)||u>=0xffff||lyricGlyphs.GetBit(u)||lyricExtra>=640)continue;
                lyricGlyphs.AddChar(static_cast<ImWchar>(u));dirty=true;++lyricExtra;
            }
        };
        for(const auto& l:v.lyrics)addLyric(l.text);
        addLyric(v.unsyncedLyrics);
        // Glyphs discovered from a data change must rebuild the atlas before this
        // frame's DrawView. Scrolling additions (observeGlyph during DrawView) keep
        // using the throttled glyphGrowth path in the main loop.
        if(extra!=glyphsBefore)dirty=true;
    }
    size_t extra=0,lyricExtra=0;
    void releaseSources(){ fontSources.clear(); }
    void addText(std::string_view s){ append(s); }
    void make(ViewState& v,float z,bool compact) {
        auto& io=ImGui::GetIO();io.Fonts->Clear();
        live.clear();current.BuildRanges(&live);
        lyricRanges.clear();lyricGlyphs.BuildRanges(&lyricRanges);
        playerNameRanges.clear();playerNameGlyphs.BuildRanges(&playerNameRanges);
        if(prevInterfaceFamily!=v.interfaceFontFamily||prevLyricFamily!=v.lyricFontFamily)fontSources.clear();
        auto source=[&](const std::string& id,bool bold){
            const auto key=id+(bold?"\nB":"\nR");
            if(!fontSources.contains(key))fontSources.emplace(key,loadSystemFont(id,bold));
            return fontSources.at(key);
        };
        auto add=[&](float p,bool bold,bool dynamic,const std::string& family,const ImWchar* ranges=nullptr){
            const auto fallback=std::string("C:/Windows/Fonts/")+(bold?"msyhbd.ttc":"msyh.ttc");
            const auto* glyphs=ranges?ranges:dynamic?live.Data:fixed.Data;
            const float px=std::max(9.f,std::round(p*z));
            ImFontConfig baseConfig{};baseConfig.OversampleH=1;baseConfig.OversampleV=1;baseConfig.PixelSnapH=true;
            auto addMemory=[&](const std::shared_ptr<SystemFontData>& data,ImFontConfig cfg)->ImFont*{
                if(!data||data->bytes.empty())return nullptr;
                cfg.FontNo=data->faceIndex;
                cfg.FontDataOwnedByAtlas=false;
                return io.Fonts->AddFontFromMemoryTTF(data->bytes.data(),int(data->bytes.size()),px,&cfg,glyphs);
            };
            const auto yahei=[&](ImFontConfig cfg)->ImFont*{
                if(auto* f=addMemory(source("Microsoft YaHei",bold),cfg))return f;
                return std::filesystem::is_regular_file(fallback)?
                    io.Fonts->AddFontFromFileTTF(fallback.c_str(),px,&cfg,glyphs):nullptr;
            };
            if(!family.empty())if(auto* f=addMemory(source(family,bold),baseConfig)){
                if(family!="Microsoft YaHei"&&family!="Microsoft YaHei UI"){
                    ImFontConfig merge=baseConfig;merge.MergeMode=true;merge.DstFont=f;
                    yahei(merge);
                }
                return f;
            }
            if(auto* f=yahei(baseConfig))return f;
            baseConfig.SizePixels=px;return io.Fonts->AddFontDefault(&baseConfig);
        };
        const float ui=v.interfaceFontPercent*.01f;
        const auto& family=v.interfaceFontFamily;
        v.body=add(17*ui,false,true,family);v.medium=add(19*ui,true,false,family);
        v.title=add(28*ui,true,false,family);v.hero=add(36*ui,true,false,family);
        v.playerTrackFont=add((compact?21.f:28.f)*ui,true,false,family,playerNameRanges.Data);
        v.playerArtistFont=add((compact?16.f:19.f)*ui,false,false,family,playerNameRanges.Data);
        const float lyricScale=v.lyricFontPercent*.01f;
        // Rasterize only this layout, at the physical size the player uses.
        v.activeLyric=add((compact?30.f:42.f)*lyricScale,true,false,v.lyricFontFamily,lyricRanges.Data);
        v.passiveLyric=add(19*lyricScale,true,false,v.lyricFontFamily,lyricRanges.Data);
        prevCompact=compact;prevInterfaceSize=v.interfaceFontPercent;prevLyricSize=v.lyricFontPercent;
        prevInterfaceFamily=v.interfaceFontFamily;prevLyricFamily=v.lyricFontFamily;
        v.scale=z;io.FontDefault=v.body;dirty=false;pendingGlyphs=false;lastBake=Clock::now();
    }
};
int glassLabTest(){
    GlassLab lab;
    if(!lab.verifyControls())return 61;
    wchar_t path[MAX_PATH]{},tmp[MAX_PATH]{};
    if(!GetTempPathW(MAX_PATH,path)||!GetTempFileNameW(path,L"cgt",0,tmp))return 62;
    bool ok=lab.save(tmp);
    GlassLab restored;
    ok=ok&&restored.load(tmp)&&restored.profiles.themes==lab.profiles.themes;
    DeleteFileW(tmp);
    const auto before=restored.profiles.themes;
    std::istringstream malformed("NeteaseMusicGlass 1\ndark cover -1000 4 55 65 50 100 0\n");
    if(restored.profiles.read(malformed)||restored.profiles.themes!=before)return 63;
    return ok?0:64;
}
int selfTest(){
    auto l=parseLrc("[00:20.50][00:08.2]双行\n[offset:-200]\n[bad]oops\n[01:02.03]尾行");
    if(l.size()!=3||std::abs(l[0].seconds-8.)>.001||l[0].text!="双行"||std::abs(l[2].seconds-61.83)>.001)return 21;
    if(decode({1,2,3}).w)return 22;
    if(!ProviderFixtureTests()||!cover_variant::offlineTest())return 23;
    App check("",true);check.sync();
    check.act({"settings-cache",{},4});check.act({"settings-lyric-font",{},2});check.act({"settings-lyric-size",{},4});
    if(check.v.cacheLimit!=4||!check.v.cacheAvailable||check.v.lyricFont!=2||check.v.lyricSize!=4)return 103;
    check.act({"settings-cache-clear"});check.act({"desktop-lyrics"});
    if(check.v.cacheBytes||!check.v.desktopLyrics)return 104;
    check.act({"desktop-lyrics"});
    check.act({"search-artists","海边"});check.act({"search-albums","海边"});check.act({"open-album","demoAlbum"});check.sync();
    if(check.v.searchAlbums.size()!=1||check.v.searchArtists.size()!=1||!check.v.selectedPlaylist.album||check.v.playlistTracks.size()!=6)return 105;
    check.act({"personal-fm"});check.sync();if(!check.v.selectedPlaylist.personalFm||check.v.playlistTracks.empty())return 106;
    // Exercise real queue actions at track end without network or audio.
    auto radioFixture=check.recommendations.front();
    check.playlistTracks.clear();
    for(int i=0;i<15;++i){radioFixture.id="radio-fixture-"+std::to_string(i);check.playlistTracks.push_back(radioFixture);}
    check.act({"play","playlist",0});
    if(!check.radioQueue||check.queue.size()!=5||check.radioStock.size()!=10)return 118;
    check.v.repeat=0;check.v.shuffle=true;
    for(int i=1;i<=10;++i){
        check.step(1,true);
        const size_t expected=size_t(((i+2)/5+1)*5);
        if(check.v.queueIndex!=i||check.queue.size()!=expected||check.queue[i].id!="radio-fixture-"+std::to_string(i))return 119;
    }
    check.act({"play","recommendations",0});
    if(check.radioQueue||!check.radioStock.empty())return 120;
    check.v.shuffle=false;
    check.act({"purchased"});check.sync();if(!check.v.selectedPlaylist.purchased||check.v.purchasedAlbums.empty())return 107;
    check.act({"playlist-create","离线歌单"});check.sync();
    const auto created=check.v.ownPlaylists.back().id;
    check.act({"playlist-add-track","recommendations",0,0.,created,check.v.recommendations[0].id});
    check.act({"open-playlist",created});check.sync();
    if(check.v.selectedPlaylist.id!=created||check.v.playlistTracks.size()!=1)return 108;
    check.act({"playlist-rename","离线改名",-1,0.,created});
    check.act({"playlist-remove-track","playlist",0,0.,created,check.v.playlistTracks[0].id});check.sync();
    if(!check.v.playlistTracks.empty()||check.v.ownPlaylists.back().title!="离线改名")return 109;
    check.act({"playlist-delete","",-1,0.,created});check.sync();
    if(check.v.ownPlaylists.size()!=2)return 110;
    const auto demoTitle=check.v.recommendations.front().title;
    check.act({"search","  "+demoTitle+"  "});check.sync();
    if(check.v.searchState!=SearchState::Ready||check.v.results.size()!=1||check.v.results[0].title!=demoTitle)return 76;
    check.act({"search","fixture-no-matching-result"});check.sync();
    if(check.v.searchState!=SearchState::Ready||!check.v.results.empty())return 77;
    if(check.v.recommendations.size()!=6||check.v.liked.size()!=3||!check.v.signedIn)return 24;
    check.act({"play","liked",1});check.sync();
    if(check.v.current.id!="demo3"||check.v.queue.size()!=3||!check.v.current.liked)return 25;
    check.act({"enqueue","recommendations",0});check.act({"seek","",-1,55.0});check.sync();
    if(check.v.queue.back().id!="demo0"||check.v.position!=55.0)return 26;
    check.act({"next"});check.sync();
    if(check.v.current.id!="demo4"||check.v.position!=0)return 27;
    check.act({"remove","",1});check.sync();
    if(check.v.current.id!="demo4"||check.v.queueIndex!=1||check.v.queue.size()!=3)return 28;
    check.act({"like","demo4"});check.sync();
    if(check.v.current.liked)return 29;
    check.act({"glass-transparency","",-1,137});check.act({"glass-refraction","",-1,0});check.act({"glass-gloss","",-1,72});
    if(check.v.glassTransparency!=100||check.v.glassRefraction!=0||check.v.glassGloss!=72)return 38;
    check.act({"glass-reset"});if(check.v.glassTransparency!=100||check.v.glassRefraction!=50||check.v.glassGloss!=55)return 39;
    check.act({"material","",-1,3});if(check.v.material!=0)return 39;
    {
        // Verify queue low-track detection, deduplicated radio refill, and clear-queue suppression.
        check.queue={check.recommendations[0],check.recommendations[1],check.recommendations[2]};
        check.v.queueIndex=0;
        if(check.queueLowOnTracks())return 123;
        check.v.queueIndex=1;
        if(!check.queueLowOnTracks())return 124;
        check.radioStock={
            check.recommendations[1], // duplicate of existing queue track, must be skipped
            {"fm1","电台一","歌手","专辑","",200},
            {"fm2","电台二","歌手","专辑","",200},
            {"fm3","电台三","歌手","专辑","",200},
            {"fm4","电台四","歌手","专辑","",200},
            {"fm5","电台五","歌手","专辑","",200},
            {"fm6","电台六","歌手","专辑","",200}
        };
        if(check.appendRadioBatch()!=5||check.queue.size()!=8||check.queue[3].id!="fm1"||check.radioStock.size()!=1)return 125;
        if(check.queueLowOnTracks())return 126;
        check.v.queueIndex=6; // 2 tracks remaining (indices 6, 7)
        if(!check.queueLowOnTracks())return 127;
        if(check.appendRadioBatch()!=1||check.queue.size()!=9||check.queue.back().id!="fm6"||!check.radioStock.empty())return 128;
        check.act({"clear-queue"});
        if(!check.radioAutoSuppressed||check.queue.size()!=1)return 129;
        check.act({"play","liked",1});check.sync();
        if(check.radioAutoSuppressed)return 130;
    }
    if(check.v.sidebarCollapsed||check.v.desktopLyrics||!check.v.desktopLyricLocked)return 44;
    check.act({"sidebar"});check.act({"desktop-lyrics"});check.act({"desktop-lyrics-lock"});
    if(!check.v.sidebarCollapsed||!check.v.desktopLyrics||check.v.desktopLyricLocked)return 45;
    check.v.lyrics=parseLrc("[00:05]第一句\n[00:09]第二句");
    check.v.position=4;if(!check.desktopFrame().current.empty()||check.desktopFrame().next!="第一句")return 51;
    check.v.position=7;if(check.desktopFrame().current!="第一句"||check.desktopFrame().next!="第二句")return 52;
    check.v.position=9;if(check.desktopFrame().current!="第二句"||!check.desktopFrame().next.empty())return 53;
    check.v.current.id="fixture";check.v.lyrics.clear();check.v.lyricsState=3;check.v.playing=true;if(check.desktopFrame().current!="歌词加载失败")return 68;
    if(check.desktopFrame().playing||!check.v.playing)return 69;
    check.v.fullscreen=true;if(check.desktopFrame().enabled||!check.v.desktopLyrics)return 70;
    check.v.fullscreen=false;if(!check.desktopFrame().enabled||check.desktopFrame().current!="歌词加载失败")return 79;
    check.v.desktopLyrics=false;if(!check.desktopFrame().current.empty())return 80;
    Bitmap swatch{10,10,std::vector<uint8_t>(400,255)};for(int i=0;i<100;++i){swatch.rgba[4*i]=(i<70?225:32);swatch.rgba[4*i+1]=(i<70?54:181);swatch.rgba[4*i+2]=(i<70?43:219);}
    const auto p=albumPalette(swatch);if(!p.primary||!p.secondary||p.primary==p.secondary)return 54;
    const auto crop=fillCrop(swatch,4,8);if(crop.w!=4||crop.h!=8||crop.rgba.size()!=128)return 55;
    check.wallpaperImage=swatch;check.wallpaperThumbImage=fillCrop(swatch,176,99);const auto thumbRevBefore=++check.wallpaperThumbRevision;
    check.v.wallpaper=4;check.v.wallpaperCustomAvailable=true;check.chooseWallpaper(1);
    if(check.v.wallpaper!=1||check.wallpaperImage.w!=0||check.wallpaperThumbImage.w!=176||check.wallpaperThumbRevision!=thumbRevBefore)return 56;
    check.act({"open-playlist","101"});check.sync();
    if(check.v.playlistState!=LoadState::Ready||check.v.selectedPlaylist.id!="101"||check.v.playlistTracks.size()!=4)return 81;
    check.act({"play","playlist",1});check.sync();
    if(check.v.current.id!=check.v.playlistTracks[1].id)return 82;
    const auto playingBefore=check.v.current.id;
    check.act({"play-next","playlist",3});check.sync();
    if(check.v.current.id!=playingBefore||check.v.queue[2].id!=check.v.playlistTracks[3].id||!check.nextQueued)return 89;
    check.act({"comments-open","",-1,1.});
    if(check.v.commentsState!=LoadState::Ready||!check.v.commentsHot||check.v.songComments.size()!=2)return 83;
    check.act({"comments-latest"});check.act({"comments-more"});
    if(check.v.commentsHot||check.v.songComments.size()!=3||check.v.commentsHasMore)return 84;
    check.act({"next"});check.update();
    if(check.commentMid!=check.v.current.id||check.v.songComments.size()!=2)return 85;
    check.act({"comments-close"});
    if(check.v.commentsState!=LoadState::Idle||!check.v.songComments.empty())return 86;
    const bool likedBefore=check.v.current.liked;const auto likedMid=check.v.current.id;
    check.act({"like",likedMid});check.sync();if(check.v.current.liked==likedBefore)return 92;
    check.act({"like",likedMid});check.sync();if(check.v.current.liked!=likedBefore)return 93;
    check.v.signedIn=false;check.act({"discover-open"});
    if(check.v.chartsState!=LoadState::Ready||check.v.charts.size()!=2||check.v.discoverPlaylists.size()!=2)return 94;
    check.act({"open-chart","31"});check.sync();
    if(!check.v.selectedPlaylist.chart||check.v.playlistState!=LoadState::Ready||check.v.playlistTracks.size()!=4)return 95;
    check.act({"open-discovery-playlist","302"});check.sync();
    if(!check.v.selectedPlaylist.discovery||check.v.selectedPlaylist.chart||check.v.playlistTracks.size()!=5)return 96;
    if(!TaskbarMedia::offlineTest())return 90;
    if(!DesktopLyricsOfflineTest())return 46;
    if(!TrayPanelOfflineTest())return 47;
    return 0;
}
}
// A1: only real input/window-state messages should wake the idle render loop; periodic
// compositor notifications such as WM_DWMNCRENDERINGCHANGED must not force 60fps redraws.
bool activityMessage(UINT m){
    switch(m){
    case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MBUTTONDBLCLK:
    case WM_XBUTTONDOWN: case WM_XBUTTONUP: case WM_XBUTTONDBLCLK:
    case WM_NCLBUTTONDOWN: case WM_NCLBUTTONUP: case WM_NCRBUTTONDOWN: case WM_NCRBUTTONUP:
    case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL:
    case WM_KEYDOWN: case WM_KEYUP: case WM_CHAR: case WM_SYSKEYDOWN: case WM_SYSKEYUP: case WM_SYSCHAR:
    case WM_INPUT: case WM_SIZE: case WM_DPICHANGED: case WM_ACTIVATE: case WM_SETFOCUS: case WM_KILLFOCUS:
    case WM_HSCROLL: case WM_VSCROLL: case WM_DROPFILES: case WM_APPCOMMAND:
    case WM_CAPTURECHANGED: case WM_CLOSE: case WM_SYSCOMMAND:
        return true;
    default:
        return false;
    }
}
// Round 4: true when another top-level window covers our whole monitor (an
// exclusive/borderless fullscreen game). Partial overlap, alt-tab overlays,
// the shell and multi-monitor cases deliberately return false.
bool foregroundFullscreenCovers(HWND hwnd){
    if(!hwnd||!IsWindowVisible(hwnd)||IsIconic(hwnd))return false;
    HWND fg=GetForegroundWindow();
    if(!fg||fg==hwnd||IsChild(hwnd,fg))return false;
    if(GetWindow(fg,GW_OWNER)==hwnd)return false;
    if(IsIconic(fg)||!IsWindowVisible(fg))return false;
    wchar_t cls[64]{};
    if(!GetClassNameW(fg,cls,64))return false;
    if(!_wcsicmp(cls,L"Progman")||!_wcsicmp(cls,L"WorkerW")||!_wcsicmp(cls,L"Shell_TrayWnd")||
       !_wcsicmp(cls,L"Shell_SecondaryTrayWnd")||!_wcsicmp(cls,L"Windows.UI.Core.CoreWindow"))return false;
    RECT fr{};if(!GetWindowRect(fg,&fr))return false;
    const HMONITOR fm=MonitorFromWindow(fg,MONITOR_DEFAULTTONEAREST);
    const HMONITOR hm=MonitorFromWindow(hwnd,MONITOR_DEFAULTTONEAREST);
    if(fm!=hm)return false;
    MONITORINFO mi{sizeof(mi)};if(!GetMonitorInfoW(fm,&mi))return false;
    const RECT& m=mi.rcMonitor;
    return fr.left<=m.left+1&&fr.top<=m.top+1&&fr.right>=m.right-1&&fr.bottom>=m.bottom-1;
}
// Background idle hygiene: hand free CRT/process-heap pages back to Windows and
// trim the working set while nothing is drawn. Required pages fault back in on
// foreground restore (the normal Windows idle-trim behaviour).
void trimBackgroundMemory(){
    _heapmin();
    HeapCompact(GetProcessHeap(),0);
    SetProcessWorkingSetSize(GetCurrentProcess(),SIZE_T(-1),SIZE_T(-1));
}
int WINAPI wWinMain(HINSTANCE instance,HINSTANCE,PWSTR,int show) {
    CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED);struct Uninit{~Uninit(){taskbarMedia.shutdown();CoUninitialize();}}uninit;
    int argc=0; auto argv=CommandLineToArgvW(GetCommandLineW(),&argc);
    ImVec2 capturePointer{-1.f,-1.f};bool hasCapturePointer=false,labPickTest=false;
    std::wstring captureProfile,labShot,defaultProfileFixture; int labPickRole=static_cast<int>(GlassRole::Home); bool lyricFixture=false,lyricAdvance=false,fullscreenTest=false,searchUiTest=false,queueFlightFixture=false,scrollThumbFixture=false,coverStressFixture=false,coverResizeTest=false,gpuReport=false;int footerLyricFixture=0,libraryUiTest=0,lyricZoomFixture=-1;
    std::wstring page,capture,logFixture,desktopFixture,trayPanelFixture,wallpaperFixture,shotAfterRestore;std::string base; int appearanceMaterial=-1,appearanceAccent=-1,transparency=-1,refraction=-1,gloss=-1;int requestedWallpaper=-1,requestedBackdrop=-1,requestedDemoTrack=-1;bool albumFixture=false;bool sample=false,test=false,interaction=false,tuneTest=false,sidebarTest=false,wallTest=false,freeze=false,light=false,openLogin=false,collapseFixture=false,perfLog=false,startHidden=false;double autoHideAfter=-1,autoRestoreAfter=-1,autoQuitAfter=-1;int w=1220,h=760,forced=0,captureTick=30;
    for(int i=1;argv&&i<argc;i++){
        std::wstring flag=argv[i];
        if(flag==L"--glass-lab-test"){LocalFree(argv);return glassLabTest();}
        else if(flag==L"--cover-cache-test"){LocalFree(argv);return CoverCacheOfflineTest()?0:101;}

        else if(flag==L"--glass-pick-test"){labPickTest=true;sample=true;}
        else if(flag==L"--glass-pick-search"){labPickTest=true;sample=true;labPickRole=static_cast<int>(GlassRole::Search);}
        else if(flag==L"--glass-pick-all"){labPickTest=true;sample=true;labPickRole=static_cast<int>(GlassRole::ViewAll);}
        else if(flag==L"--glass-pick-lyric"){labPickTest=true;sample=true;page=L"player";labPickRole=static_cast<int>(GlassRole::ActiveLyric);}
        else if(flag==L"--footer-lyric-fixture")footerLyricFixture=1;
        else if(flag==L"--queue-flight-fixture"){queueFlightFixture=true;page=L"playlist";}
        else if(flag==L"--cover-stress-fixture")coverStressFixture=true;
        else if(flag==L"--cover-resize-interaction-test"){coverResizeTest=true;coverStressFixture=true;interaction=true;page=L"liked";freeze=true;}
        else if(flag==L"--footer-lyric-blank-control")footerLyricFixture=2;
        else if(flag==L"--long-lyric-fixture")lyricFixture=true;
        else if(flag==L"--lyric-zoom-fixture"&&i+1<argc)lyricZoomFixture=std::clamp(_wtoi(argv[++i]),0,4);
        else if(flag==L"--advance-lyric-fixture"){lyricFixture=true;lyricAdvance=true;}
        else if(flag==L"--glass-profile"&&i+1<argc)captureProfile=argv[++i];
        else if(flag==L"--glass-lab-capture"&&i+1<argc)labShot=argv[++i];
        else if(flag==L"--glass-defaults-fixture"&&i+1<argc)defaultProfileFixture=argv[++i];
        else if(flag==L"--demo")sample=true;
        else if(flag==L"--self-test")test=true;
        else if(flag==L"--log-fixture"&&i+1<argc)logFixture=argv[++i];
        else if(flag==L"--interaction-test")interaction=true;
        else if(flag==L"--tuning-interaction-test"){interaction=true;tuneTest=true;}
        else if(flag==L"--sidebar-interaction-test"){interaction=true;sidebarTest=true;}
        else if(flag==L"--wallpaper-interaction-test"){interaction=true;wallTest=true;}
        else if(flag==L"--freeze-demo")freeze=true;
        else if(flag==L"--gpu-mem-report")gpuReport=true;
        else if(flag==L"--fullscreen-interaction-test"){fullscreenTest=true;interaction=true;page=L"player";}
        else if(flag==L"--search-interaction-test"){searchUiTest=true;interaction=true;}
        else if(flag==L"--playlist-interaction-test"){libraryUiTest=1;interaction=true;}
        else if(flag==L"--comments-interaction-test"){libraryUiTest=2;interaction=true;page=L"player";}
        else if(flag==L"--discovery-interaction-test"){libraryUiTest=3;interaction=true;page=L"discovery";}
        else if(flag==L"--song-menu-interaction-test"){libraryUiTest=4;interaction=true;page=L"playlist";}
        else if(flag==L"--glass-debug-ui-test"){libraryUiTest=5;interaction=true;page=L"appearance";}
        else if(flag==L"--scrollbar-interaction-test"){libraryUiTest=6;interaction=true;page=L"search";}
        else if(flag==L"--smooth-list-interaction-test"){libraryUiTest=14;interaction=true;page=L"search";}
        else if(flag==L"--account-interaction-test"){libraryUiTest=7;interaction=true;}
        else if(flag==L"--settings-interaction-test"){libraryUiTest=8;interaction=true;}
        else if(flag==L"--catalog-interaction-test"){libraryUiTest=9;interaction=true;page=L"search-albums";}
        else if(flag==L"--playlist-edit-interaction-test"){libraryUiTest=10;interaction=true;}
        else if(flag==L"--current-menu-interaction-test"){libraryUiTest=11;interaction=true;}
        else if(flag==L"--font-settings-interaction-test"){libraryUiTest=12;interaction=true;page=L"settings-fonts";}
        else if(flag==L"--backdrop-settings-interaction-test"){libraryUiTest=13;interaction=true;page=L"settings";}
        else if(flag==L"--scroll-thumb-fixture"){scrollThumbFixture=true;page=L"search";}
        else if(flag==L"--capture-tick"&&i+1<argc)captureTick=std::clamp(_wtoi(argv[++i]),8,120);
        else if(flag==L"--auto-hide-after"&&i+1<argc)autoHideAfter=_wtof(argv[++i]);
        else if(flag==L"--auto-restore-after"&&i+1<argc)autoRestoreAfter=_wtof(argv[++i]);
        else if(flag==L"--auto-quit-after"&&i+1<argc)autoQuitAfter=_wtof(argv[++i]);
        else if(flag==L"--shot-after-restore"&&i+1<argc)shotAfterRestore=argv[++i];
        else if(flag==L"--perf-log")perfLog=true;
        else if(flag==L"--start-hidden")startHidden=true;
        else if(flag==L"--light")light=true;
        else if(flag==L"--open-login")openLogin=true;
        else if(flag==L"--sidebar-collapsed")collapseFixture=true;
        else if(flag==L"--wallpaper"&&i+1<argc)requestedWallpaper=std::clamp(_wtoi(argv[++i]),0,3);
        else if(flag==L"--wallpaper-fixture"&&i+1<argc)wallpaperFixture=argv[++i];
        else if(flag==L"--album-colors")albumFixture=true;
        else if(flag==L"--backdrop-mode"&&i+1<argc)requestedBackdrop=std::clamp(_wtoi(argv[++i]),0,3);
        else if(flag==L"--demo-track"&&i+1<argc)requestedDemoTrack=std::clamp(_wtoi(argv[++i]),0,5);
        else if(flag==L"--desktop-lyrics-fixture"&&i+1<argc)desktopFixture=argv[++i];
        else if(flag==L"--tray-panel-fixture"&&i+1<argc)trayPanelFixture=argv[++i];
        else if(flag==L"--page"&&i+1<argc)page=argv[++i];
        else if(flag==L"--capture"&&i+1<argc)capture=argv[++i];
        else if(flag==L"--api"&&i+1<argc)base=utf8(argv[++i]);
        else if(flag==L"--width"&&i+1<argc)w=std::clamp(_wtoi(argv[++i]),640,4096);
        else if(flag==L"--height"&&i+1<argc)h=std::clamp(_wtoi(argv[++i]),460,2500);
        else if(flag==L"--scale"&&i+1<argc)forced=std::clamp(_wtoi(argv[++i]),100,200);
        else if(flag==L"--material"&&i+1<argc)appearanceMaterial=std::clamp(_wtoi(argv[++i]),0,3);
        else if(flag==L"--accent"&&i+1<argc)appearanceAccent=int(wcstoul(argv[++i],nullptr,16)&0xffffff);
        else if(flag==L"--glass-transparency"&&i+1<argc)transparency=std::clamp(_wtoi(argv[++i]),0,100);
        else if(flag==L"--glass-refraction"&&i+1<argc)refraction=std::clamp(_wtoi(argv[++i]),0,100);
        else if(flag==L"--glass-pointer"&&i+2<argc){capturePointer.x=float(_wtoi(argv[++i]));capturePointer.y=float(_wtoi(argv[++i]));hasCapturePointer=true;}
        else if(flag==L"--glass-gloss"&&i+1<argc)gloss=std::clamp(_wtoi(argv[++i]),0,100);
    }
    if(argv)LocalFree(argv);
    if(!defaultProfileFixture.empty()){
        std::error_code ec;if(std::filesystem::exists(defaultProfileFixture,ec)||ec)return 91;
        std::ofstream out(std::filesystem::path(defaultProfileFixture),std::ios::binary);
        if(!out||!GlassProfiles{}.write(out))return 91;
        out.close();return out?0:91;
    }
    if(!labShot.empty()){
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        GlassLab lab;return lab.capture(labShot)?0:65;
    }
    if(!desktopFixture.empty())return DesktopLyricsOfflineTest(desktopFixture.c_str())?0:46;
    if(!trayPanelFixture.empty())return TrayPanelOfflineTest(trayPanelFixture.c_str())?0:47;
    if(test){if(!logFixture.empty()){if(!diag::open(logFixture))return 35;diag::log("fixture_start");}const int result=selfTest();if(!logFixture.empty())diag::log("fixture_end",result);return result;}
    if(interaction||labPickTest){w=1280;h=800;forced=100;} captureWindow=interaction||labPickTest||!capture.empty();sample=sample||captureWindow;if(!sample||gpuReport||perfLog){diag::start();diag::log("app_start");}
    const ULONGLONG startTick=GetTickCount64(); auto bootMs=[&](){return (std::int64_t)(GetTickCount64()-startTick);};
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    WNDCLASSEXW c{};c.cbSize=sizeof(c);c.lpfnWndProc=wnd;c.hInstance=instance;c.hCursor=LoadCursorW(nullptr,IDC_ARROW);c.lpszClassName=L"NeteaseMusicMain";
    c.hIcon=appIcon(48); c.hIconSm=appIcon(32); struct IconCleanup{HICON a,b;~IconCleanup(){if(a)DestroyIcon(a);if(b)DestroyIcon(b);}} icons{c.hIcon,c.hIconSm};
    if(!RegisterClassExW(&c))return 1;
    UINT dpi=forced?UINT(forced)*96/100:GetDpiForSystem();
    constexpr DWORD style=WS_OVERLAPPEDWINDOW;frameChrome.capture=captureWindow;frameChrome.scale=forced?forced/100.f:1.f;
    RECT screen{}; SystemParametersInfoW(SPI_GETWORKAREA,0,&screen,0);
    if(!captureWindow&&screen.right>screen.left) {
        w=std::min(w,MulDiv(screen.right-screen.left-40,96,dpi));h=std::min(h,MulDiv(screen.bottom-screen.top-88,96,dpi));
    }
    RECT ol{0,0,MulDiv(w,dpi,96),MulDiv(h,dpi,96)};
    HWND hwnd=CreateWindowExW(0,c.lpszClassName,L"戏音",style,CW_USEDEFAULT,CW_USEDEFAULT,ol.right-ol.left,ol.bottom-ol.top,nullptr,nullptr,instance,nullptr);
    if(!hwnd)return 2; diag::log("boot_window",bootMs(),0,0);
    g_workerWakeHwnd.store(hwnd);
    if(!captureWindow&&!startHidden)ShowWindow(hwnd,show); // A5: show the window immediately; first frame paints once GPU/fonts are ready
    if(captureWindow){RECT frame{},client{};GetWindowRect(hwnd,&frame);GetClientRect(hwnd,&client);SetWindowPos(hwnd,nullptr,0,0,MulDiv(w,forced?forced:100,100)+(frame.right-frame.left-client.right),MulDiv(h,forced?forced:100,100)+(frame.bottom-frame.top-client.bottom),SWP_NOMOVE|SWP_NOZORDER|SWP_NOACTIVATE);}
    RECT fullscreenTestOriginal{};if(fullscreenTest)GetWindowRect(hwnd,&fullscreenTestOriginal);
    if(!sample)taskbarMedia.bind(hwnd);
    Gpu gpu;
    IMGUI_CHECKVERSION();ImGui::CreateContext(); auto& io=ImGui::GetIO();io.IniFilename=nullptr;io.ConfigFlags|=ImGuiConfigFlags_NavEnableKeyboard;
    if(!ImGui_ImplWin32_Init(hwnd))return 4;
    int rc=0;
    try{
        App app(base,sample);app.mainWindow=hwnd;diag::log("boot_app",bootMs(),0,0);
        if(!sample){
            app.systemMediaModeChanged=[&](bool on){
                unregisterMediaHotkeys(hwnd);
                app.shutdownSystemMedia();
                if(on&&app.initSystemMedia()){
                    taskbarMedia.appCommandEnabled(false);
                }else{
                    taskbarMedia.appCommandEnabled(true);
                    registerMediaHotkeys(hwnd);
                }
            };
            unregisterMediaHotkeys(hwnd);
            if(app.v.systemMediaControl&&app.initSystemMedia()){
                taskbarMedia.appCommandEnabled(false);
            }else{
                taskbarMedia.appCommandEnabled(true);
                registerMediaHotkeys(hwnd);
            }
        }
        bool fullscreenUiOverlay=false;
        std::unique_ptr<TrayPanel> trayPanel;
        if(!sample){
            trayPanel=std::make_unique<TrayPanel>(hwnd);
            trayWindow.setContextMenuHandler(
                [&](POINT pt){if(trayPanel)trayPanel->open(pt,app.trayPanelState(trayWindow.hidden()||IsIconic(hwnd)!=FALSE));},
                [&]{if(trayPanel)trayPanel->close();});
            trayWindow.bind(hwnd,c.hIconSm,app.v.closeToTray);
        }
        GlassLab lab;
        if(!sample){const auto pref=prefPath();if(!pref.empty())lab.setup(pref.parent_path()/L"glass-v1.cglass");}
        if(!captureProfile.empty()&&!lab.load(captureProfile))return 66;
        int pendingGlass=-1;
        const auto pickGlass=[&](GlassRole role){pendingGlass=static_cast<int>(role);};
        struct ScrollProbe{float x=0,y=0,value=0,max=0;POINT press{};bool client=false;};ScrollProbe thumb;
        if(libraryUiTest==6||libraryUiTest==14||scrollThumbFixture)app.v.observeContentScroll=[&](float x,float y,float value,float max){thumb.x=x;thumb.y=y;thumb.value=value;thumb.max=max;};
        app.v.glassMaterial=[&](GlassRole role){return lab.profiles.material(role,app.v.dark,app.v.material);};
        app.v.glassOverride=[&](GlassRole role){return lab.profiles.forRole(role,app.v.dark)[MaterialMode];};
        app.v.playerVisible=[&app](bool on){app.setPlayerVisible(on);};
        app.v.overlayActive=[&](bool on){fullscreenUiOverlay=on;};
        if(libraryUiTest==13)app.v.wallpaper=1;
        if(sample&&requestedWallpaper>=0)app.v.wallpaper=requestedWallpaper;
        if(sample&&requestedBackdrop>=0)app.v.backdropMode=requestedBackdrop;
        if(sample&&albumFixture)app.v.followAlbumColors=true;
        if(sample&&!wallpaperFixture.empty()){app.wallpaperImage=decode(wallpaper::readFile(wallpaperFixture),1600,32u<<20,9200);if(app.wallpaperImage.w){app.wallpaperThumbImage=fillCrop(app.wallpaperImage,176,99);++app.wallpaperThumbRevision;app.v.wallpaper=4;app.v.wallpaperCustomAvailable=true;++app.wallpaperRevision;}}
        app.v.wallpaperPreview=[&](int id){return gpu.wallpaperThumb(id,app.wallpaperThumbImage,app.wallpaperThumbRevision);};app.v.preview=openLogin&&!sample?"login":utf8(page);
        if(sample&&collapseFixture)app.v.sidebarCollapsed=true;
        std::unique_ptr<DesktopLyrics> desktop;if(!sample)desktop=std::make_unique<DesktopLyrics>(hwnd);
        if(sample&&light)app.v.dark=false; // Legacy offline visual fixtures only.
        if(sample&&requestedDemoTrack>=0)app.act({"play","recommendations",requestedDemoTrack});
        if(sample&&freeze)app.v.playing=false;
        if(sample&&lyricFixture)app.v.lyrics=parseLrc("[01:08]风从窗边经过\n[01:16]慢一点，别急着离开\n"
            "[01:23]天与海交叠在最后的微光里，站台的灯还亮着，我们把那首没唱完的歌留给夜晚\n"
            "[01:23]The lights are still on at the station. Let the night keep the song we never finished.\n"
            "[01:31]把没有说完的话留给晚风\n[01:40]城市在远处安静地亮起来");
        if(sample&&footerLyricFixture){
            app.v.position=83.;app.v.lyrics={{80.,"开场第一句"},{81.,"开场第二句"},{82.,"上一行歌词"},{83.,"这就是当前正在播放的一行歌词"}};
            for(int i=1;i<=12;++i)
                app.v.lyrics.push_back({83.+i,footerLyricFixture==2&&i>=6?"":"Upcoming lyric line "+std::to_string(i)+" beneath the glass"});
        }
        if(appearanceMaterial>=0)app.v.material=appearanceMaterial; if(appearanceAccent>=0)app.v.accentRgb=unsigned(appearanceAccent);
        if(transparency>=0)app.v.glassTransparency=transparency;if(refraction>=0)app.v.glassRefraction=refraction;if(gloss>=0)app.v.glassGloss=gloss;
        app.v.customChrome=true;
        app.v.excludeCaption=[](float x,float y,float w,float h){frameChrome.interactive.push_back({x,y,w,h});};
        app.v.blockCaptionDrag=[](bool b){frameChrome.modal=b;};
        app.v.updatePlayerChrome=[&](bool expanded){
            if(expanded&&!playerChrome&&frameChrome.pressed>=0){
                frameChrome.pressed=-1;
                if(GetCapture()==hwnd)ReleaseCapture();
            }
            playerChrome=expanded;
        };
        if(page==L"login"&&sample){app.v.signedIn=false;app.v.user.clear();}
        if(page==L"account"&&sample)app.v.avatar="demo:1";
        if(page==L"playlist"&&sample)app.act({"open-playlist","101"});
        if(sample&&(page==L"settings"||page==L"settings-font"||page==L"settings-cache"||
                   page==L"settings-fonts"||page==L"settings-fonts-picker")){
            app.v.systemFonts=libraryUiTest==12?std::vector<SystemFontFamily>{
                {"Microsoft YaHei","微软雅黑","Microsoft YaHei",{"微软雅黑"}},
                {"Segoe UI","Segoe UI","Segoe UI",{}},{"SimSun","宋体","SimSun",{"宋体"}}
            }:enumerateSystemFonts();
            app.fontCatalogLoaded=true;app.act({"settings-open"});
        }
        if(page==L"search-artists"&&sample)app.act({"search-artists","海边"});
        if(page==L"search-albums"&&sample)app.act({"search-albums","海边"});
        if(page==L"album-detail"&&sample){app.act({"search-albums","海边"});app.act({"open-album","demoAlbum"});}
        if((page==L"artist-detail"||page==L"artist-albums")&&sample){app.act({"search-artists","海边"});app.act({"open-artist","demoArtist"});}
        if(page==L"personal-fm"&&sample)app.act({"personal-fm"});
        if((page==L"purchased"||page==L"purchased-albums")&&sample)app.act({"purchased"});
        if((page==L"discovery"||page==L"curated")&&sample)app.act({"discover-open"});
        if(page==L"comments"&&sample)app.act({"comments-open","",-1,1.});
        if(sample&&coverStressFixture){
            app.queue.clear();app.likes.clear();
            for(int i=0;i<110;++i){
                auto tr=app.recommendations[size_t(i)%app.recommendations.size()];
                tr.id="fixture-"+std::to_string(i);
                tr.cover="demo:"+std::to_string(i%6)+"/track-"+std::to_string(i);
                app.likes.push_back(tr);
                tr.id+="-queue";tr.cover+="-queue";app.queue.push_back(std::move(tr));
            }
            for(int i=0;i<42;++i){
                Playlist p{std::to_string(300+i),"离线歌单 "+std::to_string(i+1),
                           "demo:"+std::to_string(i%6)+"/sidebar-"+std::to_string(i),"戏音","",10,i<21};
                (i<21?app.ownPlaylists:app.savedPlaylists).push_back(std::move(p));
            }
            app.syncPlaylists();app.viewDirty=true;
        }
        if(sample&&(libraryUiTest==6||libraryUiTest==14||scrollThumbFixture)){
            app.results.clear();for(int i=0;i<60;++i)app.results.push_back(app.recommendations[size_t(i)%app.recommendations.size()]);
            app.viewDirty=true;app.v.searchState=SearchState::Ready;
        }
        if(page==L"search-failed"&&sample){app.results.clear();app.viewDirty=true;app.v.searchState=SearchState::Failed;app.v.searchNotice="暂时无法获取搜索结果，稍后再试。";}
        BOOL d=app.v.dark?TRUE:FALSE;DwmSetWindowAttribute(hwnd,20,&d,sizeof(d));
        if(sample&&lyricZoomFixture>=0){app.v.lyricSize=lyricZoomFixture;app.v.lyricFontPercent=lyricFontSizes[size_t(lyricZoomFixture)];}
        FontPlan fonts;app.v.observeGlyph=[&fonts](const std::string& t){fonts.addText(t);};
        bool releasePixels=false;
        // ---- Round 4: background-first lifecycle, on-demand graphics, fixtures ----
        Clock::time_point backgroundSince{},occludedSince{};
        bool gfxReady=false,autoHideDone=startHidden,autoRestoreDone=false,shotDone=false;
        bool backgroundTrimmed=false;
        const DWORD basePriority=GetPriorityClass(GetCurrentProcess());
        uint64_t presentCount=0,drawViewCount=0,suspendCount=0,resumeCount=0;
        const auto perfStart=Clock::now();
        auto startGraphics=[&]()->bool{
            if(gfxReady)return true;
            if(!gpu.init(hwnd,captureWindow)){gpu=Gpu{};if(!gpu.init(hwnd,true)){diag::log("gfx_resume_fail",0,0,0);return false;}}
            if(!ImGui_ImplDX11_Init(gpu.device.Get(),gpu.ctx.Get())){diag::log("gfx_resume_fail",1,0,0);return false;}
            app.covers.device=gpu.device.Get();
            app.bindTextures();
            app.v.wallpaperPreview=[&](int id){return gpu.wallpaperThumb(id,app.wallpaperThumbImage,app.wallpaperThumbRevision);};
            RECT rc{};GetClientRect(hwnd,&rc);
            const float z=forced?forced/100.f:GetDpiForWindow(hwnd)/96.f;
            ImGui_ImplDX11_InvalidateDeviceObjects();
            fonts.observe(app.v);
            fonts.make(app.v,z,(rc.right>0?float(rc.right):1.f)/z<700.f);
            releasePixels=true;gfxReady=true;
            diag::log("gfx_start",bootMs(),(std::int64_t)presentCount,(std::int64_t)drawViewCount);
            return true;
        };
        auto suspendGraphics=[&](){
            if(!gfxReady||!gpu.device)return;
            app.v.compositeGlass={};app.v.registerGlass={};app.v.compositeScrollGlass={};
            app.v.drawAmbient={};app.v.wallpaperLuma={};app.v.wallpaperPreview={};
            app.v.wallpaperVisible=false;app.v.editGlass={};
            app.covers.releaseGpu();
            app.covers.device=nullptr;
            app.unbindTextures();
            ImGui_ImplDX11_Shutdown();
            gpu.releaseAll();
            gfxReady=false;++suspendCount;
            diag::log("gfx_suspend",(std::int64_t)suspendCount,(std::int64_t)presentCount,(std::int64_t)drawViewCount);
        };
        if(!startHidden){
            app.update();fonts.observe(app.v);
            if(!startGraphics())return 3;
            diag::log("boot_gpu",bootMs(),0,0);diag::log("boot_imgui",bootMs(),0,0);diag::log("boot_fonts",bootMs(),0,0);
        }else diag::log("boot_gfx_deferred",bootMs(),0,0);
        if(openLogin&&!sample){app.update();if(!app.v.signedIn)app.act({"login"});}
        auto updateTaskbar=[&]{
            if(sample)return;
            const auto caps=app.mediaCapabilities();
            taskbarMedia.update(app.v.playing,caps.canPrev,caps.canToggle,caps.canNext);
        };
        uint64_t beforeOpenQueue=0,afterOpenQueue=0;
        auto logGpuReport=[&](const char* tag,std::int64_t frameNo){
            if(!gpuReport)return;
            const std::uint64_t fontBytes=std::uint64_t(io.Fonts->TexWidth)*io.Fonts->TexHeight*4;
            auto r=gpu.memoryReport(fontBytes,std::uint64_t(app.covers.bytes));
            diag::log("gpu_mem",(std::int64_t)r.dxgiOk*1000000000LL+(std::int64_t)(r.localUsage>>10),(std::int64_t)(r.localBudget>>10),(std::int64_t)(r.nonLocalUsage>>10));
            diag::log("gpu_mem_app",(std::int64_t)(r.appTotal()>>10),(std::int64_t)(r.appSwapchain>>10),(std::int64_t)(r.appScene>>10));
            diag::log("gpu_mem_app2",(std::int64_t)(r.appComposite>>10),(std::int64_t)(r.appFontAtlas>>10),(std::int64_t)(r.appCovers>>10));
            diag::log("gpu_mem_frame",(std::int64_t)w*100000+h,frameNo,(std::int64_t)r.appWallpaper>>10);
            (void)tag;
        };
        POINT lastCursor{};GetCursorPos(&lastCursor);
        bool fullscreenCursorHidden=false,fullscreenCursorWantHidden=false,fullscreenCursorFlag=false;
        bool done=false;bool didPause=false,didResume=false,didNext=false,didLiked=false,didLogin=false,didCancel=false,didTune=false,didReset=false,didSearch=false,didCollapse=false,didExpand=false,didDesktop=false,didUnlock=false,didWallpaper=false,didFollow=false;for(int frame=0;!done;frame++){
            bool sawMessage=false;
            { POINT cur{};if(GetCursorPos(&cur)&&(cur.x!=lastCursor.x||cur.y!=lastCursor.y)){lastCursor=cur;sawMessage=true;} }
            MSG msg{};while(PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)){
                if(activityMessage(msg.message))sawMessage=true;
                if(msg.message==WM_QUIT){done=true;break;}
                if(!captureWindow&&app.v.glassDebug&&msg.message==WM_KEYDOWN&&msg.wParam==VK_F8&&(msg.lParam&(1LL<<30))==0){lab.open(hwnd);continue;}
                if(lab.key(msg))continue;
                TranslateMessage(&msg);DispatchMessageW(&msg);
            }
            if(done)break;
            if(app.drainSmtcCommands())sawMessage=true;
            for(auto a=taskbarMedia.take();a!=TaskbarMedia::Action::None;a=taskbarMedia.take()){
                app.act({a==TaskbarMedia::Action::Toggle?"toggle":a==TaskbarMedia::Action::Previous?"prev":"next"});
            }
            if(trayPanel){
                for(auto ta=trayPanel->takeAction();ta.kind!=TrayPanelAction::Kind::None;ta=trayPanel->takeAction()){
                    switch(ta.kind){
                    case TrayPanelAction::Kind::Restore: trayWindow.restoreWindow(); break;
                    case TrayPanelAction::Kind::Exit: trayWindow.exitApp(); break;
                    case TrayPanelAction::Kind::TogglePlay: app.act({"toggle"}); break;
                    case TrayPanelAction::Kind::Prev: app.act({"prev"}); break;
                    case TrayPanelAction::Kind::Next: app.act({"next"}); break;
                    case TrayPanelAction::Kind::CycleMode:
                        if(!app.v.shuffle&&app.v.repeat==0)app.act({"repeat"});
                        else if(!app.v.shuffle&&app.v.repeat==1)app.act({"repeat"});
                        else if(!app.v.shuffle&&app.v.repeat==2){app.act({"repeat"});app.act({"shuffle"});}
                        else app.act({"shuffle"});
                        break;
                    case TrayPanelAction::Kind::SetVolume: app.act({"volume","",-1,ta.value}); break;
                    case TrayPanelAction::Kind::ToggleDesktopLyrics: app.act({"desktop-lyrics"}); break;
                    case TrayPanelAction::Kind::ToggleDesktopLyricsLock: app.act({"desktop-lyrics-lock"}); break;
                    default: break;
                    }
                }
                if(!IsWindow(hwnd))break;
                if(trayPanel->visible())trayPanel->update(app.trayPanelState(trayWindow.hidden()||IsIconic(hwnd)!=FALSE));
            }
            app.v.fullscreen=playerFullscreen.active;
            // ---- Round 4 fixtures (no effect unless their flags are passed) ----
            const double elapsed=std::chrono::duration<double>(Clock::now()-perfStart).count();
            if(autoHideAfter>=0&&!autoHideDone&&elapsed>=autoHideAfter){autoHideDone=true;ShowWindow(hwnd,SW_HIDE);}
            if(autoRestoreAfter>=0&&autoHideDone&&!autoRestoreDone&&elapsed>=autoRestoreAfter){autoRestoreDone=true;ShowWindow(hwnd,SW_SHOWNA);}
            if(autoQuitAfter>=0&&elapsed>=autoQuitAfter){rc=0;break;}
            // ---- Round 4: foreground/background state ----
            const bool hiddenNow=IsIconic(hwnd)||trayWindow.hidden()||(!captureWindow&&!IsWindowVisible(hwnd));
            if(!hiddenNow&&!captureWindow&&!interaction&&!labPickTest&&!lab.isOpen()){
                if(foregroundFullscreenCovers(hwnd)){if(occludedSince==Clock::time_point{})occludedSince=Clock::now();}
                else occludedSince={};
            }else occludedSince={};
            const bool occluded=occludedSince!=Clock::time_point{}&&Clock::now()-occludedSince>=std::chrono::milliseconds(500);
            const bool background=hiddenNow||occluded;
            if(background){
                g_fullscreenAutoHide.OnWindowHidden();
                if(trayWindow.hidden())lab.close();
                if(backgroundSince==Clock::time_point{})backgroundSince=Clock::now();
                app.setBackgroundMode(true);
                if(gfxReady&&!lab.isOpen()&&Clock::now()-backgroundSince>=std::chrono::milliseconds(2000))suspendGraphics();
                if(!gfxReady&&!backgroundTrimmed){
                    backgroundTrimmed=true;
                    trimBackgroundMemory();
                    if(!sample&&basePriority)SetPriorityClass(GetCurrentProcess(),BELOW_NORMAL_PRIORITY_CLASS);
                }
                app.update(true);updateTaskbar();if(desktop)app.updateDesktop(*desktop);
                if(trayPanel&&trayPanel->visible())trayPanel->update(app.trayPanelState(true));
                // Event-driven wait: audio state changes signal audioWake; a
                // short poll only while async work or a visible overlay needs it.
                const bool periodic=app.v.desktopLyrics||(trayPanel&&trayPanel->visible());
                const DWORD waitMs=periodic?40:(app.hasPendingWork()?50:1000);
                HANDLE audioWake=static_cast<HANDLE>(app.audioWakeEvent());
                const DWORD wakeCount=audioWake?1:0;
                MsgWaitForMultipleObjects(wakeCount,wakeCount?&audioWake:nullptr,FALSE,waitMs,QS_ALLINPUT);
                continue;
            }
            backgroundSince={};occludedSince={};
            g_fullscreenAutoHide.OnWindowShown();
            app.setBackgroundMode(false);
            {
                const bool focused=hwnd==GetForegroundWindow()&&GetFocus()==hwnd&&!IsIconic(hwnd)&&IsWindowVisible(hwnd);
                g_fullscreenAutoHide.OnFocusChanged(focused);
                autohide::Options opt;
                opt.enabled=app.v.fullscreenAutoHide;
                static constexpr int idleSeconds[]={1,2,3,5,8,10};
                opt.idleTimeout=std::chrono::seconds(idleSeconds[std::clamp(app.v.fullscreenIdleIndex,0,5)]);
                opt.scope=static_cast<autohide::HideScope>(std::clamp(app.v.fullscreenHideScope,0,2));
                opt.animation=static_cast<autohide::HideAnimation>(std::clamp(app.v.fullscreenHideAnimation,0,1));
                g_fullscreenAutoHide.SetOptions(opt);
                const bool uiBusy=fullscreenUiOverlay||io.WantTextInput||(trayPanel&&trayPanel->visible())||lab.isOpen();
                g_fullscreenAutoHide.SetUiBusy(uiBusy);
                g_fullscreenAutoHide.Update();
                app.v.fullscreenControlsOpacity=g_fullscreenAutoHide.ControlsOpacity();
                app.v.fullscreenControlsInteractive=g_fullscreenAutoHide.ControlsInteractive();

                const bool wantHidden=g_fullscreenAutoHide.CursorShouldHide()&&focused;
                if(wantHidden&&!fullscreenCursorHidden){
                    POINT pt{};RECT cr{};
                    if(GetCursorPos(&pt)&&GetClientRect(hwnd,&cr)&&WindowFromPoint(pt)==hwnd&&PtInRect(&cr,{pt.x,pt.y})){
                        SetCursor(nullptr);fullscreenCursorHidden=true;
                    }
                }else if(!wantHidden&&(fullscreenCursorHidden||fullscreenCursorWantHidden)){
                    if(hwnd==GetForegroundWindow())SetCursor(LoadCursorW(nullptr,IDC_ARROW));
                    fullscreenCursorHidden=false;
                }
                fullscreenCursorWantHidden=wantHidden;
                if(wantHidden&&!fullscreenCursorFlag){
                    io.ConfigFlags|=ImGuiConfigFlags_NoMouseCursorChange;fullscreenCursorFlag=true;
                }else if(!wantHidden&&fullscreenCursorFlag){
                    io.ConfigFlags&=~ImGuiConfigFlags_NoMouseCursorChange;fullscreenCursorFlag=false;
                }
            }
            if(backgroundTrimmed){
                backgroundTrimmed=false;
                if(!sample&&basePriority)SetPriorityClass(GetCurrentProcess(),basePriority);
            }
            if(!gfxReady){
                if(!startGraphics()){
                    // Device recreation failed: keep audio alive and retry on
                    // the next foreground tick instead of touching a null swap chain.
                    app.update(true);
                    MsgWaitForMultipleObjects(0,nullptr,FALSE,500,QS_ALLINPUT);
                    continue;
                }
                ++resumeCount;
                diag::log("gfx_resume",(std::int64_t)resumeCount,(std::int64_t)presentCount,(std::int64_t)drawViewCount);
            }
            if(!app.uiShown)app.startUiData();
            if(coverResizeTest&&frame==8){
                RECT wr{},cr{};GetWindowRect(hwnd,&wr);GetClientRect(hwnd,&cr);
                SetWindowPos(hwnd,nullptr,0,0,2240+(wr.right-wr.left-cr.right),1200+(wr.bottom-wr.top-cr.bottom),SWP_NOMOVE|SWP_NOZORDER|SWP_NOACTIVATE);
                io.AddMousePosEvent(-100.f,-100.f);
            }
            if(!IsWindow(hwnd))break;
            RECT r{};GetClientRect(hwnd,&r);if(r.right<=0||r.bottom<=0){Sleep(20);continue;}
            if(!gpu.resize(r.right,r.bottom)){rc=5;break;}
            const float z=forced?forced/100.f:GetDpiForWindow(hwnd)/96.f;

            app.update();updateTaskbar();if(desktop)app.updateDesktop(*desktop);
            if(app.fontsChanged){fonts.observe(app.v);app.fontsChanged=false;}
            const bool compactLyrics=r.right/z<700.f;
            // A2: structural font changes (size/family/compact/DPI) rebuild immediately after the
            // existing 115ms settle; new glyphs discovered while scrolling are batched and the
            // atlas is rebuilt at most every 180ms instead of once per frame.
            const bool stableFontChange=fonts.changed(app.v,compactLyrics)&&Clock::now()-fonts.lastBake>=std::chrono::milliseconds(115);
            const bool glyphGrowth=fonts.pendingGlyphs&&Clock::now()-fonts.lastBake>=std::chrono::milliseconds(180);
            if(app.v.scale!=z||fonts.dirty||glyphGrowth||fonts.prevCompact!=compactLyrics||app.forceFontRefresh||stableFontChange){
                ImGui_ImplDX11_InvalidateDeviceObjects();fonts.make(app.v,z,compactLyrics);releasePixels=true;app.forceFontRefresh=false;
            }
            frameChrome.interactive.clear();frameChrome.modal=false;frameChrome.scale=z;app.v.fullscreen=playerFullscreen.active;app.v.maximized=IsZoomed(hwnd)!=FALSE;app.v.captionPressed=playerChrome?-1:frameChrome.pressed;
            POINT pp{};GetCursorPos(&pp);if(WindowFromPoint(pp)==hwnd){ScreenToClient(hwnd,&pp);app.v.captionHover=frameChrome.caption(hwnd,pp);}else app.v.captionHover=-1;
            gpu.prepareWallpaper(app.v,app.wallpaperImage,app.wallpaperRevision);app.v.wallpaperVisible=bool(gpu.wallpaperSrv);gpu.ambientDrawn=false;app.v.drawAmbient=[&](ImDrawList* dl,const AmbientFrame& p){return gpu.enqueueAmbient(dl,p);};app.v.wallpaperLuma={};if(gpu.lumaReady)app.v.wallpaperLuma=[&](float x,float y){return gpu.sampleWallpaper(x,y);};gpu.lenses.clear();gpu.motionSlots=0;gpu.glassJobCount=0;app.v.compositeGlass={};app.v.registerGlass={};if(gpu.glassReady())app.v.registerGlass=[&](float x,float y,float w,float h,int role){gpu.lens(x,y,w,h,role,app.v);};
            if(gpu.glassReady())app.v.compositeGlass=[&](ImDrawList* dl,float x,float y,float w,float h,float r,float strength,GlassRole role){
                gpu.addGlassJob(dl,x,y,w,h,r,strength,role,app.v,lab.profiles);
            };
            app.v.compositeScrollGlass={};
            if(gpu.glassReady())app.v.compositeScrollGlass=[&](ImDrawList* dl,float x,float y,float w,float h,float r,float strength){
                gpu.addGlassJob(dl,x,y,w,h,r,strength,GlassRole::Volume,app.v,lab.profiles,true);
            };
            const float clear[]={0.055f,0.06f,0.08f,1.f};
            gpu.ctx->ClearRenderTargetView(gpu.rtv.Get(),clear);
            auto* rt=gpu.rtv.Get();gpu.ctx->OMSetRenderTargets(1,&rt,nullptr);
            ImGui_ImplDX11_NewFrame();if(releasePixels&&io.Fonts->TexID){diag::log("font_atlas",io.Fonts->TexWidth,io.Fonts->TexHeight,fonts.extra);io.Fonts->ClearTexData();io.Fonts->ClearInputData();fonts.releaseSources();releasePixels=false;}ImGui_ImplWin32_NewFrame();if(captureWindow){io.DeltaTime=1.f/60.f;if(hasCapturePointer)io.AddMousePosEvent(capturePointer.x,capturePointer.y);}
            if(labPickTest){
                if(frame==0)io.AddFocusEvent(true);
                if(frame==12||frame==13){
                    ImVec2 p{500,178};
                    if(labPickRole==static_cast<int>(GlassRole::Search))p={305,23};
                    if(labPickRole==static_cast<int>(GlassRole::ViewAll))p={1195,351};
                    if(labPickRole==static_cast<int>(GlassRole::ActiveLyric))p={748,361};
                    io.AddMousePosEvent(p.x,p.y);io.AddMouseButtonEvent(1,frame==12);
                }
            }
            if(interaction){
                if(frame==0)io.AddFocusEvent(true);
                const auto press=[&](int at,float x,float y){if(frame==at||frame==at+1){io.AddMousePosEvent(x,y);io.AddMouseButtonEvent(0,frame==at);}};
                if(fullscreenTest){
                    press(9,1253,23);press(13,io.DisplaySize.x*.5f+42.f,23);press(29,1253,23);press(41,32,23);
                    if(frame==19||frame==20)io.AddKeyEvent(ImGuiKey_Escape,frame==19);
                }else if(coverResizeTest){
                    press(30,io.DisplaySize.x-35.f,io.DisplaySize.y-40.f);
                    if(frame==33)io.AddMousePosEvent(-100.f,-100.f);
                }else if(searchUiTest){
                    press(10,297,23);
                    if(frame==21)io.AddInputCharactersUTF8("海边");
                    if(frame==27||frame==28)io.AddKeyEvent(ImGuiKey_Enter,frame==27);
                }else if(libraryUiTest==1){press(10,92,444);press(26,300,264);}
                else if(libraryUiTest==2){press(10,682,23);press(25,817,94);press(38,938,278);}
                else if(libraryUiTest==3){press(10,319,200);press(27,1178,106);}
                else if(libraryUiTest==4){
                    if(frame==10||frame==11){io.AddMousePosEvent(300,263);io.AddMouseButtonEvent(1,frame==10);}
                    press(22,380,292);
                }
                else if(libraryUiTest==5){press(10,1223,392);press(36,1223,392);}
                else if(libraryUiTest==6||libraryUiTest==14){}
                else if(libraryUiTest==7){press(10,68,86);press(22,800,280);press(30,68,86);press(40,93,210);}
                else if(libraryUiTest==8){press(10,186,683);press(22,450,156);press(32,1060,444);press(40,708,156);press(45,1034,320);press(48,1034,320);}
                else if(libraryUiTest==9){press(12,311,232);press(26,261,113);press(35,352,132);press(45,310,232);}
                else if(libraryUiTest==10){
                       press(10,170,410);
                    if(frame==19)io.AddInputCharactersUTF8("离线新建歌单");
                    if(frame==30||frame==31)io.AddKeyEvent(ImGuiKey_Enter,frame==30);
                }
                else if(libraryUiTest==11){
                    if(frame==10||frame==11){io.AddMousePosEvent(93,760);io.AddMouseButtonEvent(1,frame==10);}
                    press(27,108,577);
                }
                else if(libraryUiTest==13){press(10,990,506);press(20,975,612);press(24,1055,569);press(29,1030,680);}
                else if(libraryUiTest==12){
                    press(10,990,258);
                    if(frame==18)io.AddInputCharactersUTF8("segoe");
                    if(frame==25||frame==26)io.AddKeyEvent(ImGuiKey_Enter,frame==25);
                    if(frame==31){io.AddMousePosEvent(962,320);io.AddMouseButtonEvent(0,true);}
                    if(frame==34)io.AddMousePosEvent(1016,320);
                    if(frame==37)io.AddMouseButtonEvent(0,false);
                    if(frame==41){io.AddMousePosEvent(950,444);io.AddMouseButtonEvent(0,true);}
                    if(frame==44)io.AddMousePosEvent(1001,444);
                    if(frame==47)io.AddMouseButtonEvent(0,false);
                }
                else if(wallTest){press(10,1114,23);press(24,1106,126);press(34,1075,188);press(43,1028,126);press(53,1222,162);} else if(sidebarTest){press(10,33,683);press(24,33,683);press(40,1015,760);press(48,979,760);} else if(tuneTest){
                    press(10,1114,23);press(30,1178,224);press(50,1199,126);
                    if(frame==58||frame==59)io.AddKeyEvent(ImGuiKey_Escape,frame==58);
                    press(66,305,23);
                    if(frame==75)io.AddInputCharactersUTF8("Netease");
                    if(frame==81||frame==82)io.AddKeyEvent(ImGuiKey_Enter,frame==81);
                } else {
                press(9,640,744);press(15,640,744);press(22,686,744);press(30,84,248);press(38,292,251);
                if(frame==44){app.v.signedIn=false;app.v.user.clear();}press(48,75,86);
                if(frame==59||frame==60)io.AddKeyEvent(ImGuiKey_Escape,frame==59);}
            }
            if(captureWindow&&libraryUiTest==14){
                if(frame==8){io.AddMousePosEvent(520.f,350.f);io.AddMouseWheelEvent(0.f,-1.f);}
                if(frame==23)io.AddMouseWheelEvent(0.f,1.f);
            }
            if(captureWindow&&(libraryUiTest==6||scrollThumbFixture)){
                if(frame==0)io.AddFocusEvent(true);
                if(frame==9&&thumb.max>0){
                    thumb.press={long(std::lround(thumb.x)),long(std::lround(thumb.y))};
                    thumb.client=playerFrameHit(hwnd,thumb.press)==HTCLIENT;
                    io.AddMousePosEvent(float(thumb.press.x),float(thumb.press.y));io.AddMouseButtonEvent(0,true);
                }
                if(frame==15)io.AddMousePosEvent(float(thumb.press.x),float(thumb.press.y)+265.f);
                if(frame==22)io.AddMouseButtonEvent(0,false);
            }
            if(sample&&lyricAdvance&&frame>=45)app.v.position=92.;
            if(captureWindow&&queueFlightFixture){
                if(frame==0)io.AddFocusEvent(true);
                if(frame==12||frame==13){io.AddMousePosEvent(1231,265);io.AddMouseButtonEvent(0,frame==12);}
            }
            app.v.editGlass={};if(app.v.glassDebug||labPickTest)app.v.editGlass=pickGlass;
            app.v.listenUploadingId=app.listenUploadingId;
            ImGui::NewFrame();auto a=DrawView(app.v);ImGui::Render();++drawViewCount;
            if(labPickTest&&(pendingGlass>=0||frame>=24)){rc=pendingGlass==labPickRole?0:67;break;}
            if(!captureWindow&&pendingGlass>=0){lab.open(hwnd,pendingGlass);pendingGlass=-1;}if(!captureWindow||(!interaction&&frame==captureTick)||(libraryUiTest==13&&frame==52))gpu.finish(app.v);
            if(!shotAfterRestore.empty()&&!shotDone&&autoRestoreDone&&elapsed>=autoRestoreAfter+1.5){
                shotDone=true;rc=gpu.capture(shotAfterRestore)?0:6;
                diag::log("fixture_shot",rc,0,0);
                break;
            }
            if(fullscreenTest){
                RECT actual{};GetWindowRect(hwnd,&actual);
                if(frame==6&&(!playerChrome||playerFrameHit(hwnd,{1253,23})!=HTCLIENT)){rc=71;break;}
                if((frame==13||frame==14)&&a.type=="comments-open"){rc=116;break;}
                if(frame==15||frame==36){
                    const RECT monitor=PlayerFullscreen::monitorRect(hwnd);
                    if(!playerFullscreen.active||!EqualRect(&actual,&monitor)||playerFrameHit(hwnd,{2,2})!=HTCLIENT){rc=72;break;}
                }
                if(frame==26&&(!playerChrome||playerFullscreen.active||!EqualRect(&actual,&fullscreenTestOriginal))){rc=73;break;}
                if(frame==55&&(playerFullscreen.active||!EqualRect(&actual,&fullscreenTestOriginal))){rc=74;break;}
                if(frame==95){rc=playerChrome?75:0;break;}
            }else if(coverResizeTest){
                if(frame==17)beforeOpenQueue=app.covers.uploads;
                if(frame==28&&(gpu.w<2000||gpu.h<1100||app.covers.uploads!=beforeOpenQueue)){rc=102;break;}
                if(frame==49)afterOpenQueue=app.covers.uploads;
                if(frame==82){
                    rc=afterOpenQueue<=beforeOpenQueue?103:app.covers.uploads!=afterOpenQueue?104:app.covers.bytes>Covers::hardBytes?105:0;
                    break;
                }
            }else if(libraryUiTest){
                if(libraryUiTest==5&&((frame==5&&(app.v.glassDebug||app.v.editGlass))||(frame==26&&(app.v.glassDebug||app.v.editGlass)))){rc=99;break;}
                if(libraryUiTest==7&&((frame==16&&!frameChrome.modal)||(frame==26&&frameChrome.modal)||(frame==35&&!frameChrome.modal))){rc=101;break;}
                if(libraryUiTest==14&&((frame==10&&!(thumb.value>0.f&&thumb.value<85.f))||
                   (frame==22&&thumb.value<108.f)||(frame==37&&thumb.value>8.f))){rc=121;break;}
                if(frame==52){
                    if(libraryUiTest==14)rc=thumb.max>200.f&&thumb.value<1.f?0:122;
                    else if(libraryUiTest==1)rc=app.v.selectedPlaylist.id=="101"&&app.v.playlistTracks.size()==4&&app.v.current.id==app.v.playlistTracks[1].id?0:87;
                    else if(libraryUiTest==2)rc=app.commentsOpen&&!app.v.commentsHot&&app.v.songComments.size()==3&&!app.v.commentsHasMore?0:88;
                    else if(libraryUiTest==3)rc=app.v.selectedPlaylist.chart&&app.v.playlistTracks.size()==4&&app.v.queue.size()==4?0:97;
                    else if(libraryUiTest==4)rc=app.v.queue.size()==7&&app.v.queue[1].id==app.v.playlistTracks[1].id&&app.v.queueIndex==0?0:98;
                    else if(libraryUiTest==5)rc=!app.v.glassDebug&&!app.v.editGlass?0:99;
                    else if(libraryUiTest==7)rc=!frameChrome.modal&&app.v.signedIn?0:102;
                    else if(libraryUiTest==8)rc=app.v.cacheAvailable&&app.v.cacheNotice=="图片缓存已清除"&&!app.v.waveProgress?0:111;
                    else if(libraryUiTest==9)rc=app.v.selectedPlaylist.artist&&app.v.selectedPlaylist.id=="demoArtist"&&app.v.playlistTracks.size()==6?0:112;
                    else if(libraryUiTest==10)rc=app.v.ownPlaylists.size()==3&&app.v.ownPlaylists.back().title=="离线新建歌单"?0:113;
                    else if(libraryUiTest==11)rc=app.v.queue.size()==7&&app.v.queue.back().id==app.v.current.id&&app.v.queueIndex==0?0:114;
                    else if(libraryUiTest==12)rc=app.v.interfaceFontFamily=="Segoe UI"&&app.v.interfaceFontPercent>120&&app.v.lyricFontPercent>110?0:115;
                    else if(libraryUiTest==13){
                        if(app.v.backdropMode!=2)rc=201;
                        else if(app.appearance.dynamicBackdrop!=2)rc=202;
                        else if(app.v.backdropPrimary==0)rc=203;
                        else if(app.v.followAlbumColors)rc=204;
                        else if(!app.v.closeToTray)rc=205;
                        else if(!app.appearance.closeToTray)rc=206;
                        else if(!playerChrome)rc=207;
                        else if(!gpu.wallpaperSrv)rc=208;
                        else if(!gpu.ambientDrawn)rc=209;
                        else rc=0;
                    }
                    else rc=thumb.client&&thumb.max>200.f&&thumb.value>thumb.max*.30f?0:100;
                    break;
                }
            }else if(searchUiTest){
                if(frame==38){rc=app.v.searchState==SearchState::Ready&&app.v.results.size()==1&&app.v.results[0].title=="海边日落"?0:78;break;}
            }else if(interaction) { if(frame==6){const int wNow=int(io.DisplaySize.x);if(frameChrome.hit(hwnd,{wNow-115,23})!=HTMINBUTTON||frameChrome.hit(hwnd,{wNow-69,23})!=HTMAXBUTTON||frameChrome.hit(hwnd,{wNow-23,23})!=HTCLOSE||frameChrome.hit(hwnd,{2,2})!=HTTOPLEFT){rc=36;break;}bool drag=false;for(int x=220;x<wNow-150;x+=8)if(frameChrome.hit(hwnd,{x,26})==HTCAPTION)drag=true;if(!drag){rc=37;break;}} if(frame==(tuneTest?94:wallTest?90:66)){if(wallTest){rc=!didWallpaper?56:!didFollow?57:!gpu.wallpaperSrv?58:app.v.accentRgb==app.v.manualAccentRgb?59:0;break;}if(sidebarTest){rc=!didCollapse?47:!didExpand?48:!didDesktop?49:!didUnlock?50:0;break;}if(tuneTest){rc=!didTune?40:!didReset?41:app.v.glassRefraction!=50?42:!didSearch?43:0;break;}rc=(!didPause||!didResume||!didNext)?31:!didLiked?32:!didLogin?33:!didCancel?34:0;break;} } else if(!capture.empty()) {if(frame==captureTick){rc=gpu.capture(capture)?0:6;break;}}
            else if(FAILED(gpu.swap->Present(1,0))){rc=7;break;}
            ++presentCount;
            if(frame==0)diag::log("boot_present",bootMs(),0,0);
            if(gpuReport&&(frame==2||frame==120))logGpuReport("visible",frame);
            if((!captureWindow||fullscreenTest)&&a.type=="player-fullscreen"&&playerChrome){
                if(playerFullscreen.active){playerFullscreen.exit(hwnd);g_fullscreenAutoHide.OnExitFullscreen();}
                else if(playerFullscreen.enter(hwnd))g_fullscreenAutoHide.OnEnterFullscreen();
            }else if(playerFullscreen.active&&(a.type=="player-exit-fullscreen"||!playerChrome)){
                playerFullscreen.exit(hwnd);g_fullscreenAutoHide.OnExitFullscreen();
            }
            if(app.v.fullscreen!=playerFullscreen.active){
                app.v.fullscreen=playerFullscreen.active;
                if(desktop)app.updateDesktop(*desktop);
            }
            app.act(a);
            if(a.type=="settings-close-to-tray"&&!sample)trayWindow.enabled(app.v.closeToTray);
            // ---- A1: idle frame skipping (event-driven wakeup) ----
            // Skip the 60fps Present loop when nothing on screen can change: no input messages, not
            // playing/buffering, no view/font/cover work, no async request in flight, no animation
            // settling, no glass lab/popup. Wait for input or a 500ms safety heartbeat (<=2fps idle),
            // so a missed activity source self-heals within half a second.
            if(!captureWindow&&!interaction&&!labPickTest&&!lab.isOpen()){
                const bool active=sawMessage||app.v.playing||app.v.buffering||
                    app.viewDirty||app.fontsChanged||fonts.dirty||fonts.pendingGlyphs||fonts.changed(app.v,compactLyrics)||
                    releasePixels||app.forceFontRefresh||ViewAnimating()||g_fullscreenAutoHide.IsAnimating()||
                    io.WantTextInput||(trayPanel&&trayPanel->visible())||!a.type.empty();
                if(!active){
                    DWORD waitMs=500;
                    const auto idleDeadline=g_fullscreenAutoHide.NextDeadlineIn();
                    if(idleDeadline.count()>0&&idleDeadline.count()<waitMs)waitMs=DWORD(idleDeadline.count());
                    MsgWaitForMultipleObjects(0,nullptr,FALSE,waitMs,QS_ALLINPUT);
                }
            }
            if(a.type=="glass-debug-toggle"&&!app.v.glassDebug){pendingGlass=-1;lab.close();}
            if(interaction){if(a.type=="toggle"&&!app.v.playing)didPause=true;if(a.type=="toggle"&&app.v.playing&&didPause)didResume=true;if(a.type=="next")didNext=true;if(a.type=="play"&&a.text=="liked")didLiked=true;if(a.type=="login")didLogin=true;if(a.type=="cancel-login")didCancel=true;if(a.type=="glass-refraction"&&app.v.glassRefraction!=50)didTune=true;if(a.type=="glass-reset")didReset=true;if(a.type=="search"&&a.text=="Netease")didSearch=true;if(a.type=="sidebar"){if(app.v.sidebarCollapsed)didCollapse=true;else if(didCollapse)didExpand=true;}if(a.type=="desktop-lyrics"&&app.v.desktopLyrics)didDesktop=true;if(a.type=="desktop-lyrics-lock"&&!app.v.desktopLyricLocked)didUnlock=true;if(a.type=="wallpaper"&&app.v.wallpaper==1)didWallpaper=true;if(a.type=="album-colors"&&app.v.followAlbumColors)didFollow=true;}
        }
        if(fullscreenCursorHidden&&hwnd==GetForegroundWindow())SetCursor(LoadCursorW(nullptr,IDC_ARROW));
        if(fullscreenCursorFlag)io.ConfigFlags&=~ImGuiConfigFlags_NoMouseCursorChange;
        g_fullscreenAutoHide.Shutdown();
        diag::log("perf_summary",(std::int64_t)presentCount,(std::int64_t)drawViewCount,(std::int64_t)suspendCount);
        diag::log("perf_summary2",(std::int64_t)resumeCount,(std::int64_t)rc,0);
    }catch(...){rc=8;if(capture.empty())MessageBoxW(nullptr,L"戏音 无法初始化。请检查 API 地址格式及本机音频组件。",L"戏音",MB_OK|MB_ICONERROR);}
    // The renderer backend may already be shut down while the app exits from
    // the suspended background state; only shut it down when still attached.
    if(ImGui::GetCurrentContext()&&io.BackendRendererUserData)ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();ImGui::DestroyContext();if(IsWindow(hwnd))DestroyWindow(hwnd);UnregisterClassW(c.lpszClassName,instance);
    return rc;
}

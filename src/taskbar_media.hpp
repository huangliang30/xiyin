#pragma once

#include <windows.h>
#include <shobjidl.h>
#include <wrl/client.h>
#include <array>
#include <cstddef>

namespace music {

// Owned by NeteaseMusic's UI thread. Taskbar thumb buttons always work; the
// WM_APPCOMMAND media-key path is enabled only while SMTC is unavailable.
// Global media keys (RegisterHotKey/WM_HOTKEY) live in main.cpp.
class TaskbarMedia {
public:
    enum class Action { None, Previous, Toggle, Next };
    enum : UINT { PreviousId=0xcae1, ToggleId=0xcae2, NextId=0xcae3 };

    TaskbarMedia() = default;
    TaskbarMedia(const TaskbarMedia&) = delete;
    TaskbarMedia& operator=(const TaskbarMedia&) = delete;
    ~TaskbarMedia() { shutdown(); }

    // Call once after CreateWindow and before showing the player window.
    void bind(HWND owner) {
        shutdown();
        owner_=owner;
        createdMessage_=RegisterWindowMessageW(L"TaskbarButtonCreated");
    }
    // Call before COM apartment shutdown.
    void shutdown() {
        shell_.Reset();
        for(auto& icon:icons_){if(icon)DestroyIcon(icon);icon=nullptr;}
        owner_=nullptr;createdMessage_=0;created_=installed_=false;
        pendingHead_=pendingCount_=0;retryAt_=0;desired_={};sent_={};
    }

    // Pure routing, shared by the actual message handler and offline tests.
    static constexpr Action decode(UINT message,WPARAM w,LPARAM l) {
        if(message==WM_COMMAND&&HIWORD(w)==THBN_CLICKED){
            switch(LOWORD(w)){
            case PreviousId: return Action::Previous;
            case ToggleId: return Action::Toggle;
            case NextId: return Action::Next;
            }
        }else if(message==WM_APPCOMMAND){
            switch(GET_APPCOMMAND_LPARAM(l)){
            case APPCOMMAND_MEDIA_PREVIOUSTRACK: return Action::Previous;
            case APPCOMMAND_MEDIA_PLAY_PAUSE: return Action::Toggle;
            case APPCOMMAND_MEDIA_NEXTTRACK: return Action::Next;
            }
        }
        return Action::None;
    }
    static constexpr bool offlineTest() {
        return decode(WM_COMMAND,MAKEWPARAM(PreviousId,THBN_CLICKED),0)==Action::Previous
            && decode(WM_COMMAND,MAKEWPARAM(ToggleId,THBN_CLICKED),0)==Action::Toggle
            && decode(WM_COMMAND,MAKEWPARAM(NextId,THBN_CLICKED),0)==Action::Next
            && decode(WM_COMMAND,MAKEWPARAM(ToggleId,0),0)==Action::None
            && decode(WM_COMMAND,MAKEWPARAM(0xfeef,THBN_CLICKED),0)==Action::None
            && decode(WM_APPCOMMAND,0,MAKELPARAM(0,APPCOMMAND_MEDIA_PREVIOUSTRACK))==Action::Previous
            && decode(WM_APPCOMMAND,0,MAKELPARAM(0,APPCOMMAND_MEDIA_PLAY_PAUSE|FAPPCOMMAND_KEY))==Action::Toggle
            && decode(WM_APPCOMMAND,0,MAKELPARAM(0,APPCOMMAND_MEDIA_NEXTTRACK))==Action::Next
            && decode(WM_APPCOMMAND,0,MAKELPARAM(0,APPCOMMAND_VOLUME_UP))==Action::None
            && decode(WM_KEYDOWN,ToggleId,0)==Action::None;
    }

    bool message(HWND receiver,UINT message,WPARAM w,LPARAM l) {
        if(!owner_||receiver!=owner_)return false;
        if(message==WM_APPCOMMAND&&!appCommandEnabled_)return false;
        if(createdMessage_&&message==createdMessage_){
            // The first event means the taskbar button exists. If Explorer
            // recreated it, its previous button indices and COM proxy are gone.
            created_=true;installed_=false;shell_.Reset();retryAt_=0;
            refresh();return true;
        }
        const auto action=decode(message,w,l);
        if(action==Action::None)return false;
        if(message==WM_COMMAND&&!installed_)return false;
        if(message==WM_APPCOMMAND){
            const auto source=reinterpret_cast<HWND>(w);
            if(source&&source!=owner_&&!IsChild(owner_,source))return false;
        }
        if(!allowed(action))return false;
        if(pendingCount_<pending_.size()){
            pending_[(pendingHead_+pendingCount_)%pending_.size()]=action;
            ++pendingCount_;
        }
        return true;
    }
    Action take() {
        if(!pendingCount_)return Action::None;
        const auto action=pending_[pendingHead_];
        pendingHead_=(pendingHead_+1)%pending_.size();--pendingCount_;
        return action;
    }
    // Round 4: global hotkeys (WM_HOTKEY) feed the same action queue.
    void enqueue(Action action) {
        if(action==Action::None||pendingCount_>=pending_.size())return;
        pending_[(pendingHead_+pendingCount_)%pending_.size()]=action;
        ++pendingCount_;
    }
    void update(bool playing,bool canPrevious,bool canToggle,bool canNext) {
        desired_={playing,canPrevious,canToggle,canNext};refresh();
    }
    // When SMTC owns the media session, leave WM_APPCOMMAND to DefWindowProc so
    // the shell can route media keys through the system media session instead.
    void appCommandEnabled(bool on) { appCommandEnabled_=on; }

private:
    struct State {
        bool playing=false,previous=false,toggle=false,next=false;
        bool operator==(const State&) const = default;
    } desired_,sent_;
    HWND owner_=nullptr;
    UINT createdMessage_=0;
    bool created_=false,installed_=false,appCommandEnabled_=true;
    ULONGLONG retryAt_=0;
    Microsoft::WRL::ComPtr<ITaskbarList3> shell_;
    std::array<HICON,4> icons_{}; // previous, play, pause, next
    std::array<Action,16> pending_{};
    std::size_t pendingHead_=0,pendingCount_=0;

    bool allowed(Action action) const {
        switch(action){
        case Action::Previous:return desired_.previous;
        case Action::Toggle:return desired_.toggle;
        case Action::Next:return desired_.next;
        case Action::None:return false;
        }
        return false;
    }

    static HICON iconFor(unsigned symbol) {
        constexpr int size=32,ss=4;
        BITMAPINFO bi{};auto& hdr=bi.bmiHeader;
        hdr.biSize=sizeof(hdr);hdr.biWidth=size;hdr.biHeight=-size;
        hdr.biPlanes=1;hdr.biBitCount=32;hdr.biCompression=BI_RGB;
        void* raw=nullptr;
        HBITMAP rgba=CreateDIBSection(nullptr,&bi,DIB_RGB_COLORS,&raw,nullptr,0);
        if(!rgba||!raw){if(rgba)DeleteObject(rgba);return nullptr;}
        const auto hit=[symbol](float x,float y,float pad){
            if(symbol==2)
                return y>=8-pad&&y<=24+pad&&((x>=10-pad&&x<=14+pad)||(x>=18-pad&&x<=22+pad));
            // For previous, mirror the next arrow and its companion bar.
            if(symbol==0)x=32-x;
            if((symbol==0||symbol==3)&&x>=22-pad&&x<=25+pad&&y>=8-pad&&y<=24+pad)return true;
            const float left=symbol==1?10.f:8.f;
            const float tip=symbol==1?24.f:21.f;
            const float dy=y>=16.f?y-16.f:16.f-y;
            return x>=left-pad&&x<=tip+pad&&dy<=8.f*(tip+pad-x)/(tip-left)+pad*.7f;
        };
        auto* pixels=static_cast<DWORD*>(raw);
        for(int y=0;y<size;++y)for(int x=0;x<size;++x){
            unsigned fill=0,edge=0;
            for(int v=0;v<ss;++v)for(int u=0;u<ss;++u){
                const float sx=x+(u+.5f)/ss,sy=y+(v+.5f)/ss;
                if(hit(sx,sy,0))++fill;
                else if(hit(sx,sy,1.2f))++edge;
            }
            const unsigned alpha=(255*fill+220*edge)/(ss*ss);
            const unsigned gray=(246*fill+19*edge)/(ss*ss);
            pixels[y*size+x]=DWORD((alpha<<24)|(gray<<16)|(gray<<8)|gray);
        }
        std::array<BYTE,size*((size+15)/16)*2> zeros{};
        HBITMAP mask=CreateBitmap(size,size,1,1,zeros.data());
        HICON icon=nullptr;
        if(mask){
            ICONINFO ii{};ii.fIcon=TRUE;ii.hbmMask=mask;ii.hbmColor=rgba;
            icon=CreateIconIndirect(&ii);DeleteObject(mask);
        }
        DeleteObject(rgba);
        return icon;
    }
    static THUMBBUTTON button(UINT id,HICON icon,const wchar_t* tip,bool enabled) {
        THUMBBUTTON item{};
        item.dwMask=THB_ICON|THB_TOOLTIP|THB_FLAGS;item.iId=id;item.hIcon=icon;
        lstrcpynW(item.szTip,tip,static_cast<int>(sizeof(item.szTip)/sizeof(*item.szTip)));
        item.dwFlags=enabled?THBF_ENABLED:THBF_DISABLED;
        return item;
    }
    void refresh() {
        if(!owner_||!created_||(installed_&&desired_==sent_))return;
        const auto now=GetTickCount64();
        if(now<retryAt_)return;
        for(unsigned i=0;i<icons_.size();++i){
            if(!icons_[i])icons_[i]=iconFor(i);
            if(!icons_[i]){retryAt_=now+1000;return;}
        }
        if(!shell_){
            // Avoid a linker dependency on uuid.lib's CLSID_TaskbarList.
            static constexpr CLSID taskbarId{0x56fdf344,0xfd6d,0x11d0,{0x95,0x8a,0x00,0x60,0x97,0xc9,0xa0,0x90}};
            if(FAILED(CoCreateInstance(taskbarId,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(shell_.GetAddressOf())))
                ||FAILED(shell_->HrInit())){
                shell_.Reset();retryAt_=now+1000;return;
            }
        }
        std::array<THUMBBUTTON,3> buttons{
            button(PreviousId,icons_[0],L"上一首",desired_.previous),
            button(ToggleId,icons_[desired_.playing?2:1],desired_.playing?L"暂停":L"播放",desired_.toggle),
            button(NextId,icons_[3],L"下一首",desired_.next)
        };
        const auto count=static_cast<UINT>(buttons.size());
        const HRESULT hr=installed_?shell_->ThumbBarUpdateButtons(owner_,count,buttons.data())
                                    :shell_->ThumbBarAddButtons(owner_,count,buttons.data());
        if(FAILED(hr)){
            // Explorer can disappear between updates; the next
            // TaskbarButtonCreated permits a fresh add for the new button.
            shell_.Reset();retryAt_=now+1000;return;
        }
        installed_=true;sent_=desired_;retryAt_=0;
    }
};
static_assert(TaskbarMedia::offlineTest());

} // namespace music

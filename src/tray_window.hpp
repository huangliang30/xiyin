#pragma once

#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <functional>

namespace music {

// The notification area is an independent entry point while the app runs.
// The close preference only controls what the window's X button does.
struct TrayWindowApi {
    decltype(&Shell_NotifyIconW) notify=&Shell_NotifyIconW;
    decltype(&TrackPopupMenuEx) menu=&TrackPopupMenuEx;
};

class TrayWindow {
    enum : UINT { IconId=1, Callback=WM_APP+0x56, RestoreItem=1, ExitItem=2, HideItem=3 };
    static constexpr UINT_PTR RetryTimer=0xca52;
    static constexpr int MaxRetries=12;
    HWND hwnd_=nullptr;
    HICON icon_=nullptr; // Owned by the application's window class.
    UINT taskbarCreated_=0;
    bool enabled_=false,hidden_=false,added_=false,version4_=false;
    bool showingMenu_=false;
    int retries_=0;
    TrayWindowApi api_;
    std::function<void(POINT)> onContextMenu_;
    std::function<void()> onDismissMenu_;

    NOTIFYICONDATAW data() const {
        NOTIFYICONDATAW n{};
        n.cbSize=sizeof(n);n.hWnd=hwnd_;n.uID=IconId;
        return n;
    }
    bool registerIcon() {
        if(added_)return true;
        auto n=data();
        n.uFlags=NIF_MESSAGE|NIF_ICON|NIF_TIP|NIF_SHOWTIP;
        n.uCallbackMessage=Callback;
        n.hIcon=icon_?icon_:LoadIconW(nullptr,IDI_APPLICATION);
        if(!n.hIcon)return false;
        lstrcpynW(n.szTip,L"戏音",int(sizeof(n.szTip)/sizeof(n.szTip[0])));
        if(!api_.notify(NIM_ADD,&n))return false;
        added_=true;
        n.uVersion=NOTIFYICON_VERSION_4;
        version4_=api_.notify(NIM_SETVERSION,&n)!=FALSE;
        return true;
    }
    void cancelRetry(){
        if(retries_&&hwnd_)KillTimer(hwnd_,RetryTimer);
        retries_=0;
    }
    void removeIcon(){
        cancelRetry();
        if(added_){
            auto n=data();api_.notify(NIM_DELETE,&n);
            added_=false;
        }
        version4_=false;
    }
    void recoverIcon(){
        if(retries_>0&&--retries_==0)KillTimer(hwnd_,RetryTimer);
        if(registerIcon()){cancelRetry();return;}
        if(!retries_&&hidden_)restore();
    }
    void explorerRestarted(){
        added_=version4_=false;
        cancelRetry();
        if(registerIcon())return;
        if(SetTimer(hwnd_,RetryTimer,250,nullptr))retries_=MaxRetries;
        else if(hidden_)restore();
    }
    void restore(){
        if(!hwnd_)return;
        hidden_=false;
        ShowWindow(hwnd_,IsIconic(hwnd_)?SW_RESTORE:SW_SHOW);
        if(!SetForegroundWindow(hwnd_)){
            FLASHWINFO flash{sizeof(flash),hwnd_,FLASHW_TRAY,2,0};
            FlashWindowEx(&flash);
        }
    }
    bool hideToTray(){
        if(hidden_)return true;
        // Never hide if Explorer did not confirm adding the recovery icon:
        // let WM_CLOSE perform the exact same normal teardown as before.
        if(!registerIcon())return false;
        hidden_=true;
        ShowWindow(hwnd_,SW_HIDE);
        if(IsWindowVisible(hwnd_)){hidden_=false;return false;}
        return true;
    }
    void showMenu(POINT point){
        if(!added_||showingMenu_)return;
        if(onContextMenu_){
            onContextMenu_(point);
            return;
        }
        HMENU menu=CreatePopupMenu();
        if(!menu){restore();return;}
        if(!AppendMenuW(menu,MF_STRING,RestoreItem,L"打开 戏音") ||
           (!hidden_&&!AppendMenuW(menu,MF_STRING,HideItem,L"收起到系统托盘")) ||
           !AppendMenuW(menu,MF_SEPARATOR,0,nullptr) ||
            !AppendMenuW(menu,MF_STRING,ExitItem,L"退出 戏音")){
            DestroyMenu(menu);restore();return;
        }
        SetMenuDefaultItem(menu,RestoreItem,FALSE);
        SetForegroundWindow(hwnd_); // Dismiss correctly when clicking away.
        showingMenu_=true;
        const auto selected=api_.menu(menu,TPM_RETURNCMD|TPM_NONOTIFY|TPM_RIGHTBUTTON,
            point.x,point.y,hwnd_,nullptr);
        showingMenu_=false;
        DestroyMenu(menu);
        if(!hwnd_)return;
        PostMessageW(hwnd_,WM_NULL,0,0); // Shell_NotifyIcon context-menu convention.
        if(selected==RestoreItem)restore();
        if(selected==HideItem)hideToTray();
        if(selected==ExitItem){
            hidden_=false;
            removeIcon();
            DestroyWindow(hwnd_); // WM_DESTROY -> existing app/worker teardown.
        }
    }
public:
    static constexpr UINT callbackMessage() {return Callback;}
    explicit TrayWindow(TrayWindowApi api={}) : api_(api) {}
    ~TrayWindow(){if(hwnd_)removeIcon();}
    TrayWindow(const TrayWindow&)=delete;
    TrayWindow& operator=(const TrayWindow&)=delete;

    void bind(HWND hwnd,HICON icon,bool optIn){
        hwnd_=hwnd;icon_=icon;enabled_=optIn;
        taskbarCreated_=RegisterWindowMessageW(L"TaskbarCreated");
        explorerRestarted();
    }
    void enabled(bool on){enabled_=on;}
    bool hidden() const{return hidden_;}
    void setContextMenuHandler(std::function<void(POINT)> handler, std::function<void()> dismiss = {}) {
        onContextMenu_ = std::move(handler);
        onDismissMenu_ = std::move(dismiss);
    }
    void restoreWindow() { restore(); }
    bool hideToTrayWindow() { return hideToTray(); }
    void exitApp() {
        if(!hwnd_)return;
        hidden_=false;
        removeIcon();
        DestroyWindow(hwnd_);
    }

    bool message(HWND hwnd,UINT msg,WPARAM w,LPARAM l){
        if(hwnd!=hwnd_)return false;
        if(taskbarCreated_&&msg==taskbarCreated_){
            explorerRestarted();
            return false; // ITaskbarList and the rest of the app need it too.
        }
        if(msg==WM_CLOSE)return enabled_&&hideToTray();
        if(msg==WM_DESTROY || msg==WM_NCDESTROY){
            removeIcon();hidden_=false;hwnd_=nullptr;return false;
        }
        if(msg==WM_ENDSESSION && w){removeIcon();return false;}
        if(msg==WM_TIMER&&w==RetryTimer){
            if(retries_)recoverIcon();
            return true;
        }
        if(msg!=Callback)return false;
        if(!added_)return true;
        const auto event=version4_?LOWORD(l):UINT(l);
        const auto id=version4_?HIWORD(l):UINT(w);
        if(id!=IconId)return true;
        if(event==NIN_SELECT||event==NIN_KEYSELECT||(!version4_&&event==WM_LBUTTONUP)){
            if(onDismissMenu_)onDismissMenu_();
            restore();return true;
        }
        if(event==WM_CONTEXTMENU||(!version4_&&event==WM_RBUTTONUP)){
            POINT point{GET_X_LPARAM(w),GET_Y_LPARAM(w)};
            if(!version4_||(point.x==-1&&point.y==-1))GetCursorPos(&point);
            showMenu(point);
        }
        return true;
    }
};

} // namespace music

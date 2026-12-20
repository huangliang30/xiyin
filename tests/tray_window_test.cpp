#include "tray_window.hpp"
#include <cstdio>

namespace {
int additions=0, removals=0, destroyed=0, selected=0, items=0;
bool shellReady=true;
BOOL WINAPI notify(DWORD message, PNOTIFYICONDATAW) {
    if(message==NIM_ADD){++additions;return shellReady;}
    if(message==NIM_DELETE)++removals;
    return TRUE;
}
BOOL WINAPI menu(HMENU m, UINT, int, int, HWND, LPTPMPARAMS) {
    items=GetMenuItemCount(m);
    return selected;
}
music::TrayWindow tray({notify,menu});
LRESULT CALLBACK wnd(HWND h,UINT m,WPARAM w,LPARAM l) {
    if(tray.message(h,m,w,l))return 0;
    if(m==WM_DESTROY){++destroyed;return 0;}
    return DefWindowProcW(h,m,w,l);
}
void context(HWND h,int choice){
    selected=choice;
    SendMessageW(h,tray.callbackMessage(),0,MAKELPARAM(WM_CONTEXTMENU,1));
}
}
#define REQUIRE(x) do{if(!(x)){std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);return __LINE__;}}while(0)
int main(){
    WNDCLASSW wc{};wc.hInstance=GetModuleHandleW(nullptr);
    wc.lpfnWndProc=wnd;wc.lpszClassName=L"NeteaseMusicTrayRegression";
    REQUIRE(RegisterClassW(&wc));
    auto window=[&]{
        HWND h=CreateWindowExW(WS_EX_NOACTIVATE|WS_EX_TOOLWINDOW,wc.lpszClassName,L"",
            WS_POPUP,-32000,-32000,8,8,nullptr,nullptr,wc.hInstance,nullptr);
        if(h)ShowWindow(h,SW_SHOWNOACTIVATE);
        return h;
    };
    HWND h=window(); REQUIRE(h);
    tray.bind(h,nullptr,false);
    REQUIRE(additions==1 && !tray.hidden() && IsWindowVisible(h));
    context(h,3);
    REQUIRE(items==4 && tray.hidden() && !IsWindowVisible(h) && removals==0);
    context(h,1);
    REQUIRE(items==3 && !tray.hidden() && IsWindowVisible(h) && removals==0);
    SendMessageW(h,RegisterWindowMessageW(L"TaskbarCreated"),0,0);
    REQUIRE(additions==2 && IsWindowVisible(h));
    context(h,2);
    REQUIRE(destroyed==1 && removals==1);
    h=window(); REQUIRE(h);
    tray.bind(h,nullptr,true);
    SendMessageW(h,WM_CLOSE,0,0);
    REQUIRE(tray.hidden()&&!IsWindowVisible(h)&&destroyed==1);
    SendMessageW(h,tray.callbackMessage(),0,MAKELPARAM(NIN_KEYSELECT,1));
    REQUIRE(!tray.hidden()&&IsWindowVisible(h)&&removals==1);
    tray.enabled(false);
    SendMessageW(h,WM_CLOSE,0,0);
    REQUIRE(destroyed==2 && removals==2);
    h=window(); REQUIRE(h);
    shellReady=false;
    tray.bind(h,nullptr,true);
    REQUIRE(IsWindowVisible(h));
    SendMessageW(h,WM_CLOSE,0,0);
    REQUIRE(destroyed==3 && removals==2);
    shellReady=true;
    h=window(); REQUIRE(h);
    int customCalls=0;
    tray.setContextMenuHandler([&](POINT){++customCalls;});
    tray.bind(h,nullptr,true);
    SendMessageW(h,tray.callbackMessage(),0,MAKELPARAM(WM_CONTEXTMENU,1));
    REQUIRE(customCalls==1 && IsWindowVisible(h));
    tray.exitApp();
    REQUIRE(destroyed==4);
}


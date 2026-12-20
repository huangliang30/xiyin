#pragma once
#include <windows.h>
#include <windowsx.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

namespace music::chrome {
struct Rect {float x,y,w,h;};
struct Chrome {
    bool enabled=true, modal=false, capture=false;
    float scale=1.f;
    int pressed=-1;
    std::vector<Rect> interactive;
    static constexpr int hits[3]{HTMINBUTTON,HTMAXBUTTON,HTCLOSE};
    static constexpr float width=46.f,height=45.f;
    float dpi(HWND window) const {return capture?scale:float(std::max(96u,GetDpiForWindow(window)))/96.f;}
    int caption(HWND window,POINT p) const {
        RECT r{};GetClientRect(window,&r);
        const float z=dpi(window),right=float(r.right), dx=right-float(p.x);
        if(p.x<0||p.y<0||float(p.x)>=right||float(p.y)>=height*z||dx>3*width*z)return -1;
        return std::clamp(2-int(dx/(width*z)),0,2);
    }
    int hit(HWND window,POINT p) const {
        RECT r{};GetClientRect(window,&r);
        if(p.x<0||p.y<0||p.x>=r.right||p.y>=r.bottom)return HTNOWHERE;
        const auto z=dpi(window);
        if(!IsZoomed(window)){
            UINT d=UINT(std::lround(z*96.f));int pad=GetSystemMetricsForDpi(SM_CXPADDEDBORDER,d);
            int x=GetSystemMetricsForDpi(SM_CXSIZEFRAME,d)+pad,y=GetSystemMetricsForDpi(SM_CYSIZEFRAME,d)+pad;
            bool left=p.x<x,right=p.x>=r.right-x,top=p.y<y,bottom=p.y>=r.bottom-y;
            if(top)return left?HTTOPLEFT:right?HTTOPRIGHT:HTTOP;
            if(bottom)return left?HTBOTTOMLEFT:right?HTBOTTOMRIGHT:HTBOTTOM;
            if(left||right)return left?HTLEFT:HTRIGHT;
        }
        if(int n=caption(window,p);n>=0)return hits[n];
        float x=float(p.x)/z,y=float(p.y)/z;
        if(modal||y>=height)return HTCLIENT;
        for(const auto& area:interactive)if(x>=area.x&&x<area.x+area.w&&y>=area.y&&y<area.y+area.h)return HTCLIENT;
        return HTCAPTION;
    }
    bool message(HWND window,UINT msg,WPARAM w,LPARAM l,LRESULT& out){
        if(!enabled)return false;
        out=0;
        if(msg==WM_NCCALCSIZE||msg==WM_NCPAINT)return true;
        if(msg==WM_NCACTIVATE){out=DefWindowProcW(window,msg,w,-1);return true;}
        if(msg==WM_NCHITTEST){POINT p{GET_X_LPARAM(l),GET_Y_LPARAM(l)};ScreenToClient(window,&p);out=hit(window,p);return true;}
        if(msg==WM_NCLBUTTONDOWN||msg==WM_NCLBUTTONDBLCLK){
            for(int i=0;i<3;++i)if(w==static_cast<WPARAM>(hits[i])){pressed=i;SetCapture(window);return true;}
        }
        if((msg==WM_LBUTTONUP||msg==WM_NCLBUTTONUP)&&pressed>=0){
            const int n=pressed;pressed=-1;POINT p{};GetCursorPos(&p);ScreenToClient(window,&p);
            if(GetCapture()==window)ReleaseCapture();
            if(n==caption(window,p))PostMessageW(window,WM_SYSCOMMAND,n==0?SC_MINIMIZE:n==1?(IsZoomed(window)?SC_RESTORE:SC_MAXIMIZE):SC_CLOSE,0);
            return true;
        }
        if(msg==WM_CAPTURECHANGED||msg==WM_CANCELMODE){
            pressed=-1;if(msg==WM_CANCELMODE&&GetCapture()==window)ReleaseCapture();
        }
        if(msg==WM_GETMINMAXINFO&&!capture){
            DefWindowProcW(window,msg,w,l);auto* a=reinterpret_cast<MINMAXINFO*>(l);
            MONITORINFO mi{sizeof(mi)};
            if(GetMonitorInfoW(MonitorFromWindow(window,MONITOR_DEFAULTTONEAREST),&mi)){
                a->ptMaxPosition={mi.rcWork.left-mi.rcMonitor.left,mi.rcWork.top-mi.rcMonitor.top};
                a->ptMaxSize={mi.rcWork.right-mi.rcWork.left,mi.rcWork.bottom-mi.rcWork.top};
            }
            const auto z=dpi(window);a->ptMinTrackSize={LONG(640*z),LONG(460*z)};return true;
        }
        return false;
    }
};
}


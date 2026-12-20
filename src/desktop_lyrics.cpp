#include "desktop_lyrics.hpp"
#include "app_settings.hpp"

#include <windowsx.h>
#include <objidl.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cwchar>
#include <string_view>
#include <shellapi.h>
#include <shellscalingapi.h>
namespace Gdiplus { using std::min; using std::max; }
#include <gdiplus.h>

#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "shcore.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "advapi32.lib")

namespace music {
namespace {
using namespace Gdiplus;
constexpr wchar_t windowClass[] = L"NeteaseMusic.DesktopLyrics.1";
constexpr wchar_t prefKey[] = L"Software\\NeteaseMusic\\DesktopLyrics";
constexpr LONG style = WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE;
constexpr int lockButton = 3, closeButton = 4;
constexpr DWORD basis = 10000;

std::wstring lineText(std::string_view text) {
    if (text.empty() || text.size()>65536) return {};
    std::wstring s(text.size(), L'\0');
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
        int(text.size()), s.data(), int(s.size()));
    s.resize(count);
    for (auto& c:s) if (c < L' ') c = L' ';
    const auto begin = s.find_first_not_of(L" \u3000");
    if (begin==s.npos) return {};
    s=s.substr(begin, s.find_last_not_of(L" \u3000")-begin+1);
    if (s.size()>256) {
        s.resize(255);
        if (IS_HIGH_SURROGATE(s.back())) s.pop_back();
        s.push_back(L'…');
    }
    return s;
}

struct Anchor {
    DWORD x = basis/2, y = basis, font = 30;
    wchar_t display[CCHDEVICENAME]{};

    void load() {
        auto get = [&](const wchar_t* name, DWORD& value) {
            DWORD n=sizeof(DWORD), number=0;
            if (RegGetValueW(HKEY_CURRENT_USER,prefKey,name,RRF_RT_REG_DWORD,
                             nullptr,&number,&n)==ERROR_SUCCESS) value=number;
        };
        get(L"X",x); get(L"Y",y); get(L"Size",font);
        x=std::min(x,basis); y=std::min(y,basis); font=std::clamp<DWORD>(font,20,50);
        DWORD n=sizeof(display);
        if (RegGetValueW(HKEY_CURRENT_USER,prefKey,L"Monitor",RRF_RT_REG_SZ,nullptr,
                         display,&n)!=ERROR_SUCCESS) display[0]=0;
        display[CCHDEVICENAME-1]=0;
    }

    void save() const {
        HKEY key{};
        if (RegCreateKeyExW(HKEY_CURRENT_USER,prefKey,0,nullptr,0,KEY_SET_VALUE,
                            nullptr,&key,nullptr)!=ERROR_SUCCESS) return;
        auto put=[&](const wchar_t* name,DWORD value) {
            RegSetValueExW(key,name,0,REG_DWORD,reinterpret_cast<const BYTE*>(&value),sizeof(value));
        };
        put(L"X",x); put(L"Y",y); put(L"Size",font);
        RegSetValueExW(key,L"Monitor",0,REG_SZ,reinterpret_cast<const BYTE*>(display),
                       DWORD((wcslen(display)+1)*sizeof(wchar_t)));
        RegCloseKey(key);
    }

    HMONITOR monitor(HWND hint) const {
        struct Search { const wchar_t* device; HMONITOR found; } query{display,nullptr};
        if (*display) EnumDisplayMonitors(nullptr,nullptr,[](HMONITOR id,HDC,LPRECT,LPARAM data)->BOOL {
            auto& q=*reinterpret_cast<Search*>(data);
            MONITORINFOEXW mi{}; mi.cbSize=sizeof(mi);
            if (GetMonitorInfoW(id,&mi) && !lstrcmpiW(mi.szDevice,q.device)) {
                q.found=id;
                return FALSE;
            }
            return TRUE;
        },reinterpret_cast<LPARAM>(&query));
        return query.found ? query.found : MonitorFromWindow(hint,MONITOR_DEFAULTTONEAREST);
    }
};

struct Surface {
    HDC dc{};
    HBITMAP bitmap{};
    HGDIOBJ old{};
    BYTE* pixels{};
    int w{}, h{};
    Surface(int width,int height):w(width),h(height) {
        BITMAPINFO bi{};
        auto& b=bi.bmiHeader;
        b.biSize=sizeof(b); b.biWidth=w; b.biHeight=-h; b.biPlanes=1;
        b.biBitCount=32; b.biCompression=BI_RGB;
        dc=CreateCompatibleDC(nullptr);
        if (!dc) return;
        void* data{};
        bitmap=CreateDIBSection(dc,&bi,DIB_RGB_COLORS,&data,nullptr,0);
        if (!bitmap) return;
        old=SelectObject(dc,bitmap);
        if (old && old!=HGDI_ERROR) pixels=static_cast<BYTE*>(data);
    }
    Surface(const Surface&)=delete;
    Surface& operator=(const Surface&)=delete;
    ~Surface() {
        if (old && old!=HGDI_ERROR) SelectObject(dc,old);
        if (bitmap) DeleteObject(bitmap);
        if (dc) DeleteDC(dc);
    }
};

void roundPanel(Graphics& g, const RectF& r, float radius, Color fill) {
    float d=std::min({radius*2,r.Width,r.Height});
    GraphicsPath path;
    path.AddArc(r.X,r.Y,d,d,180.f,90.f);
    path.AddArc(r.GetRight()-d,r.Y,d,d,270.f,90.f);
    path.AddArc(r.GetRight()-d,r.GetBottom()-d,d,d,0.f,90.f);
    path.AddArc(r.X,r.GetBottom()-d,d,d,90.f,90.f);
    path.CloseFigure();
    SolidBrush color(fill);
    g.FillPath(&color,&path);
}

void glyph(Graphics& g, const FontFamily* family, const std::wstring& value, float y,
           float size, int weight, float width, float scale, Color color, bool outline=true) {
    if (value.empty()) return;
    StringFormat fmt;
    fmt.SetFormatFlags(StringFormatFlagsNoWrap);
    fmt.SetTrimming(StringTrimmingEllipsisCharacter);
    fmt.SetAlignment(StringAlignmentCenter);
    fmt.SetLineAlignment(StringAlignmentCenter);
    GraphicsPath text;
    const RectF box(0,y-size,width,size*2);
    if (text.AddString(value.c_str(),int(value.size()),family,weight,size,box,&fmt)!=Ok) return;
    RectF ink;
    if (text.GetBounds(&ink)!=Ok || ink.Width<=0) return;
    Matrix place;
    place.Translate((width-ink.Width)*.5f-ink.X,y-ink.Y-ink.Height*.5f);
    text.Transform(&place);
    if (outline) {
        Pen soft(Color(68,3,7,15),5.25f*scale), edge(Color(225,10,13,21),2.75f*scale);
        soft.SetLineJoin(LineJoinRound); edge.SetLineJoin(LineJoinRound);
        g.DrawPath(&soft,&text);
        g.DrawPath(&edge,&text);
    }
    SolidBrush fill(color);
    g.FillPath(&fill,&text);
}

struct Metrics {
    float z = 1;
    int w{},h{},font=30;
    RECT work{};
    int px(float n) const { return int(std::lround(n*z)); }
    int bodyY() const { return px(42); }
    int toolbarX() const { return w/2-px(85); }
    int buttonAt(POINT p) const {
        if (p.y<px(4)||p.y>=px(38)||p.x<toolbarX()||p.x>=toolbarX()+px(170)) return -1;
        return std::clamp(int((p.x-toolbarX())/(34.f*z)),0,4);
    }
    int maxX() const {return std::max(0,int(work.right-work.left)-w);}
    int maxY() const {return std::max(0,int(work.bottom-work.top)-h-px(12));}
    POINT clamp(POINT p) const {
        return {std::clamp(p.x,work.left,work.left+maxX()),
                std::clamp(p.y,work.top,work.top+maxY())};
    }
};

void toolbar(Graphics& g,const Metrics& m,int hot) {
    const float z=m.z;
    const float x=float(m.toolbarX()), y=21.f*z;
    roundPanel(g,RectF(x,4*z,170*z,34*z),17*z,Color(224,23,26,36));
    Pen p(Color(245,244,247,254),1.7f*z);
    p.SetStartCap(LineCapRound);p.SetEndCap(LineCapRound);
    SolidBrush dots(Color(230,186,193,213));
    for(int i=0;i<5;++i) {
        const float cx=x+(17+34*i)*z;
        if (hot==i) roundPanel(g,RectF(cx-14*z,y-14*z,28*z,28*z),14*z,
            i==closeButton ? Color(214,202,53,78) : Color(50,255,255,255));
        auto stroke=[&](float a,float b,float c,float d){g.DrawLine(&p,cx+a*z,y+b*z,cx+c*z,y+d*z);};
        if (i==0) {
            for (int col=-1;col<=1;col+=2) for(int row=-1;row<=1;++row)
                g.FillEllipse(&dots,cx+(col*2.5f-1.f)*z,y+(row*4.5f-1.f)*z,2.3f*z,2.3f*z);
        } else if (i==1||i==2) {
            stroke(-5,0,5,0); if(i==2) stroke(0,-5,0,5);
        } else if (i==lockButton) {
            g.DrawArc(&p,RectF(cx-4*z,y-7*z,8*z,10*z),180.f,180.f);
            stroke(-4,-2,-4,-1);stroke(4,-2,4,-1);
            g.DrawRectangle(&p,cx-6*z,y-z,12*z,8*z);
            stroke(0,2,0,4);
        } else {
            stroke(-4,-4,4,4); stroke(-4,4,4,-4);
        }
    }
}
} // namespace

struct DesktopLyrics::Impl {
    HWND hint{}, window{};
    ULONG_PTR gdip{};
    DesktopLyricFrame frame;
    DesktopLyricAction action = DesktopLyricAction::None;
    Anchor anchor;
    Metrics layout;
    std::wstring current,next;
    bool testing=false, initialized=false, hover=false, drag=false;
    bool relayout=false, repaint=false, highContrast=false, suppressed=false;
    int hot=-1, pressed=-1;
    POINT grab{}, pos{};
    ULONGLONG nextCheck=0;

    explicit Impl(HWND owner):hint(owner) {}
    ~Impl() {
        destroy();
        if (gdip) GdiplusShutdown(gdip);
    }

    void destroy() {
        if (window) DestroyWindow(window);
        hover=drag=false;hot=pressed=-1;
    }
    bool init() {
        if (initialized) return true;
        GdiplusStartupInput in;
        if (GdiplusStartup(&gdip,&in,nullptr)!=Ok) return false;
        WNDCLASSEXW c{};c.cbSize=sizeof(c);c.hInstance=GetModuleHandleW(nullptr);
        c.lpfnWndProc=proc;c.lpszClassName=windowClass;
        if (!RegisterClassExW(&c) && GetLastError()!=ERROR_CLASS_ALREADY_EXISTS) {
            GdiplusShutdown(gdip); gdip=0;return false;
        }
        if (!testing) anchor.load();
        initialized=true;
        return true;
    }

    void place(HMONITOR monitor) {
        MONITORINFOEXW mi{};mi.cbSize=sizeof(mi);
        if(!GetMonitorInfoW(monitor,&mi)) return;
        UINT dpiX=96,dpiY=96;
        if(FAILED(GetDpiForMonitor(monitor,MDT_EFFECTIVE_DPI,&dpiX,&dpiY))) dpiX=96;
        layout.z=std::clamp(dpiX/96.f,1.f,5.f);
        layout.work=mi.rcWork;
        layout.font=std::clamp(int(anchor.font)*int(std::clamp(frame.fontPercent,75u,175u))/100,15,88);
        const int sw=int(mi.rcWork.right-mi.rcWork.left), sh=int(mi.rcWork.bottom-mi.rcWork.top);
        layout.w=std::clamp(sw-layout.px(36),1,layout.px(960));
        layout.h=std::clamp(layout.bodyY()+layout.px((next.empty()?1.35f:2.25f)*layout.font+20.f),1,sh);
        pos={mi.rcWork.left+MulDiv(int(anchor.x),layout.maxX(),basis),
             mi.rcWork.top+MulDiv(int(anchor.y),layout.maxY(),basis)};
        HIGHCONTRASTW hc{};hc.cbSize=sizeof(hc);
        highContrast=!testing && SystemParametersInfoW(SPI_GETHIGHCONTRAST,sizeof(hc),&hc,0)
                     && (hc.dwFlags&HCF_HIGHCONTRASTON);
        relayout=false; repaint=true;
    }
    void remember(HMONITOR monitor) {
        MONITORINFOEXW mi{};mi.cbSize=sizeof(mi);
        if(GetMonitorInfoW(monitor,&mi)) wcscpy_s(anchor.display,mi.szDevice);
        anchor.x=layout.maxX() ? DWORD(MulDiv(pos.x-layout.work.left,basis,layout.maxX())) : basis/2;
        anchor.y=layout.maxY() ? DWORD(MulDiv(pos.y-layout.work.top,basis,layout.maxY())) : basis;
        if (!testing) anchor.save();
    }

    bool paint(const wchar_t* png=nullptr) {
        if(!window || layout.w<1 || layout.h<1) return false;
        Surface surface(layout.w,layout.h);
        if(!surface.pixels)return false;
        Bitmap image(layout.w,layout.h,layout.w*4,PixelFormat32bppPARGB,surface.pixels);
        if (image.GetLastStatus()!=Ok)return false;
        {
            Graphics g(&image);g.Clear(Color(0,0,0,0));
            g.SetSmoothingMode(SmoothingModeAntiAlias);
            g.SetPixelOffsetMode(PixelOffsetModeHighQuality);
            const float z=layout.z, width=float(layout.w);
            const float top=float(layout.bodyY()), mainSize=layout.font*z;
            const float center=top+mainSize*.68f+9*z;
            const auto* defaultName=fontFamilies[std::min<std::size_t>(frame.fontFamily,fontFamilies.size()-1)];
            FontFamily chosen(frame.systemFontFamily.empty()?defaultName:frame.systemFontFamily.c_str());
            FontFamily defaultFont(defaultName);
            auto* font=chosen.GetLastStatus()==Ok?&chosen:defaultFont.GetLastStatus()==Ok?&defaultFont:FontFamily::GenericSansSerif();
            const bool panel=(!frame.locked&&hover)||highContrast;
            // One unit of alpha keeps the text gaps draggable but the
            // surrounding transparent desktop remains clickable.
            if(panel||!frame.locked) {
                auto color=highContrast ? Color(236,0,0,0) :
                    panel ? Color(145,15,18,28) : Color(1,0,0,0);
                roundPanel(g,RectF(0,top,width,layout.h-top),16*z,color);
            }
            if(!frame.locked && hover) {
                roundPanel(g,RectF(float(layout.toolbarX()),20*z,170*z,25*z),3*z,Color(1,0,0,0));
                toolbar(g,layout,hot);
            }
            const auto channel=[&](unsigned shift) {
                return BYTE(88u+(((frame.accentRgb>>shift)&255u)*167u)/255u);
            };
            const auto ink=frame.playing&&!highContrast ?
                Color(255,channel(16),channel(8),channel(0)) : Color(255,254,254,255);
            glyph(g,font,current,center,mainSize,FontStyleBold,width,z,ink);
            if(!next.empty()) glyph(g,font,next,center+mainSize*1.11f,
                                  mainSize*.69f,FontStyleRegular,width,z,Color(255,235,238,248));
            g.Flush(FlushIntentionSync);
        }
        if(testing) {
            size_t ink=0;
            for(int i=0;i<layout.w*layout.h;++i) if(surface.pixels[4*i+3]>242) ++ink;
            if(ink<120 || surface.pixels[3]!=0) return false;
            if(png) {
                constexpr CLSID pngEncoder={0x557cf406,0x1a04,0x11d3,{0x9a,0x73,0,0,0xf8,0x1e,0xf3,0x2e}};
                if(image.Save(png,&pngEncoder,nullptr)!=Ok)return false;
            }
        }
        POINT zero{};SIZE size{layout.w,layout.h};
        BLENDFUNCTION blend{AC_SRC_OVER,0,255,AC_SRC_ALPHA};
        const BOOL ok=UpdateLayeredWindow(window,nullptr,&pos,&size,surface.dc,&zero,0,&blend,ULW_ALPHA);
        repaint=!ok;
        return ok!=FALSE;
    }

    void lock(bool locked) {
        if (GetCapture()==window) ReleaseCapture();
        drag=hover=false;hot=pressed=-1;
        auto currentStyle=GetWindowLongPtrW(window,GWL_EXSTYLE);
        auto newStyle=locked?currentStyle|WS_EX_TRANSPARENT:currentStyle&~LONG_PTR(WS_EX_TRANSPARENT);
        if(newStyle!=currentStyle) {
            SetWindowLongPtrW(window,GWL_EXSTYLE,newStyle);
            SetWindowPos(window,HWND_TOPMOST,0,0,0,0,
                SWP_NOSIZE|SWP_NOMOVE|SWP_NOACTIVATE|SWP_FRAMECHANGED);
        }
        repaint=true;
    }

    void sync(const DesktopLyricFrame& f) {
        if(!f.enabled || f.current.empty()) { destroy();return; }
        if (!init())return;
        if (!testing && GetTickCount64()>=nextCheck) {
            nextCheck=GetTickCount64()+1000;
            QUERY_USER_NOTIFICATION_STATE state{};
            suppressed=SUCCEEDED(SHQueryUserNotificationState(&state)) &&
                (state==QUNS_RUNNING_D3D_FULL_SCREEN || state==QUNS_PRESENTATION_MODE);
        }
        if (suppressed) { if(window&&IsWindowVisible(window))ShowWindow(window,SW_HIDE);return; }
        bool lockChanged=frame.locked!=f.locked;
        if(!window || f!=frame) {
            auto a=lineText(f.current),b=lineText(f.next);
            if (a.empty()) {destroy();return;}
            relayout=relayout || !window || next.empty()!=b.empty();
            current=std::move(a);next=std::move(b);frame=f;repaint=true;
        }
        if(relayout && !drag) place(anchor.monitor(hint));
        if(!window) {
            window=CreateWindowExW(style|(f.locked?WS_EX_TRANSPARENT:0),windowClass,L"戏音 · 桌面歌词",
                WS_POPUP,pos.x,pos.y,layout.w,layout.h,nullptr,nullptr,GetModuleHandleW(nullptr),this);
            if(!window)return;
        }
        if(lockChanged)lock(f.locked);
        if(repaint&&!paint()){destroy();return;}
        if(!testing&&!IsWindowVisible(window))ShowWindow(window,SW_SHOWNOACTIVATE);
    }

    void finishDrag() {
        if(drag) {
            drag=false;
            const auto monitor=MonitorFromWindow(window,MONITOR_DEFAULTTONEAREST);
            const auto before=pos;
            place(monitor);pos=layout.clamp(before);remember(monitor);
        }
        pressed=-1;
        if(GetCapture()==window)ReleaseCapture();
    }

    LRESULT message(UINT msg,WPARAM wp,LPARAM lp) {
        const POINT mouse{GET_X_LPARAM(lp),GET_Y_LPARAM(lp)};
        switch(msg) {
        case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
        case WM_NCHITTEST: {
            if(frame.locked)return HTTRANSPARENT;
            POINT p=mouse;ScreenToClient(window,&p);
            if(p.y>=layout.bodyY() || (hover && p.x>=layout.toolbarX()&&p.x<=layout.toolbarX()+layout.px(170)))return HTCLIENT;
            return HTTRANSPARENT;
        }
        case WM_ERASEBKGND:return 1;
        case WM_DISPLAYCHANGE:case WM_SETTINGCHANGE:case WM_DPICHANGED:relayout=true;return 0;
        case WM_CLOSE: action=DesktopLyricAction::Close;ShowWindow(window,SW_HIDE);return 0;
        case WM_MOUSEMOVE:
            if(frame.locked) return 0;
            if(drag) {
                POINT pt{};if(!GetCursorPos(&pt))return 0;
                pos={pt.x-grab.x,pt.y-grab.y};
                SetWindowPos(window,HWND_TOPMOST,pos.x,pos.y,0,0,SWP_NOSIZE|SWP_NOACTIVATE);
            } else {
                const int button=layout.buttonAt(mouse);
                if(!hover||hot!=button) {
                    if(!testing) {
                        TRACKMOUSEEVENT t{sizeof(t),TME_LEAVE,window,0};TrackMouseEvent(&t);
                    }
                    hover=true;hot=button;paint();
                }
            }
            return 0;
        case WM_SETCURSOR:
            SetCursor(LoadCursorW(nullptr,hot>0?IDC_HAND:IDC_SIZEALL));return TRUE;
        case WM_MOUSELEAVE:
            if(!drag && hover) {hover=false;hot=-1;paint();}return 0;
        case WM_LBUTTONDOWN:
            if(frame.locked)return 0;
            pressed=hover?layout.buttonAt(mouse):-1;
            drag=pressed<=0;
            grab=mouse;
            if(!testing)SetCapture(window);
            return 0;
        case WM_LBUTTONUP: {
            const int clicked=pressed;
            finishDrag();
            if(!frame.locked && clicked>0 && clicked==layout.buttonAt(mouse)) {
                if(clicked==closeButton){action=DesktopLyricAction::Close;ShowWindow(window,SW_HIDE);}
                else if(clicked==lockButton){action=DesktopLyricAction::Lock;frame.locked=true;lock(true);}
                else {
                    anchor.font=DWORD(std::clamp(int(anchor.font)+(clicked==1?-2:2),20,50));
                    if(!testing)anchor.save();
                    relayout=true;
                }
            }
            return 0;
        }
        case WM_CANCELMODE:case WM_CAPTURECHANGED:finishDrag();return 0;
        default:return DefWindowProcW(window,msg,wp,lp);
        }
    }

    static LRESULT CALLBACK proc(HWND hwnd,UINT msg,WPARAM wp,LPARAM lp) {
        auto* self=reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd,GWLP_USERDATA));
        if(msg==WM_NCCREATE) {
            self=static_cast<Impl*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            self->window=hwnd;
            SetWindowLongPtrW(hwnd,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(self));
        }
        if (msg==WM_NCDESTROY && self) {
            SetWindowLongPtrW(hwnd,GWLP_USERDATA,0);self->window=nullptr;
            return DefWindowProcW(hwnd,msg,wp,lp);
        }
        return self?self->message(msg,wp,lp):DefWindowProcW(hwnd,msg,wp,lp);
    }
};

DesktopLyrics::DesktopLyrics(HWND owner):impl_(std::make_unique<Impl>(owner)){}
DesktopLyrics::~DesktopLyrics()=default;
DesktopLyricAction DesktopLyrics::update(const DesktopLyricFrame& frame) {
    auto& p=*impl_;
    auto action=p.action;
    p.action=DesktopLyricAction::None;
    if(action==DesktopLyricAction::Close) p.destroy();
    else if(action==DesktopLyricAction::Lock) {
        auto locked=frame;locked.locked=true;p.sync(locked);
    } else p.sync(frame);
    return action;
}

bool DesktopLyricsOfflineTest(const wchar_t* pngPath) {
    DesktopLyrics layer(nullptr);
    auto& p=*layer.impl_;p.testing=true;
    DesktopLyricFrame f{"晚风经过安静的街道","Take the long way home",0xff7697,true,true,true};
    layer.update(f);
    auto w=p.window;
    if (!w || IsWindowVisible(w)||GetWindow(w,GW_OWNER) ||
        (GetWindowLongPtrW(w,GWL_EXSTYLE)&(style|WS_EX_TRANSPARENT))!=(style|WS_EX_TRANSPARENT) ||
        SendMessageW(w,WM_MOUSEACTIVATE,0,0)!=MA_NOACTIVATE ||
        SendMessageW(w,WM_NCHITTEST,0,0)!=HTTRANSPARENT || !p.paint(pngPath))return false;
    f.locked=false;
    layer.update(f);
    if(w!=p.window || (GetWindowLongPtrW(w,GWL_EXSTYLE)&WS_EX_TRANSPARENT))return false;
    auto click=[&](int i) {
        const auto where=MAKELPARAM(p.layout.toolbarX()+p.layout.px(float(i*34+17)),p.layout.px(21));
        SendMessageW(w,WM_MOUSEMOVE,0,where);
        SendMessageW(w,WM_LBUTTONDOWN,MK_LBUTTON,where);
        SendMessageW(w,WM_LBUTTONUP,0,where);
        return layer.update(f);
    };
    if(click(2)!=DesktopLyricAction::None || p.anchor.font!=32)return false;
    if(click(lockButton)!=DesktopLyricAction::Lock ||
       !(GetWindowLongPtrW(w,GWL_EXSTYLE)&WS_EX_TRANSPARENT))return false;
    layer.update(f);
    if(click(closeButton)!=DesktopLyricAction::Close || p.window)return false;
    f.playing=false;f.next.clear();layer.update(f);
    if(!p.window || IsWindowVisible(p.window))return false;
    f.current.clear();layer.update(f);
    return !p.window;
}
} // namespace music

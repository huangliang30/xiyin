#pragma once
#include "glass_profile.hpp"
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>

namespace music {
class GlassLab {
    enum {Part=11,Material,Save=14,Load,Startup,Reset,Close,Track=100,Edit=200};
    struct Control{HWND h;int x,y,w,height;};
    std::vector<Control> controls;
    std::array<HWND,FieldCount> labels{}, tracks{}, edits{};
    HWND window=nullptr, partBox=nullptr, materialBox=nullptr, status=nullptr, hint=nullptr;
    HFONT font=nullptr,heading=nullptr;
    size_t part=0;
    bool syncing=false;
    std::filesystem::path startup;
    inline static constexpr auto cls=L"NeteaseMusic.GlassLab";
    static int scaled(int v,UINT dpi){return MulDiv(v,static_cast<int>(dpi),96);}
    static LRESULT CALLBACK dispatch(HWND w,UINT m,WPARAM a,LPARAM b){
        auto* self=reinterpret_cast<GlassLab*>(GetWindowLongPtrW(w,GWLP_USERDATA));
        if(m==WM_NCCREATE){self=static_cast<GlassLab*>(reinterpret_cast<CREATESTRUCTW*>(b)->lpCreateParams);self->window=w;SetWindowLongPtrW(w,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(self));}
        return self?self->handle(w,m,a,b):DefWindowProcW(w,m,a,b);
    }
    HWND add(PCWSTR type,PCWSTR name,DWORD style,int id,int x,int y,int w,int h,DWORD ex=0){
        HWND c=CreateWindowExW(ex,type,name,WS_CHILD|WS_VISIBLE|style,0,0,1,1,window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),GetModuleHandleW(nullptr),nullptr);
        controls.push_back({c,x,y,w,h});return c;
    }
    void say(PCWSTR s){SetWindowTextW(status,s);}
    void layout(){
        const UINT dpi=GetDpiForWindow(window);
        auto f=CreateFontW(-scaled(16,dpi),0,0,0,FW_NORMAL,FALSE,FALSE,FALSE,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,L"Microsoft YaHei UI");
        auto h=CreateFontW(-scaled(22,dpi),0,0,0,FW_BOLD,FALSE,FALSE,FALSE,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,L"Microsoft YaHei UI");
        for(size_t i=0;i<controls.size();++i){
            const auto& c=controls[i];
            SendMessageW(c.h,WM_SETFONT,reinterpret_cast<WPARAM>(i==0?h:f),TRUE);
            MoveWindow(c.h,scaled(c.x,dpi),scaled(c.y,dpi),scaled(c.w,dpi),scaled(c.height,dpi),TRUE);
        }
        if(font)DeleteObject(font);if(heading)DeleteObject(heading);font=f;heading=h;
    }
    void make(){
        controls.clear();
        add(L"STATIC",L"玻璃调试",0,0,22,16,380,29);
        add(L"STATIC",L"选择一个组件，调节后在主窗口实时查看。",0,0,22,54,594,26);
        add(L"STATIC",L"组件",0,0,22,96,58,24);
        partBox=add(L"COMBOBOX",L"",WS_TABSTOP|WS_VSCROLL|CBS_DROPDOWNLIST,Part,86,91,519,288);
        for(const auto& c:glassComponents)SendMessageW(partBox,CB_ADDSTRING,0,reinterpret_cast<LPARAM>(c.name));
        add(L"STATIC",L"材质",0,0,22,135,60,24);
        materialBox=add(L"COMBOBOX",L"",WS_TABSTOP|CBS_DROPDOWNLIST,Material,86,130,178,182);
        for(auto c:{L"跟随全局",L"透明玻璃",L"彩色玻璃",L"亚克力",L"磨砂",L"纯色（无折射）"})
            SendMessageW(materialBox,CB_ADDSTRING,0,reinterpret_cast<LPARAM>(c));

        for(int i=0;i<FieldCount;++i){
            const int y=177+i*34;
            labels[i]=add(L"STATIC",glassSliders[i].name,0,0,22,y+6,160,23);
            tracks[i]=add(TRACKBAR_CLASSW,L"",WS_TABSTOP|TBS_NOTICKS|TBS_TOOLTIPS,Track+i,179,y,339,35);
            SendMessageW(tracks[i],TBM_SETRANGEMIN,FALSE,glassSliders[i].low);
            SendMessageW(tracks[i],TBM_SETRANGEMAX,FALSE,glassSliders[i].high);
            SendMessageW(tracks[i],TBM_SETPAGESIZE,0,10);
            edits[i]=add(L"EDIT",L"",WS_TABSTOP|ES_RIGHT|ES_AUTOHSCROLL,Edit+i,530,y+2,75,28,WS_EX_CLIENTEDGE);
            SendMessageW(edits[i],EM_SETLIMITTEXT,5,0);
        }
        hint=add(L"STATIC",L"",0,0,22,415,590,25);
        add(L"BUTTON",L"载入文件…",WS_TABSTOP,Load,22,449,103,34);
        add(L"BUTTON",L"另存为…",WS_TABSTOP,Save,133,449,103,34);
        add(L"BUTTON",L"设为启动默认",WS_TABSTOP,Startup,244,449,132,34);
        add(L"BUTTON",L"恢复本组件",WS_TABSTOP,Reset,384,449,112,34);
        add(L"BUTTON",L"关闭",WS_TABSTOP,Close,504,449,101,34);
        status=add(L"STATIC",L"未保存。F8 随时打开；右键组件可直接跳到对应设置。",SS_ENDELLIPSIS,0,22,496,584,28);
        layout();sync();
    }
    GlassProfiles::Values& values(){return profiles.themes[0][part];}
    bool isCover() const{return part==static_cast<size_t>(GlassRole::Cover);}
    bool available(int i){return (i!=OrbitPx||isCover())&&values()[MaterialMode]!=5;}
    void sync(){
        syncing=true;

        SendMessageW(partBox,CB_SETCURSEL,part,0);
        SendMessageW(materialBox,CB_SETCURSEL,static_cast<WPARAM>(values()[MaterialMode]),0);

        for(int i=0;i<FieldCount;++i){
            SendMessageW(tracks[i],TBM_SETPOS,TRUE,values()[i]);
            SetWindowTextW(edits[i],std::to_wstring(values()[i]).c_str());
            const bool show=i!=OrbitPx||isCover();
            ShowWindow(labels[i],show?SW_SHOWNOACTIVATE:SW_HIDE);
            ShowWindow(tracks[i],show?SW_SHOWNOACTIVATE:SW_HIDE);
            ShowWindow(edits[i],show?SW_SHOWNOACTIVATE:SW_HIDE);
            EnableWindow(tracks[i],available(i));
            EnableWindow(edits[i],available(i));
        }
        SetWindowTextW(hint,isCover()
            ?L"唱片左上和右下各有一个固定折射点，设为 0 可关闭。鼠标折射只在边缘生效。"
            :L"鼠标折射只在边缘生效。设为 0 可关闭，负数可反向。");
        syncing=false;
    }
    static std::filesystem::path pick(HWND w,bool save){
        wchar_t path[32768]{};
        if(save)wcscpy_s(path,L"戏音-Glass.cglass");
        OPENFILENAMEW o{};o.lStructSize=sizeof(o);o.hwndOwner=w;o.lpstrFile=path;o.nMaxFile=static_cast<DWORD>(std::size(path));
        o.lpstrFilter=L"戏音 玻璃参数 (*.cglass)\0*.cglass\0所有文件\0*.*\0";o.lpstrDefExt=L"cglass";
        o.Flags=OFN_NOCHANGEDIR|OFN_PATHMUSTEXIST|OFN_EXPLORER|(save?OFN_OVERWRITEPROMPT:OFN_FILEMUSTEXIST);
        if(save?GetSaveFileNameW(&o):GetOpenFileNameW(&o))return path;
        return {};
    }
    LRESULT handle(HWND w,UINT m,WPARAM a,LPARAM b){
        switch(m){
        case WM_CREATE:make();return 0;
        case WM_DPICHANGED:{const auto& r=*reinterpret_cast<const RECT*>(b);SetWindowPos(w,nullptr,r.left,r.top,r.right-r.left,r.bottom-r.top,SWP_NOACTIVATE|SWP_NOZORDER);layout();return 0;}
        case WM_CLOSE:DestroyWindow(w);return 0;
        case WM_NCDESTROY:
            window=nullptr;controls.clear();
            if(font)DeleteObject(font);if(heading)DeleteObject(heading);font=heading=nullptr;
            SetWindowLongPtrW(w,GWLP_USERDATA,0);return DefWindowProcW(w,m,a,b);
        case WM_HSCROLL:
            for(int i=0;i<FieldCount;++i)if(reinterpret_cast<HWND>(b)==tracks[i]&&available(i)){
                const int n=static_cast<int>(SendMessageW(tracks[i],TBM_GETPOS,0,0));
                values()[i]=n;syncing=true;SetWindowTextW(edits[i],std::to_wstring(n).c_str());syncing=false;
                say(L"预览已更新，尚未保存。");return 0;
            }break;
        case WM_COMMAND: {
            if(syncing)return 0;
            const int id=LOWORD(a), code=HIWORD(a);

            if(id==Part&&code==CBN_SELCHANGE){const auto i=SendMessageW(partBox,CB_GETCURSEL,0,0);if(i>=0&&i<static_cast<LRESULT>(glassRoles))part=static_cast<size_t>(i);sync();return 0;}
            if(id==Material&&code==CBN_SELCHANGE){const int i=static_cast<int>(SendMessageW(materialBox,CB_GETCURSEL,0,0));if(i>=0&&i<=5)values()[MaterialMode]=i;sync();say(L"材质已更新，尚未保存。");return 0;}

            if(id>=Edit&&id<Edit+static_cast<int>(FieldCount)){
                const int i=id-Edit;
                if(code==EN_CHANGE&&available(i)){
                    wchar_t text[16]{},*end=nullptr;GetWindowTextW(edits[i],text,static_cast<int>(std::size(text)));
                    const long n=wcstol(text,&end,10);
                    if(end!=text&&*end==0&&n>=glassSliders[i].low&&n<=glassSliders[i].high){
                        values()[i]=static_cast<int>(n);SendMessageW(tracks[i],TBM_SETPOS,TRUE,n);say(L"预览已更新，尚未保存。");
                    }
                }
                if(code==EN_KILLFOCUS){syncing=true;SetWindowTextW(edits[i],std::to_wstring(values()[i]).c_str());syncing=false;}
                return 0;
            }
            if(code!=BN_CLICKED)break;
            if(id==Close){DestroyWindow(w);return 0;}
            if(id==Reset){values()=glassFactory[0][part];sync();say(L"已恢复当前组件的默认参数。");return 0;}
            if(id==Save||id==Startup){
                auto p=id==Startup?startup:pick(w,true);
                if(!p.empty())say(save(p)?(id==Startup?L"已保存，下次启动会自动加载。":L"已另存。文件兼容旧版。"):L"保存失败。请检查目标目录和写入权限。");
                return 0;
            }
            if(id==Load){
                auto p=pick(w,false);
                if(!p.empty()){if(load(p)){sync();say(L"已载入。只更新预览，未覆盖启动默认。");}else say(L"无法载入：文件格式、版本或数值不正确，现有参数未改动。");}
                return 0;
            }
        }break;
        }
        return DefWindowProcW(w,m,a,b);
    }
public:
    bool isOpen() const { return window != nullptr; }
    GlassProfiles profiles;
    ~GlassLab(){if(window&&IsWindow(window))DestroyWindow(window);}
    void setup(const std::filesystem::path& p){startup=p;if(!startup.empty())load(startup);}
    bool load(const std::filesystem::path& p){
        std::error_code ec;const auto n=std::filesystem::file_size(p,ec);
        if(ec||n>16384)return false;
        std::ifstream in(p,std::ios::binary);return in&&profiles.read(in);
    }
    bool save(const std::filesystem::path& p){
        std::error_code ec;const auto folder=p.parent_path();
        if(folder.empty())return false;
        std::filesystem::create_directories(folder,ec);if(ec)return false;
        wchar_t tmp[MAX_PATH]{};
        if(!GetTempFileNameW(folder.c_str(),L"cgl",0,tmp))return false;
        bool written=false;
        {std::ofstream out(std::filesystem::path(tmp),std::ios::binary|std::ios::trunc);
         written=out&&profiles.write(out);out.close();written=written&&bool(out);}
        if(written&&MoveFileExW(tmp,p.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH))return true;
        DeleteFileW(tmp);return false;
    }
    bool open(HWND owner,int component=-1,bool visible=true){
        if(component>=0&&component<static_cast<int>(glassRoles))part=static_cast<size_t>(component);
        if(window){sync();if(visible){ShowWindow(window,SW_RESTORE);SetForegroundWindow(window);}return true;}
        INITCOMMONCONTROLSEX com{sizeof(com),ICC_BAR_CLASSES};InitCommonControlsEx(&com);
        const UINT dpi=owner?GetDpiForWindow(owner):GetDpiForSystem();
        const auto inst=GetModuleHandleW(nullptr);WNDCLASSW c{};
        c.lpfnWndProc=dispatch;c.hInstance=inst;c.hCursor=LoadCursorW(nullptr,IDC_ARROW);
        c.hbrBackground=reinterpret_cast<HBRUSH>(COLOR_BTNFACE+1);c.lpszClassName=cls;
        RegisterClassW(&c);
        const DWORD style=WS_OVERLAPPED|WS_CAPTION|WS_SYSMENU;
        RECT r{0,0,scaled(628,dpi),scaled(539,dpi)};AdjustWindowRectExForDpi(&r,style,FALSE,WS_EX_TOOLWINDOW,dpi);
        int x=CW_USEDEFAULT,y=CW_USEDEFAULT;
        if(owner){
            RECT m{},work{};GetWindowRect(owner,&m);SystemParametersInfoW(SPI_GETWORKAREA,0,&work,0);
            x=std::max<int>(work.left,std::min<int>(m.right+10,work.right-(r.right-r.left)));
            y=std::max<int>(work.top,std::min<int>(m.top+43,work.bottom-(r.bottom-r.top)));
        }
            if(!CreateWindowExW(WS_EX_TOOLWINDOW,cls,L"戏音 · 玻璃调试（开发模式）",style,x,y,r.right-r.left,r.bottom-r.top,owner,nullptr,inst,this))return false;
        if(visible)ShowWindow(window,SW_SHOW);
        return true;
    }
    void close(){if(window&&IsWindow(window))DestroyWindow(window);}
    bool key(MSG& msg)const{return window&&(msg.hwnd==window||IsChild(window,msg.hwnd))&&IsDialogMessageW(window,&msg);}
    bool capture(const std::filesystem::path& path){
        if(!open(nullptr,static_cast<int>(GlassRole::Cover),false))return false;
        RECT r{};GetClientRect(window,&r);
        auto dc=CreateCompatibleDC(nullptr);if(!dc)return false;
        void* pixels=nullptr;
        BITMAPINFO info{};
        auto& header=info.bmiHeader;
        header.biSize=sizeof(header);header.biWidth=r.right;header.biHeight=-r.bottom;
        header.biPlanes=1;header.biBitCount=32;header.biCompression=BI_RGB;
        auto dib=CreateDIBSection(dc,&info,DIB_RGB_COLORS,&pixels,nullptr,0);
        if(!dib){DeleteDC(dc);return false;}
        const auto old=SelectObject(dc,dib);
        FillRect(dc,&r,GetSysColorBrush(COLOR_BTNFACE));
        // Render each real Win32 control into its own client position; a
        // hidden top-level window does not have a DWM surface to PrintWindow.
        for(const auto& c:controls){
            if(!(GetWindowLongPtrW(c.h,GWL_STYLE)&WS_VISIBLE))continue;
            RECT box{};GetWindowRect(c.h,&box);MapWindowPoints(HWND_DESKTOP,window,reinterpret_cast<POINT*>(&box),2);
            const int state=SaveDC(dc);
            IntersectClipRect(dc,box.left,box.top,box.right,box.bottom);
            SetViewportOrgEx(dc,box.left,box.top,nullptr);
            SendMessageW(c.h,WM_PRINT,reinterpret_cast<WPARAM>(dc),PRF_CLIENT|PRF_NONCLIENT|PRF_ERASEBKGND|PRF_CHILDREN);
            RestoreDC(dc,state);
        }
        GdiFlush();
        BITMAPFILEHEADER bmp{};bmp.bfType=0x4d42;bmp.bfOffBits=sizeof(bmp)+sizeof(header);
        const auto n=static_cast<DWORD>(r.right*r.bottom*4);bmp.bfSize=bmp.bfOffBits+n;
        std::ofstream out(path,std::ios::binary);
        out.write(reinterpret_cast<const char*>(&bmp),sizeof(bmp));
        out.write(reinterpret_cast<const char*>(&header),sizeof(header));
        out.write(static_cast<const char*>(pixels),n);out.close();
        SelectObject(dc,old);DeleteObject(dib);DeleteDC(dc);
        return bool(out);
    }
    bool verifyControls(){
        if(!open(nullptr,static_cast<int>(GlassRole::Cover),false))return false;
        SetWindowTextW(edits[PointerPx],L"-34");
        SetWindowTextW(edits[OrbitPx],L"16");
        SendMessageW(materialBox,CB_SETCURSEL,3,0);
        SendMessageW(window,WM_COMMAND,MAKEWPARAM(Material,CBN_SELCHANGE),reinterpret_cast<LPARAM>(materialBox));
        SendMessageW(tracks[PointerPx],TBM_SETPOS,TRUE,46);
        SendMessageW(window,WM_HSCROLL,TB_THUMBTRACK,reinterpret_cast<LPARAM>(tracks[PointerPx]));
        const bool controlsOk=GetDlgItem(window,10)==nullptr&&GetDlgItem(window,13)==nullptr&&
            profiles.forRole(GlassRole::Cover,true)[PointerPx]==46&&
            profiles.forRole(GlassRole::Cover,true)[OrbitPx]==16&&profiles.forRole(GlassRole::Cover,false)[OrbitPx]==glassFactory[1][static_cast<size_t>(GlassRole::Cover)][OrbitPx]&&
            profiles.forRole(GlassRole::Cover,true)[MaterialMode]==3&&profiles.forRole(GlassRole::Cover,false)[PointerPx]==glassFactory[1][static_cast<size_t>(GlassRole::Cover)][PointerPx];
        SendMessageW(window,WM_COMMAND,MAKEWPARAM(Reset,BN_CLICKED),0);
        const bool factoryReset=profiles.forRole(GlassRole::Cover,true)==glassFactory[0][static_cast<size_t>(GlassRole::Cover)];
        open(nullptr,static_cast<int>(GlassRole::Search),false);
        const bool hidden=!(GetWindowLongPtrW(edits[OrbitPx],GWL_STYLE)&WS_VISIBLE)&&!IsWindowEnabled(edits[OrbitPx]);
        SetWindowTextW(edits[Clarity],L"93");
        const bool searchOk=profiles.forRole(GlassRole::Search,true)[Clarity]==93&&
                            profiles.forRole(GlassRole::Search,false)[Clarity]==glassFactory[1][static_cast<size_t>(GlassRole::Search)][Clarity];
        std::ostringstream old;
        old<<"NeteaseMusicGlass 1\n";
        for(auto themeWord:{"dark","light"}){
            for(size_t i=0;i<=static_cast<size_t>(GlassRole::Cover);++i)
                old<<themeWord<<' '<<glassComponents[i].key<<" -5 4 48 81 42 100 3\n";
        }
        GlassProfiles migrated;
        std::istringstream legacy(old.str());
        if(!migrated.read(legacy)||migrated.forRole(GlassRole::Cover,true)[BendPx]!=-5||
           migrated.forRole(GlassRole::Cover,true)[MaterialMode]!=3||migrated.forRole(GlassRole::Cover,true)[OrbitPx]!=glassFactory[0][static_cast<size_t>(GlassRole::Cover)][OrbitPx]||
           migrated.forRole(GlassRole::Search,false)[Clarity]!=glassFactory[1][static_cast<size_t>(GlassRole::Search)][Clarity])return false;
        std::ostringstream saved;
        if(!migrated.write(saved)||!saved.str().starts_with("NeteaseMusicGlass 2\n"))return false;
        std::istringstream current(saved.str());
        GlassProfiles roundTrip;
        return controlsOk&&factoryReset&&hidden&&searchOk&&roundTrip.read(current)&&roundTrip.themes==migrated.themes;
    }
};
}

#include "view.hpp"
#include "ambient_frame.hpp"
#include "brand_wordmark_data.hpp"
#include <imgui_internal.h>
#include <caesarui/icons.hpp>
#include <caesarui/surface.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <string_view>

namespace music {
namespace {
using C = ImU32;
using Icon = caesarui::Icon;
constexpr C white = IM_COL32_WHITE, black = IM_COL32(0,0,0,255);
constexpr ImGuiWindowFlags smoothListFlags=ImGuiWindowFlags_NoBackground|ImGuiWindowFlags_NoScrollbar|ImGuiWindowFlags_NoScrollWithMouse;
constexpr float pi = 3.14159265f;
// A1: per-thread "something is still animating" flag, reset at the start of each DrawView.
thread_local bool g_animating = false;
C rgb(int hex) { return IM_COL32((hex>>16)&255, (hex>>8)&255, hex&255, 255); }
float sat(float x) { return std::clamp(x,0.f,1.f); }
C alpha(C c, float a) { return (c & ~IM_COL32_A_MASK) | (C(sat(a)*255.f+.5f)<<IM_COL32_A_SHIFT); }
C mix(C a,C b,float t) {
    auto x=ImGui::ColorConvertU32ToFloat4(a), y=ImGui::ColorConvertU32ToFloat4(b);
    t=sat(t);
    return ImGui::ColorConvertFloat4ToU32({x.x+(y.x-x.x)*t,x.y+(y.y-x.y)*t,x.z+(y.z-x.z)*t,x.w+(y.w-x.w)*t});
}
float approach(float value,float to,float rate) {
    if (caesarui::ReducedMotion()) return to;
    const float k=1.f-std::exp(-rate*std::clamp(ImGui::GetIO().DeltaTime,0.f,.1f));
    if (std::abs(value-to)<.001f) return to;
    g_animating=true;
    return value+(to-value)*k;
}
std::string clockLabel(double value) {
    const int n=std::isfinite(value) ? int(std::clamp(value,0.,359999.)) : 0;
    char buf[24];
    if (n>=3600) std::snprintf(buf,sizeof(buf),"%d:%02d:%02d",n/3600,n/60%60,n%60);
    else std::snprintf(buf,sizeof(buf),"%d:%02d",n/60,n%60);
    return buf;
}
unsigned hueOf(std::string_view text,unsigned h=2166136261u) {
    for(unsigned char c:text) h=(h^c)*16777619u;
    return h;
}
struct Box {
    float x,y,w,h;
    float midX() const {return x+w*.5f;}
    float midY() const {return y+h*.5f;}
    float end() const {return x+w;}
    float bottom() const {return y+h;}
};
enum class Page { Home, Picks, Liked, Results, Playlist, Discover, Settings, Radio, Purchases, Local, ListenStats };
enum class Panel { None, Account, Queue, Appearance };
enum class PlaylistDialog { None, Create, Rename, Delete, AddTrack, RemoveTrack, Unfavorite };
struct Local {
    ImGuiContext* context=nullptr;
    Page page=Page::Home;
    bool askCacheClear=false;
    int settingsTab=0;
    bool settingsFontPreview=false,settingsFontFocus=false;
    int settingsFontRow=-1;
    std::array<char,256> settingsFontFilter{};
    std::string settingsFontKey;
    const SystemFontFamily* settingsFontCatalog=nullptr;
    size_t settingsFontCount=0;
    std::vector<int> settingsFontMatches;
    PlaylistDialog playlistDialog=PlaylistDialog::None;
    std::string playlistTarget,playlistMid,playlistTitle,playlistSource;
    int playlistRow=-1;
    bool playlistFocus=false;
    char playlistName[241]{};
    Panel panel=Panel::None;
    struct SongMenu {
        bool open=false;
        int frame=-1,index=-1;
        float x=0,y=0;
        std::string source,id;
        Box art{};
    } songMenu;
    struct PlaylistMenu {
        bool open=false;
        int frame=-1;
        bool own=false;
        float x=0,y=0;
        std::string id,title;
    } playlistMenu;
    struct QueueFlight {ViewTrack track;Box source;size_t previousSize;double start;bool accepted;};
    std::vector<QueueFlight> tosses;
    double lastLanding=-100.;
    std::string query, submitted, lastTrack;
    std::string clippedLabel; // Transient scratch, reused by label() after AddText copies the glyphs.
    std::string listenErrorSession;
    bool player=false, logged=false, editing=false, seekDrag=false;
    bool panelFocus=false, searchOpen=false, searchFocus=false;
    float searchSpread=0.f,searchHot=0.f;
    float sidebarProgress=-1.f, followProgress=-1.f, flight=-1.f;
    bool expandSmall=false, ownFolded=false, savedFolded=false;
    bool comments=false, resetComments=true, showingHot=true;
    bool curated=false;
    int searchTab=0,purchaseTab=0; // Single tracks, artists, albums. Purchases skip artists.
    float searchSlide=-1.f,purchaseSlide=-1.f;
    std::array<bool,3> resetSearch{};
    bool resetRadio=false;
    Page detailBack=Page::Results;
    int artistTab=0;
    float artistSlide=-1.f;
    struct DetailRoute {
        Page page=Page::Home;
        std::string action,mid;
        int artistTab=0;
    };
    std::vector<DetailRoute> detailPath;
    float discoverSlide=-1.f, debugSlide=-1.f;
    std::string commentSong;
    int commentWidth=0;
    float commentFont=0;
    std::vector<float> commentHeights;
    float commentSlide=-1.f, commentFilter=-1.f;
    float enter=1, appear=0, selection=-1, theme=-1, lyricLine=-1;
    double manualUntil=0, seekAt=0, beforeMute=.7;
    Box lyricPlate{};
    int previousVerse=-1,verseFrame=-2;
    double verseStarted=-100.;
    float disc=0.f, wavePhase=0.f, tabOffset=-1.f;
    float silkPhase=0.f, ambientPhase=0.f, energy=0.f, recordAngle=0.f, spinRate=0.f;
    int appearanceTab=0; // Glass, theme color, background
    struct Spring {
        float value=0, velocity=0;
        float update(float target) {
            if(caesarui::ReducedMotion()){value=velocity=0;return 0;}
            // Bounded integration for frame hitches and high-DPI monitor changes.
            for(float dt=std::clamp(ImGui::GetIO().DeltaTime,0.f,.08f);dt>0;){
                const float step=std::min(.005f,dt);
                velocity+=((target-value)*790.f-31.f*velocity)*step;
                value+=velocity*step;
                dt-=step;
            }
            if(std::abs(value-target)<.001f&&std::abs(velocity)<.001f){value=target;velocity=0;}
            else g_animating=true;
            return std::clamp(value,-1.15f,1.15f);
        }
    } button[5];
    float captionLight[3]{};
    float matPulse=0.f;
    int lastMaterial=-1;
    char hex[7]{};
    bool editingHex=false;
    int manualLine=0;
    void go(Page next) {
        page=next; player=false; enter=0;
    }
    void open(Panel p) {panel=p; appear=0; panelFocus=true;}
};
struct Hit { bool clicked=false,over=false,held=false; float hover=0; };
struct Frame {
    const ViewState& s;
    Local& u;
    ViewAction out;
    float scale,W,H,side,bar,margin;
    ImVec2 origin;
    ImFont *body,*medium,*title,*hero;
    C bg,rail,ink,muted,faint,line,hover,tint,accent,surface,paint,onPaint;
    bool narrow,shortView,glass,paintingPopup=false;
    // Perceived contrast is separate from the chosen pigment. Dark blues and
    // pastel yellows must still be legible as small labels in either theme.
    static float luminance(C c) {
        const auto a=ImGui::ColorConvertU32ToFloat4(c);
        auto linear=[](float x){return x<=.04045f?x/12.92f:std::pow((x+.055f)/1.055f,2.4f);};
        return linear(a.x)*.2126f+linear(a.y)*.7152f+linear(a.z)*.0722f;
    }
    static float contrast(C a,C b) {
        const float x=luminance(a),y=luminance(b);
        return (std::max(x,y)+.05f)/(std::min(x,y)+.05f);
    }
    void lens(Box b,int role) const {
        if(glass)s.registerGlass(b.x,b.y,b.w,b.h,role);
    }
    int glassMaterial(GlassRole r) const {return s.glassMaterial?s.glassMaterial(r):s.material;}
    bool glassColor(GlassRole r,bool defaultColor) const {
        const int m=s.glassOverride?s.glassOverride(r):0;
        return m==0?defaultColor:m==2;
    }
    bool refract(Box b,float rounding,GlassRole role,float opacity=1.f) const {
        if(b.w<=0||b.h<=0||!visibleInClip(b))return false;
        // List rows own their secondary click, even inside the queue glass.
        if(s.editGlass&&!u.songMenu.open&&(u.panel==Panel::None||paintingPopup)&&
           role!=GlassRole::Song&&role!=GlassRole::QueueSong&&
           ImGui::IsMouseClicked(ImGuiMouseButton_Right)&&ImGui::IsMouseHoveringRect(at(b),to(b))&&
           (role!=GlassRole::Queue||ImGui::IsWindowHovered()))
            s.editGlass(role);
        if(!s.compositeGlass||glassMaterial(role)==3)return false;
        s.compositeGlass(d(),b.x,b.y,b.w,b.h,rounding,opacity,role);
        return true;
    }
    void clearVeil(Box b,float rounding,float opacity=1.f) const {
        const float amount=(s.dark?.08f+.22f*(1.f-transmission()):.14f*(1.f-transmission()))*opacity;
        const C neutral=s.dark?rgb(0x161616):rgb(0xf4f4f4);
        shade(b,alpha(neutral,amount*.60f),alpha(neutral,amount),rounding);
    }
    void noDrag(Box b) const {
        if(s.customChrome&&s.excludeCaption)s.excludeCaption(b.x,b.y,b.w,b.h);
    }
    float chromeHeight() const {return s.customChrome?45.f:0.f;}
    float transmission() const {return s.material==3?0.f:sat(s.glassTransparency*.01f);}
    float specular() const {return s.material==3?0.f:sat(s.glassGloss*.01f)*(s.material==1?.36f:s.material==2?.7f:1.f);}
    float bend() const {return s.material==3?0.f:sat(s.glassRefraction*.01f);}
    // The wallpaper texture is unmodified. Keep the light-theme readability
    // wash on this slider, rather than baking it into the image.
    float lightWallpaperWash() const {return .90f*std::pow(1.f-transmission(),.78f);}
    // Each curve ends at zero, including frost and acrylic. Material effects
    // belong to the GPU pass, not a second opaque face over the wallpaper.
    float faceOpacity() const {
        const float t=transmission();
        if(s.wallpaperVisible)return s.dark?.70f*(1.f-t*t):lightWallpaperWash();
        if(!glass)return 1.f;
        const float response=s.material==1?.44f:s.material==2?.7f:1.f;
        return 1.f-t*(response+(1.f-response)*t);
    }
    float fieldOpacity() const {
        const float t=transmission();
        if(s.wallpaperVisible)return s.dark?.70f*(1.f-t*t*t):lightWallpaperWash();
        if(!glass)return 1.f;
        const float response=s.material==1?.10f:s.material==2?.31f:.49f;
        return 1.f-t*(response+(1.f-response)*t*t);
    }
    float titleY() const {return s.customChrome?23.f:(shortView?29.f:34.f);}
    Frame(const ViewState& data,Local& local):s(data),u(local) {
        auto* vp=ImGui::GetMainViewport();
        scale=std::max(.5f,s.scale); origin=vp->Pos;
        W=vp->Size.x/scale; H=vp->Size.y/scale;
        if(W>=930)u.expandSmall=false;
        narrow=s.sidebarCollapsed||(W<930&&!u.expandSmall);
        shortView=H<655;
        const float target=narrow?0.f:1.f;
        u.sidebarProgress=u.sidebarProgress<0?target:approach(u.sidebarProgress,target,18.f);
        side=std::round(68.f+(std::clamp(W*.167f,184.f,214.f)-68.f)*u.sidebarProgress);
        margin=W<820?16.f:std::clamp(W*.0235f,22.f,36.f);
        bar=shortView?72.f:80.f;
        body=s.body?s.body:ImGui::GetFont();
        medium=s.medium?s.medium:body; title=s.title?s.title:medium; hero=s.hero?s.hero:title;
        if(u.theme<0) u.theme=s.dark?1.f:0.f;
        u.theme=approach(u.theme,s.dark?1.f:0.f,18.f);
        auto tone=[&](int light,int dark){return mix(rgb(light),rgb(dark),u.theme);};
        bg=tone(0xfdfdfd,0x17181b); rail=tone(0xf2f3f6,0x202126);
        ink=tone(0x1b2029,0xf6f7fb); muted=tone(0x58616e,0xbec7d5);
        faint=tone(0x737c8a,0x9aa6b8); line=tone(0xe5e7eb,0x303138);
        hover=tone(0xe9ebef,0x313239); surface=tone(0xffffff,0x27282e);
        glass=bool(s.registerGlass)&&s.material!=3;
        paint=rgb(s.accentRgb&0xffffff);
        onPaint=luminance(paint)>.205f?rgb(0x16141a):white;
        accent=paint;
        for(int i=1;i<=12 && contrast(accent,rail)<4.3f;++i)accent=mix(paint,ink,i/12.f);
        if(s.wallpaperVisible){
            // Increase secondary label contrast independently of the image.
            muted=mix(muted,ink,.34f);faint=mix(faint,ink,.27f);
            for(int i=0;i<10&&contrast(accent,rail)<5.6f;++i)accent=mix(accent,ink,.12f);
        }
        tint=mix(rail,accent,s.dark?.17f:.115f);
        if(glass) {
            surface=mix(surface,paint,s.material==2?.095f:.036f);
            rail=mix(rail,paint,s.material==2?.075f:.022f);
            line=alpha(ink,s.dark?.115f:.105f);
        }
    }
    bool flying=false,queueGlass=false;
    ImDrawList* d() const {return flying?ImGui::GetForegroundDrawList():ImGui::GetWindowDrawList();}
    ImVec2 v(float x,float y) const {return {origin.x+x*scale,origin.y+y*scale};}
    ImVec2 at(Box b) const {return v(b.x,b.y);}
    ImVec2 to(Box b) const {return v(b.end(),b.bottom());}
    bool visibleInClip(Box b,float margin=1.f) const {
        // Test the draw-list clip, not the window size. Parts of the list under
        // the refractive player strip are intentionally still rendered.
        const auto* dl=d();
        const auto lo=dl->GetClipRectMin(),hi=dl->GetClipRectMax();
        const auto a=at(b),z=to(b);
        const float pad=margin*scale;
        return a.x<hi.x+pad&&a.y<hi.y+pad&&z.x>lo.x-pad&&z.y>lo.y-pad;
    }
    void box(Box b,C c,float r=0) const {
        if(b.w>0 && b.h>0) d()->AddRectFilled(at(b),to(b),c,r*scale);
    }
    void edge(Box b,C c,float r,float weight=1) const {
        d()->AddRect(at(b),to(b),c,r*scale,0,weight*scale);
    }
    void stroke(float x,float y,float X,float Y,C c,float w=1) const {
        d()->AddLine(v(x,y),v(X,Y),c,w*scale);
    }
    void disc(float x,float y,float radius,C c) const {d()->AddCircleFilled(v(x,y),radius*scale,c);}
    void shade(Box b,C a,C z,float r,bool horizontal=false) const {
        int start=d()->VtxBuffer.Size;
        box(b,white,r);
        for(int i=start;i<d()->VtxBuffer.Size;++i){
            auto& vert=d()->VtxBuffer[i];
            const float t=horizontal?(vert.pos.x-at(b).x)/(scale*b.w):(vert.pos.y-at(b).y)/(scale*b.h);
            const C m=mix(a,z,t);
            const unsigned coverage=((vert.col>>IM_COL32_A_SHIFT)*(m>>IM_COL32_A_SHIFT)+127)/255;
            vert.col=(m & ~IM_COL32_A_MASK) | (coverage<<IM_COL32_A_SHIFT);
        }
    }
    void shadow(Box b,float r,float strength=.12f) const {
        for(int i=5;i>0;--i) {
            float a=i*1.6f; box({b.x-a,b.y+a*.36f,b.w+2*a,b.h+1.8f*a},alpha(black,strength*(6-i)/16.f),r+a);
        }
    }
    float width(std::string_view t,ImFont* f) const {
        return t.empty()?0.f:f->CalcTextSizeA(f->FontSize,1e6f,0,t.data(),t.data()+t.size()).x/scale;
    }
    bool photoVisible() const {return s.wallpaperVisible&&(!s.backdropMode||u.flight<.52f);}
    C readableInk(float x,float y,C c,float span=0.f) const {
        if(s.material==3||!photoVisible()||!s.wallpaperLuma||(paintingPopup&&!queueGlass))return c;
        const C flat=c|IM_COL32_A_MASK;
        if(s.dark&&flat!=ink&&flat!=muted&&flat!=faint&&flat!=accent&&luminance(c)<.3f)return c;
        if(!s.dark&&luminance(c)>.27f)return c;
        const auto sample=[&](float pos){return s.wallpaperLuma(pos/W,y/H);};
        // Choose a single ink for the whole label. Sampling at the quarter
        // points keeps individual stars and fine texture from changing it.
        float brightness=(sample(x-span*.25f)+2.f*sample(x)+sample(x+span*.25f))*.25f;
        if(s.dark){
            // Estimate the wallpaper after both the base glass and view tint.
            // Only use dark lettering on genuinely bright patches, never a white mask.
            const float t=transmission();
            const float field=.70f*(1.f-t*t*t);
            const float backdrop=.075f+.16f*(1.f-t);
            const float surface=queueGlass?.24f:u.flight>.5f?.12f:0.f;
            brightness=.09f+(brightness-.09f)*(1.f-field)*(1.f-backdrop)*(1.f-surface);
            if(brightness<.60f)return c;
            const C dark=flat==ink?rgb(0x18202a):flat==accent?mix(paint,rgb(0x18202a),.63f):rgb(0x2e3848);
            return (dark&~IM_COL32_A_MASK)|(c&IM_COL32_A_MASK);
        }
        const float baseWash=lightWallpaperWash(); const float veil=queueGlass?baseWash+(1.f-baseWash)*.11f:baseWash;
        brightness=brightness*(1.f-veil)+.99f*veil;
        if(brightness>=.49f)return c;
        const C light=(flat==ink?rgb(0xf6f7fa):flat==accent?mix(paint,white,.58f):rgb(0xecedf3));
        return (light&~IM_COL32_A_MASK)|(c&IM_COL32_A_MASK);
    }
    void label(float x,float cy,std::string_view text,C c,ImFont* f=nullptr,float maxW=1e5f,float center=0,bool adaptive=true,float fontPx=0.f) const {
        if(text.empty() || maxW<=0 || !(c&IM_COL32_A_MASK)) return;
        if(!f) f=body;
        const bool nativeText=f==s.activeLyric||f==s.passiveLyric||f==s.playerTrackFont||f==s.playerArtistFont;
        const float px=fontPx>0?fontPx:f->FontSize;
        const float py=origin.y+cy*scale,extent=px+2.f*scale;
        if(py-extent>d()->GetClipRectMax().y||
           (py+extent<d()->GetClipRectMin().y&&text.find('\n')==text.npos))return;
        const auto measured=[&](std::string_view t){return f->CalcTextSizeA(px,1e6f,0,t.data(),t.data()+t.size()).x/scale;};
        // Display fonts have a compact CJK atlas; names and lyrics may not.
        if(f!=body&&!nativeText){
            const char* end=text.data()+text.size();
            for(const char* p=text.data();p<end;){
                unsigned int cp=0;
                int bytes=ImTextCharFromUtf8(&cp,p,end);
                if(bytes<=0)break;
                p+=bytes;
                if(!f->FindGlyphNoFallback(ImWchar(cp))&&body->FindGlyphNoFallback(ImWchar(cp))){f=body;break;}
            }
        }
        float span=measured(text);
        if(span>maxW){
            const float reserve=measured("...");
            if(maxW<=reserve) return;
            const char* end=nullptr;
            f->CalcTextSizeA(px,(maxW-reserve)*scale,0,text.data(),text.data()+text.size(),&end);
            u.clippedLabel.assign(text.data(),size_t(end-text.data()));
            u.clippedLabel+="..."; text=u.clippedLabel;
            span=measured(text);
        }
        if(adaptive)c=readableInk(x+(.5f-center)*span,cy,c,span);
        auto p=v(x-center*span,cy); p.x=std::round(p.x); p.y=std::round(p.y-px*.5f);
        if(!nativeText&&((photoVisible()&&!paintingPopup&&s.material!=3)||queueGlass)){
            // Only the glyph casts a shadow. At full transparency there is
            // no tint across the toolbar, sidebar, list or transport strip.
            const float amount=(queueGlass?.72f:sat((transmission()-.48f)/.52f))*float(c>>IM_COL32_A_SHIFT)/255.f;
            const float dy=std::max(1.f,std::round(scale));
            if(amount>.01f)
                d()->AddText(f,px,{p.x,p.y+dy},alpha(luminance(c)>.38f?black:white,amount*.18f),text.data(),text.data()+text.size());
        }
        d()->AddText(f,px,p,c,text.data(),text.data()+text.size());
    }
    void mid(float x,float y,std::string_view t,C c,ImFont* f=nullptr,float w=1e5f) const {label(x,y,t,c,f,w,.5f);}
    float paragraphHeight(std::string_view text,ImFont* f,float maxW) const {
        if(text.empty()||maxW<=0.f) return 0.f;
        if(!f) f=body;
        return f->CalcTextSizeA(f->FontSize,1e6f,maxW*scale,text.data(),text.data()+text.size()).y/scale;
    }
    void paragraph(float x,float yTop,std::string_view text,C c,ImFont* f,float maxW) const {
        if(text.empty()||maxW<=0.f) return;
        if(!f) f=body;
        const C color=readableInk(x+maxW*.5f,yTop+f->FontSize/scale*.5f,c,maxW);
        d()->AddText(f,f->FontSize,v(x,yTop),color,text.data(),text.data()+text.size(),maxW*scale);
    }
    void icon(Icon glyph,float x,float y,float sidePx,C c) const {caesarui::DrawIcon(d(),glyph,v(x,y),sidePx*scale,readableInk(x,y,c));}
    void play(float x,float y,float r,C c,bool pause=false) const {
        if(pause) { for(float dx:{-.55f,.15f}) box({x+dx*r,y-.73f*r,.4f*r,1.46f*r},c,1.2f); }
        else d()->AddTriangleFilled(v(x-.49f*r,y-.8f*r),v(x+.84f*r,y),v(x-.49f*r,y+.8f*r),c);
    }
    void musicMark(float x,float y,float size,C color,bool moving=false) const {
        const float bars[]={.32f,.58f,.91f,.52f,.76f,.38f};
        for(int i=0;i<6;++i) {
            float h=bars[i]*size;
            if(moving&&!caesarui::ReducedMotion()) h*=.8f+.2f*std::sin(float(ImGui::GetTime())*7.f+2.f*i);
            box({x+size*(.166f*i-.47f),y-h*.5f,size*.106f,h},color,size*.053f);
        }
    }
    void heart(float x,float y,float size,bool on,C color) const {
        if(!on) {icon(Icon::Heart,x,y,size,color);return;}
        const float r=.223f*size;
        disc(x-r*.87f,y-.105f*size,r,color);disc(x+r*.87f,y-.105f*size,r,color);
        d()->AddQuadFilled(v(x-.377f*size,y+.019f*size),v(x,y-.18f*size),
                           v(x+.377f*size,y+.019f*size),v(x,y+.402f*size),color);
    }
    void likeButton(const char* name,float x,float y,float size,const ViewTrack& tr,bool enabled=true) {
        const float target=size>=22?36.f:32.f;
        const bool pending=!s.likePendingId.empty()&&s.likePendingId==tr.id;
        const bool blocked=!s.likePendingId.empty();
        const bool motion=!caesarui::ReducedMotion();
        const char* tip=pending?"正在同步到网易云音乐…":blocked?"正在同步上一首，请稍候":
                        tr.liked?"取消喜欢":"添加到我的喜欢";
        auto h=hit(name,{x-target*.5f,y-target*.5f,target,target},tip,enabled&&!tr.id.empty());
        if(h.clicked&&!blocked)emit("like",tr.id);
        if(blocked&&h.over)ImGui::SetMouseCursor(ImGuiMouseCursor_NotAllowed);
        // Only a confirmed change in this same visible song can trigger the
        // spring. Recycled row indices and a fresh page never animate as likes.
        auto* st=ImGui::GetStateStorage();
        const auto key=ImGui::GetID(name);
        const int mark=int(hueOf(tr.id)&0x7fffffffu),frame=ImGui::GetFrameCount();
        const int wanted=tr.liked?1:0;
        const bool same=st->GetInt(key^0xb9f631a2u,-1)==mark&&st->GetInt(key^0x43bd5ae4u,-2)==frame-1;
        const float now=float(ImGui::GetTime());
        if(!same||!motion)st->SetFloat(key^0xef78a254u,-100.f);
        else if(st->GetInt(key^0xda92a524u)!=wanted)st->SetFloat(key^0xef78a254u,now);
        const float elapsed=now-st->GetFloat(key^0xef78a254u,-100.f);
        const float pulse=elapsed<.55f?std::sin(18.f*elapsed)*std::exp(-8.f*elapsed)*(tr.liked?.34f:-.115f):0.f;
        if(elapsed<.55f)g_animating=true;
        const float fill=same?approach(st->GetFloat(key^0xa791eaffu),float(wanted),tr.liked?20.f:14.f):float(wanted);
        const float press=motion&&same?approach(st->GetFloat(key^0x81ac5903u),h.held&&!blocked?1.f:0.f,39.f):0.f;
        st->SetInt(key^0xb9f631a2u,mark);st->SetInt(key^0x43bd5ae4u,frame);
        st->SetInt(key^0xda92a524u,wanted);st->SetFloat(key^0xa791eaffu,fill);st->SetFloat(key^0x81ac5903u,press);
        const float hover=blocked?0.f:h.hover;
        const float scaleUp=1.f+pulse+(motion?.075f*hover-.17f*press:0.f);
        if(hover>.004f)disc(x,y,target*.46f,alpha(paint,hover*.12f+press*.08f));
        const C tint=readableInk(x,y,accent);
        const C outline=mix(readableInk(x,y,muted),tint,std::max(fill,hover));
        const float unit=size*scaleUp/24.f;
        auto p=[&](float u,float v0){return v(x+(u-12)*unit,y+(v0-12)*unit);};
        // Match the outline and the fill exactly, even on fractional DPI.
        auto path=[&]{
            d()->PathLineTo(p(11.9f,20.93f));
            d()->PathBezierCubicCurveTo(p(-10,6),p(10,-1),p(12,8),14);
            d()->PathBezierCubicCurveTo(p(14,-1),p(34,6),p(12.1f,20.93f),14);
        };
        if(fill>.001f){path();d()->PathFillConcave(alpha(tint,fill));}
        path();d()->PathStroke(outline,ImDrawFlags_Closed,std::max(1.f,(1.85f-fill*.38f)*unit*scale));
        if(pending){
            const float angle=motion?now*5.f:-pi*.5f;
            d()->PathArcTo(v(x,y),(size*.5f+3.f)*scale,angle,angle+pi*1.30f,25);
            d()->PathStroke(alpha(tint,.82f),0,1.45f*scale);
        }
    }
    void lines(float x,float y,C c,float size=18) const {
        for(int i=-1;i<=1;++i) {
            disc(x-.43f*size,y+i*.31f*size,1.28f,c);
            stroke(x-.21f*size,y+i*.31f*size,x+.47f*size,y+i*.31f*size,c,1.65f);
        }
    }
    void person(float x,float y,C c) const {
        d()->AddCircle(v(x,y-3.9f),3.5f*scale,c,20,1.65f*scale);
        d()->PathArcTo(v(x,y+7.3f),6.3f*scale,pi,2*pi,16); d()->PathStroke(c,0,1.65f*scale);
    }
    void accountPortrait(float x,float y,float r) const {
        if(auto tex=texture(s.avatar,2*r))
            d()->AddImageRounded(tex,v(x-r,y-r),v(x+r,y+r),{0,0},{1,1},white,r*scale);
        else {
            disc(x,y,r,s.signedIn?mix(rail,muted,.17f):tint);
            person(x,y,s.signedIn?muted:accent);
        }
        d()->AddCircle(v(x,y),r*scale,alpha(ink,.11f),36,1.f*scale);
    }
    Hit hit(const char* id,Box b,const char* tip=nullptr,bool enabled=true) const {
        if(!enabled || b.w<1 || b.h<1) return {};
        ImGui::SetCursorScreenPos(at(b));
        bool clicked=ImGui::InvisibleButton(id,{b.w*scale,b.h*scale},ImGuiButtonFlags_EnableNav);
        bool over=ImGui::IsItemHovered(), held=ImGui::IsItemActive();
        const auto key=ImGui::GetItemID()^0x607bbe75u;
        auto* st=ImGui::GetStateStorage();
        float t=approach(st->GetFloat(key,0),over?1.f:0.f,24);
        st->SetFloat(key,t);
        if(over) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if(tip && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) ImGui::SetTooltip("%s",tip);
        }
        if(ImGui::IsItemFocused()&&ImGui::GetIO().NavVisible) edge(b,accent,8,1.6f);
        return {clicked,over,held,t};
    }
    Hit small(const char* id,float x,float y,const char* tip,bool enabled=true,float sz=34) const {
        Box r{x-sz/2,y-sz/2,sz,sz};
        auto h=hit(id,r,tip,enabled);
        if(h.hover>0) box(r,alpha(ink,h.hover*(h.held?.14f:.073f)),sz/2);
        return h;
    }
    void emit(std::string type,std::string text={},int index=-1,double value=0) {
        out={std::move(type),std::move(text),index,value};
    }
    void account() {u.open(Panel::Account); if(!s.signedIn) emit("login");}
    void queue() {u.open(Panel::Queue);}
    bool current() const {return !s.current.id.empty() || !s.current.title.empty();}
    bool selected(const ViewTrack& t) const {return !t.id.empty() && t.id==s.current.id;}
    const std::string& singer(const ViewTrack& t) const {
        static const std::string unknown="未知歌手";
        return t.artist.empty()?unknown:t.artist;
    }
    ImTextureID texture(const std::string& key,float logicalSize=0.f) const {return !key.empty()&&s.texture?s.texture(key,logicalSize*scale):ImTextureID{};}
    bool cta(const char* id,Box b,const char* titleText,bool primary,bool withPlay=false,GlassRole role=GlassRole::Count) const {
        auto h=hit(id,b);
        if(!visibleInClip(b,4.f))return h.clicked;
        if(!caesarui::ReducedMotion()) {
            const float squeeze=h.held?1.3f:0.f;
            b.x+=squeeze;b.y+=squeeze-h.hover*1.6f;b.w-=2*squeeze;b.h-=2*squeeze;
        }
        C face=primary?paint:surface;
        C text=primary?onPaint:ink;
        face=mix(face,primary?onPaint:ink,h.hover*(h.held?.16f:.085f));
        const bool optic=role!=GlassRole::Count&&refract(b,b.h*.5f,role,(h.held?.76f:.90f)+h.hover*.10f);
        if(optic){
            if(h.hover>.01f)box(b,alpha(ink,h.hover*.035f),b.h*.5f);
            text=readableInk(b.midX(),b.midY(),ink);
        }else if(role!=GlassRole::Count){
            box(b,face,b.h*.5f);edge(b,alpha(ink,.12f),b.h*.5f);
        }else if(s.material==0)
            caesarui::GlassSurface(d(),at(b),to(b),b.h/2*scale,alpha(face,primary?.97f:.72f),
                                   alpha(ink,.11f),h.hover,h.held?1.f:0.f,.45f);
        else {
            box(b,face,b.h/2);
            if(!primary) edge(b,alpha(ink,.11f),b.h/2);
        }
        if(withPlay) play(b.midX()-width(titleText,body)*.5f-7,b.midY(),7.6f,text);
        label(b.midX()+(withPlay?8.f:0.f),b.midY(),titleText,text,body,b.w-12,.5f,false);
        return h.clicked;
    }

    void cover(const ViewTrack& tr,Box b,float radius,float overscan=1.f) const {
        if(!visibleInClip(b,overscan))return;
        drawCover(tr,b,radius,texture(tr.cover,std::max(b.w,b.h)));
    }
    void drawCover(const ViewTrack& tr,Box b,float radius,ImTextureID tex) const {
        if(tex) d()->AddImageRounded(tex,at(b),to(b),{0,0},{1,1},white,radius*scale);
        else {
            // Artwork when the network cover is delayed: no fake names or stock photos.
            const unsigned seed=hueOf(tr.title,hueOf(tr.id));
            constexpr int palettes[][2]={{0xe8ad85,0x833c5b},{0x83b9cd,0x254764},{0xd395cc,0x60395a},
                {0xdec98b,0xa7584a},{0xb1d2c4,0x32625b},{0x9397df,0x312f55},{0xd9878a,0x6d314b}};
            const auto& p=palettes[seed%7]; shade(b,rgb(p[0]),rgb(p[1]),radius);
            const float x=b.x+b.w*(.33f+.31f*float((seed>>4)%10)/9.f), y=b.y+b.h*.34f;
            disc(x,y,.145f*b.w,alpha(white,.74f));
            // Eight fixed contour profiles. Keep the original 31-point paths
            // but share their normalized heights across every missing cover.
            static const auto contours=[]{
                std::array<std::array<std::array<float,31>,10>,8> profiles;
                for(int phase=0;phase<8;++phase)for(int j=0;j<10;++j)for(int i=0;i<=30;++i)
                    profiles[phase][j][i]=.59f+.041f*j+.07f*std::sin((i/30.f)*5.2f+j*.17f+phase);
                return profiles;
            }();
            auto* dl=d();
            dl->PushClipRect(v(b.x,b.y+b.h*.43f),v(b.end(),b.bottom()-radius),true);
            const float weight=std::max(1.f,b.h*.005f*scale);
            const auto lo=dl->GetClipRectMin(),hi=dl->GetClipRectMax();
            if(hi.x>lo.x&&hi.y>lo.y){
                for(const auto& path:contours[seed%8]){
                    for(int i=0;i<=30;++i)dl->PathLineTo(v(b.x+b.w*(i/30.f),b.y+path[i]*b.h));
                    dl->PathStroke(alpha(white,.27f),0,weight);
                }
            }
            dl->PopClipRect();
        }
        edge(b,alpha(ink,.08f),radius,.7f);
    }
    void albumStack(Box b,float hot) {
        if(!caesarui::ReducedMotion()&&(s.playing||hot>.01f))
            u.disc=std::fmod(u.disc+ImGui::GetIO().DeltaTime*(.48f+hot*.73f),2*pi);
        if(!visibleInClip(b,16.f))return;
        const float sidePx=b.h*.72f, top=b.midY()-.5f*sidePx, x=b.end()-sidePx*1.7f;
        const float r=sidePx*.49f,cx=x+sidePx*(1.f+hot*.08f),cy=b.midY();
        disc(cx,cy+4,r,alpha(black,.17f));disc(cx,cy,r,rgb(0x1a1824));
        for(int i=0;i<13;++i) d()->AddCircle(v(cx,cy),r*(.39f+.047f*i)*scale,alpha(white,i%3==0?.115f:.052f),84,.8f*scale);
        const float spin=u.disc+.2f*hot;
        for(int i=0;i<2;++i) {
            float a=spin+pi*i+.25f;
            d()->PathArcTo(v(cx,cy),r*.67f*scale,a,a+.34f,16);
            d()->PathStroke(alpha(white,.086f),0,r*.55f*scale);
        }
        disc(cx,cy,.3f*r,rgb(0xd1778c));disc(cx,cy,.075f*r,rgb(0x211426));
        for(int i=std::min(2,std::max(0,int(s.recommendations.size())-1));i>=0;--i) {
            const auto& tr=s.recommendations.empty()?s.current:s.recommendations[i];
            Box tile{x-i*(10.f+hot*6.f),top+i*1.4f-3.f*hot,sidePx,sidePx};
            const float angle=-.035f-.11f*i-.055f*hot*i;
            const float cs=std::cos(angle),sn=std::sin(angle);
            const float overscan=1.f+sidePx*.5f*(std::abs(cs)+std::abs(sn)-1.f);
            if(!visibleInClip(tile,overscan+18.f))continue;
            auto* dl=d();
            const int begin=dl->VtxBuffer.Size;
            shadow(tile,9,.4f);cover(tr,tile,9,overscan);
            auto center=v(tile.midX(),tile.midY());
            for(int j=begin;j<dl->VtxBuffer.Size;++j) {
                auto& q=dl->VtxBuffer[j].pos;
                const float dx=q.x-center.x,dy=q.y-center.y;
                q={center.x+dx*cs-dy*sn,center.y+dx*sn+dy*cs};
            }
        }
    }
    void playlistPicture(const ViewPlaylist& p,Box area,bool portrait=false) const {
        if(!visibleInClip(area))return;
        const float r=portrait?area.w*.5f:area.w>48.f?13.f:6.f;
        if(auto tex=texture(p.cover,std::max(area.w,area.h)))d()->AddImageRounded(tex,at(area),to(area),{0,0},{1,1},white,r*scale);
        else {
            shade(area,mix(rail,paint,.33f),mix(rail,paint,.09f),r);
            musicMark(area.midX(),area.midY(),area.w*.54f,accent);
        }
    }
    void playlistSection(const std::vector<ViewPlaylist>& lists,LoadState state,bool own,bool& folded,
                         float head,float opacity,float pad) {
        ImGui::PushID(own?"owned":"saved");
        const char* titleText=own?"我的歌单":"收藏的歌单";
        const bool condensed=opacity<.25f;
        const float w=side-2*pad;
        const bool ownExpanded=own&&!condensed;
        Box heading{pad,head-15,ownExpanded?w-58.f:w,30};
        auto toggle=hit("group",heading,condensed?titleText:nullptr);
        if(toggle.clicked)folded=!folded;
        if(toggle.hover>0)box(heading,alpha(ink,.054f*toggle.hover),10);
        if(ownExpanded){
            const Box add{side-58,head-13,26,26};
            auto create=hit("create-playlist",add,"新建歌单",!s.playlistWriting);
            if(create.hover>.01f)box(add,alpha(ink,.08f*create.hover),7);
            icon(Icon::Plus,add.midX(),head,15,create.over?accent:muted);
            if(create.clicked)openPlaylistDialog(PlaylistDialog::Create);
        }
        if(own&&condensed&&ImGui::IsItemHovered()&&ImGui::IsMouseClicked(ImGuiMouseButton_Right))
            openPlaylistDialog(PlaylistDialog::Create);
        bool arrowOver=toggle.over;
        if(ownExpanded){
            const Box fold{side-32,head-15,20,30};
            auto foldHit=hit("fold",fold,"展开或收起我的歌单");
            if(foldHit.clicked)folded=!folded;
            if(foldHit.hover>0)box(fold,alpha(ink,.06f*foldHit.hover),8);
            arrowOver=arrowOver||foldHit.over;
        }
        const float cx=condensed?34:side-28;
        const C c=readableInk(cx,head,arrowOver?ink:faint);
        if(!condensed)label(24,head,titleText,alpha(toggle.over?ink:faint,opacity),body,side-65);
        if(folded) {
            stroke(cx-2,head-4,cx+2,head,c,1.45f);stroke(cx+2,head,cx-2,head+4,c,1.45f);
        }else{
            stroke(cx-4,head-2,cx,head+2,c,1.45f);stroke(cx,head+2,cx+4,head-2,c,1.45f);
        }
        if(!folded){
            const float first=head+34.f;
            if(lists.empty()){
                const bool failed=state==LoadState::Failed,empty=state==LoadState::Ready;
                const char* caption=failed?"加载失败，点击重试":empty?"还没有歌单":"正在加载…";
                if(failed&&hit("retry",{pad,first-17,w,34},caption).clicked)emit("playlists-refresh");
                if(condensed){
                    if(failed)icon(Icon::Refresh,34,first,17,muted);
                    else if(!empty)musicMark(34,first,14,muted,true);
                    else stroke(28,first,40,first,faint);
                }else label(24,first,caption,alpha(failed?accent:muted,opacity),body,side-39);
            }
            // Only request images for on-screen rows. Large libraries do not
            // fill the cover cache before the user scrolls to those albums.
            const float clipTop=(d()->GetClipRectMin().y-origin.y)/scale;
            const float clipBottom=(d()->GetClipRectMax().y-origin.y)/scale;
            const int start=std::max(0,int((clipTop-first)/39.f)-1);
            const int stop=std::min(int(lists.size()),int((clipBottom-first)/39.f)+2);
            for(int i=start;i<stop;++i){
                const auto& p=lists[i];
                const float cy=first+39*i;
                const bool active=u.page==Page::Playlist&&!discoveryDetail()&&!catalogDetail()&&s.selectedPlaylist.id==p.id;
                const char* name=p.title.empty()?"未命名歌单":p.title.c_str();
                ImGui::PushID(i);
                Box row{pad,cy-18,w,36};
                auto h=hit("collection",row,condensed||width(name,body)>side-75?name:nullptr,!p.id.empty());
                if(h.clicked){u.go(Page::Playlist);emit("open-playlist",p.id);}
                if(h.over&&ImGui::IsMouseClicked(ImGuiMouseButton_Right)&&!s.playlistWriting&&!p.id.empty()){
                    const auto mp=ImGui::GetMousePos();
                    u.songMenu.open=false;
                    u.searchOpen=u.searchFocus=u.editing=false;
                    u.playlistMenu={true,ImGui::GetFrameCount(),own,(mp.x-origin.x)/scale,(mp.y-origin.y)/scale,p.id,p.title};
                }
                if(!active&&h.hover>0)box(row,alpha(ink,.052f*h.hover),11);
                const float r=13.f+(caesarui::ReducedMotion()?0.f:h.hover);
                playlistPicture(p,{34-r,cy-r,2*r,2*r});
                if(!condensed)label(56,cy,name,alpha(active?accent:ink,opacity),body,side-74);
                ImGui::PopID();
            }
        }
        ImGui::PopID();
    }
    bool discoveryDetail() const {return s.selectedPlaylist.chart||s.selectedPlaylist.discovery;}
    bool catalogDetail() const {return s.selectedPlaylist.album||s.selectedPlaylist.artist;}
    void discoveryContent(float x,float y,float w) {
        const bool featured=u.curated;
        const auto& items=featured?s.discoverPlaylists:s.charts;
        const LoadState state=featured?s.discoverState:s.chartsState;
        const bool pending=state==LoadState::Loading||state==LoadState::Idle;
        const bool failed=state==LoadState::Failed;
        const float cy=y+23;
        const float goal=featured?1.f:0.f;
        u.discoverSlide=u.discoverSlide<0?goal:approach(u.discoverSlide,goal,22.f);
        for(int i=0;i<2;++i){
            const float left=x+(i?94.f:0.f),width=i?106.f:84.f;
            const bool selected=featured==bool(i);
            auto tab=hit(i?"curated":"charts",{left,cy-20,width,40});
            mid(left+width*.5f,cy,i?"精选歌单":"排行榜",selected||tab.over?ink:muted,medium,width);
            if(tab.clicked&&!selected){u.curated=!featured;u.enter=0.f;}
        }
        box({x+21.f+99.f*u.discoverSlide,cy+20,42+12.f*u.discoverSlide,2.8f},accent,1.4f);
        auto refresh=small("refresh-lists",x+w-19,cy,"刷新榜单和歌单",!pending);
        if(refresh.clicked)emit("discover-refresh");
        if(pending)musicMark(x+w-19,cy,16,muted,true);
        else icon(Icon::Refresh,x+w-19,cy,18,refresh.over?accent:muted);
        if(failed&&!items.empty()&&w>409)
            label(x+w-45,cy,"刷新失败，仍显示上次结果",muted,body,w-252,1);
        y+=66.f;
        if(items.empty()){
            const float center=x+w*.5f;
            if(pending)musicMark(center,y+45,33,accent,true);
            else icon(featured?Icon::Layers:Icon::Chart,center,y+45,30,accent);
            const char* message=pending?(featured?"正在加载精选歌单…":"正在加载排行榜…"):
                failed?(featured?"精选歌单加载失败":"排行榜加载失败"):(featured?"暂无精选歌单":"暂无榜单");
            mid(center,y+88,message,muted,medium,w);
            if(!pending&&cta("retry-discover",{center-55,y+114,110,34},"重新加载",false))emit("discover-refresh");
            ImGui::SetCursorScreenPos(v(x,y+160));ImGui::Dummy({1,1});return;
        }
        const auto top=(d()->GetClipRectMin().y-origin.y)/scale;
        const auto bottom=(d()->GetClipRectMax().y-origin.y)/scale;
        // Lilt's leading charts are landscape tiles; the full catalog uses
        // cover-first cards. Only request textures within the scroll window.
        auto open=[&](const ViewPlaylist& p){
            u.go(Page::Playlist);
            emit(featured?"open-discovery-playlist":"open-chart",p.id);
        };
        const int total=int(items.size());
        const int leading=featured?0:std::min(4,total);
        if(leading){
            const int cols=std::min(leading,w>=1136?4:w>=514?2:1);
            const float gap=16.f,cw=(w-gap*(cols-1))/cols;
            const float tile=shortView?92.f:108.f;
            for(int i=0;i<leading;++i){
                const Box b{x+(cw+gap)*(i%cols),y+(tile+gap)*(i/cols),cw,tile};
                if(b.bottom()<top||b.y>bottom)continue;
                const auto& p=items[i];
                ImGui::PushID(i);
                auto action=hit("open-chart",b,p.title.c_str(),!p.id.empty());
                if(action.clicked)open(p);
                const float lift=caesarui::ReducedMotion()?0.f:action.hover*(action.held?-1.f:3.f);
                const Box tileArea{b.x,b.y-lift,b.w,b.h};
                shade(tileArea,alpha(ink,.074f+.050f*action.hover),alpha(ink,.036f+.044f*action.hover),14);
                edge(tileArea,alpha(ink,.07f+.09f*action.hover),14,.75f);
                const float a=tile-24;
                const Box art{b.x+12,tileArea.y+12,a,a};
                shadow(art,12,.10f);playlistPicture(p,art);
                const float tx=art.end()+14,limit=b.end()-tx-16;
                const float midY=tileArea.midY();
                const auto desc=std::string_view(p.description).substr(0,p.description.find_first_of("\r\n"));
                const bool detail=!desc.empty()&&!shortView;
                std::string summary=p.creator;
                if(p.tracks>0)summary+=(summary.empty()?"":"  ·  ")+std::to_string(p.tracks)+" 首";
                const bool meta=!summary.empty();
                label(tx,midY-12.f*(meta+detail),p.title,action.over?accent:ink,medium,limit);
                if(meta)label(tx,midY+(detail?1:13),summary,muted,body,limit);
                if(detail)label(tx,midY+(meta?25:13),desc,muted,body,limit);
                ImGui::PopID();
            }
            y+=((leading+cols-1)/cols)*(tile+gap);
            if(total>leading){label(x,y+23,"更多榜单",ink,medium,w);y+=55.f;}
        }
        collectionGrid(x,y,w,items,leading,featured?180.f:165.f,false,open);
    }
    // Search, purchases and discovery share cover sizing, hover motion,
    // scroll extent and the same visible-row-only artwork requests.
    template<class OnOpen>
    void collectionGrid(float x,float y,float w,const std::vector<ViewPlaylist>& items,
                        int leading,float preferredWidth,bool portrait,OnOpen open) {
        const int total=int(items.size());
        const auto top=(d()->GetClipRectMin().y-origin.y)/scale;
        const auto bottom=(d()->GetClipRectMax().y-origin.y)/scale;
        const int remaining=total-leading;
        if(remaining>0){
            const float gap=w<560.f?14.f:20.f;
            const int cols=std::clamp(int((w+gap)/preferredWidth),2,9);
            const float a=std::min(214.f,(w-gap*(cols-1))/cols),pitch=a+71.f;
            const int firstCard=std::clamp(int(std::floor((top-y)/pitch))*cols,0,remaining);
            const int endCard=std::clamp((int(std::floor((bottom+6.f-y)/pitch))+1)*cols,0,remaining);
            for(int i=firstCard;i<endCard;++i){
                const float cx=x+(a+gap)*(i%cols),ty=y+pitch*(i/cols);
                if(ty+a+50<top||ty-6>bottom)continue;
                const auto& p=items[leading+i];
                ImGui::PushID(leading+i);
                auto action=hit("collection-cover",{cx,ty,a,a+48},width(p.title,body)>a?p.title.c_str():nullptr,!p.id.empty());
                if(action.clicked)open(p);
                const float lift=caesarui::ReducedMotion()?0.f:action.hover*(action.held?-1.f:4.f);
                const Box art{cx,ty-lift,a,a};
                shadow(art,portrait?.5f*a:13.f,.073f+.10f*action.hover);
                playlistPicture(p,art,portrait);
                if(action.hover>.01f){
                    const float ax=portrait?art.midX()+.32f*a:art.end()-23;
                    const float ay=portrait?art.midY()+.32f*a:art.bottom()-23;
                    disc(ax,ay,15,alpha(black,.53f*action.hover));
                    icon(Icon::ArrowRight,ax,ay,17,alpha(white,action.hover));
                }
                const float align=portrait?.5f:0.f;
                label(cx+a*align,ty+a+19,p.title,action.over?accent:ink,body,a,align);
                std::string info=p.creator;
                if(p.tracks>0)info+=(info.empty()?"":"  ·  ")+std::to_string(p.tracks)+" 首";
                label(cx+a*align,ty+a+40,info,muted,body,a,align);
                ImGui::PopID();
            }
            y+=((remaining+cols-1)/cols)*pitch;
        }
        ImGui::SetCursorScreenPos(v(x,y));ImGui::Dummy({1,1});
    }
    // Save the route rather than the current rows: the host swaps a single
    // playlist snapshot when an album or artist opens. Returning to an artist
    // restores the album grid, not the first tab, even for nested selections.
    void openCatalogDetail(bool artist,const std::string& mid) {
        if(mid.empty())return;
        const auto& p=s.selectedPlaylist;
        u.panel=Panel::None;u.songMenu.open=false;u.playlistMenu.open=false;
        if(u.page==Page::Playlist&&catalogDetail()&&p.artist==artist&&p.id==mid){
            u.go(Page::Playlist);return;
        }
        if(u.page!=Page::Playlist||!catalogDetail()){
            u.detailPath.clear();
            u.detailBack=u.page==Page::Playlist&&discoveryDetail()?Page::Discover:u.page;
        }
        Local::DetailRoute from;
        from.page=u.page;
        if(u.page==Page::Playlist){
            from.action=p.artist?"open-artist":p.album?"open-album":p.chart?"open-chart":
                        p.discovery?"open-discovery-playlist":"open-playlist";
            from.mid=p.id;
            if(p.artist)from.artistTab=u.artistTab;
        }else if(u.page==Page::Purchases)from.action="purchased";
        else if(u.page==Page::Radio)from.action="personal-fm";
        if(u.detailPath.size()>=24)u.detailPath.erase(u.detailPath.begin()+1);
        u.detailPath.push_back(std::move(from));
        u.artistTab=0;u.artistSlide=-1.f;
        u.go(Page::Playlist);emit(artist?"open-artist":"open-album",mid);
    }
    void backFromCatalog() {
        if(u.detailPath.empty()){u.go(u.detailBack);return;}
        auto from=std::move(u.detailPath.back());u.detailPath.pop_back();
        u.artistTab=from.artistTab;u.artistSlide=-1.f;
        u.go(from.page);
        if(!from.action.empty())emit(std::move(from.action),std::move(from.mid));
    }
    const char* catalogBackLabel() const {
        if(u.detailPath.empty())return "返回搜索结果";
        const auto& from=u.detailPath.back();
        if(from.action=="open-artist")return "返回歌手";
        if(from.action=="open-album")return "返回专辑";
        if(from.action=="open-chart")return "返回榜单";
        if(from.page==Page::Playlist)return "返回歌单";
        if(from.page==Page::Radio)return "返回私人漫游";
        if(from.page==Page::Purchases)return "返回已购音乐";
        if(from.page==Page::Results)return "返回搜索结果";
        return "返回上一页";
    }
    int catalogSelector(float x,float cy,float span,int count,int tab,float& slide,
                        const char* first,const char* second,const char* third=nullptr) {
        const Box tray{x,cy-18,span*count,36};
        box(tray,alpha(ink,s.dark?.075f:.059f),18);
        slide=slide<0.f?float(tab):approach(slide,float(tab),25.f);
        const Box segment{x+3.f+slide*span,cy-15,span-6,30};
        if(!refract(segment,15,GlassRole::Sidebar))box(segment,tint,15);
        else if(glassColor(GlassRole::Sidebar,true))box(segment,alpha(paint,.16f),15);
        int result=tab;
        for(int i=0;i<count;++i){
            const Box b{x+span*i,cy-18,span,36};
            ImGui::PushID(i);
            const auto h=hit("category",b);
            if(i!=tab&&h.hover>0)box({b.x+3,b.y+3,b.w-6,b.h-6},alpha(ink,.056f*h.hover),15);
            mid(b.midX(),cy,i==0?first:i==1?second:third,i==tab?accent:h.over?ink:muted,body,span-11);
            if(h.clicked)result=i;
            ImGui::PopID();
        }
        return result;
    }
    void catalogContent(float x,float y,float w,bool purchases) {
        // Keep each tab's scroll child alive independently. A new search only
        // resets positions; it never creates a permanent ImGui window per query.
        const int tab=purchases?u.purchaseTab:u.searchTab;
        const int count=purchases?2:3;
        const bool songs=tab==0,artist=!purchases&&tab==1;
        const auto& tracks=purchases?s.playlistTracks:s.results;
        const auto& cards=purchases?s.purchasedAlbums:artist?s.searchArtists:s.searchAlbums;
        const LoadState state=purchases?(songs?s.playlistState:s.purchasedAlbumsState):
            artist?s.searchArtistsState:!songs?s.searchAlbumsState:
            s.searchState==SearchState::Loading?LoadState::Loading:
            s.searchState==SearchState::Failed?LoadState::Failed:LoadState::Ready;
        const bool pending=state==LoadState::Loading||state==LoadState::Idle,failed=state==LoadState::Failed;
        const size_t found=songs?tracks.size():cards.size();
        const bool playable=songs&&!pending&&!failed&&found>0;
        const bool compact=shortView||w<560;
        const float cy=y+(compact?60.f:69.f);
        const std::string heading=purchases?"已购音乐":u.submitted.empty()?"搜索结果":"“"+u.submitted+"”";
        label(x,y+20,heading,ink,w<450.f?medium:title,w-(playable?137.f:0.f));
        if(playable&&cta("play-catalog",{x+w-122,y+2,122,36},"播放全部",true,true))
            emit("play",purchases?"playlist":"results",0);
        const float span=std::min(72.f,(w-95.f)/count);
        float& slide=purchases?u.purchaseSlide:u.searchSlide;
        const int nextTab=catalogSelector(x,cy,span,count,tab,slide,"单曲",purchases?"专辑":"歌手","专辑");
        if(nextTab!=tab){
            if(purchases)u.purchaseTab=nextTab;
            else {
                u.searchTab=nextTab;
                // The host keys its result cache by (category, query).
                // Ready for an older query does not mean ready for this one.
                if(!u.submitted.empty()&&nextTab>0)emit(nextTab==1?"search-artists":"search-albums",u.submitted);
            }
        }
        if(found>0&&!pending&&!failed)
            label(x+span*count+16,cy,std::to_string(found)+(songs?" 首歌曲":artist?" 位歌手":" 张专辑"),
                  muted,body,w-span*count-16);
        y=cy+(compact?34.f:39.f);
        if(pending||failed||found==0){
            const float center=x+w*.5f;
            if(pending)musicMark(center,y+36,28,accent,true);
            else icon(failed?Icon::Refresh:artist?Icon::Compass:Icon::Layers,center,y+36,27,accent);
            std::string_view message;
            if(pending)message=purchases?"正在加载已购音乐…":"正在搜索…";
            else if(failed){
                if(purchases)message=songs?"已购单曲加载失败":"已购专辑加载失败";
                else if(songs&&!s.searchNotice.empty())message=s.searchNotice;
                else message=artist?"歌手搜索失败":songs?"歌曲搜索失败":"专辑搜索失败";
            }else if(purchases)message=songs?"暂无已购单曲":"暂无已购专辑";
            else message=artist?"没有找到相关歌手":songs?"没有找到相关歌曲":"没有找到相关专辑";
            mid(center,y+77,message,muted,medium,w);
            if(failed&&(purchases||!u.submitted.empty())&&
               cta("retry-catalog",{center-58,y+102,116,36},purchases?"重新加载":"重试搜索",false)){
                if(purchases)emit(songs?"purchased":"purchased-albums");
                else emit(songs?"search":artist?"search-artists":"search-albums",u.submitted);
            }
            ImGui::SetCursorScreenPos(v(x,y+(failed?147.f:102.f)));ImGui::Dummy({1,1});
        }else if(songs)rows(tracks,purchases?"playlist":"results",x-7,y,w+14);
        else collectionGrid(x,y,w,cards,0,artist?154.f:178.f,artist,[&](const ViewPlaylist& p){
            openCatalogDetail(artist,p.id);
        });
    }
    void radioContent(float x,float y,float w) {
        const auto& songs=s.playlistTracks;
        const bool loading=s.playlistState==LoadState::Loading||s.playlistState==LoadState::Idle;
        const bool failed=s.playlistState==LoadState::Failed;
        const bool play=!loading&&!failed&&!songs.empty();
        label(x,y+24,"私人漫游",ink,w<440.f?medium:title,w-(play?229.f:104.f));
        const int count=std::min(5,int(songs.size()));
        label(x,y+56,play?"已选 "+std::to_string(count)+" 首 · 听完自动接下一批":"根据你的听歌喜好推荐",muted,body,w);
        if(!loading&&cta("more-radio",{x+w-(play?223.f:91.f),y+5,91,36},"换一批",false)){
            u.resetRadio=true;emit("personal-fm");
        }
        if(play&&cta("play-radio",{x+w-121,y+5,121,36},"播放全部",true,true))emit("play","playlist",0);
        y+=89.f;
        if(play)rows(songs,"playlist",x-7,y,w+14,false,count);
        else{
            musicMark(x+w*.5f,y+43,30,accent,loading);
            mid(x+w*.5f,y+84,loading?"正在为你选歌…":failed?"私人漫游加载失败，请换一批再试":"暂时没有推荐歌曲",muted,medium,w);
            ImGui::SetCursorScreenPos(v(x,y+109));ImGui::Dummy({1,1});
        }
    }
    void localContent(float x,float y,float w) {
        const auto& songs=s.localTracks;
        const bool scanning=s.localScanning;
        const float bw1=104.f,bw2=96.f,gap=8.f;
        float right=x+w;
        bool playAll=false,folder=false,files=false;
        if(!songs.empty()){playAll=cta("local-play",{right-122,y+10,122,38},"播放全部",true,true);right-=130.f;}
        if(!scanning){
            folder=cta("local-folder",{right-bw1,y+12,bw1,36},"导入文件夹",false,false);right-=bw1+gap;
            files=cta("local-files",{right-bw2,y+12,bw2,36},"导入文件",false,false);right-=bw2+gap;
        }
        const float headW=std::max(120.f,right-x-12.f);
        label(x,y+24,"本地音乐",ink,w<440.f?medium:title,headW);
        const std::string sub=scanning?"正在扫描本地音乐…":!s.localNotice.empty()?s.localNotice:
            songs.empty()?"导入电脑里的音乐文件，离线也能播放":std::to_string(songs.size())+" 首本地歌曲";
        label(x,y+56,sub,muted,body,headW);
        if(playAll)emit("play","local",0);
        if(folder)emit("local-import-folder");
        if(files)emit("local-import");
        y+=89.f;
        if(songs.empty()){
            const float cx=x+w*.5f;
            musicMark(cx,y+40,32,accent,scanning);
            mid(cx,y+84,scanning?"正在扫描音乐文件…":"还没有本地音乐",muted,medium,w);
            if(!scanning){
                if(cta("local-empty-files",{cx-118,y+112,112,38},"导入文件",true,false))emit("local-import");
                if(cta("local-empty-folder",{cx+6,y+112,112,38},"导入文件夹",false,false))emit("local-import-folder");
            }
            ImGui::SetCursorScreenPos(v(x,y+168));ImGui::Dummy({1,1});
        } else rows(songs,"local",x-7,y,w+14);
    }
    void listenStatsContent(float x,float y,float w) {
        const auto& st=s.listenStats;
        const auto& sv=s.listenServer;
        auto fmtDuration=[](double sec) {
            const long long total=std::max(0LL,std::llround(sec));
            const long long h=total/3600,m=(total%3600)/60,ss=total%60;
            char buf[48];
            if(h>0)std::snprintf(buf,sizeof(buf),"%lld:%02lld:%02lld",h,m,ss);
            else std::snprintf(buf,sizeof(buf),"%lld:%02lld",m,ss);
            return std::string(buf);
        };
        auto fmtDateTime=[](std::int64_t epoch) {
            std::time_t t=static_cast<std::time_t>(epoch);std::tm lt{};localtime_s(&lt,&t);
            char buf[32];std::snprintf(buf,sizeof(buf),"%02d-%02d %02d:%02d",lt.tm_mon+1,lt.tm_mday,lt.tm_hour,lt.tm_min);
            return std::string(buf);
        };
        auto shortDate=[](const std::string& date) {
            return date.size()>=10?date.substr(5):date;
        };
        auto stateText=[](listensync::SyncState state)->const char* {
            switch(state){
                case listensync::SyncState::LocalRecorded:return "本地已记录";
                case listensync::SyncState::UploadPending:return "等待上传";
                case listensync::SyncState::UploadAccepted:return "上传已接受";
                case listensync::SyncState::ServerVerified:return "已核对入账";
                case listensync::SyncState::UploadFailed:return "上传失败";
            }
            return "本地已记录";
        };
        auto humanError=[&](const listensync::PlaySession& r)->std::string {
            if(r.deliveryUnknown)return "上传结果未知，系统不会盲目重试";
            if(r.lastErrorClass=="auth")return "登录状态失效，需要重新登录";
            if(r.lastErrorClass=="risk_control")return "服务端风控或频率限制";
            if(r.lastErrorClass=="network")return "网络连接异常";
            if(r.lastErrorClass=="tls")return "安全连接失败";
            if(r.lastErrorClass=="server_rejected")return "服务端未接受本次上传";
            if(r.lastErrorClass=="protocol"||r.lastErrorClass=="crypto"||r.lastErrorClass=="compression"||r.lastErrorClass=="multipart")return "上传数据编码异常";
            return "上传任务异常";
        };
        auto observe=[&](const std::string& text){if(s.observeGlyph&&!text.empty())s.observeGlyph(text);};
        auto badgeWidth=[&](const char* text,bool spinner) {
            return std::clamp(width(text,body)+24.f+(spinner?12.f:0.f),70.f,140.f);
        };
        auto drawBadge=[&](float bx,float by,float bw,const char* text,C fg,C bg,bool spinner=false) {
            Box b{bx,by,bw,22};
            box(b,bg,11);
            if(spinner){
                if(!caesarui::ReducedMotion()){
                    const float phase=float(ImGui::GetTime())*6.f;
                    d()->PathArcTo(v(bx+12,by+11),4.5f*scale,phase,phase+pi*1.44f,12);
                    d()->PathStroke(fg,0,1.5f*scale);
                }else disc(bx+12,by+11,2.2f,fg);
            }
            label(bx+bw*.5f+(spinner?5.f:0.f),by+11,text,fg,body,bw-14-(spinner?10.f:0.f),.5f,false);
        };
        auto drawMetricCard=[&](Box b,const std::string& heading,const std::string& value,const std::string& sub,bool serverTint) {
            const bool glass=refract(b,15,GlassRole::Home,1.f);
            if(glass){
                clearVeil(b,15,.65f);
                if(serverTint)box(b,alpha(accent,.035f),15);
            }else{
                const C face=serverTint?mix(surface,accent,.045f):mix(surface,ink,.02f);
                box(b,face,15);edge(b,alpha(ink,.08f),15);
            }
            observe(heading);observe(value);observe(sub);
            label(b.x+20,b.y+28,heading,muted,body,b.w-40);
            label(b.x+20,b.y+64,value,ink,title,b.w-40);
            label(b.x+20,b.y+94,sub,faint,body,b.w-40);
        };

        const float topW=std::max(140.f,w-150.f);
        label(x,y+26,"听歌统计",ink,w<440.f?medium:title,topW);
        label(x,y+62,"本地统计仅保存在本机；服务端数据来自网易云账号",muted,body,topW);
        if(cta("listen-refresh",{x+w-132,y+14,132,38},"刷新服务端",false))emit("listen-stats-refresh");
        y+=104.f;

        // A. Local overview
        label(x,y+14,"听歌概览",ink,medium,w);
        y+=46.f;
        const float gap=16.f;
        const int cols=w>=760.f?4:2;
        const float cw=std::max(1.f,(w-gap*(cols-1))/cols);
        const float ch=112.f;
        const std::string localTitles[4]={"今日播放次数","今日有效播放次数","今日听歌时长","本周听歌时长"};
        const std::string localValues[4]={std::to_string(st.todayPlayedSongs),std::to_string(st.todayValidPlays),fmtDuration(st.todaySeconds),fmtDuration(st.weekSeconds)};
        const std::string localSubs[4]={"首 · 本地","次 · 本地","本地统计","本周一至今"};
        for(int i=0;i<4;++i){
            Box b{x+(i%cols)*(cw+gap),y+(i/cols)*(ch+gap),cw,ch};
            drawMetricCard(b,localTitles[i],localValues[i],localSubs[i],false);
        }
        y+=((4+cols-1)/cols)*(ch+gap);
        std::string syncLine="待上传 "+std::to_string(st.pendingCount)+" · 已接受待核对 "+std::to_string(st.acceptedUnverifiedCount)+
            " · 上传失败 "+std::to_string(st.failedCount);
        if(st.lastAcceptedAt>0)syncLine+=" · 最近接受 "+fmtDateTime(st.lastAcceptedAt);
        if(st.lastVerifiedAt>0)syncLine+=" · 最近核对 "+fmtDateTime(st.lastVerifiedAt);
        observe(syncLine);
        label(x,y+4,syncLine,muted,body,w);
        y+=48.f;

        // B. Server statistics
        label(x,y+18,"网易云服务端",ink,medium,w-170.f);
        {
            const std::string tag="账号数据";
            const float tagW=std::min(92.f,width(tag,body)+22.f);
            const float tagX=x+std::min(w-110.f,width("网易云服务端",medium)+12.f);
            Box tb{tagX,y+6,tagW,22};
            box(tb,alpha(accent,.10f),11);
            label(tb.midX(),tb.midY(),tag,accent,body,tagW-8,.5f,false);
        }
        y+=30.f;
        if(!s.signedIn){
            mid(x+w*.5f,y+22,"登录网易云账号后可读取服务端听歌数据",muted,body,w);
            y+=54.f;
        }else if(s.listenServerState==LoadState::Loading||s.listenServerState==LoadState::Idle){
            const bool loading=s.listenServerState==LoadState::Loading;
            if(loading)musicMark(x+12,y+18,16,accent,true);
            const std::string msg=loading?"正在读取网易云数据…":"打开本页或点击刷新读取网易云数据";
            observe(msg);
            label(x+(loading?30.f:0.f),y+18,msg,muted,body,w-(loading?30.f:0.f));
            y+=48.f;
        }else if(s.listenServerState==LoadState::Failed){
            label(x,y+12,"服务端数据读取失败",ink,body,w);
            if(!sv.error.empty()){
                observe(sv.error);
                const float h=paragraphHeight(sv.error,body,w);
                paragraph(x,y+28,sv.error,muted,body,w);
                y+=28+h+10;
            }else y+=44.f;
        }else{
            const int scols=w>=900.f?5:(w>=560.f?3:2);
            const float sg=16.f,sw=std::max(1.f,(w-sg*(scols-1))/scols),sh=112.f;
            const std::string sTitles[5]={"本周听歌时长","本月听歌时长","累计听歌时长","最近播放","本周排行歌曲"};
            const std::string sValues[5]={fmtDuration(double(sv.weekMinutes)*60.0),fmtDuration(double(sv.monthMinutes)*60.0),fmtDuration(double(sv.totalDurationSeconds)),std::to_string(sv.recentTotal),std::to_string(sv.weekRanking.size())};
            const std::string sSubs[5]={std::to_string(sv.weekListenDays)+" 天","服务端统计","服务端累计","条","首 · 本周榜单"};
            for(int i=0;i<5;++i){
                Box b{x+(i%scols)*(sw+sg),y+(i/scols)*(sh+sg),sw,sh};
                drawMetricCard(b,sTitles[i],sValues[i],sSubs[i],true);
            }
            y+=((5+scols-1)/scols)*(sh+sg);
            if(!sv.error.empty()){
                observe(sv.error);
                const std::string note="部分服务端数据读取失败："+sv.error;
                const float h=paragraphHeight(note,body,w);
                paragraph(x,y,note,muted,body,w);
                y+=h+8;
            }
        }

        // C. Recent listening sessions
        y+=16.f;
        label(x,y,"最近听歌记录",ink,medium,w-110.f);
        label(x+w,y,"共 "+std::to_string(st.recentSessions.size())+" 条",faint,body,100,1);
        y+=32.f;
        if(st.recentSessions.empty()){
            mid(x+w*.5f,y+28,"还没有听歌记录",muted,body,w);
            y+=64.f;
        }else{
            const bool wide=w>=720.f;
            const float rowH=wide?96.f:120.f;
            for(int i=0;i<int(st.recentSessions.size());++i){
                const auto& r=st.recentSessions[i];
                const bool failed=r.syncState==listensync::SyncState::UploadFailed;
                const bool abnormal=r.recovered||r.clockAnomaly;
                const bool hasDetail=failed||abnormal;
                const bool expanded=hasDetail&&u.listenErrorSession==r.sessionId;
                const bool uploading=s.listenUploadingId==r.sessionId&&r.syncState==listensync::SyncState::UploadPending;
                const std::string title=r.title.empty()?"未知歌曲":r.title;
                const std::string artist=r.artist.empty()?"未知歌手":r.artist;
                const std::string when=fmtDateTime(r.startedAt);
                const char* stText=uploading?"上传中":stateText(r.syncState);
                C stFg=muted,stBg=alpha(muted,.10f);
                if(uploading){stFg=accent;stBg=alpha(accent,.10f);}
                else if(r.syncState==listensync::SyncState::UploadPending){stFg=mix(muted,accent,.35f);stBg=alpha(stFg,.10f);}
                else if(r.syncState==listensync::SyncState::UploadAccepted){stFg=accent;stBg=alpha(accent,.11f);}
                else if(r.syncState==listensync::SyncState::ServerVerified){
                    stFg=s.dark?rgb(0x67c58f):rgb(0x2e8b5a);stBg=alpha(stFg,.12f);
                }else if(r.syncState==listensync::SyncState::UploadFailed){
                    stFg=s.dark?rgb(0xe08585):rgb(0xb94c4c);stBg=alpha(stFg,.10f);
                }
                const C abnormalFg=s.dark?rgb(0xd2b36a):rgb(0x9a7a2e);
                const float detailW=hasDetail?48.f:0.f;
                const float statusW=badgeWidth(stText,uploading);
                const float abnormalW=abnormal?badgeWidth("记录异常",false):0.f;
                const float rightBlockW=std::max(statusW,abnormal?abnormalW:0.f);
                const float rightEdge=x+w-12.f;
                const float statusX=rightEdge-detailW-8.f-rightBlockW;

                ImGui::PushID(r.sessionId.c_str());
                float leftX,leftW,midX=0.f,midW=0.f;
                if(wide){
                    midW=std::clamp(w*.24f,150.f,220.f);
                    midX=statusX-16.f-midW;
                    leftX=x+48.f;
                    leftW=std::max(80.f,midX-leftX-12.f);
                }else{
                    leftX=x+44.f;
                    leftW=std::max(70.f,statusX-leftX-12.f);
                }
                Box row{x,y,w,rowH};
                auto rowHit=hit("listen-row",{x,y,w-detailW,rowH});
                if(rowHit.clicked&&hasDetail)u.listenErrorSession=expanded?"":r.sessionId;
                if(rowHit.hover>0)box(row,alpha(ink,rowHit.hover*.049f),11);
                if(rowHit.over&&ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)&&
                   (width(title,body)>leftW||width(artist+" · "+when,body)>leftW))
                    ImGui::SetTooltip("%s\n%s · %s",title.c_str(),artist.c_str(),when.c_str());
                label(x+14,y+(wide?rowH*.5f:22.f),std::to_string(i+1),faint,body,26,.5f,false);
                if(wide){
                    observe(title);observe(artist+" · "+when);
                    label(leftX,y+32,title,ink,body,leftW);
                    label(leftX,y+56,artist+" · "+when,muted,body,leftW);
                    const std::string dur="实际 "+fmtDuration(r.actualListenSeconds)+" / 总时长 "+fmtDuration(r.durationSeconds);
                    observe(dur);
                    label(midX,y+32,dur,muted,body,midW-46);
                    const std::string pct=std::to_string(int(std::llround(std::clamp(r.completionRatio,0.0,1.0)*100.0)))+"%";
                    observe(pct);
                    label(midX+midW,y+32,pct,ink,body,42,1);
                    Box bar{midX,y+54,midW,4};
                    box(bar,alpha(ink,.10f),2);
                    const float fill=std::clamp(float(r.completionRatio),0.f,1.f);
                    if(fill>0.f)box({midX,y+54,std::max(2.f,midW*fill),4},alpha(accent,.72f),2);
                    drawBadge(statusX+(rightBlockW-statusW)*.5f,y+20,statusW,stText,stFg,stBg,uploading);
                    if(abnormal)drawBadge(statusX+(rightBlockW-abnormalW)*.5f,y+50,abnormalW,"记录异常",abnormalFg,alpha(abnormalFg,.10f));
                }else{
                    observe(title);observe(artist+" · "+when);
                    label(leftX,y+24,title,ink,body,leftW);
                    label(leftX,y+50,artist+" · "+when,muted,body,leftW);
                    const std::string dur="实际 "+fmtDuration(r.actualListenSeconds)+" / 总时长 "+fmtDuration(r.durationSeconds);
                    const std::string pct=std::to_string(int(std::llround(std::clamp(r.completionRatio,0.0,1.0)*100.0)))+"%";
                    observe(dur);observe(pct);
                    label(leftX,y+80,dur,muted,body,w-44-48);
                    label(x+w-12,y+80,pct,ink,body,42,1);
                    Box bar{leftX,y+98,std::max(20.f,w-44-12),4};
                    box(bar,alpha(ink,.10f),2);
                    const float fill=std::clamp(float(r.completionRatio),0.f,1.f);
                    if(fill>0.f)box({leftX,y+98,std::max(2.f,bar.w*fill),4},alpha(accent,.72f),2);
                    drawBadge(statusX+(rightBlockW-statusW)*.5f,y+14,statusW,stText,stFg,stBg,uploading);
                    if(abnormal)drawBadge(statusX+(rightBlockW-abnormalW)*.5f,y+48,abnormalW,"记录异常",abnormalFg,alpha(abnormalFg,.10f));
                }
                if(hasDetail){
                    auto dh=hit("listen-detail",{x+w-44,y,44,rowH});
                    if(dh.clicked)u.listenErrorSession=expanded?"":r.sessionId;
                    if(dh.hover>0)box({x+w-44,y,44,rowH},alpha(ink,dh.hover*.055f),10);
                    label(x+w-28,y+(wide?48.f:40.f),expanded?"收起":"详情",muted,body,40,.5f);
                }
                if(!expanded&&i+1<int(st.recentSessions.size()))
                    stroke(x,y+rowH-1,x+w,y+rowH-1,alpha(ink,.05f),1);
                y+=rowH;
                if(expanded){
                    const float panelX=x+48.f,panelW=w-48.f-12.f;
                    const float innerX=panelX+16.f,innerW=std::max(80.f,panelW-32.f);
                    const std::string human=humanError(r);
                    const std::string tech=std::string("通道 ")+(r.uploadChannel==int(listensync::UploadChannel::Weblog)?"WebLog":"scrobble_v1")+
                        " · 错误类型 "+(r.lastErrorClass.empty()?"未知":r.lastErrorClass)+
                        (r.uploadHttpStatus>0?" · HTTP "+std::to_string(r.uploadHttpStatus):"")+
                        (r.uploadServerCode>0?" · 服务端码 "+std::to_string(r.uploadServerCode):"");
                    const std::string raw=r.lastError.empty()?"无底层错误文本":r.lastError;
                    const std::string retry="重试次数 "+std::to_string(r.retryCount)+" · 最近尝试 "+(r.lastAttemptAt>0?fmtDateTime(r.lastAttemptAt):"—")+
                        (r.deliveryUnknown?" · 结果未知":"");
                    const bool canRetry=r.syncState==listensync::SyncState::UploadFailed&&!r.deliveryUnknown&&
                        r.lastErrorClass!="auth"&&r.lastErrorClass!="risk_control"&&s.signedIn;
                    const float hTech=paragraphHeight(tech,body,innerW);
                    const float hRaw=paragraphHeight(raw,body,innerW);
                    const float panelH=12.f+20.f+4.f+hTech+8.f+hRaw+8.f+20.f+(canRetry?8.f+32.f:0.f)+12.f;
                    Box panel{panelX,y+4,panelW,panelH};
                    box(panel,alpha(surface,.55f),11);edge(panel,alpha(ink,.07f),11);
                    float py=panel.y+12.f;
                    observe(human);label(innerX,py+10,human,ink,body,innerW);py+=20.f+4.f;
                    observe(tech);paragraph(innerX,py,tech,muted,body,innerW);py+=hTech+8.f;
                    observe(raw);paragraph(innerX,py,raw,faint,body,innerW);py+=hRaw+8.f;
                    observe(retry);label(innerX,py+10,retry,muted,body,innerW);py+=20.f;
                    if(canRetry){
                        if(cta("listen-retry",{panel.x+panelW-12.f-112.f,panel.y+panelH-12.f-32.f,112.f,32.f},"重新上传",false))
                            emit("listen-record-retry",r.sessionId);
                    }
                    y+=4.f+panelH+8.f;
                }else y+=8.f;
                ImGui::PopID();
            }
        }

        // F. Daily statistics
        y+=14.f;
        label(x,y+10,"每日统计（最近 7 天）",ink,medium,w);
        y+=40.f;
        if(st.days.empty()){
            label(x,y,"暂无每日统计",muted,body,w);
            y+=28.f;
        }else{
            const float dateW=std::clamp(w*.14f,72.f,112.f);
            const float statW=std::max(44.f,(w-dateW)/3.f);
            label(x+6,y,"日期",faint,body,dateW);
            label(x+dateW+statW*.5f,y,"播放",faint,body,statW,.5f);
            label(x+dateW+statW*1.5f,y,"有效",faint,body,statW,.5f);
            label(x+dateW+statW*2.5f,y,"时长",faint,body,statW,.5f);
            y+=30.f;
            for(size_t i=0;i<st.days.size();++i){
                const auto& d=st.days[i];
                const bool recent=i==0;
                Box row{x,y,w,44};
                if(recent)box(row,alpha(accent,.055f),10);
                const std::string date=shortDate(d.date);
                const std::string played=std::to_string(d.played)+" 首";
                const std::string valid=std::to_string(d.valid)+" 次";
                const std::string dur=fmtDuration(d.seconds);
                observe(date);observe(played);observe(valid);observe(dur);
                label(x+8,y+22,date,recent?ink:muted,body,dateW-8);
                label(x+dateW+statW*.5f,y+22,played,ink,body,statW-4,.5f,false);
                label(x+dateW+statW*1.5f,y+22,valid,ink,body,statW-4,.5f,false);
                label(x+dateW+statW*2.5f,y+22,dur,muted,body,statW-4,.5f,false);
                y+=44.f;
            }
            y+=14.f;
        }

        // Bottom safe gap; content() still appends its global bar-height spacer.
        y+=26.f;
        label(x,y,"说明：服务端数据按需读取；接口回执（200）不等于网易云已实际入账，请以服务端数据为准。",faint,body,w);
        y+=24.f;
        ImGui::SetCursorScreenPos(v(x,y));ImGui::Dummy({1,1});
    }

    void playlistContent(float x,float y,float w) {
        const auto& p=s.selectedPlaylist;
        const bool loading=s.playlistState==LoadState::Loading||s.playlistState==LoadState::Idle;
        const bool failed=s.playlistState==LoadState::Failed;
        const float a=w<560.f||shortView?66.f:88.f;
        const bool compact=w<560.f;
        const bool catalog=catalogDetail();
        const float back=discoveryDetail()||catalog?43.f:0.f;
        if(back>0){
            const float cx=x+16,cy=y+6+a*.5f;
            const char* to=catalog?catalogBackLabel():
                                   p.chart?"返回排行榜":"返回精选歌单";
            auto nav=small("back-to-list",cx,cy,to,true,34);
            if(nav.clicked){
                if(catalog)backFromCatalog();
                else {u.curated=p.discovery;u.go(Page::Discover);}
            }
            C c=readableInk(cx,cy,nav.over?accent:muted);
            stroke(cx+2.5f,cy-6,cx-3.5f,cy,c,1.7f);stroke(cx-3.5f,cy,cx+2.5f,cy+6,c,1.7f);
        }
        const float textX=x+a+17.f+back,limit=w-a-20.f-(compact?0.f:132.f)-back;
        playlistPicture(p,{x+back,y+6,a,a},p.artist);
        const std::string_view name=p.title.empty()?std::string_view(p.artist?"歌手":p.album?"专辑":"歌单"):std::string_view(p.title);
        label(textX,y+24,name,ink,compact?medium:title,limit);
        const auto count=s.playlistTracks.empty()?std::max(0,p.tracks):int(s.playlistTracks.size());
        std::string summary=p.album?"专辑  ·  ":p.artist?"歌手  ·  ":"";
        if(!p.creator.empty()&&p.creator!=p.title)summary+=p.creator+"  ·  ";
        summary+=loading?"正在加载…":failed?"未能加载歌曲":std::to_string(count)+(p.artist?" 首热门歌曲":" 首歌曲");
        label(textX,y+(a<80?53:59),summary,muted,body,limit);
        if(a>=80&&!p.description.empty()) {
            std::string_view desc=p.description;
            desc=desc.substr(0,desc.find_first_of("\r\n"));
            label(textX,y+83,desc,muted,body,limit);
        }
        const bool albums=p.artist&&u.artistTab==1;
        const bool play=!albums&&!s.playlistTracks.empty()&&!loading&&!failed;
        if(play){
            // On short windows the play button shares the selector row so
            // toggling artist tabs never shifts either button under the mouse.
            const float playX=compact&&!p.artist?x:x+w-122;
            const float playY=!compact?y+25:p.artist?y+a+25:y+a+19;
            if(cta("play-all-playlist",{playX,playY,122,37},"播放全部",true,true))
                emit("play","playlist",0);
        }
        y+=a+29.f+(play&&compact&&!p.artist?48.f:0.f);
        if(p.artist){
            const float cy=y+14.f;
            u.artistTab=catalogSelector(x,cy,94.f,2,u.artistTab,u.artistSlide,"热门歌曲","专辑");
            if(albums&&s.artistAlbumsState==LoadState::Ready&&!s.artistAlbums.empty())
                label(x+204,cy,std::to_string(s.artistAlbums.size())+" 张专辑",muted,body,w-204);
            y+=52.f;
            if(albums){
                if(s.artistAlbumsState==LoadState::Ready&&!s.artistAlbums.empty()){
                    collectionGrid(x,y,w,s.artistAlbums,0,178.f,false,[&](const ViewPlaylist& album){
                        openCatalogDetail(false,album.id);
                    });
                }else{
                    const float cx=x+.5f*w;
                    const bool waiting=s.artistAlbumsState==LoadState::Loading||s.artistAlbumsState==LoadState::Idle;
                    const bool retry=s.artistAlbumsState==LoadState::Failed;
                    if(waiting)musicMark(cx,y+34,27,accent,true);
                    else icon(retry?Icon::Refresh:Icon::Layers,cx,y+34,28,accent);
                    mid(cx,y+74,waiting?"正在加载专辑…":retry?"专辑加载失败":"这位歌手还没有专辑",muted,medium,w);
                    if(retry&&!p.id.empty()&&cta("retry-albums",{cx-55,y+99,110,35},"重新加载",false))
                        emit("artist-albums",p.id);
                    ImGui::SetCursorScreenPos(v(x,y+(retry?142.f:99.f)));ImGui::Dummy({1,1});
                }
                return;
            }
        }
        if(play)rows(s.playlistTracks,"playlist",x-7,y,w+14);
        else{
            const float center=x+.5f*w;
            musicMark(center,y+38,32,accent,loading);
            const char* message=loading?"正在加载歌曲…":failed?
                (p.album?"专辑加载失败":p.artist?"歌手信息加载失败":"歌单加载失败"):
                p.album?"这张专辑还没有歌曲":p.artist?"暂无热门歌曲":"这个歌单里还没有歌曲";
            mid(center,y+81,message,muted,medium,w);
            if(failed&&!p.id.empty()&&cta("retry-playlist",{center-55,y+107,110,34},"重新加载",false))
                emit(p.album?"open-album":p.artist?"open-artist":"playlist-retry",p.id);
            ImGui::SetCursorScreenPos(v(x,y+(failed?152.f:110.f)));ImGui::Dummy({1,1});
        }
    }
    void glassWordmark(float x,float cy,float maxW) const {
        using namespace music::brand::wordmark;
        const float h=std::min(14.5f,(maxW-2.f)/aspect);
        // Do not crush the letter interiors while the sidebar is folding.
        const float opacity=sat((h-11.6f)/1.15f);
        if(opacity<=0.f)return;
        const auto offset=ImVec2{std::round(origin.x+x*scale),
            std::round(origin.y+(cy-h*.5f)*scale)};
        const float px=h*scale;
        const auto primary=readableInk(x+h*aspect*.5f,cy,ink,h*aspect);
        const bool light=luminance(primary)>.5f;
        const C bevel=light?rgb(0x0d1821):rgb(0xf7fdff);
        const C edge=light?rgb(0xe7f7ff):rgb(0x314653);
        std::array<ImVec2,std::size(outline)> points;
        auto pass=[&](ImVec2 shift,C color,float weight) {
            for(size_t i=0;i<points.size();++i)
                points[i]={offset.x+outline[i][0]*px+shift.x,offset.y+outline[i][1]*px+shift.y};
            size_t i=0;
            for(int count:contours){
                d()->AddPolyline(points.data()+i,count,color,ImDrawFlags_Closed,weight);
                i+=size_t(count);
            }
        };
        // Closed contour strokes only. No glyph or counter is filled, so the
        // underlying wallpaper stays visible even at fractional DPI scales.
        pass({0.f,.46f*scale},alpha(bevel,.62f*opacity),std::max(1.f,1.35f*scale));
        pass({0.f,0.f},alpha(edge,.84f*opacity),std::max(.85f,.90f*scale));
    }
    void sidebar(float libraryOpacity) {
        const float x=34, opacity=sat((side-104.f)/73.f);
        const float logoY=s.customChrome?23.f:31.f;
        Box logo{x-14,logoY-14,28,28};
        if(const auto mark=s.texture?s.texture("brand:glass",28*scale):ImTextureID{})
            d()->AddImage(mark,at(logo),to(logo));
        else musicMark(x,logoY,17,accent);
        glassWordmark(54.f,logoY,side-59.f);
        // All modules share one sheet. A small tonal ramp separates navigation
        // from content without a fixed vertical rule or a second refracted edge.
        const float top=chromeHeight(),height=H-top;
        shade({0,top,side,height},alpha(rail,faceOpacity()*.32f),alpha(rail,0),0,true);

        const float accountY=86;
        Box profile{10,accountY-25,side-20,50};
        auto user=hit("account",profile,s.signedIn?"我的账号":"扫码登录网易云音乐");
        if(user.hover>.01f)box(profile,alpha(ink,.052f*user.hover),13);
        if(user.clicked)account();
        const float radius=16.f+user.hover*(caesarui::ReducedMotion()?0.f:1.f);
        accountPortrait(x,accountY,radius);
        if(opacity>.005f) {
            const char* title=s.signedIn?(s.user.empty()?"我的账号":s.user.c_str()):"登录网易云音乐";
            label(60,accountY,title,alpha(ink,opacity),body,side-96);
            icon(Icon::ChevronDown,side-24,accountY,15,alpha(muted,opacity));

        }
        // Keep the account and collapse control pinned. Navigation and both
        // playlist collections share one scroll range, even on a short window.
        const float navTop=114.f,navHeight=std::max(20.f,H-bar-(narrow?99.f:61.f)-navTop);
        ImGui::SetCursorScreenPos(v(0,navTop));
        ImGui::BeginChild("sidebar-library",{side*scale,navHeight*scale},0,smoothListFlags);
        smoothListScroll();
        const float offset=ImGui::GetScrollY()/scale;
        const char* names[]={"首页","推荐歌曲","榜单与歌单","我的喜欢","私人漫游","本地音乐","听歌统计","搜索结果"};
        constexpr Page nav[]={Page::Home,Page::Picks,Page::Discover,Page::Liked,Page::Radio,Page::Local,Page::ListenStats,Page::Results};
        const Page activePage=u.page!=Page::Playlist?u.page:discoveryDetail()?Page::Discover:
                              catalogDetail()?u.detailBack:Page::Playlist;
        const bool hasSearch=!u.submitted.empty()||activePage==Page::Results;
        const auto visibleNav=[&](int i){
            if(nav[i]==Page::Radio)return s.signedIn;
            return nav[i]!=Page::Results||hasSearch;
        };
        float rows[IM_ARRAYSIZE(nav)]{};
        { float py=137.f; for(int i=0;i<IM_ARRAYSIZE(nav);++i){rows[i]=py;if(visibleNav(i))py+=39.f;} }
        const float ownTop=rows[7]+(hasSearch?41.f:0.f);
        auto extent=[](bool folded,size_t size){return 39.f+(folded?0.f:39.f*std::max(1,int(size)));};
        const float savedTop=ownTop+extent(u.ownFolded,s.ownPlaylists.size());
        float target=-1.f;
        for(int i=0;i<IM_ARRAYSIZE(nav);++i)if(visibleNav(i)&&nav[i]==activePage)target=rows[i];
        if(activePage==Page::Playlist&&!s.selectedPlaylist.id.empty()) {
            auto locate=[&](const auto& items,float head,bool folded){
                for(int i=0;i<int(items.size());++i)if(items[i].id==s.selectedPlaylist.id){
                    target=folded?head:head+34.f+39.f*i;break;
                }
            };
            locate(s.ownPlaylists,ownTop,u.ownFolded);
            if(target<0)locate(s.savedPlaylists,savedTop,u.savedFolded);
        }
        u.selection=u.selection<0||target<0||std::abs(target-u.selection)>navHeight?target:approach(u.selection,target,20);
        const float pad=10.f+opacity*2;
        Box selection{pad,u.selection-offset-18,side-pad*2,36};
        if(target>=0&&selection.bottom()>=navTop&&selection.y<=navTop+navHeight){
            if(refract(selection,12,GlassRole::Sidebar)){
                if(glassColor(GlassRole::Sidebar,true))shade(selection,alpha(paint,.19f-.07f*transmission()),alpha(paint,.075f),12);
            }
            else if(s.material==0)
                caesarui::GlassSurface(d(),at(selection),to(selection),12*scale,alpha(tint,.69f),alpha(accent,.135f),0,0,.33f);
            else box(selection,tint,12);
        }
        for(int i=0;i<IM_ARRAYSIZE(nav);++i) {
            if(!visibleNav(i))continue;
            const float y=rows[i]-offset;
            ImGui::PushID(i);
            auto h=hit("nav",{pad,y-18,side-pad*2,36},narrow?names[i]:nullptr);
            ImGui::PopID();
            if(h.clicked){
                u.go(nav[i]);
                if(nav[i]==Page::Discover)emit("discover-open");
                if(nav[i]==Page::Radio){u.resetRadio=true;emit("personal-fm");}
                if(nav[i]==Page::ListenStats)emit("listen-stats-open");
            }
            bool active=nav[i]==activePage;
            if(!active&&h.hover>0)box({pad,y-18,side-pad*2,36},alpha(ink,h.hover*.055f),12);
            C c=active?accent:muted;
            if(i==0)icon(Icon::Compass,x,y,20,c);
            if(i==1)musicMark(x,y,18,readableInk(x,y,c));
            if(i==2)icon(Icon::Chart,x,y,20,c);
            if(i==3)heart(x,y,20,active,c);
            if(nav[i]==Page::Radio){
                const C tone=readableInk(x,y,c);
                disc(x,y,1.95f,tone);
                for(float arcRadius:{5.0f,8.6f})for(float a:{0.f,pi}){
                    d()->PathArcTo(v(x,y),arcRadius*scale,a-.89f,a+.89f,12);
                    d()->PathStroke(tone,0,1.5f*scale);
                }
            }
            if(nav[i]==Page::Local)icon(Icon::Album,x,y,20,readableInk(x,y,c));
            if(nav[i]==Page::ListenStats)icon(Icon::Activity,x,y,20,readableInk(x,y,c));
            if(nav[i]==Page::Results){d()->AddCircle(v(x-2,y-2),6.3f*scale,c,24,1.65f*scale);stroke(x+2,y+2,x+7,y+7,c,1.7f);}
            if(opacity>.005f)label(56,y,names[i],alpha(active?accent:ink,opacity),body,side-76);
        }
        if(s.signedIn){
            playlistSection(s.ownPlaylists,s.ownPlaylistsState,true,u.ownFolded,ownTop-offset,opacity,pad);
            playlistSection(s.savedPlaylists,s.savedPlaylistsState,false,u.savedFolded,savedTop-offset,opacity,pad);
        }
        ImGui::Dummy({1,1});
        fadeSince(0,libraryOpacity);
        ImGui::EndChild();
        const float cy=H-bar-37;
        const char* tip=narrow?"展开侧栏":"收起侧栏";
        const float settingsX=narrow?side-17.f:side-28.f;
        if(!narrow) {
            auto settings=small("preferences",settingsX,cy,"设置",true,34.f);
            icon(Icon::Settings,settingsX,cy,21,u.page==Page::Settings||settings.over?accent:muted);
            if(settings.clicked){u.go(Page::Settings);u.askCacheClear=false;emit("settings-open");}
        } else {
            auto settings=small("preferences",x,cy-39,"设置",true,34.f);
            icon(Icon::Settings,x,cy-39,19,u.page==Page::Settings||settings.over?accent:muted);
            if(settings.clicked){u.go(Page::Settings);u.askCacheClear=false;emit("settings-open");}
        }
        Box button{x-19,cy-18,38,36};
        auto toggle=hit("sidebar",button,tip);
        if(toggle.hover>.01f)box(button,alpha(ink,toggle.hover*.06f),12);
        const C color=toggle.over?accent:muted;
        icon(Icon::Sidebar,x,cy,21,color);
        const float dir=narrow?1.f:-1.f, arrow=x+2.5f;
        stroke(arrow-dir,cy-2,arrow+dir,cy,color,1.15f);
        stroke(arrow+dir,cy,arrow-dir,cy+2,color,1.15f);

        if(toggle.clicked) {
            // Do not overwrite the saved preference when a resize auto-folds
            // the rail. It can still be opened explicitly in a small window.
            u.expandSmall=narrow&&W<930;
            if(narrow==s.sidebarCollapsed)emit("sidebar");
        }
    }
    void titleSurface() {
        if(!s.customChrome)return;
        const Box top{0,0,W,45};
        shade(top,alpha(bg,faceOpacity()),alpha(bg,fieldOpacity()),0);
    }
    void captions() {
        if(!s.customChrome||u.player||u.flight>0.f)return;
        // The host owns hit testing, drag, snap layouts and button actions.
        // Rendering in a foreground layer keeps system controls above dimmers.
        auto* dl=ImGui::GetForegroundDrawList();
        for(int i=0;i<3;++i){
            const float x=W-115.f+46.f*i,y=22.5f;
            const bool down=s.captionPressed==i;
            float& hot=u.captionLight[i];
            hot=approach(hot,s.captionHover==i||down?1.f:0.f,28.f);
            if(hot>.002f){
                const C fill=i==2?rgb(0xcc3548):mix(hover,ink,down?.16f:.052f);
                Box back{x-18,y-16,36,32};
                if(s.material==0)
                    caesarui::GlassSurface(dl,at(back),to(back),11*scale,alpha(fill,.94f*hot),
                                           alpha(ink,.12f*hot),hot,down?1.f:0.f,.34f);
                else dl->AddRectFilled(at(back),to(back),alpha(fill,hot),10*scale);
            }
            const C base=hot>.25f?ink:readableInk(x,y,ink);
            const C c=i==2?mix(base,white,hot):base;
            const float t=std::max(1.f,scale*1.33f);
            auto barLine=[&](float a,float b,float r,float z){dl->AddLine(v(x+a,y+b),v(x+r,y+z),c,t);};
            if(i==0)barLine(-5,2,5,2);
            if(i==1){
                if(s.maximized){
                    const ImVec2 top[]={v(x-2.5f,y-4),v(x-2.5f,y-6),v(x+6,y-6),
                                        v(x+6,y+2.5f),v(x+4,y+2.5f)};
                    dl->AddPolyline(top,5,c,0,t);
                    dl->AddRect(v(x-6,y-3),v(x+3,y+6),c,scale,0,t);
                }else dl->AddRect(v(x-5,y-5),v(x+5.5f,y+5.5f),c,1.5f*scale,0,t);
            }
            if(i==2){barLine(-5,-5,5,5);barLine(-5,5,5,-5);}
        }
    }
    void appearanceButton(float tx,float cy) {
        noDrag({tx-17,cy-17,34,34});
        if(small("materials",tx,cy,"主题").clicked)u.open(Panel::Appearance);
        icon(Icon::Palette,tx,cy,21,u.panel==Panel::Appearance?accent:ink);
    }
    void toolbar() {
        // The search capsule sits just below the top edge; keep a little more air
        // than the bare title strip allows.
        const float x=side+margin, cy=titleY()+6.f;
        const float tx=s.customChrome?W-166.f:W-margin-9.f;
        const float fullSearch=std::min(std::clamp(W*.27f,214.f,356.f),std::max(90.f,tx-105.f-x));
        const float sx=x;
        const float idleWidth=std::min(fullSearch,W<750?98.f:142.f);
        auto& io=ImGui::GetIO();
        const bool shortcut=!u.songMenu.open&&!u.playlistMenu.open&&u.panel==Panel::None&&io.KeyCtrl&&ImGui::IsKeyPressed(ImGuiKey_F,false);
        if(shortcut){u.searchOpen=true;u.searchFocus=true;}
        u.searchSpread=caesarui::ReducedMotion()?(u.searchOpen?1.f:0.f):approach(u.searchSpread,u.searchOpen?1.f:0.f,15.f);
        float sw=idleWidth+(fullSearch-idleWidth)*u.searchSpread;
        const Box currentSearch{sx,cy-17,sw,34};
        noDrag(currentSearch);
        auto submitSearch=[&]{
            const auto first=u.query.find_first_not_of(" \t\r\n");
            if(first==std::string::npos)return;
            u.submitted=u.query.substr(first,u.query.find_last_not_of(" \t\r\n")-first+1);
            u.searchTab=0;u.searchSlide=-1.f;u.resetSearch.fill(true);
            u.go(Page::Results);emit("search",u.submitted);
            u.searchOpen=false;u.searchFocus=false;
        };
        const bool over=ImGui::IsMouseHoveringRect(at(currentSearch),to(currentSearch));
        u.searchHot=approach(u.searchHot,over?1.f:0.f,20.f);
        const float glassAmount=.38f+.47f*smooth(u.searchSpread)+.12f*u.searchHot;
        const bool optical=refract(currentSearch,17,GlassRole::Search,glassAmount);
        if(!optical)box(currentSearch,alpha(rail,.66f+.34f*u.searchSpread),17);
        // One quiet inner edge, never the stock orange double focus ring.
        if(u.searchSpread>.015f)edge(currentSearch,alpha(ink,u.searchSpread*.13f),17,.85f);
        const C normal=optical?readableInk(sx+sw*.42f,cy,ink):ink;
        const C ci=optical?readableInk(sx+17,cy,muted):muted;
        auto magnifier=[&]{
            d()->AddCircle(v(sx+16,cy-1),5.f*scale,ci,22,1.4f*scale);
            stroke(sx+20,cy+3,sx+24,cy+7,ci,1.4f);
        };
        if(!u.searchOpen){
            u.editing=false;
            const auto h=hit("search-trigger",currentSearch,"搜索 · Ctrl+F");
            magnifier();
            label(sx+32,cy,u.query.empty()?"搜索":u.query,ci,body,sw-38,0,false);
            if(h.clicked){u.searchOpen=true;u.searchFocus=true;}
        }else if(ImGui::IsKeyPressed(ImGuiKey_Escape,false)||
                 (ImGui::IsMouseClicked(0)&&!over&&!u.searchFocus)){
            u.searchOpen=false;u.searchFocus=false;u.editing=false;
        }else{
            ImGui::SetCursorScreenPos(v(sx,cy-17));
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,{32*scale,(34*scale-body->FontSize)*.5f});
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize,0);
            ImGui::PushStyleColor(ImGuiCol_FrameBg,ImVec4(0,0,0,0));
            ImGui::PushStyleColor(ImGuiCol_NavCursor,ImVec4(0,0,0,0));
            ImGui::PushStyleColor(ImGuiCol_Text,normal);ImGui::PushStyleColor(ImGuiCol_TextDisabled,alpha(normal,.66f));
            if(u.searchFocus){ImGui::SetKeyboardFocusHere();u.searchFocus=false;}
            ImGui::SetNextItemWidth((sw-(!u.query.empty()&&sw>105?29.f:0.f))*scale);
            auto resizeText=[](ImGuiInputTextCallbackData* data)->int{
                auto& q=*static_cast<std::string*>(data->UserData);
                q.resize(static_cast<size_t>(data->BufTextLen));data->Buf=q.data();return 0;
            };
            const bool enter=ImGui::InputTextWithHint("##music-search",fullSearch>=233.f?"搜索歌曲、歌手、专辑":"搜索音乐",u.query.data(),u.query.capacity()+1,
                ImGuiInputTextFlags_CallbackResize|ImGuiInputTextFlags_EnterReturnsTrue,resizeText,&u.query);
            u.editing=ImGui::IsItemActive()||io.WantTextInput;
            ImGui::PopStyleColor(4);ImGui::PopStyleVar(2);
            magnifier();
            if(!u.query.empty()&&sw>105){
                const float xClear=currentSearch.end()-16;
                if(small("clear-search",xClear,cy,"清空搜索",true,24).clicked){u.query.clear();u.searchFocus=true;}
                icon(Icon::Close,xClear,cy,13,ci);
            }
            if(enter)submitSearch();
        }
        appearanceButton(tx,cy);
    }
    // The lens belongs to the scrolling child, not a recycled row widget.
    // Advance in content coordinates so scrolling cannot detach it from a song.
    void selectionLens(const std::vector<ViewTrack>& songs,int count,Box first,float pitchY,
                       int columns=1,float pitchX=0.f,bool queue=false) {
        auto* store=ImGui::GetStateStorage();
        const auto colKey=ImGui::GetID("##selection-column");
        const auto rowKey=ImGui::GetID("##selection-row");
        int index=queue?s.queueIndex:-1;
        if(!queue&&!s.current.id.empty()){
            // Only inspect visible rows (+ a row of overscan), preserving list clipping.
            const float top=(d()->GetClipRectMin().y-origin.y)/scale;
            const float bottom=(d()->GetClipRectMax().y-origin.y)/scale;
            const int start=std::max(0,int((top-first.y)/pitchY)-1)*columns;
            const int end=std::min(count,(int((bottom-first.y)/pitchY)+2)*columns);
            for(int i=start;i<end;++i)if(selected(songs[i])){index=i;break;}
        }
        if(index<0||index>=count){store->SetFloat(rowKey,-1.f);return;}
        const float tx=float(index%columns),ty=float(index/columns);
        float col=store->GetFloat(colKey,tx),row=store->GetFloat(rowKey,-1.f);
        if(row<0||std::abs(ty-row)*pitchY>H){col=tx;row=ty;}
        col=approach(col,tx,16);row=approach(row,ty,16);
        store->SetFloat(colKey,col);store->SetFloat(rowKey,row);
        Box b{first.x+pitchX*col,first.y+pitchY*row,first.w,first.h};
        if(to(b).y<d()->GetClipRectMin().y||at(b).y>d()->GetClipRectMax().y)return;
        const float lag=sat(std::abs(ty-row)+std::abs(tx-col));
        const auto role=queue?GlassRole::QueueSong:GlassRole::Song;
        const bool optical=refract(b,12,role);
        if(glassMaterial(role)==3){box(b,tint,12);return;}
        const float clarity=.20f-.105f*transmission();
        const C top=alpha(mix(paint,white,.17f),clarity*(s.dark?1.13f:.90f)+.030f*lag*specular());
        const C base=alpha(mix(paint,surface,.24f),clarity*(s.dark?.59f:.62f));
        // Bend the real underlay before drawing the color and untouched text.
        if(!optical||glassColor(role,true))shade(b,top,base,12);
        if(!optical)edge(b,alpha(mix(paint,white,.18f),.16f+.08f*specular()+.035f*lag),12,.63f);
    }
    void row(Box b,const ViewTrack& tr,const char* source,int index,bool compact=false,bool queueRow=false) {
        const bool active=queueRow?index==s.queueIndex:selected(tr);
        ImGui::PushID(source); ImGui::PushID(index);
        const float cx=b.end()-21,cy=b.midY();
        const bool canLike=s.canLike&&!queueRow&&!compact&&!tr.local;
        const float extras=compact?0:queueRow?94.f:canLike?76.f:40.f;
        const float cw=b.w-extras;
        auto h=hit("song",{b.x,b.y,cw,b.h},nullptr);
        if(h.clicked) {
            if(queueRow&&active) emit("toggle");
            else emit("play",source,index);
        }
        const bool hot=ImGui::IsMouseHoveringRect(at(b),to(b))&&ImGui::IsWindowHovered();
        if(hot||h.hover>0)box(b,alpha(ink,.049f*(hot?1:h.hover)),11);
        const float a=compact?42.f:44.f;
        float lift=caesarui::ReducedMotion()?0.f:h.hover*(h.held?-1.f:2.f);
        Box art{b.x+8-lift*.5f,cy-.5f*(a+lift),a+lift,a+lift};
        offerSongMenu(b,tr,source,index,art);
        cover(tr,art,7);
        if(h.over||active) {
            box(art,alpha(black,.43f),7);
            if(active&&s.playing&&!h.over)musicMark(art.midX(),cy,20,white,true);
            else play(art.midX(),cy,10,white,active&&s.playing&&queueRow);
        }
        const float x=art.end()+12+lift;
        const bool album=!compact&&!queueRow&&cw>535;
        const float trackW=album?cw*.48f:cw-(x-b.x)-(queueRow||compact?12:66);
        if(h.over&&ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)&&
           (width(tr.title,body)>trackW||width(tr.artist,body)>trackW))
            ImGui::SetTooltip("%s\n%s",tr.title.c_str(),singer(tr).c_str());
        label(x,cy-10,tr.title,active?accent:ink,body,trackW);
        label(x,cy+10,singer(tr),muted,body,trackW);
        if(album) label(x+trackW+16,cy,tr.album,muted,body,b.x+cw-66-(x+trackW+16));
        if(!compact&&!queueRow&&tr.duration>0)label(b.x+cw-8,cy,clockLabel(tr.duration),faint,body,54,1);
        if(!compact) {
            if(canLike)likeButton("like",cx-34,cy,18,tr);
            if(queueRow) {
                for(int dir : {-1,1}) {
                    const float center=dir<0?cx-56.f:cx-28.f;
                    const bool allowed=index+dir>=0&&index+dir<int(s.queue.size());
                    const char* action=dir<0?"move-up":"move-down";
                    auto arrow=small(action,center,cy,dir<0?"上移":"下移",allowed,27);
                    if(arrow.clicked) emit(action,"",index);
                    const C c=allowed?(arrow.over?accent:muted):alpha(muted,.28f);
                    stroke(center-5,cy-2*dir,center,cy+2.5f*dir,c,1.55f);
                    stroke(center,cy+2.5f*dir,center+5,cy-2*dir,c,1.55f);
                }
                if(!active){
                    auto remove=small("remove",cx,cy,"移出队列",true,27);
                    if(remove.clicked)emit("remove","",index);
                    icon(Icon::Close,cx,cy,16,remove.over?accent:muted);
                }else disc(cx,cy,2.8f,accent);
            } else {
                const bool room=s.queue.size()<500;
                if(small("add",cx,cy,room?"加入播放队列":"播放队列已满",true,30).clicked&&room)
                    enqueue(source,index,tr,art);
                icon(Icon::Plus,cx,cy,17,room?muted:alpha(muted,.55f));
            }
        }
        ImGui::PopID();ImGui::PopID();
    }
    void rows(const std::vector<ViewTrack>& songs,const char* source,float x,float y,float w,bool queueRow=false,int maxRows=-1) {
        const int count=maxRows<0?int(songs.size()):std::min(maxRows,int(songs.size()));
        const float rh=queueRow?56.f:57.f;
        selectionLens(songs,count,{x,y,w,rh-2},rh,1,0,queueRow);
        ImGui::SetCursorScreenPos(v(x,y));
        ImGuiListClipper clip;
        clip.Begin(count,rh*scale);
        while(clip.Step())for(int i=clip.DisplayStart;i<clip.DisplayEnd;++i){
            if(s.observeGlyph){s.observeGlyph(songs[i].title);s.observeGlyph(songs[i].artist);s.observeGlyph(songs[i].album);}
            row({x,y+i*rh,w,rh-2},songs[i],source,i,false,queueRow);
        }
        ImGui::SetCursorScreenPos(v(x,y+rh*count));ImGui::Dummy({w*scale,(queueRow?1.f:10.f)*scale});
    }

    // Keep the target per child window: wheel deltas accumulate during a glide,
    // but no momentum leaks into another page, queue, or comments.
    void smoothListScroll() {
        auto* state=ImGui::GetStateStorage();
        const auto targetKey=ImGui::GetID("##wheel-goal"), frameKey=ImGui::GetID("##wheel-frame");
        const int frame=ImGui::GetFrameCount();
        const float pos=ImGui::GetScrollY(), limit=ImGui::GetScrollMaxY();
        float goal=state->GetInt(frameKey,-2)==frame-1?state->GetFloat(targetKey,pos):pos;
        const auto& io=ImGui::GetIO();
        if((ImGui::IsWindowHovered()&&!io.KeyCtrl&&!io.KeyShift)&&io.MouseWheel!=0.f) {
            const float step=std::min(118.f*scale,ImGui::GetWindowHeight()*.65f);
            goal-=io.MouseWheel*step;
        }
        goal=std::round(std::clamp(goal,0.f,limit));
        state->SetInt(frameKey,frame);
        state->SetFloat(targetKey,goal);
        if(std::abs(goal-pos)<.5f)return;
        const float next=approach(pos,goal,19.f);
        // ImGui scroll positions land on pixels. Avoid getting stuck a few
        // pixels from the target on high-refresh displays.
        const float pixel=goal>pos?std::ceil(next):std::floor(next);
        ImGui::SetScrollY(goal>pos?std::min(goal,std::max(pos+1.f,pixel)):
                                   std::max(goal,std::min(pos-1.f,pixel)));
    }
    void glassScroll(float center,float top,float bottom,float visible,float opacity,bool main=false) {
        const float limit=ImGui::GetScrollMaxY()/scale;
        const float range=bottom-top;
        if(limit<=0.f||range<35.f||opacity<.005f)return;
        const float length=std::clamp(range*visible/(visible+limit),std::min(42.f,range*.55f),range-8.f);
        const float travel=range-length;
        float scroll=std::clamp(ImGui::GetScrollY()/scale,0.f,limit);
        float y=top+travel*(scroll/limit);
        // Use an unscrolled hit box. Unlike an InvisibleButton it contributes
        // nothing to CursorMaxPos, so dragging to the end cannot grow the list.
        const auto id=ImGui::GetID("##vertical-glass-scroll");
        const ImRect lane(v(center-10,top),v(center+10,bottom));
        bool hovered=false,held=false;
        auto* storage=ImGui::GetStateStorage();
        ImGui::ItemAdd(lane,id,nullptr,ImGuiItemFlags_NoNav);
        ImGui::ButtonBehavior(lane,id,&hovered,&held,ImGuiButtonFlags_NoNavFocus);
        const float mouseY=(ImGui::GetMousePos().y-origin.y)/scale;
        const auto grab=id^0x993875d5u;
        if(held){
            if(ImGui::IsItemActivated()){
                const bool onThumb=mouseY>=y&&mouseY<=y+length;
                storage->SetFloat(grab,onThumb?(mouseY-y)/length:.5f);
            }
            // Pin the exact point under the pointer. ImGui keeps the active ID
            // while the cursor leaves the narrow lane, until button release.
            const float fraction=sat((mouseY-top-storage->GetFloat(grab,.5f)*length)/travel);
            scroll=limit*fraction;y=top+travel*fraction;
            ImGui::SetScrollY(scroll*scale);
            storage->SetFloat(ImGui::GetID("##wheel-goal"),std::floor(scroll*scale));
        }
        if(hovered||held)ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        const auto hoverId=id^0x909da171u,dragId=id^0x03d39308u;
        const float hot=approach(storage->GetFloat(hoverId),hovered||held?1.f:0.f,25);
        const float down=approach(storage->GetFloat(dragId),held?1.f:0.f,36);
        storage->SetFloat(hoverId,hot);storage->SetFloat(dragId,down);
        const float width=6.5f+3.f*hot+5.5f*down;
        const float r=width*.5f;
        const Box thumb{center-r,y,width,length};
        if(s.compositeScrollGlass)
            s.compositeScrollGlass(d(),thumb.x,thumb.y,width,length,r,(.72f+.14f*hot+.10f*down)*opacity);
        // A light tint keeps it findable over flat backgrounds; no track, outline
        // or painted white glint over the refracted image.
        const C tint=mix(muted,accent,.20f+.16f*hot);
        const float wash=(.14f+.035f*hot+.025f*down)*opacity;
        shade(thumb,alpha(tint,wash*.65f),alpha(tint,wash),r,true);
        if(main&&s.observeContentScroll)s.observeContentScroll(center,thumb.midY(),scroll,limit);
    }
#include "settings_ui.inc"
    void content(float opacity) {
        const float x=side+margin,w=W-x-std::max(38.f,margin+5.f);
        const float start=s.customChrome?(shortView?50.f:54.f):(shortView?56.f:67.f);
        ImGui::SetCursorScreenPos(v(side+1,start));
        const bool onPlaylist=u.page==Page::Playlist;
        ImGui::PushID(int(u.page));
        const bool discovery=u.page==Page::Discover;
        if(discovery)ImGui::PushID(u.curated?"curated-feed":"chart-feed");
        if(onPlaylist)ImGui::PushID(s.selectedPlaylist.id.c_str());
        const bool artistPage=onPlaylist&&s.selectedPlaylist.artist;
        if(artistPage)ImGui::PushID(u.artistTab);
        const bool catalog=u.page==Page::Results||u.page==Page::Purchases;
        if(catalog)ImGui::PushID(u.page==Page::Results?u.searchTab:u.purchaseTab);
        if(u.page==Page::Results&&u.resetSearch[u.searchTab]){
            ImGui::SetNextWindowScroll({-1,0});u.resetSearch[u.searchTab]=false;
        }else if(u.page==Page::Radio&&u.resetRadio){
            ImGui::SetNextWindowScroll({-1,0});u.resetRadio=false;
        }
        const float regionHeight=std::max(1.f,u.page==Page::ListenStats?(H-start-bar):(H-start));
        ImGui::BeginChild("main-region",{(W-side-2)*scale,regionHeight*scale},0,smoothListFlags);
        smoothListScroll();
        float y=(ImGui::GetCursorScreenPos().y-origin.y)/scale+(shortView?3.f:9.f)+(1-u.enter)*16;
        if(u.page==Page::Settings)settingsPage(x,y,w);
        else if(u.page==Page::Home) {
            auto now=std::time(nullptr); std::tm t{}; localtime_s(&t,&now);
            const char* day[]={"星期日","星期一","星期二","星期三","星期四","星期五","星期六"};
            std::string greeting=t.tm_hour<6?"夜深了":t.tm_hour<12?"早上好":t.tm_hour<18?"下午好":"晚上好";
            if(s.signedIn&&!s.user.empty())greeting+="，"+s.user;
            std::string date=std::to_string(t.tm_mon+1)+"月"+std::to_string(t.tm_mday)+"日  "+day[t.tm_wday];
            label(x,y+17,greeting,ink,title,w-(shortView?160.f:20.f));
            if(shortView)label(x+w,y+17,date,muted,body,156,1);
            else label(x,y+47,date,muted);
            y+=shortView?43.f:69.f;
            bool available=!s.recommendations.empty();
            const float height=shortView?std::clamp(H*.222f,119.f,146.f):std::clamp(H*.226f,151.f,202.f);
            Box card{x,y,w,height};
            auto action=hit("daily",card,nullptr,available||!s.signedIn||!s.busy);
            const bool toLogin=!available&&!s.signedIn;
            if(action.clicked) {
                if(available)emit("play","recommendations",0);
                else if(toLogin)account();
                else emit("refresh");
            }
            const bool heroGlass=refract(card,19,GlassRole::Home,opacity);
            if(heroGlass)clearVeil(card,19);
            else{
                const C neutral=s.dark?rgb(0x292929):rgb(0xebebeb);
                box(card,neutral,19);
                edge(card,alpha(ink,.10f),19);
            }
            if(w>470)albumStack(card,action.hover);
            const float pad=w<650?22.f:32.f,copyWidth=w-(w>470?height*1.45f:pad)-pad;
            if(!shortView) label(x+pad,card.midY()-height*.26f,available?"今日精选":"戏音",alpha(ink,.85f),body,copyWidth);
            label(x+pad,card.midY()-height*(shortView?.195f:.065f),available?"每日推荐":toLogin?"今天，听点什么？":"为你推荐",ink,shortView?title:hero,copyWidth);
            Box btn{x+pad,card.midY()+height*(shortView?.045f:.14f),toLogin?142.f:118.f,shortView?32.f:36.f};
            if(refract(btn,18,GlassRole::HeroButton,opacity)){
                clearVeil(btn,18,action.held?.58f:1.f);
            }else box(btn,alpha(ink,action.held?.095f:.14f),18);
            if(available)play(btn.x+24,btn.midY(),8,readableInk(btn.x+24,btn.midY(),ink));
            const char* caption=available?"播放全部":toLogin?"登录网易云音乐":s.busy?"正在加载":"重新加载";
            mid(btn.midX()+(available?8:0),btn.midY(),caption,ink);
            y+=height+(shortView?18:26);
            label(x,y+13,"推荐歌曲",ink,medium);
            if(available&&cta("all",{x+w-92,y-3,92,32},"查看全部",false,false,GlassRole::ViewAll))u.go(Page::Picks);
            y+=shortView?35.f:42.f;
            if(available) {
                const int cols=w>820?3:w>490?2:1;
                const float gap=16.f,cw=(w-gap*(cols-1))/cols;
                const float rh=shortView?55.f:62.f;
                int cap=std::min(int(s.recommendations.size()),cols*3);
                selectionLens(s.recommendations,cap,{x-7,y,cw+7,rh-4},rh,cols,cw+gap);
                for(int i=0;i<cap;++i){
                    if(s.observeGlyph){s.observeGlyph(s.recommendations[i].title);s.observeGlyph(s.recommendations[i].artist);}
                    row({x+(i%cols)*(cw+gap)-7,y+(i/cols)*rh,cw+7,rh-4},s.recommendations[i],"recommendations",i,true);
                }
                y+=rh*((cap+cols-1)/cols)+18;
            } else {
                label(x,y+8,s.busy?"正在加载推荐歌曲…":!s.error.empty()?"先试试搜索，或者稍后刷新推荐。":"登录后，在这里收听你的推荐歌曲。",muted,body,w);
                y+=56;
            }
            if(s.signedIn&&!s.liked.empty()){
                label(x,y+16,"我的喜欢",ink,medium);
                if(cta("all-liked",{x+w-92,y,92,32},"查看全部",false,false,GlassRole::ViewAll))u.go(Page::Liked);
                y+=52;
                const int n=std::min(int(s.liked.size()),std::clamp(int(w/146),2,6));
                float a=std::min(184.f,(w-16*(n-1))/n);
                for(int i=0;i<n;++i){
                    ImGui::PushID(i);
                    if(s.observeGlyph){s.observeGlyph(s.liked[i].title);s.observeGlyph(singer(s.liked[i]));}
                    float left=x+i*(a+16);
                    offerSongMenu({left,y,a,a+49},s.liked[i],"liked",i,{left,y,a,a});
                    auto h=hit("album",{left,y,a,a+49});
                    if(h.clicked)emit("play","liked",i);
                    Box art{left,y-3*h.hover,a,a};
                    cover(s.liked[i],art,11);
                    if(h.hover>.01f){disc(art.end()-24,art.bottom()-24,16,alpha(black,.65f*h.hover));play(art.end()-24,art.bottom()-24,9,alpha(white,h.hover));}
                    label(left,y+a+17,s.liked[i].title,ink,body,a);label(left,y+a+39,singer(s.liked[i]),muted,body,a);
                    ImGui::PopID();
                }
                y+=a+70;
            }
            ImGui::SetCursorScreenPos(v(x,y));ImGui::Dummy({1,8*scale});
        } else if(discovery) {
            discoveryContent(x,y,w);
        } else if(catalog) {
            catalogContent(x,y,w,u.page==Page::Purchases);
        } else if(u.page==Page::Radio) {
            radioContent(x,y,w);
        } else if(u.page==Page::Local) {
            localContent(x,y,w);
        } else if(u.page==Page::ListenStats) {
            listenStatsContent(x,y,w);
        } else if(onPlaylist) {
            playlistContent(x,y,w);
        } else {
            const bool likes=u.page==Page::Liked;
            const auto& tracks=likes?s.liked:s.recommendations;
            const char* source=likes?"liked":"recommendations";
            label(x,y+24,likes?"我的喜欢":"推荐歌曲",ink,title,w-145);
            label(x,y+56,likes&&!s.signedIn?"登录后查看网易云音乐收藏":std::to_string(tracks.size())+" 首歌曲",muted);
            if(!tracks.empty()&&cta("playAll",{x+w-123,y+14,123,38},"播放全部",true,true))emit("play",source,0);
            y+=93;
            if(tracks.empty()) {
                const bool needLogin=likes&&!s.signedIn;
                musicMark(x+w*.5f,y+70,36,accent,s.busy);
                mid(x+w*.5f,y+118,needLogin?"登录后，喜欢的歌都在这里":s.busy?"正在加载…":"还没有歌曲",muted,medium,w);
                if(needLogin&&cta("signin",{x+w*.5f-76,y+152,152,39},"登录网易云音乐",true))account();
            } else rows(tracks,source,x-7,y,w+14);
        }
        // Reserve room to scroll the final row above the overlay.
        const float end=ImGui::GetCursorScreenPos().y;
        ImGui::SetCursorScreenPos({v(x,0).x,end});
        if(u.page!=Page::ListenStats)ImGui::Dummy({1,bar*scale});
        else ImGui::Dummy({1,2.f*scale});
        glassScroll(W-20,start+12,H-bar-12,H-bar-start,opacity,true);
        fadeSince(0,opacity);
        ImGui::EndChild();
        if(artistPage)ImGui::PopID();
        if(onPlaylist||discovery||catalog)ImGui::PopID();
        ImGui::PopID();
    }
    void glassThumb(float x,float y,float r,Hit h,C dye,GlassRole role) {
        const float gloss=.35f+.65f*specular();
        const Box b{x-r,y-r,2*r,2*r};
        if(refract(b,r,role,h.held?.78f:1.f)){
            if(glassColor(role,true))shade(b,alpha(mix(white,dye,.25f),h.held?.10f:.19f),alpha(dye,.055f),r);
            return;
        }
        if(glassMaterial(role)==3){disc(x,y,r,dye);return;}
        // The track shows through the optical face even while pressed.
        shade(b,alpha(mix(white,dye,.21f),(.18f+.18f*gloss)*(h.held?.67f:1.f)),
                alpha(mix(dye,rail,.37f),h.held?.085f:.18f),r);
        d()->AddCircle(v(x,y),r*scale,alpha(mix(white,dye,.32f),.32f+.20f*gloss),44,.82f*scale);
        d()->PathArcTo(v(x,y),(r-1.f)*scale,3.69f,5.31f,14);
        d()->PathStroke(alpha(white,.44f*gloss),0,.93f*scale);
    }
    void waveSeek(Box b,float val,Hit h,bool enabled) {
        const bool solid=s.material==3;
        const float y=b.midY(),thumb=b.x+b.w*val;
        const float gloss=specular(),refract=bend();
        const float r=5.6f+h.hover*(caesarui::ReducedMotion()?0.f:1.25f);

        if(s.playing&&!s.buffering&&!caesarui::ReducedMotion()) {
            u.wavePhase=std::fmod(u.wavePhase+ImGui::GetIO().DeltaTime*(3.8f+sat(s.audioEnergy)*2.f),2*pi);
        }
        // Decorative motion only. Position and hit testing are always linear.
        const float wavelength=std::clamp(b.w*.097f,24.f,38.f);
        const float amplitude=s.waveProgress?(r-2.05f)*(.8f+.2f*refract):0.f;
        auto trace=[&](float from,float toX,float offset,C col,float strokeW){
            if(toX-from<.5f)return;
            const int count=std::max(2,int(std::ceil((toX-from)/1.4f)));
            for(int i=0;i<=count;++i) {
                float x=from+(toX-from)*i/count;
                const float envelope=sat(std::min(x-from,toX-x)/7.f);
                float wave=std::sin((x-b.x)*2*pi/wavelength-u.wavePhase);
                d()->PathLineTo(v(x,y+offset+wave*amplitude*envelope));
            }
            d()->PathStroke(col,0,strokeW*scale);
        };
        if(enabled||current()){
            if(!solid)trace(b.x,thumb,0,alpha(accent,.23f),4.2f);
            trace(b.x,thumb,0,accent,2.35f);
            if(!solid)trace(b.x,thumb,-.8f,alpha(white,.62f*gloss),.82f);
            if(thumb<b.end())stroke(thumb,y,b.end(),y,alpha(ink,.23f),1.65f);
            glassThumb(thumb,y,r+(h.held?1.25f:0.f),h,accent,GlassRole::Seek);
        }
    }
    C playbackLens(int i,float x,float y,Hit h,bool enabled) {
        const bool primary=i==1;
        const float t=u.button[i].update(h.held?-1.f:h.over?.94f:0.f);
        const float r=(primary?19.5f:15.5f)+t*(primary?1.5f:1.2f);
        const Box tile{x-r,y-r,2*r,2*r};
        constexpr GlassRole controls[]={GlassRole::Previous,GlassRole::Play,GlassRole::Next,GlassRole::Shuffle,GlassRole::Repeat};
        const auto role=controls[i];
        if(refract(tile,r,role)){}
        else if(glassMaterial(role)==3)disc(x,y,r,mix(rail,ink,(primary?.095f:.045f)+.035f*h.hover));
        else {
            shade(tile,alpha(mix(surface,white,.13f),.33f),alpha(surface,.17f),r);
            d()->AddCircle(v(x,y),r*scale,alpha(ink,.18f+.06f*h.hover),48,std::max(1.f,.66f*scale));
        }
        return enabled?ink:faint;
    }
    void slider(const char* id,Box b,bool volume,bool enabled) {
        double total=volume?1.:s.duration;
        auto h=hit(id,b,nullptr,enabled);
        const float x=(ImGui::GetIO().MousePos.x-at(b).x)/(b.w*scale);
        if(enabled && (h.held||h.clicked)) {
            if(volume)emit("volume","",-1,sat(x));
            else {u.seekDrag=true;u.seekAt=sat(x)*total;}
        }
        if(!volume&&u.seekDrag&&!h.held) {
            if(enabled)emit("seek","",-1,u.seekAt);
            u.seekDrag=false;
        }
        float val=total>0?sat(float((volume?s.volume:u.seekDrag?u.seekAt:s.position)/total)):0;
        if(!volume) {
            waveSeek(b,val,h,enabled);
            if(h.over)ImGui::SetTooltip("%s",clockLabel(sat(x)*total).c_str());
            return;
        }
        const float thick=(h.hover*1.5f+3.5f),y=b.midY()-thick*.5f;
        box({b.x,y,b.w,thick},alpha(ink,.144f),thick*.5f);
        box({b.x,y,val*b.w,thick},mix(accent,muted,.38f),thick*.5f);
        glassThumb(b.x+val*b.w,b.midY(),5.3f+.70f*h.hover,h,accent,GlassRole::Volume);
    }
    void lyricControls(float x,float y) {
        const char* tip=s.desktopLyrics?(s.desktopLyricLocked?"关闭桌面歌词 · 右键解锁":"关闭桌面歌词 · 右键锁定"):
                                          "开启桌面歌词";
        auto h=small("desktop-lyrics",x,y,tip,true,32);
        const bool right=s.desktopLyrics&&h.over&&ImGui::IsMouseClicked(ImGuiMouseButton_Right);
        if(h.clicked)emit("desktop-lyrics");
        if(right)emit("desktop-lyrics-lock");
        C c=s.desktopLyrics?accent:muted;
        if(s.desktopLyrics)box({x-12,y-10,24,20},alpha(accent,.105f),5);
        edge({x-11.5f,y-10,23,20},c,5,1.25f);
        mid(x,y-.5f,"词",c,body,21);
        if(s.desktopLyrics&&W>=1020) {
            float lock=x-36;
            auto toggle=small("desktop-lyrics-lock",lock,y,s.desktopLyricLocked?"解锁桌面歌词":"锁定桌面歌词",true,30);
            if(toggle.clicked)emit("desktop-lyrics-lock");
            c=toggle.over?accent:muted;
            edge({lock-6.5f,y-1.7f,13,9.8f},c,2,1.45f);
            d()->PathArcTo(v(lock,y-4),4.4f*scale,pi,2*pi,16);d()->PathStroke(c,0,1.5f*scale);
            stroke(lock-4.4f,y-4,lock-4.4f,y-1.5f,c,1.5f);
            if(s.desktopLyricLocked)stroke(lock+4.4f,y-4,lock+4.4f,y-1.5f,c,1.5f);
            disc(lock,y+3.2f,1.35f,c);
        }
    }
    static float smooth(float t) {
        t=sat(t);
        return t*t*(3.f-2.f*t);
    }
    // Multiply already-generated geometry, including its antialias coverage.
    // The child lists have independent command streams and are faded in place.
    void fadeSince(int first,float opacity) const {
        if(opacity>=1.f)return;
        auto& vertices=d()->VtxBuffer;
        const unsigned opacity8=unsigned(sat(opacity)*255+.5f);
        for(int i=first;i<vertices.Size;++i) {
            C& c=vertices[i].col;
            const unsigned a=((c>>IM_COL32_A_SHIFT)*opacity8+127)/255;
            c=(c&~IM_COL32_A_MASK)|(a<<IM_COL32_A_SHIFT);
        }
    }
    Box miniArt() const {
        const float a=bar-34.f;
        return {20.f,H-(bar+a)*.5f,a,a};
    }
    Box stageArt() const {
        const bool stacked=W<700;
        const float available=H-bar;
        const float a=stacked?std::clamp(available*.28f,65.f,166.f):
                   std::max(56.f,std::min({W*.326f,available-172.f,425.f}));
        return {((stacked?W:.53f*W)-a)*.5f,stacked?63.f:(available-a-91.f)*.5f+9.f,a,a};
    }
    void advanceFlight() {
        const float goal=u.player?1.f:0.f;
        if(!current()||u.flight<0||caesarui::ReducedMotion())u.flight=goal;
        else {
            const float step=std::clamp(ImGui::GetIO().DeltaTime,0.f,.065f)/.40f;
            u.flight=sat(u.flight+(u.player?step:-step));
        }
    }
    void sharedCover() {
        if(!current())return;
        // Recompute both endpoints in logical coordinates every frame; resizing
        // or crossing a DPI boundary does not invalidate a stored screen rect.
        const auto from=miniArt(),toArt=stageArt();
        const float p=smooth(u.flight), arc=4.f*p*(1.f-p);
        const float a=from.w+(toArt.w-from.w)*p;
        const float lift=std::min(42.f,H*.051f)*arc;
        Box sleeve{from.x+(toArt.x-from.x)*p,from.y+(toArt.y-from.y)*p-lift,a,a};
        const float rounded=smooth(u.flight/.73f);
        const float r=9.f+(.5f*a-9.f)*rounded;
        // During flight, pass over both the main scroll child and player strip.
        flying=u.flight>0&&u.flight<1&&u.panel==Panel::None;
        const float bezel=smooth((u.flight-.65f)/.35f);
        if(p>0&&bezel<1)shadow(sleeve,r+1,(s.dark?.27f:.15f)*p*(1-bezel));
        if(bezel>0) {
            // Cast the shadow outside the glass, not across its clear margin.
            const auto center=v(sleeve.midX(),sleeve.midY());
            for(int i=1;i<=6;++i)
                d()->AddCircle({center.x,center.y+(i*.44f+.55f)*scale},(a*.5f+i*.85f)*scale,
                    alpha(black,bezel*(s.dark?.28f:.16f)*(7-i)/21.f),144,2.0f*scale);
        }
        const float rim=std::clamp(.063f*a,10.f,30.f)*bezel;
        if(bezel>0&&glassMaterial(GlassRole::Cover)==3)box(sleeve,alpha(rail,.90f*bezel),r);
        const Box photo{sleeve.x+rim,sleeve.y+rim,a-2*rim,a-2*rim};
        // Rewind via the short arc while collapsing to the original thumbnail.
        const float angle=std::remainder(u.recordAngle,2*pi)*smooth(u.flight/.93f);
        rotatingArtwork(photo,r-rim,angle);
        if(bezel>0){
            refract(sleeve,r,GlassRole::Cover,bezel);
            if(glassMaterial(GlassRole::Cover)!=3)acrylicCap(sleeve,bezel,angle);
        }
        flying=false;
    }
    void enqueue(const char* source,int index,const ViewTrack& tr,Box art){
        if(s.queue.size()>=500||tr.id.empty()||index<0)return;
        emit("enqueue",source,index);
        if(caesarui::ReducedMotion())return;
        if(u.tosses.size()>=6)u.tosses.erase(u.tosses.begin());
        u.tosses.push_back({tr,art,s.queue.size(),ImGui::GetTime(),false});
    }
    float queueCenterX() const {return W-(W<865?24.f:35.f);}
    void queueFlights(){
        if(!u.tosses.empty()||ImGui::GetTime()-u.lastLanding<.4)g_animating=true;
        if(u.tosses.empty())return;
        if(caesarui::ReducedMotion()||u.panel!=Panel::None){u.tosses.clear();return;}
        const double now=ImGui::GetTime();
        for(auto it=u.tosses.begin();it!=u.tosses.end();){
            auto& f=*it;
            if(!f.accepted){
                // The view only animates a confirmed append, not the click.
                if(s.queue.size()>f.previousSize&&s.queue[f.previousSize].id==f.track.id){
                    f.start=now;f.accepted=true;
                }else if(now-f.start>.18){it=u.tosses.erase(it);continue;}
                else {++it;continue;}
            }
            const float t=sat(float(now-f.start)/.49f);
            if(t>=1){u.lastLanding=now;it=u.tosses.erase(it);continue;}
            const float p=t*t*(2.f-t);
            const float tx=queueCenterX(),ty=H-bar*.5f;
            const float dx=tx-f.source.midX(),dy=ty-f.source.midY();
            const float hop=std::clamp(std::hypot(dx,dy)*.19f,42.f,std::min(152.f,std::max(42.f,H*.21f)));
            const float x=f.source.midX()+dx*p;
            const float y=std::max(24.f,f.source.midY()+dy*p-4*hop*t*(1-t));
            const float a=std::min(f.source.w,49.f)*(1.f-smooth(t))+10.f*smooth(t);
            const Box tile{x-a*.5f,y-a*.5f,a,a};
            const float radius=a*(.17f+.30f*t);
            flying=true;
            shadow(tile,radius,.20f);cover(f.track,tile,radius);
            edge(tile,alpha(white,.53f),radius,1.f);
            flying=false;
            ++it;
        }
    }
    void transport() {
        const float chromeOpacity=s.fullscreen?sat(s.fullscreenControlsOpacity):1.f;
        if(s.fullscreen&&chromeOpacity<=0.001f)return;
        const int transportStart=d()->VtxBuffer.Size;
        const bool interactive=!s.fullscreen||s.fullscreenControlsInteractive;
        if(!interactive)ImGui::BeginDisabled();
        const float y=H-bar,cy=y+bar/2,center=W/2;
        auto dl=d();
        Box strip{0,y,W,bar};
        // This is a sibling child above the scrolling content, so cards are
        // actually composited through its tint, not replaced by wallpaper.
        const float expanded=smooth(u.flight/.61f),library=1.f-expanded;
        const auto mini=miniArt();
        const float span=std::clamp(W*.363f,200.f,470.f), a=mini.w, pad=mini.x;
        const float leftRoom=center-span*.5f-pad-14;
        const float miniOpacity=1.f-smooth(u.flight/.23f);
        const bool compactSong=current()&&miniOpacity>0;
        const bool heartVisible=compactSong&&s.canLike&&!s.current.local&&leftRoom>a+117.f;
        const auto& artist=singer(s.current);
        const float infoWidth=heartVisible?std::max(width(s.current.title,body),width(artist,body)):0.f;
        const float heartX=pad+std::min(leftRoom-17.f,a+std::max(116.f,infoWidth+40.f));
        const float textRoom=heartVisible?heartX-pad-18.f:leftRoom;
        const Box nowArea{pad,mini.y,textRoom,a};
        // Claim the secondary click before the optional glass inspector.
        // The heart has its own hit area and the album still expands on left click.
        if(compactSong&&!u.player&&!s.current.id.empty()&&s.queueIndex>=0&&s.queueIndex<int(s.queue.size())&&
           s.queue[s.queueIndex].id==s.current.id)
            offerSongMenu(nowArea,s.current,"current",s.queueIndex,mini);
        // Keep one refractive sheet over the real scene. In the expanded view
        // the controls float above the wallpaper without a second opaque fill.
        if(refract({-22.f,y,W+44.f,bar+23.f},19,GlassRole::Transport,1.f-.26f*expanded)){
            if(library>.001f)clearVeil(strip,0,library);
        }else if(library>.001f)box(strip,alpha(rail,library));
        if(compactSong){
            auto h=hit("expand",nowArea,"展开播放页",!u.player&&!u.songMenu.open&&!u.playlistMenu.open);
            if(h.clicked)u.player=true;
            const int first=dl->VtxBuffer.Size;
            label(pad+a+13,cy-10,s.current.title,h.over?accent:ink,body,textRoom-a-16);
            label(pad+a+13,cy+11,artist,muted,body,textRoom-a-16);
            if(heartVisible)likeButton("mini-like",heartX,cy,20,s.current,!u.player&&miniOpacity>.7f);
            fadeSince(first,miniOpacity);
        }else if(!current()){
            box({pad,cy-a/2,a,a},hover,9);musicMark(pad+a/2,cy,22,faint);
            label(pad+a+12,cy,"暂无播放",muted,body,leftRoom-a-14);
        }
        const float yc=cy-11;
        const bool can=current()||!s.queue.empty()||!s.recommendations.empty();
        const bool busy=s.buffering;
        for(int dir:{-1,0,1}) {
            const float x=center+46*dir,sidePx=dir?36.f:42.f;
            const char* key=dir<0?"prev":dir>0?"next":"toggle";
            const char* tip=dir<0?"上一首":dir>0?"下一首":s.playing?"暂停":"播放";
            const bool enabled=dir?current():can;
            auto h=hit(key,{x-sidePx/2,yc-sidePx/2,sidePx,sidePx},tip,enabled);
            if(h.clicked){
                if(dir||current())emit(key);
                else emit("play",s.queue.empty()?"recommendations":"queue",0);
            }
            const C c=readableInk(x,yc,playbackLens(dir+1,x,yc,h,enabled));
            if(dir){
                dl->AddTriangleFilled(v(x-5*dir,yc-5.9f),v(x+3.9f*dir,yc),v(x-5*dir,yc+5.9f),c);
                box({x+5.1f*dir-1.1f,yc-6.1f,2.2f,12.2f},c,1.1f);
            }else if(busy){
                const float phase=caesarui::ReducedMotion()?0:float(ImGui::GetTime())*6;
                dl->PathArcTo(v(center,yc),9*scale,phase,phase+pi*1.44f,22);dl->PathStroke(c,0,2.1f*scale);
            }else play(center+(!s.playing?1.f:0.f),yc,10.f,c,s.playing);
        }
        if(W>=640){
            float x=center-88;
            auto sh=hit("shuffle",{x-18,yc-18,36,36},"随机播放"); if(sh.clicked)emit("shuffle"); C c=playbackLens(3,x,yc,sh,true);if(s.shuffle)c=accent;c=readableInk(x,yc,c);
            for(int j:{-1,1}) {
                auto p=v(x-8,yc+5*j);dl->PathLineTo(p);
                dl->PathBezierCubicCurveTo(v(x-1,yc+5*j),v(x+1,yc-5*j),v(x+8,yc-5*j));dl->PathStroke(c,0,1.6f*scale);
                stroke(x+5,yc-5*j-2.8f,x+8,yc-5*j,c,1.6f);stroke(x+5,yc-5*j+2.8f,x+8,yc-5*j,c,1.6f);
            }
            x=center+88;
            auto rep=hit("repeat",{x-18,yc-18,36,36},s.repeat==2?"单曲循环":s.repeat==1?"列表循环":"顺序播放"); if(rep.clicked)emit("repeat"); c=playbackLens(4,x,yc,rep,true);if(s.repeat>0)c=accent;c=readableInk(x,yc,c);
            edge({x-8,yc-5.5f,16,11},c,4,1.55f);
            stroke(x-1,yc-8.5f,x+2,yc-5.5f,c,1.65f);stroke(x-1,yc-2.5f,x+2,yc-5.5f,c,1.65f);
            if(s.repeat==2)disc(x,yc+11,1.85f,accent);
        }
        const float yp=cy+19;
        const float reserve=s.duration>=3600.?64.f:48.f;
        label(center-span/2,yp,clockLabel(u.seekDrag?u.seekAt:s.position),faint);
        label(center+span/2,yp,clockLabel(s.duration),faint,body,reserve,1.f);
        slider("time",{center-span/2+reserve,yp-9,span-2*reserve,18},false,s.seekingEnabled&&s.duration>0&&current());
        const bool dense=W<865;
        const float q=queueCenterX();
        if(small("queue",q,cy,"播放队列").clicked)queue();
        const float age=float(ImGui::GetTime()-u.lastLanding);
        const float hit=!caesarui::ReducedMotion()&&age<.31f?std::sin(age*pi/.31f)*std::exp(-age*3.7f):0.f;
        if(hit>0.f)disc(q,cy,15.f+hit*3,alpha(paint,hit*.30f));
        lines(q,cy,readableInk(q,cy,u.panel==Panel::Queue?accent:mix(ink,accent,hit)),18.f+5.f*hit);
        const float volumeTrack=dense?std::clamp(W*.147f-54.f,40.f,78.f):std::clamp(W*.147f-44.f,48.f,94.f);
        const float speaker=q-volumeTrack-(dense?126.f:99.f);
        const float lyricX=dense?q-36:speaker-37;
        lyricControls(lyricX,cy);
        if(small("mute",speaker,cy,s.volume>0?"静音":"取消静音").clicked) {
            if(s.volume>0)u.beforeMute=s.volume;
            emit("volume","",-1,s.volume>0?0:u.beforeMute);
        }
        auto p=[&](float x,float t){return v(speaker+x,cy+t);};
        dl->AddQuadFilled(p(-9,-3),p(-5,-3),p(-5,3),p(-9,3),muted);
        dl->AddTriangleFilled(p(-8,0),p(-1,-7),p(-1,7),muted);
        if(s.volume==0)icon(Icon::Close,speaker+6,cy,12,muted);
        else for(int i=0;i<(s.volume>.5?2:1);++i){
            dl->PathArcTo(p(-2,0),(6+4*i)*scale,-.83f,.83f,10);dl->PathStroke(muted,0,1.65f*scale);
        }
        slider("volume",{speaker+22,cy-11,volumeTrack,22},true,true);
        const double volume=out.type=="volume"?out.value:s.volume;
        const std::string percent=std::to_string(int(std::round(std::clamp(volume,0.,1.)*100)))+"%";
        label(dense?lyricX-24:q-29,cy,percent,muted,body,45,1);
        if(!interactive)ImGui::EndDisabled();
        if(s.fullscreen)fadeSince(transportStart,chromeOpacity);
    }

#include "dream_backdrop.inc"
    void auroraBackdrop(Box art,float bottom,bool stacked,float phase,float pulse,C primary,C secondary) {
        // One soft, diagonal curtain rather than the fine parallel strokes of Silk.
        // Analytic color mesh; no animated assets, readbacks or blur textures.
        const C deep=mix(rgb(0x12212f),secondary,.60f);
        const C rim=mix(primary,rgb(0xc8e7ed),.44f);
        const float pitch=.48f+.045f*std::sin(phase);
        const float offset=.70f+.085f*std::sin(phase);
        const float wave=.095f*std::cos(phase);
        const auto glow=[](float distance,float span){
            const float s=sat(1.f-std::abs(distance)/span);
            return s*s*(3.f-2.f*s);
        };
        auto tone=[&](float x,float y){
            const float center=offset-pitch*x+wave*std::sin(5.f*x+phase);
            const float d=y-center;
            const float haze=glow(d+.11f,.43f), halo=glow(d-.042f,.19f);
            const float veil=glow(d+.038f,.105f);
            const float edgeLight=glow(d+.064f,.047f);
            const float level=(pulse*.08f+.94f)*(s.wallpaperVisible?1.58f:1.16f);
            const float safe=stacked?1.f-.62f*smooth((y-(art.bottom()/bottom+.08f))/.43f):
                                      1.f-.66f*smooth((x-.43f)/.54f);
            const float fade=smooth(y/.22f)*(.58f+.42f*smooth((1.f-y)/.30f));
            const C c=mix(mix(deep,secondary,sat(.28f+halo*.58f)),rim,sat(veil*.49f+edgeLight*.37f));
            return alpha(c,std::min(.68f,(haze*.18f+halo*.22f+veil*.16f+edgeLight*.09f)*level*safe*fade));
        };
        constexpr int cols=36,rows=26;
        C mesh[rows+1][cols+1];
        for(int row=0;row<=rows;++row)for(int col=0;col<=cols;++col)
            mesh[row][col]=tone(float(col)/cols,float(row)/rows);
        for(int row=0;row<rows;++row)for(int col=0;col<cols;++col){
            d()->AddRectFilledMultiColor(v(W*col/cols,bottom*row/rows),v(W*(col+1)/cols,bottom*(row+1)/rows),
                mesh[row][col],mesh[row][col+1],mesh[row+1][col+1],mesh[row+1][col]);
        }
    }
    void reactiveBackdrop(Box art,float bottom,bool stacked) {
        const bool motion=!caesarui::ReducedMotion();
        const bool moving=motion&&s.playing&&!s.buffering;
        const float measured=moving&&s.backdropMode!=0&&std::isfinite(s.audioEnergy)?sat(s.audioEnergy):0.f;
        u.energy=approach(u.energy,measured,measured>u.energy?20.f:5.5f);
        u.spinRate=approach(u.spinRate,moving?1.f:0.f,moving?8.f:11.f);
        const float dt=std::clamp(ImGui::GetIO().DeltaTime,0.f,.06f);
        if(motion){
            if(s.backdropMode==1)u.silkPhase=std::fmod(u.silkPhase+dt*u.spinRate*(.26f+u.energy*1.15f),2*pi);
            if(s.backdropMode>=2&&moving)u.ambientPhase=std::fmod(u.ambientPhase+dt*(.40f+u.energy*.16f),2*pi);
            if(moving&&u.flight>=1.f)u.recordAngle=std::fmod(u.recordAngle+dt*u.spinRate*.32f,2*pi);
        }
        if(!s.backdropMode)return;
        const float pulse=std::sqrt(u.energy);
        const float reveal=smooth(u.flight/.61f);
        if(s.backdropMode>=2){
            const float slowPhase=motion?u.ambientPhase:0.f;
            const C primary=rgb(s.backdropPrimary?s.backdropPrimary:0x7782a0);
            const C secondary=rgb(s.backdropSecondary?s.backdropSecondary:0x505970);
            AmbientFrame frame;
            frame.art={art.midX()/W,art.midY()/H,art.w/W,art.h/H};
            frame.viewport={W*scale,H*scale,bottom*scale,scale};
            frame.motion={slowPhase,pulse,float(s.backdropMode),reveal};
            frame.primary=ImGui::ColorConvertU32ToFloat4(primary);
            frame.secondary=ImGui::ColorConvertU32ToFloat4(secondary);
            frame.primary.w=s.dark?1.f:0.f;frame.secondary.w=stacked?1.f:0.f;
            if(s.drawAmbient&&s.drawAmbient(d(),frame))return;
            // Solid, wallpaper-independent fallback if the graphics driver cannot compile the shader.
            const int first=d()->VtxBuffer.Size;
            shade({0,0,W,H},mix(rgb(0x111723),primary,.20f),mix(rgb(0x111723),secondary,.08f),0);
            if(s.backdropMode==2)dreamyBackdrop(art,bottom,stacked,slowPhase,pulse,primary,secondary);
            else auroraBackdrop(art,bottom,stacked,slowPhase,pulse,primary,secondary);
            fadeSince(first,reveal);
            return;
        }
        const int silkStart=d()->VtxBuffer.Size;
        shade({0,0,W,H},mix(rgb(0x121725),paint,.13f),rgb(0x111621),0);
        const float phase=u.silkPhase, center=art.midY();
        const bool sampled=s.followAlbumColors&&s.albumSecondary;
        const C cool=mix(accent,sampled?rgb(s.albumSecondary):rgb(0x6584f9),sampled?.78f:.58f);
        const C warm=sampled?paint:mix(paint,rgb(0xff9264),.34f);
        d()->PushClipRect(v(0,0),v(W,bottom),true);
        // Loosely woven washes, driven by session peak rather than a made-up
        // spectral trace. Fade under the type instead of blurring the lyrics.
        const float top=0,extent=bottom;
        const float cx=art.x+art.w*(.66f+.23f*std::cos(phase));
        const float cy=center+art.h*.29f*std::sin(phase);
        auto light=[&](float x,float y){
            const float dx=(x-cx)/(art.w*(1.14f+pulse*.48f));
            const float dy=(y-cy)/(art.h*(.88f+pulse*.47f));
            const float c=std::max(0.f,1.f-dx*dx-dy*dy);
            const float mask=stacked?sat((art.bottom()+65-y)/72):sat((W*.63f-x)/(W*.21f));
            const float ceiling=smooth(y/(chromeHeight()+64.f));
            return alpha(mix(cool,warm,sat(.54f+.51f*dy-.18f*dx)),
                         c*c*(s.dark?.38f:.23f)*(.78f+pulse)*mask*ceiling);
        };
        constexpr int cols=22, rows=14;
        C stripe[rows+1][cols+1];
        for(int j=0;j<=rows;++j)for(int i=0;i<=cols;++i)
            stripe[j][i]=light(W*i/cols,top+extent*j/rows);
        for(int j=0;j<rows;++j)for(int i=0;i<cols;++i)
            d()->AddRectFilledMultiColor(v(W*i/cols,top+extent*j/rows),v(W*(i+1)/cols,top+extent*(j+1)/rows),
                      stripe[j][i],stripe[j][i+1],stripe[j+1][i+1],stripe[j+1][i]);
        for(int j=0;j<14;++j){
            const float lane=j/13.f;
            const int first=d()->VtxBuffer.Size;
            const float spread=art.h*(.065f+pulse*.185f);
            for(int i=0;i<=88;++i) {
                const float t=i/88.f;
                float y=center+(lane-.5f)*spread*1.4f+
                    art.h*(.23f+.08f*pulse)*std::sin(phase+t*9.f-lane*.82f)+
                    spread*std::sin(t*16.f-phase*2.f+lane*1.6f);
                d()->PathLineTo(v(t*W,y));
            }
            const float glow=(1.f-std::abs(2.f*lane-1))*.105f+.047f;
            d()->PathStroke(alpha(mix(cool,accent,lane),glow*(.82f+1.25f*pulse)),0,1.15f*scale);
            for(int k=first;k<d()->VtxBuffer.Size;++k){
                auto& vertex=d()->VtxBuffer[k];
                const float t=(vertex.pos.x-origin.x)/(W*scale);
                const float y=(vertex.pos.y-origin.y)/scale;
                const float ceiling=smooth(y/(chromeHeight()+64.f));
                const float side=stacked?1.f:.13f+.87f*sat((.73f-t)*4.4f);
                vertex.col=alpha(vertex.col,float(vertex.col>>IM_COL32_A_SHIFT)/255.f*side*ceiling);
            }
        }
        d()->PopClipRect();
        fadeSince(silkStart,reveal);
    }
    void rotatingArtwork(Box photo,float radius,float angle) {
        if(!visibleInClip(photo))return;
        // Only the expanded record needs the full-resolution source. The
        // cache owns pending-HD fallback so the artwork never blinks away.
        const auto tex=(u.flight>=.60f&&s.playbackTexture&&!s.current.cover.empty())
            ?s.playbackTexture(s.current.cover,photo.w*scale)
            :texture(s.current.cover,photo.w);
        if(!tex){drawCover(s.current,photo,radius,tex);return;}
        auto* dl=d();
        const auto center=v(photo.midX(),photo.midY());
        const float diameter=photo.w*scale;
        const int first=dl->VtxBuffer.Size;
        dl->PushTextureID(tex);
        if(radius>=.499f*photo.w)dl->AddCircleFilled(center,diameter*.5f,white,144);
        else dl->AddRectFilled(at(photo),to(photo),white,radius*scale);
        dl->PopTextureID();
        // Rotate the print beneath the co-rotating optical surface.
        // Fit the intermediate rounded square inside the source photograph.
        const float cs=std::cos(angle),sn=std::sin(angle),rounding=sat(2.f*radius/photo.w);
        const float fit=1.f/(diameter*(rounding+(1.f-rounding)*(std::abs(cs)+std::abs(sn))));
        for(int i=first;i<dl->VtxBuffer.Size;++i){
            auto& pt=dl->VtxBuffer[i];
            const float x=(pt.pos.x-center.x)*fit,y=(pt.pos.y-center.y)*fit;
            pt.uv={sat(.5f+x*cs+y*sn),sat(.5f+y*cs-x*sn)};
        }
    }
    void acrylicCap(Box art,float strength,float rotation) {
        const auto c=v(art.midX(),art.midY());
        const float r=art.w*.5f*scale;
        const float gloss=.22f+.78f*specular();
        auto* dl=d();
        // Smooth cast-glass reflections across the whole face, in the same
        // local coordinates as the rotating print. A clear center preserves detail.
        constexpr int slices=144;
        constexpr float rings[]={0.f,.33f,.62f,.75f,.83f,.89f,.93f,.96f,.98f,.994f,1.f,1.006f};
        constexpr int count=int(sizeof(rings)/sizeof(rings[0]));
        const auto uv=ImGui::GetFontTexUvWhitePixel();
        dl->PrimReserve((count-1)*slices*6,count*slices);
        const unsigned base=dl->_VtxCurrentIdx;
        for(int j=0;j<count-1;++j) for(int i=0;i<slices;++i){
            const unsigned a=base+j*slices+i,b=base+j*slices+(i+1)%slices;
            dl->PrimWriteIdx(ImDrawIdx(a)); dl->PrimWriteIdx(ImDrawIdx(b)); dl->PrimWriteIdx(ImDrawIdx(b+slices));
            dl->PrimWriteIdx(ImDrawIdx(a)); dl->PrimWriteIdx(ImDrawIdx(b+slices)); dl->PrimWriteIdx(ImDrawIdx(a+slices));
        }
        // Each ring shares all 144 angular samples. Reuse unit vectors across
        // frames and evaluate the moving reflections once per angle, not vertex.
        static const auto unit=[]{
            std::array<ImVec2,slices> result;
            for(int i=0;i<slices;++i){
                const float angle=2*pi*i/slices;
                result[i]={std::cos(angle),std::sin(angle)};
            }
            return result;
        }();
        struct Light {float longArc,returnArc,cosine;};
        std::array<Light,slices> light;
        for(int i=0;i<slices;++i){
            const float local=2*pi*i/slices-rotation;
            light[i]={std::pow(sat(.5f+.5f*std::cos(local+2.15f)),6.f),
                      std::pow(sat(.5f+.5f*std::cos(local-.95f)),9.f),std::cos(local+2.22f)};
        }
        const float clarity=.033f+.035f*(1.f-transmission());
        for(float radius:rings){
            const float band=(radius-.909f)/.057f;
            const float lobe=1.f/(1.f+band*band*band*band);
            const float bevel=smooth((radius-.965f)/.032f);
            const float aa=sat((1.006f-radius)*r*.80f);
            for(int i=0;i<slices;++i){
                const auto& b=light[i];
                const float wash=sat(.42f+.40f*radius*b.cosine);
                // Reflections build toward the curved outer surface. Keep
                // the artwork itself clean instead of whitening its detail.
                const float surfaceWash=smooth((radius-.58f)/.34f);
                const float a=(.018f+clarity*wash)*surfaceWash
                    +gloss*(lobe*(.43f*b.longArc+.26f*b.returnArc)+bevel*(.12f+.43f*b.longArc+.31f*b.returnArc));
                dl->PrimWriteVtx({c.x+r*radius*unit[i].x,c.y+r*radius*unit[i].y},uv,alpha(white,a*strength*aa));
            }
        }
        dl->AddCircle(c,r-std::max(.55f,scale*.55f),alpha(white,strength*(.18f+.16f*gloss)),slices,.78f*scale);
    }

    void playerContinuity(float phase) {
        if(phase<=0)return;
        const float f=fieldOpacity();
        const C theme=mix(bg,paint,s.dark?.15f:.09f);
        const C veil=s.wallpaperVisible?mix(bg,theme,.45f):theme;
        const float a=s.wallpaperVisible?(s.dark?.13f+.48f*f:f):f;
        // Fade the scene tint behind the controls instead of adding a new layer
        // at the player bar. The wallpaper and reflections continue across it.
        const float fade=std::max(H*.65f,H-2.6f*bar);
        shade({0,0,W,fade},alpha(veil,a*phase),alpha(bg,a*.88f*phase),0);
        shade({0,fade,W,H-fade},alpha(bg,a*.88f*phase),alpha(bg,a*.15f*phase),0);
    }

    C activeVerse(float x,float y,float span) const {
        // A highlighted line must not pass the generic black/white text switch.
        // Keep the accent hue and vary value/saturation to match the sheet.
        C background=rail;
        if(photoVisible()&&s.wallpaperLuma&&glassMaterial(GlassRole::ActiveLyric)!=3){
            auto sample=[&](float p){return sat(s.wallpaperLuma(sat(p/W),sat(y/H)));};
            float brightness=(sample(x-span*.3f)+2*sample(x)+sample(x+span*.3f))*.25f;
            float neutral=s.dark?.095f:.985f;
            const float veil=s.dark?.13f+.48f*fieldOpacity():fieldOpacity();
            const float under=s.dark?.52f:.48f*(1.f-transmission());
            brightness=neutral+(brightness-neutral)*(1-veil)*(1-under);
            background=mix(black,white,brightness);
        }
        const auto rgba=ImGui::ColorConvertU32ToFloat4(paint);
        float h,sat0,value;
        ImGui::ColorConvertRGBtoHSV(rgba.x,rgba.y,rgba.z,h,sat0,value);
        const bool neutralAccent=sat0<.035f; // Preserve a deliberate grayscale choice.
        const bool lighten=luminance(background)<.19f;
        auto candidate=[&](float amount) {
            const float finalSat=lighten?.31f:.88f;
            const float saturation=neutralAccent?0.f:std::max(.30f,sat0+(finalSat-sat0)*amount);
            const float v=value+((lighten?1.f:.24f)-value)*amount;
            ImVec4 c(0,0,0,1);
            ImGui::ColorConvertHSVtoRGB(h,saturation,std::max(.24f,v),c.x,c.y,c.z);
            return ImGui::ColorConvertFloat4ToU32(c);
        };
        C best=candidate(0);
        for(int i=1;i<=20&&contrast(best,background)<3.7f;++i)best=candidate(i*.05f);
        return best;
    }
    void playerTabs(float cy) {
        // As in Lilt, the track stays mounted while the center switch changes
        // the right-hand pane. Full screen remains alone at the top right.
        constexpr float width=84.f;
        const float x=.5f*W-width;
        noDrag({x,cy-17,2*width,34});
        const float dest=u.comments?1.f:0.f;
        u.commentSlide=u.commentSlide<0?dest:approach(u.commentSlide,dest,22.f);
        Box selected{x+2+width*u.commentSlide,cy-15,width-4,30};
        box(selected,alpha(ink,s.dark?.090f:.073f),15);
        edge(selected,alpha(ink,.073f),15,.72f);
        for(int i=0;i<2;++i){
            const bool active=bool(i)==u.comments;
            const float cx=x+(i+.5f)*width;
            auto h=hit(i?"open-comments":"open-lyrics",{cx-width*.5f,cy-17,width,34});
            if(!active&&h.clicked){
                u.comments=i==1;
                u.resetComments=true;
                emit(i?"comments-open":"comments-close","",-1,i);
            }
            if(!active&&h.hover>.01f)box({cx-40,cy-15,80,30},alpha(ink,h.hover*.043f),15);
            const C c=readableInk(cx,cy,active||h.over?ink:muted);
            if(i==0)musicMark(cx-18,cy,14,c);
            else{
                const float l=cx-25;
                edge({l,cy-6,14,10},c,3.8f,1.22f);
                stroke(l+4,cy+4,l+3,cy+7,c,1.2f);
                stroke(l+3,cy+7,l+7,cy+4,c,1.2f);
                for(int k=0;k<3;++k)disc(l+4+3*k,cy-1,.81f,c);
            }
            label(cx+10,cy,i?"评论":"歌词",c,body,50,.5f,false);
        }
    }
    void commentsPane(Box area,float details) {
        const int first=d()->VtxBuffer.Size;
        const float cy=area.y+19;
        const float target=s.commentsHot?0.f:1.f;
        u.commentFilter=u.commentFilter<0?target:approach(u.commentFilter,target,20.f);
        const float left=area.x;
        for(int i=0;i<2;++i) {
            const float cx=left+46+i*93;
            bool active=bool(i)!=s.commentsHot;
            auto filter=hit(i?"latest-comments":"hot-comments",{cx-46,cy-17,92,35},nullptr,details>.5f);
            if(!active&&filter.clicked)emit(i?"comments-latest":"comments-hot");
            mid(cx,cy,i?"最新评论":"精彩评论",active||filter.over?ink:muted,active?medium:body,90);
        }
        box({left+26+93*u.commentFilter,cy+17,40,2.6f},accent,1.3f);
        if(s.commentsTotal>0&&area.w>280)label(area.end()-9,cy,"共 "+std::to_string(s.commentsTotal)+" 条",muted,body,area.w-198,1);
        const float feedTop=area.y+48,feedHeight=std::max(1.f,area.bottom()-feedTop);
        const bool failed=s.commentsState==LoadState::Failed;
        const bool pending=s.commentsState==LoadState::Loading||s.commentsState==LoadState::Idle;
        if(s.songComments.empty()) {
            const float base=feedTop+feedHeight*.5f;
            const char* message=failed?"评论加载失败":pending?"正在加载评论…":s.commentsHot?"还没有精彩评论":"还没有评论";
            const bool action=failed||(!pending&&s.commentsHot);
            mid(area.midX(),base-(action?16.f:0.f),message,muted,medium,area.w);
            if(action&&cta("retry-comments",{area.midX()-70,base+2,140,32},failed?"重新加载":"查看最新评论",false))
                emit(failed?"comments-open":"comments-latest","",-1,failed&&s.commentsHot?1.:0.);
            fadeSince(first,details);
            return;
        }
        fadeSince(first,details);
        // Retain height measurements, not the comments themselves. Width,
        // font and source changes invalidate them; paging normally just appends.
        const float textLeft=left+54.f,right=area.end()-27.f,textWidth=std::max(60.f,right-textLeft);
        const int widthPx=int(std::floor(textWidth*scale));
        if(u.resetComments||u.commentSong!=s.current.id||u.showingHot!=s.commentsHot||
           u.commentWidth!=widthPx||u.commentFont!=body->FontSize||u.commentHeights.size()>s.songComments.size()){
            if(u.resetComments||u.commentSong!=s.current.id||u.showingHot!=s.commentsHot)
                ImGui::SetNextWindowScroll({0,0});
            u.resetComments=false;u.commentSong=s.current.id;u.showingHot=s.commentsHot;
            u.commentWidth=widthPx;u.commentFont=body->FontSize;u.commentHeights.clear();
        }
        ImGui::SetCursorScreenPos(v(left,feedTop));
        ImGui::BeginChild("comment-feed",{area.w*scale,feedHeight*scale},0,smoothListFlags);
        smoothListScroll();
        float y=(ImGui::GetCursorScreenPos().y-origin.y)/scale+7.f;
        for(size_t i=0;i<s.songComments.size();++i){
            const auto& item=s.songComments[i];
            const auto* text=item.text.data();
            const auto* end=text+item.text.size();
            if(i>=u.commentHeights.size()){
                const float flow=body->CalcTextSizeA(body->FontSize,1e7f,float(widthPx),text,end).y;
                u.commentHeights.push_back(49.f+std::max(flow,body->FontSize)/scale);
            }
            const float h=u.commentHeights[i];
            if(y+h>feedTop&&y<area.bottom()) {
                const Box avatar{left+5,y+4,34,34};
                if(visibleInClip(avatar)){
                    if(auto photo=texture(item.avatar,34.f))d()->AddImageRounded(photo,at(avatar),to(avatar),{0,0},{1,1},white,17*scale);
                    else {disc(avatar.midX(),avatar.midY(),17,tint);person(avatar.midX(),avatar.midY(),accent);}
                }
                const std::string_view name=item.author.empty()?std::string_view("听友"):std::string_view(item.author);
                const float ty=y+12;
                std::string stamp;
                if(item.timestamp>0&&textWidth>=282.f){
                    std::time_t when=std::time_t(item.timestamp>100000000000LL?item.timestamp/1000:item.timestamp);
                    std::tm calendar{};
                    if(localtime_s(&calendar,&when)==0){
                        char date[24]={};std::strftime(date,sizeof date,"%Y.%m.%d",&calendar);stamp=date;
                    }
                }
                const std::string likes=item.likes>0?std::to_string(item.likes)+" 赞":"";
                const float likesWidth=likes.empty()?0.f:width(likes,body)+15.f;
                const float dateWidth=stamp.empty()?0.f:width(stamp,body)+12.f;
                const float authorWidth=std::max(42.f,textWidth-likesWidth-dateWidth);
                label(textLeft,ty,name,muted,body,authorWidth);
                if(!stamp.empty())label(textLeft+std::min(authorWidth,width(name,body))+12.f,ty,stamp,faint,body,dateWidth);
                if(!likes.empty())label(right,ty,likes,muted,body,likesWidth,1);
                auto textPos=v(textLeft,y+29.f);
                textPos.x=std::round(textPos.x);textPos.y=std::round(textPos.y);
                d()->AddText(body,body->FontSize,textPos,readableInk(textLeft+.5f*textWidth,y+h*.5f,ink,textWidth),text,end,float(widthPx));
            }
            y+=h;
        }
        if(s.commentsLoadingMore)mid(area.midX(),y+20,"正在加载更多…",muted);
        else if((!s.commentsHot&&s.commentsHasMore)||failed){
            if(cta("more-comments",{area.midX()-72,y+2,144,34},failed?"加载失败，重试":"加载更多",false))
                emit(s.commentsHot?"comments-hot":"comments-more");
        }else if(!s.commentsHot)mid(area.midX(),y+20,"已显示全部评论",faint);
        ImGui::SetCursorScreenPos(v(left,y+51));
        ImGui::Dummy({1,1});
        glassScroll(area.end()-12,feedTop+4,area.bottom()-5,feedHeight,details);
        fadeSince(0,details);
        ImGui::EndChild();
    }
    void player() {
        const float details=smooth((u.flight-.32f)/.58f),y0=(1-details)*17.f;
        const float available=H-bar, wPad=W*.065f;
        const float controlY=s.customChrome?titleY():32;
        const float topOpacity=s.fullscreen?sat(s.fullscreenControlsOpacity):1.f;
        const bool topVisible=!s.fullscreen||topOpacity>.001f;
        const bool topInteractive=!s.fullscreen||s.fullscreenControlsInteractive;
        if(topVisible){
            const int topStart=d()->VtxBuffer.Size;
            if(topInteractive)noDrag({15,controlY-17,34,34});
            if(small("collapse",32,controlY,"收起播放页",topInteractive).clicked){
                if(s.fullscreen)emit("player-exit-fullscreen");
                u.player=false;
            }
            icon(Icon::ChevronDown,32,controlY,23,muted);
            // Fullscreen is distraction-free: keep the current pane mounted, but
            // neither expose nor reserve a hit target for its windowed tabs.
            if(!s.fullscreen)playerTabs(controlY);
            const float fsX=W-27.f;
            if(topInteractive)noDrag({fsX-17,controlY-17,34,34});
            const auto fs=small("fullscreen",fsX,controlY,s.fullscreen?"退出全屏 · Esc":"全屏",topInteractive,34);
            if(fs.clicked)emit("player-fullscreen");
            const C fsColor=readableInk(fsX,controlY,fs.over?ink:muted);
            for(float dx:{-1.f,1.f})for(float dy:{-1.f,1.f}){
                const float q=s.fullscreen?4.3f:7.8f, arm=s.fullscreen?-4.f:4.f;
                const float ax=fsX+q*dx,ay=controlY+q*dy;
                stroke(ax,ay,ax-arm*dx,ay,fsColor,1.55f);
                stroke(ax,ay,ax,ay-arm*dy,fsColor,1.55f);
            }
            if(s.fullscreen)fadeSince(topStart,topOpacity);
        }
        const bool stack=W<700;
        const Box art=stageArt();
        const float x=art.x,a=art.w;
        if(photoVisible()) {
            // A soft contrast wash under lyrics with no edges at the chrome,
            // transport or center of the stage.
            constexpr int cols=16,rows=20;
            const float center=stack?(art.bottom()+available)*.5f:H*.47f;
            const float extent=stack?std::max(90.f,(available-art.bottom())*.49f):H*.43f;
            auto tone=[&](int i,int j){
                const float x=float(i)/cols,y=H*j/rows;
                const float weight=1.f-smooth(std::abs(y-center)/extent);
                return alpha(bg,(s.dark?.52f:.48f*(1.f-transmission()))*weight*(stack?1.f:smooth((x-.29f)/.32f)));
            };
            for(int j=0;j<rows;++j) for(int i=0;i<cols;++i)
                d()->AddRectFilledMultiColor(v(W*i/cols,H*j/rows),v(W*(i+1)/cols,H*(j+1)/rows),
                    tone(i,j),tone(i+1,j),tone(i+1,j+1),tone(i,j+1));
        }
        const int startsAt=d()->VtxBuffer.Size;
        ImFont* nameFont=s.playerTrackFont?s.playerTrackFont:(stack?medium:title);
        ImFont* artistFont=s.playerArtistFont?s.playerArtistFont:(stack?body:medium);
        const auto& name=s.current.title;
        const auto& artist=singer(s.current);
        const bool canLike=s.canLike&&!s.current.local;
        const float nameW=stack?W-(canLike?136.f:50.f):a-(canLike?36.f:0.f);
        const float artistW=stack?W-50.f:a;
        const float titleY=art.bottom()+(stack?24.f:39.f)+y0;
        const float artistY=art.bottom()+(stack?48.f:71.f)+y0;
        const float nameAnchor=stack?W*.5f:x, align=stack?.5f:0.f;
        label(nameAnchor,titleY,name,ink,nameFont,nameW,align);
        label(nameAnchor,artistY,artist,muted,artistFont,artistW,align);
        const float nameSpan=width(name,nameFont),artistSpan=width(artist,artistFont);
        if(canLike){
            const float likeX=stack?nameAnchor+std::min(nameW,nameSpan)*.5f+26.f:art.end()-14.f;
            likeButton("player-like",likeX,titleY,stack?20.f:23.f,s.current,details>.6f);
        }
        // Keep long titles out of the controls, but make the full metadata readable.
        if(details>.98f&&u.panel==Panel::None&&(nameSpan>nameW||artistSpan>artistW)){
            const auto truncatedHover=[&](float y,float span,float lineWidth,const ImFont* f,const char* id){
                if(span<=lineWidth)return false;
                const float left=nameAnchor-lineWidth*align,dy=f->FontSize/(2.f*scale)+2.f;
                const ImRect bounds(v(left,y-dy),v(left+lineWidth,y+dy));
                return ImGui::ItemAdd(bounds,ImGui::GetID(id),nullptr,ImGuiItemFlags_NoNav)&&
                    ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal);
            };
            if(truncatedHover(titleY,nameSpan,nameW,nameFont,"##full-track-name")||
               truncatedHover(artistY,artistSpan,artistW,artistFont,"##full-artist-name")){
                ImGui::BeginTooltip();ImGui::PushTextWrapPos(440.f*scale);
                ImGui::TextUnformatted(name.c_str());ImGui::TextUnformatted(artist.c_str());
                ImGui::PopTextWrapPos();ImGui::EndTooltip();
            }
        }
        fadeSince(startsAt,details);
        if(details<=0.f)return;
        const float top=stack?art.bottom()+68+y0:75+y0;
        const float lx=stack?wPad:W*.53f, lw=W-lx-wPad, lh=available-top-29;
        if(lh<=10)return;
        if(u.comments){commentsPane({lx,top,lw,lh},details);return;}
        // Center the active line on the visible stage, not the lyrics viewport's padding.
        const float cy=stack?top+lh*.5f:available*.5f+y0;
        if(s.lyrics.empty()&&!s.unsyncedLyrics.empty()){
            ImGui::PushID(s.current.id.c_str());
            ImGui::SetCursorScreenPos(v(lx,top));
            ImGui::BeginChild("plain-lyrics",{lw*scale,lh*scale},0,ImGuiWindowFlags_NoBackground);
            ImGui::PushStyleColor(ImGuiCol_Text,alpha(readableInk(lx+lw*.5f,top+lh*.5f,ink,lw*.6f),details));
            ImGui::PushTextWrapPos((lw-14)*scale);
            ImGui::PushFont(s.passiveLyric?s.passiveLyric:body);
            ImGui::TextUnformatted(s.unsyncedLyrics.c_str());
            ImGui::PopFont();ImGui::PopTextWrapPos();ImGui::PopStyleColor();
            ImGui::EndChild();ImGui::PopID();
            return;
        }
        if(s.lyrics.empty()){
            const char* empty=s.lyricsState==1?"正在加载歌词…":s.lyricsState==3?"歌词加载失败":
                               s.lyricsState==2?"这首歌暂无歌词":"暂无歌词";
            mid(lx+lw*.5f,cy,empty,alpha(muted,details),medium,lw);return;
        }
        int idx=int(std::upper_bound(s.lyrics.begin(),s.lyrics.end(),s.position,[](double t,const ViewLyric& l){return t<l.seconds;})-s.lyrics.begin())-1;
        const int count=int(s.lyrics.size());
        if(s.interludeComments&&s.playing&&!s.current.id.empty()){
            const double previous=idx<0?0:s.lyrics[idx].seconds;
            const double next=idx+1<count?s.lyrics[idx+1].seconds:s.duration;
            if(next-previous>=14&&s.position>=previous+5&&s.position<=next-2){
                if(s.interludeRequested!=s.current.id&&out.type.empty())emit("interlude-comment",s.current.id);
                if(s.interludeRequested==s.current.id&&!s.interludeComment.text.empty()){
                    const float cw=std::min(520.f,lw);
                    const Box b{lx+(lw-cw)*.5f,cy-62,cw,124.f};
                    if(!refract(b,16,GlassRole::ActiveLyric,.80f))box(b,alpha(surface,.78f),16);
                    label(b.x+20,b.y+26,"间奏 · 热评",accent,body,b.w-42,.0f,false);
                    label(b.x+20,b.y+60,s.interludeComment.text,ink,medium,b.w-40,.0f,false);
                    label(b.x+20,b.y+94,s.interludeComment.author,muted,body,b.w-40,.0f,false);
                    return;
                }
            }
        }
        const double now=ImGui::GetTime();
        bool manual=u.manualUntil>now;
        const auto wheel=ImGui::GetIO().MouseWheel;
        if(u.panel==Panel::None && wheel!=0 && ImGui::IsMouseHoveringRect(v(lx,top),v(lx+lw,top+lh))) {
            u.manualLine=std::clamp((manual?u.manualLine:std::max(0,idx))+(wheel>0?-2:2),0,count-1);
            u.manualUntil=now+5;manual=true;
        }
        // Animate only a real, continuous lyric advance. Opening the player,
        // changing tracks and hand-scrolling should never replay this beat.
        const bool continuous=!manual&&!caesarui::ReducedMotion()&&idx>=0&&u.lyricLine>=0&&
            u.verseFrame==ImGui::GetFrameCount()-1&&u.previousVerse>=0;
        if(!continuous)u.verseStarted=-100.;
        else if(idx!=u.previousVerse)
            u.verseStarted=idx>u.previousVerse&&idx-u.previousVerse<=5?now:-100.;
        u.previousVerse=manual?-1:idx;u.verseFrame=ImGui::GetFrameCount();
        const float verseTime=sat(float(now-u.verseStarted)/.265f);
        const float settle=1.f-std::pow(1.f-verseTime,3.f);
        const float lift=12.f*(1.f-settle);
        const float chase=verseTime<1.f?5.9f*std::sin(2*pi*verseTime)*(1.f-.37f*verseTime):0.f;
        int focused=manual?u.manualLine:std::max(idx,0);
        if(u.lyricLine<0||std::abs(u.lyricLine-focused)>5)u.lyricLine=float(focused);
        u.lyricLine=approach(u.lyricLine,float(focused),13.f);
        const float step=stack?48.f:std::clamp(lh*.102f,55.f,70.f);
        const float clipBottom=top+lh-(manual?33.f:0.f);
        const float textBottom=manual?clipBottom:H;
        // Future lines are drawn on the same scene as the artwork. Only their
        // input targets end above the footer; the glass samples the actual lines.
        // A single lens behind the active words; the text is drawn afterwards.
        // Same-time translation lines share the plate, just like wrapped text.
        std::array<std::string_view,6> activeLines{};
        size_t lines=0;
        int firstActive=idx;
        ImFont* activeFont=s.activeLyric?s.activeLyric:title;
        const float activeSize=activeFont->FontSize;
        const float activeGap=activeSize/scale*1.17f;
        const float activeMax=std::max(48.f,lw-8.f);
        const float plateGutter=std::min(18.f,wPad*.42f);
        const size_t lineLimit=size_t(std::clamp(int((clipBottom-top-20.f)/activeGap),1,int(activeLines.size())));
        float activeY=cy+(idx-u.lyricLine)*step,plateExtra=0.f;
        if(idx>=0&&activeY>=top-150.f&&activeY<=clipBottom+150.f){
            while(firstActive>0&&idx-firstActive<12&&s.lyrics[firstActive-1].seconds==s.lyrics[idx].seconds)--firstActive;
            for(int j=firstActive;j<=idx&&lines<lineLimit;++j){
                std::string_view rest=s.lyrics[j].text;
                while(!rest.empty()&&lines<lineLimit){
                    auto end=rest.data()+rest.size();
                    const auto newline=rest.find('\n');
                    if(newline!=rest.npos)end=rest.data()+newline;
                    const char* split=lines+1==lineLimit?end:activeFont->CalcWordWrapPositionA(activeSize/activeFont->FontSize,rest.data(),end,activeMax*scale);
                    if(split==rest.data()&&end!=split){
                        unsigned int cp=0;split+=std::max(1,ImTextCharFromUtf8(&cp,split,end));
                    }
                    const size_t len=size_t(split-rest.data());
                    if(len){
                        activeLines[lines++]=rest.substr(0,len);
                    }
                    rest.remove_prefix(len);
                    while(!rest.empty()&&(rest.front()==' '||rest.front()=='\t'||rest.front()=='\n'||rest.front()=='\r'))rest.remove_prefix(1);
                }
            }
        }
        const C highlight=activeVerse(lx+lw*.5f,activeY,lw);
        if(lines){
            const float height=lines*activeGap+26.f;
            // Span the lyric column even for short lines, with room on both sides.
            const Box target{lx-plateGutter,activeY+chase-height*.5f,lw+2.f*plateGutter,height};
            auto& plate=u.lyricPlate;
            if(plate.h<=0||std::abs(plate.midY()-activeY)>lh)
                plate=target;
            else{
                const float h=approach(plate.h,target.h,23.f);
                const float y=approach(plate.midY(),target.midY(),28.f)-h*.5f;
                plate={approach(plate.x,target.x,22.f),y,approach(plate.w,target.w,24.f),h};
            }
            plateExtra=std::max(0.f,(plate.h-step)*.52f);
            const float p=sat(std::min(activeY-top+height*.28f,clipBottom-activeY+height*.28f)/40.f)*details;
            ImGui::PushClipRect(v(lx-plateGutter-1,top),v(lx+lw+plateGutter+1,clipBottom),true);
            if(p>.005f&&!refract(plate,std::min(19.f,plate.h*.38f),GlassRole::ActiveLyric,p))
                box(plate,alpha(rail,p*.9f),std::min(19.f,plate.h*.38f));
            ImGui::PopClipRect();
        }else u.lyricPlate={};
        ImGui::PushClipRect(v(lx,top),v(lx+lw,textBottom),true);
        for(int i=std::max(0,int(u.lyricLine)-14); i<std::min(count,int(u.lyricLine)+15);++i) {
            if(lines&&i>=firstActive&&i<idx)continue;
            const float lineY=cy+(i-u.lyricLine+(lines&&i<firstActive?idx-firstActive:0))*step+
                (lines?(i<idx?-plateExtra:i>idx?plateExtra:0.f):0.f);
            if(lineY<top-82.f || lineY>textBottom+36.f)continue;
            const float endFade=manual?sat((clipBottom-lineY)/48.f):
                (1.f-.44f*smooth((lineY-available+43.f)/(bar+43.f)));
            const float opacity=details*sat((lineY-top)/48.f)*endFade
                *(i==idx||i==focused?1.f:std::max(.46f,1.f-std::abs(i-u.lyricLine)*.125f));
            ImGui::PushID(i);
            const float hitHeight=i==idx&&lines?std::max(step,u.lyricPlate.h):step;
            const float hitTop=std::max(top,lineY-hitHeight*.5f);
            const float hitBottom=std::min(manual?clipBottom:available-2.f,lineY+hitHeight*.5f);
            Hit hitLine{};
            if(hitBottom>hitTop&&lineY<available-3.f)
                hitLine=hit("lyric",{lx,hitTop,lw,hitBottom-hitTop},nullptr,s.seekingEnabled&&details>.6f);
            if(hitLine.clicked){emit("seek","",-1,s.lyrics[i].seconds);u.manualUntil=0;}
            C col=i==idx?highlight:hitLine.over?accent:muted;
            const float anchor=stack?lx+lw/2:lx;
            const std::string_view text=s.lyrics[i].text;
            ImFont* font=s.passiveLyric?s.passiveLyric:(i==idx&&!stack?title:medium);
            if(i==idx&&lines){
                const float left=stack?lx+lw*.5f:lx+4.f;
                for(size_t k=0;k<lines;++k){
                    const float y=lineY+lift+(float(k)-float(lines-1)*.5f)*activeGap;
                    const float visible=sat(std::min(y-top,clipBottom-y)/29.f)*details*(.42f+.58f*settle);
                    // Animate the plate and translate/fade the line; never resample raster glyphs.
                    label(left,y,activeLines[k],alpha(highlight,visible),activeFont,activeMax,stack?.5f:0.f,false);
                }
            }else if(width(text,font)<=lw) {
                label(anchor,lineY,text,alpha(col,opacity),font,lw,stack?.5f:0,i!=idx);
            }else{
                if(font->FontSize*2.f>step*scale)font=medium;
                const char* end=text.data()+text.size();
                const char* split=font->CalcWordWrapPositionA(1,text.data(),end,lw*scale);
                const size_t n=size_t(split-text.data());
                const float dy=.54f*font->FontSize/scale;
                label(anchor,lineY-dy,text.substr(0,n),alpha(col,opacity),font,lw,stack?.5f:0,i!=idx);
                label(anchor,lineY+dy,text.substr(n),alpha(col,opacity),font,lw,stack?.5f:0,i!=idx);
                if(hitLine.over&&ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))ImGui::SetTooltip("%s",s.lyrics[i].text.c_str());
            }
            ImGui::PopID();
        }
        ImGui::PopClipRect();
        if(manual&&cta("follow",{lx+lw*.5f-72,top+lh-31,144,31},"回到当前歌词",false))u.manualUntil=0;
    }
    static constexpr ImGuiWindowFlags flags=ImGuiWindowFlags_NoDecoration|ImGuiWindowFlags_NoSavedSettings|
        ImGuiWindowFlags_NoMove|ImGuiWindowFlags_NoResize|ImGuiWindowFlags_NoBackground|
        ImGuiWindowFlags_NoScrollWithMouse|ImGuiWindowFlags_NoBringToFrontOnFocus;
    void wallpaperPicker(Box pane) {
        const float x=pane.x+20.f, y=pane.y+105.f, gap=10.f;
        const float w=(pane.w-40.f-2.f*gap)/3.f, h=w*9.f/16.f;
        const char* names[]={"跟随主题","夜湖","余晖","极光","本地图片"};
        const int count=s.wallpaperCustomAvailable?5:4;
        for(int i=0;i<count;++i) {
            ImGui::PushID(i);
            Box card{x+(i%3)*(w+gap),y+(i/3)*91.f,w,h};
            auto pick=hit("wallpaper",{card.x,card.y,card.w,h+24});
            if(pick.clicked)emit("wallpaper","",-1,i);
            const bool selected=i==s.wallpaper;
            if(!caesarui::ReducedMotion())card.y-=pick.hover*1.5f-(pick.held?1.4f:0.f);
            const ImTextureID image=i!=0&&s.wallpaperPreview?s.wallpaperPreview(i):ImTextureID{};
            if(image)d()->AddImageRounded(image,at(card),to(card),{0,0},{1,1},white,10*scale);
            else if(i==0)shade(card,mix(bg,paint,.36f),mix(rail,paint,.04f),10,true);
            else box(card,rail,10);
            if(pick.hover>.01f)box(card,alpha(white,pick.hover*.08f),10);
            if(selected) {
                edge({card.x-2,card.y-2,card.w+4,card.h+4},accent,12,1.6f);
                disc(card.end()-13,card.bottom()-13,9,paint);
                icon(Icon::Check,card.end()-13,card.bottom()-13,13,onPaint);
            }else edge(card,alpha(ink,.095f),10);
            mid(card.midX(),card.bottom()+14,names[i],selected?accent:pick.over?ink:muted,body,w);
            ImGui::PopID();
        }
        Box open{x+(count-3)*(w+gap),y+91.f,count==5?w:2*w+gap,h};
        auto choose=hit("choose-local-wallpaper",{open.x,open.y,open.w,h+24});
        if(choose.clicked)emit("wallpaper-file");
        if(!caesarui::ReducedMotion())open.y-=choose.hover*1.5f-(choose.held?1.4f:0.f);
        box(open,alpha(ink,.044f+.043f*choose.hover),10);
        edge(open,alpha(ink,.09f+.055f*choose.hover),10);
        C hint=choose.over?accent:muted;
        const float cx=open.midX(),cy=open.midY();
        stroke(cx-8,cy,cx+8,cy,hint,1.7f);
        stroke(cx,cy-8,cx,cy+8,hint,1.7f);
        mid(cx,open.bottom()+14,count==5?"更换图片":"选择本地图片",hint,body,open.w);
    }
    void appearance(Box pane) {
        const float x=pane.x+20,y=pane.y, span=pane.w-40;
        label(x,y+27,"主题",ink,medium);
        if(s.editGlass&&cta("glass-lab",{pane.end()-217,y+12,68,30},"调试",false)){
            s.editGlass(GlassRole::Home);u.panel=Panel::None;
        }
        const char* lyricAction=!s.desktopLyrics?"桌面歌词":s.desktopLyricLocked?"解锁歌词":"锁定歌词";
        if(cta("lyric-control",{pane.end()-141,y+12,90,30},lyricAction,false))
            emit(s.desktopLyrics?"desktop-lyrics-lock":"desktop-lyrics");
        constexpr float tabWidth=78.f;
        Box tabs{x,y+56,tabWidth*3+6,34};
        box(tabs,alpha(ink,.071f),17);
        if(u.tabOffset<0)u.tabOffset=float(u.appearanceTab);
        u.tabOffset=approach(u.tabOffset,float(u.appearanceTab),22);
        Box selectedTab{x+3+tabWidth*u.tabOffset,y+59,tabWidth,28};
        box(selectedTab,mix(surface,accent,.105f),14);
        edge(selectedTab,alpha(ink,.085f),14);
        const char* tabTitles[]={"玻璃效果","主题色","背景"};
        const char* tabIds[]={"glass-tab","color-tab","wallpaper-tab"};
        for(int i=0;i<3;++i) {
            Box tab{x+3+i*tabWidth,y+56,tabWidth,34};
            auto h=hit(tabIds[i],tab);
            if(h.clicked){u.appearanceTab=i;u.editingHex=false;}
            mid(tab.midX(),tab.midY(),tabTitles[i],i==u.appearanceTab?accent:h.over?ink:muted);
        }
        if(cta("reset-appearance",{pane.end()-106,y+58,86,30},"恢复默认",false)){
            if(u.appearanceTab==2)emit("wallpaper","",-1,0);
            else if(u.appearanceTab==1)emit("accent","",-1,0xff7697);
            else emit("glass-reset");
        }
        if(u.appearanceTab==2){wallpaperPicker(pane);return;}
        if(u.appearanceTab==0) {
            const char* params[]={"glass-transparency","glass-refraction","glass-gloss"};
            const char* names[]={"透明度","折射","高光"};
            const int values[]={s.glassTransparency,s.glassRefraction,s.glassGloss};
            for(int i=0;i<3;++i) {
                const float cy=y+128+i*43;
                Box track{x+67,cy-15,span-124,30};
                auto h=hit(params[i],track,nullptr,true);
                const int initial=std::clamp(values[i],0,100);
                int n=initial;
                if(h.held||h.clicked) {
                    const float r=sat((ImGui::GetIO().MousePos.x-at(track).x)/(track.w*scale));
                    n=int(r*100.f+.5f);
                }else if(ImGui::IsItemFocused()){
                    if(ImGui::IsKeyPressed(ImGuiKey_LeftArrow))n=std::max(0,n-1);
                    if(ImGui::IsKeyPressed(ImGuiKey_RightArrow))n=std::min(100,n+1);
                    if(ImGui::IsKeyPressed(ImGuiKey_Home))n=0;
                    if(ImGui::IsKeyPressed(ImGuiKey_End))n=100;
                }
                if(n!=initial)emit(params[i],"",-1,n);
                const float amount=n*.01f*track.w;
                const C c=accent;
                label(x,cy,names[i],ink);
                label(x+span,cy,std::to_string(n)+"%",h.held?c:muted,body,52,1);
                box({track.x,cy-2.6f,track.w,5.2f},alpha(ink,.13f),2.6f);
                box({track.x,cy-2.6f,amount,5.2f},c,2.6f);
                const float thumb=track.x+amount,r=7.6f+(h.held?1.8f:h.hover);
                disc(thumb,cy+1,r+1,alpha(black,.21f));
                disc(thumb,cy,r,surface);
                d()->AddCircle(v(thumb,cy),r*scale,c,32,1.65f*scale);
                disc(thumb,cy,r*.47f,c);
            }
            return;
        }
        if(u.appearanceTab==1){
            const float cy=y+109.f;
            auto follow=hit("album-colors",{x,cy-15,span,30});
            if(follow.clicked)emit("album-colors");
            label(x,cy,"跟随封面取色",ink);
            label(x+109,cy,"关闭后恢复自选色",muted,body,span-159);
            const float target=s.followAlbumColors?1.f:0.f;
            u.followProgress=u.followProgress<0?target:approach(u.followProgress,target,21.f);
            const float left=x+span-38;
            const C track=mix(mix(surface,ink,.20f+follow.hover*.08f),accent,u.followProgress);
            box({left,cy-11,38,22},track,11);
            const float knob=left+11+16*u.followProgress;
            disc(knob,cy+.8f,8.8f,alpha(black,.16f));
            disc(knob,cy,follow.held?7.f:8.2f,mix(white,s.dark?bg:white,u.followProgress));
        }
        // The color editor always represents the saved manual pigment, even
        // while the playing album drives the rest of the interface.
        const unsigned manual=s.manualAccentRgb&0xffffff;
        const unsigned palette[]={0xff7697,0xf97445,0xe3a853,0x29b685,0x1fb6c8,0x508afa,0x926cff,0xcb68cf};
        for(int i=0;i<8;++i){
            ImGui::PushID(i);
            const float cx=x+16+i*(span-32)/7,cy=y+141;
            auto h=small("swatch",cx,cy,nullptr,true,32);
            if(h.clicked)emit("accent","",-1,palette[i]);
            disc(cx,cy,11.f+h.hover*2.f-(h.held?1.f:0.f),rgb(palette[i]));
            if(manual==palette[i])icon(Icon::Check,cx,cy,16,luminance(rgb(manual))>.205f?rgb(0x16141a):white);
            ImGui::PopID();
        }
        if(u.appearanceTab!=1)return;
        const char* channels[]={"R","G","B"};
        for(int i=0;i<3;++i){
            auto shift=8u*(2-i);
            unsigned mask=255u<<shift;
            unsigned part=(manual&mask)>>shift,base=manual&~mask;
            float cy=y+170+i*27.f;
            Box track{x+29,cy-12,span-76,24};
            auto h=hit(channels[i],track);
            if(h.held||h.clicked){
                float r=sat((ImGui::GetIO().MousePos.x-at(track).x)/(track.w*scale));
                part=unsigned(r*255.f+.5f);
                emit("accent","",-1,base|(part<<shift));
            }
            label(x,cy,channels[i],muted);
            shade({track.x,cy-3.5f,track.w,7},rgb(base),rgb(base|mask),3.5f,true);
            float pos=track.x+track.w*float(part)/255;
            disc(pos,cy+1,8+h.hover,alpha(black,.26f));
            disc(pos,cy,7+h.hover,white);
            disc(pos,cy,4+h.hover,rgb(base|(part<<shift)));
            label(x+span,cy,std::to_string(part),muted,body,42,1);
        }
        stroke(x,y+240,x+span,y+240,line);
        label(x,y+262,"自选颜色",muted);
        box({pane.end()-154,y+252,20,20},rgb(manual),6);
        if(!u.editingHex)std::snprintf(u.hex,sizeof(u.hex),"%06X",manual);
        label(pane.end()-125,y+262,"#",muted);
        ImGui::SetCursorScreenPos(v(pane.end()-109,y+247));ImGui::SetNextItemWidth(89*scale);
        ImGui::PushStyleColor(ImGuiCol_FrameBg,rail);ImGui::PushStyleColor(ImGuiCol_Text,ink);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding,7*scale);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,{9*scale,(30*scale-body->FontSize)*.5f});
        const auto flags=ImGuiInputTextFlags_CharsHexadecimal|ImGuiInputTextFlags_CharsUppercase|ImGuiInputTextFlags_AutoSelectAll;
        if(ImGui::InputText("##hex",u.hex,sizeof(u.hex),flags)&&std::string_view(u.hex).size()==6){
            unsigned n=0;
            for(unsigned i=0;i<6;++i){char c=u.hex[i];n=(n<<4)|unsigned(c<='9'?c-'0':c-'A'+10);}
            emit("accent","",-1,n);
        }
        u.editingHex=ImGui::IsItemActive();
        ImGui::PopStyleVar(2);ImGui::PopStyleColor(2);
    }
    // The queue, account flyout, song menu and settings menus all sample
    // the scene underneath through the same live, user-editable lens profile.
    // Keep the contrast flag in effect until the caller finishes drawing text.
    void queueSurface(Box pane,float radius=20.f,float appear=1.f) {
        const auto material=glassMaterial(GlassRole::Queue);
        const bool optical=material!=3&&bool(s.compositeGlass);
        shadow(pane,radius,optical?.15f:.22f);
        queueGlass=refract(pane,radius,GlassRole::Queue,appear);
        if(queueGlass){
            const float veil=s.dark?.14f+.19f*(1.f-transmission()):.20f*(1.f-transmission());
            shade(pane,alpha(bg,veil*.82f),alpha(bg,veil),radius);
        }else if(material==0){
            caesarui::GlassSurface(d(),at(pane),to(pane),radius*scale,surface,alpha(ink,.12f),0,0,.46f);
        }else{
            box(pane,surface,radius);edge(pane,alpha(ink,.13f),radius);
        }
    }
    void offerSongMenu(Box b,const ViewTrack& tr,const char* source,int index,Box art) {
        if(u.songMenu.open||u.playlistMenu.open||!(u.panel==Panel::None||paintingPopup)||(u.flight>0.f&&!paintingPopup)||
           !ImGui::IsMouseClicked(ImGuiMouseButton_Right)||!ImGui::IsWindowHovered()||
           !ImGui::IsMouseHoveringRect(at(b),to(b)))return;
        const auto p=ImGui::GetMousePos();
        u.songMenu={true,ImGui::GetFrameCount(),index,(p.x-origin.x)/scale,(p.y-origin.y)/scale,source,tr.id,art};
        u.searchOpen=u.searchFocus=u.editing=false;
    }
    void showSongMenu() {
        auto& m=u.songMenu;
        if(!m.open)return;
        if(W<210.f||H<260.f){m.open=false;return;}
        const bool queueRow=m.source=="queue",miniRow=m.source=="current";
        if(miniRow){
            // Repeated tracks may have the same MID. Validate both the queue
            // position and immutable song ID before allowing any menu command.
            if(u.player||m.id.empty()||s.queueIndex!=m.index||s.current.id!=m.id){m.open=false;return;}
            m.art=miniArt();
        }
        const auto& tracks=(queueRow||miniRow)?s.queue:m.source=="liked"?s.liked:m.source=="playlist"?s.playlistTracks:
                           m.source=="results"?s.results:s.recommendations;
        // Never dispatch a stale row number after a refresh or queue change.
        if(m.index<0||m.index>=int(tracks.size())||tracks[m.index].id!=m.id||
           (queueRow?u.panel!=Panel::Queue:u.panel!=Panel::None)){m.open=false;return;}
        const auto& tr=tracks[m.index];
        const bool validMid=!m.id.empty()&&m.id.size()<=20&&std::all_of(m.id.begin(),m.id.end(),[](char c){return c>='0'&&c<='9';});
        const bool next=queueRow?m.index!=s.queueIndex&&m.index!=s.queueIndex+1:s.queue.size()<500;
        const char* reason=!queueRow?"播放队列已满":m.index==s.queueIndex?"正在播放这首歌":"已经是下一首";
        const float w=std::min(W-16.f,std::max(198.f,width("复制歌名和歌手",body)+68.f));
        const bool mine=m.source=="playlist"&&std::any_of(s.ownPlaylists.begin(),s.ownPlaylists.end(),
            [&](auto const& row){return row.id==s.selectedPlaylist.id;});
        const bool library=s.signedIn&&!s.playlistWriting;
        const int libraryRows=library?(mine?2:1):0;
        const int detailRows=int(!tr.albumMid.empty())+int(!tr.artistMid.empty());
        const float top=chromeHeight()+8.f,room=H-8.f-top;
        const int regularRows=5+libraryRows+detailRows;
        const float gap=s.editGlass?9.f:0.f;
        const int count=regularRows+int(bool(s.editGlass));
        const float step=std::min(36.f,(room-16.f-gap)/count);
        const float h=std::min(room,16.f+step*count+gap);
        const bool first=m.frame==ImGui::GetFrameCount();
        // Mini menus follow the cover through resize and sit above the strip.
        // Compact only as needed to keep every entry outside the caption area.
        const float px=miniRow?m.art.x:m.x+4+w>W-8?m.x-w-4:m.x+4;
        const float py=miniRow?H-bar-8-h:m.y+4+h>H-8?m.y-h-4:m.y+4;
        const Box pane{std::clamp(px,8.f,std::max(8.f,W-w-8)),
                       std::clamp(py,top,std::max(top,H-h-8)),w,h};
        if(!first&&(ImGui::IsKeyPressed(ImGuiKey_Escape,false)||ImGui::IsMouseClicked(ImGuiMouseButton_Right)||
           (ImGui::IsMouseClicked(0)&&!ImGui::IsMouseHoveringRect(at(pane),to(pane),false)))){m.open=false;return;}
        ImGui::SetNextWindowPos(origin);
        ImGui::SetNextWindowSize({W*scale,H*scale});
        if(first)ImGui::SetNextWindowFocus();
        ImGui::Begin("##SongMenu",nullptr,flags&~ImGuiWindowFlags_NoBringToFrontOnFocus);
        paintingPopup=true;
        queueSurface(pane);
        ImGui::PushID(m.source.c_str());
        ImGui::PushID(m.id.c_str());
        ImGui::PushID(m.index);
        auto item=[&](int i,const char* caption,Icon glyph,bool enabled=true,const char* why=nullptr) {
            const Box row{pane.x+7,pane.y+8+step*i+(i==regularRows?gap:0.f),pane.w-14,step-2};
            ImGui::PushID(i);
            const auto h=hit("action",row,nullptr,enabled);
            if(h.hover>0.f)box(row,alpha(paint,h.hover*(h.held?.24f:.15f)),9);
            if(!enabled&&why&&ImGui::IsMouseHoveringRect(at(row),to(row)))ImGui::SetTooltip("%s",why);
            const C col=!enabled?alpha(muted,.47f):h.over?accent:muted;
            icon(glyph,row.x+19,row.midY(),17,col);
            label(row.x+39,row.midY(),caption,enabled?ink:col,body,row.w-46);
            ImGui::PopID();
            if(h.clicked)m.open=false;
            return h.clicked;
        };
        if(item(0,"下一首播放",Icon::ArrowRight,next,reason))emit("play-next",m.source,m.index);
        const bool now=queueRow&&s.queueIndex==m.index;
        if(item(1,now&&s.playing?"暂停":"播放",now&&s.playing?Icon::Pause:Icon::Play)){
            if(now)emit("toggle");else emit("play",m.source,m.index);
        }
        if(queueRow){
            if(item(2,"移出队列",Icon::Minus,!now,"正在播放的歌曲不能移出队列"))emit("remove","",m.index);
        }else if(item(2,"加入队尾",Icon::Plus,s.queue.size()<500,"播放队列已满"))enqueue(m.source.c_str(),m.index,tr,m.art);
        if(item(3,"复制歌名和歌手",Icon::Copy)){
            const auto text=tr.artist.empty()?tr.title:tr.title+" - "+tr.artist;
            ImGui::SetClipboardText(text.c_str());
        }
        if(item(4,"复制歌曲链接",Icon::Link,validMid,"这首歌没有可分享的链接"))
            ImGui::SetClipboardText(("https://music.163.com/#/song?id="+m.id).c_str());
        if(library&&item(5,"添加到歌单",Icon::Plus))
            openPlaylistDialog(PlaylistDialog::AddTrack,{},tr.title,tr.id,m.source,m.index);
        if(library&&mine&&item(6,"从歌单移除",Icon::Minus))
            openPlaylistDialog(PlaylistDialog::RemoveTrack,s.selectedPlaylist.id,tr.title,tr.id,m.source,m.index);
        int nextRow=5+libraryRows;
        if(!tr.albumMid.empty()&&item(nextRow++,"查看专辑",Icon::Album))openCatalogDetail(false,tr.albumMid);
        if(!tr.artistMid.empty()&&item(nextRow++,"查看歌手",Icon::Artist))openCatalogDetail(true,tr.artistMid);
        if(s.editGlass){
            const float separator=pane.y+11.f+step*regularRows;
            stroke(pane.x+14,separator,pane.end()-14,separator,alpha(ink,.10f));
            if(item(nextRow,"调试此类玻璃",Icon::Droplet))s.editGlass(queueRow?GlassRole::QueueSong:GlassRole::Song);
        }
        ImGui::PopID();ImGui::PopID();ImGui::PopID();
        ImGui::End();
        queueGlass=paintingPopup=false;
    }
    void showPlaylistMenu() {
        auto& m=u.playlistMenu;
        if(!m.open)return;
        if(!s.signedIn||s.playlistWriting||u.panel!=Panel::None||u.playlistDialog!=PlaylistDialog::None||W<210.f||H<200.f){
            m.open=false;return;
        }
        const auto& lists=m.own?s.ownPlaylists:s.savedPlaylists;
        const auto found=std::find_if(lists.begin(),lists.end(),[&](const auto& p){return !p.id.empty()&&p.id==m.id;});
        if(found==lists.end()){m.open=false;return;}
        m.title=found->title;
        const float w=std::min(W-16.f,std::max(176.f,width("取消收藏歌单",body)+68.f));
        const int regularRows=m.own?2:1;
        const int totalRows=regularRows+1; // +1 destructive action after separator
        const float step=36.f, gap=9.f;
        const float h=16.f+step*totalRows+gap;
        const float top=chromeHeight()+8.f;
        const bool first=m.frame==ImGui::GetFrameCount();
        const float px=m.x+4+w>W-8?m.x-w-4:m.x+4;
        const float py=m.y+4+h>H-8?m.y-h-4:m.y+4;
        const Box pane{std::clamp(px,8.f,std::max(8.f,W-w-8)),
                       std::clamp(py,top,std::max(top,H-h-8)),w,h};
        if(!first&&(ImGui::IsKeyPressed(ImGuiKey_Escape,false)||ImGui::IsMouseClicked(ImGuiMouseButton_Right)||
           (ImGui::IsMouseClicked(0)&&!ImGui::IsMouseHoveringRect(at(pane),to(pane),false)))){m.open=false;return;}
        ImGui::SetNextWindowPos(origin);
        ImGui::SetNextWindowSize({W*scale,H*scale});
        if(first)ImGui::SetNextWindowFocus();
        ImGui::Begin("##PlaylistMenu",nullptr,flags&~ImGuiWindowFlags_NoBringToFrontOnFocus);
        paintingPopup=true;
        queueSurface(pane);
        ImGui::PushID(m.id.c_str());
        auto item=[&](int i,const char* caption,Icon glyph,bool destructive=false) {
            const Box row{pane.x+7,pane.y+8+step*i+(i>=regularRows?gap:0.f),pane.w-14,step-2};
            ImGui::PushID(i);
            const auto h=hit("pl-action",row);
            const C danger=mix(ink,IM_COL32(255,130,138,255),.78f);
            const C tint=destructive?danger:paint;
            if(h.hover>0.f)box(row,alpha(tint,h.hover*(h.held?.24f:.15f)),9);
            const C iconCol=destructive?(h.over?danger:muted):(h.over?accent:muted);
            const C textCol=destructive&&h.over?danger:ink;
            icon(glyph,row.x+19,row.midY(),17,iconCol);
            label(row.x+39,row.midY(),caption,textCol,body,row.w-46);
            ImGui::PopID();
            if(h.clicked)m.open=false;
            return h.clicked;
        };
        if(item(0,"打开歌单",Icon::ArrowRight)){u.go(Page::Playlist);emit("open-playlist",m.id);}
        if(m.own&&item(1,"重命名",Icon::Typography))
            openPlaylistDialog(PlaylistDialog::Rename,m.id,m.title);
        const float separator=pane.y+11.f+step*regularRows;
        stroke(pane.x+14,separator,pane.end()-14,separator,alpha(ink,.10f));
        if(m.own){
            if(item(2,"删除歌单",Icon::Close,true))
                openPlaylistDialog(PlaylistDialog::Delete,m.id,m.title);
        }else{
            if(item(1,"取消收藏",Icon::Close,true))
                openPlaylistDialog(PlaylistDialog::Unfavorite,m.id,m.title);
        }
        ImGui::PopID();
        ImGui::End();
        queueGlass=paintingPopup=false;
    }
#include "playlist_ui.inc"
    void overlay() {
        if(u.panel==Panel::None)return;
        const bool auth=u.panel==Panel::Account,style=u.panel==Panel::Appearance;
        const bool compact=auth&&s.signedIn;
        u.appear=approach(u.appear,1,17);
        float w=std::min(W-32,compact?272.f:auth?380.f:style?374.f:398.f);
        float h=style?(u.appearanceTab==0?251.f:294.f):auth?std::min(H-26-chromeHeight(),compact?155.f:430.f):
                  std::min(H-bar-28-chromeHeight(),std::clamp(s.queue.size()*56.f+73,170.f,510.f));
        Box pane{auth?(W-w)*.5f:W-18-w,(style?53.f:auth?(H-h+chromeHeight())*.5f:H-bar-8-h)
                 +(1-u.appear)*(style?-12.f:17.f),w,h};
        // The signed-in panel is a menu anchored to the sidebar, not a modal.
        if(compact) {
            pane.x=12.f;
            pane.y=std::min(116.f-(1-u.appear)*7.f,H-h-12.f);
        }
        bool outside=!ImGui::IsMouseHoveringRect(at(pane),to(pane),false);
        if(!u.songMenu.open&&!u.panelFocus&&(ImGui::IsKeyPressed(ImGuiKey_Escape,false)||(outside&&ImGui::IsMouseClicked(0)))) {
            if(auth&&!s.signedIn)emit("cancel-login");u.panel=Panel::None;return;
        }
        ImGui::SetNextWindowPos(origin);ImGui::SetNextWindowSize({W*scale,H*scale});
        if(u.panelFocus)ImGui::SetNextWindowFocus();
        ImGui::Begin("##MusicPanel",nullptr,flags & ~ImGuiWindowFlags_NoBringToFrontOnFocus);
        paintingPopup=true;
        u.panelFocus=false;
        if(auth&&!compact)box({0,0,W,H},alpha(black,.39f*u.appear));
        if(compact||u.panel==Panel::Queue)queueSurface(pane,20.f,u.appear);
        else{
            // Login is a modal with a QR code, not a see-through flyout.
            shadow(pane,20,.22f);
            lens(pane,2);
            const float opacity=1.f-transmission()*(auth?.02f:s.material==1?.035f:.075f);
            if(s.material==0)caesarui::GlassSurface(d(),at(pane),to(pane),20*scale,alpha(surface,opacity),alpha(ink,.12f),0,0,.46f);
            else {box(pane,alpha(surface,opacity),20);edge(pane,alpha(ink,.13f),20);}
        }
        float x=pane.x,y=pane.y,cx=pane.midX(),cy=pane.midY();
        if(!compact&&small("close",pane.end()-27,y+27,"关闭",true,31).clicked) {
            if(auth&&!s.signedIn)emit("cancel-login");
            u.panel=Panel::None;
        }
        if(!compact)icon(Icon::Close,pane.end()-27,y+27,18,muted);
        if(style)appearance(pane);
        else if(compact){
            accountPortrait(x+39,y+36,22.f);
            label(x+73,y+30,s.user.empty()?"网易云音乐":s.user,ink,medium,w-88);
            label(x+73,y+49,"网易云音乐账号",muted,body,w-88);
            stroke(x+14,y+70,pane.end()-14,y+70,alpha(ink,.075f));
            auto item=[&](const char* id,float top,const char* text,Icon glyph,bool destructive=false){
                Box row{x+8,y+top,w-16,35.f};
                auto action=hit(id,row);
                const auto color=destructive&&action.over?mix(ink,IM_COL32(255,130,138,255),.78f):ink;
                if(action.hover>.01f)box(row,alpha(color,.072f*action.hover),8);
                icon(glyph,x+26,row.midY(),16,action.over?color:muted);
                label(x+44,row.midY(),text,color,body,w-62);
                return action.clicked;
            };
            if(item("account-liked",76,"我的喜欢",Icon::Heart)){u.go(Page::Liked);u.panel=Panel::None;}
            if(item("logout",113,"退出登录",Icon::ArrowRight,true)){emit("logout");u.panel=Panel::None;}
        } else if(auth){
            mid(cx,y+46,"登录网易云音乐",ink,title,w-80);
            mid(cx,y+82,"用网易云音乐 App 扫码并确认登录",muted,body,w-26);
            float a=std::clamp(h-216.f,82.f,209.f),qTop=y+106.f;
            const auto tex=texture(s.qr);
            if(tex){
                box({cx-a/2-9,qTop-9,a+18,a+18},white,13);
                d()->AddImage(tex,v(cx-a/2,qTop),v(cx+a/2,qTop+a));
            } else {
                box({cx-a/2,qTop,a,a},alpha(ink,.048f),15);
                if(!s.error.empty())icon(Icon::Refresh,cx,qTop+a/2,32,muted);
                else musicMark(cx,qTop+a/2,44,accent,true);
            }
            mid(cx,pane.bottom()-78,!s.error.empty()?s.error:s.status.empty()?"等待扫码":s.status,!s.error.empty()?accent:muted,body,w-21);
            if(cta("again",{cx-70,pane.bottom()-55,140,35},"刷新二维码",false))emit("login");
        } else {
            label(x+21,y+29,"播放队列",ink,medium);
            label(x+21+width("播放队列",medium)+11,y+29,std::to_string(s.queue.size()),muted);
            if(s.queue.size()>(current()?1u:0u)&&cta("clear",{pane.end()-137,y+12,86,31},"清空待播",false))
                emit("clear-queue");
            stroke(x+19,y+55,pane.end()-19,y+55,alpha(ink,.055f));
            if(s.queue.empty())mid(cx,cy+22,"还没有待播歌曲",muted);
            else{
                ImGui::SetCursorScreenPos(v(x+8,y+60));
                ImGui::BeginChild("queue-list",{(w-16)*scale,(h-70)*scale},0,smoothListFlags);
                smoothListScroll();
                rows(s.queue,"queue",x+9,(ImGui::GetCursorScreenPos().y-origin.y)/scale,w-43,true);
                glassScroll(pane.end()-20,y+66,pane.bottom()-17,h-70,u.appear);
                ImGui::EndChild();
            }
        }
        ImGui::End();
        queueGlass=paintingPopup=false;
    }
    ViewAction render() {
        if(!u.logged&&s.signedIn&&u.panel==Panel::Account)u.panel=Panel::None;
        u.logged=s.signedIn;
        if(u.lastTrack!=s.current.id) {
            u.lastTrack=s.current.id;u.manualUntil=0;u.lyricLine=-1;u.lyricPlate={};u.seekDrag=false;u.wavePhase=0.f;u.energy=0.f;u.recordAngle=0.f;
        }
        if(!current())u.player=false;
        if(!s.signedIn){
            u.purchaseTab=0;u.purchaseSlide=-1.f;
            if(u.page==Page::Purchases||u.page==Page::Radio||
               (u.page==Page::Playlist&&!discoveryDetail()&&(!catalogDetail()||u.detailBack==Page::Purchases)))u.go(Page::Home);
        }
        if(u.lastMaterial!=s.material){u.matPulse=u.lastMaterial<0?0.f:1.f;u.lastMaterial=s.material;}
        u.matPulse=approach(u.matPulse,0,8.f);
        u.enter=approach(u.enter,1,14.f);
        ImGui::SetNextWindowPos(origin); ImGui::SetNextWindowSize({W*scale,H*scale});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,{0,0});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize,0);
        ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize,0);
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,{0,0});
        ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize,7*scale);
        ImGui::PushStyleColor(ImGuiCol_ScrollbarBg,ImVec4(0,0,0,0));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab,alpha(muted,.26f));
        ImGui::PushFont(body);
        ImGui::Begin("##Music",nullptr,flags);
        lens({0,0,W,H},0);

        if(u.matPulse>.01f)shade({0,0,W,H},alpha(paint,u.matPulse*.13f),alpha(paint,0),0,true);
        const bool lock=u.panel!=Panel::None||u.songMenu.open||u.playlistMenu.open;
        if(lock)ImGui::BeginDisabled();
        if(!lock&&!ImGui::GetIO().WantTextInput&&!u.editing) {
            if(ImGui::IsKeyPressed(ImGuiKey_Space,false)&&current())emit("toggle");
            if(ImGui::IsKeyPressed(ImGuiKey_Escape,false)&&u.player){
                if(s.fullscreen)emit("player-exit-fullscreen");else u.player=false;
            }
        }
        advanceFlight();
        if(!s.backdropMode)playerContinuity(smooth(u.flight/.61f));
        if(u.flight>0.f)reactiveBackdrop(stageArt(),H,W<700.f);
        const int titleStart=d()->VtxBuffer.Size;
        titleSurface();
        fadeSince(titleStart,1.f-smooth(u.flight/.61f));
        const float libraryOpacity=1.f-smooth(u.flight/.49f);
        if(libraryOpacity>0) {
            const bool transitional=u.flight>0;
            if(transitional)ImGui::BeginDisabled();
            const int first=d()->VtxBuffer.Size;
            box({0,chromeHeight(),W,H-chromeHeight()},alpha(bg,fieldOpacity()));
            sidebar(libraryOpacity);toolbar();content(libraryOpacity);
            fadeSince(first,libraryOpacity);
            if(transitional)ImGui::EndDisabled();
        }
        if(u.flight>0) {
            u.editing=false;
            ImGui::PushID("expanded");
            const int first=d()->VtxBuffer.Size;
            player();
            fadeSince(first,smooth(u.flight/.61f));
            ImGui::PopID();
        }
        ImGui::SetCursorScreenPos(v(0,H-bar));
        ImGui::BeginChild("transport-layer",{W*scale,bar*scale},0,
            ImGuiWindowFlags_NoBackground|ImGuiWindowFlags_NoScrollbar|ImGuiWindowFlags_NoScrollWithMouse);
        transport();
        if(u.flight==0)sharedCover();
        ImGui::EndChild();
        if(u.flight>0)sharedCover();
        queueFlights();
        if(lock)ImGui::EndDisabled();
        ImGui::End();
        if(!s.error.empty()&&u.panel==Panel::None){
            const float w=std::min(W-35,width(s.error,body)+72);
            ImGui::SetNextWindowPos(v((W-w)/2,H-bar-56)); ImGui::SetNextWindowSize({w*scale,44*scale});
            ImGui::Begin("##Notice",nullptr,flags&~ImGuiWindowFlags_NoBringToFrontOnFocus);
            Box b{(W-w)/2,H-bar-56,w,44};
            box(b,ink,13); label(b.x+16,b.midY(),s.error,bg,body,w-58);
            if(small("dismiss",b.end()-22,b.midY(),"关闭",true,28).clicked)emit("clear-error");
            icon(Icon::Close,b.end()-22,b.midY(),17,bg);
            ImGui::End();
        }
        overlay();
        showSongMenu();
        showPlaylistMenu();
        playlistDialogOverlay();
        if(!s.libraryNotice.empty()&&u.playlistDialog==PlaylistDialog::None){
            const float w=std::min(W-36.f,width(s.libraryNotice,body)+38.f);
            Box b{(W-w)*.5f,H-bar-49.f,w,35.f};
            auto* fg=ImGui::GetForegroundDrawList();
            fg->AddRectFilled(at(b),to(b),alpha(surface,.95f),12.f*scale);
            auto p=v(b.midX(),b.midY());const float tw=width(s.libraryNotice,body)*scale;
            fg->PushClipRect(at(b),to(b),true);
            fg->AddText(body,body->FontSize,{p.x-tw*.5f,p.y-body->FontSize*.5f},ink,s.libraryNotice.c_str());
            fg->PopClipRect();
        }
        captions();
        if(u.comments&&!u.player&&out.type.empty()){
            u.comments=false;u.resetComments=true;emit("comments-close");
        }
        if(s.updatePlayerChrome)s.updatePlayerChrome(u.player||u.flight>0.f);
        if(s.playerVisible)s.playerVisible(u.player||u.flight>0.f);
        if(s.overlayActive)s.overlayActive(u.panel!=Panel::None||u.songMenu.open||u.playlistMenu.open||u.playlistDialog!=PlaylistDialog::None);
        if(s.blockCaptionDrag)s.blockCaptionDrag(u.panel!=Panel::None||u.songMenu.open||u.playlistMenu.open||u.playlistDialog!=PlaylistDialog::None);
        ImGui::PopFont();ImGui::PopStyleColor(2);ImGui::PopStyleVar(5);
        return out;
    }
};
} // namespace

ViewAction DrawView(const ViewState& state) {
    g_animating=false;
    static thread_local Local ui;
    if(ui.context!=ImGui::GetCurrentContext()) {
        ui=Local{};ui.context=ImGui::GetCurrentContext();
        if(state.preview=="liked"||state.preview=="liked-queue")ui.page=Page::Liked;
        if(state.preview=="local")ui.page=Page::Local;
        if(state.preview=="listen-stats")ui.page=Page::ListenStats;
        if(state.preview=="playlist")ui.page=Page::Playlist;
        if(state.preview=="settings"||state.preview=="settings-font"||state.preview=="settings-fonts"||
           state.preview=="settings-fonts-picker"||state.preview=="settings-cache"){
            ui.page=Page::Settings;
            ui.settingsTab=state.preview=="settings-cache"?2:state.preview=="settings"?0:1;
            ui.settingsFontPreview=state.preview=="settings-fonts-picker";
        }
        if(state.preview=="discovery"||state.preview=="curated"){
            ui.page=Page::Discover;ui.curated=state.preview=="curated";
        }
        if(state.preview=="search"||state.preview=="search-artists"||state.preview=="search-albums"||
           state.preview=="album-detail"||state.preview=="artist-detail"){
            ui.page=state.preview=="album-detail"||state.preview=="artist-detail"?Page::Playlist:Page::Results;
            ui.searchTab=state.preview=="search"?0:state.preview=="search-artists"||state.preview=="artist-detail"?1:2;
            ui.submitted="海边";ui.query=ui.submitted;
        }
        if(state.preview=="artist-albums"){
            ui.page=Page::Playlist;ui.searchTab=1;ui.artistTab=1;
            ui.submitted="海边";ui.query=ui.submitted;
        }
        if(state.preview=="purchased"||state.preview=="purchased-albums"){
            ui.page=Page::Purchases;ui.purchaseTab=state.preview=="purchased-albums"?1:0;
        }
        if(state.preview=="personal-fm")ui.page=Page::Radio;
        if(state.preview=="search-failed"){ui.page=Page::Results;ui.submitted="本地搜索样本";ui.query=ui.submitted;}
        if(state.preview=="search-expanded"){ui.searchOpen=true;ui.searchSpread=1.f;ui.searchFocus=true;}
        if(state.preview=="player")ui.player=true;
        if(state.preview=="comments"){ui.player=true;ui.comments=true;}
        if(state.preview=="player-opening"){ui.player=true;ui.flight=0;}
        if(state.preview=="player-closing"){ui.player=false;ui.flight=1;}
        if(state.preview=="queue"||state.preview=="liked-queue")ui.open(Panel::Queue);
        if(state.preview=="current-menu"&&!state.current.id.empty())
            ui.songMenu={true,ImGui::GetFrameCount(),state.queueIndex,0.f,0.f,"current",state.current.id};
        if(state.preview=="song-menu"&&!state.recommendations.empty())
            ui.songMenu={true,ImGui::GetFrameCount(),0,300.f,404.f,"recommendations",state.recommendations.front().id};
        if(state.preview=="playlist-menu"&&!state.ownPlaylists.empty())
            ui.playlistMenu={true,ImGui::GetFrameCount(),true,110.f,410.f,state.ownPlaylists.front().id,state.ownPlaylists.front().title};
        if(state.preview=="login"||state.preview=="account"||state.preview=="account-fallback")ui.open(Panel::Account);
        if(state.preview=="appearance"||state.preview=="colors"||state.preview=="wallpaper"){
            ui.open(Panel::Appearance);
            ui.appearanceTab=state.preview=="wallpaper"?2:state.preview=="colors"?1:0;
        }
        ui.appear=1;ui.logged=state.signedIn;
    }
    auto action=Frame(state,ui).render();
    // Playing audio drives progress, wave/disc/backdrop/lyric animation; keep the host rendering
    // while it is playing or buffering, and while a verse transition/pulse is still active.
    if(state.playing||state.buffering||state.busy||ui.verseStarted>0.&&ImGui::GetTime()-ui.verseStarted<.30)g_animating=true;
    return action;
}
bool ViewAnimating(){ return g_animating; }
} // namespace music

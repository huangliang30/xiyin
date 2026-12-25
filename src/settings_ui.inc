    C settingsPopupInk() const { return s.dark?rgb(0xf4f1fa):rgb(0x161623); }
    C settingsPopupMuted() const { return s.dark?rgb(0xbdb7ca):rgb(0x5a5365); }

    bool settingsTrigger(const char* id,Box b,std::string_view caption,bool opened) {
        const auto h=hit(id,b);
        if(visibleInClip(b,0.f)){
            const float radius=10.f;
            shade(b,alpha(mix(surface,ink,.06f),.66f),alpha(surface,.46f),radius);
            edge(b,alpha(opened?accent:ink,opened?.53f:.15f),radius,.8f);
            if(h.hover>0)box(b,alpha(ink,h.hover*.059f),radius);
            label(b.x+12,b.midY(),caption,ink,body,b.w-44,0,false);
            icon(Icon::ChevronDown,b.end()-15,b.midY(),14,opened?accent:muted);
        }
        return h.clicked;
    }

    struct SettingsPopup {
        Box pane{};
        bool oldPaint=false,oldQueue=false,open=false;
    };

    SettingsPopup startSettingsPopup(const char* n,Box field,float wantedW,float wantedH,bool manualKeys=false) {
        const float w=std::min(wantedW,std::max(80.f,W-16.f));
        const float h=std::min(wantedH,std::max(80.f,H-bar-22.f));
        const float x=std::clamp(field.end()-w,8.f,std::max(8.f,W-w-8.f));
        const float ceiling=H-bar-9.f;
        const float anchor=field.bottom()+7.f;
        const float y=anchor+h<=ceiling?anchor:std::clamp(field.y-h-7.f,7.f,std::max(7.f,ceiling-h));
        SettingsPopup p{{x,y,w,h},paintingPopup,queueGlass,false};
        ImGui::SetNextWindowPos(at(p.pane),ImGuiCond_Always);
        ImGui::SetNextWindowSize({w*scale,h*scale},ImGuiCond_Always);
        ImGui::PushStyleColor(ImGuiCol_PopupBg,ImVec4(0,0,0,0));
        ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize,0);
        ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding,14*scale);
        const auto flags=ImGuiWindowFlags_NoBackground|ImGuiWindowFlags_NoScrollbar|ImGuiWindowFlags_NoScrollWithMouse|(manualKeys?ImGuiWindowFlags_NoNavInputs:0);
        p.open=ImGui::BeginPopup(n,flags);
        ImGui::PopStyleVar(2); ImGui::PopStyleColor();
        if(p.open){
            paintingPopup=true;
            queueSurface(p.pane,14.f);
            // Queue glass plus a measured, neutral readability veil only here:
            // compact popup labels should stay legible over a bright album.
            const auto color=s.dark?rgb(0x17131f):rgb(0xf9f8fc);
            shade(p.pane,alpha(color,s.dark?.65f:.67f),alpha(color,s.dark?.72f:.71f),14.f);
            edge(p.pane,alpha(settingsPopupInk(),.13f),14.f,.85f);
        }
        return p;
    }

    void endSettingsPopup(SettingsPopup p) {
        if(!p.open)return;
        ImGui::EndPopup();
        queueGlass=p.oldQueue;paintingPopup=p.oldPaint;
    }

    bool settingsPopupItem(const char* id,Box b,std::string_view caption,bool chosen,bool focused=false,bool useNativeNav=true) {
        ImGui::SetCursorScreenPos(at(b));
        const bool clicked=ImGui::InvisibleButton(id,{b.w*scale,b.h*scale},useNativeNav?ImGuiButtonFlags_EnableNav:ImGuiButtonFlags_None);
        const bool over=ImGui::IsItemHovered(),nav=ImGui::IsItemFocused()&&ImGui::GetIO().NavVisible;
        const float radius=8.f;
        if(chosen||focused||over||nav){
            const auto fill=chosen?mix(settingsPopupInk(),paint,.65f):settingsPopupInk();
            box({b.x,b.y+1.f,b.w,b.h-2.f},alpha(fill,chosen?.19f:over?.13f:.085f),radius);
            if(focused||nav)edge({b.x+.5f,b.y+1.5f,b.w-1.f,b.h-3.f},alpha(settingsPopupInk(),.29f),radius,.85f);
        }
        if(over)ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        label(b.x+10.f,b.midY(),caption,settingsPopupInk(),body,b.w-39.f,0,false);
        if(chosen)icon(Icon::Check,b.end()-15.f,b.midY(),15.f,settingsPopupInk());
        return clicked;
    }

    static std::string fontSearchKey(std::string_view text) {
        std::string key;key.reserve(text.size());
        for(unsigned char c:text){
            if(c==' '||c=='\t'||c=='-'||c=='_'||c=='.')continue;
            key.push_back(char(c>='A'&&c<='Z'?c+('a'-'A'):c));
        }
        return key;
    }
    static bool fontMatch(const SystemFontFamily& family,std::string_view needle) {
        if(needle.empty())return true;
        auto contains=[&](std::string_view s){return fontSearchKey(s).find(needle)!=std::string::npos;};
        if(contains(family.name)||contains(family.english)||contains(family.id))return true;
        for(const auto& alias:family.aliases)if(contains(alias))return true;
        return false;
    }

    void settingsFontPicker(const char* action,Box b,const std::string& selected,bool lyric) {
        const auto current=std::find_if(s.systemFonts.begin(),s.systemFonts.end(),[&](const auto& f){
            return f.id==selected;
        });
        const std::string_view fallback=selected.empty()?std::string_view("应用默认"):std::string_view(selected);
        const std::string_view caption=current!=s.systemFonts.end()?std::string_view(current->name):fallback;
        ImGui::PushID(action);
        bool open=ImGui::IsPopupOpen("##fonts");
        if(settingsTrigger("settings-font-pick",b,caption,open)||(!lyric&&u.settingsFontPreview)){
            u.settingsFontPreview=false;u.settingsFontFocus=true;u.settingsFontRow=-1;
            u.settingsFontFilter[0]='\0';
            ImGui::OpenPopup("##fonts");
            if(s.systemFonts.empty()&&!s.fontsLoading)emit("fonts-open");
        }
        const auto p=startSettingsPopup("##fonts",b,std::max(315.f,b.w),390.f,true);
        if(p.open){
            const Box search{p.pane.x+9.f,p.pane.y+9.f,p.pane.w-18.f,37.f};
            shade(search,alpha(settingsPopupInk(),.105f),alpha(settingsPopupInk(),.055f),10.f);
            // Quiet focus: the cursor and a single hairline, not a neon ring.
            edge(search,alpha(settingsPopupInk(),.18f),10.f,.8f);
            d()->AddCircle(v(search.x+14.f,search.midY()-1.f),4.6f*scale,settingsPopupMuted(),20,1.3f*scale);
            stroke(search.x+17.f,search.midY()+2.f,search.x+21.f,search.midY()+6.f,settingsPopupMuted(),1.3f);
            ImGui::SetCursorScreenPos(v(search.x+25.f,search.y));
            ImGui::SetNextItemWidth((search.w-29.f)*scale);
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,{2.f*scale,std::max(0.f,(search.h*scale-body->FontSize)*.5f)});
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize,0.f);
            ImGui::PushStyleColor(ImGuiCol_FrameBg,ImVec4(0,0,0,0));
            ImGui::PushStyleColor(ImGuiCol_Text,settingsPopupInk());
            ImGui::PushStyleColor(ImGuiCol_TextDisabled,settingsPopupMuted());
            ImGui::PushStyleColor(ImGuiCol_TextSelectedBg,alpha(paint,.27f));
            if(u.settingsFontFocus){ImGui::SetKeyboardFocusHere();u.settingsFontFocus=false;}
            const bool enter=ImGui::InputTextWithHint("##font-filter","按字体名搜索",u.settingsFontFilter.data(),u.settingsFontFilter.size(),
                ImGuiInputTextFlags_EnterReturnsTrue);
            const bool edited=ImGui::IsItemEdited();
            const auto fieldId=ImGui::GetItemID();
            if(ImGui::IsItemActive()){
                ImGui::SetKeyOwner(ImGuiKey_UpArrow,fieldId);
                ImGui::SetKeyOwner(ImGuiKey_DownArrow,fieldId);
            }
            ImGui::PopStyleColor(4); ImGui::PopStyleVar(2);
            const auto hash=fontSearchKey(u.settingsFontFilter.data());
            auto& matches=u.settingsFontMatches;
            // Rebuild the index only for changed searches or a refreshed font catalogue.
            if(hash!=u.settingsFontKey||s.systemFonts.data()!=u.settingsFontCatalog||
               s.systemFonts.size()!=u.settingsFontCount){
                u.settingsFontKey=hash;u.settingsFontCatalog=s.systemFonts.data();u.settingsFontCount=s.systemFonts.size();
                matches.clear();
                if(hash.empty()||fontSearchKey("应用默认").find(hash)!=std::string::npos)matches.push_back(-1);
                for(size_t i=0;i<s.systemFonts.size();++i)if(fontMatch(s.systemFonts[i],hash))matches.push_back(int(i));
            }
            const int count=int(matches.size());
            const bool jump=u.settingsFontRow<0||edited;
            if(jump){
                u.settingsFontRow=0;
                if(!edited && hash.empty()&&!selected.empty()&&current!=s.systemFonts.end()){
                    const auto pos=std::find(matches.begin(),matches.end(),int(current-s.systemFonts.begin()));
                    if(pos!=matches.end())u.settingsFontRow=int(pos-matches.begin());
                }
            }
            const int delta=(ImGui::IsKeyPressed(ImGuiKey_DownArrow,ImGuiInputFlags_Repeat,fieldId)?1:0)-
                            (ImGui::IsKeyPressed(ImGuiKey_UpArrow,ImGuiInputFlags_Repeat,fieldId)?1:0);
            u.settingsFontRow=std::clamp(u.settingsFontRow+delta,0,std::max(0,count-1));
            int picked=-2;
            if(enter && count)picked=matches[size_t(u.settingsFontRow)];
            if(ImGui::IsKeyPressed(ImGuiKey_Escape,false))ImGui::CloseCurrentPopup();
            const float listH=std::max(1.f,p.pane.bottom()-search.bottom()-14.f);
            ImGui::SetCursorScreenPos(v(p.pane.x+8.f,search.bottom()+6.f));
            ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab,alpha(settingsPopupInk(),.31f));
            ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered,alpha(settingsPopupInk(),.46f));
            ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive,alpha(settingsPopupInk(),.57f));
            if(ImGui::BeginChild("##matches",{(p.pane.w-16.f)*scale,listH*scale},ImGuiChildFlags_None,ImGuiWindowFlags_NoBackground|ImGuiWindowFlags_NoNavInputs|ImGuiWindowFlags_NoNavFocus)){
                constexpr float row=32.f;
                if((jump||delta)&&count){
                    const float scroll=ImGui::GetScrollY()/scale;
                    const float line=float(u.settingsFontRow)*row;
                    if(line<scroll||jump)ImGui::SetScrollY(std::max(0.f,line-row)*scale);
                    else if(line+row>scroll+listH)ImGui::SetScrollY((line+row-listH)*scale);
                }
                if(s.fontsLoading&&count<=1)mid(p.pane.midX(),search.bottom()+58.f,"正在读取已安装的字体",settingsPopupMuted(),body,p.pane.w-24.f);
                if(!count&&!s.fontsLoading)mid(p.pane.midX(),search.bottom()+32.f,"没找到匹配的字体",settingsPopupMuted(),body,p.pane.w-24.f);
                else {
                    ImGuiListClipper clip;clip.Begin(count,row*scale);
                    while(clip.Step())for(int i=clip.DisplayStart;i<clip.DisplayEnd;++i){
                        const int at=matches[size_t(i)];
                        const float y=(ImGui::GetCursorScreenPos().y-origin.y)/scale;
                        const bool autos=at<0;
                        const auto name=autos?std::string_view("应用默认"):std::string_view(s.systemFonts[size_t(at)].name);
                        const bool chosen=autos?selected.empty():s.systemFonts[size_t(at)].id==selected;
                        const float rowWidth=std::max(40.f,ImGui::GetContentRegionAvail().x/scale-2.f);
                        ImGui::PushID(at);
                        if(settingsPopupItem("##font",{p.pane.x+8.f,y,rowWidth,row},name,chosen,i==u.settingsFontRow,false))
                            picked=at;
                        ImGui::PopID();
                    }
                }
            }
            ImGui::EndChild(); ImGui::PopStyleColor(3);
            if(picked!=-2){
                emit(action,picked<0?std::string{}:s.systemFonts[size_t(picked)].id);
                ImGui::CloseCurrentPopup();
            }
        }
        endSettingsPopup(p);
        ImGui::PopID();
    }

    void settingsPercentSlider(const char* action,Box b,int value,int minValue,int maxValue) {
        ImGui::PushID(action);
        ImGui::SetCursorScreenPos(at(b));ImGui::SetNextItemWidth(b.w*scale);
        int percent=std::clamp(value,minValue,maxValue);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,{0,7.f*scale});
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding,8.f*scale);
        ImGui::PushStyleVar(ImGuiStyleVar_GrabRounding,12.f*scale);
        ImGui::PushStyleVar(ImGuiStyleVar_GrabMinSize,12.f*scale);
        ImGui::PushStyleColor(ImGuiCol_FrameBg,ImVec4(0,0,0,0));
        ImGui::PushStyleColor(ImGuiCol_FrameBgHovered,ImVec4(0,0,0,0));
        ImGui::PushStyleColor(ImGuiCol_FrameBgActive,ImVec4(0,0,0,0));
        ImGui::PushStyleColor(ImGuiCol_SliderGrab,ImVec4(0,0,0,0));
        ImGui::PushStyleColor(ImGuiCol_SliderGrabActive,ImVec4(0,0,0,0));
        ImGui::PushStyleColor(ImGuiCol_Text,ImVec4(0,0,0,0));
        const bool changed=ImGui::SliderInt("##font-percent",&percent,minValue,maxValue,"%d%%",ImGuiSliderFlags_NoInput);
        const bool finished=ImGui::IsItemDeactivatedAfterEdit();
        const bool active=ImGui::IsItemActive(),hovered=ImGui::IsItemHovered();
        const float trackY=((ImGui::GetItemRectMin().y+ImGui::GetItemRectMax().y)*.5f-origin.y)/scale;
        ImGui::PopStyleColor(6); ImGui::PopStyleVar(4);
        const float t=float(percent-minValue)/float(maxValue-minValue);
        const float x1=b.x+8.f,x2=b.end()-8.f,thumb=x1+(x2-x1)*t;
        box({x1,trackY-2.f,x2-x1,4.f},alpha(ink,.19f),2.f);
        if(thumb-x1>.5f)box({x1,trackY-2.f,thumb-x1,4.f},alpha(accent,.76f),2.f);
        disc(thumb,trackY,active?7.f:6.f,alpha(accent,hovered||active?.92f:.74f));
        d()->AddCircle(v(thumb,trackY),6.f*scale,alpha(ink,.22f),24,.9f*scale);
        label(b.end()+7.f,trackY,std::to_string(percent)+"%",ink,medium,50.f,0,false);
        if(changed||finished)emit(action,{},finished?1:0,percent);
        ImGui::PopID();
    }
    void settingsPage(float left,float top,float available) {
        const float w=std::min(available,710.f), x=left+std::max(0.f,(available-w)*.5f);
        float y=top+6.f;
        label(x,y+20,"设置",ink,title,w);
        label(x,y+50,"播放、歌词和本机存储",muted,body,w);
        y+=70.f;
        static constexpr const char* tabs[]{"播放","字体与歌词","封面缓存"};
        const float tabsW=std::min(385.f,w);
        box({x,y,tabsW,38},alpha(surface,.48f),12);
        for(int i=0;i<3;++i){
            const Box b{x+i*tabsW/3.f+3,y+3,tabsW/3.f-6,32};
            ImGui::PushID(i);
            auto h=hit("setting-category",b);
            if(u.settingsTab==i||h.over)box(b,alpha(u.settingsTab==i?accent:ink,u.settingsTab==i?.18f:.08f),9);
            mid(b.midX(),b.midY(),tabs[i],u.settingsTab==i?ink:muted,body,b.w-10);
            if(h.clicked){u.settingsTab=i;u.askCacheClear=false;if(i==2)emit("settings-open");else if(i==1)emit("fonts-open");}
            ImGui::PopID();
        }
        y+=60.f;
        auto group=[&](const char* text,Icon glyph) {
            icon(glyph,x+11,y+9,18,accent);
            label(x+28,y+9,text,ink,medium,w-28);
            y+=30.f;
        };
        auto row=[&](const char* name,const char* note) {
            box({x,y,w,58},alpha(surface,.47f),11);
            label(x+14,y+18,name,ink,body,w*.51f);
            label(x+14,y+39,note,muted,body,w*.56f);
        };
        auto option=[&](const char* action,const char* name,const char* note,const char* const* choices,int count,int value) {
            row(name,note);
            const float cw=std::min(174.f,w*.38f);
            const Box b{x+w-14-cw,y+13,cw,32};
            ImGui::PushID(action);
            const bool open=ImGui::IsPopupOpen("##settings-choices");
            if(settingsTrigger("setting-choice",b,choices[std::clamp(value,0,count-1)],open))
                ImGui::OpenPopup("##settings-choices");
            const auto menu=startSettingsPopup("##settings-choices",b,std::max(174.f,cw),16.f+count*34.f);
            if(menu.open){
                for(int i=0;i<count;++i){
                    const Box item{menu.pane.x+7.f,menu.pane.y+8.f+i*34.f,menu.pane.w-14.f,34.f};
                    ImGui::PushID(i);
                    if(settingsPopupItem("##choice",item,choices[i],i==value)){
                        emit(action,{},i);ImGui::CloseCurrentPopup();
                    }
                    if(i==value)ImGui::SetItemDefaultFocus();
                    ImGui::PopID();
                }
            }
            endSettingsPopup(menu);
            ImGui::PopID();
            y+=62;
        };
        auto toggle=[&](const char* id,const char* name,const char* note,bool enabled){
            row(name,note);
            const Box b{x+w-64,y+16,48,26};
            const auto h=hit(id,b,enabled?"关闭":"开启");
            box(b,enabled?alpha(accent,.55f):alpha(ink,h.over?.21f:.13f),13);
            disc(b.x+(enabled?34.f:14.f),b.midY(),9.f,ink);
            if(h.clicked)emit(id);
            y+=62;
        };
        static constexpr const char* quality[]{"标准 128 kbps","高品质 320 kbps","无损 FLAC","Hi-Res"};
        static constexpr const char* balance[]{"关闭","安静","标准","高音量"};

        static constexpr const char* cache[]{"关闭","64 MiB","128 MiB","256 MiB","512 MiB"};
        if(u.settingsTab==0){
        group("播放",Icon::Playback);
        std::string qualityTip="下首生效；无权限时自动降档";
        if(!s.actualQuality.empty()){
            static constexpr const char* keys[]{"standard","exhigh","lossless","hires"};
            for(int i=0;i<4;++i)if(s.actualQuality==keys[i])qualityTip=std::string("当前播放：")+quality[i]+" · 下首生效";
        }
        option("settings-quality","优先音质",qualityTip.c_str(),quality,4,s.musicQuality);
        option("settings-balance","音量平衡","按歌曲响度调整；没有响度数据时不处理",balance,4,s.volumeBalance);
        toggle("settings-fade","播放淡入淡出","播放、暂停和退出时平滑过渡",s.playbackFade);
        toggle("settings-wave","进度条波浪","关闭后显示直线进度",s.waveProgress);
        static constexpr const char* backdrops[]{"关闭","原版波纹","梦幻玻璃","流光极光"};
        option("settings-backdrop","播放页背景","仅在展开的播放页显示",backdrops,4,s.backdropMode);
        toggle("settings-close-to-tray","关闭时收到系统托盘","音乐继续播放；右键托盘图标可退出",s.closeToTray);
        toggle("settings-system-media","系统媒体控制","在 Windows 媒体面板、锁屏和键盘媒体键中控制播放",s.systemMediaControl);
        if(current()){
            if(cta("preview-backdrop",{x+w-133.f,y+3.f,119.f,32.f},"到播放页预览",false))u.player=true;
            y+=40.f;
        }
        group("全屏沉浸模式",Icon::Playback);
        toggle("settings-fullscreen-autohide","全屏自动隐藏","全屏播放时，鼠标静止后自动隐藏鼠标和控制栏",s.fullscreenAutoHide);
        static constexpr const char* fsIdle[]{"1 秒","2 秒","3 秒","5 秒","8 秒","10 秒"};
        option("settings-fullscreen-idle","鼠标闲置时间","达到该时间后开始隐藏",fsIdle,6,s.fullscreenIdleIndex);
        static constexpr const char* fsScope[]{"仅隐藏鼠标指针","仅隐藏播放控制栏","鼠标指针 + 播放控制栏"};
        option("settings-fullscreen-scope","隐藏范围","选择鼠标指针、控制栏或两者",fsScope,3,s.fullscreenHideScope);
        static constexpr const char* fsAnimation[]{"平滑淡出","立即隐藏"};
        option("settings-fullscreen-animation","隐藏动画","选择平滑淡出或立即隐藏",fsAnimation,2,s.fullscreenHideAnimation);
        static constexpr const char* listenChannels[]{"scrobble_v1（桌面）","WebLog（网页）"};
        option("settings-listen-channel","听歌同步通道","选择上传网易云听歌记录的通道",listenChannels,2,s.listenChannel);
        }else if(u.settingsTab==1){
        group("字体与歌词",Icon::Typography);
        const auto fontRow=[&](const char* action,const char* name,const char* note,const std::string& family,bool lyric){
            row(name,note);
            const float cw=std::min(252.f,w*.41f);
            settingsFontPicker(action,{x+w-14.f-cw,y+13.f,cw,32.f},family,lyric);
            y+=62.f;
        };
        const auto sizeRow=[&](const char* action,const char* name,const char* note,int value,int lo,int hi){
            row(name,note);
            const float cw=std::min(215.f,w*.31f);
            settingsPercentSlider(action,{x+w-63.f-cw,y+13.f,cw,32.f},value,lo,hi);
            y+=62.f;
        };
        fontRow("interface-font","界面字体","搜索已安装字体，应用到界面和列表",s.interfaceFontFamily,false);
        sizeRow("interface-font-percent","界面字号","放大或缩小界面文字",s.interfaceFontPercent,80,130);
        fontRow("lyric-font","歌词字体","应用到播放页与桌面歌词",s.lyricFontFamily,true);
        sizeRow("lyric-font-percent","歌词字号","当前句和上下句一起调整",s.lyricFontPercent,75,175);
        toggle("settings-interlude","间奏显示热评","仅在长间奏显示，歌词回来时自动收起",s.interludeComments);
        toggle("desktop-lyrics","桌面歌词","全屏时自动隐藏",s.desktopLyrics);
        }else{
        group("封面缓存",Icon::Image);
        std::string storage="缓存用于封面与头像，不保存歌曲";
        if(s.cacheBusy)storage="正在读取或整理缓存";
        else if(s.cacheAvailable)storage=std::to_string((s.cacheBytes+524288)/1048576)+" MiB · "+std::to_string(s.cacheEntries)+" 张图片";
        option("settings-cache","磁盘缓存上限",storage.c_str(),cache,5,s.cacheLimit);
        row("清除图片缓存",s.cacheNotice.empty()?"不会退出账号或清空歌单":s.cacheNotice.c_str());
        if(cta("cache-clear",{x+w-116,y+13,101,32},u.askCacheClear?"确认清除":"清除缓存",false)&&!s.cacheBusy) {
            if(u.askCacheClear){emit("settings-cache-clear");u.askCacheClear=false;}
            else u.askCacheClear=true;
        }
        if(u.askCacheClear&&ImGui::IsKeyPressed(ImGuiKey_Escape,false))u.askCacheClear=false;
        y+=62;
        row("缓存目录",s.cacheFolder.empty()?"本机应用数据目录":s.cacheFolder.c_str());
        if(cta("cache-folder",{x+w-116,y+13,101,32},"选择位置",false)&&!s.cacheBusy)emit("settings-cache-folder");
        y+=62;
        row("切换位置不会迁移旧图片","缓存只清理当前目录内的封面");
        if(!s.cacheFolder.empty()&&cta("cache-folder-reset",{x+w-116,y+13,101,32},"恢复默认",false)&&!s.cacheBusy)
            emit("settings-cache-default");
        y+=62;
        }
        y+=25;
        ImGui::SetCursorScreenPos(v(x,y));
        ImGui::Dummy({1,1});
    }

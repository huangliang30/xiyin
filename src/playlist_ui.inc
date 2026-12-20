    // Included inside Frame. Dialog state keeps stable IDs, never live pointers.
    void openPlaylistDialog(PlaylistDialog op,std::string target={},std::string titleText={},
                            std::string track={},std::string source={},int row=-1) {
        if(!s.signedIn){account();return;}
        u.songMenu.open=false;
        u.playlistMenu.open=false;
        u.panel=Panel::None;
        u.playlistDialog=op;
        u.playlistFocus=true;
        u.playlistTarget=std::move(target);u.playlistMid=std::move(track);
        u.playlistTitle=std::move(titleText);u.playlistSource=std::move(source);u.playlistRow=row;
        std::fill(std::begin(u.playlistName),std::end(u.playlistName),'\0');
        if(op==PlaylistDialog::Rename){
            const size_t limit=sizeof(u.playlistName)-1;
            size_t count=std::min(limit,u.playlistTitle.size());
            // Stop before a partially copied UTF-8 code point.
            if(count<u.playlistTitle.size())
                while(count && (static_cast<unsigned char>(u.playlistTitle[count])&0xc0)==0x80)--count;
            std::copy_n(u.playlistTitle.data(),count,u.playlistName);
        }
    }
    void playlistDialogOverlay() {
        const auto op=u.playlistDialog;
        if(op==PlaylistDialog::None)return;
        const auto close=[&]{u.playlistDialog=PlaylistDialog::None;u.playlistFocus=false;};
        if(!s.signedIn){close();return;}
        if(ImGui::IsKeyPressed(ImGuiKey_Escape,false)){close();return;}
        const bool first=u.playlistFocus;
        const bool naming=op==PlaylistDialog::Create||op==PlaylistDialog::Rename;
        const bool adding=op==PlaylistDialog::AddTrack;
        const bool destructive=!adding&&!naming;
        const auto has=[&](const std::vector<ViewPlaylist>& lists){
            return std::any_of(lists.begin(),lists.end(),[&](const auto& p){return !p.id.empty()&&p.id==u.playlistTarget;});
        };
        const bool targetValid=op==PlaylistDialog::Create||adding||
            (op==PlaylistDialog::Unfavorite?has(s.savedPlaylists):has(s.ownPlaylists));
        const bool sameSelected=op!=PlaylistDialog::RemoveTrack||
            (s.selectedPlaylist.id==u.playlistTarget&&
             std::any_of(s.playlistTracks.begin(),s.playlistTracks.end(),
                         [&](const ViewTrack& t){return !t.id.empty()&&t.id==u.playlistMid;}));
        const float w=std::min(W-24.f,398.f);
        const float want=adding?145.f+std::clamp(float(s.ownPlaylists.size())*44.f,72.f,245.f):174.f;
        const float h=std::min(H-chromeHeight()-20.f,want);
        if(w<180.f||h<146.f){close();return;}
        const Box pane{(W-w)*.5f,(H+chromeHeight()-h)*.5f,w,h};
        ImGui::SetNextWindowPos(origin);
        ImGui::SetNextWindowSize({W*scale,H*scale});
        if(first)ImGui::SetNextWindowFocus();
        ImGui::Begin("##PlaylistOrganizer",nullptr,flags&~ImGuiWindowFlags_NoBringToFrontOnFocus);
        paintingPopup=true;
        u.playlistFocus=false;
        box({0,0,W,H},alpha(black,.38f));
        shadow(pane,19,.22f);
        const auto panel=alpha(surface,.98f);
        if(s.material==0)
            caesarui::GlassSurface(d(),at(pane),to(pane),19*scale,panel,alpha(ink,.14f),0,0,.32f);
        else {box(pane,panel,19);edge(pane,alpha(ink,.14f),19);}

        const char* titleText=op==PlaylistDialog::Create?"新建歌单":
                              op==PlaylistDialog::Rename?"重命名歌单":
                              op==PlaylistDialog::Delete?"删除歌单？":
                              op==PlaylistDialog::AddTrack?"添加到歌单":
                              op==PlaylistDialog::RemoveTrack?"从歌单移除歌曲？":"取消收藏歌单？";
        label(pane.x+20,pane.y+29,titleText,ink,medium,pane.w-57);
        if(small("playlist-close",pane.end()-26,pane.y+28,"关闭",!first,30).clicked)close();
        icon(Icon::Close,pane.end()-26,pane.y+28,16,muted);
        const float footY=pane.bottom()-48.f;
        const Box confirm{pane.end()-108,footY,89,33};
        const Box cancel{(adding?pane.end()-108:pane.end()-203),footY,86,33};
        if(cta("playlist-cancel",cancel,adding?"完成":"取消",false)&&!first)close();
        if(naming) {
            const Box input{pane.x+20,pane.y+57,pane.w-40,39};
            box(input,alpha(ink,.052f),11);edge(input,alpha(ink,.13f),11);
            ImGui::SetCursorScreenPos(at(input));
            ImGui::SetNextItemWidth(input.w*scale);
            if(first)ImGui::SetKeyboardFocusHere();
            ImGui::PushStyleColor(ImGuiCol_Text,ImGui::ColorConvertU32ToFloat4(ink));
            ImGui::PushStyleColor(ImGuiCol_TextDisabled,ImGui::ColorConvertU32ToFloat4(muted));
            ImGui::PushStyleColor(ImGuiCol_FrameBg,ImVec4(0,0,0,0));
            const auto inputFlags=ImGuiInputTextFlags_AutoSelectAll|ImGuiInputTextFlags_EnterReturnsTrue;
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,{11.f*scale,std::max(3.f,(input.h*scale-ImGui::GetFontSize())*.5f)});
            const bool enter=ImGui::InputTextWithHint("##playlist-name","输入歌单名称",
                                                      u.playlistName,sizeof(u.playlistName),inputFlags);
            ImGui::PopStyleVar();ImGui::PopStyleColor(3);
            const std::string_view name(u.playlistName);
            const size_t left=name.find_first_not_of(" \t\r\n"),right=name.find_last_not_of(" \t\r\n");
            const bool enabled=left!=std::string_view::npos&&targetValid;
            if(!enabled)ImGui::BeginDisabled();
            const bool submit=cta("playlist-confirm",confirm,op==PlaylistDialog::Create?"创建":"保存",true);
            if(!enabled)ImGui::EndDisabled();
            if(enabled&&!first&&u.playlistDialog==op&&(enter||submit)) {
                emit(op==PlaylistDialog::Create?"playlist-create":"playlist-rename",
                     std::string(name.substr(left,right-left+1)));
                out.target=u.playlistTarget;close();
            }
        }else if(adding){
            label(pane.x+20,pane.y+56,u.playlistTitle,muted,body,pane.w-40);
            const float listY=pane.y+74,listH=footY-listY-10;
            if(s.ownPlaylists.empty()||listH<25.f){
                const char* info=s.ownPlaylistsState==LoadState::Loading?"正在加载歌单…":
                                 s.ownPlaylistsState==LoadState::Failed?"歌单没加载成功，请重试。":
                                 "还没有自建歌单，可以先新建一个。";
                label(pane.x+20,listY+15,info,muted,body,pane.w-40);
                if(s.ownPlaylistsState==LoadState::Failed&&
                   cta("playlist-add-refresh",{pane.x+20,footY,86,33},"重试",false)&&!first)
                    emit("playlists-refresh");
                if(s.ownPlaylistsState!=LoadState::Loading&&s.ownPlaylistsState!=LoadState::Failed&&
                   s.ownPlaylists.empty()&&cta("playlist-add-create",{pane.x+20,footY,94,33},"新建歌单",true)&&!first)
                    openPlaylistDialog(PlaylistDialog::Create);
            }else{
                const Box bodyBox{pane.x+14,listY,pane.w-28,listH};
                ImGui::SetCursorScreenPos(at(bodyBox));
                ImGui::BeginChild("##PlaylistChoices",{bodyBox.w*scale,bodyBox.h*scale},0,ImGuiWindowFlags_NoBackground);
                const float scroll=ImGui::GetScrollY()/scale;
                const float rowW=bodyBox.w-(ImGui::GetScrollMaxY()>1.f?10.f:2.f);
                const int count=int(s.ownPlaylists.size()),start=std::clamp(int(scroll/44),0,count);
                const int end=std::min(count,int((scroll+listH)/44)+2);
                for(int i=start;i<end;++i){
                    const auto& p=s.ownPlaylists[i];
                    const Box row{bodyBox.x,bodyBox.y+44.f*i-scroll,rowW,40};
                    ImGui::PushID(p.id.c_str());
                    const bool isSelectedPlaylist=u.playlistSource=="playlist"&&p.id==s.selectedPlaylist.id;
                    const auto item=hit("playlist-target",row,isSelectedPlaylist?"歌曲已在这个歌单里":nullptr,
                                        !first&&!u.playlistMid.empty()&&!p.id.empty()&&!isSelectedPlaylist);
                    if(item.hover>0.f)box(row,alpha(paint,.13f*item.hover),8);
                    playlistPicture(p,{row.x+8,row.y+5,30,30});
                    label(row.x+47,row.midY(),p.title,isSelectedPlaylist?muted:ink,body,row.w-82);
                    icon(Icon::Plus,row.end()-14,row.midY(),15,muted);
                    ImGui::PopID();
                    if(item.clicked&&u.playlistDialog==op){
                        emit("playlist-add-track",u.playlistSource,u.playlistRow);
                        out.target=p.id;out.track=u.playlistMid;close();
                    }
                }
                ImGui::SetCursorPosY(count*44.f*scale);
                ImGui::Dummy({1.f,1.f});
                ImGui::EndChild();
            }
        }else if(destructive) {
            label(pane.x+20,pane.y+63,u.playlistTitle,ink,body,pane.w-40);
            const char* details=!targetValid||!sameSelected?"内容已经变化，请关闭后重试。":
                op==PlaylistDialog::Delete?"这里只删除歌单，不会删除音乐。":
                op==PlaylistDialog::RemoveTrack?"只从当前歌单移除，不会删除音乐。":
                "歌单会从「收藏歌单」移除，原歌单不受影响。";
            label(pane.x+20,pane.y+93,details,muted,body,pane.w-40);
            const bool enabled=targetValid&&sameSelected;
            if(!enabled)ImGui::BeginDisabled();
            // Deliberately no Enter shortcut for a destructive operation.
            const bool submit=cta("playlist-confirm",confirm,op==PlaylistDialog::Delete?"删除":
                                  op==PlaylistDialog::RemoveTrack?"移除":"取消收藏",true);
            if(!enabled)ImGui::EndDisabled();
            if(enabled&&!first&&u.playlistDialog==op&&submit) {
                const char* action=op==PlaylistDialog::Delete?"playlist-delete":
                                   op==PlaylistDialog::RemoveTrack?"playlist-remove-track":"playlist-unfavorite";
                emit(action,u.playlistSource,u.playlistRow);
                out.target=u.playlistTarget;out.track=u.playlistMid;close();
            }
        }
        paintingPopup=false;
        ImGui::End();
    }

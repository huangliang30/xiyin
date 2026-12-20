// Included inside namespace music from provider.cpp. These are the same
// operations as Lilt: no inferred endpoint names, retries, or silent fallback.
namespace {
constexpr auto kPlaylistBaseRead="music.musicasset.PlaylistBaseRead";
constexpr auto kPlaylistBaseWrite="music.musicasset.PlaylistBaseWrite";
constexpr auto kPlaylistDetailWrite="music.musicasset.PlaylistDetailWrite";
constexpr auto kPlaylistFavWrite="music.musicasset.PlaylistFavWrite";

void validatePlaylistTitle(const string& title) {
    if (title.empty() || title.size()>80) fail("歌单名称应为 1–20 个字符");
    const auto len=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,title.data(),int(title.size()),nullptr,0);
    if (!len) fail("歌单名称含无效字符");
    std::wstring w(size_t(len),L'\0');
    if (MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,title.data(),int(title.size()),w.data(),len)!=len)
        fail("歌单名称含无效字符");
    bool visible=false;
    size_t nch=0;
    for (size_t i=0;i<w.size();++i) {
        const auto c=w[i];
        ++nch;
        if (c<0x20 || (c>=0x7f && c<=0x9f)) fail("歌单名称含无效字符");
        WORD kind=0;
        GetStringTypeW(CT_CTYPE1,&c,1,&kind);
        if (!(kind&C1_SPACE)) visible=true;
        if (c>=0xd800 && c<=0xdbff) ++i; // MB_ERR_INVALID_CHARS checked the pair.
    }
    if (!visible || nch>20) fail("歌单名称应为 1–20 个字符");
}
bool editableDirectory(const Json& row) {
    const auto dir=heartStatus(row,L"dirId");
    return dir>0 && dir<200 && heartStatus(row,L"dirType")==0;
}
void validateOwnedInput(const Playlist& playlist) {
    if (!playlist.owned || playlist.discovered || !positiveId(playlist.id))
        fail("只能编辑自己创建的普通歌单");
}
template<class Call>
Json readMutationPlaylists(const Session& s,Call& call) {
    if (!s.valid()) fail("请先登录 QQ 音乐");
    auto data=call(kPlaylistBaseRead,"GetPlaylistByUin","{\"uin\":"+quote(s.profile.id)+"}");
    auto rows=array(data,L"v_playlist");
    if (!rows) fail("QQ 音乐没有返回歌单列表，请刷新后重试");
    // A malformed response cannot authoritatively prove ownership/deletion.
    for (const auto& value:rows) if (value.ValueType()!=JsonValueType::Object)
        fail("QQ 音乐返回的歌单列表不完整，请刷新后重试");
    return data;
}
template<class Call>
Json checkedOrdinaryPlaylist(const Session& s,string_view id,Call& call) {
    if (!positiveId(id)) fail("歌单编号无效，请刷新后重试");
    auto data=readMutationPlaylists(s,call);
    Json item{nullptr};
    for (const auto& v:array(data,L"v_playlist")) {
        const auto row=v.GetObject();
        if (numericId(row,{L"tid"})!=id) continue;
        if (item || !editableDirectory(row)) fail("只能编辑自己创建的普通歌单");
        const auto owner=field(row,L"uin");
        const auto ownerText=get(row,{L"uin"});
        if (owner && ((owner.ValueType()!=JsonValueType::String && owner.ValueType()!=JsonValueType::Number) ||
            (!ownerText.empty() && ownerText!=s.profile.id)))
            fail("不能编辑其他用户的歌单");
        item=row;
    }
    if (!item) fail("没有在自建歌单中找到它，请刷新后重试");
    return item;
}
template<class Call>
Json mutationAck(Call& call,string_view module,string_view method,const string& params) {
    Json data{nullptr};
    try {
        data=call(module,method,params);
    } catch (const HeartRejected&) {
        fail("QQ 音乐未接受歌单修改");
    } catch (...) {
        // A timeout can follow an accepted write; don't write again.
        fail("QQ 音乐未确认结果，请先刷新歌单检查");
    }
    const auto ret=field(data,L"retCode");
    if (!ret || ret.ValueType()!=JsonValueType::Number) fail("QQ 音乐未确认结果，请先刷新歌单检查");
    if (ret.GetNumber()!=0.) fail("QQ 音乐未接受歌单修改，请刷新后检查");
    auto result=child(data,L"result");
    if (!result) fail("QQ 音乐未确认结果，请先刷新歌单检查");
    return result;
}
bool ackPlaylistId(const Json& ack,string_view publicId,std::int64_t dir) {
    return numericId(ack,{L"tid"})==publicId && heartStatus(ack,L"dirId")==dir;
}
template<class Call>
Playlist createOwnedPlaylist(const Session& s,const string& title,Call& call) {
    validatePlaylistTitle(title);
    if (!s.valid()) fail("请先登录 QQ 音乐");
    auto ack=mutationAck(call,kPlaylistBaseWrite,"AddPlaylist","{\"dirName\":"+quote(title)+"}");
    const auto id=numericId(ack,{L"tid"});
    const auto dir=heartStatus(ack,L"dirId");
    if (id.empty() || dir<=0 || dir>=200) fail("QQ 音乐未确认新歌单，请刷新歌单检查");
    Json row{nullptr};
    try { row=checkedOrdinaryPlaylist(s,id,call); }
    catch (...) { fail("创建请求已送达，请刷新歌单检查结果"); }
    if (heartStatus(row,L"dirId")!=dir || get(row,{L"dirName",L"title"})!=title)
        fail("新歌单信息尚未同步，请刷新歌单检查");
    auto playlist=libraryItem(row,true);
    if (playlist.creator.empty()) playlist.creator=s.profile.name;
    return playlist;
}
string requiredPlaylistText(const Json& info,const wchar_t* name) {
    auto v=field(info,name);
    if (!v || v.ValueType()!=JsonValueType::String)
        fail("QQ 音乐歌单设置不完整，暂不能安全更名");
    return winrt::to_string(v.GetString());
}
struct PlaylistSettings {
    string title,description,photo,photo2,tags;
    std::int64_t visibility=0;
    bool sameExceptTitle(const PlaylistSettings& to) const {
        return description==to.description && photo==to.photo && photo2==to.photo2 &&
            tags==to.tags && visibility==to.visibility;
    }
};
template<class Call>
PlaylistSettings readPlaylistSettings(std::int64_t dir,Call& call) {
    auto data=call("music.srfDissInfo.aiDissInfo","uniform_get_Dissinfo",
        "{\"dirid\":"+std::to_string(dir)+",\"optype\":3,\"tag\":1,\"userinfo\":0,\"pic_dpi\":300}");
    auto info=child(data,L"dirinfo");
    if (!info || heartStatus(info,L"dirid")!=dir) fail("没有读到歌单设置，暂不能安全更名");
    PlaylistSettings out;
    out.title=requiredPlaylistText(info,L"title");
    out.description=requiredPlaylistText(info,L"desc");
    out.photo=requiredPlaylistText(info,L"picurl");
    out.photo2=requiredPlaylistText(info,L"picurl2");
    out.visibility=heartStatus(info,L"dir_show");
    auto tags=array(info,L"tag");
    if (!tags || tags.Size()>3 || (out.visibility!=1 && out.visibility!=2) || !out.photo2.empty())
        fail("这个歌单的设置暂不能原样保留，未更名");
    for (const auto& t:tags) {
        if (t.ValueType()!=JsonValueType::Object) fail("QQ 音乐歌单标签不完整，未更名");
        auto id=numericId(t.GetObject(),{L"id"});
        if (id.empty()) fail("QQ 音乐歌单标签不完整，未更名");
        if (!out.tags.empty()) out.tags+=',';
        out.tags+=id;
    }
    return out;
}
template<class Call>
void renameOwnedPlaylist(const Session& s,const Playlist& playlist,const string& title,Call& call) {
    validateOwnedInput(playlist);
    validatePlaylistTitle(title);
    const auto row=checkedOrdinaryPlaylist(s,playlist.id,call);
    const auto dir=heartStatus(row,L"dirId");
    const auto before=readPlaylistSettings(dir,call);
    if (before.title==title) return;
    auto ack=mutationAck(call,kPlaylistBaseWrite,"EditPlaylist","{\"dirId\":"+std::to_string(dir)+
        ",\"mask\":95,\"dirNewName\":"+quote(title)+",\"dirNewDesc\":"+quote(before.description)+
        ",\"dirNewPicUrl\":"+quote(before.photo)+",\"dirNewPicUrl2\":"+quote(before.photo2)+
        ",\"dirNewtaglist\":"+quote(before.tags)+",\"dirShow\":"+std::to_string(before.visibility)+"}");
    if (!ackPlaylistId(ack,playlist.id,dir)) fail("QQ 音乐未确认歌单更名，请刷新歌单检查");
    PlaylistSettings after;
    try { after=readPlaylistSettings(dir,call); }
    catch (...) { fail("更名请求已送达，请刷新歌单检查结果"); }
    if (after.title!=title || !before.sameExceptTitle(after))
        fail("QQ 音乐未同步歌单设置，请刷新后检查");
}
template<class Call>
void editOwnedPlaylistTracks(const Session& s,const Playlist& playlist,const vector<Track>& tracks,bool add,Call& call) {
    validateOwnedInput(playlist);
    if (tracks.empty() || tracks.size()>100) fail("一次请选择 1–100 首歌曲");
    for (const auto& t:tracks)
        if ((!t.songId.empty() && !positiveId(t.songId)) || (t.songId.empty() && !validMid(t.id)))
            fail("歌曲编号无效，请刷新列表");
    const auto row=checkedOrdinaryPlaylist(s,playlist.id,call);
    const auto dir=heartStatus(row,L"dirId");
    string args="{\"dirId\":"+std::to_string(dir)+",\"v_songInfo\":[";
    std::unordered_set<string> seen;
    bool first=true;
    for (const auto& t:tracks) {
        auto id=t.songId;
        if (id.empty()) {
            auto data=call("music.pf_song_detail_svr","get_song_detail_yqq",
                "{\"song_type\":0,\"song_mid\":"+quote(t.id)+",\"song_id\":\"\"}");
            auto detail=parseTrack(child(data,L"track_info"));
            if (detail.id!=t.id || !positiveId(detail.songId)) fail("未读到对应歌曲编号，歌单未修改");
            id=std::move(detail.songId);
        }
        if (!seen.insert(id).second) continue;
        if (!first) args+=',';
        first=false;
        args+="{\"songId\":"+id+",\"songType\":0}";
    }
    args+="]}";
    auto ack=mutationAck(call,kPlaylistDetailWrite,add?"AddSonglist":"DelSonglist",args);
    if (!ackPlaylistId(ack,playlist.id,dir)) fail("QQ 音乐未确认歌曲更改，请刷新歌单检查");
}
template<class Call>
void deleteOwnedPlaylist(const Session& s,const Playlist& playlist,Call& call) {
    validateOwnedInput(playlist);
    const auto row=checkedOrdinaryPlaylist(s,playlist.id,call);
    const auto dir=heartStatus(row,L"dirId");
    auto ack=mutationAck(call,kPlaylistBaseWrite,"DelPlaylist","{\"dirId\":"+std::to_string(dir)+"}");
    if (!ackPlaylistId(ack,playlist.id,dir) || heartStatus(ack,L"updateTime")!=0)
        fail("QQ 音乐未确认删除歌单，请刷新歌单检查");
    Json data{nullptr};
    try { data=readMutationPlaylists(s,call); }
    catch (...) { fail("删除请求已送达，请刷新歌单检查结果"); }
    for (const auto& entry:array(data,L"v_playlist")) {
        const auto item=entry.GetObject();
        if (numericId(item,{L"tid"})==playlist.id || heartStatus(item,L"dirId")==dir)
            fail("QQ 音乐仍返回这个歌单，请刷新后检查");
    }
}
template<class Call>
void removeSavedPlaylist(const Session& s,const Playlist& playlist,Call& call) {
    if (!s.valid()) fail("请先登录 QQ 音乐");
    if (playlist.owned || playlist.discovered || !positiveId(playlist.id))
        fail("只能取消自己收藏的歌单");
    const auto saved=libraryLists(s,false,call);
    if (std::none_of(saved.begin(),saved.end(),[&](auto const& p){return p.id==playlist.id;}))
        fail("未在收藏中找到这个歌单，请刷新列表");
    Json data{nullptr};
    try {
        data=call(kPlaylistFavWrite,"CancelFavPlaylist","{\"uin\":"+quote(s.profile.id)+
            ",\"v_playlistId\":["+playlist.id+"]}");
    } catch (const HeartRejected&) { fail("QQ 音乐未接受取消收藏"); }
      catch (...) { fail("QQ 音乐未确认结果，请先刷新收藏检查"); }
    const auto ret=field(data,L"result");
    const auto failedIds=array(data,L"v_failedPlaylistId");
    if (!ret || ret.ValueType()!=JsonValueType::Number || ret.GetNumber()!=0. || !failedIds || failedIds.Size())
        fail("QQ 音乐未确认取消收藏，请刷新后检查");
}
}


namespace {
template<class State>
auto lockPlaylistMutation(State& state) {
    std::unique_lock lock(state.playlistWrite,std::try_to_lock);
    if (!lock.owns_lock()) fail("上一项歌单修改正在同步，请稍后重试");
    return lock;
}
template<class State>
auto playlistMutationCall(State& state,const Session& s) {
    return [&state,&s](string_view module,string_view method,const string& args) {
        state.checkAccount(s);
        // The existing authenticated client uses Lilt's ct/cv contract for writes.
        auto data=heartRpc(state.stop,s,module,method,args,request);
        state.checkAccount(s);
        return data;
    };
}
}
Playlist Provider::createPlaylist(const string& title) const {
    Apartment apartment;
    auto lock=lockPlaylistMutation(*state_);
    const auto session=state_->current();
    auto call=playlistMutationCall(*state_,session);
    return createOwnedPlaylist(session,title,call);
}
void Provider::renamePlaylist(const Playlist& playlist,const string& title) const {
    Apartment apartment;
    auto lock=lockPlaylistMutation(*state_);
    const auto session=state_->current();
    auto call=playlistMutationCall(*state_,session);
    renameOwnedPlaylist(session,playlist,title,call);
}
void Provider::deletePlaylist(const Playlist& playlist) const {
    Apartment apartment;
    auto lock=lockPlaylistMutation(*state_);
    const auto session=state_->current();
    auto call=playlistMutationCall(*state_,session);
    deleteOwnedPlaylist(session,playlist,call);
}
void Provider::addToPlaylist(const Playlist& playlist,const vector<Track>& tracks) const {
    Apartment apartment;
    auto lock=lockPlaylistMutation(*state_);
    const auto session=state_->current();
    auto call=playlistMutationCall(*state_,session);
    editOwnedPlaylistTracks(session,playlist,tracks,true,call);
}
void Provider::removeFromPlaylist(const Playlist& playlist,const vector<Track>& tracks) const {
    Apartment apartment;
    auto lock=lockPlaylistMutation(*state_);
    const auto session=state_->current();
    auto call=playlistMutationCall(*state_,session);
    editOwnedPlaylistTracks(session,playlist,tracks,false,call);
}
void Provider::unfavoritePlaylist(const Playlist& playlist) const {
    Apartment apartment;
    auto lock=lockPlaylistMutation(*state_);
    const auto session=state_->current();
    auto call=playlistMutationCall(*state_,session);
    removeSavedPlaylist(session,playlist,call);
}

bool ProviderPlaylistFixtureTests() {
    try {
        Apartment apartment;
        auto rejects=[](auto&& fn){try {fn();return false;} catch (...) {return true;}};
        validatePlaylistTitle("我的新歌单");
        validatePlaylistTitle("🌠");
        if (!rejects([]{validatePlaylistTitle("");}) ||
            !rejects([]{validatePlaylistTitle("\xe3\x80\x80");}) ||
            !rejects([]{validatePlaylistTitle("name\nnext");}) ||
            !rejects([]{validatePlaylistTitle(string(21,'x'));}) ||
            !rejects([]{validatePlaylistTitle("\xc0\x80");})) return false;
        Session user;
        user.profile.id="10001";user.profile.name="offline";
        user.encUin="fake-encrypted-uin";user.key="mockCredential";
        Playlist mine;mine.id="900";mine.owned=true;
        Playlist saved;saved.id="901";
        Playlist liked;liked.id="915";liked.owned=true;
        Playlist foreign;foreign.id="916";foreign.owned=true;
        Track song;song.id="MID_A";song.songId="42";
        Track other;other.id="MID_B";
        int writes=0,ownedReads=0;
        bool created=false,renamed=false,deleted=false,failAck=false,timeout=false,badSettings=false;
        auto expect=[](bool good){if(!good) throw std::runtime_error("Bad playlist fixture request");};
        auto call=[&](string_view module,string_view method,const string& args)->Json {
            if (module==kPlaylistBaseRead && method=="GetPlaylistByUin") {
                ++ownedReads;
                expect(args==R"({"uin":"10001"})");
                auto rows=string(R"({"v_playlist":[{"tid":915,"dirId":201,"dirType":0,"uin":"10001"},{"tid":916,"dirId":13,"dirType":0,"uin":"10002"})");
                if (!deleted) rows+=R"(,{"tid":900,"dirId":12,"dirType":0,"uin":"10001","dirName":"旧歌单"})";
                if (created) rows+=R"(,{"tid":903,"dirId":14,"dirType":0,"uin":"10001","dirName":"新歌单"})";
                return parse(rows+"]}");
            }
            auto p=parse(args);
            if (method=="uniform_get_Dissinfo") {
                expect(number(p,L"dirid")==12 && number(p,L"optype")==3);
                if (badSettings) return parse(R"({"dirinfo":{"dirid":12,"title":"旧歌单","desc":"简介","picurl":"cover","dir_show":2,"tag":[{"id":7}]}})");
                return parse(renamed
                    ? R"({"dirinfo":{"dirid":12,"title":"新标题","desc":"简介","picurl":"cover","picurl2":"","dir_show":2,"tag":[{"id":7}]}})"
                    : R"({"dirinfo":{"dirid":12,"title":"旧歌单","desc":"简介","picurl":"cover","picurl2":"","dir_show":2,"tag":[{"id":7}]}})");
            }
            if (method=="get_song_detail_yqq") {
                expect(get(p,{L"song_mid"})=="MID_B");
                return parse(R"({"track_info":{"mid":"MID_B","id":43,"title":"B","singer":[{"name":"Artist"}]}})");
            }
            if (method=="CgiGetPlaylistFavInfo") {
                expect(get(p,{L"uin"})==user.encUin);
                return parse(R"({"v_list":[{"tid":901,"dirName":"收藏歌单"}],"hasmore":0})");
            }
            ++writes;
            if (timeout) throw std::runtime_error("synthetic network timeout");
            if (module==kPlaylistBaseWrite && method=="AddPlaylist") {
                expect(get(p,{L"dirName"})=="新歌单");
                created=true;
                return parse(R"({"retCode":0,"result":{"tid":903,"dirId":14}})");
            }
            if (module==kPlaylistBaseWrite && method=="EditPlaylist") {
                expect(number(p,L"dirId")==12 && number(p,L"mask")==95 && get(p,{L"dirNewName"})=="新标题" &&
                    get(p,{L"dirNewDesc"})=="简介" && get(p,{L"dirNewPicUrl"})=="cover" &&
                    get(p,{L"dirNewtaglist"})=="7" && number(p,L"dirShow")==2);
                renamed=true;
            } else if (module==kPlaylistDetailWrite && (method=="AddSonglist" || method=="DelSonglist")) {
                expect(number(p,L"dirId")==12);
                auto songs=array(p,L"v_songInfo");
                expect(songs && songs.Size()==(method=="AddSonglist"?2u:1u));
                expect(number(songs.GetAt(0).GetObject(),L"songId")==42);
                if (method=="AddSonglist") expect(number(songs.GetAt(1).GetObject(),L"songId")==43);
            } else if (module==kPlaylistBaseWrite && method=="DelPlaylist") {
                expect(number(p,L"dirId")==12);deleted=true;
                return parse(R"({"retCode":0,"result":{"tid":900,"dirId":12,"updateTime":0}})");
            } else if (module==kPlaylistFavWrite && method=="CancelFavPlaylist") {
                auto ids=array(p,L"v_playlistId");
                expect(get(p,{L"uin"})==user.profile.id && ids && ids.Size()==1 && ids.GetAt(0).GetNumber()==901.);
                return failAck?parse(R"({"result":0,"v_failedPlaylistId":[901]})")
                    :parse(R"({"result":0,"v_failedPlaylistId":[]})");
            } else throw std::runtime_error("Unexpected playlist fixture method");
            return failAck?parse(R"({"retCode":0,"result":{"tid":897,"dirId":3}})")
                :parse(R"({"retCode":0,"result":{"tid":900,"dirId":12}})");
        };
        if (!rejects([&]{editOwnedPlaylistTracks(user,liked,{song},true,call);}) ||
            !rejects([&]{deleteOwnedPlaylist(user,foreign,call);}) ||
            !rejects([&]{createOwnedPlaylist(Session{},"新歌单",call);}) ||
            !rejects([&]{editOwnedPlaylistTracks(user,mine,{},true,call);}) ||
            !rejects([&]{removeSavedPlaylist(user,mine,call);}) || writes) return false;
        const auto createdPlaylist=createOwnedPlaylist(user,"新歌单",call);
        if (createdPlaylist.id!="903" || !createdPlaylist.owned || createdPlaylist.title!="新歌单") return false;
        badSettings=true;
        if (!rejects([&]{renameOwnedPlaylist(user,mine,"新标题",call);}) || writes!=1) return false;
        badSettings=false;
        renameOwnedPlaylist(user,mine,"新标题",call);
        renameOwnedPlaylist(user,mine,"新标题",call); // no-op, shouldn't write.
        editOwnedPlaylistTracks(user,mine,{song,song,other},true,call);
        editOwnedPlaylistTracks(user,mine,{song},false,call);
        removeSavedPlaylist(user,saved,call);
        failAck=true;
        if (!rejects([&]{editOwnedPlaylistTracks(user,mine,{song},false,call);}) ||
            !rejects([&]{removeSavedPlaylist(user,saved,call);}) || writes!=7) return false;
        failAck=false;timeout=true;
        if (!rejects([&]{editOwnedPlaylistTracks(user,mine,{song},false,call);}) || writes!=8) return false;
        timeout=false;
        deleteOwnedPlaylist(user,mine,call);
        return deleted && writes==9 && ownedReads>=10;
    } catch (...) { return false; }
}


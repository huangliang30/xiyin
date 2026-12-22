#pragma once
// Provider 抽象接口（阶段二：基础移植）。
// 领域模型、登录态与协议细节由具体 Provider 实现；UI 只消费 ViewState/ViewAction，
// App 只依赖本接口，不依赖任何具体音乐服务。
#include "music_quality.hpp"
#include "listen_sync.hpp"
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace music {

struct Track {
    std::string id, title, artist, album, cover;
    int duration = 0; // seconds
    std::string media; // provider-specific media identifier, may be empty
    std::string songId; // numeric song ID for comment threads (may equal id)
    double gainDb = 0, peak = 0; // optional loudness; neutral when absent
    std::string albumMid, artistMid; // provider identifiers for album/artist detail links
    std::string localPath; // 非空 = 本地音乐文件（UTF-8 路径）；为空 = 在线曲目
};
inline constexpr const char* kPlaybackVipRestrictedMessage = "VIP歌曲，非会员无法播放";
enum class PlaybackErrorKind {
    None,
    VipRestricted,
    NetworkError,
    ServerError,
    ResourceUnavailable,
    UnknownError
};
// Structured playback-address failure; callers must not infer VIP restriction
// from arbitrary transport/server error text.
class PlaybackError : public std::runtime_error {
public:
    PlaybackError(PlaybackErrorKind kind, const std::string& message)
        : std::runtime_error(message), kind_(kind) {}
    PlaybackErrorKind kind() const noexcept { return kind_; }
private:
    PlaybackErrorKind kind_;
};
struct Playlist {
    std::string id, title, cover, creator, description;
    int count = 0;
    bool owned = false;
    bool discovered = false; // public square/recommended item
};
struct CatalogDetail {
    Playlist info;
    std::vector<Track> tracks;
};
struct Comment {
    std::string id, name, avatar, content;
    std::int64_t timestamp = 0; // Unix seconds
    int likes = 0;
};
struct CommentPage {
    std::vector<Comment> hot, latest;
    int total = 0;
    std::string next; // opaque; empty at end. Use only with the same resource.
};
struct Account { std::string id, name, avatar; };
struct Login {
    std::vector<unsigned char> png;
    std::string status;
    bool done = false, expired = false;
};

// Blocking methods: dispatch network calls off the UI thread. Copies share
// their own login state. Only profile metadata is exposed to the UI.
class IMusicProvider {
public:
    virtual ~IMusicProvider() = default;
    IMusicProvider(const IMusicProvider&) = delete;
    IMusicProvider& operator=(const IMusicProvider&) = delete;

    // Account / session
    virtual Account account() const = 0;
    virtual Account refreshAccountProfile() const = 0;
    virtual Login beginLogin() = 0;
    virtual Login pollLogin() = 0;
    virtual void cancelLogin() = 0;
    // Permanent cooperative shutdown; never removes persisted credentials.
    virtual void cancelPending() noexcept = 0;
    virtual void logout() = 0;

    // Home / discovery
    virtual std::vector<Track> recommend() const = 0;
    virtual std::vector<Playlist> charts() const = 0;
    virtual std::vector<Track> chartTracks(const std::string& id) const = 0;
    virtual std::vector<Playlist> discoverPlaylists() const = 0;

    // Library
    virtual std::vector<Track> liked() const = 0;
    virtual void setLiked(const Track& track, bool liked) const = 0;
    virtual std::vector<Playlist> createdPlaylists() const = 0;
    virtual std::vector<Playlist> savedPlaylists() const = 0;
    virtual Playlist createPlaylist(const std::string& title) const = 0;
    virtual void renamePlaylist(const Playlist&, const std::string& title) const = 0;
    virtual void deletePlaylist(const Playlist&) const = 0;
    virtual void addToPlaylist(const Playlist&, const std::vector<Track>&) const = 0;
    virtual void removeFromPlaylist(const Playlist&, const std::vector<Track>&) const = 0;
    virtual void unfavoritePlaylist(const Playlist&) const = 0;
    virtual std::vector<Track> playlistTracks(const Playlist& playlist) const = 0;

    // Catalogue / search
    virtual CommentPage comments(const Track& track, const std::string& cursor = {}) const = 0;
    virtual std::vector<Track> search(const std::string& query) const = 0;
    virtual std::vector<Playlist> searchAlbums(const std::string& query) const = 0;
    virtual std::vector<Playlist> searchArtists(const std::string& query) const = 0;
    virtual CatalogDetail albumDetail(const std::string& id) const = 0;
    virtual CatalogDetail artistDetail(const std::string& id) const = 0;
    virtual std::vector<Playlist> artistAlbums(const std::string& id) const = 0;
    virtual std::vector<Track> personalFM() const = 0;
    virtual std::vector<Track> purchasedSongs() const = 0;
    virtual std::vector<Playlist> purchasedAlbums() const = 0;

    // Playback / lyrics
    virtual PlaybackStream playStream(const Track& track, std::string_view preferred = "exhigh") const = 0;
    virtual std::string playUrl(const Track& track) const = 0;
    virtual std::string lyric(const Track& track) const = 0;
    // Server-side listening history/statistics snapshot (read-only; distinct
    // from local ListenSync aggregates). Implementations may return {}.
    virtual listensync::ServerData listenServerData() const { return {}; }
    // In-memory session snapshot for scrobble_v1 uploads (cookie header + account id).
    // Never logged or persisted by callers.
    virtual listensync::AccountSession listenAccountSession() const { return {}; }

protected:
    IMusicProvider() = default;
};

// Provider 工厂（返回网易云音乐实现）。
// baseUrl 保留用于兼容旧的本地适配端点与测试；新 Provider 不得默认依赖它。
std::shared_ptr<IMusicProvider> makeMusicProvider(std::string baseUrl);

// Pure parser tests; no HTTP, login or persisted storage access.
bool ProviderFixtureTests();

} // namespace music

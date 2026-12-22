#pragma once
// NeteaseCloudMusic Provider implementation (phase 3).
// All blocking methods are intended to be invoked from worker threads via App.
#include "music_provider.hpp"
#include "netease_http.hpp"
#include <atomic>
#include <memory>
#include <string>

namespace music {

// Pure parser/serializer helpers exposed for offline fixture tests (no HTTP/login/IO).
namespace netease_fixture {
bool run();
PlaybackErrorKind classifyPlaybackData(int dataCode, long long fee, long long payed, bool hasUrl);
}

class NeteaseMusicProvider final : public IMusicProvider {
public:
    explicit NeteaseMusicProvider(std::string baseUrl = {});
    ~NeteaseMusicProvider() override;

    Account account() const override;
    Account refreshAccountProfile() const override;
    Login beginLogin() override;
    Login pollLogin() override;
    void cancelLogin() override;
    void cancelPending() noexcept override;
    void logout() override;

    std::vector<Track> recommend() const override;
    std::vector<Playlist> charts() const override;
    std::vector<Track> chartTracks(const std::string& id) const override;
    std::vector<Playlist> discoverPlaylists() const override;

    std::vector<Track> liked() const override;
    void setLiked(const Track& track, bool liked) const override;
    std::vector<Playlist> createdPlaylists() const override;
    std::vector<Playlist> savedPlaylists() const override;
    Playlist createPlaylist(const std::string& title) const override;
    void renamePlaylist(const Playlist&, const std::string& title) const override;
    void deletePlaylist(const Playlist&) const override;
    void addToPlaylist(const Playlist&, const std::vector<Track>&) const override;
    void removeFromPlaylist(const Playlist&, const std::vector<Track>&) const override;
    void unfavoritePlaylist(const Playlist&) const override;
    std::vector<Track> playlistTracks(const Playlist& playlist) const override;

    CommentPage comments(const Track& track, const std::string& cursor = {}) const override;
    std::vector<Track> search(const std::string& query) const override;
    std::vector<Playlist> searchAlbums(const std::string& query) const override;
    std::vector<Playlist> searchArtists(const std::string& query) const override;
    CatalogDetail albumDetail(const std::string& id) const override;
    CatalogDetail artistDetail(const std::string& id) const override;
    std::vector<Playlist> artistAlbums(const std::string& id) const override;
    std::vector<Track> personalFM() const override;
    std::vector<Track> purchasedSongs() const override;
    std::vector<Playlist> purchasedAlbums() const override;

    PlaybackStream playStream(const Track& track, std::string_view preferred = "exhigh") const override;
    std::string playUrl(const Track& track) const override;
    std::string lyric(const Track& track) const override;
    listensync::ServerData listenServerData() const override;
    listensync::AccountSession listenAccountSession() const override;

    struct State; // public so free helper functions can operate on it; not part of the abstract contract.
private:
    std::shared_ptr<State> state_;
};

} // namespace music

#pragma once
// QQ 音乐适配实现（阶段二保留用于对照与回归；阶段三移出构建并归档）。
// 该文件只保留 QQ 协议所需的身份与构造入口，接口契约由 music_provider.hpp 定义。
#include "music_provider.hpp"
#include <string>

namespace music {

class Provider final : public IMusicProvider {
public:
    explicit Provider(std::string baseUrl = "http://127.0.0.1:3200");
    ~Provider() override;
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
private:
    struct State;
    std::shared_ptr<State> state_;
};

// 阶段二工厂实现位于 provider.cpp；阶段三替换为网易云 Provider。
std::shared_ptr<IMusicProvider> makeMusicProvider(std::string baseUrl);

// Pure parser tests; no HTTP, login or persisted storage access.
bool ProviderFixtureTests();
}

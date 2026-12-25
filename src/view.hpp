#pragma once
#include <imgui.h>
#include "glass_profile.hpp"
#include "system_fonts.hpp"
#include "listen_sync.hpp"
#include <functional>
#include <cstdint>
#include <string>
#include <vector>

namespace music {



struct ViewTrack {
    std::string id, title, artist, album, cover;
    double duration = 0.0;
    bool liked = false;
    std::string albumMid,artistMid;
    bool local=false; // 本地音乐（不显示红心/不请求在线歌词）
};

struct ViewLyric {
    double seconds = 0.0;
    std::string text;
};

// Each frame receives an immutable snapshot. Times are seconds; volume is 0..1.
// Texture keys are opaque to the view, including the QR token. A zero texture
// means the image is pending; the host retains ownership for this frame.
enum class SearchState { Idle,Loading,Ready,Failed };
enum class LoadState { Idle,Loading,Ready,Failed };
struct ViewPlaylist {
    std::string id,title,cover,creator,description;
    int tracks=0;
    bool chart=false,discovery=false;
    bool album=false,artist=false,personalFm=false,purchased=false;
};
struct ViewComment {std::string id,author,text,avatar; int likes=0;std::int64_t timestamp=0;};

struct AmbientFrame;
struct ViewState {
    std::vector<ViewTrack> recommendations, liked, results, queue;
    std::vector<ViewTrack> localTracks;
    bool localScanning=false;
    std::string localNotice;
    listensync::Stats listenStats;
    listensync::ServerData listenServer;
    std::string listenUploadingId; // read-only snapshot of the session currently uploading
    int listenChannel=0; // 0=scrobble_v1, 1=WebLog
    LoadState listenServerState=LoadState::Idle;
    std::vector<ViewLyric> lyrics;
    std::string unsyncedLyrics;
    SearchState searchState=SearchState::Idle;
    std::vector<ViewPlaylist> ownPlaylists,savedPlaylists,charts,discoverPlaylists;
    ViewPlaylist selectedPlaylist;
    std::vector<ViewTrack> playlistTracks;
    LoadState ownPlaylistsState=LoadState::Idle,savedPlaylistsState=LoadState::Idle,playlistState=LoadState::Idle;
    std::vector<ViewComment> songComments;
    LoadState commentsState=LoadState::Idle,chartsState=LoadState::Idle,discoverState=LoadState::Idle;
    bool commentsHot=true,commentsHasMore=false,commentsLoadingMore=false;
    bool interludeComments=false;
    ViewComment interludeComment;
    std::string interludeRequested;
    int commentsTotal=0;
    std::string searchNotice;

    // Category queries run independently. Album/artist/FM/purchase detail
    // shares selectedPlaylist + playlistTracks and the "playlist" row source.
    std::vector<ViewPlaylist> searchAlbums,searchArtists,purchasedAlbums;
    LoadState searchAlbumsState=LoadState::Idle,searchArtistsState=LoadState::Idle;
    LoadState purchasedAlbumsState=LoadState::Idle;
    std::vector<ViewPlaylist> artistAlbums; // Albums belonging to the selected artist.
    LoadState artistAlbumsState=LoadState::Idle;

    ViewTrack current;
    std::string user, avatar, status, error, qr;
    bool signedIn = false, busy = false, playing = false, buffering = false;
    bool shuffle = false, dark = true;
    int repeat = 0, queueIndex = -1;
    double position = 0.0, duration = 0.0, volume = .7;
    float scale = 1.f;
    float audioEnergy = 0.f; // Normalized session peak; zero for silence.
    std::function<ImTextureID(const std::string&,float)> playbackTexture;
    std::function<ImTextureID(const std::string&,float)> texture; // Requested physical artwork size; regular lists fetch thumbnails.
    // Called for text actually rendered by virtualized lists, so the host glyph atlas only
    // bakes characters that are actually on screen (instead of every row of huge lists).
    std::function<void(const std::string&)> observeGlyph;
    ImFont *body = nullptr, *medium = nullptr, *title = nullptr, *hero = nullptr, *activeLyric = nullptr;
    int cacheLimit=2,interfaceFont=0,lyricFont=0,lyricSize=1,musicQuality=1;
    std::vector<SystemFontFamily> systemFonts;
    std::string interfaceFontFamily,lyricFontFamily;
    int interfaceFontPercent=100,lyricFontPercent=100;
    bool fontsLoading=false;
    bool waveProgress=true,playbackFade=true;
    int backdropMode=1; // 0 off, 1 silk, 2 dream glass, 3 aurora
    unsigned backdropPrimary=0,backdropSecondary=0;
    int volumeBalance=2;
    bool cacheBusy=false,cacheAvailable=false;
    std::uint64_t cacheBytes=0,cacheEntries=0;
    std::string cacheNotice,cacheFolder,actualQuality,libraryNotice;
    bool playlistWriting=false;
    ImFont* passiveLyric=nullptr;
    ImFont *playerTrackFont=nullptr, *playerArtistFont=nullptr;
    bool seekingEnabled = true;
    std::string preview; // Optional initial route for offline design snapshots.
    bool glassDebug=false;
    std::string likePendingId;
    bool canLike = false; // Only true for a writable provider.
    int lyricsState = 0; // Default, loading, no lyrics, provider unavailable.
    int material = 0; // Liquid glass, frost, acrylic, opaque.
    unsigned accentRgb = 0xff7697; // Effective, already eased by host.
    unsigned manualAccentRgb = 0xff7697, albumSecondary = 0;
    bool followAlbumColors = false;
    int glassTransparency = 100, glassRefraction = 50, glassGloss = 55; // [0, 100]
    bool sidebarCollapsed = false, desktopLyrics = false, desktopLyricLocked = true, closeToTray = false;
    bool systemMediaControl = true;
    int wallpaper = 0; // Theme, night lake, afterglow, aurora, local image.
    bool wallpaperVisible = false, wallpaperCustomAvailable = false;
    std::function<bool(ImDrawList*,const AmbientFrame&)> drawAmbient;
    std::function<float(float,float)> wallpaperLuma; // normalized viewport coordinates
    std::function<ImTextureID(int)> wallpaperPreview; // 16:9 crop, owned by host.
    bool customChrome = false, maximized = false, fullscreen = false;
    bool fullscreenAutoHide = true;
    int fullscreenIdleIndex = 2, fullscreenHideScope = 2, fullscreenHideAnimation = 0;
    float fullscreenControlsOpacity = 1.f; // 0..1; fullscreen player chrome only
    bool fullscreenControlsInteractive = true;
    int captionHover = -1, captionPressed = -1;

    // Rectangle callbacks are in logical units relative to the client area.
    // Surface roles: 0 sidebar, 1 player strip, 2 popovers.
    std::function<void(float,float,float,float,int)> registerGlass;
    std::function<void(float,float,float,float)> excludeCaption;
    std::function<void(bool)> blockCaptionDrag;
    std::function<void(float,float,float,float)> observeContentScroll; // Logical thumb center, position, range; optional fixture.
    std::function<void(bool)> updatePlayerChrome; // Expanded player owns its own controls.
    std::function<void(bool)> overlayActive; // Panels/context menus/playlist dialogs are open.
    // Round 4: tells the host whether the lyrics/player page is actually on
    // screen so lyric/comment requests stay on demand (hidden background does
    // not pull lyrics unless desktop lyrics are enabled).
    std::function<void(bool)> playerVisible;
    // Draw one clipped lens over the app pixels already rendered behind it.
    std::function<void(ImDrawList*,float,float,float,float,float,float,GlassRole)> compositeGlass;
    std::function<void(ImDrawList*,float,float,float,float,float,float)> compositeScrollGlass;
    std::function<int(GlassRole)> glassMaterial;
    std::function<int(GlassRole)> glassOverride;
    std::function<void(GlassRole)> editGlass;
};

// play / enqueue / play-next: text = recommendations | liked | queue | results | playlist, index = row
// like: text = song id; search, search-artists, search-albums: text = query.
// open-artist / open-album: text = MID; artist-albums: retry albums for this artist MID.
// personal-fm / purchased: no args.
// seek / volume: value as above.
// toggle, prev, next, login, cancel-login, logout, refresh, shuffle, repeat, theme: no args.
// player-fullscreen toggles monitor fullscreen; player-exit-fullscreen restores the library window.
// material: value = material id; accent: value = manual 0xRRGGBB.
// album-colors: toggle following the current album's palette.
// sidebar, desktop-lyrics and desktop-lyrics-lock toggle the corresponding setting.
// wallpaper: value = 0..4. wallpaper-file: ask the host to choose a local image.
// glass-transparency / glass-refraction / glass-gloss: value = 0..100, glass-reset: no args.
// move-up / move-down / remove: index = queue position. clear-queue keeps current.
struct ViewAction {
    std::string type, text;
    int index = -1;
    double value = 0.0;
    std::string target,track;
};

ViewAction DrawView(const ViewState& state);
// True when the last DrawView() frame left any animation still settling (approach/spring,
// queue flight, like pulse, lyric verse transition). The host uses it to decide whether it
// can idle-wait (skip 60fps rendering) when nothing is changing on screen.
bool ViewAnimating();

} // namespace music

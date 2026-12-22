#include "netease_provider.hpp"
#include "netease_json.hpp"
#include "netease_qr.hpp"
#include "netease_weapi.hpp"
#include "text_util.hpp"
#include "diag.hpp"
#include <winrt/Windows.Foundation.Collections.h>
#include <windows.h>
#include <objbase.h>
#include <wincrypt.h>
#include <wincred.h>
#include <bcrypt.h>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <random>
#include <stdexcept>
#include <thread>
#include <unordered_set>

#ifdef GetObject
#undef GetObject
#endif

#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "ole32.lib")

using namespace winrt::Windows::Data::Json;

namespace music {
namespace {

using netease::Json;
using netease::JsonArray;
using text::jsonEscape;
using text::trim;
using text::jsonString;
using text::urlEncode;

constexpr const char* kDefaultBase = "https://music.163.com";
constexpr auto kStored = L"NeteaseMusic/NeteaseCloudMusic/session-v1";
constexpr auto kUserAgent = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) NeteaseMusic/0.1";

struct Apartment {
    // Keep COM/WinRT alive for the whole worker thread: repeated CoUninitialize followed by
    // WinRT JSON parse on the same thread was observed to crash on large payloads.
    Apartment() {
        thread_local bool initialized = [] {
            HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) throw std::runtime_error("无法初始化数据组件");
            return true;
        }();
        (void)initialized;
    }
};

std::string formEncode(const std::vector<std::pair<std::string, std::string>>& fields) {
    std::string out;
    for (const auto& [k, v] : fields) {
        if (!out.empty()) out += '&';
        out += urlEncode(k) + "=" + urlEncode(v);
    }
    return out;
}

std::string asciiNumber(const Json& obj, std::initializer_list<const wchar_t*> keys) {
    for (auto k : keys) {
        auto v = netease::field(obj, k);
        if (!v) continue;
        try {
            if (v.ValueType() == JsonValueType::Number) {
                double d = v.GetNumber();
                if (std::abs(d - std::round(d)) < 1e-9) {
                    char b[32]; std::snprintf(b, sizeof(b), "%.0f", d); return b;
                }
                char b[64]; std::snprintf(b, sizeof(b), "%.17g", d); return b;
            }
            if (v.ValueType() == JsonValueType::String) return netease::jsonToString(v);
        } catch (...) {}
    }
    return {};
}

std::string normalizeUrl(std::string url) {
    if (url.rfind("http://", 0) == 0) url.replace(0, 7, "https://");
    return url;
}

std::string coverUrl(const Json& obj, std::initializer_list<const wchar_t*> keys) {
    for (auto k : keys) {
        auto s = normalizeUrl(netease::getString(obj, {k}));
        if (!s.empty()) return s;
    }
    return {};
}

bool validNumericId(std::string_view s) {
    if (s.empty() || s.size() > 20) return false;
    for (char c : s) if (c < '0' || c > '9') return false;
    return true;
}

bool validId(std::string_view s) {
    if (s.empty() || s.size() > 64) return false;
    for (unsigned char c : s)
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || c == '-'))
            return false;
    return true;
}

// Pure parsing helpers (shared by parser tests).
Track parseTrackObject(Json obj) {
    if (!obj) return {};
    Track t;
    if (auto nested = netease::child(obj, L"songInfo")) { /* not used */ }
    t.id = asciiNumber(obj, {L"id"});
    t.songId = t.id;
    t.title = netease::getString(obj, {L"name", L"title"});
    t.duration = int(std::clamp<std::int64_t>(netease::getInt(obj, {L"dt", L"duration"}, 0) / 1000, 0, 86400));
    auto album = netease::child(obj, L"album");
    if (!album) album = netease::child(obj, L"al");
    t.album = album ? netease::getString(album, {L"name"}) : netease::getString(obj, {L"albumName"});
    t.albumMid = album ? asciiNumber(album, {L"id"}) : asciiNumber(obj, {L"albumId"});
    t.cover = album ? coverUrl(album, {L"picUrl", L"blurPicUrl", L"coverImgUrl"}) : std::string{};
    if (t.cover.empty()) {
        auto picId = album ? asciiNumber(album, {L"picId"}) : asciiNumber(obj, {L"picId"});
        if (!picId.empty() && picId != "0")
            t.cover = "https://p1.music.126.net/" + picId + ".jpg";
    }
    auto artists = netease::array(obj, L"artists");
    if (!artists) artists = netease::array(obj, L"ar");
    t.artist = netease::joinArtists(artists);
    if (artists && artists.Size()) {
        auto first = artists.GetAt(0);
        if (first.ValueType() == JsonValueType::Object)
            t.artistMid = asciiNumber((first.GetObject)(), {L"id"});
    }
    if (t.artist.empty()) t.artist = "未知歌手";
    return t;
}

std::vector<Track> parseTrackArray(const JsonArray& rows) {
    std::vector<Track> out;
    if (!rows) return out;
    for (uint32_t i = 0; i < rows.Size(); ++i) {
        auto v = rows.GetAt(i);
        if (v.ValueType() != JsonValueType::Object) continue;
        auto t = parseTrackObject((v.GetObject)());
        if (!t.id.empty() && !t.title.empty()) out.push_back(std::move(t));
    }
    return out;
}

Playlist parsePlaylistObject(Json obj) {
    Playlist p;
    if (!obj) return p;
    p.id = asciiNumber(obj, {L"id", L"playlistId", L"tid"});
    p.title = netease::getString(obj, {L"name", L"title"});
    p.cover = coverUrl(obj, {L"coverImgUrl", L"picUrl", L"cover"});
    if (p.cover.empty()) {
        auto pic = asciiNumber(obj, {L"coverImgId", L"picId"});
        if (!pic.empty() && pic != "0") p.cover = "https://p1.music.126.net/" + pic + ".jpg";
    }
    p.description = netease::getString(obj, {L"description", L"copywriter"});
    auto creator = netease::child(obj, L"creator");
    if (creator) p.creator = netease::getString(creator, {L"nickname", L"name"});
    if (p.creator.empty()) p.creator = netease::getString(obj, {L"creatorName"});
    p.count = int(std::clamp<std::int64_t>(netease::getInt(obj, {L"trackCount", L"songCount", L"count"}, 0), 0, 1000000));
    return p;
}

std::vector<Playlist> parsePlaylistArray(const JsonArray& rows) {
    std::vector<Playlist> out;
    if (!rows) return out;
    for (uint32_t i = 0; i < rows.Size(); ++i) {
        auto v = rows.GetAt(i);
        if (v.ValueType() != JsonValueType::Object) continue;
        auto p = parsePlaylistObject((v.GetObject)());
        if (!p.id.empty() && !p.title.empty()) out.push_back(std::move(p));
    }
    return out;
}

std::vector<Comment> parseComments(const JsonArray& rows) {
    std::vector<Comment> out;
    if (!rows) return out;
    for (uint32_t i = 0; i < rows.Size(); ++i) {
        auto v = rows.GetAt(i);
        if (v.ValueType() != JsonValueType::Object) continue;
        auto obj = (v.GetObject)();
        Comment c;
        c.id = asciiNumber(obj, {L"commentId"});
        c.content = netease::getString(obj, {L"content"});
        c.timestamp = netease::getInt(obj, {L"time"}, 0) / 1000;
        c.likes = int(std::clamp<std::int64_t>(netease::getInt(obj, {L"likedCount"}, 0), 0, 100000000));
        auto user = netease::child(obj, L"user");
        if (user) {
            c.name = netease::getString(user, {L"nickname"});
            c.avatar = normalizeUrl(netease::getString(user, {L"avatarUrl"}));
        }
        if (c.name.empty()) c.name = "网易云用户";
        out.push_back(std::move(c));
    }
    return out;
}

std::string parseLyricText(const Json& root) {
    auto lrc = netease::child(root, L"lrc");
    return lrc ? netease::getString(lrc, {L"lyric"}) : std::string{};
}

std::string parseYrcText(const Json& root) {
    auto yrc = netease::child(root, L"yrc");
    return yrc ? netease::getString(yrc, {L"lyric"}) : std::string{};
}

std::int64_t nowSeconds() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

struct Session {
    netease::CookieJar cookies;
    Account profile;
    bool loggedIn = false;
};

std::string serializeSession(const Session& s) {
    std::string data = "{\"version\":1,\"loggedIn\":";
    data += s.loggedIn ? "true" : "false";
    data += ",\"cookies\":\"" + jsonEscape(s.cookies.header()) + "\"";
    data += ",\"uid\":\"" + jsonEscape(s.profile.id) + "\"";
    data += ",\"name\":\"" + jsonEscape(s.profile.name) + "\"";
    data += ",\"avatar\":\"" + jsonEscape(s.profile.avatar) + "\"}";
    return data;
}

bool saveSession(const Session& s) {
    if (!s.loggedIn && s.cookies.empty()) return false;
    auto data = serializeSession(s);
    DATA_BLOB in{DWORD(data.size()), reinterpret_cast<BYTE*>(data.data())}, out{};
    auto ok = CryptProtectData(&in, L"NeteaseMusic", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out);
    SecureZeroMemory(data.data(), data.size());
    if (!ok) return false;
    CREDENTIALW cred{};
    cred.Type = CRED_TYPE_GENERIC;
    cred.Persist = CRED_PERSIST_LOCAL_MACHINE;
    cred.TargetName = const_cast<LPWSTR>(kStored);
    cred.CredentialBlobSize = out.cbData;
    cred.CredentialBlob = out.pbData;
    ok = out.cbData <= CRED_MAX_CREDENTIAL_BLOB_SIZE && CredWriteW(&cred, 0);
    if (out.pbData) { SecureZeroMemory(out.pbData, out.cbData); LocalFree(out.pbData); }
    return ok != FALSE;
}

Session loadSession() {
    PCREDENTIALW cred{};
    if (!CredReadW(kStored, CRED_TYPE_GENERIC, 0, &cred)) return {};
    DATA_BLOB in{cred->CredentialBlobSize, cred->CredentialBlob}, out{};
    auto ok = CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out);
    CredFree(cred);
    if (!ok) return {};
    Session s;
    try {
        std::string data(reinterpret_cast<const char*>(out.pbData), out.cbData);
        auto obj = netease::parseJson(data);
        s.loggedIn = netease::getBool(obj, L"loggedIn", false);
        s.profile.id = netease::getString(obj, {L"uid"});
        s.profile.name = netease::getString(obj, {L"name"});
        s.profile.avatar = netease::getString(obj, {L"avatar"});
        auto cookieHeader = netease::getString(obj, {L"cookies"});
        // Parse "a=b; c=d".
        size_t pos = 0;
        while (pos < cookieHeader.size()) {
            auto semi = cookieHeader.find(';', pos);
            if (semi == std::string::npos) semi = cookieHeader.size();
            auto part = text::trim(std::string_view(cookieHeader).substr(pos, semi - pos));
            auto eq = part.find('=');
            if (eq != std::string::npos && eq > 0) s.cookies.set(part.substr(0, eq), part.substr(eq + 1));
            pos = semi + 1;
        }
    } catch (...) { s = {}; }
    if (out.pbData) { SecureZeroMemory(out.pbData, out.cbData); LocalFree(out.pbData); }
    return s;
}

} // namespace

struct NeteaseMusicProvider::State {
    std::string base;
    mutable std::mutex mutex;
    std::mutex loginMutex;
    std::atomic_bool stop{false};
    Session session;
    std::string loginKey;
    std::string loginUrl;
    std::chrono::steady_clock::time_point loginDeadline{};
    std::uint64_t revision = 0;
    bool loaded = false;
    // "MUSIC_U" is the session cookie; "uid" identifies the account.
    // Cookies are kept only in memory/session storage, never exposed to the UI.

    // Serialize writes (like/playlist edit) to avoid interleaved updates.
    std::mutex writeMutex;

    // A3: cache one /api/user/playlist response for createdPlaylists()/savedPlaylists().
    // Both are requested back-to-back by the UI on login/refresh; without this each made its
    // own full limit=1000 request. Invalidated by playlist write operations and account change.
    struct PlaylistCache {
        bool valid=false;
        std::string uid;
        std::chrono::steady_clock::time_point at{};
        std::vector<Playlist> created, saved;
    };
    mutable std::mutex playlistCacheMutex;
    PlaylistCache playlistCache;
    void invalidatePlaylistCache(){
        std::scoped_lock lock(playlistCacheMutex);
        playlistCache.valid=false;
    }

    explicit State(std::string baseUrl) : base(std::move(baseUrl)) {}

    Session snapshot() {
        std::scoped_lock lock(mutex);
        if (!loaded) { session = loadSession(); loaded = true; }
        return session;
    }

    void updateSession(const Session& s) {
        std::scoped_lock lock(mutex);
        session = s;
        ++revision;
    }

    bool isLoggedIn() {
        auto s = snapshot();
        return s.loggedIn && s.cookies.get("MUSIC_U").size() > 0;
    }

    // Build full URL for an API path.
    std::string url(const std::string& path) const {
        if (path.rfind("http://", 0) == 0 || path.rfind("https://", 0) == 0) return path;
        return base + (path.empty() || path[0] != '/' ? "/" : "") + path;
    }
};

NeteaseMusicProvider::NeteaseMusicProvider(std::string baseUrl) {
    while (!baseUrl.empty() && baseUrl.back() == '/') baseUrl.pop_back();
    if (baseUrl.empty()) baseUrl = kDefaultBase;
    if (baseUrl.find('?') != std::string::npos) throw std::runtime_error("服务地址无效");
    auto lower = baseUrl;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    bool local = lower.rfind("http://127.0.0.1", 0) == 0 || lower.rfind("http://localhost", 0) == 0 ||
                 lower.rfind("http://[::1]", 0) == 0;
    if (lower.rfind("https://", 0) != 0 && !local) throw std::runtime_error("服务地址必须使用 HTTPS");
    state_ = std::make_shared<State>(std::move(baseUrl));
}

NeteaseMusicProvider::~NeteaseMusicProvider() = default;

namespace {

netease::HttpResponse apiGet(const NeteaseMusicProvider::State& st, const Session& s,
                             const std::string& path, size_t maxBody = 8u << 20) {
    if (st.stop.load()) throw std::runtime_error("请求已取消");
    netease::HttpRequest req;
    req.method = "GET";
    req.url = st.url(path);
    req.headers = {{"User-Agent", kUserAgent}, {"Referer", "https://music.163.com/"}, {"Accept", "application/json"}};
    req.cookie = s.cookies.header();
    auto r = netease::httpRequest(st.stop, req, maxBody);
    if (r.status == 301 || r.status == 302 || r.status == 303 || r.status == 307 || r.status == 308)
        throw std::runtime_error("服务返回重定向");
    if (r.status < 200 || r.status >= 300) throw std::runtime_error("音乐服务返回 HTTP " + std::to_string(r.status));
    return r;
}

Json apiJson(const NeteaseMusicProvider::State& st, const Session& s, const std::string& path,
             size_t maxBody = 8u << 20) {
    auto r = apiGet(st, s, path, maxBody);
    return netease::parseJson(r.body);
}

namespace {
std::string randomToken(std::size_t n, bool hexOnly) {
    static constexpr char hex[] = "0123456789abcdef";
    static constexpr char alnum[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    static thread_local std::mt19937_64 rng([] {
        std::random_device rd;
        std::seed_seq seq{rd(), rd(), rd(), rd(), rd(), rd(), rd(), rd()};
        return std::mt19937_64(seq);
    }());
    std::string out; out.reserve(n);
    for (std::size_t i = 0; i < n; ++i) out += (hexOnly ? hex : alnum)[rng() % (hexOnly ? 16 : 36)];
    return out;
}
bool hasCookie(const std::string& header, std::string_view name) {
    std::size_t pos = 0;
    while (pos < header.size()) {
        auto semi = header.find(';', pos);
        if (semi == std::string::npos) semi = header.size();
        auto part = std::string_view(header).substr(pos, semi - pos);
        while (!part.empty() && part.front() == ' ') part.remove_prefix(1);
        if (part.size() > name.size() && part.compare(0, name.size(), name) == 0 && part[name.size()] == '=') return true;
        pos = semi + 1;
    }
    return false;
}
// Non-auth client cookies that the web/third-party clients send with weapi
// writes. They are appended only when the session does not already carry them;
// MUSIC_U/__csrf keep their stored values.
std::string requestCookieHeader(const Session& s) {
    static const std::string defaults = [] {
        const auto nuid = randomToken(32, true);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        return "os=pc; appver=2.9.7; osver=Microsoft-Windows-10-Professional-build-19045-64bit; channel=netease; deviceId=" +
               randomToken(32, true) + "; __remember_me=true; ntes_kaola_ad=1; _ntes_nuid=" + nuid +
               "; _ntes_nnid=" + nuid + "," + std::to_string(ms) + "; WNMCID=" + randomToken(6, false) + "." +
               std::to_string(ms) + ".01.0; WEVNSM=1.0.0; NMTID=00O" + randomToken(19, false);
    }();
    std::string header = s.cookies.header();
    std::size_t pos = 0;
    while (pos < defaults.size()) {
        auto semi = defaults.find(';', pos);
        if (semi == std::string::npos) semi = defaults.size();
        auto part = defaults.substr(pos, semi - pos);
        while (!part.empty() && part.front() == ' ') part.erase(part.begin());
        auto eq = part.find('=');
        if (eq != std::string::npos && !hasCookie(header, part.substr(0, eq))) {
            if (!header.empty()) header += "; ";
            header += part;
        }
        pos = semi + 1;
    }
    return header;
}
} // namespace

// POST to a weapi endpoint with the double-AES/RSA payload. Returns the parsed JSON response.
Json weapiPost(const NeteaseMusicProvider::State& st, const Session& s, const std::string& path,
               const std::string& jsonBody, size_t maxBody = 4u << 20) {
    if (st.stop.load()) throw std::runtime_error("请求已取消");
    auto payload = netease::weapiEncrypt(jsonBody, s.cookies.get("__csrf"));
    netease::HttpRequest req;
    req.method = "POST";
    req.url = st.url(path);
    req.body = "params=" + payload.params + "&encSecKey=" + payload.encSecKey;
    req.headers = {{"User-Agent", kUserAgent}, {"Referer", "https://music.163.com/"}, {"Content-Type", "application/x-www-form-urlencoded"}};
    req.cookie = requestCookieHeader(s);
    auto r = netease::httpRequest(st.stop, req, maxBody);
    if (r.status < 200 || r.status >= 300) throw std::runtime_error("音乐服务返回 HTTP " + std::to_string(r.status));
    if (r.body.empty()) throw std::runtime_error("服务未返回结果");
    return netease::parseJson(r.body);
}
std::string csrfToken(const Session& s) { return s.cookies.get("__csrf"); }

void checkCode(const Json& root, const char* what) {
    auto code = netease::getInt(root, {L"code"}, 200);
    if (code != 200) {
        auto msg = netease::getString(root, {L"message", L"msg"});
        throw std::runtime_error(msg.empty() ? std::string(what) + "失败" : msg);
    }
}

void requireLogin(const Session& s) {
    if (!s.loggedIn || s.cookies.get("MUSIC_U").empty() || s.profile.id.empty())
        throw std::runtime_error("请先登录网易云音乐");
}

std::string requireId(const std::string& id) {
    if (!validId(id)) throw std::runtime_error("无效的标识");
    return id;
}

} // namespace

Account NeteaseMusicProvider::account() const {
    Apartment apartment;
    auto s = state_->snapshot();
    if (!s.loggedIn) return {};
    if (!s.cookies.empty()) {
        try {
            auto root = apiJson(*state_, s, "/api/w/nuser/account/get");
            auto profile = netease::child(root, L"profile");
            if (!profile) {
                // Cookie expired: drop logged-in flag (keep cookies out of UI).
                Session cleared = s;
                cleared.loggedIn = false;
                cleared.profile = {};
                state_->updateSession(cleared);
                return {};
            }
            Account a;
            a.id = asciiNumber(profile, {L"userId"});
            a.name = netease::getString(profile, {L"nickname"});
            a.avatar = normalizeUrl(netease::getString(profile, {L"avatarUrl"}));
            return a;
        } catch (const std::exception&) {
            return s.profile;
        }
    }
    return s.profile;
}

Account NeteaseMusicProvider::refreshAccountProfile() const {
    auto a = account();
    if (!a.id.empty()) {
        auto s = state_->snapshot();
        s.profile = a;
        if (s.loggedIn) saveSession(s);
        state_->updateSession(s);
    }
    return a;
}

Login NeteaseMusicProvider::beginLogin() {
    Apartment apartment;
    auto st = state_;
    {
        std::scoped_lock lock(st->mutex);
        st->loginKey.clear();
        st->loginUrl.clear();
        ++st->revision;
    }
    Session s = st->snapshot();
    auto root = apiJson(*st, s, "/api/login/qrcode/unikey?type=1", 64 * 1024);
    auto key = netease::getString(root, {L"unikey"});
    if (netease::getInt(root, {L"code"}, 0) != 200 || key.empty())
        throw std::runtime_error("获取登录二维码失败");
    std::string url = "https://music.163.com/login?codekey=" + urlEncode(key);
    auto png = netease::qrPng(url, 240);
    {
        std::scoped_lock lock(st->mutex);
        st->loginKey = key;
        st->loginUrl = url;
        st->loginDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(180);
    }
    if (png.empty()) throw std::runtime_error("生成登录二维码失败");
    Login out;
    out.png = std::move(png);
    out.status = "请用网易云音乐 App 扫码登录";
    return out;
}

Login NeteaseMusicProvider::pollLogin() {
    Apartment apartment;
    auto st = state_;
    std::string key;
    std::chrono::steady_clock::time_point deadline;
    {
        std::scoped_lock lock(st->mutex);
        key = st->loginKey;
        deadline = st->loginDeadline;
    }
    if (key.empty() || std::chrono::steady_clock::now() >= deadline) {
        Login out;
        out.status = "二维码已过期，请刷新";
        out.expired = true;
        return out;
    }
    Session current = st->snapshot();
    netease::HttpRequest req;
    req.method = "GET";
    req.url = st->url("/api/login/qrcode/client/login?type=1&key=" + urlEncode(key) + "&t=" + std::to_string(nowSeconds() * 1000));
    req.headers = {{"User-Agent", kUserAgent}, {"Referer", "https://music.163.com/"}, {"Accept", "application/json"}};
    req.cookie = current.cookies.header();
    auto r = netease::httpRequest(st->stop, req, 64 * 1024);
    if (r.status < 200 || r.status >= 300) throw std::runtime_error("登录状态查询失败");
    auto root = netease::parseJson(r.body);
    auto code = netease::getInt(root, {L"code"}, 0);
    Login out;
    if (code == 801) { out.status = "请用网易云音乐 App 扫码"; return out; }
    if (code == 802) { out.status = "已扫码，请在手机上确认"; return out; }
    if (code == 800) {
        {
            std::scoped_lock lock(st->mutex);
            st->loginKey.clear();
        }
        out.status = "二维码已过期，请刷新";
        out.expired = true;
        return out;
    }
    if (code != 803) {
        throw std::runtime_error(netease::getString(root, {L"message"}).empty()
                                     ? "登录失败，请刷新二维码后重试"
                                     : netease::getString(root, {L"message"}));
    }
    // Success: cookies come from Set-Cookie headers.
    current.cookies = {};
    for (const auto& c : r.setCookies) current.cookies.addFromResponse(c);
    // Some responses also carry cookies via the JSON "cookie" field (name=value;...).
    auto cookieText = netease::getString(root, {L"cookie"});
    {
        size_t pos = 0;
        while (pos < cookieText.size()) {
            auto semi = cookieText.find(';', pos);
            if (semi == std::string::npos) semi = cookieText.size();
            auto part = text::trim(std::string_view(cookieText).substr(pos, semi - pos));
            auto eq = part.find('=');
            if (eq != std::string::npos && eq > 0) current.cookies.set(part.substr(0, eq), part.substr(eq + 1));
            pos = semi + 1;
        }
    }
    auto profile = netease::child(root, L"profile");
    current.loggedIn = true;
    if (profile) {
        current.profile.id = asciiNumber(profile, {L"userId"});
        current.profile.name = netease::getString(profile, {L"nickname"});
        current.profile.avatar = normalizeUrl(netease::getString(profile, {L"avatarUrl"}));
    }
    if (current.profile.id.empty()) {
        // Fetch account details to confirm the session and populate profile.
        try {
            auto info = apiJson(*st, current, "/api/w/nuser/account/get");
            if (auto p = netease::child(info, L"profile")) {
                current.profile.id = asciiNumber(p, {L"userId"});
                current.profile.name = netease::getString(p, {L"nickname"});
                current.profile.avatar = normalizeUrl(netease::getString(p, {L"avatarUrl"}));
            }
        } catch (...) {}
    }
    if (current.cookies.empty() || current.profile.id.empty()) {
        throw std::runtime_error("登录未完成，请重试");
    }
    {
        std::scoped_lock lock(st->mutex);
        st->loginKey.clear();
        ++st->revision;
    }
    st->updateSession(current);
    saveSession(current);
    out.done = true;
    out.status = "登录成功";
    return out;
}

void NeteaseMusicProvider::cancelLogin() {
    std::scoped_lock lock(state_->mutex);
    state_->loginKey.clear();
    state_->loginUrl.clear();
    ++state_->revision;
}

void NeteaseMusicProvider::cancelPending() noexcept { state_->stop.store(true); }

void NeteaseMusicProvider::logout() {
    state_->invalidatePlaylistCache();
    std::scoped_lock lock(state_->mutex);
    state_->session = {};
    state_->loaded = true;
    state_->loginKey.clear();
    ++state_->revision;
    if (!CredDeleteW(kStored, CRED_TYPE_GENERIC, 0) && GetLastError() != ERROR_NOT_FOUND)
        throw std::runtime_error("本次会话已退出，但无法删除 Windows 中保存的登录，请稍后重试");
}

// ---------------- Catalogue / home ----------------

std::vector<Track> NeteaseMusicProvider::search(const std::string& query) const {
    Apartment apartment;
    auto q = text::trim(query);
    if (q.empty()) return {};
    auto s = state_->snapshot();
    auto root = apiJson(*state_, s, "/api/search/get?s=" + urlEncode(q) + "&type=1&limit=30&offset=0");
    auto result = netease::child(root, L"result");
    if (!result) throw std::runtime_error("搜索服务未返回结果");
    return parseTrackArray(netease::array(result, L"songs"));
}

std::vector<Playlist> NeteaseMusicProvider::searchAlbums(const std::string& query) const {
    Apartment apartment;
    auto q = text::trim(query);
    if (q.empty()) return {};
    auto s = state_->snapshot();
    auto root = apiJson(*state_, s, "/api/search/get?s=" + urlEncode(q) + "&type=10&limit=24&offset=0");
    auto result = netease::child(root, L"result");
    if (!result) throw std::runtime_error("搜索服务未返回结果");
    auto items = parsePlaylistArray(netease::array(result, L"albums"));
    for (auto& a : items) a.discovered = true;
    return items;
}

std::vector<Playlist> NeteaseMusicProvider::searchArtists(const std::string& query) const {
    Apartment apartment;
    auto q = text::trim(query);
    if (q.empty()) return {};
    auto s = state_->snapshot();
    auto root = apiJson(*state_, s, "/api/search/get?s=" + urlEncode(q) + "&type=100&limit=24&offset=0");
    auto result = netease::child(root, L"result");
    if (!result) throw std::runtime_error("搜索服务未返回结果");
    auto rows = netease::array(result, L"artists");
    std::vector<Playlist> out;
    if (!rows) return out;
    for (uint32_t i = 0; i < rows.Size(); ++i) {
        auto v = rows.GetAt(i);
        if (v.ValueType() != JsonValueType::Object) continue;
        auto obj = (v.GetObject)();
        Playlist p;
        p.id = asciiNumber(obj, {L"id"});
        p.title = netease::getString(obj, {L"name"});
        p.cover = coverUrl(obj, {L"picUrl", L"img1v1Url"});
        p.count = int(std::clamp<std::int64_t>(netease::getInt(obj, {L"albumSize"}, 0), 0, 1000000));
        p.creator = netease::getString(obj, {L"alias"}); // unused; artist has no creator
        if (!p.id.empty() && !p.title.empty()) out.push_back(std::move(p));
    }
    return out;
}

std::vector<Playlist> NeteaseMusicProvider::charts() const {
    Apartment apartment;
    auto s = state_->snapshot();
    auto root = apiJson(*state_, s, "/api/toplist");
    checkCode(root, "获取排行榜");
    auto rows = netease::array(root, L"list");
    std::vector<Playlist> out;
    if (!rows) return out;
    for (uint32_t i = 0; i < rows.Size(); ++i) {
        auto v = rows.GetAt(i);
        if (v.ValueType() != JsonValueType::Object) continue;
        auto obj = (v.GetObject)();
        Playlist p;
        p.id = asciiNumber(obj, {L"id"});
        p.title = netease::getString(obj, {L"name"});
        p.cover = coverUrl(obj, {L"coverImgUrl", L"coverImageUrl"});
        p.creator = netease::getString(obj, {L"updateFrequency"});
        p.description = netease::getString(obj, {L"description"});
        p.count = int(std::clamp<std::int64_t>(netease::getInt(obj, {L"trackCount"}, 0), 0, 1000000));
        if (!p.id.empty() && !p.title.empty()) out.push_back(std::move(p));
    }
    return out;
}

std::vector<Playlist> NeteaseMusicProvider::discoverPlaylists() const {
    Apartment apartment;
    auto s = state_->snapshot();
    auto root = apiJson(*state_, s, "/api/personalized/playlist?limit=12");
    checkCode(root, "获取推荐歌单");
    auto items = parsePlaylistArray(netease::array(root, L"result"));
    for (auto& p : items) p.discovered = true;
    return items;
}

std::vector<Track> NeteaseMusicProvider::recommend() const {
    Apartment apartment;
    auto s = state_->snapshot();
    if (s.loggedIn && !s.cookies.get("MUSIC_U").empty()) {
        try {
            auto root = apiJson(*state_, s, "/api/v1/discovery/recommend/songs");
            checkCode(root, "获取每日推荐");
            auto data = netease::child(root, L"data");
            auto list = parseTrackArray(data ? netease::array(data, L"dailySongs") : netease::array(root, L"recommend"));
            if (!list.empty()) return list;
        } catch (const std::exception&) {
            // Fall through to public recommendation endpoints.
        }
    }
    // Round 4: the endpoint above was already attempted for both logged-in
    // and anonymous sessions, so do not send the exact same request twice.
    // Try the public "personalized/newsong" (new songs) endpoint as a cold-start home feed.
    try {
        auto root = apiJson(*state_, s, "/api/personalized/newsong?limit=20");
        checkCode(root, "获取推荐歌曲");
        auto rows = netease::array(root, L"result");
        std::vector<Track> out;
        if (rows) for (uint32_t i = 0; i < rows.Size(); ++i) {
            auto v = rows.GetAt(i);
            if (v.ValueType() != JsonValueType::Object) continue;
            auto obj = (v.GetObject)();
            auto song = netease::child(obj, L"song");
            auto t = parseTrackObject(song ? song : obj);
            if (!t.id.empty() && !t.title.empty()) out.push_back(std::move(t));
        }
        if (!out.empty()) return out;
    } catch (const std::exception&) {}
    // Last resort: top chart tracks from the first chart entry.
    try {
        auto list = charts();
        if (!list.empty()) return chartTracks(list.front().id);
    } catch (const std::exception&) {}
    return {};
}

std::string NeteaseMusicProvider::playUrl(const Track& track) const {
    return playStream(track, "standard").url;
}

std::vector<Track> NeteaseMusicProvider::chartTracks(const std::string& id) const {
    Apartment apartment;
    auto sid = requireId(id);
    auto s = state_->snapshot();
    // Chart/playlist details share the v6 playlist endpoint; n=1000 asks for the full list.
    auto root = apiJson(*state_, s, "/api/v6/playlist/detail?id=" + urlEncode(sid) + "&n=1000&s=0", 16u << 20);
    checkCode(root, "获取榜单歌曲");
    auto playlist = netease::child(root, L"playlist");
    if (!playlist) return {};
    auto tracks = parseTrackArray(netease::array(playlist, L"tracks"));
    // If trackCount exceeds the returned page, ask for the rest.
    auto total = netease::getInt(playlist, {L"trackCount"}, 0);
    if (total > std::int64_t(tracks.size())) {
        // The v6 endpoint doesn't support offset; use /api/playlist/track/all if available.
        try {
            auto full = apiJson(*state_, s, "/api/playlist/track/all?id=" + urlEncode(sid) + "&limit=1000&offset=0", 16u << 20);
            if (netease::getInt(full, {L"code"}, 200) == 200) {
                auto songs = parseTrackArray(netease::array(full, L"songs"));
                if (!songs.empty()) return songs;
            }
        } catch (...) {}
    }
    return tracks;
}

std::vector<Track> NeteaseMusicProvider::playlistTracks(const Playlist& playlist) const {
    return chartTracks(playlist.id);
}

CatalogDetail NeteaseMusicProvider::albumDetail(const std::string& id) const {
    Apartment apartment;
    auto aid = requireId(id);
    auto s = state_->snapshot();
    auto root = apiJson(*state_, s, "/api/album/" + urlEncode(aid));
    checkCode(root, "获取专辑详情");
    auto album = netease::child(root, L"album");
    CatalogDetail detail;
    if (!album) return detail;
    detail.info.id = asciiNumber(album, {L"id"});
    detail.info.title = netease::getString(album, {L"name"});
    detail.info.cover = coverUrl(album, {L"picUrl", L"blurbPicUrl"});
    detail.info.description = netease::getString(album, {L"description"});
    detail.info.creator = netease::getString(netease::child(album, L"artist"), {L"name"});
    detail.info.count = int(netease::getInt(album, {L"size"}, 0));
    detail.tracks = parseTrackArray(netease::array(album, L"songs"));
    return detail;
}

CatalogDetail NeteaseMusicProvider::artistDetail(const std::string& id) const {
    Apartment apartment;
    auto aid = requireId(id);
    auto s = state_->snapshot();
    auto root = apiJson(*state_, s, "/api/artist/" + urlEncode(aid));
    checkCode(root, "获取歌手详情");
    auto artist = netease::child(root, L"artist");
    CatalogDetail detail;
    if (!artist) return detail;
    detail.info.id = asciiNumber(artist, {L"id"});
    detail.info.title = netease::getString(artist, {L"name"});
    detail.info.cover = coverUrl(artist, {L"picUrl", L"img1v1Url"});
    detail.info.description = netease::getString(artist, {L"briefDesc"});
    detail.info.count = int(netease::getInt(artist, {L"musicSize"}, 0));
    detail.tracks = parseTrackArray(netease::array(root, L"hotSongs"));
    return detail;
}

std::vector<Playlist> NeteaseMusicProvider::artistAlbums(const std::string& id) const {
    Apartment apartment;
    auto aid = requireId(id);
    auto s = state_->snapshot();
    auto root = apiJson(*state_, s, "/api/artist/albums/" + urlEncode(aid) + "?limit=50&offset=0", 16u << 20);
    checkCode(root, "获取歌手专辑");
    auto items = parsePlaylistArray(netease::array(root, L"hotAlbums"));
    if (items.empty()) items = parsePlaylistArray(netease::array(root, L"albums"));
    for (auto& p : items) p.discovered = true;
    return items;
}

std::vector<Track> NeteaseMusicProvider::personalFM() const {
    Apartment apartment;
    auto s = state_->snapshot();
    auto root = apiJson(*state_, s, "/api/v1/radio/get");
    checkCode(root, "获取私人漫游");
    // Without login the endpoint may still return generic tracks; return what is available.
    return parseTrackArray(netease::array(root, L"data"));
}

std::vector<Track> NeteaseMusicProvider::purchasedSongs() const {
    return {}; // 网易云音乐无同类"已购音乐"公开接口；保留空实现，UI 不展示该页面。
}

std::vector<Playlist> NeteaseMusicProvider::purchasedAlbums() const {
    return {};
}

// ---------------- Library (requires login) ----------------

std::vector<Track> NeteaseMusicProvider::liked() const {
    Apartment apartment;
    auto s = state_->snapshot();
    requireLogin(s);
    // 1) Like list ids then song detail in batches.
    auto root = apiJson(*state_, s, "/api/song/like/get?uid=" + urlEncode(s.profile.id));
    checkCode(root, "读取喜欢列表");
    auto ids = netease::array(root, L"ids");
    if (!ids || ids.Size() == 0) return {};
    std::string idList = "[";
    for (uint32_t i = 0; i < ids.Size(); ++i) {
        auto v = ids.GetAt(i);
        std::string id;
        if (v.ValueType() == JsonValueType::Number) {
            char b[32]; std::snprintf(b, sizeof(b), "%.0f", v.GetNumber()); id = b;
        } else id = netease::jsonToString(v);
        if (!validNumericId(id)) continue;
        if (idList.size() > 1) idList += ',';
        idList += id;
    }
    idList += ']';
    if (idList.size() <= 2) return {};
    // Fetch details in chunks to keep URLs bounded.
    std::vector<Track> out;
    // Parametrized chunk size: 200 ids per request.
    auto idsJson = idList.substr(1, idList.size() - 2);
    size_t pos = 0;
    while (pos < idsJson.size()) {
        size_t end = pos, count = 0;
        while (end < idsJson.size() && count < 200) {
            auto comma = idsJson.find(',', end);
            if (comma == std::string::npos) { end = idsJson.size(); ++count; break; }
            end = comma + 1; ++count;
        }
        std::string chunk = idsJson.substr(pos, end - pos);
        if (!chunk.empty() && chunk.back() == ',') chunk.pop_back();
        auto detail = apiJson(*state_, s, "/api/song/detail?ids=%5B" + chunk + "%5D", 16u << 20);
        auto songs = parseTrackArray(netease::array(detail, L"songs"));
        for (auto& t : songs) out.push_back(std::move(t));
        pos = end;
    }
    return out;
}

void NeteaseMusicProvider::setLiked(const Track& track, bool liked) const {
    Apartment apartment;
    auto s = state_->snapshot();
    requireLogin(s);
    if (!validNumericId(track.id)) throw std::runtime_error("歌曲标识无效");
    // The weapi transport lives under /weapi/ (other weapi writes, e.g. playlist
    // creation, already use that prefix). Keep the documented radio/like query
    // parameters alongside the encrypted body.
    const std::string likeValue = liked ? "true" : "false";
    const std::string path = "/weapi/radio/like?alg=itembased&trackId=" + track.id + "&like=" + likeValue + "&time=3";
    const std::string body = "{\"alg\":\"itembased\",\"trackId\":" + track.id + ",\"like\":" + likeValue +
        ",\"time\":\"3\",\"csrf_token\":" + jsonString(csrfToken(s)) + "}";
    // NetEase intermittently refuses like writes with -460 (risk control) or
    // 405 (too frequent). The write is idempotent for a fixed like value, so
    // retry with backoff before reporting failure.
    bool ok = false;
    int code = 0;
    std::string message;
    for (int attempt = 0; attempt < 3 && !ok; ++attempt) {
        Json root;
        try {
            std::scoped_lock lock(state_->writeMutex);
            root = weapiPost(*state_, s, path, body);
        } catch (const std::exception& e) {
            message = e.what();
            const std::string fault = message;
            if (attempt == 2 || fault.find("取消") != std::string::npos || fault.find("登录") != std::string::npos)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(attempt == 0 ? 700 : 2800));
            continue;
        }
        code = netease::getInt(root, {L"code"}, 200);
        if (code == 200) { ok = true; break; }
        const auto serverMessage = netease::getString(root, {L"message", L"msg"});
        if (!serverMessage.empty()) message = serverMessage;
        diag::log("like_refused", code, attempt);
        const bool retryable = code == -460 || code == 460 || code == 405;
        if (!retryable || attempt == 2) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(attempt == 0 ? 700 : 2800));
    }
    if (ok) { diag::log("like_ok", code); return; }
    if (code != 0 && code != 200) {
        throw std::runtime_error("网易云拒绝收藏操作(code=" + std::to_string(code) +
                                 (message.empty() ? std::string() : "): " + message));
    }
    throw std::runtime_error(message.empty() ? "收藏操作未确认" : message);
}

// A3: one request to /api/user/playlist yields both created (owned) and saved (subscribed/other)
// lists. Cached briefly so the paired createdPlaylists()/savedPlaylists() calls from the UI do
// not fetch and parse the same 1000-entry payload twice. Write operations invalidate the cache.
std::vector<Playlist> NeteaseMusicProvider::createdPlaylists() const {
    Apartment apartment;
    auto s = state_->snapshot();
    requireLogin(s);
    {
        std::scoped_lock lock(state_->playlistCacheMutex);
        const auto& c = state_->playlistCache;
        if (c.valid && c.uid == s.profile.id && std::chrono::steady_clock::now() - c.at < std::chrono::seconds(5))
            return c.created;
    }
    auto root = apiJson(*state_, s, "/api/user/playlist?uid=" + urlEncode(s.profile.id) + "&limit=1000&offset=0", 16u << 20);
    checkCode(root, "读取歌单");
    auto rows = netease::array(root, L"playlist");
    std::vector<Playlist> created, saved;
    if (rows) {
        for (uint32_t i = 0; i < rows.Size(); ++i) {
            auto v = rows.GetAt(i);
            if (v.ValueType() != JsonValueType::Object) continue;
            auto obj = (v.GetObject)();
            auto p = parsePlaylistObject(obj);
            if (p.id.empty() || p.title.empty()) continue;
            auto userId = asciiNumber(netease::child(obj, L"creator"), {L"userId"});
            auto subscribed = netease::getBool(obj, L"subscribed", false);
            if (userId == s.profile.id) { p.owned = true; created.push_back(p); }
            if (userId != s.profile.id || subscribed) { p.discovered = false; saved.push_back(std::move(p)); }
        }
    }
    {
        std::scoped_lock lock(state_->playlistCacheMutex);
        state_->playlistCache = {true, s.profile.id, std::chrono::steady_clock::now(), created, saved};
    }
    return created;
}
std::vector<Playlist> NeteaseMusicProvider::savedPlaylists() const {
    Apartment apartment;
    auto s = state_->snapshot();
    requireLogin(s);
    {
        std::scoped_lock lock(state_->playlistCacheMutex);
        const auto& c = state_->playlistCache;
        if (c.valid && c.uid == s.profile.id && std::chrono::steady_clock::now() - c.at < std::chrono::seconds(5))
            return c.saved;
    }
    auto root = apiJson(*state_, s, "/api/user/playlist?uid=" + urlEncode(s.profile.id) + "&limit=1000&offset=0", 16u << 20);
    checkCode(root, "读取收藏歌单");
    auto rows = netease::array(root, L"playlist");
    std::vector<Playlist> created, saved;
    if (rows) {
        for (uint32_t i = 0; i < rows.Size(); ++i) {
            auto v = rows.GetAt(i);
            if (v.ValueType() != JsonValueType::Object) continue;
            auto obj = (v.GetObject)();
            auto p = parsePlaylistObject(obj);
            if (p.id.empty() || p.title.empty()) continue;
            auto userId = asciiNumber(netease::child(obj, L"creator"), {L"userId"});
            auto subscribed = netease::getBool(obj, L"subscribed", false);
            if (userId == s.profile.id) { p.owned = true; created.push_back(p); }
            if (userId != s.profile.id || subscribed) { p.discovered = false; saved.push_back(std::move(p)); }
        }
    }
    {
        std::scoped_lock lock(state_->playlistCacheMutex);
        state_->playlistCache = {true, s.profile.id, std::chrono::steady_clock::now(), created, saved};
    }
    return saved;
}
Playlist NeteaseMusicProvider::createPlaylist(const std::string& title) const {
    Apartment apartment;
    auto s = state_->snapshot();
    requireLogin(s);
    state_->invalidatePlaylistCache();
    auto name = text::trim(title);
    if (name.empty() || name.size() > 240) throw std::runtime_error("歌单名称无效");
    std::scoped_lock lock(state_->writeMutex);
    auto root = weapiPost(*state_, s, "/weapi/playlist/create",
        "{\"name\":" + jsonString(name) + ",\"privacy\":0,\"type\":\"NORMAL\",\"csrf_token\":" + jsonString(csrfToken(s)) + "}");
    auto code = netease::getInt(root, {L"code"}, 0);
    if (code != 200) {
        auto msg = netease::getString(root, {L"message", L"msg"});
        throw std::runtime_error("创建歌单未确认(code=" + std::to_string(code) + " " + msg + ")");
    }
    auto playlist = netease::child(root, L"playlist");
    auto created = parsePlaylistObject(playlist ? playlist : root);
    if (created.id.empty()) throw std::runtime_error("创建歌单未返回结果");
    created.owned = true;
    return created;
}

void NeteaseMusicProvider::renamePlaylist(const Playlist& playlist, const std::string& title) const {
    Apartment apartment;
    auto s = state_->snapshot();
    requireLogin(s);
    state_->invalidatePlaylistCache();
    if (!playlist.owned || !validNumericId(playlist.id)) throw std::runtime_error("只能编辑自己创建的歌单");
    auto name = text::trim(title);
    if (name.empty() || name.size() > 240) throw std::runtime_error("歌单名称无效");
    std::scoped_lock lock(state_->writeMutex);
    auto root = weapiPost(*state_, s, "/weapi/playlist/update/name",
        "{\"id\":" + playlist.id + ",\"name\":" + jsonString(name) + ",\"csrf_token\":" + jsonString(csrfToken(s)) + "}");
    if (netease::getInt(root, {L"code"}, 200) != 200) throw std::runtime_error("重命名歌单未确认");
}

void NeteaseMusicProvider::deletePlaylist(const Playlist& playlist) const {
    Apartment apartment;
    auto s = state_->snapshot();
    requireLogin(s);
    state_->invalidatePlaylistCache();
    if (!playlist.owned || !validNumericId(playlist.id)) throw std::runtime_error("只能删除自己创建的歌单");
    std::scoped_lock lock(state_->writeMutex);
    auto root = weapiPost(*state_, s, "/weapi/playlist/remove",
        "{\"ids\":\"[" + playlist.id + "]\",\"csrf_token\":" + jsonString(csrfToken(s)) + "}");
    if (netease::getInt(root, {L"code"}, 200) != 200) throw std::runtime_error("删除歌单未确认");
}

void NeteaseMusicProvider::addToPlaylist(const Playlist& playlist, const std::vector<Track>& tracks) const {
    Apartment apartment;
    auto s = state_->snapshot();
    requireLogin(s);
    state_->invalidatePlaylistCache();
    if (!playlist.owned || !validNumericId(playlist.id) || tracks.empty()) throw std::runtime_error("歌单操作无效");
    std::string ids;
    for (const auto& t : tracks) {
        if (!validNumericId(t.id)) continue;
        if (!ids.empty()) ids += ',';
        ids += t.id;
    }
    if (ids.empty()) throw std::runtime_error("没有可添加的歌曲");
    std::scoped_lock lock(state_->writeMutex);
    std::string trackIds = "[";
    for (const auto& t : tracks) {
        if (!validNumericId(t.id)) continue;
        if (trackIds.size() > 1) trackIds += ',';
        trackIds += t.id;
    }
    trackIds += "]";
    auto root = weapiPost(*state_, s, "/weapi/playlist/manipulate/tracks",
        "{\"op\":\"add\",\"pid\":" + playlist.id + ",\"trackIds\":" + jsonString(trackIds) +
        ",\"imme\":\"true\",\"csrf_token\":" + jsonString(csrfToken(s)) + "}");
    if (netease::getInt(root, {L"code"}, 200) != 200) throw std::runtime_error("添加歌曲未确认");
}

void NeteaseMusicProvider::removeFromPlaylist(const Playlist& playlist, const std::vector<Track>& tracks) const {
    Apartment apartment;
    auto s = state_->snapshot();
    requireLogin(s);
    state_->invalidatePlaylistCache();
    if (!playlist.owned || !validNumericId(playlist.id) || tracks.empty()) throw std::runtime_error("歌单操作无效");
    std::string ids;
    for (const auto& t : tracks) {
        if (!validNumericId(t.id)) continue;
        if (!ids.empty()) ids += ',';
        ids += t.id;
    }
    if (ids.empty()) throw std::runtime_error("没有可移除的歌曲");
    std::scoped_lock lock(state_->writeMutex);
    std::string trackIds = "[";
    for (const auto& t : tracks) {
        if (!validNumericId(t.id)) continue;
        if (trackIds.size() > 1) trackIds += ',';
        trackIds += t.id;
    }
    trackIds += "]";
    auto root = weapiPost(*state_, s, "/weapi/playlist/manipulate/tracks",
        "{\"op\":\"del\",\"pid\":" + playlist.id + ",\"trackIds\":" + jsonString(trackIds) +
        ",\"imme\":\"true\",\"csrf_token\":" + jsonString(csrfToken(s)) + "}");
    if (netease::getInt(root, {L"code"}, 200) != 200) throw std::runtime_error("移除歌曲未确认");
}

void NeteaseMusicProvider::unfavoritePlaylist(const Playlist& playlist) const {
    Apartment apartment;
    auto s = state_->snapshot();
    requireLogin(s);
    state_->invalidatePlaylistCache();
    if (!validNumericId(playlist.id)) throw std::runtime_error("歌单标识无效");
    std::scoped_lock lock(state_->writeMutex);
    auto root = weapiPost(*state_, s, "/weapi/playlist/unsubscribe",
        "{\"id\":" + playlist.id + ",\"csrf_token\":" + jsonString(csrfToken(s)) + "}");
    if (netease::getInt(root, {L"code"}, 200) != 200) throw std::runtime_error("取消收藏未确认");
}

// ---------------- Comments ----------------

CommentPage NeteaseMusicProvider::comments(const Track& track, const std::string& cursor) const {
    Apartment apartment;
    auto s = state_->snapshot();
    std::string resource = "R_SO_4_" + requireId(track.songId.empty() ? track.id : track.songId);
    int offset = 0;
    if (!cursor.empty()) {
        // Cursor is opaque: "offset:<n>".
        if (cursor.rfind("offset:", 0) == 0) {
            try { offset = std::stoi(cursor.substr(7)); } catch (...) { throw std::runtime_error("评论分页信息已失效"); }
        }
        if (offset < 0 || offset > 1000000) throw std::runtime_error("评论分页信息已失效");
    }
    auto root = apiJson(*state_, s, "/api/v1/resource/comments/" + urlEncode(resource) + "?limit=20&offset=" + std::to_string(offset));
    checkCode(root, "获取评论");
    CommentPage page;
    page.hot = parseComments(netease::array(root, L"hotComments"));
    page.latest = parseComments(netease::array(root, L"comments"));
    page.total = int(std::clamp<std::int64_t>(netease::getInt(root, {L"total"}, 0), 0, 100000000));
    bool more = netease::getBool(root, L"more", false);
    if (more) page.next = "offset:" + std::to_string(offset + 20);
    return page;
}

// ---------------- Playback / lyric ----------------

PlaybackStream NeteaseMusicProvider::playStream(const Track& track, std::string_view preferred) const {
    Apartment apartment;
    if (!validNumericId(track.id)) throw std::runtime_error("歌曲标识无效");
    auto s = state_->snapshot();
    // Quality tiers: map piano keys to bitrates; the server may downgrade.
    struct Tier { std::string_view key; int br; };
    static constexpr Tier tiers[] = {
        {"standard", 128000}, {"exhigh", 320000}, {"lossless", 999000}, {"hires", 999000},
    };
    std::vector<Tier> order;
    int start = 0;
    for (int i = 0; i < 4; ++i) if (tiers[i].key == preferred) { start = i; break; }
    for (int i = start; i >= 0; --i) order.push_back(tiers[i]);
    bool sawUnavailable = false;
    bool sawServerError = false;
    for (auto& t : order) {
        if (state_->stop.load()) throw PlaybackError(PlaybackErrorKind::UnknownError, "请求已取消");
        Json root;
        try {
            root = apiJson(*state_, s, "/api/song/enhance/player/url?id=" + urlEncode(track.id) + "&ids=%5B" +
                                                urlEncode(track.id) + "%5D&br=" + std::to_string(t.br) + "&encodeType=mp3");
        } catch (const std::exception& e) {
            const std::string msg = e.what();
            const bool serverSide = msg.find("HTTP ") != std::string::npos;
            throw PlaybackError(serverSide ? PlaybackErrorKind::ServerError : PlaybackErrorKind::NetworkError, msg);
        }
        if (netease::getInt(root, {L"code"}, 200) != 200) { sawServerError = true; continue; }
        auto data = netease::array(root, L"data");
        if (!data || data.Size() == 0) continue;
        auto v = data.GetAt(0);
        if (v.ValueType() != JsonValueType::Object) continue;
        auto obj = (v.GetObject)();
        auto url = normalizeUrl(netease::getString(obj, {L"url"}));
        if (url.empty()) {
            const auto dataCode = int(netease::getInt(obj, {L"code"}, 0));
            const auto fee = netease::getInt(obj, {L"fee"}, -1);
            const auto payed = netease::getInt(obj, {L"payed"}, -1);
            const auto kind = netease_fixture::classifyPlaybackData(dataCode, fee, payed, false);
            if (kind == PlaybackErrorKind::VipRestricted)
                throw PlaybackError(kind, kPlaybackVipRestrictedMessage);
            sawUnavailable = true;
            continue;
        }
        auto actualBr = netease::getInt(obj, {L"br"}, 0);
        std::string quality;
        if (actualBr >= 900000) quality = "hires";
        else if (actualBr >= 900000 - 1) quality = "lossless";
        else if (actualBr >= 320000) quality = "exhigh";
        else if (actualBr > 0) quality = "standard";
        else quality = std::string(t.key);
        // Hi-res requires a verified FLAC/24-bit-like stream; the plain API doesn't expose this reliably.
        // Keep the delivered bitrate label as reported by the server (honest), not the requested tier.
        return PlaybackStream{url, quality};
    }
    if (sawUnavailable)
        throw PlaybackError(PlaybackErrorKind::ResourceUnavailable, "当前账号没有为这首歌提供可用的播放地址");
    throw PlaybackError(sawServerError ? PlaybackErrorKind::ServerError : PlaybackErrorKind::UnknownError,
                        "当前账号没有为这首歌提供可用的播放地址");
}

std::string NeteaseMusicProvider::lyric(const Track& track) const {
    Apartment apartment;
    auto sid = requireId(track.songId.empty() ? track.id : track.songId);
    auto s = state_->snapshot();
    auto root = apiJson(*state_, s, "/api/song/lyric?id=" + urlEncode(sid) + "&lv=-1&kv=-1&tv=-1");
    if (netease::getInt(root, {L"code"}, 200) != 200) return {};
    auto text = parseLyricText(root);
    if (text.empty()) {
        auto yrc = parseYrcText(root);
        if (!yrc.empty()) return yrc;
    }
    return text;
}

listensync::AccountSession NeteaseMusicProvider::listenAccountSession() const {
    auto s = state_->snapshot();
    listensync::AccountSession out;
    if (!s.loggedIn || s.cookies.get("MUSIC_U").empty() || s.profile.id.empty()) return out;
    out.accountId = s.profile.id;
    out.cookieHeader = s.cookies.header();
    return out;
}

listensync::ServerData NeteaseMusicProvider::listenServerData() const {
    listensync::ServerData out;
    Apartment apartment;
    auto s = state_->snapshot();
    if (!s.loggedIn || s.cookies.get("MUSIC_U").empty()) {
        out.loggedIn = false;
        out.error = "登录后查看网易云服务端数据";
        return out;
    }
    out.loggedIn = true;
    const auto appendError = [&](const char* label) {
        if (!out.error.empty()) out.error += "；";
        out.error += label;
    };
    const auto codeOk = [](const Json& root) {
        return netease::getInt(root, {L"code"}, 200) == 200;
    };
    const auto toServerSong = [](const Track& t, std::int64_t playTime, int playCount) {
        listensync::ServerSong song;
        song.songId = t.id; song.title = t.title; song.artist = t.artist; song.album = t.album;
        song.cover = t.cover; song.playTime = playTime; song.playCount = playCount;
        return song;
    };
    // 1) 最近播放（/api/play-record/song/list）
    try {
        auto root = weapiPost(*state_, s, "/weapi/play-record/song/list", "{\"limit\":100}", 16u << 20);
        if (!codeOk(root)) throw std::runtime_error("recent code");
        auto data = netease::child(root, L"data");
        out.recentTotal = int(netease::getInt(data, {L"total"}));
        auto list = netease::array(data, L"list");
        if (list) {
            const std::uint32_t n = std::min<std::uint32_t>(30, list.Size());
            for (std::uint32_t i = 0; i < n; ++i) {
                auto item = list.GetObjectAt(i);
                auto obj = netease::child(item, L"data");
                if (!obj) continue;
                auto t = parseTrackObject(obj);
                if (t.id.empty()) continue;
                out.recent.push_back(toServerSong(t, netease::getInt(item, {L"playTime"}), 0));
            }
        }
        out.recentOk = true;
    } catch (...) { appendError("最近播放读取失败"); }
    // 2) 最近一周听歌排行（/api/v1/play/record?uid=&type=1）
    try {
        auto root = apiJson(*state_, s, "/api/v1/play/record?uid=" + urlEncode(s.profile.id) + "&type=1", 16u << 20);
        if (!codeOk(root)) throw std::runtime_error("record code");
        auto week = netease::array(root, L"weekData");
        if (week) {
            const std::uint32_t n = std::min<std::uint32_t>(20, week.Size());
            for (std::uint32_t i = 0; i < n; ++i) {
                auto item = week.GetObjectAt(i);
                auto song = netease::child(item, L"song");
                if (!song) continue;
                auto t = parseTrackObject(song);
                if (t.id.empty()) continue;
                out.weekRanking.push_back(toServerSong(t, 0, int(netease::getInt(item, {L"playCount"}))));
            }
        }
        out.weekRankOk = true;
    } catch (...) { appendError("听歌排行读取失败"); }
    // 3) 今日收听歌曲（/api/content/activity/listen/data/today/song/play/rank）
    try {
        auto root = weapiPost(*state_, s, "/weapi/content/activity/listen/data/today/song/play/rank", "{}", 8u << 20);
        if (!codeOk(root)) throw std::runtime_error("today code");
        auto data = netease::child(root, L"data");
        auto items = netease::array(data, L"songDTOs");
        if (items) {
            const std::uint32_t n = std::min<std::uint32_t>(30, items.Size());
            for (std::uint32_t i = 0; i < n; ++i) {
                auto item = items.GetObjectAt(i);
                listensync::ServerSong song;
                song.songId = std::to_string(netease::getInt(item, {L"songId"}));
                song.title = netease::getString(item, {L"songName"});
                song.cover = netease::getString(item, {L"picUrl"});
                song.playTime = netease::getInt(item, {L"lastPlayTime"});
                auto artists = netease::array(item, L"artists");
                if (artists) {
                    for (std::uint32_t k = 0; k < artists.Size(); ++k) {
                        auto artist = artists.GetObjectAt(k);
                        const auto name = netease::getString(artist, {L"artistName"});
                        if (name.empty()) continue;
                        if (!song.artist.empty()) song.artist += " / ";
                        song.artist += name;
                    }
                }
                if (!song.title.empty()) out.todaySongs.push_back(std::move(song));
            }
        }
        out.todayOk = true;
    } catch (...) { appendError("今日收听读取失败"); }
    // 4) 本周/本月实时收听时长（分钟；realtime/report）
    const auto fetchRealtime = [&](const char* type, bool& okFlag, std::int64_t& minutes, int& days) {
        try {
            auto root = weapiPost(*state_, s, "/weapi/content/activity/listen/data/realtime/report",
                                  std::string("{\"type\":\"") + type + "\"}", 8u << 20);
            if (!codeOk(root)) throw std::runtime_error("realtime code");
            auto data = netease::child(root, L"data");
            auto block = netease::child(data, L"listenTimeDistributionBlock");
            minutes = netease::getInt(block, {L"playDuration"});
            days = int(netease::getInt(block, {L"listenDays"}));
            okFlag = true;
        } catch (...) {
            appendError(std::string(type) == "week" ? "本周听歌时长读取失败" : "本月听歌时长读取失败");
        }
    };
    bool weekOk = false, monthOk = false, totalOk = false;
    int monthDays = 0;
    fetchRealtime("week", weekOk, out.weekMinutes, out.weekListenDays);
    fetchRealtime("month", monthOk, out.monthMinutes, monthDays);
    // 5) 累计听歌时长（秒；listen/data/total）
    try {
        auto root = weapiPost(*state_, s, "/weapi/content/activity/listen/data/total", "{}", 8u << 20);
        if (!codeOk(root)) throw std::runtime_error("total code");
        auto data = netease::child(root, L"data");
        out.totalDurationSeconds = netease::getInt(data, {L"totalDuration"});
        totalOk = true;
    } catch (...) { appendError("累计听歌时长读取失败"); }
    out.ok = out.recentOk || out.weekRankOk || out.todayOk || weekOk || monthOk || totalOk;
    diag::log("listen_server", out.ok ? 1 : 0, out.recent.size() + out.weekRanking.size() + out.todaySongs.size(),
              0);
    return out;
}

// ---------------- Fixture tests ----------------

PlaybackErrorKind netease_fixture::classifyPlaybackData(int dataCode, long long fee, long long payed, bool hasUrl) {
    if (hasUrl) return PlaybackErrorKind::None;
    // Verified against /api/song/enhance/player/url response for a VIP-only song
    // on a non-member session: outer code=200, data[0] code=-110, fee=1, payed=0, url empty.
    if (dataCode == -110 && fee == 1 && (payed == 0 || payed < 0))
        return PlaybackErrorKind::VipRestricted;
    if (dataCode == 404 || dataCode == -110 || dataCode == 200 || dataCode == 0)
        return PlaybackErrorKind::ResourceUnavailable;
    return PlaybackErrorKind::UnknownError;
}

bool netease_fixture::run() {
    try {
        // parseTrackObject on synthetic search-like JSON.
        auto j = netease::parseJson(R"({
            "id": 123456,
            "name": "测试歌曲",
            "duration": 240500,
            "album": {"id": 99, "name": "测试专辑", "picUrl": "http://p1.music.126.net/cover.jpg"},
            "artists": [{"id": 7, "name": "歌手甲"}, {"id": 8, "name": "歌手乙"}]
        })");
        auto t = parseTrackObject(j);
        if (t.id != "123456" || t.title != "测试歌曲" || t.duration != 240 || t.album != "测试专辑" ||
            t.artist != "歌手甲 / 歌手乙" || t.albumMid != "99" || t.artistMid != "7" ||
            t.cover != "https://p1.music.126.net/cover.jpg") {
            return false;
        }
        // Playlist parsing (search playlist style).
        auto pj = netease::parseJson(R"({
            "id": 5566, "name": "歌单", "coverImgUrl": "http://p1.music.126.net/p.jpg",
            "creator": {"nickname": "创建者"}, "trackCount": 12, "description": "描述"
        })");
        auto p = parsePlaylistObject(pj);
        if (p.id != "5566" || p.title != "歌单" || p.count != 12 || p.creator != "创建者" ||
            p.cover != "https://p1.music.126.net/p.jpg") return false;
        // Comments parsing.
        auto cj = netease::parseJson(R"({
            "total": 3, "more": true,
            "hotComments": [{"commentId": 11, "content": "热评", "likedCount": 5, "time": 1700000000000,
                             "user": {"nickname": "甲", "avatarUrl": "http://p1.music.126.net/a.jpg"}}],
            "comments": [{"commentId": 12, "content": "最新", "likedCount": 1, "time": 1700000001000,
                          "user": {"nickname": "乙"}}]
        })");
        auto hot = parseComments(netease::array(cj, L"hotComments"));
        auto latest = parseComments(netease::array(cj, L"comments"));
        if (hot.size() != 1 || hot[0].id != "11" || hot[0].name != "甲" || hot[0].likes != 5 ||
            hot[0].timestamp != 1700000000 || latest.size() != 1 || latest[0].id != "12") return false;
        // Lyric extraction.
        auto lj = netease::parseJson(R"({"lrc":{"lyric":"[00:01.00]你好"}})");
        if (parseLyricText(lj) != "[00:01.00]你好") return false;
        // Session serialization roundtrip is internal; validate JSON helpers.
        auto sj = netease::parseJson(R"({"loggedIn":true,"uid":"42","cookies":"MUSIC_U=abc; uid=42"})");
        if (!netease::getBool(sj, L"loggedIn", false) || netease::getString(sj, {L"uid"}) != "42") return false;
        // QR matrix sanity: login URL encodes to a non-empty square matrix with finder patterns.
        int qsize = 0;
        auto qm = netease::qrMatrix("https://music.163.com/login?codekey=00000000-0000-0000-0000-000000000000", 4, &qsize);
        if (qsize < 21 + 8 || qm.size() != size_t(qsize) * qsize) return false;
        // Top-left finder: 7x7 pattern with dark border, light ring, dark 3x3 center (offset by quiet zone 4).
        auto qat = [&](int x, int y) { return qm[size_t(y) * qsize + x] != 0; };
        if (!qat(4, 4) || qat(5, 5) || !qat(6, 6) || !qat(7, 7) || !qat(10, 4)) return false;
        // Playback error classification: only explicit VIP structure counts as VIP restriction.
        if (netease_fixture::classifyPlaybackData(-110, 1, 0, false) != PlaybackErrorKind::VipRestricted) return false;
        if (netease_fixture::classifyPlaybackData(-110, 1, 1, false) == PlaybackErrorKind::VipRestricted) return false;
        if (netease_fixture::classifyPlaybackData(-110, 8, 0, false) == PlaybackErrorKind::VipRestricted) return false;
        if (netease_fixture::classifyPlaybackData(404, 0, 0, false) == PlaybackErrorKind::VipRestricted) return false;
        if (netease_fixture::classifyPlaybackData(200, 8, 0, false) == PlaybackErrorKind::VipRestricted) return false;
        if (netease_fixture::classifyPlaybackData(200, 1, 0, true) != PlaybackErrorKind::None) return false;
        if (netease_fixture::classifyPlaybackData(-110, 1, 0, true) != PlaybackErrorKind::None) return false;
        return true;
    } catch (...) {
        return false;
    }
}

std::shared_ptr<IMusicProvider> makeMusicProvider(std::string baseUrl) {
    return std::make_shared<NeteaseMusicProvider>(std::move(baseUrl));
}

bool ProviderFixtureTests() { return netease_fixture::run(); }

} // namespace music

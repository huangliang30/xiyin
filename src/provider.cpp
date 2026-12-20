#include "provider.hpp"
#include "diag.hpp"
#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <wincrypt.h>
#include <wincred.h>
#include <roapi.h>
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cmath>
#include <cstdint>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <unordered_set>
#include <utility>

#pragma comment(lib, "windowsapp.lib")
#pragma comment(lib, "runtimeobject.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "winhttp.lib")

namespace music {
namespace {
using namespace winrt::Windows::Data::Json;
using std::string;
using std::string_view;
using std::vector;
using std::chrono::steady_clock;
using Json = JsonObject;
using Value = IJsonValue;
constexpr auto kDefaultApi = "http://127.0.0.1:3200";
constexpr auto kGateway = "https://u.y.qq.com/cgi-bin/musicu.fcg";
constexpr auto kQimeiProxy = "https://api.tencentmusic.com/tme/trpc/proxy";
constexpr auto kJump = "https://graph.qq.com/oauth2.0/login_jump";
constexpr auto kStored = L"NeteaseMusic/QQMusic/session-v1";
constexpr auto kAndroidUa = L"QQMusic 14090008(android 10)";
struct Apartment {
    HRESULT hr = RoInitialize(RO_INIT_MULTITHREADED);
    Apartment() { if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) throw std::runtime_error("无法初始化 Windows 数据组件"); }
    ~Apartment() { if (SUCCEEDED(hr)) RoUninitialize(); }
};
struct TransportError : std::runtime_error { using runtime_error::runtime_error; };
struct CredentialRejected : std::runtime_error { using runtime_error::runtime_error; };
[[noreturn]] void fail(const char* what) { throw std::runtime_error(what); }
std::wstring wide(string_view s) { return std::wstring(winrt::to_hstring(s)); }
std::int64_t nowSeconds() {
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}
string escaped(string_view s) {
    constexpr char digit[] = "0123456789ABCDEF";
    string r;
    for (unsigned char c : s) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' || c == '~') r += char(c);
        else { r += '%'; r += digit[c / 16]; r += digit[c % 16]; }
    }
    return r;
}
bool safeToken(string_view s) {
    return !s.empty() && s.size() < 2048 && s.find_first_not_of(
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789!#$%&'*+-.^_~=:|@/") == string_view::npos;
}
bool validMid(string_view s) {
    return !s.empty() && s.size() < 96 &&
        s.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") == string_view::npos;
}
string hexEncode(const unsigned char* data, size_t len) {
    string result;
    result.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        result += "0123456789abcdef"[data[i] >> 4];
        result += "0123456789abcdef"[data[i] & 15];
    }
    return result;
}
string randomHex(size_t bytes) {
    vector<unsigned char> buf(bytes);
    if (bytes && BCryptGenRandom(nullptr, buf.data(), ULONG(buf.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
        fail("无法初始化登录请求");
    return hexEncode(buf.data(), buf.size());
}
string nonce() { return randomHex(16); }
string deviceDigits(size_t n) {
    string out;
    out.reserve(n);
    while (out.size() < n) {
        unsigned char b{};
        if (BCryptGenRandom(nullptr, &b, 1, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
            fail("无法初始化设备标识");
        if (b < 250) out.push_back(char('0' + (b % 10)));
    }
    return out;
}
vector<unsigned char> hexDecode(string_view hex) {
    if (hex.size() % 2 != 0) fail("无效的十六进制数据");
    vector<unsigned char> out;
    out.reserve(hex.size() / 2);
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < hex.size(); i += 2) {
        int hi = nib(hex[i]), lo = nib(hex[i + 1]);
        if (hi < 0 || lo < 0) fail("无效的十六进制数据");
        out.push_back(static_cast<unsigned char>((hi << 4) | lo));
    }
    return out;
}
string md5Hex(string_view data) {
    BCRYPT_ALG_HANDLE alg{};
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_MD5_ALGORITHM, nullptr, 0) != 0) fail("无法初始化签名组件");
    struct Alg { BCRYPT_ALG_HANDLE h; ~Alg() { BCryptCloseAlgorithmProvider(h, 0); } } ag{alg};
    BCRYPT_HASH_HANDLE hash{};
    if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) != 0) fail("无法创建摘要上下文");
    struct Hash { BCRYPT_HASH_HANDLE h; ~Hash() { BCryptDestroyHash(h); } } hg{hash};
    if (!data.empty() && BCryptHashData(hash, const_cast<PUCHAR>(reinterpret_cast<const unsigned char*>(data.data())),
                                        ULONG(data.size()), 0) != 0)
        fail("无法计算摘要");
    std::array<unsigned char, 16> digest{};
    if (BCryptFinishHash(hash, digest.data(), ULONG(digest.size()), 0) != 0) fail("无法完成摘要");
    return hexEncode(digest.data(), digest.size());
}
string base64Encode(const unsigned char* data, size_t len) {
    DWORD needed = 0;
    if (!CryptBinaryToStringA(data, DWORD(len), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &needed) || !needed)
        fail("无法编码凭据数据");
    string out(needed, '\0');
    if (!CryptBinaryToStringA(data, DWORD(len), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, out.data(), &needed))
        fail("无法编码凭据数据");
    out.resize(needed);
    while (!out.empty() && out.back() == '\0') out.pop_back();
    return out;
}
vector<unsigned char> aes128CbcEncrypt(string_view key16, string_view iv16, string_view plain) {
    if (key16.size() != 16 || iv16.size() != 16) fail("无效的加密密钥");
    BCRYPT_ALG_HANDLE alg{};
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, nullptr, 0) != 0) fail("无法初始化加密组件");
    struct Alg { BCRYPT_ALG_HANDLE h; ~Alg() { BCryptCloseAlgorithmProvider(h, 0); } } ag{alg};
    if (BCryptSetProperty(alg, BCRYPT_CHAINING_MODE,
                          const_cast<PUCHAR>(reinterpret_cast<const unsigned char*>(BCRYPT_CHAIN_MODE_CBC)),
                          ULONG(sizeof(BCRYPT_CHAIN_MODE_CBC)), 0) != 0)
        fail("无法设置加密模式");
    BCRYPT_KEY_HANDLE key{};
    if (BCryptGenerateSymmetricKey(alg, &key, nullptr, 0,
                                   const_cast<PUCHAR>(reinterpret_cast<const unsigned char*>(key16.data())),
                                   ULONG(key16.size()), 0) != 0)
        fail("无法导入加密密钥");
    struct Key { BCRYPT_KEY_HANDLE h; ~Key() { BCryptDestroyKey(h); } } kg{key};
    std::array<unsigned char, 16> iv{};
    std::copy_n(reinterpret_cast<const unsigned char*>(iv16.data()), 16, iv.begin());
    ULONG needed = 0;
    if (BCryptEncrypt(key, const_cast<PUCHAR>(reinterpret_cast<const unsigned char*>(plain.data())), ULONG(plain.size()),
                      nullptr, iv.data(), ULONG(iv.size()), nullptr, 0, &needed, BCRYPT_BLOCK_PADDING) != 0)
        fail("无法估算密文大小");
    vector<unsigned char> out(needed);
    std::copy_n(reinterpret_cast<const unsigned char*>(iv16.data()), 16, iv.begin());
    if (BCryptEncrypt(key, const_cast<PUCHAR>(reinterpret_cast<const unsigned char*>(plain.data())), ULONG(plain.size()),
                      nullptr, iv.data(), ULONG(iv.size()), out.data(), ULONG(out.size()), &needed, BCRYPT_BLOCK_PADDING) != 0)
        fail("无法加密设备参数");
    out.resize(needed);
    return out;
}
vector<unsigned char> rsaEncryptPkcs1v15(string_view modulusHex, string_view plain) {
    auto mod = hexDecode(modulusHex);
    const std::array<unsigned char, 3> exp{0x01, 0x00, 0x01};
    vector<unsigned char> blob(sizeof(BCRYPT_RSAKEY_BLOB) + exp.size() + mod.size());
    auto* hdr = reinterpret_cast<BCRYPT_RSAKEY_BLOB*>(blob.data());
    hdr->Magic = BCRYPT_RSAPUBLIC_MAGIC;
    hdr->BitLength = ULONG(mod.size() * 8);
    hdr->cbPublicExp = ULONG(exp.size());
    hdr->cbModulus = ULONG(mod.size());
    hdr->cbPrime1 = 0;
    hdr->cbPrime2 = 0;
    std::copy(exp.begin(), exp.end(), blob.data() + sizeof(BCRYPT_RSAKEY_BLOB));
    std::copy(mod.begin(), mod.end(), blob.data() + sizeof(BCRYPT_RSAKEY_BLOB) + exp.size());
    BCRYPT_ALG_HANDLE alg{};
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_RSA_ALGORITHM, nullptr, 0) != 0) fail("无法初始化公钥组件");
    struct Alg { BCRYPT_ALG_HANDLE h; ~Alg() { BCryptCloseAlgorithmProvider(h, 0); } } ag{alg};
    BCRYPT_KEY_HANDLE key{};
    if (BCryptImportKeyPair(alg, nullptr, BCRYPT_RSAPUBLIC_BLOB, &key, blob.data(), ULONG(blob.size()), 0) != 0)
        fail("无法导入公钥");
    struct Key { BCRYPT_KEY_HANDLE h; ~Key() { BCryptDestroyKey(h); } } kg{key};
    ULONG needed = 0;
    if (BCryptEncrypt(key, const_cast<PUCHAR>(reinterpret_cast<const unsigned char*>(plain.data())), ULONG(plain.size()),
                      nullptr, nullptr, 0, nullptr, 0, &needed, BCRYPT_PAD_PKCS1) != 0)
        fail("无法估算公钥密文大小");
    vector<unsigned char> out(needed);
    if (BCryptEncrypt(key, const_cast<PUCHAR>(reinterpret_cast<const unsigned char*>(plain.data())), ULONG(plain.size()),
                      nullptr, nullptr, 0, out.data(), ULONG(out.size()), &needed, BCRYPT_PAD_PKCS1) != 0)
        fail("无法加密会话密钥");
    out.resize(needed);
    return out;
}
std::int64_t parseHttpDateSeconds(string_view dateHeader) {
    if (dateHeader.empty()) return 0;
    auto w = wide(dateHeader);
    SYSTEMTIME st{};
    if (!WinHttpTimeToSystemTime(w.c_str(), &st)) return 0;
    FILETIME ft{};
    if (!SystemTimeToFileTime(&st, &ft)) return 0;
    ULARGE_INTEGER uli{};
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    constexpr std::uint64_t epochDiff = 116444736000000000ULL;
    if (uli.QuadPart < epochDiff) return 0;
    return std::int64_t((uli.QuadPart - epochDiff) / 10000000ULL);
}
string hashToken(string_view input, unsigned seed) {
    for (unsigned char b : input) seed = seed * 33u + b;
    return std::to_string(seed & 0x7fffffffu);
}
Json parse(string_view body) {
    Json result{nullptr};
    if (!Json::TryParse(winrt::to_hstring(body), result)) fail("音乐服务返回的内容无法读取");
    return result;
}
string quote(string_view s) {
    return winrt::to_string(JsonValue::CreateStringValue(winrt::to_hstring(s)).Stringify());
}
Value field(Json const& obj, const wchar_t* key) {
    return obj ? obj.TryLookup(key) : nullptr;
}
Json child(Json const& obj, const wchar_t* key) {
    auto v = field(obj,key);
    return v && v.ValueType() == JsonValueType::Object ? v.GetObject() : nullptr;
}
JsonArray array(Json const& obj, const wchar_t* key) {
    auto v = field(obj,key);
    return v && v.ValueType() == JsonValueType::Array ? v.GetArray() : nullptr;
}
string get(Json const& obj, std::initializer_list<const wchar_t*> keys) {
    for (auto key : keys) {
        auto v = field(obj, key);
        if (!v) continue;
        if (v.ValueType() == JsonValueType::String) {
            auto s = winrt::to_string(v.GetString());
            if (!s.empty()) return s;
        } else if (v.ValueType() == JsonValueType::Number) {
            auto n = v.GetNumber();
            if (std::isfinite(n) && std::abs(n) <= 9007199254740991.0 && std::floor(n) == n)
                return std::to_string(std::int64_t(n));
        } else if (v.ValueType() == JsonValueType::Boolean) return v.GetBoolean() ? "1" : "0";
    }
    return {};
}
std::int64_t number(Json const& obj, const wchar_t* key, std::int64_t fallback = 0) {
    auto s = get(obj,{key});
    std::int64_t n{};
    auto r = std::from_chars(s.data(), s.data()+s.size(), n);
    return r.ec == std::errc() && r.ptr == s.data()+s.size() ? n : fallback;
}
struct Url {
    std::wstring host, target;
    INTERNET_PORT port{};
    bool tls{};
};
Url crack(string const& raw) {
    if (raw.empty() || raw.size() > 16384 || raw.find_first_of("\\# \t\r\n") != string::npos ||
        raw.find('\0') != string::npos || (!raw.starts_with("https://") && !raw.starts_with("http://")))
        fail("无效的音乐服务地址");
    auto url = wide(raw);
    URL_COMPONENTS c{};
    c.dwStructSize = sizeof(c);
    c.dwHostNameLength = c.dwUserNameLength = c.dwPasswordLength = c.dwUrlPathLength = c.dwExtraInfoLength = DWORD(-1);
    if (!WinHttpCrackUrl(url.c_str(), DWORD(url.size()), 0, &c) || !c.dwHostNameLength ||
        c.dwUserNameLength || c.dwPasswordLength) fail("无效的音乐服务地址");
    Url r;
    r.tls = c.nScheme == INTERNET_SCHEME_HTTPS;
    r.port = c.nPort;
    r.host.assign(c.lpszHostName, c.dwHostNameLength);
    if (c.dwUrlPathLength) r.target.assign(c.lpszUrlPath, c.dwUrlPathLength);
    else r.target = L"/";
    if (c.dwExtraInfoLength) r.target.append(c.lpszExtraInfo, c.dwExtraInfoLength);
    return r;
}
bool validStream(const string& raw) {
    try {
        auto u=crack(raw);
        return (u.tls ? u.port == 443 : u.port == 80) &&
            (u.host.ends_with(L".qq.com") || u.host.ends_with(L".qqmusic.com") || u.host.ends_with(L".gtimg.cn"));
    } catch (...) { return false; }
}
struct Handle {
    HINTERNET h;
    explicit Handle(HINTERNET value) : h(value) { if (!h) throw TransportError("音乐服务连接失败"); }
    Handle(Handle const&) = delete;
    ~Handle() { WinHttpCloseHandle(h); }
};
struct Response {
    DWORD code{};
    string body, location, date;
    vector<string> cookies;
};
string httpHeader(HINTERNET req, DWORD key, DWORD* idx = nullptr) {
    DWORD n{};
    DWORD cursor=idx?*idx:0;
    WinHttpQueryHeaders(req, key, nullptr, nullptr, &n, idx?&cursor:nullptr);
    if (!n || n > 65536) return {};
    std::wstring out(n/sizeof(wchar_t), L'\0');
    if (!WinHttpQueryHeaders(req,key,nullptr,out.data(),&n,idx)) return {};
    out.resize(n/sizeof(wchar_t));
    return winrt::to_string(out);
}
// Cookies and redirects are deliberately manual: a configurable server must
// never receive a QQ authorization header, either directly or by redirect.
Response request(const std::atomic_bool& stop, string const& url, string body={}, string headers={}, size_t cap=8*1024*1024, bool login=false) {
    auto check=[&] { if (stop.load()) fail("请求已取消"); };
    check();
    const auto started=steady_clock::now();
    auto elapsed=[&]{return std::chrono::duration_cast<std::chrono::milliseconds>(steady_clock::now()-started).count();};
    auto deadline=started+std::chrono::seconds(16);
    const int endpoint=url.find("/ssl/ptqrshow?")!=string::npos?1:url.find("/ssl/ptqrlogin?")!=string::npos?2:
        url.find("/check_sig")!=string::npos?3:url.find("/oauth2.0/login_jump")!=string::npos?4:
        url.find("/oauth2.0/authorize")!=string::npos?5:url==kGateway?6:
        url.find("/getRecommend")!=string::npos?7:url.find("/getSongListDetail")!=string::npos?8:
        url.find("/getSearchByKey")!=string::npos?9:url.find("/getMusicPlay")!=string::npos?10:
        url.find("/getLyric")!=string::npos?11:url.starts_with("https://c.y.qq.com/lyric/")?12:
        url.starts_with("https://c.y.qq.com/soso/fcgi-bin/client_search_cp?")?13:
        url.starts_with("https://c.y.qq.com/qzone/")?14:
        url.starts_with("https://c.y.qq.com/v8/fcg-bin/fcg_v8_album_info_cp.fcg?")?15:
        url.starts_with("https://c.y.qq.com/shop/fcgi-bin/fcg_get_order?")?16:
        url==kQimeiProxy?17:0;
    auto u = crack(url);
    const wchar_t* ua = url==kQimeiProxy ? L"QQMusic" :
        (url==kGateway || (endpoint>=12 && endpoint<=16)) ? kAndroidUa :
        login ? L"Mozilla/5.0" : L"NeteaseMusic/0.1";
    Handle session(WinHttpOpen(ua, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                               WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!WinHttpSetTimeouts(session.h,3000,3000,4000,6000)) fail("无法设置网络超时");
    Handle conn(WinHttpConnect(session.h,u.host.c_str(),u.port,0));
    Handle req(WinHttpOpenRequest(conn.h,body.empty()?L"GET":L"POST",u.target.c_str(),nullptr,
                                  WINHTTP_NO_REFERER,WINHTTP_DEFAULT_ACCEPT_TYPES,u.tls?WINHTTP_FLAG_SECURE:0));
    DWORD off = WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_AUTHENTICATION;
    if (!WinHttpSetOption(req.h, WINHTTP_OPTION_DISABLE_FEATURE, &off, sizeof(off))) fail("无法隔离登录会话");
    auto extra = wide(headers);
    check();
    if (!WinHttpSendRequest(req.h, extra.empty()?nullptr:extra.c_str(), DWORD(extra.size()),
            body.empty()?nullptr:body.data(),DWORD(body.size()),DWORD(body.size()),0)) {diag::log("http_send_fail",endpoint,GetLastError(),elapsed());throw TransportError("音乐请求发送失败");}
    check();
    if (!WinHttpReceiveResponse(req.h,nullptr)) {diag::log("http_response_fail",endpoint,GetLastError(),elapsed());throw TransportError("音乐服务暂时连不上，请稍后重试");}
    Response result;
    DWORD n=sizeof(result.code);
    if (!WinHttpQueryHeaders(req.h,WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,nullptr,
                             &result.code,&n,nullptr)) fail("音乐服务未返回状态");
    if (login) {
        result.location = httpHeader(req.h,WINHTTP_QUERY_LOCATION);
        DWORD idx=0;
        for (int i=0;i<32;++i) {
            auto cookie=httpHeader(req.h,WINHTTP_QUERY_SET_COOKIE,&idx);
            if (cookie.empty()) break;
            result.cookies.push_back(std::move(cookie));
        }
    }
    if (url==kQimeiProxy) result.date = httpHeader(req.h, WINHTTP_QUERY_DATE);
    diag::log("http_status",endpoint,result.code,elapsed());
    if (result.code < 200 || (result.code >= 300 && !(login && result.code == 302)))
        throw std::runtime_error("音乐服务返回 HTTP " + std::to_string(result.code));
    if (result.code==302) return result;
    char buffer[16384];
    while (true) {
        check();
        if (steady_clock::now()>=deadline) throw TransportError("音乐请求超时，请重试");
        if (!WinHttpReadData(req.h,buffer,sizeof(buffer),&n)) {diag::log("http_read_fail",endpoint,GetLastError(),elapsed());throw TransportError("音乐服务连接已中断");}
        if (!n) break;
        if (result.body.size()+n > cap) fail("音乐服务响应过大");
        result.body.append(buffer,n);
    }
    return result;
}

// Synthetic Android device parameters used exclusively for QQ Music's
// music.login.LoginServer/Login renewal contract (matching Lilt). No local
// hardware identifiers are read.
struct Device {
    string androidId, openUdid, imei, qimei, qimei36, uid, sid;
    bool ready() const { return !qimei.empty() && !qimei36.empty() && !openUdid.empty() && !androidId.empty(); }
    string commJson(const string& musicId = {}, const string& musicKey = {}, int loginType = 0) const {
        string out = R"({"ct":11,"cv":14090008,"v":14090008,"chid":"10003505","tmeAppID":"qqmusic","QIMEI":)" +
            quote(qimei) + R"(,"QIMEI36":)" + quote(qimei36) +
            R"(,"OpenUDID":)" + quote(openUdid) + R"(,"udid":)" + quote(openUdid) + R"(,"OpenUDID2":)" + quote(openUdid) +
            R"(,"aid":)" + quote(androidId) +
            R"(,"os_ver":"10","phonetype":"MI 6","devicelevel":"29","newdevicelevel":"29","rom":"xiaomi/iarim/sagit:10/eomam.200122.001/2001221:user/release-keys")";
        if (!uid.empty()) out += R"(,"uid":)" + quote(uid) + R"(,"sid":)" + quote(sid);
        if (!musicId.empty()) out += R"(,"qq":)" + quote(musicId) + R"(,"authst":)" + quote(musicKey);
        if (loginType > 0) out += R"(,"tmeLoginType":)" + std::to_string(loginType);
        out += "}";
        return out;
    }
};
struct Session {
    Account profile;
    string key, encUin;
    string openId, accessToken, refreshToken, unionId, refreshKey;
    std::int64_t until{}, expiredAt{};
    Device device;
    std::uint64_t accountGen{};
    bool hasIdentity() const {
        auto const& id=profile.id;
        return id.size() <= 20 && !id.empty() && id.front() != '0' && id.find_first_not_of("0123456789")==string::npos &&
               safeToken(key);
    }
    bool valid() const {
        return hasIdentity() && (!until || nowSeconds()<until);
    }
    bool canRefresh() const {
        return hasIdentity() && (!refreshKey.empty() || !refreshToken.empty());
    }
    bool sameCredential(const Session& other) const {
        return profile.id == other.profile.id && key == other.key;
    }
};
string artwork(string url);
string profileAvatar(Json const& fields) {
    for(auto key : {L"headurl",L"logo",L"avatarUrl",L"avatar"}) {
        auto url=artwork(get(fields,{key}));
        if(!url.empty())return url;
    }
    return {};
}
void mergeAccountProfile(Account& account,Json const& data) {
    const auto info=child(data,L"info");
    auto name=get(info,{L"nick",L"nickname"});
    if(name.empty())name=get(data,{L"nick",L"nickname"});
    auto avatar=profileAvatar(info);
    if(avatar.empty())avatar=profileAvatar(data);
    if(!name.empty())account.name=std::move(name);
    if(!avatar.empty())account.avatar=std::move(avatar);
}
auto loginSession(Json const& data, bool allowExpired = false) {
    Session s;
    s.profile.id = get(data,{L"str_musicid",L"musicid"});
    s.profile.name = get(data,{L"nick",L"nickname"});
    if (s.profile.name.empty()) s.profile.name=s.profile.id;
    s.profile.avatar = profileAvatar(data);
    s.key=get(data,{L"musickey"});
    s.encUin=get(data,{L"encryptUin"});
    s.openId=get(data,{L"openid"});
    s.accessToken=get(data,{L"access_token"});
    s.refreshToken=get(data,{L"refresh_token"});
    s.unionId=get(data,{L"unionid"});
    s.refreshKey=get(data,{L"refresh_key"});
    s.expiredAt=number(data,L"expired_at");
    if (auto dev = child(data, L"device")) {
        s.device.androidId = get(dev, {L"androidId"});
        s.device.openUdid = get(dev, {L"openUdid"});
        s.device.imei = get(dev, {L"imei"});
        s.device.qimei = get(dev, {L"qimei"});
        s.device.qimei36 = get(dev, {L"qimei36"});
        s.device.uid = get(dev, {L"uid"});
        s.device.sid = get(dev, {L"sid"});
    }
    auto storedUntil = number(data, L"until");
    auto created=number(data,L"musickeyCreateTime"), duration=number(data,L"keyExpiresIn");
    if (created>0 && duration>0 && duration<315360000 && created<100000000000ll) s.until=created+duration;
    else if (storedUntil>0) s.until=storedUntil;
    const bool usable = allowExpired ? (s.valid() || s.canRefresh()) : s.valid();
    if (number(data,L"loginType")!=2 || !usable) fail("QQ 音乐未返回有效会话，请重新扫码");
    return s;
}

string serializeSession(Session const& s, bool includeAvatar = true) {
    string data = string("{\"musicid\":")+quote(s.profile.id)+",\"nick\":"+quote(s.profile.name)+
        ",\"encryptUin\":"+quote(s.encUin)+",\"musickey\":"+quote(s.key)+
        ",\"loginType\":2,\"until\":"+std::to_string(s.until);
    if (includeAvatar && !s.profile.avatar.empty()) data += ",\"logo\":"+quote(s.profile.avatar);
    if (!s.openId.empty()) data += ",\"openid\":"+quote(s.openId);
    if (!s.accessToken.empty()) data += ",\"access_token\":"+quote(s.accessToken);
    if (s.expiredAt > 0) data += ",\"expired_at\":"+std::to_string(s.expiredAt);
    if (!s.refreshToken.empty()) data += ",\"refresh_token\":"+quote(s.refreshToken);
    if (!s.unionId.empty()) data += ",\"unionid\":"+quote(s.unionId);
    if (!s.refreshKey.empty()) data += ",\"refresh_key\":"+quote(s.refreshKey);
    if (s.device.ready()) {
        data += ",\"device\":{\"androidId\":"+quote(s.device.androidId)+
            ",\"openUdid\":"+quote(s.device.openUdid)+
            ",\"imei\":"+quote(s.device.imei)+
            ",\"qimei\":"+quote(s.device.qimei)+
            ",\"qimei36\":"+quote(s.device.qimei36)+
            ",\"uid\":"+quote(s.device.uid)+
            ",\"sid\":"+quote(s.device.sid)+"}";
    }
    data += "}";
    return data;
}

// Only the app-specific Music session is stored. The QR challenge and QQ
// sign-in cookies are short-lived, never exported to the UI or persisted.
bool saveSession(Session const& s) {
    if (!s.valid() && !s.canRefresh()) return false;
    auto write = [&](bool includeAvatar) -> bool {
        auto data = serializeSession(s, includeAvatar);
        DATA_BLOB in{DWORD(data.size()),reinterpret_cast<BYTE*>(data.data())}, out{};
        auto ok=CryptProtectData(&in,L"NeteaseMusic",nullptr,nullptr,nullptr,CRYPTPROTECT_UI_FORBIDDEN,&out);
        SecureZeroMemory(data.data(),data.size());
        if (!ok) return false;
        CREDENTIALW cred{};
        cred.Type=CRED_TYPE_GENERIC;
        cred.Persist=CRED_PERSIST_LOCAL_MACHINE;
        cred.TargetName=const_cast<LPWSTR>(kStored);
        cred.CredentialBlobSize=out.cbData;
        cred.CredentialBlob=out.pbData;
        ok=out.cbData <= CRED_MAX_CREDENTIAL_BLOB_SIZE && CredWriteW(&cred,0);
        LocalFree(out.pbData);
        return ok!=FALSE;
    };
    return write(true) || write(false);
}
Session loadSession() {
    PCREDENTIALW cred{};
    if (!CredReadW(kStored,CRED_TYPE_GENERIC,0,&cred)) return {};
    DATA_BLOB in{cred->CredentialBlobSize,cred->CredentialBlob}, out{};
    auto ok=CryptUnprotectData(&in,nullptr,nullptr,nullptr,nullptr,CRYPTPROTECT_UI_FORBIDDEN,&out);
    CredFree(cred);
    if (!ok) return {};
    Session s;
    try {
        auto data=parse(string_view(reinterpret_cast<const char*>(out.pbData),out.cbData));
        // Keep locally expired sessions when refresh material is present so
        // activeSession() can renew transparently instead of forcing daily QR login.
        s=loginSession(data, true);
        const auto storedUntil = number(data, L"until");
        if (storedUntil > 0) s.until = storedUntil;
    } catch (...) { s={}; }
    SecureZeroMemory(out.pbData,out.cbData);
    LocalFree(out.pbData);
    return s;
}
string cookie(Response const& r, string const& key, string domain) {
    string value;
    for (auto const& c : r.cookies) {
        if (!c.starts_with(key+"=")) continue;
        auto end=c.find(';');
        if (end==string::npos) continue;
        auto v=c.substr(key.size()+1,end-key.size()-1);
        string flags=c.substr(end);
        std::transform(flags.begin(),flags.end(),flags.begin(),[](unsigned char u){return char(std::tolower(u));});
        flags.erase(std::remove(flags.begin(),flags.end(),' '),flags.end());
        flags+=";";
        if (flags.find(";domain="+domain+";")==string::npos &&
            flags.find(";domain=."+domain+";")==string::npos) continue;
        value=safeToken(v) && flags.find(";max-age=0;")==string::npos ? v : "";
    }
    if (value.empty()) fail("登录会话已过期，请刷新二维码");
    return value;
}
void trusted(string const& url, string_view prefix) {
    if (!url.starts_with(prefix) || (url.size()!=prefix.size() && url[prefix.size()]!='?'))
        fail("QQ 登录跳转地址异常，已停止");
    (void)crack(url);
}
string queryField(string const& url,string key) {
    auto i=url.find('?');
    string result;
    bool seen=false;
    while (i!=string::npos) {
        auto next=url.find('&',i+1);
        auto item=url.substr(i+1,next-i-1);
        if (item.starts_with(key+"=")) {
            if (seen) fail("QQ 登录回调参数无效");
            result=item.substr(key.size()+1);
            seen=true;
        }
        i=next;
    }
    return result;
}
// Parse fixed callback data only, never execute JavaScript from the network.
vector<string> statusFields(string_view js) {
    auto invalid=[](){ fail("QQ 扫码状态无法读取，请刷新二维码"); };
    auto trim=[&]{
        while (!js.empty() && std::isspace(static_cast<unsigned char>(js.front()))) js.remove_prefix(1);
    };
    trim();
    if (!js.starts_with("ptuiCB(")) invalid();
    js.remove_prefix(7);
    vector<string> out;
    for (;;) {
        trim();
        if (js.empty() || js.front()!='\'' || out.size()>=7) invalid();
        js.remove_prefix(1);
        string item;
        while (!js.empty() && js.front()!='\'') {
            char c=js.front(); js.remove_prefix(1);
            if (c=='\\') {
                if (js.empty()) invalid();
                c=js.front(); js.remove_prefix(1);
                if (c=='x' || c=='u') {
                    size_t count=c=='x'?2:4;
                    if (js.size()<count) invalid();
                    unsigned cp{};
                    auto ok=std::from_chars(js.data(),js.data()+count,cp,16);
                    if (ok.ec!=std::errc() || ok.ptr!=js.data()+count) invalid();
                    js.remove_prefix(count);
                    // Status code and redirect are ASCII. Other fields are not displayed.
                    c=cp<128?char(cp):'?';
                } else if (c!='\'' && c!='\\' && c!='/' && c!='n' && c!='t' && c!='r') invalid();
            }
            if (static_cast<unsigned char>(c)<32) invalid();
            item+=c;
        }
        if (js.empty()) invalid();
        js.remove_prefix(1);
        out.push_back(std::move(item));
        trim();
        if (js.empty()) invalid();
        char sep=js.front(); js.remove_prefix(1);
        if (sep==')') break;
        if (sep!=',') invalid();
    }
    trim();
    if (!js.empty() && js.front()==';') js.remove_prefix(1);
    trim();
    if (!js.empty() || out.size()<6) invalid();
    return out;
}
bool isCredentialRejectionCode(std::int64_t gw, std::int64_t code) {
    return gw == 0 && (code == 1000 || code == 104400 || code == 104401);
}
Json checkedResult(Json const& root, const wchar_t* name) {
    auto op=child(root,name);
    auto data=child(op,L"data");
    const auto gw=number(root,L"code",-1);
    const auto opCode=number(op,L"code",-1);
    if (isCredentialRejectionCode(gw, opCode))
        throw CredentialRejected("QQ 音乐登录凭据已失效");
    if (!data || gw!=0 || opCode!=0 ||
        number(op,L"subcode")!=0 || number(data,L"code")!=0 || number(data,L"subcode")!=0)
        fail("QQ 音乐暂未返回可用数据，若登录过期请重新扫码");
    return data;
}

Device newSyntheticDevice() {
    Device d;
    d.androidId = randomHex(8);
    d.openUdid = randomHex(16);
    auto imei = deviceDigits(14);
    int sum = 0;
    for (size_t i = 0; i < imei.size(); ++i) {
        int n = imei[i] - '0';
        if (i % 2 == 1) {
            n *= 2;
            if (n > 9) n -= 9;
        }
        sum += n;
    }
    d.imei = imei + std::to_string((10 - sum % 10) % 10);
    return d;
}

Json parseEmbeddedObject(Value const& raw) {
    if (!raw) return nullptr;
    if (raw.ValueType() == JsonValueType::Object) return raw.GetObject();
    if (raw.ValueType() == JsonValueType::String) {
        Json obj{nullptr};
        if (Json::TryParse(raw.GetString(), obj)) return obj;
    }
    return nullptr;
}

struct QimeiRequest {
    string body, headers;
};
QimeiRequest qimeiEnvelope(const Device& d, std::int64_t nowSec) {
    constexpr string_view appKey = "0AND0HD6FE4HY80F";
    constexpr string_view modulus =
        "c4231830a2eb5fc2827170641e79d80fec51bda9a22e4b4ab37d1f205a4ae44d928cda25879f66a3429051663312a127faf8a246bdaaf63918417e90d7c95b5908aa6a2d0f852e4a6770294a548ac1c2fe8f1f252fb826f4ac86ab9a00e7ce47d002a56e7c4b51eb889acc60ca6adbc9f72e81f4d31b1dd7464805264530ab1d";
    const auto cryptKey = randomHex(8); // 16 ASCII hex bytes
    const auto reqNonce = randomHex(8);
    const auto first = deviceDigits(6);
    const auto second = deviceDigits(9);
    auto formatUtc = [](std::int64_t sec, const char* fmt) -> string {
        __time64_t t = sec;
        struct tm utc{};
        _gmtime64_s(&utc, &t);
        char buf[64]{};
        std::strftime(buf, sizeof(buf), fmt, &utc);
        return buf;
    };
    const auto ym = formatUtc(nowSec, "%Y-%m");
    const auto uptime = formatUtc(nowSec - 3600, "%Y-%m-%d %H:%M:%S");
    auto isDated = [](int i) {
        return i==1||i==2||i==13||i==14||i==17||i==18||i==21||i==22||i==25||i==26||i==29||i==30||i==33||i==34||i==37||i==38;
    };
    string beacon;
    beacon.reserve(960);
    for (int i = 1; i <= 40; ++i) {
        string val;
        if (i == 3) val = "0000000000000000";
        else if (i == 4) {
            val = cryptKey;
            std::replace(val.begin(), val.end(), '0', '1');
        } else if (isDated(i)) val = ym + "-01" + first + "." + second;
        else val = deviceDigits(4);
        beacon += "k" + std::to_string(i) + ":" + val + ";";
    }
    const string reserved = string(R"({"harmony":"0","clone":"0","containe":"","oz":"UhYmelwouA+V2nPWbOvLTgN2/m8jwGB+yUB5v9tysQg=","oo":"Xecjt+9S1+f8Pz2VLSxgpw==","kelong":"0","uptimes":)") +
        quote(uptime) + R"json(,"multiUser":"0","bod":"Xiaomi","dv":"sagit","firstLevel":"","manufact":"Xiaomi","name":"MI 6","host":"se.infra","kernel":"Linux 5.4.0-54-generic (android-build@google.com)"})json";
    const string payload = string(R"({"androidId":)") + quote(d.androidId) +
        R"(,"platformId":1,"appKey":)" + quote(appKey) +
        R"(,"appVersion":"14.9.0.8","beaconIdSrc":)" + quote(beacon) +
        R"(,"brand":"Xiaomi","channelId":"10003505","cid":"","imei":)" + quote(d.imei) +
        R"(,"imsi":"","mac":"","model":"MI 6","networkType":"unknown","oaid":"","osVersion":"Android 10,level 29","qimei":"","qimei36":"","sdkVersion":"1.2.13.6","targetSdkVersion":"33","audit":"","userId":"{}","packageId":"com.tencent.qqmusic","deviceType":"Phone","sdkName":"","reserved":)" +
        quote(reserved) + "}";
    const auto wrapped = rsaEncryptPkcs1v15(modulus, cryptKey);
    const auto cipher = aes128CbcEncrypt(cryptKey, cryptKey, payload);
    const auto keyB64 = base64Encode(wrapped.data(), wrapped.size());
    const auto paramsB64 = base64Encode(cipher.data(), cipher.size());
    const auto ts = std::to_string(nowSec);
    const auto tsMs = std::to_string(nowSec * 1000);
    const string extra = string(R"({"appKey":")") + string(appKey) + R"("})";
    const auto paramSign = md5Hex(keyB64 + paramsB64 + tsMs + reqNonce + "ZdJqM15EeO2zWc08" + extra);
    const auto hdrSign = md5Hex("qimei_qq_androidpzAuCmaFAaFaHrdakPjLIEqKrGnSOOvH" + ts);
    string body = string(R"({"app":0,"os":1,"qimeiParams":{"key":)") + quote(keyB64) +
        R"(,"params":)" + quote(paramsB64) +
        R"(,"time":)" + quote(ts) +
        R"(,"nonce":)" + quote(reqNonce) +
        R"(,"sign":)" + quote(paramSign) +
        R"(,"extra":)" + quote(extra) + "}}";
    string headers = "Content-Type: application/json\r\n"
        "Method: GetQimei\r\n"
        "Service: trpc.tme_datasvr.qimeiproxy.QimeiProxy\r\n"
        "Appid: qimei_qq_android\r\n"
        "Sign: " + hdrSign + "\r\n"
        "Timestamp: " + ts + "\r\n";
    return {std::move(body), std::move(headers)};
}

template<class Send>
Device bootstrapDevice(const std::atomic_bool& stop, Send&& send) {
    auto d = newSyntheticDevice();
    auto now = nowSeconds();
    for (int attempt = 0; attempt < 2; ++attempt) {
        auto req = qimeiEnvelope(d, now);
        auto res = send(stop, kQimeiProxy, req.body, req.headers, 64 * 1024, false);
        auto outer = parse(res.body);
        auto inner = parseEmbeddedObject(field(outer, L"data"));
        auto data = parseEmbeddedObject(field(inner, L"data"));
        d.qimei = get(data, {L"q16"});
        d.qimei36 = get(data, {L"q36"});
        if (!d.qimei.empty() && !d.qimei36.empty()) break;
        const auto serverTime = parseHttpDateSeconds(res.date);
        if (attempt == 0 && serverTime > 0 && std::abs(now - serverTime) > 60) {
            now = serverTime;
            continue;
        }
        fail("无法初始化设备凭据");
    }
    const string body = string(R"({"comm":)") + d.commJson() +
        R"(,"req_0":{"module":"music.getSession.session","method":"GetSession","param":{"uid":"","vkey":0,"caller":0}}})";
    const string headers = "Content-Type: application/json\r\nReferer: https://y.qq.com/\r\n";
    auto res = send(stop, kGateway, body, headers, 64 * 1024, false);
    auto data = checkedResult(parse(res.body), L"req_0");
    auto sess = child(data, L"session");
    d.uid = get(sess, {L"uid"});
    d.sid = get(sess, {L"sid"});
    if (d.uid.empty() || d.sid.empty()) fail("无法获取设备会话");
    return d;
}

template<class Send>
Session refreshSession(const std::atomic_bool& stop, const Session& prior, Send&& send) {
    if (!prior.canRefresh()) fail("登录凭据缺少续期参数，请重新扫码");
    Device device = prior.device;
    if (!device.ready()) device = bootstrapDevice(stop, send);
    std::int64_t musicIdNum{};
    auto parsedId = std::from_chars(prior.profile.id.data(), prior.profile.id.data() + prior.profile.id.size(), musicIdNum);
    if (parsedId.ec != std::errc() || parsedId.ptr != prior.profile.id.data() + prior.profile.id.size() || musicIdNum <= 0)
        fail("账号标识无效");
    const string param = string(R"({"openid":)") + quote(prior.openId) +
        R"(,"refresh_token":)" + quote(prior.refreshToken) +
        R"(,"musickey":)" + quote(prior.key) +
        R"(,"refresh_key":)" + quote(prior.refreshKey) +
        R"(,"loginMode":2,"musicid":)" + std::to_string(musicIdNum) +
        R"(,"access_token":)" + quote(prior.accessToken) +
        R"(,"expired_in":)" + std::to_string(prior.expiredAt) + "}";
    const string body = string(R"({"comm":)") + device.commJson(prior.profile.id, prior.key, 2) +
        R"(,"req":{"module":"music.login.LoginServer","method":"Login","param":)" + param + "}}";
    const string headers = "Content-Type: application/json\r\nReferer: https://y.qq.com/\r\nCookie: uin=" +
        prior.profile.id + "; qqmusic_uin=" + prior.profile.id +
        "; qm_keyst=" + prior.key + "; qqmusic_key=" + prior.key + "\r\n";
    auto reply = send(stop, kGateway, body, headers, 16384, false);
    auto refreshed = loginSession(checkedResult(parse(reply.body), L"req"));
    if (refreshed.profile.id != prior.profile.id) fail("续期返回了不一致的账号");
    refreshed.device = std::move(device);
    if (refreshed.openId.empty()) refreshed.openId = prior.openId;
    if (refreshed.accessToken.empty()) refreshed.accessToken = prior.accessToken;
    if (refreshed.expiredAt == 0 && refreshed.accessToken == prior.accessToken) refreshed.expiredAt = prior.expiredAt;
    if (refreshed.refreshToken.empty()) refreshed.refreshToken = prior.refreshToken;
    if (refreshed.unionId.empty()) refreshed.unionId = prior.unionId;
    if (refreshed.refreshKey.empty()) refreshed.refreshKey = prior.refreshKey;
    if (refreshed.profile.name.empty() || refreshed.profile.name == refreshed.profile.id) refreshed.profile.name = prior.profile.name;
    if (refreshed.profile.avatar.empty()) refreshed.profile.avatar = prior.profile.avatar;
    if (refreshed.encUin.empty()) refreshed.encUin = prior.encUin;
    refreshed.accountGen = prior.accountGen;
    return refreshed;
}
template<class Send>
Session exchangeLogin(const std::atomic_bool& stop, string const& url, Send&& send) {
    const char* step="扫码回执";
    try {
    trusted(url,"https://ssl.ptlogin2.graph.qq.com/check_sig");
    auto r=send(stop,url,{},{},65536,true);
    if (r.code!=302) fail("QQ 未确认这次登录");
    trusted(r.location,kJump);
    const auto profileToken=cookie(r,"p_skey","graph.qq.com");
    step="打开授权页"; auto jump=send(stop,r.location,{},{},512*1024,true);
    if (jump.code!=200) fail("QQ 登录授权暂时不可用");
    auto state=nonce();
    auto uid=nonce(); uid.insert(20,"-"); uid.insert(16,"-"); uid.insert(12,"-"); uid.insert(8,"-");
    auto form=string("response_type=code&client_id=100497308&redirect_uri=")+
        escaped("https://y.qq.com/portal/wx_redirect.html?login_type=1&surl=https://y.qq.com/")+
        "&scope=get_user_info&state="+state+"&switch=&from_ptlogin=1&src=1&update_auth=1&openapi=1010_1030&g_tk="+
        hashToken(profileToken,5381)+"&auth_time="+std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count())+"&ui="+uid;
    auto h=string("Content-Type: application/x-www-form-urlencoded\r\nCookie: p_uin=")+
        cookie(r,"p_uin","graph.qq.com")+"; p_skey="+profileToken+
        "; pt_oauth_token="+cookie(r,"pt_oauth_token","graph.qq.com")+"\r\n";
    step="确认授权"; auto grant=send(stop,"https://graph.qq.com/oauth2.0/authorize",form,h,65536,true);
    if (grant.code!=302) fail("QQ 授权尚未完成，请在手机上确认");
    trusted(grant.location,"https://y.qq.com/portal/wx_redirect.html");
    auto code=queryField(grant.location,"code");
    if (queryField(grant.location,"state")!=state || code.size()!=32 ||
        code.find_first_not_of("ABCDEF0123456789abcdef")!=string::npos) fail("QQ 登录验证失败，请重新扫码");
    auto body=string("{\"comm\":{\"g_tk\":5381,\"platform\":\"yqq\",\"ct\":24,\"cv\":0},")+
        "\"req\":{\"module\":\"QQConnectLogin.LoginServer\",\"method\":\"QQLogin\",\"param\":{\"code\":"+quote(code)+"}}}";
    step="换取音乐会话"; auto reply=send(stop,kGateway,body,"Content-Type: application/x-www-form-urlencoded\r\n",65536,false);
    return loginSession(checkedResult(parse(reply.body),L"req"));
    } catch(const std::runtime_error& e) { throw std::runtime_error(string(step)+"："+e.what()); }
      catch(...) { throw std::runtime_error(string(step)+"：无法读取 QQ 回包"); }
}

string authenticatedComm(Session const& s) {
    if (s.device.ready()) return s.device.commJson(s.profile.id, s.key, 2);
    auto const& id=s.profile.id;
    return string(R"({"ct":11,"cv":14090008,"v":14090008,"chid":"10003505","tmeAppID":"qqmusic","qq":)") +
        quote(id)+",\"authst\":"+quote(s.key)+",\"tmeLoginType\":2}";
}

Json rpc(const std::atomic_bool& stop, Session const& s,string_view module,string_view method,string const& args,bool playback=false) {
    if (!s.valid()) fail("请先用 QQ 扫码登录");
    auto const& id=s.profile.id;
    const auto comm=authenticatedComm(s);
    auto body="{\"comm\":"+comm+",\"req_0\":{\"module\":"+quote(module)+",\"method\":"+quote(method)+
        ",\"param\":"+args+"}}";
    auto headers="Content-Type: application/json\r\nReferer: https://y.qq.com/\r\nCookie: uin="+id+
        "; qqmusic_uin="+id+"; qm_keyst="+s.key+"; qqmusic_key="+s.key+"\r\n";
    auto result=request(stop,kGateway,body,headers);
    auto root=parse(result.body);
    // A scoped refusal for this rendition permits trying a lower one.
    if (playback && number(root,L"code",-1)==0 && number(child(root,L"req_0"),L"code")==104003) return nullptr;
    return checkedResult(root,L"req_0");
}

string cleanText(string s) {
    for (auto [find,to] : std::array<std::pair<string_view,string_view>,7>{
            {{"<em>",""},{"</em>",""},{"&lt;","<"},{"&gt;",">"},{"&quot;","\""},{"&#39;","'"},{"&amp;","&"}}}) {
        size_t pos=0;
        while ((pos=s.find(find,pos))!=string::npos) {
            s.replace(pos,find.size(),to);
            pos+=to.size();
        }
    }
    return s;
}

// QQ uses text MIDs for playback and numeric IDs for comments and playlists.
// Keep IDs as decimal strings until the request needs a numeric JSON literal.
bool positiveId(string_view s) {
    if (s.empty() || s.size()>19 || s.front()=='0') return false;
    std::int64_t value{};
    auto r=std::from_chars(s.data(),s.data()+s.size(),value);
    return r.ec==std::errc() && r.ptr==s.data()+s.size() && value>0;
}
string numericId(Json const& obj, std::initializer_list<const wchar_t*> aliases) {
    for (auto key:aliases) {
        auto v=field(obj,key);
        if (!v || v.ValueType()==JsonValueType::Boolean) continue;
        auto id=get(obj,{key});
        if (positiveId(id)) return id;
    }
    return {};
}
string midAlias(Json const& obj,std::initializer_list<const wchar_t*> fields) {
    for (auto key:fields) {
        auto value=field(obj,key);
        if (value && value.ValueType()==JsonValueType::String) {
            auto mid=winrt::to_string(value.GetString());
            if (validMid(mid)) return mid;
        }
    }
    return {};
}
void readLoudness(Track& t,const Json& volume) {
    if (!volume) return;
    auto read=[&](const wchar_t* key,double& n) {
        auto value=field(volume,key);
        if (!value || value.ValueType()==JsonValueType::Null) return true;
        if (value.ValueType()==JsonValueType::Number) n=value.GetNumber();
        else if (value.ValueType()==JsonValueType::String) {
            auto s=winrt::to_string(value.GetString());
            auto r=std::from_chars(s.data(),s.data()+s.size(),n);
            if (r.ec!=std::errc() || r.ptr!=s.data()+s.size()) return false;
        } else return false;
        return std::isfinite(n);
    };
    double gain=0,peak=0;
    if (read(L"gain",gain) && read(L"peak",peak) && peak>=0) {
        t.gainDb=gain;
        t.peak=peak;
    }
}
Track parseTrack(Json obj) {
    for (auto key : {L"musicData",L"songInfo",L"track_info"}) if (auto n=child(obj,key)) obj=n;
    Track t;
    t.id=get(obj,{L"mid",L"songmid",L"songMid"});
    t.songId=numericId(obj,{L"id",L"songid",L"songId"});
    t.title=cleanText(get(obj,{L"title",L"songname",L"name",L"songName"}));
    t.duration=int(std::clamp<std::int64_t>(number(obj,L"interval"),0,86400));
    readLoudness(t,child(obj,L"volume"));
    auto album=child(obj,L"album");
    t.albumMid=midAlias(album,{L"mid",L"albummid",L"albumMid",L"albumMID",L"album_mid"});
    if (t.albumMid.empty()) t.albumMid=midAlias(obj,{L"albummid",L"album_mid",L"albumMid",L"albumMID"});
    t.album=cleanText(get(album,{L"title",L"name"}));
    if (t.album.empty()) t.album=cleanText(get(obj,{L"albumname",L"album_name"}));
    if (!t.albumMid.empty()) t.cover="https://y.gtimg.cn/music/photo_new/T002R500x500M000"+t.albumMid+".jpg?max_age=2592000";
    t.media=get(child(obj,L"file"),{L"media_mid"});
    if (!validMid(t.media)) t.media=get(obj,{L"strMediaMid",L"media_mid"});
    if (!validMid(t.media)) t.media.clear();
    auto artists=array(obj,L"singer");
    if (!artists) artists=array(obj,L"singers");
    if (artists && artists.Size()) {
        auto first=artists.GetAt(0);
        if (first.ValueType()==JsonValueType::Object)
            t.artistMid=midAlias(first.GetObject(),{L"mid",L"singermid",L"singer_mid",L"singerMid",L"singerMID"});
    } else t.artistMid=midAlias(obj,{L"singermid",L"singer_mid",L"singerMid",L"singerMID"});
    if (artists) for (auto const& artist:artists) {
        if (artist.ValueType()!=JsonValueType::Object) continue;
        auto name=cleanText(get(artist.GetObject(),{L"name",L"title",L"singer_name",L"singerName",L"singername"}));
        if (name.empty()) continue;
        if (!t.artist.empty()) t.artist+=" / ";
        t.artist+=name;
    }
    if (t.artist.empty()) t.artist=cleanText(get(obj,{L"singername",L"singerName",L"artist"}));
    return t;
}
vector<Track> tracks(JsonArray const& rows) {
    if (!rows) fail("音乐列表格式有变化，请稍后重试");
    vector<Track> result;
    for (auto const& row:rows) {
        if (row.ValueType()!=JsonValueType::Object) continue;
        auto t=parseTrack(row.GetObject());
        if (validMid(t.id) && !t.title.empty()) result.push_back(std::move(t));
    }
    if (result.empty() && rows.Size()) fail("没有取到可展示的歌曲");
    return result;
}
Json responseData(string_view raw) {
    auto data=child(parse(raw),L"response");
    if (!data || number(data,L"code")!=0 || number(data,L"subcode")!=0) fail("音乐服务未返回可用结果");
    return data;
}
vector<Track> parseSearch(string_view raw) {
    auto song=child(child(responseData(raw),L"data"),L"song");
    return tracks(array(song,L"list"));
}
enum class CatalogKind { Song, Album, Artist };
string searchQuery(const string& query) {
    const auto start=query.find_first_not_of(" \t\r\n");
    if(start==string::npos)return {};
    const auto q=query.substr(start,query.find_last_not_of(" \t\r\n")-start+1);
    const auto unicode=wide(q);
    if(std::count_if(unicode.begin(),unicode.end(),[](wchar_t c){return c<0xdc00||c>0xdfff;})>60)
        fail("搜索词太长，请缩短到 60 个字以内。");
    return q;
}
template<class Send,class Decode>
auto searchCategory(const std::atomic_bool& stop,const Session& session,string_view query,
                    CatalogKind category,Send&& send,Decode decode) {
    const auto section=category==CatalogKind::Album?L"album":category==CatalogKind::Artist?L"singer":L"song";
    const auto desktop=category==CatalogKind::Album?"2":category==CatalogKind::Artist?"1":"0";
    const auto legacy=category==CatalogKind::Album?"8":category==CatalogKind::Artist?"9":"0";
    // Follow the desktop search contract used by Lilt. Pass the existing session
    // only to fixed QQ HTTPS hosts, never to a separately configured adapter.
    auto referer=string("Referer: https://y.qq.com/\r\n");
    auto cookie=string("tmeLoginType=-1");
    auto comm=string("{\"ct\":11,\"cv\":0,\"uin\":\"0\",\"format\":\"json\"}");
    if(session.valid()) {
        const auto& id=session.profile.id;
        cookie="uin="+id+"; qqmusic_uin="+id+"; qm_keyst="+session.key+"; qqmusic_key="+session.key;
        comm="{\"ct\":11,\"cv\":0,\"format\":\"json\",\"uin\":"+quote(id)+
             ",\"qq\":"+quote(id)+",\"authst\":"+quote(session.key)+",\"tmeLoginType\":2}";
    }
    auto body="{\"comm\":"+comm+",\"req_0\":{\"module\":\"music.search.SearchCgiService\",\"method\":\"DoSearchForQQMusicDesktop\","
              "\"param\":{\"query\":"+quote(query)+",\"search_type\":"+desktop+",\"num_per_page\":20,\"page_num\":1}}}";
    try {
        auto reply=send(stop,kGateway,body,"Content-Type: application/json\r\n"+referer+"Cookie: "+cookie+"\r\n",2*1024*1024,false);
        auto data=checkedResult(parse(reply.body),L"req_0");
        auto meta=child(data,L"meta");
        auto list=array(child(child(data,L"body"),section),L"list");
        if (!meta || !list || (field(data,L"code") && number(data,L"code",-1)!=0) ||
            (!list.Size() && number(meta,L"is_filter")<0))
            fail("QQ 音乐桌面搜索没有返回可用结果");
        auto result=decode(list);
        diag::log("search_route",1,result.size(),int(category));
        return result;
    } catch (...) {
        if (stop.load()) throw;
        diag::log("search_route_fail",1,int(category));
    }
    auto raw=send(stop,
        string("https://c.y.qq.com/soso/fcgi-bin/client_search_cp?p=1&n=20&t=")+legacy+"&format=json&cr=1&new_json=1&w="+escaped(query),
        {},referer+(session.valid()?"Cookie: "+cookie+"\r\n":string{}),2*1024*1024,false);
    auto root=parse(raw.body);
    if (number(root,L"code",-1)!=0 || number(root,L"subcode")!=0) fail("QQ 音乐搜索服务未返回可用数据");
    auto result=decode(array(child(child(root,L"data"),section),L"list"));
    diag::log("search_route",2,result.size(),int(category));
    return result;
}
template<class Send>
vector<Track> searchCatalog(const std::atomic_bool& stop,const Session& session,string_view query,Send&& send) {
    return searchCategory(stop,session,query,CatalogKind::Song,send,tracks);
}
vector<Track> parseRecommend(string_view raw) {
    auto data=child(child(responseData(raw),L"new_song"),L"data");
    auto rows=array(data,L"songlist");
    if (!rows) rows=array(data,L"songList");
    if (!rows) rows=array(data,L"list");
    return rows ? tracks(rows) : vector<Track>{};
}
string recommendedListId(string_view raw) {
    auto root=responseData(raw);
    for (auto section : {L"recomPlaylist",L"playlist"}) {
        auto data=child(child(root,section),L"data");
        for (auto key : {L"v_hot",L"v_playlist",L"list",L"playlist"}) {
            auto lists=array(data,key);
            if (!lists) continue;
            for (auto row:lists) {
                if (row.ValueType()!=JsonValueType::Object) continue;
                auto id=get(row.GetObject(),{L"content_id",L"tid",L"disstid",L"dissid",L"id"});
                if (id.size()>=4 && id.size()<=20 && id.find_first_not_of("0123456789")==string::npos)
                    return id;
            }
        }
    }
    return {};
}
vector<Track> parsePlaylist(string_view raw) {
    auto data=responseData(raw);
    if (auto lists=array(data,L"cdlist"); lists && lists.Size()) {
        auto first=lists.GetAt(0);
        if (first.ValueType()==JsonValueType::Object) data=first.GetObject();
    }
    return tracks(array(data,L"songlist"));
}

string displayText(string_view text,bool lyric=false);
int boundedCount(std::int64_t n) {
    return int(std::clamp<std::int64_t>(n,0,std::numeric_limits<int>::max()));
}
string artwork(string url) {
    if (url.starts_with("//")) url.insert(0,"https:");
    if (url.starts_with("http://")) url.insert(4,"s");
    if (!url.starts_with("https://")) return {};
    try {
        auto u=crack(url);
        auto const& h=u.host;
        if (u.port==443 && (h==L"qpic.y.qq.com" || h==L"y.qq.com" || h==L"qlogo.cn" ||
                            h.ends_with(L".qlogo.cn") || h.ends_with(L".gtimg.cn"))) return url;
    } catch (...) {}
    return {};
}
Playlist libraryItem(Json const& obj,bool owned) {
    Playlist p;
    p.id=numericId(obj,{L"tid",L"dissid",L"disstid",L"id"});
    p.owned=owned;
    p.title=displayText(get(obj,{L"dirName",L"title",L"dissname",L"name"}));
    if (p.title.empty()) p.title="未命名歌单";
    p.cover=artwork(get(obj,{L"bigpicUrl",L"picUrl",L"picurl",L"coverUrl",L"logo",L"albumPicUrl"}));
    p.creator=displayText(get(obj,{L"nick",L"nickname",L"host_nick"}));
    p.description=displayText(get(obj,{L"desc",L"description"}));
    p.count=boundedCount(number(obj,L"songNum",number(obj,L"songnum",number(obj,L"song_cnt"))));
    return p;
}
template<class Call>
vector<Playlist> libraryLists(const Session& session,bool owned,Call&& call) {
    if (!session.valid()) fail("请先登录 QQ 音乐再查看歌单");
    if (!owned && session.encUin.empty()) fail("请重新扫码登录后读取收藏歌单");
    vector<Playlist> result;
    std::unordered_set<string> seen;
    for (unsigned offset=0,page=0;offset<10000 && page<100;++page) {
        auto data=owned
            ? call("music.musicasset.PlaylistBaseRead","GetPlaylistByUin","{\"uin\":"+quote(session.profile.id)+"}")
            : call("music.musicasset.PlaylistFavRead","CgiGetPlaylistFavInfo","{\"uin\":"+quote(session.encUin)+
                   ",\"offset\":"+std::to_string(offset)+",\"size\":100}");
        auto rows=array(data,owned?L"v_playlist":L"v_list");
        if (!rows) fail("QQ 音乐没有返回歌单列表，请重试");
        auto before=result.size();
        bool recognized=false;
        for (auto const& row:rows) {
            if (row.ValueType()!=JsonValueType::Object) continue;
            auto obj=row.GetObject();
            if (owned && number(obj,L"dirId",number(obj,L"dirid"))==201) {
                recognized=true; // “我喜欢” has its own dedicated page.
                continue;
            }
            auto p=libraryItem(obj,owned);
            if (p.id.empty()) continue;
            recognized=true;
            if (owned && p.creator.empty()) p.creator=session.profile.name;
            if (seen.insert(p.id).second) result.push_back(std::move(p));
        }
        if (rows.Size() && !recognized) fail("QQ 音乐没有返回有效歌单，请重试");
        if (owned || !number(data,L"hasmore")) return result;
        if (!rows.Size() || result.size()==before) break;
        offset+=rows.Size();
    }
    fail("收藏歌单未能完整加载，请重试");
}
template<class Call>
vector<Track> libraryTracks(const Session& session,const Playlist& playlist,Call&& call) {
    if (!session.valid()) fail("请先登录 QQ 音乐再打开歌单");
    if (!positiveId(playlist.id)) fail("歌单编号无效，请刷新歌单列表");
    if (playlist.owned && session.encUin.empty()) fail("请重新扫码登录后打开自建歌单");
    vector<Track> result;
    std::int64_t total=0;
    const unsigned size=playlist.owned?100u:1000u;
    for (unsigned offset=0,page=0;offset<10000 && page<100;++page) {
        // An owned (especially private) list may be returned as an empty
        // shell by the public CGI. Request it using the owner's identity.
        auto args="{\"disstid\":"+playlist.id+",\"song_begin\":"+std::to_string(offset)+",\"song_num\":"+std::to_string(size);
        auto data=playlist.owned
            ? call("music.srfDissInfo.DissInfo","CgiGetDiss",args+
                ",\"dirid\":0,\"tag\":true,\"userinfo\":true,\"orderlist\":true,\"enc_host_uin\":"+quote(session.encUin)+"}")
            : call("music.srfDissInfo.aiDissInfo","uniform_get_Dissinfo",args+
                R"(,"userinfo":1,"tag":1,"orderlist":1,"onlysonglist":0,"enc_host_uin":""})");
        auto rows=array(data,L"songlist");
        if (!rows) fail("QQ 音乐没有返回这张歌单的歌曲，请重试");
        auto count=rows.Size();
        total=number(data,L"total_song_num",total);
        if (!count) {
            if (number(data,L"hasmore") || (total>offset && offset==0)) break;
            return result;
        }
        auto items=tracks(rows);
        // Offsets count the raw rows, not playable rows. Repeated songs are
        // intentional in a playlist, unlike account favourites.
        for (auto& t:items) result.push_back(std::move(t));
        offset+=count;
        if (total>0 && offset>=total) return result;
        if (!number(data,L"hasmore",total>offset || count==size)) return result;
    }
    fail("歌单歌曲未能完整加载，请刷新后重试");
}

// Public or saved playlists may only be served by the older QQ web CGI.
// No login state is ever sent to this endpoint, and owned/private lists
// never use it. Never return the first page silently as the full playlist.
template<class Call,class Send>
vector<Track> playlistSongs(const std::atomic_bool& stop,const Session& session,const Playlist& p,Call&& call,Send&& send) {
    if (p.owned || !positiveId(p.id) || (!session.valid() && !p.discovered))
        return libraryTracks(session,p,call);
    if (session.valid()) {
        try {
            auto result=libraryTracks(session,p,call);
            if (!result.empty() || !p.count) return result;
        } catch (const std::runtime_error&) {
            if (stop.load()) throw;
        }
    }
    auto url="https://c.y.qq.com/qzone/fcg-bin/fcg_ucc_getcdinfo_byids_cp.fcg?type=1&json=1&utf8=1&"
             "onlysong=0&new_format=1&format=json&outCharset=utf-8&disstid="+p.id;
    auto raw=send(stop,url,"","Referer: https://y.qq.com/\r\n",16*1024*1024,false);
    auto root=parse(raw.body);
    auto lists=array(root,L"cdlist");
    if (number(root,L"code",-1)!=0 || number(root,L"subcode")!=0 || !lists ||
        lists.Size()!=1 || lists.GetAt(0).ValueType()!=JsonValueType::Object)
        fail("这张歌单暂时无法打开");
    auto item=lists.GetAt(0).GetObject();
    auto id=numericId(item,{L"dissid",L"tid",L"disstid"});
    if (!id.empty() && id!=p.id) fail("歌单编号不一致，请刷新后重试");
    auto rows=array(item,L"songlist");
    if (!rows || number(item,L"total_song_num",number(item,L"songnum"))>rows.Size() || (!rows.Size() && p.count>0))
        fail("歌单未能完整加载，请刷新后重试");
    return tracks(rows);
}

// A heart click specifies the desired state, not "toggle". Treat the track
// supplied by a queue or adapter as untrusted: verify the MID / numeric pair
// against QQ before addressing the account's built-in Favourites directory.
// Heart actions use the authenticated QQ client contract, not the anonymous
// web application's ct=24. Keep this isolated from playback and search.
struct HeartRejected : std::runtime_error { using runtime_error::runtime_error; };
constexpr std::int64_t missingCode=-90000001;
std::int64_t heartStatus(Json const& obj,const wchar_t* name) {
    auto raw=field(obj,name);
    if (!raw || raw.ValueType()==JsonValueType::Boolean) return missingCode;
    return number(obj,name,missingCode);
}
template<class Send>
Json authenticatedEnvelope(const std::atomic_bool& stop,const Session& s,string_view module,string_view method,
                           string const& args,Send&& send) {
    if (!s.valid()) fail("请先用 QQ 扫码登录");
    const auto& id=s.profile.id;
    auto comm=authenticatedComm(s);
    auto body="{\"comm\":"+comm+",\"req_0\":{\"module\":"+quote(module)+",\"method\":"+quote(method)+
              ",\"param\":"+args+"}}";
    auto headers="Content-Type: application/json\r\nReferer: https://y.qq.com/\r\nCookie: uin="+id+
        "; qqmusic_uin="+id+"; qm_keyst="+s.key+"; qqmusic_key="+s.key+"\r\n";
    auto response=send(stop,kGateway,body,headers,2*1024*1024,false);
    return parse(response.body);
}
template<class Send>
Json heartRpc(const std::atomic_bool& stop,const Session& s,string_view module,string_view method,
              string const& args,Send&& send) {
    auto root=authenticatedEnvelope(stop,s,module,method,args,send);
    auto op=child(root,L"req_0"),data=child(op,L"data");
    auto outer=heartStatus(root,L"code"),code=heartStatus(op,L"code");
    auto sub=number(op,L"subcode"),inner=number(data,L"code"),detail=number(data,L"subcode");
    // Numeric protocol status only. Never log request contents or object IDs.
    diag::log("heart_rpc",outer,code,sub);
    if (inner || detail) diag::log("heart_data",inner,detail);
    if ((outer!=missingCode && outer!=0) || (code!=missingCode && code!=0) || sub || inner || detail)
        throw HeartRejected("QQ 音乐未接受请求");
    if (!data || outer==missingCode || code==missingCode) fail("QQ 音乐返回信息不完整");
    return data;
}

template<class Call>
void setSongLiked(const Session& session,const Track& t,bool wanted,Call&& call,
                  const std::atomic_bool* stop=nullptr) {
    if (!session.valid()) fail("请先登录 QQ 音乐");
    if (!validMid(t.id) || (!t.songId.empty() && !positiveId(t.songId)))
        fail("这首歌的编号无效，请刷新列表");
    // Stage 1: resolve; 2: initial state; 3: one mutation; 4: read back.
    diag::log("heart_stage",1);
    Track resolved;
    try {
        auto data=call("music.pf_song_detail_svr","get_song_detail_yqq",
            R"({"song_type":0,"song_mid":)"+quote(t.id)+",\"song_id\":"+quote(t.songId)+"}");
        resolved=parseTrack(child(data,L"track_info"));
    } catch (...) {
        diag::log("heart_fail",1,1);
        fail("暂时查不到这首歌，未修改「我喜欢」。");
    }
    if (resolved.id!=t.id || resolved.songId.empty() || (!t.songId.empty() && resolved.songId!=t.songId)) {
        diag::log("heart_fail",1,2);
        fail("歌曲信息不一致，未修改「我喜欢」。请刷新列表。");
    }
    auto check=[&] {
        auto state=call("music.musicasset.SongFavRead","IsSongFanByMid",
                        "{\"v_songMid\":["+quote(t.id)+"]}");
        auto flag=field(child(state,L"m_fan"),wide(t.id).c_str());
        if (!flag || flag.ValueType()!=JsonValueType::Boolean)
            fail("QQ 音乐没有返回喜欢状态");
        return flag.GetBoolean();
    };
    diag::log("heart_stage",2);
    try {
        if (check()==wanted) {diag::log("heart_ok",2);return;}
    } catch (...) {
        diag::log("heart_fail",2);
        fail("暂时读不到喜欢状态，未修改「我喜欢」。");
    }

    // Never retry the write. A missing acknowledgement, a different result
    // shape, or even a transport timeout can follow a successful mutation.
    enum class Ack { unknown, accepted, rejected };
    auto outcome=Ack::unknown;
    diag::log("heart_stage",3);
    try {
        auto ack=call("music.musicasset.PlaylistDetailWrite",wanted?"AddSonglist":"DelSonglist",
            R"({"dirId":201,"v_songInfo":[{"songId":)"+resolved.songId+R"(,"songType":0}]})");
        auto ret=heartStatus(ack,L"retCode");
        if (ret==missingCode) ret=heartStatus(ack,L"retcode");
        auto result=child(ack,L"result");
        diag::log("heart_ack",ret,result?1:0,ret==missingCode?0:1);
        if (ret!=missingCode && ret!=0) outcome=Ack::rejected;
        else if (ret==0 && result) outcome=Ack::accepted;
    } catch (const HeartRejected&) {
        outcome=Ack::rejected;
        diag::log("heart_ack_rejected");
    } catch (...) {
        diag::log("heart_ack_unknown");
    }

    // A successful UI change requires the authoritative state, not just HTTP
    // 200 or "retCode":0. Allow delayed replication with short read-only retries.
    auto started=steady_clock::now();
    bool stale=false;
    for (int attempt=0;attempt<3;++attempt) {
        if (stop && stop->load()) break;
        if (attempt && steady_clock::now()-started>std::chrono::seconds(2)) break;
        if (attempt && stop) Sleep(attempt==1?200:500);
        if (stop && stop->load()) break;
        diag::log("heart_stage",4,attempt+1);
        try {
            if (check()==wanted) {diag::log("heart_ok",4,attempt+1);return;}
            stale=true;
            diag::log("heart_stale",attempt+1);
        } catch (...) {
            diag::log("heart_read_failed",attempt+1);
        }
        if (outcome==Ack::rejected) break;
    }
    diag::log("heart_fail",4,int(outcome),stale?1:0);
    if (outcome==Ack::rejected) fail("QQ 音乐拒绝了这次修改，请稍后重试。");
    if (stale && outcome==Ack::accepted) fail("QQ 音乐已收到请求，但喜欢状态还没同步。请稍后刷新「我喜欢」。");
    fail("修改可能已生效，请先刷新「我喜欢」确认。");
}

// Public catalogues and comments use the web identity without cookies.
// The full playlist square has its own web client version.
template<class Send>
Json publicMusicRead(const std::atomic_bool& stop,string_view module,string_view method,const string& args,Send&& send) {
    constexpr auto squareWeb=R"({"format":"json","ct":24,"cv":2276,"platform":"wk_v17","inCharset":"utf-8","outCharset":"utf-8","notice":0,"needNewCode":1,"uin":"0"})";
    auto comm=method=="GetRecommendWhole"?squareWeb:R"({"ct":24,"cv":0})";
    auto body=string("{\"comm\":")+comm+R"(,"req_0":{"module":)"+quote(module)+",\"method\":"+quote(method)+
              ",\"param\":"+args+"}}";
    auto result=send(stop,kGateway,body,"Content-Type: application/json\r\nReferer: https://y.qq.com/\r\n",2*1024*1024,false);
    auto root=parse(result.body);
    auto op=child(root,L"req_0"), data=child(op,L"data");
    if (!data || number(root,L"code",-1)!=0 || number(op,L"code",-1)!=0 ||
        number(op,L"subcode")!=0 || number(data,L"code")!=0 || number(data,L"subcode")!=0)
        fail("QQ 音乐暂未返回可用数据，请稍后重试");
    return data;
}

// QQ gives album and artist records different field names depending on
// whether they came from desktop search, the web CGI, or the order history.
// Retain the raw MID for opening the result without a second registry lookup.
string catalogMid(Json const& obj,CatalogKind kind) {
    return kind==CatalogKind::Album?
        midAlias(obj,{L"mid",L"albummid",L"albumMID",L"albumMid",L"album_mid",L"pmid"}):
        midAlias(obj,{L"mid",L"singermid",L"singer_mid",L"singerMid",L"singerMID"});
}
string catalogSinger(Json const& obj) {
    return displayText(get(obj,{L"name",L"singername",L"singer_name",L"singerName",L"title"}));
}
Playlist catalogItem(Json const& obj,CatalogKind kind,const string& requested={}) {
    Playlist card;
    card.id=catalogMid(obj,kind);
    if (!requested.empty()) {
        if (!card.id.empty() && card.id!=requested) fail("音乐资料不匹配，请重新打开");
        card.id=requested;
    }
    if (!validMid(card.id)) return {};
    const bool album=kind==CatalogKind::Album;
    card.title=album?displayText(get(obj,{L"name",L"title",L"albumname",L"albumName",L"album_name"})):catalogSinger(obj);
    card.cover=artwork(get(obj,{album?L"albumPic":L"singerPic",L"picUrl",L"picurl"}));
    if (card.cover.empty())
        card.cover=string("https://y.gtimg.cn/music/photo_new/")+(album?"T002":"T001")+"R500x500M000"+card.id+".jpg?max_age=2592000";
    card.description=displayText(get(obj,{L"desc",L"description"}));
    card.count=boundedCount(number(obj,L"song_count",number(obj,L"songnum",number(obj,L"songNum",
                             number(obj,L"totalNum",number(obj,L"total"))))));
    if (album) {
        for (auto key:{L"singer",L"singer_list",L"singers"}) {
            auto singers=array(obj,key);
            if (!singers) continue;
            for (auto const& singer:singers) {
                if (singer.ValueType()!=JsonValueType::Object) continue;
                auto name=catalogSinger(singer.GetObject());
                if (name.empty()) continue;
                if (!card.creator.empty()) card.creator+=" / ";
                card.creator+=name;
            }
            if (!card.creator.empty()) break;
        }
        if (card.creator.empty()) card.creator=displayText(get(obj,{L"singerName",L"singername",L"singer_name",L"singer"}));
        auto date=displayText(get(obj,{L"publicTime",L"release_time",L"publishDate",L"aDate",L"time_public",L"pub_time"}));
        auto company=displayText(get(obj,{L"company"}));
        if (company.empty() || company=="未确定" || company=="未確定")
            company=displayText(get(child(obj,L"company_new"),{L"name"}));
        if (company=="未确定" || company=="未確定") company.clear();
        if (!date.empty() && !company.empty()) date+=" · ";
        date+=company;
        if (!date.empty()) card.description=date+(card.description.empty()?"":"\n"+card.description);
    } else if (auto n=boundedCount(number(obj,L"albumNum",number(obj,L"total_album"))); n>0) {
        card.creator=std::to_string(n)+" 张专辑";
    }
    return card;
}
template<class Send>
vector<Playlist> catalogSearch(const std::atomic_bool& stop,const Session& session,const string& query,
                               CatalogKind kind,Send&& send) {
    auto q=searchQuery(query);
    if (q.empty()) return {};
    auto decode=[kind](JsonArray const& rows) {
        if (!rows) fail("没有读到搜索结果，请稍后重试");
        vector<Playlist> cards;
        std::unordered_set<string> seen;
        for (auto const& value:rows) {
            if (value.ValueType()!=JsonValueType::Object) fail("音乐资料不完整，请稍后重试");
            auto card=catalogItem(value.GetObject(),kind);
            if (card.id.empty() || card.title.empty() || !seen.insert(card.id).second) continue;
            cards.push_back(std::move(card));
        }
        if (rows.Size() && cards.empty()) fail("搜索结果缺少可用的音乐资料");
        return cards;
    };
    return searchCategory(stop,session,q,kind,send,decode);
}

// In the web chart directory, 10005 means a song chart. Album, MV and
// client-only pages cannot be played as song lists, even when signed in.
constexpr int kSongChart=10005;
template<class Send>
vector<Playlist> chartDirectory(const std::atomic_bool& stop,Send&& send) {
    auto data=publicMusicRead(stop,"musicToplist.ToplistInfoServer","GetAll","{}",send);
    auto groups=array(data,L"group");
    if (!groups) fail("QQ 音乐没有返回排行榜目录");
    vector<Playlist> result;
    std::unordered_set<string> seen;
    for (auto const& group:groups) {
        if (group.ValueType()!=JsonValueType::Object) fail("排行榜分组格式有变化，请重试");
        auto entries=array(group.GetObject(),L"toplist");
        if (!entries) fail("没有读到分组里的排行榜，请重试");
        for (auto const& row:entries) {
            if (row.ValueType()!=JsonValueType::Object) fail("排行榜数据不完整，请重试");
            auto obj=row.GetObject();
            auto type=number(obj,L"recType",-1);
            if (type<0) fail("无法判断排行榜类型，请重试");
            if (type!=kSongChart) continue;
            Playlist p;
            p.id=numericId(obj,{L"topId",L"topid"});
            p.title=displayText(get(obj,{L"title"}));
            if (p.id.empty() || p.title.empty()) fail("排行榜缺少编号或名称，请重试");
            if (!seen.insert(p.id).second) continue;
            p.cover=artwork(get(obj,{L"headPicUrl",L"frontPicUrl",L"musichallPicUrl"}));
            p.creator=displayText(get(obj,{L"updateTime"}));
            p.description=displayText(get(obj,{L"intro"}));
            p.count=boundedCount(number(obj,L"totalNum"));
            result.push_back(std::move(p));
        }
    }
    return result;
}
template<class Send>
vector<Track> chartSongs(const std::atomic_bool& stop,const string& id,Send&& send) {
    if (!positiveId(id)) fail("排行榜编号无效，请刷新后重试");
    vector<Track> result;
    std::unordered_set<string> seen;
    string period;
    for (unsigned offset=0,page=0;page<20;++page) {
        // Empty period asks for the latest edition. Keep that edition for
        // subsequent pages rather than mixing two weekly charts on rollover.
        auto args="{\"topid\":"+id+",\"offset\":"+std::to_string(offset)+",\"num\":100,\"period\":"+quote(period)+"}";
        auto data=publicMusicRead(stop,"musicToplist.ToplistInfoServer","GetDetail",args,send);
        auto info=child(data,L"data");
        if (!info || number(info,L"recType")!=kSongChart) fail("这不是可播放的歌曲榜单");
        if ((field(info,L"topId") || field(info,L"topid")) && numericId(info,{L"topId",L"topid"})!=id)
            fail("排行榜编号不一致，请刷新后重试");
        auto edition=get(info,{L"period"});
        if (!edition.empty() && !period.empty() && edition!=period) fail("排行榜已更新，请重新打开");
        if (period.empty()) period=edition;
        auto rows=array(data,L"songInfoList");
        auto total=number(info,L"totalNum",-1);
        if (!rows || (!rows.Size() && (offset!=0 || total!=0))) fail("QQ 音乐没有返回榜单歌曲");
        auto songs=tracks(rows);
        auto before=result.size();
        for (auto& t:songs) if (seen.insert(t.id).second) result.push_back(std::move(t));
        if (rows.Size() && before==result.size()) break;
        offset+=rows.Size();
        if (total<=offset || rows.Size()<100) return result;
    }
    fail("排行榜没有完整加载，请重试");
}
vector<Playlist> squareItems(Json const& data,bool whole) {
    vector<Playlist> items;
    std::unordered_set<string> seen;
    auto append=[&](JsonArray const& rows) {
        if (!rows) fail("QQ 音乐没有返回推荐歌单列表");
        bool valid=false;
        for (auto const& row:rows) {
            if (row.ValueType()!=JsonValueType::Object) continue;
            auto item=row.GetObject();
            auto basic=child(child(item,L"Playlist"),L"basic");
            if (!basic) basic=child(item,L"basic");
            if (!basic) basic=item;
            auto p=libraryItem(basic,false);
            if (p.id.empty() || get(basic,{L"title",L"name",L"dissname"}).empty()) continue;
            valid=true;
            if (!seen.insert(p.id).second) continue;
            p.discovered=true;
            auto cover=artwork(get(child(basic,L"cover"),{L"default_url",L"big_url",L"medium_url",L"small_url"}));
            if (!cover.empty()) p.cover=std::move(cover);
            if (p.cover.empty()) p.cover=artwork(get(basic,{L"cover_url",L"imgurl",L"cover"}));
            auto author=displayText(get(child(basic,L"creator"),{L"nick",L"nickname",L"name"}));
            if (!author.empty()) p.creator=std::move(author);
            p.count=boundedCount(number(basic,L"song_cnt",number(basic,L"song_num",p.count)));
            items.push_back(std::move(p));
        }
        if (!valid && rows.Size()) fail("推荐歌单暂时无法读取，请重试");
    };
    if (whole) {
        if (auto head=array(child(data,L"HeadRsp"),L"List")) append(head);
        append(array(child(data,L"FeedRsp"),L"List"));
    } else append(array(data,L"List"));
    return items;
}
template<class Send>
vector<Playlist> discoverShelf(const std::atomic_bool& stop,Send&& send) {
    constexpr auto square="music.playlist.PlaylistSquare";
    try {
        auto data=publicMusicRead(stop,square,"GetRecommendWhole",
            R"({"IsReqHead":true,"IsReqFeed":true,"FeedReq":{"From":0,"Size":40}})",send);
        return squareItems(data,true);
    } catch (const TransportError&) { throw; }
      catch (const std::runtime_error&) {
        if (stop.load()) throw;
        diag::log("square_fallback");
    }
    auto data=publicMusicRead(stop,square,"GetRecommendFeed",R"({"From":0,"Size":40})",send);
    return squareItems(data,false);
}

struct CommentCursor {
    string song,sequence;
    string version="\"0\""; // raw JSON; the server distinguishes strings from numbers
    int page=0,total=0;
};
string versionLiteral(Json const& data) {
    auto v=field(data,L"TotalVer");
    if (!v || v.ValueType()==JsonValueType::Null) return "\"0\"";
    if ((v.ValueType()!=JsonValueType::String && v.ValueType()!=JsonValueType::Number) ||
        get(data,{L"TotalVer"}).size()>256 || get(data,{L"TotalVer"}).empty())
        fail("评论分页信息无效，请重新打开评论");
    return winrt::to_string(v.Stringify());
}
CommentCursor readCursor(const Track& t,const string& token) {
    CommentCursor state;
    if (token.empty()) {
        if (positiveId(t.songId)) state.song=t.songId;
        return state;
    }
    if (token.size()>4096) fail("评论分页信息已失效，请重新打开评论");
    auto obj=parse(token);
    state.song=numericId(obj,{L"song"});
    state.sequence=get(obj,{L"seq"});
    state.version=versionLiteral(obj);
    auto page=number(obj,L"page"),total=number(obj,L"total",-1);
    if (get(obj,{L"mid"})!=t.id || state.song.empty() || (positiveId(t.songId) && state.song!=t.songId) ||
        page<1 || page>10000000 || total<0 || state.sequence.empty() || state.sequence.size()>512)
        fail("评论已更新，请重新打开评论");
    state.page=int(page);
    state.total=boundedCount(total);
    return state;
}
string commentArgs(const CommentCursor& cursor,bool hot) {
    auto args=R"({"BizType":1,"BizId":)"+quote(cursor.song)+",\"PageSize\":25,\"PageNum\":"+
        std::to_string(cursor.page)+",\"LastCommentSeqNo\":"+quote(cursor.sequence)+",\"PicEnable\":1";
    if (hot) return args+R"(,"HotType":1,"WithAirborne":0})";
    return args+R"(,"FromCommentId":"","WithHot":0,"LastTotal":)"+std::to_string(cursor.total)+
           ",\"LastTotalVer\":"+cursor.version+"}";
}

vector<Comment> commentItems(Json const& list) {
    auto rows=array(list,L"Comments");
    if (!rows) fail("QQ 音乐没有返回评论列表，请稍后重试");
    std::unordered_set<string> seen;
    vector<Comment> result;
    for (auto const& row:rows) {
        if (row.ValueType()!=JsonValueType::Object) continue;
        auto obj=row.GetObject();
        Comment c;
        c.id=get(obj,{L"CmId"});
        if (c.id.empty() || !seen.insert(c.id).second) continue;
        c.name=displayText(get(obj,{L"Nick"}));
        if (c.name.empty()) c.name="QQ 音乐用户";
        c.avatar=artwork(get(obj,{L"Avatar"}));
        c.content=displayText(get(obj,{L"Content"}));
        c.timestamp=number(obj,L"PubTime");
        if (c.timestamp>100000000000LL) c.timestamp/=1000;
        if (c.timestamp<0 || c.timestamp>32503680000LL) c.timestamp=0;
        c.likes=boundedCount(number(obj,L"PraiseNum"));
        result.push_back(std::move(c));
    }
    if (rows.Size() && result.empty()) fail("QQ 音乐未返回有效评论，请重试");
    return result;
}
template<class Send>
CommentPage songComments(const std::atomic_bool& stop,const Track& t,const string& token,Send&& send) {
    if (!validMid(t.id)) fail("歌曲编号无效，无法查看评论");
    auto cursor=readCursor(t,token);
    if (cursor.song.empty()) {
        // Older saved queues only contain MIDs. Resolve once: the continuation
        // carries both identities, so subsequent pages don't need this lookup.
        auto info=publicMusicRead(stop,"music.pf_song_detail_svr","get_song_detail_yqq",
            R"({"song_type":0,"song_id":"","song_mid":)"+quote(t.id)+"}",send);
        auto track=parseTrack(child(info,L"track_info"));
        if (track.id!=t.id || !positiveId(track.songId)) fail("未找到这首歌的评论区");
        cursor.song=track.songId;
    }
    auto fetch=[&](bool hot) {
        return publicMusicRead(stop,"music.globalComment.CommentRead",hot?"GetHotCommentList":"GetNewCommentList",
                               commentArgs(cursor,hot),send);
    };
    CommentPage page;
    auto data=fetch(false),list=child(data,L"CommentList");
    page.latest=commentItems(list);
    page.total=boundedCount(number(list,L"Total",cursor.total));
    if (number(list,L"HasMore")) {
        auto rows=array(list,L"Comments");
        string seq;
        if (rows.Size() && rows.GetAt(rows.Size()-1).ValueType()==JsonValueType::Object)
            seq=get(rows.GetAt(rows.Size()-1).GetObject(),{L"SeqNo"});
        if (!seq.empty() && seq.size()<=512 && seq!=cursor.sequence) {
            page.next="{\"mid\":"+quote(t.id)+",\"song\":"+quote(cursor.song)+",\"seq\":"+quote(seq)+
                      ",\"page\":"+std::to_string(cursor.page+1)+",\"total\":"+std::to_string(page.total)+
                      ",\"TotalVer\":"+versionLiteral(data)+"}";
        }
    }
    if (cursor.page==0) {
        // Hot and latest are separate reads. A failed hot read should not
        // discard a perfectly good latest page or block further pagination.
        try { page.hot=commentItems(child(fetch(true),L"CommentList")); }
        catch (const std::runtime_error&) {
            if (stop.load()) throw;
            diag::log("comments_hot_unavailable");
        }
    }
    diag::log("comments_page",page.latest.size(),page.hot.size(),!page.next.empty());
    return page;
}

// qq-music-api normally returns a decoded response.lyric. Some versions return
// the parsed {lyric,lines:[{time:<ms>,txt:...}]} object instead. QQ's own
// legacy endpoint supplies Base64, occasionally in a JSONP envelope.
string_view trimLyrics(string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    if (s.starts_with("\xef\xbb\xbf")) s.remove_prefix(3);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return s;
}
string lyricUtf8(string_view bytes) {
    if (bytes.empty() || bytes.size()>2*1024*1024 || bytes.find('\0')!=string_view::npos) return {};
    if (MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,bytes.data(),int(bytes.size()),nullptr,0)>0)
        return string(bytes);
    auto n=MultiByteToWideChar(54936,MB_ERR_INVALID_CHARS,bytes.data(),int(bytes.size()),nullptr,0);
    if (!n) return {};
    std::wstring w(size_t(n),L'\0');
    if (!MultiByteToWideChar(54936,MB_ERR_INVALID_CHARS,bytes.data(),int(bytes.size()),w.data(),n)) return {};
    return winrt::to_string(w);
}
bool timedLrc(string_view text) {
    for (auto i=text.find('['); i!=string_view::npos; i=text.find('[',i+1)) {
        size_t j=i+1;
        while (j<text.size() && j<=i+3 && text[j]>='0' && text[j]<='9') ++j;
        if (j==i+1 || j+3>=text.size() || text[j++]!=':') continue;
        if (text[j]<'0' || text[j]>'5' || text[j+1]<'0' || text[j+1]>'9') continue;
        j+=2;
        if (text[j]=='.') {
            ++j;
            while (j<text.size() && text[j]>='0' && text[j]<='9') ++j;
        }
        if (j<text.size() && text[j]==']') return true;
    }
    return false;
}
string normalizedLrc(string_view raw) {
    if (raw.empty() || raw.size()>2*1024*1024) return {};
    string decoded;
    if (raw.size()>=8 && raw.find_first_not_of(
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/= \t\r\n")==string_view::npos) {
        DWORD n=0;
        if (CryptStringToBinaryA(raw.data(),DWORD(raw.size()),CRYPT_STRING_BASE64,nullptr,&n,nullptr,nullptr) && n) {
            decoded.resize(n);
            if (CryptStringToBinaryA(raw.data(),DWORD(raw.size()),CRYPT_STRING_BASE64,
                                     reinterpret_cast<BYTE*>(decoded.data()),&n,nullptr,nullptr)) {
                decoded.resize(n);
                // Do not display encoded blobs or random binary as lyric text.
                if (decoded.find('[')==string::npos && decoded.find("&#")==string::npos) return {};
                raw=decoded;
            }
        }
    }
    return displayText(lyricUtf8(raw),true);
}
string displayText(string_view text,bool lyric) {
    string out;
    out.reserve(text.size());
    for (size_t i=0;i<text.size();++i) {
        char c=text[i];
        if (c=='&' && i+2<text.size() && text[i+1]=='#') {
            auto end=string_view(text).substr(i,12).find(';');
            if (end!=string_view::npos && end>2) {
                char const* first=text.data()+i+2;
                char const* last=text.data()+i+end;
                int base=10;
                if (*first=='x' || *first=='X') {++first; base=16;}
                unsigned cp=0;
                auto code=std::from_chars(first,last,cp,base);
                if (code.ec==std::errc() && code.ptr==last && cp>0 && cp<=0x10ffff && !(cp>=0xd800 && cp<=0xdfff)) {
                    if (cp<=127) out+=char(cp);
                    else {
                        std::wstring w;
                        if (cp<65536) w+=wchar_t(cp);
                        else {cp-=65536;w+=wchar_t(0xd800+(cp>>10));w+=wchar_t(0xdc00+(cp&1023));}
                        out+=winrt::to_string(w);
                    }
                    i+=end; continue;
                }
            }
        }
        if (lyric && c=='\\' && i+1<text.size() && (text[i+1]=='r' || text[i+1]=='n')) {
            c=text[++i]=='r'?'\r':'\n';
        }
        out+=c;
    }
    // Normalize CR, leading spaces and HTML line breaks before main's parser.
    string result;
    result.reserve(out.size());
    bool start=true;
    for (size_t i=0;i<out.size();++i) {
        char c=out[i];
        if (c=='<') {
            auto x=string_view(out).substr(i);
            size_t length=x.starts_with("<br>")?4:x.starts_with("<br/>")?5:x.starts_with("<br />")?6:0;
            if (length) { i+=length-1; c='\n'; }
        }
        if (c=='\r') {if(i+1<out.size() && out[i+1]=='\n') ++i; c='\n';}
        if (start && (c==' ' || c=='\t')) continue;
        if (start && string_view(out).substr(i).starts_with("\xef\xbb\xbf")) {i+=2;continue;}
        result+=c;
        start=c=='\n';
    }
    return cleanText(string(trimLyrics(result)));
}
string lyricRows(JsonArray const& lines) {
    if (!lines) return {};
    string lrc;
    for (auto item:lines) {
        if (item.ValueType()==JsonValueType::String) {
            lrc+=winrt::to_string(item.GetString())+'\n';
        } else if (item.ValueType()==JsonValueType::Object) {
            auto row=item.GetObject();
            auto ms=number(row,L"time",number(row,L"startTime",-1));
            auto text=get(row,{L"txt",L"text",L"content",L"lyric"});
            if (ms<0 || ms>43200000 || text.empty()) continue;
            char tag[32]{};
            std::snprintf(tag,sizeof(tag),"[%02d:%02d.%03d]",int(ms/60000),int(ms/1000%60),int(ms%1000));
            lrc+=tag+text+'\n';
        }
        if (lrc.size()>2*1024*1024) fail("歌词内容过长");
    }
    return normalizedLrc(lrc);
}
string lyricField(Json const& obj,int depth=0) {
    if (!obj || depth>4) return {};
    auto code=number(obj,L"code");
    if ((code!=0 && code!=200) || number(obj,L"subcode")!=0 || number(obj,L"retcode")!=0)
        fail("歌词暂时无法获取");
    string plain;
    for (auto key : {L"lyric",L"lrc",L"lines",L"lyrics",L"response",L"data"}) {
        auto value=field(obj,key);
        if (!value) continue;
        string decoded;
        switch(value.ValueType()) {
        case JsonValueType::String: decoded=normalizedLrc(winrt::to_string(value.GetString()));break;
        case JsonValueType::Array: decoded=lyricRows(value.GetArray());break;
        case JsonValueType::Object: decoded=lyricField(value.GetObject(),depth+1);break;
        default: break;
        }
        if (timedLrc(decoded)) return decoded;
        if (plain.empty()) plain=std::move(decoded);
    }
    return plain;
}
// The v8 album and order services occasionally return GB18030 or wrap
// a JSON object in a callback. Treat it as data, never as executable script.
Json catalogCgi(string_view raw) {
    auto data=trimLyrics(raw);
    if (!data.starts_with('{')) {
        auto open=data.find('(');
        if (!open || open==string_view::npos || open>80 ||
            data.substr(0,open).find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.$")!=string_view::npos)
            fail("QQ 音乐返回的资料无法读取");
        if (data.ends_with(';')) data.remove_suffix(1);
        data=trimLyrics(data);
        if (!data.ends_with(')')) fail("QQ 音乐返回的资料不完整");
        data=data.substr(open+1,data.size()-open-2);
    }
    auto root=parse(lyricUtf8(data));
    auto result=child(root,L"data");
    if (!result || heartStatus(root,L"code")!=0 ||
        (field(root,L"subcode") && heartStatus(root,L"subcode")!=0) ||
        (field(result,L"code") && heartStatus(result,L"code")!=0) ||
        (field(result,L"subcode") && heartStatus(result,L"subcode")!=0))
        fail("QQ 音乐暂未返回资料，请稍后重试");
    return result;
}
string catalogHeaders(const Session& session) {
    string headers="Referer: https://y.qq.com/\r\n";
    if (session.valid()) {
        const auto& id=session.profile.id;
        headers+="Cookie: uin="+id+"; qqmusic_uin="+id+"; qm_keyst="+session.key+
                 "; qqmusic_key="+session.key+"\r\n";
    }
    return headers;
}
template<class Send>
CatalogDetail catalogAlbum(const std::atomic_bool& stop,const Session& session,const string& mid,Send&& send) {
    if (!validMid(mid)) fail("专辑编号无效，请重新搜索");
    const auto url="https://c.y.qq.com/v8/fcg-bin/fcg_v8_album_info_cp.fcg?format=json&outCharset=utf-8&albummid="+mid;
    auto data=catalogCgi(send(stop,url,{},catalogHeaders(session),2*1024*1024,false).body);
    CatalogDetail result;
    result.info=catalogItem(data,CatalogKind::Album,mid);
    auto list=array(data,L"list");
    if (!list) list=array(data,L"songlist");
    result.tracks=tracks(list);
    if (!result.tracks.empty()) {
        if (result.info.creator.empty()) result.info.creator=result.tracks.front().artist;
        if (result.info.title.empty()) result.info.title=result.tracks.front().album;
    } else if (result.info.count) fail("没有读到专辑里的歌曲，请重试");
    if (!result.info.count) result.info.count=boundedCount(result.tracks.size());
    for (auto& song:result.tracks) {
        if (song.album.empty()) song.album=result.info.title;
        if (song.albumMid.empty()) song.albumMid=mid;
        if (song.cover.empty()) song.cover=result.info.cover;
        if (song.artist.empty()) song.artist=result.info.creator;
    }
    return result;
}
template<class Send>
CatalogDetail catalogArtist(const std::atomic_bool& stop,const Session& session,const string& mid,Send&& send) {
    if (!validMid(mid)) fail("歌手编号无效，请重新搜索");
    constexpr auto module="music.web_singer_info_svr", method="get_singer_detail_info";
    const auto args=R"({"sort":5,"singermid":)"+quote(mid)+R"(,"sin":0,"num":50})";
    auto data=session.valid()?checkedResult(authenticatedEnvelope(stop,session,module,method,args,send),L"req_0")
                             :publicMusicRead(stop,module,method,args,send);
    CatalogDetail result;
    result.info=catalogItem(child(data,L"singer_info"),CatalogKind::Artist,mid);
    result.tracks=tracks(array(data,L"songlist"));
    result.info.count=boundedCount(number(data,L"total_song",result.tracks.size()));
    if (result.tracks.empty() && result.info.count) fail("没有读到歌手的热门歌曲，请重试");
    if (auto n=boundedCount(number(data,L"total_album")); n>0) result.info.creator=std::to_string(n)+" 张专辑";
    return result;
}
// This catalogue method expects web comm, including when the listener has
// signed in. Never send their mobile identity or cookies to this RPC.
template<class Send>
vector<Playlist> catalogArtistAlbums(const std::atomic_bool& stop,const string& mid,Send&& send) {
    if (!validMid(mid)) fail("歌手编号无效，请重新搜索");
    vector<Playlist> result;
    std::unordered_set<string> seen;
    for (unsigned page=0,offset=0;page<100;++page) {
        if (stop.load()) fail("请求已取消");
        auto args=R"({"sort":5,"singermid":)"+quote(mid)+",\"begin\":"+std::to_string(offset)+",\"num\":50}";
        auto data=publicMusicRead(stop,"music.musichallAlbum.AlbumListServer","GetAlbumList",args,send);
        auto rows=array(data,L"albumList");
        if (!rows) rows=array(data,L"albumlist");
        const auto total=number(data,L"total",-1);
        if (!rows || (rows.Size()==0 && total>offset)) fail("歌手专辑列表不完整，请稍后重试");
        auto before=result.size();
        for (auto const& row:rows) {
            if (row.ValueType()!=JsonValueType::Object) fail("专辑资料不完整，请重试");
            auto card=catalogItem(row.GetObject(),CatalogKind::Album);
            if (card.id.empty() || card.title.empty() || !seen.insert(card.id).second) continue;
            result.push_back(std::move(card));
        }
        offset+=rows.Size();
        if (rows.Size() && before==result.size()) break;
        if (total<=offset) return result;
    }
    fail("歌手专辑没有完整加载，请重试");
}

template<class Send>
vector<Track> personalFMBatch(const std::atomic_bool& stop,const Session& session,Send&& send) {
    if (!session.valid()) fail("请先登录 QQ 音乐再听私人电台");
    auto root=authenticatedEnvelope(stop,session,"music.radioProxy.MbTrackRadioSvr","get_radio_track",
        R"({"id":99,"firstplay":1,"num":15})",send);
    return tracks(array(checkedResult(root,L"req_0"),L"tracks"));
}

// Only read the signed-in account's existing library. Every page is isolated
// from redirects and adapter settings. Empty purchases are legitimate only
// when the service explicitly reports a zero total.
template<class Item,class Decode,class Send,class Check>
vector<Item> purchasedLibrary(const std::atomic_bool& stop,const Session& session,bool albums,
                              Decode decode,Send&& send,Check check) {
    if (!session.valid()) fail("请先登录 QQ 音乐再查看已购音乐");
    const auto token=hashToken(session.key,5381);
    auto prefix=string("https://c.y.qq.com/shop/fcgi-bin/fcg_get_order?from=1&cmd=sales_album&type=")+
        (albums?"1":"2")+"&uin="+session.profile.id+
        "&num=100&platform=yqq&ct=24&cv=4747474&inCharset=utf-8&notice=0&needNewCode=1&format=json&outCharset=utf-8"+
        "&g_tk="+token+"&g_tk_new_20200303="+token+"&start=";
    const auto key=albums?L"albumlist":L"songlist";
    const auto headers=catalogHeaders(session);
    vector<Item> result;
    std::unordered_set<string> seen;
    for (int offset=0,page=0;page<1000;++page) {
        if (stop.load()) fail("请求已取消");
        check();
        auto raw=send(stop,prefix+std::to_string(offset),{},headers,2*1024*1024,false);
        check();
        auto data=catalogCgi(raw.body);
        auto total=heartStatus(data,L"total");
        if (total<0 || total>100000 || offset>total) fail("已购音乐数量不对，请刷新");
        auto rows=array(data,key);
        if (!rows) {
            auto value=field(data,key);
            if (!total && (!value || value.ValueType()==JsonValueType::Null)) return {};
            fail("已购音乐列表不完整，请稍后重试");
        }
        if (rows.Size()>100 || (!rows.Size() && offset<total) || (offset+rows.Size()>total))
            fail("已购音乐列表有变化，请刷新后重试");
        const auto before=result.size();
        for (auto const& row:rows) {
            if (row.ValueType()!=JsonValueType::Object) fail("有一项已购音乐资料无法读取");
            auto item=decode(row.GetObject());
            if (seen.insert(item.id).second) result.push_back(std::move(item));
        }
        offset+=int(rows.Size());
        if (offset>=total) {
            check();
            return result;
        }
        if (before==result.size()) break;
    }
    fail("已购音乐没有完整加载，请重试");
}
Track purchasedTrack(Json const& obj) {
    auto t=parseTrack(obj);
    if (!validMid(t.id) || t.songId.empty() || t.title.empty()) fail("有一首已购歌曲资料不完整");
    return t;
}
Playlist purchasedAlbum(Json const& obj) {
    auto card=catalogItem(obj,CatalogKind::Album);
    if (card.id.empty() || card.title.empty() || numericId(obj,{L"id",L"albumid",L"albumID",L"album_id"}).empty())
        fail("有一张已购专辑资料不完整");
    return card;
}

string parseLyrics(string_view raw) {
    raw=trimLyrics(raw);
    if (raw.empty()) return {};
    if (raw.front()=='[' && raw.size()>1 && (raw[1]=='{' || raw[1]=='"'))
        return lyricRows(JsonArray::Parse(winrt::to_hstring(raw)));
    if (raw.front()=='[' || raw.starts_with("&#91;")) return normalizedLrc(raw);
    if (raw.front()!='{') {
        auto open=raw.find('(');
        if (open==string_view::npos || open==0 || open>80 ||
            raw.substr(0,open).find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.$")!=string_view::npos)
            fail("歌词格式无法读取");
        if (raw.ends_with(';')) raw.remove_suffix(1);
        raw=trimLyrics(raw);
        if (!raw.ends_with(')')) fail("歌词响应不完整");
        raw=raw.substr(open+1,raw.size()-open-2);
    }
    return lyricField(parse(lyricUtf8(raw)));
}

string parseStream(string_view raw, string const& mid) {
    auto sources=child(child(parse(raw),L"data"),L"playUrl");
    auto url=get(child(sources,wide(mid).c_str()),{L"url"});
    if (url.empty()) fail("这首歌暂时无法播放，请换一首");
    if (!validStream(url)) fail("音乐服务返回了未知的播放地址");
    return url;
}
// A missing rendition is not a transport failure. Only URLs explicitly
// granted to this session and this song are candidates for playback.
string authorizedUrl(Json const& data, string const& mid, bool hiRes=false) {
    if (!data) return {}; // Explicit rendition refusal.
    auto items=array(data,L"midurlinfo");
    auto servers=array(data,L"sip");
    if (!items) fail("QQ 音乐没有返回播放信息");
    for (auto const& item:items) {
        if (item.ValueType()!=JsonValueType::Object) continue;
        auto info=item.GetObject();
        auto id=get(info,{L"songmid"});
        if (!id.empty() && id!=mid) continue;
        if (number(info,L"result")!=0 || number(info,L"code")!=0) continue;
        auto path=get(info,{L"purl"});
        if (path.empty()) continue;
        if (hiRes && (path.starts_with("//") || path.find(':')!=string::npos ||
                      playback_quality::rendition(path)!="hires")) continue;
        if (validStream(path)) return path;
        if (path.find(':')!=string::npos || path.find('\\')!=string::npos || path.starts_with("//")) continue;
        if (path.front()=='/') path.erase(0,1);
        if (path.empty() || path.front()=='?') continue;
        string backup;
        if (servers) for (auto const& v:servers) {
            if (v.ValueType()!=JsonValueType::String) continue;
            auto domain=winrt::to_string(v.GetString());
            if (!validStream(domain) || domain.find('?')!=string::npos) continue;
            if (!domain.ends_with('/')) domain+='/';
            auto url=domain+path;
            if (!validStream(url)) continue;
            if (domain.starts_with("https://")) return url;
            if (backup.empty() || backup.starts_with("http://ws")) backup=std::move(url);
        }
        if (!backup.empty()) return backup;
        auto defaultUrl="https://isure.stream.qqmusic.qq.com/"+path;
        if (validStream(defaultUrl)) return defaultUrl;
    }
    return {};
}

struct StreamQuery { string_view module, method; string args; };
StreamQuery streamQuery(const playback_quality::Format& f, const string& mid, const string& media,
                        const string& user, const string& guid) {
    const auto filename=string(f.prefix)+mid+media+string(f.extension);
    auto params="{\"filename\":["+quote(filename)+"],\"songmid\":["+quote(mid)+
        "],\"songtype\":[0],\"uin\":"+quote(user)+",\"guid\":"+quote(guid);
    if (f.key=="hires")
        return {"vkey.GetVkeyServer","CgiGetVkey",params+",\"loginflag\":1,\"platform\":\"20\"}"};
    return {"music.vkey.GetVkey","UrlGetVkey",params+",\"ctx\":0}"};
}

// Verify Hi-Res using FLAC STREAMINFO, not the requested filename. Never
// send credentials or follow redirects to a CDN. A 200 ignoring Range is
// bounded too; connection/cancellation errors must not trigger more calls.
string_view inspectHighResolution(const std::atomic_bool& stop, const string& url) {
    if (!validStream(url)) return {};
    if (stop.load()) fail("请求已取消");
    const auto u=crack(url);
    Handle session(WinHttpOpen(L"NeteaseMusic/0.1",WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                               WINHTTP_NO_PROXY_NAME,WINHTTP_NO_PROXY_BYPASS,0));
    if (!WinHttpSetTimeouts(session.h,3000,3000,4000,5000)) fail("无法设置音频超时");
    Handle conn(WinHttpConnect(session.h,u.host.c_str(),u.port,0));
    Handle req(WinHttpOpenRequest(conn.h,L"GET",u.target.c_str(),nullptr,WINHTTP_NO_REFERER,
                                  WINHTTP_DEFAULT_ACCEPT_TYPES,u.tls?WINHTTP_FLAG_SECURE:0));
    DWORD off=WINHTTP_DISABLE_COOKIES|WINHTTP_DISABLE_REDIRECTS|WINHTTP_DISABLE_AUTHENTICATION;
    if (!WinHttpSetOption(req.h,WINHTTP_OPTION_DISABLE_FEATURE,&off,sizeof(off))) fail("无法隔离音频请求");
    if (!WinHttpSendRequest(req.h,L"Range: bytes=0-65535\r\n",DWORD(-1),nullptr,0,0,0) ||
        !WinHttpReceiveResponse(req.h,nullptr)) throw TransportError("无法连接音频服务");
    DWORD status=0,n=sizeof(status);
    if (!WinHttpQueryHeaders(req.h,WINHTTP_QUERY_STATUS_CODE|WINHTTP_QUERY_FLAG_NUMBER,
                             nullptr,&status,&n,nullptr)) throw TransportError("无法读取音频状态");
    if (status!=200 && status!=206) return {};
    const auto deadline=steady_clock::now()+std::chrono::seconds(6);
    string data(65536,'\0');
    DWORD count=0;
    while (count<data.size()) {
        if (stop.load()) fail("请求已取消");
        if (steady_clock::now()>=deadline) throw TransportError("音频请求超时");
        if (!WinHttpReadData(req.h,data.data()+count,DWORD(data.size()-count),&n))
            throw TransportError("音频连接中断");
        if (!n) break;
        count+=n;
        auto prefix=string_view(data.data(),count);
        if (count>=42 && (!prefix.starts_with("ID3") || !playback_quality::flacLevel(prefix).empty())) break;
    }
    return playback_quality::flacLevel(string_view(data.data(),count));
}
} // namespace

struct Provider::State {
    std::atomic<std::int64_t> retryLyricsAt{0};
    explicit State(string endpoint) : api(std::move(endpoint)) {}
    const string api;
    mutable std::mutex mutex;
    std::mutex refreshMutex;
    std::mutex likeWrite;
    std::mutex playlistWrite;
    std::atomic_bool stop{false};
    bool loaded=false;
    bool refreshFailed=false;
    Session session;
    string challenge;
    steady_clock::time_point deadline{};
    std::uint64_t revision{};
    std::uint64_t accountGen{1};
    std::uint64_t sessionVersion{};
    Session snapshotRaw() {
        std::scoped_lock lock(mutex);
        if (!loaded) {
            session=loadSession();
            session.accountGen=accountGen;
            loaded=true;
            refreshFailed=false;
        }
        return session;
    }
    Session renew(const Session& prior, bool force) {
        if (stop.load() || !prior.canRefresh()) return {};
        std::scoped_lock refreshLock(refreshMutex);
        std::uint64_t version{};
        {
            std::scoped_lock lock(mutex);
            if (session.accountGen != prior.accountGen || session.profile.id != prior.profile.id) return {};
            if (session.key != prior.key) return session.valid() ? session : Session{};
            if (!force && refreshFailed) return {};
            version = sessionVersion;
        }
        Session renewed;
        try {
            renewed = refreshSession(stop, prior, request);
        } catch (...) {
            diag::log("session_refresh_fail");
            std::scoped_lock lock(mutex);
            if (sessionVersion == version && session.sameCredential(prior)) refreshFailed = true;
            return {};
        }
        std::scoped_lock lock(mutex);
        if (stop.load() || sessionVersion != version || !session.sameCredential(prior) || session.accountGen != prior.accountGen)
            return session.valid() ? session : Session{};
        renewed.accountGen = accountGen;
        session = std::move(renewed);
        refreshFailed = false;
        ++sessionVersion;
        saveSession(session);
        diag::log("session_refresh_ok");
        return session;
    }
    Session current(bool forceRefresh = false) {
        auto s = snapshotRaw();
        if (s.valid()) return s;
        if (s.canRefresh()) return renew(s, forceRefresh);
        return {};
    }
    // Validate before and after every request. Never hold mutex during I/O or
    // return a previous account's library after logout/account switching.
    // An in-place key renewal for the same account preserves accountGen.
    void checkAccount(const Session& s) {
        if (stop.load()) fail("请求已取消");
        auto active=snapshotRaw();
        if (!active.hasIdentity() || active.profile.id!=s.profile.id || active.accountGen!=s.accountGen)
            fail("账号已变更，请刷新后重试");
    }
    Json rpcRetry(Session& s, string_view module, string_view method, const string& args, bool playback=false) {
        try {
            return rpc(stop, s, module, method, args, playback);
        } catch (const CredentialRejected&) {
            if (!s.canRefresh()) fail("QQ 音乐登录已过期，请重新扫码");
            auto renewed = renew(s, true);
            if (!renewed.valid()) fail("QQ 音乐登录续期失败，请重新扫码");
            s = std::move(renewed);
            return rpc(stop, s, module, method, args, playback);
        }
    }
    auto libraryCall(Session s) {
        return [this,s=std::move(s)](string_view module,string_view method,const string& args) mutable {
            checkAccount(s);
            auto result=rpcRetry(s,module,method,args);
            checkAccount(s);
            return result;
        };
    }
};
Provider::Provider(string baseUrl) {
    while (baseUrl.ends_with('/')) baseUrl.pop_back();
    if (baseUrl.empty()) baseUrl=kDefaultApi;
    auto endpoint=crack(baseUrl);
    if (baseUrl.find('?')!=string::npos || (!endpoint.tls &&
        endpoint.host!=L"localhost" && endpoint.host!=L"127.0.0.1" && endpoint.host!=L"::1"))
        fail("API 地址请使用本机 HTTP 或 HTTPS");
    state_=std::make_shared<State>(std::move(baseUrl));
}
Provider::~Provider() = default;
std::shared_ptr<IMusicProvider> makeMusicProvider(std::string baseUrl) {
    return std::make_shared<Provider>(std::move(baseUrl));
}
Account Provider::account() const {
    Apartment apartment;
    return state_->current(true).profile;
}
Account Provider::refreshAccountProfile() const {
    Apartment apartment;
    auto s=state_->current(true);
    if(!s.valid())return {};
    const auto info=state_->libraryCall(s)("music.UserInfo.userInfoServer","GetLoginUserInfo","{}");
    auto updated=s.profile;
    mergeAccountProfile(updated,info);
    std::scoped_lock lock(state_->mutex);
    auto& active=state_->session;
    if(state_->stop || !active.valid() || active.profile.id!=s.profile.id || active.accountGen!=s.accountGen)return {};
    if(updated.name!=active.profile.name || updated.avatar!=active.profile.avatar) {
        active.profile=updated;
        saveSession(active); // Profile enrichment must not invalidate sign-in.
    }
    return updated;
}
void Provider::cancelPending() noexcept {
    state_->stop.store(true);
}
void Provider::logout() {
    std::scoped_lock lock(state_->mutex);
    state_->loaded=true;
    state_->session={};
    state_->refreshFailed=false;
    state_->challenge.clear();
    ++state_->revision;
    ++state_->accountGen;
    ++state_->sessionVersion;
    if (!CredDeleteW(kStored,CRED_TYPE_GENERIC,0) && GetLastError()!=ERROR_NOT_FOUND)
        fail("本次会话已退出，但无法删除 Windows 中保存的登录，请稍后重试");
}
void Provider::cancelLogin() {
    std::scoped_lock lock(state_->mutex);
    ++state_->revision;
    state_->challenge.clear();
}
Login Provider::beginLogin() {
    std::uint64_t rev;
    {
        std::scoped_lock lock(state_->mutex);
        rev=++state_->revision;
        state_->challenge.clear();
    }
    auto url=string("https://xui.ptlogin2.qq.com/ssl/ptqrshow?appid=716027609&e=2&l=M&s=3&d=72&v=4&t=")+
        nonce()+"&daid=383&pt_3rd_aid=100497308&u1="+escaped(kJump);
    auto r=request(state_->stop,url,{},{},65536,true);
    auto sig=cookie(r,"qrsig","ptlogin2.qq.com");
    if (r.code!=200 || r.body.size()<24 || !r.body.starts_with("\x89PNG\r\n\x1a\n")) fail("没有取到 QQ 登录二维码");
    std::scoped_lock lock(state_->mutex);
    if (state_->stop || rev!=state_->revision) return {{}, "扫码已取消",false,true};
    state_->challenge=std::move(sig);
    state_->deadline=steady_clock::now()+std::chrono::seconds(120);
    return {vector<unsigned char>(r.body.begin(),r.body.end()),"请用手机 QQ 扫码并确认登录",false,false};
}
Login Provider::pollLogin() {
    Apartment apartment;
    string sig;
    std::uint64_t rev;
    Login stale{{},"二维码已过期，请刷新",false,true};
    {
        std::scoped_lock lock(state_->mutex);
        if (state_->challenge.empty() || steady_clock::now()>=state_->deadline) return stale;
        sig=state_->challenge; rev=state_->revision;
    }
    auto url=string("https://xui.ptlogin2.qq.com/ssl/ptqrlogin?u1=")+escaped(kJump)+
        "&from_ui=1&aid=716027609&daid=383&pt_3rd_aid=100497308&ptqrtoken="+hashToken(sig,0);
    auto r=request(state_->stop,url,{},"Cookie: qrsig="+sig+"\r\n",16384,true);
    auto f=statusFields(r.body);
    int scanCode=0;std::from_chars(f[0].data(),f[0].data()+f[0].size(),scanCode);diag::log("qr_poll",scanCode);
    {
        std::scoped_lock lock(state_->mutex);
        if (state_->stop || rev!=state_->revision || steady_clock::now()>=state_->deadline) return stale;
        if (f[0]=="66") return {{},"请用手机 QQ 扫码",false,false};
        if (f[0]=="67") return {{},"已扫码，请在手机上确认",false,false};
        state_->challenge.clear();
        if (f[0]=="65") return stale;
        if (f[0]!="0") return {{},"QQ 未确认登录，请刷新后重试",false,true};
    }
    auto session=exchangeLogin(state_->stop,f[2],request);
    std::scoped_lock lock(state_->mutex);
    if (state_->stop || rev!=state_->revision || steady_clock::now()>=state_->deadline) return stale;
    ++state_->revision;
    ++state_->accountGen;
    ++state_->sessionVersion;
    if (!CredDeleteW(kStored,CRED_TYPE_GENERIC,0) && GetLastError()!=ERROR_NOT_FOUND)
        fail("无法替换上次保存的会话，请先退出账号");
    session.accountGen=state_->accountGen;
    state_->session=std::move(session);
    state_->refreshFailed=false;
    state_->loaded=true;
    bool saved=saveSession(state_->session);
    return {{},saved?"登录成功":"登录成功，本次仅在应用内有效",true,false};
}
vector<Track> Provider::recommend() const {
    Apartment apartment;
    auto s=state_->current();
    if (s.valid()) {
        auto rec=state_->rpcRetry(s,"music.srfDissInfo.aiDissInfo","uniform_get_Dissinfo",
            R"({"dirid":202,"optype":3,"tag":1,"userinfo":0,"pic_dpi":300})");
        return tracks(array(rec,L"songlist"));
    }
    auto body=request(state_->stop,state_->api+"/getRecommend").body;
    auto songs=parseRecommend(body);
    if (!songs.empty()) return songs;
    auto list=recommendedListId(body);
    if (list.empty()) return {};
    return parsePlaylist(request(state_->stop,state_->api+"/getSongListDetail?disstid="+list).body);
}
vector<Playlist> Provider::charts() const {
    Apartment apartment;
    return chartDirectory(state_->stop,request);
}
vector<Track> Provider::chartTracks(const string& id) const {
    Apartment apartment;
    return chartSongs(state_->stop,id,request);
}
vector<Playlist> Provider::discoverPlaylists() const {
    Apartment apartment;
    return discoverShelf(state_->stop,request);
}
vector<Track> Provider::liked() const {
    Apartment apartment;
    auto s=state_->current();
    if (!s.valid() || s.encUin.empty()) fail("请重新扫码登录后读取 QQ 音乐的喜欢列表");
    vector<Track> result;
    std::unordered_set<string> seen;
    for (unsigned offset=0;offset<100000;) {
        state_->checkAccount(s);
        auto param=string(R"({"disstid":0,"dirid":201,"tag":true,"song_num":100,"userinfo":true,"orderlist":true,"enc_host_uin":)")+
            quote(s.encUin)+",\"song_begin\":"+std::to_string(offset)+"}";
        auto data=state_->rpcRetry(s,"music.srfDissInfo.DissInfo","CgiGetDiss",param);
        auto rows=array(data,L"songlist");
        auto page=tracks(rows);
        auto before=result.size();
        for (auto& t:page) if (seen.insert(t.id).second) result.push_back(std::move(t));
        offset+=rows.Size();
        auto total=number(data,L"total_song_num");
        if ((total>0 && offset>=total) || !number(data,L"hasmore",total>offset)) {
            state_->checkAccount(s);
            return result;
        }
        if (!rows.Size() || result.size()==before) break;
    }
    fail("喜欢列表没能完整加载，请重试");
}
void Provider::setLiked(const Track& t,bool liked) const {
    Apartment apartment;
    std::unique_lock lock(state_->likeWrite,std::try_to_lock);
    if (!lock.owns_lock()) fail("正在同步上一首歌的喜欢状态，请稍后再试");
    auto s=state_->current();
    auto action=[&](string_view module,string_view method,const string& args) {
        state_->checkAccount(s);
        auto reply=heartRpc(state_->stop,s,module,method,args,request);
        state_->checkAccount(s);
        return reply;
    };
    setSongLiked(s,t,liked,action,&state_->stop);
}
vector<Playlist> Provider::createdPlaylists() const {
    Apartment apartment;
    auto s=state_->current();
    return libraryLists(s,true,state_->libraryCall(s));
}
vector<Playlist> Provider::savedPlaylists() const {
    Apartment apartment;
    auto s=state_->current();
    return libraryLists(s,false,state_->libraryCall(s));
}
vector<Track> Provider::playlistTracks(const Playlist& playlist) const {
    Apartment apartment;
    auto s=state_->current();
    auto fallback=[&](const std::atomic_bool& stop,const string& url,const string& body,const string& headers,size_t cap,bool login) {
        if (!s.key.empty()) state_->checkAccount(s);
        return request(stop,url,body,headers,cap,login);
    };
    auto items=playlistSongs(state_->stop,s,playlist,state_->libraryCall(s),fallback);
    if (!s.key.empty()) state_->checkAccount(s);
    return items;
}
#include "provider_playlist.inc"

CommentPage Provider::comments(const Track& track,const string& cursor) const {
    Apartment apartment;
    return songComments(state_->stop,track,cursor,request);
}
vector<Playlist> Provider::searchAlbums(const string& query) const {
    Apartment apartment;
    auto s=state_->current();
    auto result=catalogSearch(state_->stop,s,query,CatalogKind::Album,request);
    if (!s.key.empty()) state_->checkAccount(s);
    return result;
}
vector<Playlist> Provider::searchArtists(const string& query) const {
    Apartment apartment;
    auto s=state_->current();
    auto result=catalogSearch(state_->stop,s,query,CatalogKind::Artist,request);
    if (!s.key.empty()) state_->checkAccount(s);
    return result;
}
CatalogDetail Provider::albumDetail(const string& mid) const {
    Apartment apartment;
    auto s=state_->current();
    auto result=catalogAlbum(state_->stop,s,mid,request);
    if (!s.key.empty()) state_->checkAccount(s);
    return result;
}
CatalogDetail Provider::artistDetail(const string& mid) const {
    Apartment apartment;
    auto s=state_->current();
    auto result=catalogArtist(state_->stop,s,mid,request);
    if (!s.key.empty()) state_->checkAccount(s);
    return result;
}
vector<Playlist> Provider::artistAlbums(const string& mid) const {
    Apartment apartment;
    return catalogArtistAlbums(state_->stop,mid,request);
}
vector<Track> Provider::personalFM() const {
    Apartment apartment;
    auto s=state_->current();
    auto result=personalFMBatch(state_->stop,s,request);
    if (!s.key.empty()) state_->checkAccount(s);
    return result;
}
vector<Track> Provider::purchasedSongs() const {
    Apartment apartment;
    auto s=state_->current();
    return purchasedLibrary<Track>(state_->stop,s,false,purchasedTrack,request,[&]{state_->checkAccount(s);});
}
vector<Playlist> Provider::purchasedAlbums() const {
    Apartment apartment;
    auto s=state_->current();
    return purchasedLibrary<Playlist>(state_->stop,s,true,purchasedAlbum,request,[&]{state_->checkAccount(s);});
}
vector<Track> Provider::search(const string& query) const {
    Apartment apartment;
    const auto q=searchQuery(query);
    if (q.empty()) return {};
    if(state_->api!=kDefaultApi)
        return parseSearch(request(state_->stop,state_->api+"/getSearchByKey?limit=20&page=1&key="+escaped(q)).body);
    const auto session=state_->current();
    auto result=searchCatalog(state_->stop,session,q,request);
    if(session.valid()) state_->checkAccount(session);
    return result;
}
PlaybackStream Provider::playStream(const Track& t, string_view preferred) const {
    Apartment apartment;
    if (!validMid(t.id)) fail("歌曲标识不可用");
    auto s=state_->current();
    const bool signedIn=s.valid();
    const auto media=validMid(t.media)?t.media:t.id;
    std::uint32_t guid{};
    if (signedIn && BCryptGenRandom(nullptr,reinterpret_cast<BYTE*>(&guid),sizeof(guid),BCRYPT_USE_SYSTEM_PREFERRED_RNG))
        fail("无法创建播放请求");
    auto check=[&] {
        if (signedIn) state_->checkAccount(s);
        else if (state_->stop || state_->current().valid()) fail("账号已变更，请重新播放");
    };
    auto stream=playback_quality::resolve(preferred,signedIn,[&](const playback_quality::Format& f) {
        check();
        if (!signedIn) {
            // Never switch from a denied signed-in request to a guest service.
            auto r=request(state_->stop,state_->api+"/getMusicPlay?songmid="+escaped(t.id)+"&quality=128&mediaId="+escaped(media));
            return parseStream(r.body,t.id);
        }
        auto q=streamQuery(f,t.id,media,s.profile.id,std::to_string(guid));
        auto data=state_->rpcRetry(s,q.module,q.method,q.args,true);
        check();
        return authorizedUrl(data,t.id,f.key=="hires");
    },[&](const string& url) { check(); return inspectHighResolution(state_->stop,url); });
    check();
    if (stream.url.empty()) fail("QQ 音乐没有为当前账号提供这首歌的播放地址");
    return stream;
}
string Provider::playUrl(const Track& t) const {
    return playStream(t,"standard").url;
}
string Provider::lyric(const Track& t) const {
    Apartment apartment;
    if (!validMid(t.id)) return {};
    const auto s=state_->current();
    string plain;
    const bool useLocal=!s.valid() || state_->retryLyricsAt.load()<=nowSeconds();
    if (useLocal) {
        try {
            auto r=request(state_->stop,state_->api+"/getLyric?isFormat=0&songmid="+escaped(t.id),{},{},2*1024*1024);
            auto text=parseLyrics(r.body);
            state_->retryLyricsAt.store(0);
            diag::log("lyric_api",timedLrc(text),text.size());
            if (!s.valid() || timedLrc(text)) return text;
            plain=std::move(text);
        } catch (TransportError const&) {
            if (!s.valid() || state_->stop) throw;
            // A missing local Node process should not delay every subsequent song.
            state_->retryLyricsAt.store(nowSeconds()+60);
            diag::log("lyric_api_unavailable");
        } catch (std::exception const&) {
            if (!s.valid() || state_->stop) throw;
            diag::log("lyric_api_unreadable");
        } catch (winrt::hresult_error const&) {
            if (!s.valid() || state_->stop) throw;
            diag::log("lyric_api_unreadable");
        }
    }
    auto sameAccount = [&] {
        auto active = state_->snapshotRaw();
        return !state_->stop && active.hasIdentity() && active.profile.id == s.profile.id && active.accountGen == s.accountGen;
    };
    if (!s.valid() || !sameAccount()) return {};
    // Only session-backed lookups use Tencent's fixed HTTPS origin. The API
    // base address cannot influence this host, and request() forbids redirects.
    auto url="https://c.y.qq.com/lyric/fcgi-bin/fcg_query_lyric_new.fcg?format=json&outCharset=utf-8&songmid="+
        escaped(t.id)+"&pcachetime="+std::to_string(nowSeconds()*1000);
    auto headers="Referer: https://y.qq.com/\r\nCookie: uin="+s.profile.id+"; qqmusic_uin="+s.profile.id+
        "; qm_keyst="+s.key+"; qqmusic_key="+s.key+"\r\n";
    try {
        auto text=parseLyrics(request(state_->stop,url,{},headers,2*1024*1024).body);
        if (!sameAccount()) return {};
        diag::log("lyric_qq",timedLrc(text),text.size());
        return text.empty()?plain:text;
    } catch (...) {
        diag::log("lyric_qq_failed");
        if (plain.empty() || !sameAccount()) throw;
        return plain;
    }
}

namespace {
// Exercise the wire contract with synthetic data only. Never instantiate a
// Provider here: even looking up the current account would read local state.
bool catalogFixtures() {
    std::atomic_bool stop{false};
    Session guest, signedIn;
    signedIn.profile.id="2345";
    signedIn.key="demo_fixture_key";
    auto rejects=[](auto read){try {read();} catch (const std::runtime_error&){return true;} return false;};
    unsigned requested=0;
    auto publicWire=[&](const std::atomic_bool&,const string& url,const string& body,
                        const string& headers,size_t,bool login)->Response {
        ++requested;
        if (login || headers.find("qm_keyst=")!=string::npos) fail("unexpected authentication");
        if (url==kGateway) {
            auto req=child(parse(body),L"req_0"), p=child(req,L"param");
            if (get(req,{L"method"})=="get_singer_detail_info" && get(p,{L"singermid"})=="Artist2" &&
                number(p,L"num")==50 && number(p,L"sort")==5)
                return {200,R"({"code":0,"req_0":{"code":0,"data":{"singer_info":{"name":"歌手","mid":"Artist2","desc":"简介"},"total_song":94,"total_album":5,"songlist":[{"musicData":{"mid":"Song1","name":"歌"}}]}}})"};
            if (get(req,{L"method"})!="DoSearchForQQMusicDesktop" || get(p,{L"query"})!="A + B") fail("search request");
            if (number(p,L"search_type")==2)
                return {200,R"({"code":0,"req_0":{"code":0,"data":{"body":{"album":{"list":[{"albumMid":"Album1","albumName":"<em>测试</em>","singer_list":[{"singerName":"甲"},{"singer_name":"乙"}],"albumPic":"//y.gtimg.cn/a.jpg","song_count":2},{"mid":"Album1","name":"重复"}]}},"meta":{"sum":2}}}})"};
            if (number(p,L"search_type")==1)
                return {200,R"({"code":0,"req_0":{"code":0,"data":{"body":{"singer":{"list":[]}},"meta":{"sum":0,"is_filter":-9}}}})"};
        }
        if (url.starts_with("https://c.y.qq.com/soso/fcgi-bin/client_search_cp?") &&
            url.find("&t=9&")!=string::npos && url.ends_with("w=A%20%2B%20B"))
            return {200,R"({"code":0,"data":{"singer":{"list":[{"singer_mid":"Artist2","singer_name":"歌手","songNum":94,"albumNum":5,"singerPic":"https://example.invalid/deny"}]}}})"};
        if (url.starts_with("https://c.y.qq.com/v8/fcg-bin/fcg_v8_album_info_cp.fcg?") && url.ends_with("&albummid=Album1"))
            return {200,R"(callback({"code":0,"data":{"mid":"Album1","name":"测试","singer":[{"name":"甲"}],"aDate":"2024-02-01","company":"未确定","company_new":{"name":"厂牌"},"list":[{"songmid":"Song1","songname":"一"},{"songmid":"Song2","songname":"二"}]}});)"};
        fail("unexpected catalogue request");
    };
    if (!catalogSearch(stop,guest,"  ",CatalogKind::Album,publicWire).empty() ||
        !rejects([&]{catalogSearch(stop,guest,string(61,'x'),CatalogKind::Artist,publicWire);}) ||
        !rejects([&]{catalogArtist(stop,guest,"a&b",publicWire);}) ||
        !rejects([&]{catalogAlbum(stop,guest,"a?b",publicWire);}) ||
        !rejects([&]{personalFMBatch(stop,guest,publicWire);}) ||
        !rejects([&]{purchasedLibrary<Track>(stop,guest,false,purchasedTrack,publicWire,[]{});}) || requested) return false;
    auto albums=catalogSearch(stop,guest,"  A + B ",CatalogKind::Album,publicWire);
    auto artists=catalogSearch(stop,guest,"A + B",CatalogKind::Artist,publicWire);
    if (requested!=3 || albums.size()!=1 || artists.size()!=1 || albums[0].title!="测试" || albums[0].creator!="甲 / 乙" ||
        albums[0].cover!="https://y.gtimg.cn/a.jpg" || albums[0].count!=2 || artists[0].count!=94 ||
        !artists[0].cover.starts_with("https://y.gtimg.cn/music/photo_new/T001")) return false;
    auto album=catalogAlbum(stop,guest,albums[0].id,publicWire);
    auto artist=catalogArtist(stop,guest,artists[0].id,publicWire);
    if (requested!=5 || album.tracks.size()!=2 || album.tracks[1].album!="测试" || album.tracks[1].artist!="甲" ||
        album.tracks[1].cover!=album.info.cover || album.info.description!="2024-02-01 · 厂牌" ||
        artist.tracks.size()!=1 || artist.tracks[0].id!="Song1" || artist.info.count!=94 ||
        artist.info.description!="简介" || artist.info.creator!="5 张专辑") return false;
    unsigned albumPages=0;
    auto artistWire=[&](const std::atomic_bool&,const string& url,const string& body,const string& headers,size_t,bool login)->Response {
        ++albumPages;
        auto root=parse(body), comm=child(root,L"comm"), req=child(root,L"req_0"), p=child(req,L"param");
        if (login || url!=kGateway || headers.find("Cookie:")!=string::npos || number(comm,L"ct")!=24 || number(comm,L"cv",-1)!=0 ||
            get(req,{L"method"})!="GetAlbumList" || get(req,{L"module"})!="music.musichallAlbum.AlbumListServer" ||
            get(p,{L"singermid"})!="Artist2" || number(p,L"sort")!=5 || number(p,L"num")!=50) fail("artist albums wire");
        if (number(p,L"begin",-1)==0)
            return {200,R"({"code":0,"req_0":{"code":0,"data":{"total":2,"albumList":[{"mid":"Album1","name":"一","pub_time":"2025-01-03"}]}}})"};
        if (number(p,L"begin",-1)==1)
            return {200,R"({"code":0,"req_0":{"code":0,"data":{"total":2,"albumlist":[{"mid":"Album2","name":"二"}]}}})"};
        fail("artist albums offset");
    };
    auto grid=catalogArtistAlbums(stop,"Artist2",artistWire);
    if (!rejects([&]{catalogArtistAlbums(stop,"a?b",artistWire);}) || albumPages!=2 || grid.size()!=2 ||
        grid[0].description!="2025-01-03" || grid[1].id!="Album2" || album.tracks[0].albumMid!="Album1") return false;
    auto ownedWire=[&](const std::atomic_bool&,const string& url,const string& body,const string& headers,size_t,bool login)->Response {
        ++requested;
        if (login || headers.find("qm_keyst=demo_fixture_key")==string::npos) fail("library identity");
        if (url==kGateway) {
            auto root=parse(body), req=child(root,L"req_0"), p=child(req,L"param");
            if (number(child(root,L"comm"),L"ct")!=11 || get(req,{L"method"})!="get_radio_track" ||
                get(req,{L"module"})!="music.radioProxy.MbTrackRadioSvr" ||
                number(p,L"id")!=99 || number(p,L"firstplay")!=1 || number(p,L"num")!=15) fail("radio request");
            return {200,R"({"code":0,"req_0":{"code":0,"data":{"tracks":[{"songInfo":{"mid":"Radio","title":"灵感"}}]}}})"};
        }
        if (!body.empty() || !url.starts_with("https://c.y.qq.com/shop/fcgi-bin/fcg_get_order?") ||
            url.find("demo_fixture_key")!=string::npos || url.find("&cmd=sales_album&")==string::npos ||
            queryField(url,"g_tk")!=hashToken(signedIn.key,5381) || queryField(url,"g_tk_new_20200303")!=queryField(url,"g_tk"))
            fail("library request");
        if (queryField(url,"type")=="1")
            return {200,R"({"code":0,"data":{"total":"1","albumlist":[{"albumID":876,"pmid":"BoughtAlbum","title":"收藏","singerName":"歌手"}]}})"};
        if (queryField(url,"type")=="2" && queryField(url,"start")=="0")
            return {200,R"({"code":0,"data":{"total":2,"songlist":[{"songid":11,"songmid":"First","name":"第一首"}]}})"};
        if (queryField(url,"type")=="2" && queryField(url,"start")=="1")
            return {200,R"({"code":0,"data":{"total":2,"songlist":[{"id":12,"mid":"Next","name":"第二首"}]}})"};
        fail("pagination");
    };
    int checked=0;
    auto radio=personalFMBatch(stop,signedIn,ownedWire);
    auto purchases=purchasedLibrary<Track>(stop,signedIn,false,purchasedTrack,ownedWire,[&]{++checked;});
    auto bought=purchasedLibrary<Playlist>(stop,signedIn,true,purchasedAlbum,ownedWire,[]{});
    if (requested!=9 || radio.size()!=1 || radio[0].id!="Radio" || purchases.size()!=2 || checked<4 ||
        purchases[1].id!="Next" || bought.size()!=1 || bought[0].id!="BoughtAlbum" || bought[0].creator!="歌手") return false;
    auto read=[&](const string& body) {
        auto wire=[&](const std::atomic_bool&,string,string,string,size_t,bool)->Response{return {200,body};};
        return purchasedLibrary<Track>(stop,signedIn,false,purchasedTrack,wire,[]{});
    };
    if (!read(R"({"code":0,"data":{"total":0}})").empty()) return false;
    for (auto body:{R"({"code":0,"data":{"total":12,"songlist":[]}})",R"({"code":0,"data":{"total":"bad"}})",
                   R"({"code":0,"data":{"total":1,"songlist":[{"name":"No ID"}]}})",
                   R"({"code":0,"data":{"code":403,"total":0}})",R"({"code":0,"data":{"total":false}})",
                   R"({"code":0,"data":{"total":0,"songlist":{}}})"})
        if (!rejects([&]{read(body);})) return false;
    stop=true;
    return rejects([&]{purchasedLibrary<Track>(stop,signedIn,false,purchasedTrack,ownedWire,[]{});}) && requested==9;
}
} // namespace

bool ProviderFixtureTests() {
    try {
        Apartment apartment;
        if (!ProviderPlaylistFixtureTests() || !catalogFixtures()) return false;
        auto balanced=parseTrack(parse(R"({"musicData":{"volume":{"gain":-3.25,"peak":0.875},"album":{"mid":"AlbumMID"},"singer":[{"mid":"ArtistMID"},{"mid":"Other"}]}})"));
        if (balanced.albumMid!="AlbumMID" || balanced.artistMid!="ArtistMID" || balanced.gainDb!=-3.25 || balanced.peak!=0.875) return false;
        auto sparse=parseTrack(parse(R"({"volume":{"gain":"1.25"},"album_mid":"Legacy","singermid":"Singer"})"));
        if (sparse.gainDb!=1.25 || sparse.peak!=0 || sparse.albumMid!="Legacy" || sparse.artistMid!="Singer") return false;
        for (auto raw:{R"({"volume":{"gain":2,"peak":-0.5}})",R"({"volume":{"gain":"nan","peak":1}})",
                       R"({"volume":{"gain":false,"peak":"inf"}})",R"({"album":{"mid":true},"singer":[{"mid":"a&b"},{"mid":"Other"}]})"}) {
            auto neutral=parseTrack(parse(raw));
            if (neutral.gainDb!=0 || neutral.peak!=0 || !neutral.albumMid.empty() || !neutral.artistMid.empty()) return false;
        }
        if (parseLyrics(R"({"response":{"lyric":"[00:12.123]示例&#10; [00:15.60]下一行"}})")!="[00:12.123]示例\n[00:15.60]下一行") return false;
        if (parseLyrics(R"({"response":{"lyric":{"lines":[{"time":1234,"txt":"测试"}]}}})")!="[00:01.234]测试") return false;
        if (parseLyrics(R"({"code":0,"data":{"lrc":{"lyric":"[01:10]text"}}})")!="[01:10]text") return false;
        if (parseLyrics(R"({"response":{"lyric":"&#91;00:05&#93;A &amp; B<br/>[00:08]C"}})")!="[00:05]A & B\n[00:08]C") return false;
        if (parseLyrics(R"(MusicJsonCallback({"code":0,"lyric":"WzAwOjAxXWFiYw=="});)")!="[00:01]abc") return false;
        if (!parseLyrics(R"({"response":{"code":0,"lyric":""}})").empty()) return false;
        if (parseLyrics("\xef\xbb\xbf[00:12.000]x\r\n  [00:13]y")!="[00:12.000]x\n[00:13]y") return false;
        if (!timedLrc("[00:00]x") || timedLrc("[ti:示例]") || timedLrc("[00:99]invalid")) return false;
        const auto found=parseSearch(R"({"response":{"code":0,"data":{"song":{"list":[{"songmid":"abc","songname":"Demo &amp; 模拟","interval":184,"singer":[{"name":"甲"},{"name":"乙"}],"albummid":"test","albumname":"A","file":{"media_mid":"media"}}]}}}})");
        if (found.size()!=1 || found[0].title!="Demo & 模拟" || found[0].artist!="甲 / 乙" ||
            found[0].media!="media" || found[0].duration!=184 || found[0].cover.empty()) return false;
        std::atomic_bool searchStop{false};
        Session searchAccount;searchAccount.profile.id="12345";searchAccount.key="FixtureKey0123456789";
        int searchCalls=0;
        auto mockSearch=[&](const std::atomic_bool&,string url,string body,string headers,size_t,bool)->Response{
            ++searchCalls;
            if(url!=kGateway||headers.find("qm_keyst=FixtureKey0123456789")==string::npos)fail("bad search request");
            auto request=parse(body), op=child(request,L"req_0"), params=child(op,L"param");
            if(number(child(request,L"comm"),L"ct")!=11||get(op,{L"method"})!="DoSearchForQQMusicDesktop"||
               get(params,{L"query"})!="周杰伦 & A+B"||number(params,L"search_type",-1)!=0)fail("bad desktop search parameters");
            return {200,R"({"code":0,"req_0":{"code":0,"data":{"body":{"song":{"list":[{"mid":"qqsong","title":"好歌","singer":[{"name":"歌手"}],"file":{"media_mid":"qqmedia"}}]}},"meta":{"sum":1,"is_filter":0}}}})"};
        };
        const auto searched=searchCatalog(searchStop,searchAccount,"周杰伦 & A+B",mockSearch);
        if(searchCalls!=1||searched.size()!=1||searched[0].id!="qqsong"||searched[0].media!="qqmedia"||searched[0].artist!="歌手")return false;
        searchCalls=0;
        auto mockFallback=[&](const std::atomic_bool&,string url,string body,string headers,size_t,bool)->Response{
            ++searchCalls;
            if(url==kGateway)
                return {200,R"({"code":0,"req_0":{"code":0,"data":{"body":{"song":{"list":[]}},"meta":{"sum":0,"is_filter":-9}}}})"};
            if(!body.empty()||!url.starts_with("https://c.y.qq.com/soso/fcgi-bin/client_search_cp?")||
               !url.ends_with("w=A%2BB%20%26")||headers.find("Cookie:")!=string::npos)fail("bad legacy fallback");
            return {200,R"({"code":0,"data":{"song":{"list":[{"songmid":"legacy","songname":"Fallback"}]}}})"};
        };
        const auto fallback=searchCatalog(searchStop,Session{},"A+B &",mockFallback);
        if(searchCalls!=2||fallback.size()!=1||fallback[0].id!="legacy")return false;
        searchCalls=0;
        auto mockEmpty=[&](const std::atomic_bool&,string url,string,string,size_t,bool)->Response{
            ++searchCalls;if(url!=kGateway)fail("empty is not an error");
            return {200,R"({"code":0,"req_0":{"code":0,"data":{"body":{"song":{"list":[]}},"meta":{"sum":0,"is_filter":0}}}})"};
        };
        if(!searchCatalog(searchStop,Session{},"nothing",mockEmpty).empty()||searchCalls!=1)return false;
        auto rec=parseRecommend(R"({"response":{"new_song":{"data":{"songlist":[{"musicData":{"mid":"xyz","title":"Fresh","album":{"name":"Album"}}}]}}}})");
        if (rec.size()!=1 || rec[0].id!="xyz" || rec[0].album!="Album") return false;
        // Stream policy is deterministic with injected answers: never perform
        // real media requests, inspect credentials or play audio here.
        {
            namespace q=playback_quality;
            const auto query=streamQuery(q::formats[3],"abcd","media","123","789");
            auto args=parse(query.args);
            const auto names=array(args,L"filename");
            if (query.module!="vkey.GetVkeyServer" || query.method!="CgiGetVkey" ||
                !names || names.Size()!=1 || names.GetAt(0).GetString()!=L"RS01abcdmedia.flac" ||
                get(args,{L"uin"})!="123" || number(args,L"loginflag")!=1 || get(args,{L"platform"})!="20") return false;
            if (streamQuery(q::formats[2],"id","id","123","789").method!="UrlGetVkey") return false;
            if (!authorizedUrl(parse(R"({"midurlinfo":[{"songmid":"x","purl":"M500a.mp3"},{"songmid":"a","result":104003,"purl":"M500a.mp3"},{"purl":"//bad.invalid/path"}]})"),"a").empty()) return false;
            if (!authorizedUrl(parse(R"({"midurlinfo":[{"purl":"https://test.qq.com/RS01a.flac"}]})"),"a",true).empty()) return false;
            if (authorizedUrl(parse(R"({"sip":["http://ws.qq.com/","https://test.qq.com/"],"midurlinfo":[{"songmid":"a","purl":"RS01a.flac?x=1"}]})"),"a",true)!="https://test.qq.com/RS01a.flac?x=1") return false;
            string flac(42,'\0');
            flac.replace(0,4,"fLaC");
            flac[4]='\x80'; flac[7]=34; flac[8]=flac[10]=16;
            flac[18]=0x17; flac[19]=0x70; flac[20]=3; flac[21]=0x70; // 96 kHz, stereo, 24-bit
            string tag(10,'\0'); tag.replace(0,3,"ID3"); tag[3]=4;
            if (q::flacLevel(flac)!="hires" || q::flacLevel(tag+flac)!="hires" ||
                !q::flacLevel(flac.substr(0,41)).empty() || !q::flacLevel("not audio").empty()) return false;
            tag[6]='\x80';
            if (!q::flacLevel(tag+flac).empty()) return false;
            auto inspect=[&](const string&) {return q::flacLevel(flac);};
            string order;
            auto lookup=[&](const q::Format& f) {
                order+=f.prefix;
                return "https://test.qq.com/"+string(f.prefix)+"a"+string(f.extension)+"?v=1";
            };
            if (q::resolve("hires",true,lookup,inspect).quality!="hires" || order!="RS01") return false;
            flac[20]=2; flac[21]='\xf0'; // valid FLAC, but only 16-bit
            order.clear();
            if (q::resolve("hires",true,lookup,inspect).quality!="lossless" || order!="RS01F000") return false;
            order.clear();
            auto low=q::resolve("hires",true,[&](const q::Format& f) {
                auto url=lookup(f); return f.key=="standard"?url:string{};
            },inspect);
            if (low.quality!="standard" || order!="RS01F000M800M500") return false;
            order.clear();
            if (q::resolve("hires",false,lookup,inspect).quality!="standard" || order!="M500") return false;
            auto lower=[](const auto&) {return string("https://test.qq.com/M500file.mp3?x=/M800file.mp3");};
            if (q::resolve("exhigh",true,lower,inspect).quality!="standard" ||
                !q::rendition("https://test.qq.com/file.mp3?x=/F000file.flac").empty()) return false;
            int attempts=0;
            try {
                (void)q::resolve("hires",true,[&](const auto&)->string { ++attempts; throw TransportError("offline"); },inspect);
                return false;
            } catch (const TransportError&) { if (attempts!=1) return false; }
        }
        if (parseStream(R"({"data":{"playUrl":{"a":{"url":"https://test.qq.com/a.mp3"}}}})","a")!="https://test.qq.com/a.mp3") return false;
        if (authorizedUrl(parse(R"({"sip":["https://test.qq.com/"],"midurlinfo":[{"songmid":"a","purl":"m.mp3"}]})"),"a")!="https://test.qq.com/m.mp3") return false;
        if (recommendedListId(R"({"response":{"recomPlaylist":{"data":{"v_hot":[{"content_id":12345}]}}}})")!="12345") return false;
        auto detail=parsePlaylist(R"({"response":{"cdlist":[{"songlist":[{"mid":"test","name":"List"}]}]}})");
        if (detail.size()!=1 || detail[0].id!="test") return false;
        auto callbacks=statusFields(R"(ptuiCB('67','0','','0','确认','');)");
        if (callbacks[0]!="67" || escaped("A+B &")!="A%2BB%20%26") return false;
        if (queryField("https://example.invalid/?code=1&state=42","state")!="42") return false;
        if (validStream("http://127.0.0.1/private") || validStream("https://music.qq.com.invalid/t")) return false;
        Account profile{"5678","测试用户",{}};
        mergeAccountProfile(profile,parse(R"({"info":{"nick":"音乐听众","headurl":"https://qlogo.cn.evil.invalid/1","logo":"//q1.qlogo.cn/head/a/100"}})"));
        if(profile.id!="5678" || profile.name!="音乐听众" || profile.avatar!="https://q1.qlogo.cn/head/a/100")return false;
        mergeAccountProfile(profile,parse(R"({"info":{"headurl":"https://q1.qlogo.cn:444/1","avatar":"http://127.0.0.1/picture"}})"));
        if(profile.avatar!="https://q1.qlogo.cn/head/a/100")return false;
        mergeAccountProfile(profile,parse(R"({"avatarUrl":"http://thirdqq.qlogo.cn/profile/a/100"})"));
        if(profile.avatar!="https://thirdqq.qlogo.cn/profile/a/100" || profile.name!="音乐听众")return false;
        auto rejected=[](auto test) { try { test(); } catch (std::runtime_error const&) {return true;} return false; };
        // Synthetic account library: separate owned and saved views,
        // special "liked" entry, dedupe overlapping pages by playlist ID,
        // and preserve duplicate songs in an explicitly ordered playlist.
        Session user;
        user.profile={"5678","测试用户",{}};
        user.key="test";
        user.encUin="fixture-uin";
        int listCalls=0;
        auto fetchLists=[&](string_view module,string_view method,const string& args)->Json {
            ++listCalls;
            auto p=parse(args);
            if (module=="music.musicasset.PlaylistBaseRead" && method=="GetPlaylistByUin" &&
                get(p,{L"uin"})=="5678")
                return parse(R"({"v_playlist":[{"dirId":201,"tid":8},{"tid":100,"dirName":"慢 &amp; 快","songNum":3,"bigpicUrl":"http://qpic.y.qq.com/cover.jpg"},{"tid":"77","dirName":"旧歌"}]})");
            if (module!="music.musicasset.PlaylistFavRead" || method!="CgiGetPlaylistFavInfo" ||
                get(p,{L"uin"})!="fixture-uin" || number(p,L"size")!=100) fail("saved parameters");
            switch (number(p,L"offset",-1)) {
                case 0: return parse(R"({"v_list":[{"tid":550,"name":"收藏","songnum":1,"nick":"作曲人","logo":"https://127.0.0.1/bad.png"}],"hasmore":true})");
                case 1: return parse(R"({"v_list":[{"tid":"550"},{"dissid":"16","name":"第二张"}],"hasmore":0})");
                default: fail("unexpected saved offset");
            }
        };
        auto made=libraryLists(user,true,fetchLists);
        auto saved=libraryLists(user,false,fetchLists);
        if (listCalls!=3 || made.size()!=2 || made[0].title!="慢 & 快" || made[0].count!=3 ||
            made[0].id!="100" || !made[0].owned || made[0].creator!="测试用户" ||
            made[0].cover!="https://qpic.y.qq.com/cover.jpg" || made[1].id!="77" || saved.size()!=2 ||
            saved[0].owned || saved[0].creator!="作曲人" || saved[0].title!="收藏" ||
            !saved[0].cover.empty() || saved[1].id!="16") return false;
        if (!rejected([&]{libraryLists(Session{},true,fetchLists);}) || listCalls!=3) return false;
        auto missing=[](string_view,string_view,const string&){return parse(R"({})");};
        auto repeated=[](string_view,string_view,const string&){return parse(R"({"v_list":[{"tid":"42"}],"hasmore":1})");};
        if (!rejected([&]{libraryLists(user,false,missing);}) || !rejected([&]{libraryLists(user,false,repeated);})) return false;
        int detailCalls=0;
        auto readSongs=[&](string_view module,string_view method,const string& args)->Json {
            ++detailCalls;
            auto p=parse(args);
            if (module=="music.srfDissInfo.aiDissInfo" && method=="uniform_get_Dissinfo" &&
                number(p,L"disstid")==550 && number(p,L"song_num")==1000 && get(p,{L"enc_host_uin"}).empty())
                return parse(R"({"songlist":[{"songmid":"fav","songid":11,"songname":"收藏歌曲"}],"hasmore":false})");
            if (module!="music.srfDissInfo.DissInfo" || method!="CgiGetDiss" || number(p,L"disstid")!=100 ||
                get(p,{L"enc_host_uin"})!="fixture-uin" || number(p,L"song_num")!=100 || number(p,L"dirid",-1)!=0)
                fail("playlist parameters");
            switch (number(p,L"song_begin",-1)) {
                case 0: return parse(R"({"songlist":[{"mid":"same","id":42,"name":"A","file":{"media_mid":"filemid"}},{"mid":"same","id":42,"name":"A"}],"total_song_num":3,"hasmore":1})");
                case 2: return parse(R"({"songlist":[{"musicData":{"mid":"other","songId":"43","title":"B"}}],"hasmore":false})");
                default: fail("unexpected playlist offset");
            }
        };
        auto ownSongs=libraryTracks(user,made.front(),readSongs);
        auto favSongs=libraryTracks(user,saved.front(),readSongs);
        if (detailCalls!=3 || ownSongs.size()!=3 || ownSongs[0].id!="same" || ownSongs[0].media!="filemid" ||
            ownSongs[1].id!="same" || ownSongs[2].songId!="43" || favSongs.size()!=1 || favSongs[0].songId!="11")
            return false;
        unsigned publicCalls=0;
        auto publicList=[&](const std::atomic_bool&,const string& url,const string& data,const string& headers,size_t,bool login)->Response {
            ++publicCalls;
            if (!url.starts_with("https://c.y.qq.com/qzone/") || !url.ends_with("disstid=550") ||
                !data.empty() || login || headers.find("Cookie")!=string::npos) fail("public list scope");
            return {200,R"({"code":0,"cdlist":[{"dissid":"550","songnum":1,"songlist":[{"mid":"web","id":14,"name":"收藏"}]}]})"};
        };
        auto webSongs=playlistSongs(searchStop,user,saved.front(),missing,publicList);
        if (webSongs.size()!=1 || webSongs[0].id!="web" ||
            !rejected([&]{playlistSongs(searchStop,user,made.front(),missing,publicList);}) ||
            !rejected([&]{playlistSongs(searchStop,Session{},saved.front(),missing,publicList);}) ||
            publicCalls!=1) return false;
        // The public chart interface is deliberately independent of login:
        // one web identity; no album, video or native-only pages.
        int chartCalls=0,squareCalls=0;
        auto catalogue=[&](const std::atomic_bool&,const string& url,const string& body,const string& headers,size_t,bool login)->Response {
            auto env=parse(body),comm=child(env,L"comm"),op=child(env,L"req_0"),p=child(op,L"param");
            auto module=get(op,{L"module"}),method=get(op,{L"method"});
            if (url!=kGateway || login || headers.find("Cookie")!=string::npos || field(comm,L"authst") ||
                field(comm,L"qq") || number(comm,L"ct")!=24) fail("catalogue identity");
            auto reply=[](string data)->Response {return {200,R"({"code":0,"req_0":{"code":0,"data":)"+data+"}}"};};
            if (module=="music.playlist.PlaylistSquare") {
                ++squareCalls;
                if (method=="GetRecommendWhole" && number(comm,L"cv")==2276 && get(comm,{L"uin"})=="0" &&
                    number(p,L"IsReqHead")==1 && number(p,L"IsReqFeed")==1 && number(child(p,L"FeedReq"),L"Size")==40)
                    return reply(R"({"HeadRsp":{"List":[{"Playlist":{"basic":{"tid":550,"title":"精选","song_cnt":1,"creator":{"nick":"编辑"},"cover":{"default_url":"//qpic.y.qq.com/demo"}}}}]},"FeedRsp":{"List":[{"basic":{"tid":550,"title":"精选"}},{"dissid":"601","name":"音乐人","song_num":6,"imgurl":"https://invalid.test/cover.png"}]}})");
                if (method=="GetRecommendFeed" && number(comm,L"cv",-1)==0 && number(p,L"Size")==40)
                    return reply(R"({"List":[{"Playlist":{"basic":{"tid":602,"title":"推荐"}}}]})");
                fail("square parameters");
            }
            ++chartCalls;
            if (module!="musicToplist.ToplistInfoServer" || comm.Size()!=2 || number(comm,L"cv",-1)!=0)
                fail("chart parameters");
            if (method=="GetAll" && !p.Size())
                return reply(R"({"group":[{"toplist":[{"topId":62,"recType":10005,"title":"流行榜","headPicUrl":"https://y.gtimg.cn/chart.jpg","updateTime":"每天更新","totalNum":1},{"topId":5,"recType":10010,"title":"专辑"},{"topId":201,"recType":10099,"title":"视频"}]},{"toplist":[{"topId":62,"recType":10005,"title":"流行榜"},{"topId":"135","recType":10005,"title":"周榜"}]}]})");
            if (method!="GetDetail" || number(p,L"num")!=100 || number(p,L"offset",-1)!=0 ||
                !field(p,L"period") || !get(p,{L"period"}).empty()) fail("detail parameters");
            switch (number(p,L"topid")) {
                case 62: return reply(R"({"data":{"topId":62,"recType":10005,"totalNum":1},"songInfoList":[{"mid":"chartMID","id":900,"title":"上榜作品","singer":[{"name":"甲"}],"file":{"media_mid":"chartMedia"}}]})");
                case 23: return reply(R"({"data":{"topId":23,"recType":10010},"songInfoList":[]})");
                case 22: return reply(R"({"data":{"topId":22,"recType":10005,"totalNum":1},"songInfoList":[]})");
                case 24: return reply(R"({"data":{"topId":24,"recType":10005,"totalNum":0},"songInfoList":[]})");
                case 25: return reply(R"({"data":{"topId":25,"recType":10005,"totalNum":1}})");
                default: fail("unexpected chart");
            }
        };
        auto charts=chartDirectory(searchStop,catalogue);
        if (charts.size()!=2 || charts[0].id!="62" || charts[1].id!="135" || charts[0].count!=1 ||
            charts[0].cover.empty() || charts[0].creator!="每天更新" || charts[0].owned || charts[0].discovered) return false;
        auto ranked=chartSongs(searchStop,charts[0].id,catalogue);
        if (ranked.size()!=1 || ranked[0].id!="chartMID" || ranked[0].songId!="900" ||
            ranked[0].media!="chartMedia" || ranked[0].artist!="甲") return false;
        for (auto bad:{"23","22","25","0","1,\"offset\":10"})
            if (!rejected([&]{chartSongs(searchStop,bad,catalogue);})) return false;
        if (!chartSongs(searchStop,"24",catalogue).empty() || chartCalls!=6) return false;
        auto featured=discoverShelf(searchStop,catalogue);
        if (featured.size()!=2 || featured[0].id!="550" || !featured[0].discovered || featured[0].owned ||
            featured[0].creator!="编辑" || featured[0].cover!="https://qpic.y.qq.com/demo" ||
            featured[1].count!=6 || !featured[1].cover.empty() || squareCalls!=1) return false;
        auto publicSongs=playlistSongs(searchStop,Session{},featured.front(),missing,publicList);
        if (publicSongs.size()!=1 || publicSongs[0].songId!="14" || publicCalls!=2) return false;
        auto oldFeed=[&](const std::atomic_bool& cancel,const string& url,const string& body,const string& headers,size_t cap,bool login)->Response {
            if (body.find("GetRecommendWhole")!=string::npos)
                return {200,R"({"code":0,"req_0":{"code":500003}})"};
            return catalogue(cancel,url,body,headers,cap,login);
        };
        auto older=discoverShelf(searchStop,oldFeed);
        if (older.size()!=1 || older[0].id!="602" || squareCalls!=2) return false;
        if (!squareItems(parse(R"({"List":[]})"),false).empty() ||
            !rejected([&]{squareItems(parse(R"({"List":[{}]})"),false);}) ||
            !rejected([&]{squareItems(parse(R"({"HeadRsp":{}})"),true);})) return false;
        Playlist invalidList=made.front();
        invalidList.id="1,\"other\":2";
        if (!rejected([&]{libraryTracks(user,invalidList,readSongs);}) || detailCalls!=3 ||
            !rejected([&]{libraryTracks(user,made.front(),missing);})) return false;
        // Comments are explicitly public. Verify no session leakage, original
        // cursor precision (> IEEE-754's exact integer range), and no second
        // hot request or MID lookup on continuation.
        int newCalls=0,hotCalls=0,resolveCalls=0;
        auto localComments=[&](const std::atomic_bool&,const string& url,const string& body,const string& headers,size_t,bool login)->Response {
            auto env=parse(body),comm=child(env,L"comm"),op=child(env,L"req_0"),p=child(op,L"param");
            auto module=get(op,{L"module"}),method=get(op,{L"method"});
            if (url!=kGateway || login || headers.find("Cookie")!=string::npos ||
                comm.Size()!=2 || number(comm,L"ct")!=24 || number(comm,L"cv",-1)!=0) fail("public identity");
            auto reply=[](string data)->Response {return {200,R"({"code":0,"req_0":{"code":0,"data":)"+data+"}}"};};
            if (module=="music.pf_song_detail_svr" && method=="get_song_detail_yqq" && get(p,{L"song_mid"})=="same") {
                ++resolveCalls;
                return reply(R"({"track_info":{"mid":"same","id":42}})");
            }
            if (module!="music.globalComment.CommentRead" || get(p,{L"BizId"})!="42" ||
                number(p,L"BizType")!=1 || number(p,L"PageSize")!=25) fail("bad comment request");
            if (method=="GetHotCommentList") {
                ++hotCalls;
                if (number(p,L"HotType")!=1 || number(p,L"WithAirborne",-1)!=0) fail("bad hot parameters");
                return reply(R"({"CommentList":{"Comments":[{"CmId":"hot!a","Content":"热门"}]}})");
            }
            if (method!="GetNewCommentList" || number(p,L"WithHot",-1)!=0) fail("bad latest parameters");
            ++newCalls;
            if (number(p,L"PageNum",-1)==0 && get(p,{L"LastCommentSeqNo"}).empty())
                return reply(R"({"TotalVer":"1793343305312403406","CommentList":{"HasMore":1,"Total":2,"Comments":[{"CmId":"a!b","Nick":"甲","Content":"A &amp; &#66;","SeqNo":"18446744073709551615","PraiseNum":7,"PubTime":1700000000,"Avatar":"https://q1.qlogo.cn/p"}]}})");
            if (number(p,L"PageNum")==1 && get(p,{L"LastCommentSeqNo"})=="18446744073709551615" &&
                get(p,{L"LastTotalVer"})=="1793343305312403406" && number(p,L"LastTotal")==2)
                return reply(R"({"CommentList":{"Total":2,"HasMore":false,"Comments":[{"CmId":"other","Content":"下一页"}]}})");
            fail("bad continuation");
        };
        auto legacyTrack=ownSongs.front();
        legacyTrack.songId.clear();
        auto first=songComments(searchStop,legacyTrack,{},localComments);
        if (first.hot.size()!=1 || first.latest.size()!=1 || first.total!=2 || first.next.empty() ||
            first.latest[0].content!="A & B" || first.latest[0].timestamp!=1700000000 ||
            first.latest[0].likes!=7 || first.latest[0].name!="甲" || first.latest[0].avatar.empty()) return false;
        auto second=songComments(searchStop,legacyTrack,first.next,localComments);
        if (!second.next.empty() || !second.hot.empty() || second.latest.size()!=1 || second.latest[0].id!="other" ||
            !rejected([&]{songComments(searchStop,ownSongs.back(),first.next,localComments);}) ||
            newCalls!=2 || hotCalls!=1 || resolveCalls!=1) return false;
        auto commentsUnavailable=[](const std::atomic_bool&,const string&,const string&,const string&,size_t,bool)->Response {
            return {200,R"({"code":0,"req_0":{"code":0,"data":{"CommentList":{}}}})"};
        };
        if (!rejected([&]{songComments(searchStop,ownSongs.front(),{},commentsUnavailable);})) return false;
        // Simulate a single, explicit heart click. No real account, network,
        // persisted state, or API service is involved in this test.
        bool liked=false,ignoreWrite=false,rejectWrite=false,unknown=false;
        int writes=0,reads=0,lookups=0;
        auto heart=[&](string_view module,string_view method,const string& args)->Json {
            auto p=parse(args);
            if (module=="music.pf_song_detail_svr" && method=="get_song_detail_yqq") {
                ++lookups;
                if (get(p,{L"song_mid"})!="same") fail("wrong track");
                return parse(R"({"track_info":{"id":42,"mid":"same"}})");
            }
            if (module=="music.musicasset.SongFavRead" && method=="IsSongFanByMid") {
                ++reads;
                if (args!=R"({"v_songMid":["same"]})") fail("wrong status target");
                if (unknown) return parse(R"({"m_fan":{"same":0}})");
                return parse(liked?R"({"m_fan":{"same":true}})":R"({"m_fan":{"same":false}})");
            }
            if (module!="music.musicasset.PlaylistDetailWrite" || (method!="AddSonglist" && method!="DelSonglist") ||
                number(p,L"dirId")!=201) fail("bad favourite action");
            auto songs=array(p,L"v_songInfo");
            if (!songs || songs.Size()!=1 || number(songs.GetAt(0).GetObject(),L"songId")!=42 ||
                number(songs.GetAt(0).GetObject(),L"songType",-1)!=0) fail("wrong song target");
            ++writes;
            if (rejectWrite) return parse(R"({"retCode":-1,"result":{}})");
            if (!ignoreWrite) liked=method=="AddSonglist";
            return parse(R"({"retCode":0,"result":{"dirId":201}})");
        };
        if (!rejected([&]{setSongLiked(Session{},legacyTrack,true,heart);}) || lookups!=0) return false;
        setSongLiked(user,legacyTrack,true,heart);
        setSongLiked(user,ownSongs.front(),true,heart);
        if (!liked || writes!=1 || reads!=3) return false;
        setSongLiked(user,ownSongs.front(),false,heart);
        if (liked || writes!=2 || reads!=5) return false;
        auto wrong=legacyTrack;
        wrong.songId="43";
        if (!rejected([&]{setSongLiked(user,wrong,true,heart);}) || writes!=2 || reads!=5) return false;
        unknown=true;
        if (!rejected([&]{setSongLiked(user,legacyTrack,true,heart);}) || writes!=2) return false;
        unknown=false;
        rejectWrite=true;
        if (!rejected([&]{setSongLiked(user,legacyTrack,true,heart);}) || writes!=3) return false;
        rejectWrite=false;
        ignoreWrite=true;
        if (!rejected([&]{setSongLiked(user,legacyTrack,true,heart);}) || writes!=4) return false;
        // A 200 may carry a missing acknowledgement, string retCode, or
        // operation error. Reconcile against a fresh state without resending.
        int statusReads=0,mutations=0,scenario=0;
        auto heartWire=[&](const std::atomic_bool&,const string& url,const string& body,const string& headers,size_t,bool login)->Response {
            auto env=parse(body),comm=child(env,L"comm"),op=child(env,L"req_0"),p=child(op,L"param");
            if (url!=kGateway || login || number(comm,L"ct")!=11 || number(comm,L"cv")!=14090008 ||
                number(comm,L"v")!=14090008 || get(comm,{L"chid"})!="10003505" ||
                get(comm,{L"tmeAppID"})!="qqmusic" || get(comm,{L"qq"})!=user.profile.id ||
                get(comm,{L"authst"})!=user.key || number(comm,L"tmeLoginType")!=2 ||
                headers.find("qm_keyst="+user.key)==string::npos) fail("bad heart identity");
            auto method=get(op,{L"method"});
            if (method=="get_song_detail_yqq")
                return {200,R"({"code":0,"req_0":{"code":0,"data":{"track_info":{"mid":"same","id":42}}}})"};
            if (method=="IsSongFanByMid") {
                ++statusReads;
                bool confirmed=mutations && (scenario==0 || scenario==1 || (scenario==2 && statusReads>=3));
                return {200,confirmed?R"({"code":0,"req_0":{"code":0,"data":{"m_fan":{"same":true}}}})":
                                      R"({"code":0,"req_0":{"code":0,"data":{"m_fan":{"same":false}}}})"};
            }
            if (method!="AddSonglist" || number(p,L"dirId")!=201) fail("unexpected write");
            ++mutations;
            switch (scenario) {
                case 0: return {200,R"({"code":0,"req_0":{"code":0,"data":{"retCode":"0"}}})"};
                case 1: throw TransportError("synthetic ack timeout");
                case 2: return {200,R"({"code":0,"req_0":{"code":0,"data":{"retCode":0,"result":{}}}})"};
                case 3: return {200,R"({"code":0,"req_0":{"code":2001}})"};
                default: return {200,R"({"code":0,"req_0":{"code":0}})"};
            }
        };
        auto wireCall=[&](string_view module,string_view method,const string& args) {
            return heartRpc(searchStop,user,module,method,args,heartWire);
        };
        for (scenario=0;scenario<5;++scenario) {
            statusReads=mutations=0;
            auto failed=rejected([&]{setSongLiked(user,legacyTrack,true,wireCall);});
            if (failed!=(scenario>=3) || mutations!=1 ||
                statusReads!=(scenario==4?4:scenario==2?3:2)) return false;
        }
        auto qr=statusFields(R"(ptuiCB('0','0','https://ssl.ptlogin2.graph.qq.com/check_sig?a=1\x26b=2\u0026c=3','0','ok','');)");
        if (qr[2]!="https://ssl.ptlogin2.graph.qq.com/check_sig?a=1&b=2&c=3") return false;
        // Exercise the complete handoff with synthetic replies only; no network
        // objects or stored credentials participate in this fixture.
        std::atomic_bool stop{false};
        bool mismatched=false;
        unsigned exchanges=0;
        auto send=[&](const std::atomic_bool&, string url, string data, string headers, size_t, bool) {
            Response r;
            if (url==qr[2]) {
                r.code=302; r.location=kJump;
                r.cookies={"p_uin=demo; Domain=.graph.qq.com; Path=/",
                           "p_skey=fixture; Domain=graph.qq.com",
                           "p_skey=; Domain=.qq.com; Max-Age=0",
                           "pt_oauth_token=fixture2; Domain=graph.qq.com"};
            } else if (url==kJump) {
                if (!headers.empty()) fail("unexpected jump header");
                r.code=200;
            } else if (url=="https://graph.qq.com/oauth2.0/authorize") {
                if (headers.find("p_skey=fixture;")==string::npos) fail("cookie scope");
                auto state=queryField("?"+data,"state");
                if (state.size()!=32) fail("missing state");
                r.code=302;
                r.location="https://y.qq.com/portal/wx_redirect.html?code=0123456789ABCDEF0123456789ABCDEF&state="+
                           (mismatched?string("changed"):state);
            } else if (url==kGateway) {
                ++exchanges;
                if (headers.find("Cookie")!=string::npos || data.find("QQLogin")==string::npos) fail("unexpected grant");
                r.code=200;
                r.body=R"({"code":0,"req":{"code":0,"data":{"musicid":1001,"musickey":"fixture","loginType":2,"nick":"Test","encryptUin":"abc"}}})";
            } else fail("unexpected request");
            return r;
        };
        auto session=exchangeLogin(stop,qr[2],send);
        if (!session.valid() || session.profile.name!="Test" || session.encUin!="abc") return false;
        mismatched=true;
        if (!rejected([&]{exchangeLogin(stop,qr[2],send);}) || exchanges!=1) return false;
        if (!rejected([]{trusted("https://graph.qq.com.attacker.test/oauth2.0/login_jump",kJump);}) ||
            !rejected([]{queryField("?state=1&state=2","state");}) ||
            !rejected([]{statusFields("ptuiCB('0','x','y','z','','');malicious()");}) ||
            !rejected([]{parseStream(R"({"data":{"playUrl":{"a":{"url":""}}}})","a");})) return false;
        // Verify QIMEI signing, expired-session persistence, and renewal exchange.
        if (md5Hex("abc") != "900150983cd24fb0d6963f7d28e17f72") return false;
        Session expired;
        expired.profile = {"10001", "Listener", "https://y.qq.com/avatar.png"};
        expired.key = "old_musickey";
        expired.encUin = "enc10001";
        expired.openId = "open-id-1";
        expired.accessToken = "access-tok-1";
        expired.refreshToken = "refresh-tok-1";
        expired.refreshKey = "refresh-key-1";
        expired.unionId = "union-1";
        expired.until = 100; // Already expired
        expired.expiredAt = 123456;
        if (expired.valid() || !expired.canRefresh()) return false;
        auto restored = loginSession(parse(serializeSession(expired)), true);
        if (restored.valid() || !restored.canRefresh() || restored.refreshToken != "refresh-tok-1" ||
            restored.refreshKey != "refresh-key-1" || restored.openId != "open-id-1" ||
            restored.accessToken != "access-tok-1" || restored.expiredAt != 123456) return false;
        unsigned qimeiCalls = 0, sessionCalls = 0, renewCalls = 0;
        auto renewWire = [&](const std::atomic_bool&, string url, string data, string headers, size_t, bool) {
            Response r;
            r.code = 200;
            if (url == kQimeiProxy) {
                ++qimeiCalls;
                auto body = parse(data);
                auto qp = child(body, L"qimeiParams");
                const auto k = get(qp, {L"key"}), p = get(qp, {L"params"}), ts = get(qp, {L"time"}),
                    nc = get(qp, {L"nonce"}), sg = get(qp, {L"sign"}), ex = get(qp, {L"extra"});
                if (k.empty() || p.empty() || sg != md5Hex(k + p + ts + "000" + nc + "ZdJqM15EeO2zWc08" + ex))
                    fail("bad qimei sign");
                if (headers.find("Method: GetQimei") == string::npos) fail("missing qimei header");
                r.body = R"({"code":0,"data":"{\"code\":0,\"data\":{\"q16\":\"q16-demo\",\"q36\":\"q36-demo\"}}"})";
            } else if (url == kGateway) {
                auto body = parse(data);
                auto comm = child(body, L"comm");
                if (get(comm, {L"QIMEI"}) != "q16-demo" || get(comm, {L"QIMEI36"}) != "q36-demo") fail("missing qimei");
                if (auto req0 = child(body, L"req_0")) {
                    ++sessionCalls;
                    if (get(req0, {L"method"}) != "GetSession") fail("unexpected req_0");
                    r.body = R"({"code":0,"req_0":{"code":0,"data":{"session":{"uid":987,"sid":"sid-demo"}}}})";
                } else {
                    ++renewCalls;
                    auto req = child(body, L"req");
                    auto param = child(req, L"param");
                    if (get(req, {L"module"}) != "music.login.LoginServer" || get(req, {L"method"}) != "Login" ||
                        number(param, L"loginMode") != 2 || number(param, L"musicid") != 10001 ||
                        get(param, {L"refresh_token"}) != "refresh-tok-1" || get(param, {L"musickey"}) != "old_musickey" ||
                        get(comm, {L"uid"}) != "987" || get(comm, {L"sid"}) != "sid-demo" ||
                        headers.find("qm_keyst=old_musickey") == string::npos)
                        fail("bad renew payload");
                    const auto created = nowSeconds();
                    r.body = string(R"({"code":0,"req":{"code":0,"data":{"musicid":10001,"musickey":"fresh_musickey","loginType":2,"musickeyCreateTime":)") +
                        std::to_string(created) + R"(,"keyExpiresIn":86400,"refresh_token":"rotated-tok"}}})";
                }
            } else fail("unexpected url");
            return r;
        };
        auto renewed = refreshSession(stop, restored, renewWire);
        if (!renewed.valid() || renewed.key != "fresh_musickey" || renewed.refreshToken != "rotated-tok" ||
            renewed.openId != "open-id-1" || renewed.encUin != "enc10001" || !renewed.device.ready() ||
            qimeiCalls != 1 || sessionCalls != 1 || renewCalls != 1) return false;
        // Second renewal reuses persisted device without re-bootstrapping QIMEI.
        renewed.until = 1;
        renewed.key = "old_musickey";
        renewed.refreshToken = "refresh-tok-1";
        auto renewed2 = refreshSession(stop, renewed, renewWire);
        if (!renewed2.valid() || qimeiCalls != 1 || sessionCalls != 1 || renewCalls != 2) return false;
        // Credential rejection codes throw CredentialRejected specifically.
        bool caughtRejection = false;
        try {
            checkedResult(parse(R"({"code":0,"req_0":{"code":1000,"data":{}}})"), L"req_0");
        } catch (const CredentialRejected&) { caughtRejection = true; }
        if (!caughtRejection) return false;
        return true;
    } catch (...) { return false; }
}
} // namespace music

#ifdef NETEASEMUSIC_PROVIDER_FIXTURE_MAIN
int main() { return music::ProviderFixtureTests() ? 0 : 1; }
#endif

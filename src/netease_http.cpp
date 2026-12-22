#include "netease_http.hpp"
#include <windows.h>
#include <winhttp.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <sstream>
#include <stdexcept>

#pragma comment(lib, "winhttp.lib")

namespace music::netease {

std::string safeDetail(std::string s) {
    for (auto& c : s) if (static_cast<unsigned char>(c) < 0x20) c = ' ';
    if (s.size() > 200) s.resize(200);
    return s;
}

bool isTlsError(unsigned long err) {
    switch (err) {
    case ERROR_WINHTTP_SECURE_FAILURE:
    case ERROR_WINHTTP_SECURE_CERT_DATE_INVALID:
    case ERROR_WINHTTP_SECURE_CERT_CN_INVALID:
    case ERROR_WINHTTP_SECURE_CERT_WRONG_USAGE:
    case ERROR_WINHTTP_SECURE_INVALID_CA:
    case ERROR_WINHTTP_SECURE_INVALID_CERT:
    case ERROR_WINHTTP_SECURE_CERT_REV_FAILED:
    case ERROR_WINHTTP_SECURE_CERT_REVOKED:
        return true;
    default:
        return false;
    }
}

namespace {

struct Handle {
    HINTERNET h = nullptr;
    explicit Handle(HINTERNET v) : h(v) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() { if (h) WinHttpCloseHandle(h); }
    operator HINTERNET() const { return h; }
};

std::wstring wide(std::string_view s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), int(s.size()), nullptr, 0);
    if (!n) throw std::runtime_error("请求地址编码无效");
    std::wstring r(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), int(s.size()), r.data(), n);
    return r;
}

struct ParsedUrl {
    std::wstring host;
    std::wstring path;
    INTERNET_PORT port = 0;
    bool tls = false;
};

ParsedUrl parseUrl(const std::string& raw) {
    if (raw.size() > 8192 || raw.find('\0') != std::string::npos) throw std::runtime_error("请求地址无效");
    auto w = wide(raw);
    URL_COMPONENTSW c{};
    c.dwStructSize = sizeof(c);
    c.dwHostNameLength = c.dwUrlPathLength = c.dwExtraInfoLength = DWORD(-1);
    if (!WinHttpCrackUrl(w.c_str(), DWORD(w.size()), 0, &c) || !c.dwHostNameLength)
        throw std::runtime_error("请求地址无效");
    if (!(c.nScheme == INTERNET_SCHEME_HTTPS || c.nScheme == INTERNET_SCHEME_HTTP))
        throw std::runtime_error("仅支持 HTTP(S) 请求");
    ParsedUrl u;
    u.host.assign(c.lpszHostName, c.dwHostNameLength);
    u.path.assign(c.lpszUrlPath, c.dwUrlPathLength);
    if (c.dwExtraInfoLength) u.path.append(c.lpszExtraInfo, c.dwExtraInfoLength);
    u.port = c.nPort;
    u.tls = c.nScheme == INTERNET_SCHEME_HTTPS;
    if (u.path.empty()) u.path = L"/";
    return u;
}

} // namespace

HttpResponse httpRequest(const std::atomic_bool& stop, const HttpRequest& req, size_t maxBody, int timeoutSeconds,
                         unsigned long* win32Error) {
    if (win32Error) *win32Error = 0;
    auto check = [&] { if (stop.load()) throw std::runtime_error("请求已取消"); };
    check();
    const auto started = std::chrono::steady_clock::now();
    const auto deadline = started + std::chrono::seconds(timeoutSeconds);
    auto u = parseUrl(req.url);
    // A4: reuse one WinHTTP session per thread (TLS handshakes and connections can be reused by
    // WinHTTP for the same host) instead of WinHttpOpen+Close on every request. The session is
    // intentionally never closed: closing WinHTTP handles from thread-local destructors during
    // process teardown can run under the loader lock; OS reclaims it at exit.
    thread_local HINTERNET tlsSession = nullptr;
    if (!tlsSession) {
        HINTERNET h = WinHttpOpen(L"NeteaseMusic/0.1", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                  WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!h) {
            if (win32Error) *win32Error = GetLastError();
            throw std::runtime_error("网络连接失败");
        }
        tlsSession = h;
    }
    HINTERNET session = tlsSession;
    const int t = std::clamp(timeoutSeconds, 1, 120) * 1000;
    Handle conn(WinHttpConnect(session, u.host.c_str(), u.port, 0));
    if (!conn.h) {
        if (win32Error) *win32Error = GetLastError();
        throw std::runtime_error("网络连接失败");
    }
    const bool post = req.method == "POST" || req.method == "PUT";
    Handle request(WinHttpOpenRequest(conn, post ? (req.method == "PUT" ? L"PUT" : L"POST") : L"GET",
                                      u.path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                      WINHTTP_DEFAULT_ACCEPT_TYPES, u.tls ? WINHTTP_FLAG_SECURE : 0));
    if (!request.h) {
        if (win32Error) *win32Error = GetLastError();
        throw std::runtime_error("请求发送失败");
    }
    if (!WinHttpSetTimeouts(request, t, t, t, t)) {
        if (win32Error) *win32Error = GetLastError();
        throw std::runtime_error("无法设置网络超时");
    }
    // Opt-in to WinHTTP's automatic Content-Encoding decoding (Windows 8.1+).
    // When enabled WinHTTP also manages the Accept-Encoding request header.
    // Advertise/decode gzip only. WinHTTP's DEFLATE decoder expects raw DEFLATE,
    // while many HTTP servers use zlib-wrapped "deflate"; avoiding deflate here
    // keeps negotiation unambiguous.
    DWORD decompression = WINHTTP_DECOMPRESSION_FLAG_GZIP;
    const bool autoDecompress = WinHttpSetOption(request, WINHTTP_OPTION_DECOMPRESSION,
                                                 &decompression, sizeof(decompression)) != FALSE;
    DWORD disable = WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_AUTHENTICATION;
    if (!WinHttpSetOption(request, WINHTTP_OPTION_DISABLE_FEATURE, &disable, sizeof(disable))) {
        if (win32Error) *win32Error = GetLastError();
        throw std::runtime_error("无法隔离请求会话");
    }
    std::wstring headers;
    auto appendHeader = [&](const std::string& name, const std::string& value) {
        if (name.find_first_of("\r\n") != std::string::npos || value.find_first_of("\r\n") != std::string::npos)
            throw std::runtime_error("请求头无效");
        headers += wide(name + ": " + value + "\r\n");
    };
    bool hasCookie = false;
    for (const auto& [k, v] : req.headers) {
        if (k.size() == 6 && _wcsicmp(wide(k).c_str(), L"cookie") == 0) hasCookie = true;
        appendHeader(k, v);
    }
    if (!req.cookie.empty() && !hasCookie) appendHeader("Cookie", req.cookie);
    if (post && !headers.empty() && headers.find(L"Content-Type") == std::wstring::npos)
        appendHeader("Content-Type", "application/x-www-form-urlencoded");
    check();
    const DWORD bodySize = post ? DWORD(req.body.size()) : 0;
    if (!WinHttpSendRequest(request, headers.empty() ? nullptr : headers.c_str(), DWORD(headers.size()),
                            bodySize ? const_cast<char*>(req.body.data()) : nullptr, bodySize, bodySize, 0)) {
        if (win32Error) *win32Error = GetLastError();
        throw std::runtime_error("请求发送失败");
    }
    check();
    if (!WinHttpReceiveResponse(request, nullptr)) {
        if (win32Error) *win32Error = GetLastError();
        throw std::runtime_error("网络连接失败");
    }
    HttpResponse out;
    DWORD n = sizeof(out.status);
    if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &out.status, &n, nullptr)) {
        if (win32Error) *win32Error = GetLastError();
        throw std::runtime_error("服务未返回状态");
    }
    auto queryHeader = [&](DWORD key, DWORD* index = nullptr) -> std::string {
        DWORD len = 0, cursor = index ? *index : 0;
        WinHttpQueryHeaders(request, key, nullptr, nullptr, &len, index ? &cursor : nullptr);
        if (!len || len > 65536) return {};
        std::wstring value(len / sizeof(wchar_t), L'\0');
        if (!WinHttpQueryHeaders(request, key, nullptr, value.data(), &len, index ? &cursor : nullptr)) return {};
        value.resize(len / sizeof(wchar_t));
        int m = WideCharToMultiByte(CP_UTF8, 0, value.data(), int(value.size()), nullptr, 0, nullptr, nullptr);
        if (m <= 0) return {};
        std::string r(size_t(m), '\0');
        WideCharToMultiByte(CP_UTF8, 0, value.data(), int(value.size()), r.data(), m, nullptr, nullptr);
        return r;
    };
    out.location = queryHeader(WINHTTP_QUERY_LOCATION);
    out.contentType = queryHeader(WINHTTP_QUERY_CONTENT_TYPE);
    out.contentEncoding = queryHeader(WINHTTP_QUERY_CONTENT_ENCODING);
    out.autoDecompress = autoDecompress;
    for (DWORD idx = 0; idx < 32; ++idx) {
        auto c = queryHeader(WINHTTP_QUERY_SET_COOKIE, &idx);
        if (c.empty()) break;
        out.setCookies.push_back(std::move(c));
    }
    std::array<char, 16384> buffer{};
    while (true) {
        check();
        if (std::chrono::steady_clock::now() >= deadline) {
            if (win32Error) *win32Error = ERROR_WINHTTP_TIMEOUT;
            throw std::runtime_error("请求超时");
        }
        DWORD got = 0;
        if (!WinHttpReadData(request, buffer.data(), DWORD(buffer.size()), &got)) {
            if (win32Error) *win32Error = GetLastError();
            throw std::runtime_error("网络连接中断");
        }
        if (!got) break;
        if (out.body.size() + got > maxBody) throw std::runtime_error("服务响应过大");
        out.body.append(buffer.data(), got);
    }
    return out;
}

void CookieJar::addFromResponse(const std::string& headerValue) {
    auto semi = headerValue.find(';');
    auto pair = headerValue.substr(0, semi == std::string::npos ? headerValue.size() : semi);
    auto eq = pair.find('=');
    if (eq == std::string::npos || eq == 0) return;
    set(pair.substr(0, eq), pair.substr(eq + 1));
}

void CookieJar::set(const std::string& name, const std::string& value) {
    for (auto& c : cookies_) if (c.name == name) { c.value = value; return; }
    cookies_.push_back({name, value});
}

std::string CookieJar::get(const std::string& name) const {
    for (const auto& c : cookies_) if (c.name == name) return c.value;
    return {};
}

std::string CookieJar::header() const {
    std::string out;
    for (const auto& c : cookies_) {
        if (!out.empty()) out += "; ";
        out += c.name + "=" + c.value;
    }
    return out;
}

void CookieJar::clear() { cookies_.clear(); }

} // namespace music::netease

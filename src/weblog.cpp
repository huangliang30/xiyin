#include "weblog.hpp"
#include "netease_http.hpp"
#include "netease_json.hpp"
#include "netease_weapi.hpp"
#include "text_util.hpp"
#include <windows.h>
#include <winhttp.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <stdexcept>
#include <utility>
#include <vector>

namespace music::weblog {
namespace {

using netease::isTlsError;
using netease::safeDetail;
using text::jsonString;
using text::trim;
using text::urlEncode;
std::vector<std::pair<std::string, std::string>> cookiePairs(std::string_view raw) {
    std::vector<std::pair<std::string, std::string>> out;
    std::size_t pos = 0;
    while (pos < raw.size()) {
        auto semi = raw.find(';', pos);
        if (semi == std::string_view::npos) semi = raw.size();
        const auto part = raw.substr(pos, semi - pos);
        const auto eq = part.find('=');
        if (eq != std::string_view::npos && eq > 0) {
            std::string key = trim(part.substr(0, eq));
            std::string value = trim(part.substr(eq + 1));
            if (!key.empty()) out.emplace_back(std::move(key), std::move(value));
        }
        pos = semi + 1;
    }
    return out;
}
std::string responseSummary(const netease::HttpResponse& r) {
    return " (http=" + std::to_string(r.status) + ", encoding=" + r.contentEncoding + ", type=" + r.contentType +
           ", bytes=" + std::to_string(r.body.size()) + ")";
}

} // namespace

std::string filterCookieHeader(std::string_view rawCookieHeader) {
    std::string out;
    for (const auto& [key, value] : cookiePairs(rawCookieHeader)) {
        if (key == "os" || key == "appver" || key == "channel") continue;
        if (!out.empty()) out += "; ";
        out += key + "=" + value;
    }
    return out;
}

std::string csrfFromCookie(std::string_view rawCookieHeader) {
    for (const auto& [key, value] : cookiePairs(rawCookieHeader)) {
        if (key == "__csrf") return value;
    }
    return {};
}

std::string buildStartplayLogs(long long songId) {
    const std::string id = std::to_string(songId);
    return "[{\"action\":\"startplay\",\"json\":{\"id\":" + id +
           ",\"type\":\"song\",\"content\":" + jsonString("id=" + id) +
           ",\"mainsite\":\"1\",\"mainsiteWeb\":\"1\"}}]";
}

std::string buildPlayLogs(long long songId, int seconds, bool ended) {
    const std::string id = std::to_string(songId);
    return "[{\"action\":\"play\",\"json\":{\"type\":\"song\",\"wifi\":0,\"download\":0,\"id\":" + id +
           ",\"time\":" + std::to_string(std::max(1, seconds)) +
           ",\"end\":" + jsonString(ended ? "ui" : "interrupt") +
           ",\"mainsite\":\"1\",\"mainsiteWeb\":\"1\",\"content\":" + jsonString("id=" + id) + "}}]";
}

UploadResult sendLogs(std::string_view logsJson, std::string_view cookieHeader, std::string_view csrf,
                      const std::string& baseUrl, int timeoutSeconds) {
    UploadResult out;
    bool hasMusicU = false;
    for (const auto& [key, value] : cookiePairs(cookieHeader)) {
        if (key == "MUSIC_U" && !value.empty()) { hasMusicU = true; break; }
    }
    if (!hasMusicU) {
        out.errorClass = "auth";
        out.errorDetail = "missing MUSIC_U";
        return out;
    }
    // Build { logs, csrf_token } exactly like dsh-music lib/netease.js#weblog.
    const std::string bodyJson = "{\"logs\":" + jsonString(logsJson) + ",\"csrf_token\":" + jsonString(csrf) + "}";
    std::string form;
    try {
        const auto payload = netease::weapiEncrypt(bodyJson, csrf);
        form = "params=" + payload.params + "&encSecKey=" + payload.encSecKey;
    } catch (const std::exception& e) {
        out.errorClass = "crypto";
        out.errorDetail = safeDetail(e.what());
        return out;
    }

    netease::HttpRequest req;
    req.method = "POST";
    std::string base = baseUrl;
    while (!base.empty() && base.back() == '/') base.pop_back();
    req.url = base + kWeblogPath + "?csrf_token=" + urlEncode(csrf);
    req.body = std::move(form);
    req.cookie = filterCookieHeader(cookieHeader);
    req.headers = {
        {"Content-Type", "application/x-www-form-urlencoded"},
        {"Referer", "https://music.163.com/"},
        {"Origin", "https://music.163.com"},
        {"User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36"},
    };
    netease::HttpResponse resp;
    unsigned long winErr = 0;
    try {
        std::atomic_bool never{false};
        resp = netease::httpRequest(never, req, 256u << 10, std::clamp(timeoutSeconds, 1, 120), &winErr);
    } catch (const std::exception& e) {
        const std::string msg = e.what();
        out.errorDetail = safeDetail(msg + " (winhttp=" + std::to_string(winErr) + ")");
        if (isTlsError(winErr)) {
            out.errorClass = "tls";
        } else if (winErr == ERROR_WINHTTP_NAME_NOT_RESOLVED || winErr == ERROR_WINHTTP_CANNOT_CONNECT) {
            out.errorClass = "network";
            out.retryable = true;
            out.responseUnknown = false;
        } else {
            out.errorClass = "network";
            out.retryable = true;
            out.responseUnknown = true;
        }
        return out;
    }
    out.httpStatus = int(resp.status);
    if (resp.status == 401 || resp.status == 403) {
        out.errorClass = "auth";
        out.errorDetail = "server authentication rejected (HTTP " + std::to_string(resp.status) + ")";
        return out;
    }
    if (resp.status == 429) {
        out.errorClass = "risk_control";
        out.errorDetail = "server rate limited (HTTP 429)";
        return out;
    }
    if (resp.status < 200 || resp.status >= 300) {
        out.errorClass = "server_rejected";
        out.retryable = resp.status >= 500;
        out.errorDetail = "HTTP " + std::to_string(resp.status);
        return out;
    }
    netease::Json root;
    try {
        root = netease::parseJson(resp.body);
    } catch (...) {
        out.errorClass = "server_rejected";
        out.retryable = false;
        out.errorDetail = safeDetail("invalid weblog response" + responseSummary(resp));
        return out;
    }
    out.serverCode = int(netease::getInt(root, {L"code"}, 0));
    if (out.serverCode == 200) {
        out.accepted = true;
        return out;
    }
    const std::string msg = netease::getString(root, {L"message", L"msg"});
    out.errorDetail = safeDetail(msg.empty() ? ("weblog code " + std::to_string(out.serverCode)) : msg);
    if (out.serverCode == 301 || out.serverCode == 401 || msg.find("登录") != std::string::npos) {
        out.errorClass = "auth";
    } else if (out.serverCode == -460 || out.serverCode == 460 || msg.find("风险") != std::string::npos ||
               msg.find("频繁") != std::string::npos) {
        out.errorClass = "risk_control";
    } else {
        out.errorClass = "server_rejected";
        out.retryable = out.serverCode >= 500 || out.serverCode <= 0;
    }
    return out;
}

UploadResult uploadStart(long long songId, std::string_view cookieHeader, const std::string& baseUrl, int timeoutSeconds) {
    return sendLogs(buildStartplayLogs(songId), cookieHeader, csrfFromCookie(cookieHeader), baseUrl, timeoutSeconds);
}

UploadResult uploadFinish(long long songId, int seconds, bool ended, std::string_view cookieHeader,
                          const std::string& baseUrl, int timeoutSeconds) {
    return sendLogs(buildPlayLogs(songId, seconds, ended), cookieHeader, csrfFromCookie(cookieHeader), baseUrl, timeoutSeconds);
}

} // namespace music::weblog

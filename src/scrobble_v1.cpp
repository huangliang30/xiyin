#include "scrobble_v1.hpp"
#include "netease_http.hpp"
#include "netease_json.hpp"
#include <windows.h>
#include <winhttp.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <stdexcept>
#include <string>
#include <vector>

namespace music::scrobblev1 {
namespace {

using netease::isTlsError;
using netease::safeDetail;

struct SingleResult {
    bool accepted = false;
    bool responseUnknown = false;
    bool retryable = false;
    UploadErrorClass error = UploadErrorClass::None;
    int httpStatus = 0;
    int serverCode = 0;
    bool ratePresent = false;
    long long rate = -1;
    std::string errorDetail;
    std::string fileName;
};

std::string invalidResponseDetail(const netease::HttpResponse& resp) {
    std::string kind = "invalid upload response";
    if (resp.body.empty()) {
        kind = "empty upload response";
    } else {
        std::size_t i = 0;
        while (i < resp.body.size() && (resp.body[i] == ' ' || resp.body[i] == '\t' ||
                                         resp.body[i] == '\r' || resp.body[i] == '\n')) ++i;
        if (i < resp.body.size() && resp.body[i] == '<') kind = "html upload response";
        else if (resp.body.size() >= 2 && static_cast<unsigned char>(resp.body[0]) == 0x1f &&
                 static_cast<unsigned char>(resp.body[1]) == 0x8b) kind = "compressed gzip upload response";
        else if (resp.body.size() >= 4 && static_cast<unsigned char>(resp.body[0]) == 0x28 &&
                 static_cast<unsigned char>(resp.body[1]) == 0xb5 &&
                 static_cast<unsigned char>(resp.body[2]) == 0x2f &&
                 static_cast<unsigned char>(resp.body[3]) == 0xfd) kind = "compressed zstd upload response";
    }
    return safeDetail(kind + " (http=" + std::to_string(resp.status) +
                      ", encoding=" + resp.contentEncoding + ", type=" + resp.contentType +
                      ", bytes=" + std::to_string(resp.body.size()) +
                      ", autoDecompress=" + (resp.autoDecompress ? "1" : "0") + ")");
}

SingleResult uploadOne(const ncbl::ScrobbleContext& ctx, std::string_view recordsBody, std::string_view meta,
                       const std::string& cookieStr, const std::string& baseUrl, int timeoutSeconds) {
    SingleResult r;
    std::vector<std::uint8_t> payload;
    std::string boundary, fileName;
    ncbl::Multipart mp;
    try {
        auto random = ncbl::randomMaterial();
        payload = ncbl::encryptNCBL(meta, recordsBody, random);
        boundary = ncbl::randomUuidHex();
        fileName = ncbl::makeUploadFileName();
        mp = ncbl::buildMultipart(payload, boundary, fileName);
        r.fileName = fileName;
    } catch (const std::exception& e) {
        const std::string msg = e.what();
        if (msg.find("zstd") != std::string::npos) r.error = UploadErrorClass::Compression;
        else if (msg.find("RSA") != std::string::npos || msg.find("random") != std::string::npos) r.error = UploadErrorClass::Crypto;
        else if (msg.find("frame") != std::string::npos || msg.find("meta") != std::string::npos) r.error = UploadErrorClass::ProtocolEncoding;
        else r.error = UploadErrorClass::ProtocolEncoding;
        r.errorDetail = safeDetail(msg);
        return r;
    }

    netease::HttpRequest req;
    req.method = "POST";
    req.url = baseUrl + ncbl::kClientlogUploadPath;
    req.body.assign(reinterpret_cast<const char*>(mp.body.data()), mp.body.size());
    req.cookie = cookieStr;
    req.headers = {
        {"Content-Type", "multipart/form-data; boundary=" + mp.boundary},
        {"Referer", "https://music.163.com/di"},
        {"User-Agent", "Mozilla/5.0 (Windows NT 10.0; WOW64) AppleWebKit/537.36 (KHTML, like Gecko) Safari/537.36 Chrome/91.0.4472.164 NeteaseMusicDesktop/" + ctx.app.version},
        {"Accept-Language", "zh-CN,zh;q=0.8"},
    };
    netease::HttpResponse resp;
    unsigned long winErr = 0;
    try {
        std::atomic_bool never{false};
        resp = netease::httpRequest(never, req, 256u << 10, std::clamp(timeoutSeconds, 1, 120), &winErr);
    } catch (const std::exception& e) {
        const std::string msg = e.what();
        r.errorDetail = safeDetail(msg + " (winhttp=" + std::to_string(winErr) + ")");
        if (isTlsError(winErr)) {
            r.error = UploadErrorClass::Tls;
            r.responseUnknown = false;
            r.retryable = false;
        } else if (msg.find("取消") != std::string::npos) {
            r.error = UploadErrorClass::Network;
            r.retryable = true;
            r.responseUnknown = true;
        } else if (winErr == ERROR_WINHTTP_NAME_NOT_RESOLVED || winErr == ERROR_WINHTTP_CANNOT_CONNECT) {
            r.error = UploadErrorClass::Network;
            r.retryable = true;
            r.responseUnknown = false;
        } else {
            // Timeout / connection reset after the request may have been transmitted.
            r.error = UploadErrorClass::Network;
            r.retryable = true;
            r.responseUnknown = true;
        }
        return r;
    }
    r.httpStatus = int(resp.status);

    netease::Json root;
    bool parsed = true;
    try {
        root = netease::parseJson(resp.body);
    } catch (...) {
        parsed = false;
    }
    if (resp.status == 401 || resp.status == 403) {
        r.error = UploadErrorClass::Auth;
        r.errorDetail = "server authentication rejected (HTTP " + std::to_string(resp.status) + ")";
        return r;
    }
    if (resp.status == 429) {
        r.error = UploadErrorClass::RiskControl;
        r.errorDetail = "server rate limited (HTTP 429)";
        return r;
    }
    if (resp.status < 200 || resp.status >= 300) {
        r.error = UploadErrorClass::ServerRejected;
        r.retryable = resp.status >= 500;
        r.errorDetail = "HTTP " + std::to_string(resp.status);
        return r;
    }
    if (!parsed) {
        r.error = UploadErrorClass::ServerRejected;
        r.retryable = false;
        r.errorDetail = invalidResponseDetail(resp);
        return r;
    }
    r.serverCode = int(netease::getInt(root, {L"code"}, 0));
    auto data = netease::child(root, L"data");
    if (data) {
        const auto rt = netease::getInt(data, {L"rate"}, -999);
        if (rt != -999) { r.ratePresent = true; r.rate = rt; }
        auto files = netease::array(data, L"successfiles");
        if (files) {
            for (std::uint32_t i = 0; i < files.Size(); ++i) {
                auto v = files.GetAt(i);
                if (v.ValueType() != netease::JsonValueType::String) continue;
                try {
                    if (winrt::to_string(v.GetString()) == fileName) { r.accepted = true; break; }
                } catch (...) {}
            }
        }
    }
    if (r.accepted && r.serverCode == 200) return r;
    r.accepted = false;
    const std::string msg = netease::getString(root, {L"message", L"msg"});
    r.errorDetail = safeDetail(msg.empty() ? ("server code " + std::to_string(r.serverCode)) : msg);
    if (r.serverCode == 301 || r.serverCode == 401 || msg.find("登录") != std::string::npos) {
        r.error = UploadErrorClass::Auth;
    } else if (r.serverCode == -460 || r.serverCode == 460 || msg.find("风险") != std::string::npos ||
               msg.find("频繁") != std::string::npos) {
        r.error = UploadErrorClass::RiskControl;
    } else {
        r.error = UploadErrorClass::ServerRejected;
        r.retryable = r.serverCode >= 500 || r.serverCode <= 0 || r.serverCode == 200;
    }
    return r;
}

} // namespace

const char* errorClassName(UploadErrorClass cls) {
    switch (cls) {
    case UploadErrorClass::None: return "none";
    case UploadErrorClass::ProtocolEncoding: return "protocol";
    case UploadErrorClass::Crypto: return "crypto";
    case UploadErrorClass::Compression: return "compression";
    case UploadErrorClass::Multipart: return "multipart";
    case UploadErrorClass::Tls: return "tls";
    case UploadErrorClass::Network: return "network";
    case UploadErrorClass::Auth: return "auth";
    case UploadErrorClass::ServerRejected: return "server_rejected";
    case UploadErrorClass::RiskControl: return "risk_control";
    case UploadErrorClass::UnknownResponse: return "unknown_response";
    }
    return "unknown";
}

ncbl::ScrobbleContext makeContext(std::string_view accountId, std::string_view cookieHeader) {
    auto ctx = ncbl::extractContext(cookieHeader);
    ctx.auth.id = std::string(accountId);
    return ctx;
}

UploadReport upload(const ncbl::ScrobbleContext& ctx, const ncbl::SongInfo& songIn, const ncbl::SourceInfo& sourceIn,
                    int playedSeconds, int totalSeconds, bool plvAlreadyAccepted, bool pldAlreadyAccepted,
                    const std::string& baseUrl, int timeoutSeconds) {
    UploadReport out;
    out.plvAccepted = plvAlreadyAccepted;
    out.pldAccepted = pldAlreadyAccepted;
    if (out.plvAccepted && out.pldAccepted) { out.accepted = true; return out; }
    if (ctx.auth.token.empty()) {
        out.error = UploadErrorClass::Auth;
        out.errorDetail = "missing MUSIC_U";
        return out;
    }
    ncbl::SongInfo song = songIn;
    ncbl::SourceInfo source = sourceIn;
    song.timeSeconds = std::max(0, totalSeconds);
    if (source.id.empty()) source.id = std::to_string(song.id);
    if (source.type.empty()) source.type = "track";
    if (source.name.empty()) source.name = "list";
    const int total = std::max(1, totalSeconds);
    const int played = std::clamp(playedSeconds, 1, total);
    const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const std::int64_t recordTimeSec = nowMs / 1000;
    const std::string meta = ncbl::buildMetaJson(ctx);
    const std::string cookieStr = ncbl::buildCookieStr(ctx);
    ncbl::PreparedRecords recs;
    try {
        recs = ncbl::buildRecords(ctx, song, source, played, total, recordTimeSec, nowMs);
    } catch (const std::exception& e) {
        out.error = UploadErrorClass::ProtocolEncoding;
        out.errorDetail = safeDetail(e.what());
        return out;
    }
    if (!plvAlreadyAccepted) {
        auto plv = uploadOne(ctx, recs.plvBody, meta, cookieStr, baseUrl, timeoutSeconds);
        if (!plv.accepted) {
            out.error = plv.error;
            out.errorDetail = plv.errorDetail;
            out.responseUnknown = plv.responseUnknown;
            out.retryable = plv.retryable;
            out.httpStatus = plv.httpStatus;
            out.serverCode = plv.serverCode;
            out.ratePresent = plv.ratePresent;
            out.rate = plv.rate;
            return out;
        }
        out.plvAccepted = true;
        out.plvFileName = plv.fileName;
    }
    if (!pldAlreadyAccepted) {
        auto pld = uploadOne(ctx, recs.pldBody, meta, cookieStr, baseUrl, timeoutSeconds);
        if (!pld.accepted) {
            out.error = pld.error;
            out.errorDetail = pld.errorDetail;
            out.responseUnknown = pld.responseUnknown;
            out.retryable = pld.retryable;
            out.httpStatus = pld.httpStatus;
            out.serverCode = pld.serverCode;
            out.ratePresent = pld.ratePresent;
            out.rate = pld.rate;
            return out;
        }
        out.pldAccepted = true;
        out.pldFileName = pld.fileName;
    }
    out.accepted = out.plvAccepted && out.pldAccepted;
    return out;
}

} // namespace music::scrobblev1

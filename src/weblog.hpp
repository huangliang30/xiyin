#pragma once
// Web-player feedback/weblog provider (clientlogusf + weapi), derived from
// doitian/dsh-music commit aee0390bd2145f7d55fae684e0fe5f26ddeda4b7 (v1.2.0).
// No UI/D3D/audio dependencies; network calls use the existing WinHTTP helper.
#include <string>
#include <string_view>

namespace music::weblog {

constexpr const char* kDefaultBaseUrl = "https://clientlogusf.music.163.com";
constexpr const char* kWeblogPath = "/weapi/feedback/weblog";

struct UploadResult {
    bool accepted = false;
    bool retryable = false;
    bool responseUnknown = false;
    int httpStatus = 0;
    int serverCode = 0;
    std::string errorClass;
    std::string errorDetail;
};

// Pure helpers (unit-testable; preserve raw cookie values without URL decoding).
std::string filterCookieHeader(std::string_view rawCookieHeader);
std::string csrfFromCookie(std::string_view rawCookieHeader);
std::string buildStartplayLogs(long long songId);
std::string buildPlayLogs(long long songId, int seconds, bool ended);

UploadResult sendLogs(std::string_view logsJson, std::string_view cookieHeader, std::string_view csrf,
                      const std::string& baseUrl = kDefaultBaseUrl, int timeoutSeconds = 15);
UploadResult uploadStart(long long songId, std::string_view cookieHeader,
                         const std::string& baseUrl = kDefaultBaseUrl, int timeoutSeconds = 15);
UploadResult uploadFinish(long long songId, int seconds, bool ended, std::string_view cookieHeader,
                          const std::string& baseUrl = kDefaultBaseUrl, int timeoutSeconds = 15);

} // namespace music::weblog

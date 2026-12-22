#pragma once
// Netease HTTP client: WinHTTP with a shared session, manual cookies, HTTPS-only default,
// cancellation, response size cap, and manual redirects (no automatic redirects).
#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace music::netease {

struct HttpResponse {
    unsigned status = 0;
    std::string body;
    std::string location;
    std::vector<std::string> setCookies;
    std::string contentType;
    std::string contentEncoding;
    bool autoDecompress = false;
};

struct HttpRequest {
    std::string method = "GET";
    std::string url;
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string cookie;
};

// Shared transport-result helpers (used by the upload adapters).
std::string safeDetail(std::string s);
bool isTlsError(unsigned long err);

// Blocking; safe to call from worker threads. `stop` is checked before/after each step.
// Throws std::runtime_error on transport errors/timeouts/cancellation/size overflow.
HttpResponse httpRequest(const std::atomic_bool& stop, const HttpRequest& req,
                         size_t maxBody = 8u << 20, int timeoutSeconds = 15,
                         unsigned long* win32Error = nullptr);

// Small cookie jar helpers for the login/redirect flow. Cookie values are never logged.
class CookieJar {
public:
    void addFromResponse(const std::string& headerValue);
    void set(const std::string& name, const std::string& value);
    std::string get(const std::string& name) const;
    std::string header() const; // "a=b; c=d"
    void clear();
    bool empty() const { return cookies_.empty(); }
private:
    struct Item { std::string name, value; };
    std::vector<Item> cookies_;
};

} // namespace music::netease

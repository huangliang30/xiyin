#include "scrobble_v1.hpp"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

#pragma comment(lib, "ws2_32.lib")
using namespace music;

namespace {
void require(bool c, const char* why) { if (!c) throw std::runtime_error(why); }

std::uint32_t crc32(const std::string& data) {
    std::uint32_t crc = 0xffffffffu;
    for (unsigned char b : data) {
        crc ^= b;
        for (int i = 0; i < 8; ++i) crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}
void appendLe32(std::string& out, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(char((v >> (i * 8)) & 0xff));
}
// A valid zlib/DEFLATE stream using stored (uncompressed) DEFLATE blocks.
std::string deflateStored(const std::string& data) {
    std::string out;
    std::size_t off = 0;
    do {
        const std::size_t n = std::min<std::size_t>(65535, data.size() - off);
        const bool final = (off + n >= data.size());
        out.push_back(final ? char(1) : char(0)); // BFINAL | BTYPE=00
        const std::uint16_t len = std::uint16_t(n);
        out.push_back(char(len & 0xff));
        out.push_back(char((len >> 8) & 0xff));
        const std::uint16_t nlen = std::uint16_t(~len);
        out.push_back(char(nlen & 0xff));
        out.push_back(char((nlen >> 8) & 0xff));
        out.append(data, off, n);
        off += n;
    } while (off < data.size());
    return out;
}
std::string gzipStore(const std::string& data) {
    std::string out("\x1f\x8b\x08\x00\x00\x00\x00\x00\x00\xff", 10);
    out += deflateStored(data);
    appendLe32(out, crc32(data));
    appendLe32(out, std::uint32_t(data.size()));
    return out;
}
struct MockServer {
    enum class Mode { Accept, Gzip, Html, WrongFile, Risk, Drop, PldFail };
    SOCKET listenSock = INVALID_SOCKET;
    int port = 0;
    std::thread thread;
    std::atomic_bool running{true};
    Mode mode = Mode::Accept;
    int requests = 0;
    std::string lastHeaders, lastBody;

    ~MockServer() { stop(); }

    bool start() {
        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
        listenSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listenSock == INVALID_SOCKET) return false;
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (bind(listenSock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) return false;
        if (listen(listenSock, 4) != 0) return false;
        sockaddr_in bound{};
        int len = sizeof(bound);
        if (getsockname(listenSock, reinterpret_cast<sockaddr*>(&bound), &len) != 0) return false;
        port = ntohs(bound.sin_port);
        thread = std::thread([this] { run(); });
        return true;
    }
    void stop() {
        running = false;
        if (listenSock != INVALID_SOCKET) { closesocket(listenSock); listenSock = INVALID_SOCKET; }
        if (thread.joinable()) thread.join();
        WSACleanup();
    }
    void reset(Mode m) {
        mode = m;
        requests = 0;
        lastHeaders.clear();
        lastBody.clear();
    }
    static std::size_t findCaseInsensitive(const std::string& hay, const std::string& needle) {
        std::string lower;
        lower.reserve(hay.size());
        for (unsigned char c : hay) lower.push_back(char(std::tolower(c)));
        return lower.find(needle);
    }
    void run() {
        while (running.load()) {
            SOCKET c = accept(listenSock, nullptr, nullptr);
            if (c == INVALID_SOCKET) break;
            handle(c);
            closesocket(c);
        }
    }
    void handle(SOCKET c) {
        std::string data;
        char buf[4096];
        std::size_t contentLength = std::string::npos;
        while (true) {
            const int n = recv(c, buf, sizeof(buf), 0);
            if (n <= 0) break;
            data.append(buf, n);
            const auto headEnd = data.find("\r\n\r\n");
            if (headEnd != std::string::npos) {
                if (contentLength == std::string::npos) {
                    const auto pos = findCaseInsensitive(data.substr(0, headEnd), "content-length:");
                    if (pos != std::string::npos) {
                        const auto start = pos + std::string("content-length:").size();
                        try { contentLength = std::stoull(data.substr(start, headEnd - start)); } catch (...) {}
                    }
                }
                if (contentLength == std::string::npos || data.size() >= headEnd + 4 + contentLength) break;
            }
        }
        if (data.empty()) return;
        const auto headEnd = data.find("\r\n\r\n");
        if (headEnd == std::string::npos) return;
        lastHeaders = data.substr(0, headEnd);
        lastBody = data.substr(headEnd + 4);
        const int idx = ++requests;
        std::string fileName = "op_0_0";
        const auto fp = lastBody.find("filename=\"");
        if (fp != std::string::npos) {
            const auto start = fp + 10;
            const auto end = lastBody.find('"', start);
            if (end != std::string::npos) fileName = lastBody.substr(start, end - start);
        }
        if (mode == Mode::Drop) return;

        std::string body;
        if (mode == Mode::Html) {
            body = "<html><body>bad gateway</body></html>";
        } else if (mode == Mode::WrongFile) {
            body = "{\"code\":200,\"data\":{\"successfiles\":[\"op_0_0\"],\"rate\":1000}}";
        } else if (mode == Mode::Risk) {
            body = "{\"code\":-460,\"message\":\"risk-environment\"}";
        } else if (mode == Mode::PldFail && idx == 2) {
            body = "{\"code\":400,\"message\":\"bad pld\"}";
        } else {
            body = "{\"code\":200,\"data\":{\"successfiles\":[\"" + fileName + "\"],\"rate\":10000}}";
        }
        std::string encodingHeader;
        if (mode == Mode::Gzip) {
            body = gzipStore(body);
            encodingHeader = "Content-Encoding: gzip\r\n";
        }
        const std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n" + encodingHeader +
            "Content-Length: " +
            std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
        send(c, resp.data(), int(resp.size()), 0);
    }
};

ncbl::ScrobbleContext testContext() {
    return scrobblev1::makeContext("12345", "MUSIC_U=TEST_TOKEN; __csrf=TEST_CSRF; NMTID=TEST_NTID");
}
} // namespace

int main() try {
    MockServer srv;
    require(srv.start(), "mock server start");
    const std::string baseUrl = "http://127.0.0.1:" + std::to_string(srv.port);
    const auto ctx = testContext();
    ncbl::SongInfo song;
    song.id = 518066366;
    song.name = "Test Song";
    song.artist = "Test Artist";
    song.timeSeconds = 291;
    ncbl::SourceInfo source;
    source.id = "36780169";
    source.type = "track";
    source.name = "list";

    // 1) Both PLV and PLD accepted; request structure verified by the mock.
    auto rep = scrobblev1::upload(ctx, song, source, 263, 291, false, false, baseUrl, 5);
    require(rep.accepted && rep.plvAccepted && rep.pldAccepted, "both parts accepted");
    require(srv.requests == 2, "two uploads for PLV and PLD");
    require(rep.plvFileName.rfind("op_", 0) == 0 && rep.pldFileName.rfind("op_", 0) == 0, "upload file names");
    require(srv.lastHeaders.find("NeteaseMusicDesktop/3.1.35") != std::string::npos, "desktop User-Agent");
    require(srv.lastHeaders.find("Referer: https://music.163.com/di") != std::string::npos, "Referer");
    require(srv.lastHeaders.find("Content-Type: multipart/form-data; boundary=") != std::string::npos, "multipart content type");
    require(srv.lastHeaders.find("Cookie:") != std::string::npos, "Cookie present");
    require(srv.lastHeaders.find("os=pc") != std::string::npos, "os=pc cookie identity");
    require(srv.lastHeaders.find("MUSIC_U=TEST_TOKEN") != std::string::npos, "auth cookie raw");
    require(srv.lastBody.find("Content-Disposition: form-data; name=\"file\"; filename=\"op_") != std::string::npos, "multipart file part");
    require(srv.lastBody.find("NCBL") != std::string::npos, "NCBL payload present");

    // 2) successfiles missing the uploaded file name -> not accepted.
    srv.reset(MockServer::Mode::WrongFile);
    rep = scrobblev1::upload(ctx, song, source, 263, 291, false, false, baseUrl, 5);
    require(!rep.accepted && !rep.plvAccepted && rep.error == scrobblev1::UploadErrorClass::ServerRejected, "wrong successfiles rejected");

    // 3) Risk-control code -> RiskControl, not retryable.
    srv.reset(MockServer::Mode::Risk);
    rep = scrobblev1::upload(ctx, song, source, 263, 291, false, false, baseUrl, 5);
    require(!rep.accepted && rep.error == scrobblev1::UploadErrorClass::RiskControl && !rep.retryable, "risk code classified");

    // 4) Connection dropped before response -> unknown outcome, retryable.
    srv.reset(MockServer::Mode::Drop);
    rep = scrobblev1::upload(ctx, song, source, 263, 291, false, false, baseUrl, 5);
    require(!rep.accepted && rep.responseUnknown && rep.retryable && rep.error == scrobblev1::UploadErrorClass::Network, "dropped response is unknown");

    // 5) PLV accepted, PLD rejected -> PLV stays accepted, only PLD remains.
    srv.reset(MockServer::Mode::PldFail);
    rep = scrobblev1::upload(ctx, song, source, 263, 291, false, false, baseUrl, 5);
    require(rep.plvAccepted && !rep.pldAccepted && !rep.accepted, "PLV accepted while PLD fails");
    require(rep.error == scrobblev1::UploadErrorClass::ServerRejected && !rep.retryable, "PLD failure classified");
    require(srv.requests == 2, "PLD attempted after PLV");

    // 6) PLV already accepted -> only PLD is uploaded (retry does not resend PLV).
    srv.reset(MockServer::Mode::Accept);
    rep = scrobblev1::upload(ctx, song, source, 263, 291, true, false, baseUrl, 5);
    require(rep.accepted && rep.plvAccepted && rep.pldAccepted && srv.requests == 1, "PLD-only retry after PLV accepted");

    // 7) Gzip-compressed JSON response must be decompressed before JSON parsing.
    srv.reset(MockServer::Mode::Gzip);
    rep = scrobblev1::upload(ctx, song, source, 263, 291, false, false, baseUrl, 5);
    require(rep.accepted && rep.plvAccepted && rep.pldAccepted, "gzip response accepted");
    require(srv.requests == 2, "gzip response used for PLV and PLD");
    require(MockServer::findCaseInsensitive(srv.lastHeaders, "accept-encoding: gzip") != std::string::npos,
            "WinHTTP negotiated gzip");

    // 8) Non-JSON HTML response is classified separately, with HTTP/diagnostic context.
    srv.reset(MockServer::Mode::Html);
    rep = scrobblev1::upload(ctx, song, source, 263, 291, false, false, baseUrl, 5);
    require(!rep.accepted && rep.error == scrobblev1::UploadErrorClass::ServerRejected && rep.httpStatus == 200 &&
            rep.errorDetail.find("html upload response") != std::string::npos &&
            rep.errorDetail.find("http=200") != std::string::npos, "html response classified");

    srv.stop();
    std::cout << "scrobble_v1 mock: ok\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << "scrobble_v1 mock test failed: " << e.what() << "\n";
    return 1;
}

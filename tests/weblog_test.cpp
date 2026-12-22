#include "weblog.hpp"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <atomic>
#include <cctype>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

#pragma comment(lib, "ws2_32.lib")

namespace {
void require(bool c, const char* why) { if (!c) throw std::runtime_error(why); }
std::size_t findCI(const std::string& hay, const std::string& needle) {
    std::string lower;
    for (unsigned char c : hay) lower.push_back(char(std::tolower(c)));
    return lower.find(needle);
}

struct Mock {
    SOCKET ls = INVALID_SOCKET;
    int port = 0;
    std::thread thread;
    std::atomic_bool running{true};
    int responseCode = 200;
    int requests = 0;
    std::string lastHeaders, lastBody;
    bool start() {
        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
        ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (ls == INVALID_SOCKET) return false;
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = 0;
        if (bind(ls, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || listen(ls, 4) != 0) return false;
        sockaddr_in b{};
        int len = sizeof(b);
        if (getsockname(ls, reinterpret_cast<sockaddr*>(&b), &len) != 0) return false;
        port = ntohs(b.sin_port);
        thread = std::thread([this] { run(); });
        return true;
    }
    void stop() {
        running = false;
        if (ls != INVALID_SOCKET) { closesocket(ls); ls = INVALID_SOCKET; }
        if (thread.joinable()) thread.join();
        WSACleanup();
    }
    void reset(int code = 200) { responseCode = code; requests = 0; lastHeaders.clear(); lastBody.clear(); }
    void run() {
        while (running) {
            SOCKET c = accept(ls, nullptr, nullptr);
            if (c == INVALID_SOCKET) break;
            handle(c);
            closesocket(c);
        }
    }
    void handle(SOCKET c) {
        std::string data;
        char buf[4096];
        while (true) {
            int n = recv(c, buf, sizeof(buf), 0);
            if (n <= 0) break;
            data.append(buf, n);
            auto he = data.find("\r\n\r\n");
            if (he != std::string::npos) {
                std::size_t cl = std::string::npos;
                auto p = findCI(data.substr(0, he), "content-length:");
                if (p != std::string::npos) {
                    try { cl = std::stoull(data.substr(p + 15, he - p - 15)); } catch (...) {}
                }
                if (cl != std::string::npos && data.size() >= he + 4 + cl) break;
            }
        }
        auto he = data.find("\r\n\r\n");
        if (he == std::string::npos) return;
        lastHeaders = data.substr(0, he);
        lastBody = data.substr(he + 4);
        ++requests;
        std::string body = responseCode == 200 ? "{\"code\":200,\"data\":\"success\"}"
                                               : "{\"code\":301,\"message\":\"need login\"}";
        std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
            std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
        send(c, resp.data(), int(resp.size()), 0);
    }
};
} // namespace

int main() try {
    const std::string cookie = "os=pc; appver=2.10.6; channel=netease; MUSIC_U=TEST_U; NMTID=TEST_N; __csrf=TEST_CSRF; osver=win11; mode=pc";
    require(music::weblog::filterCookieHeader(cookie) ==
            "MUSIC_U=TEST_U; NMTID=TEST_N; __csrf=TEST_CSRF; osver=win11; mode=pc", "cookie filter drops only os/appver/channel");
    require(music::weblog::csrfFromCookie(cookie) == "TEST_CSRF", "csrf extraction");
    require(music::weblog::buildStartplayLogs(108640) ==
            "[{\"action\":\"startplay\",\"json\":{\"id\":108640,\"type\":\"song\",\"content\":\"id=108640\",\"mainsite\":\"1\",\"mainsiteWeb\":\"1\"}}]",
            "startplay payload");
    require(music::weblog::buildPlayLogs(108640, 242, true) ==
            "[{\"action\":\"play\",\"json\":{\"type\":\"song\",\"wifi\":0,\"download\":0,\"id\":108640,\"time\":242,\"end\":\"ui\",\"mainsite\":\"1\",\"mainsiteWeb\":\"1\",\"content\":\"id=108640\"}}]",
            "play ui payload");
    require(music::weblog::buildPlayLogs(108640, 0, false).find("\"time\":1") != std::string::npos &&
            music::weblog::buildPlayLogs(108640, 0, false).find("\"end\":\"interrupt\"") != std::string::npos,
            "play min time and interrupt end");

    Mock mock;
    require(mock.start(), "mock start");
    const std::string base = "http://127.0.0.1:" + std::to_string(mock.port);
    auto r = music::weblog::uploadStart(108640, cookie, base, 5);
    require(r.accepted && r.httpStatus == 200 && mock.requests == 1, "weblog startplay accepted");
    require(mock.lastHeaders.find("POST /weapi/feedback/weblog?csrf_token=TEST_CSRF") != std::string::npos, "weblog endpoint/query");
    require(mock.lastHeaders.find("Cookie:") != std::string::npos, "cookie header present");
    require(mock.lastHeaders.find("MUSIC_U=TEST_U") != std::string::npos, "auth cookie kept");
    require(mock.lastHeaders.find("os=pc") == std::string::npos &&
            mock.lastHeaders.find("appver=") == std::string::npos &&
            mock.lastHeaders.find("channel=netease") == std::string::npos, "desktop client cookies filtered");
    require(mock.lastHeaders.find("Content-Type: application/x-www-form-urlencoded") != std::string::npos, "weblog content type");
    require(mock.lastBody.find("params=") == 0 && mock.lastBody.find("&encSecKey=") != std::string::npos, "weapi form fields");

    r = music::weblog::uploadFinish(108640, 242, true, cookie, base, 5);
    require(r.accepted && mock.requests == 2, "weblog play accepted");

    mock.reset(301);
    r = music::weblog::uploadStart(108640, cookie, base, 5);
    require(!r.accepted && r.errorClass == "auth" && r.httpStatus == 200 && r.serverCode == 301, "weblog auth refusal");
    mock.stop();

    std::cout << "weblog: ok\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << "weblog test failed: " << e.what() << "\n";
    return 1;
}

#pragma once
// NCBL v3 / PLV-PLD encoder for the Netease desktop-style clientlog upload
// (protocol derived from @neteasecloudmusicapienhanced/api@4.42.0 util/ncbl.js).
// Pure encoding/crypto; no network, UI, D3D11 or cover dependencies.
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace music::ncbl {

struct ScrobbleContext {
    struct App {
        std::string id, urs, pid, nsm, cid, channel, version, versionCode, buildCode, buildType, packageId;
    };
    struct Device {
        std::string id, ti, sign, model, nnid, nuid, csrf, systemType, systemVersion;
    };
    struct Auth {
        std::string id, token, sessionId, vipType;
    };
    App app;
    Device device;
    Auth auth;
    std::int64_t startTime = 0;
    int processId = 0;
};

struct SongInfo {
    std::int64_t id = 0;
    std::string name, artist;
    int bitrate = 320;
    std::string level = "exhigh";
    bool vip = false;
    int timeSeconds = 0;
};

struct SourceInfo {
    std::string id;
    std::string type = "track";
    std::string name = "list";
};

struct PreparedRecords {
    std::string plvBody; // one _plv record
    std::string pldBody; // one _pld record
};

// Context extraction (parse cookie header without URL decoding, force os=pc,
// defaults identical to util/ncbl.js extractContext when called by scrobble_v1).
ScrobbleContext extractContext(std::string_view rawCookieHeader);
std::string buildMetaJson(const ScrobbleContext& ctx);
std::string buildCookieStr(const ScrobbleContext& ctx);
std::string buildPlvJson(const ScrobbleContext& ctx, const SongInfo& song, const SourceInfo& source, std::int64_t nowMs);
std::string buildPldJson(const ScrobbleContext& ctx, const SongInfo& song, const SourceInfo& source,
                         int playedSeconds, std::int64_t nowMs);
PreparedRecords buildRecords(const ScrobbleContext& ctx, const SongInfo& song, const SourceInfo& source,
                             int playedSeconds, int totalSeconds, std::int64_t recordTimeSec, std::int64_t nowMs);

// Crypto primitives (validated against RFC 8439 and upstream vectors).
std::array<std::uint8_t, 32> rsaWrap(const std::array<std::uint8_t, 32>& keyA);
std::vector<std::uint8_t> chacha20Ietf(const std::uint8_t key[32], const std::uint8_t nonce[12],
                                       std::uint32_t counter, const std::uint8_t* in, std::size_t len);
std::vector<std::uint8_t> zstdCompress(std::string_view body);

struct RandomMaterial {
    std::array<std::uint8_t, 32> keyA{};
    std::array<std::uint8_t, 16> uuid{};
    std::uint32_t baseSeq = 0;
};
RandomMaterial randomMaterial();

// Encrypt meta + body into one NCBL v3 payload. Deterministic test overload takes
// explicit keyA/uuid/baseSeq; random overload generates them internally.
std::vector<std::uint8_t> encryptNCBL(std::string_view metaJson, std::string_view body,
                                      const std::array<std::uint8_t, 32>& keyA,
                                      const std::array<std::uint8_t, 16>& uuid,
                                      std::uint32_t baseSeq, std::uint32_t maxFrame = 0x8000);
std::vector<std::uint8_t> encryptNCBL(std::string_view metaJson, std::string_view body,
                                      RandomMaterial& random, std::uint32_t maxFrame = 0x8000);

std::string randomUuidHex();
std::string makeUploadFileName();
struct Multipart {
    std::string boundary;
    std::string fileName;
    std::vector<std::uint8_t> body;
};
Multipart buildMultipart(const std::vector<std::uint8_t>& payload, const std::string& boundary,
                         const std::string& fileName);
constexpr const char* kClientlogHost = "https://clientlog3.music.163.com";
constexpr const char* kClientlogUploadPath = "/api/clientlog/encrypt/upload?multiupload=true";
constexpr const char* kDefaultAppVersion = "3.1.35";

} // namespace music::ncbl

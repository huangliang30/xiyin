#include "ncbl.hpp"
#include <windows.h>
#include <bcrypt.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include "text_util.hpp"
#include "monocypher.h"
#include <zstd.h>

#pragma comment(lib, "bcrypt.lib")

namespace music::ncbl {
namespace {

using text::jsonEscape;
using text::jsonString;
using text::trim;

std::int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}
void randomBytes(std::uint8_t* out, std::size_t len) {
    if (!len) return;
    if (BCryptGenRandom(nullptr, out, ULONG(len), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
        throw std::runtime_error("NCBL random source unavailable");
}
std::uint32_t randomU32() {
    std::uint8_t b[4]{};
    randomBytes(b, 4);
    return std::uint32_t(b[0]) | (std::uint32_t(b[1]) << 8) | (std::uint32_t(b[2]) << 16) | (std::uint32_t(b[3]) << 24);
}

std::uint16_t readLe16(const std::uint8_t* p) {
    return std::uint16_t(p[0]) | (std::uint16_t(p[1]) << 8);
}
std::uint32_t readLe32(const std::uint8_t* p) {
    return std::uint32_t(p[0]) | (std::uint32_t(p[1]) << 8) | (std::uint32_t(p[2]) << 16) | (std::uint32_t(p[3]) << 24);
}
void writeLe16(std::uint8_t* p, std::uint16_t v) { p[0] = std::uint8_t(v & 0xff); p[1] = std::uint8_t(v >> 8); }
void writeLe32(std::uint8_t* p, std::uint32_t v) {
    p[0] = std::uint8_t(v & 0xff); p[1] = std::uint8_t((v >> 8) & 0xff);
    p[2] = std::uint8_t((v >> 16) & 0xff); p[3] = std::uint8_t((v >> 24) & 0xff);
}
void appendLe16(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(std::uint8_t(v & 0xff)); out.push_back(std::uint8_t(v >> 8));
}
void appendLe32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(std::uint8_t(v & 0xff)); out.push_back(std::uint8_t((v >> 8) & 0xff));
    out.push_back(std::uint8_t((v >> 16) & 0xff)); out.push_back(std::uint8_t((v >> 24) & 0xff));
}
std::string toHex(const std::uint8_t* p, std::size_t n) {
    static constexpr char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(n * 2);
    for (std::size_t i = 0; i < n; ++i) { out += hex[p[i] >> 4]; out += hex[p[i] & 15]; }
    return out;
}
std::string jsonArray(const std::vector<std::string>& items) {
    std::string out = "[";
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i) out += ",";
        out += jsonString(items[i]);
    }
    out += "]";
    return out;
}
const std::uint8_t* rsaModulus() {
    static constexpr std::uint8_t N[32] = {
        0xfd,0x90,0xbd,0x46,0x6f,0xf9,0xbc,0x8a,0x3f,0xec,0x2f,0xbc,0xf2,0x63,0xb9,0x0d,
        0x5c,0x56,0x48,0x79,0xfa,0x5d,0x7a,0xab,0x89,0xb3,0x1c,0x1d,0x5c,0xb4,0x13,0x9d
    };
    return N;
}

} // namespace

ScrobbleContext extractContext(std::string_view rawCookieHeader) {
    std::map<std::string, std::string> c;
    std::size_t pos = 0;
    while (pos < rawCookieHeader.size()) {
        auto semi = rawCookieHeader.find(';', pos);
        if (semi == std::string_view::npos) semi = rawCookieHeader.size();
        const auto part = rawCookieHeader.substr(pos, semi - pos);
        const auto eq = part.find('=');
        if (eq != std::string_view::npos && eq > 0) {
            const auto key = trim(part.substr(0, eq));
            if (!key.empty()) c[key] = trim(part.substr(eq + 1));
        }
        pos = semi + 1;
    }
    auto get = [&](const char* k, const char* def) -> std::string {
        auto it = c.find(k);
        return (it != c.end() && !it->second.empty()) ? it->second : std::string(def);
    };
    ScrobbleContext ctx;
    const auto ms = nowMs();
    ctx.app.id = get("appid", "");
    ctx.app.nsm = get("WEVNSM", "1.0.0");
    if (c.find("WNMCID") != c.end() && !c["WNMCID"].empty()) {
        ctx.app.cid = c["WNMCID"];
    } else {
        std::uint8_t r[3]{};
        randomBytes(r, 3);
        ctx.app.cid = toHex(r, 3) + "." + std::to_string(ms) + ".01.0";
    }
    ctx.app.channel = get("channel", "netease");
    ctx.app.version = get("appver", "3.1.35");
    ctx.app.versionCode = get("versioncode", "205293");
    ctx.app.buildCode = get("buildver", "");
    ctx.app.buildType = "release";
    ctx.device.id = get("deviceId", get("sDeviceId", "").c_str());
    ctx.device.ti = get("NMTID", "");
    ctx.device.sign = get("clientSign", "");
    ctx.device.model = get("mode", get("mobilename", "").c_str());
    ctx.device.nnid = get("_ntes_nnid", ",");
    ctx.device.nuid = get("_ntes_nuid", "");
    ctx.device.csrf = get("__csrf", "");
    // scrobble_v1.js forces cookie.os='pc' before extractContext.
    ctx.device.systemType = "pc";
    ctx.device.systemVersion = get("osver", "Microsoft-Windows-10-Professional-build-19045-64bit");
    ctx.auth.id = get("uid", "");
    ctx.auth.token = get("MUSIC_U", "");
    ctx.auth.sessionId = get("JSESSIONID-WYYY", "");
    ctx.auth.vipType = get("vipType", "");
    ctx.startTime = ms;
    ctx.processId = int(10000 + randomU32() % 90000);
    return ctx;
}

std::string buildMetaJson(const ScrobbleContext& ctx) {
    const std::string appver = ctx.app.version + "." + ctx.app.versionCode;
    std::string out = "{";
    out += "\"JSESSIONID-WYYY\":" + jsonString(ctx.auth.sessionId);
    out += ",\"MUSIC_U\":" + jsonString(ctx.auth.token);
    out += ",\"NMTID\":" + jsonString(ctx.device.ti);
    out += ",\"WEVNSM\":" + jsonString(ctx.app.nsm);
    out += ",\"WNMCID\":" + jsonString(ctx.app.cid);
    out += ",\"__csrf\":" + jsonString(ctx.device.csrf);
    out += ",\"_iuqxldmzr_\":\"33\"";
    out += ",\"_ntes_nnid\":" + jsonString(ctx.device.nnid);
    out += ",\"_ntes_nuid\":" + jsonString(ctx.device.nuid);
    out += ",\"appver\":" + jsonString(appver);
    out += ",\"channel\":" + jsonString(ctx.app.channel);
    out += ",\"clientSign\":" + jsonString(ctx.device.sign);
    out += ",\"deviceId\":" + jsonString(ctx.device.id);
    out += ",\"mode\":" + jsonString(ctx.device.model);
    out += ",\"ntes_kaola_ad\":\"1\"";
    out += ",\"os\":" + jsonString(ctx.device.systemType);
    out += ",\"osver\":" + jsonString(ctx.device.systemVersion);
    out += "}";
    return out;
}

std::string buildCookieStr(const ScrobbleContext& ctx) {
    const std::string appver = ctx.app.version + "." + ctx.app.versionCode;
    std::string out;
    auto add = [&](const char* key, const std::string& value) {
        if (!out.empty()) out += "; ";
        out += key;
        out += "=";
        out += value;
    };
    add("JSESSIONID-WYYY", ctx.auth.sessionId);
    add("MUSIC_U", ctx.auth.token);
    add("NMTID", ctx.device.ti);
    add("WEVNSM", ctx.app.nsm);
    add("WNMCID", ctx.app.cid);
    add("__csrf", ctx.device.csrf);
    add("__remember_me", "true");
    add("_iuqxldmzr_", "33");
    add("_ntes_nnid", ctx.device.nnid);
    add("_ntes_nuid", ctx.device.nuid);
    add("appver", appver);
    add("channel", ctx.app.channel);
    add("clientSign", ctx.device.sign);
    add("deviceId", ctx.device.id);
    add("mode", ctx.device.model);
    add("ntes_kaola_ad", "1");
    add("os", ctx.device.systemType);
    add("osver", ctx.device.systemVersion);
    return out;
}

std::string buildPlvJson(const ScrobbleContext& ctx, const SongInfo& song, const SourceInfo& source, std::int64_t nowMsVal) {
    const std::string now = std::to_string(nowMsVal);
    const std::string addRefer = "[F:63][" + now + "#933#" + ctx.app.version + "#" + ctx.app.versionCode +
        "#c9156c3][e][2][23][cell_pc_songlist_song:2|page_pc_songlist_songflow|page_mine_like_music][" +
        std::to_string(song.id) + ":song:x:x|:::|" + source.id + ":list::]";
    const std::vector<std::string> multiRefers = {
        "[F:26][s][18][_ai]",
        "[F:26][s][12][_ai]",
        "[F:63][" + now + "#933#" + ctx.app.version + "#" + ctx.app.versionCode +
            "#c9156c3][e][2][8][cell_pc_main_tab_entrance:6|page_pc_main_tab][我喜欢的音乐:spm::|:::]",
        "[F:26][s][5][_ai]",
        "[F:26][s][0][_ai]",
    };
    std::string out = "{";
    out += "\"mode\":\"circulation\"";
    out += ",\"download\":0";
    out += ",\"alg\":\"\"";
    out += ",\"status\":\"front\"";
    out += ",\"id\":" + jsonString(std::to_string(song.id));
    out += ",\"bitrate\":" + std::to_string(song.bitrate);
    out += ",\"type\":\"song\"";
    out += ",\"is_listentogether\":0";
    out += ",\"source\":" + jsonString(source.name);
    out += ",\"is_heart\":0";
    out += ",\"resource_ratio\":\"\"";
    out += ",\"resource_time\":" + std::to_string(song.timeSeconds);
    out += ",\"musiceffect_id\":\"\"";
    out += ",\"app_mode\":2";
    out += ",\"bitrate_level\":" + jsonString(song.level);
    out += ",\"_addrefer\":" + jsonString(addRefer);
    out += ",\"_multirefers\":" + jsonArray(multiRefers);
    out += ",\"vipType\":" + jsonString(ctx.auth.vipType);
    out += ",\"fee\":1";
    out += ",\"file\":4";
    out += ",\"rightSource\":0";
    out += ",\"sourceId\":" + jsonString(source.id);
    out += ",\"sourcetype\":" + jsonString(source.type);
    out += ",\"libra_abt\":\"\"";
    out += ",\"channel\":" + jsonString(ctx.app.channel);
    out += ",\"curStartChannel\":\"\"";
    out += "}";
    return out;
}

std::string buildPldJson(const ScrobbleContext& ctx, const SongInfo& song, const SourceInfo& source,
                         int playedSeconds, std::int64_t nowMsVal) {
    const std::string now = std::to_string(nowMsVal);
    const std::string addRefer = "[F:63][" + now + "#616#" + ctx.app.version + "#" + ctx.app.versionCode +
        "#c9156c3][e][2][92][btn_pc_cover_play|cell_pc_songlist_song:6|page_pc_songlist_songflow|page_mine_like_music][:::|" +
        std::to_string(song.id) + ":song:x:x|:::|" + source.id + ":list::]";
    const std::vector<std::string> multiRefers = {
        "[F:26][s][87][_ai]", "[F:26][s][81][_ai]", "[F:26][s][75][_ai]",
        "[F:26][s][69][_ai]", "[F:26][s][63][_ai]",
    };
    std::string out = "{";
    out += "\"mode\":\"circulation\"";
    out += ",\"download\":0";
    out += ",\"alg\":\"\"";
    out += ",\"status\":\"front\"";
    out += ",\"id\":" + jsonString(std::to_string(song.id));
    out += ",\"time\":" + std::to_string(playedSeconds);
    out += ",\"type\":\"song\"";
    out += ",\"is_listentogether\":0";
    out += ",\"source\":" + jsonString(source.name);
    out += ",\"is_heart\":0";
    out += ",\"realtime\":" + std::to_string(playedSeconds);
    out += ",\"resource_ratio\":\"\"";
    out += ",\"resource_time\":" + std::to_string(song.timeSeconds);
    out += ",\"musiceffect_id\":\"1001\"";
    out += ",\"app_mode\":1";
    out += ",\"lyriceffect\":\"default\"";
    out += ",\"displayMode\":\"classic\"";
    out += ",\"bitrate\":" + std::to_string(song.bitrate);
    out += ",\"bitrate_level\":" + jsonString(song.level);
    out += ",\"_addrefer\":" + jsonString(addRefer);
    out += ",\"_multirefers\":" + jsonArray(multiRefers);
    out += ",\"vipType\":" + jsonString(ctx.auth.vipType);
    out += ",\"fee\":8";
    out += ",\"file\":4";
    out += ",\"rightSource\":0";
    out += ",\"sourceId\":" + jsonString(source.id);
    out += ",\"sourcetype\":" + jsonString(source.type);
    out += ",\"end\":\"interrupt\"";
    out += ",\"libra_abt\":\"\"";
    out += ",\"channel\":" + jsonString(ctx.app.channel);
    out += ",\"curStartChannel\":\"\"";
    out += "}";
    return out;
}

PreparedRecords buildRecords(const ScrobbleContext& ctx, const SongInfo& song, const SourceInfo& source,
                             int playedSeconds, int totalSeconds, std::int64_t recordTimeSec, std::int64_t nowMsVal) {
    SongInfo use = song;
    use.timeSeconds = totalSeconds;
    PreparedRecords out;
    out.plvBody = std::to_string(recordTimeSec) + "\x01_plv\x01" + buildPlvJson(ctx, use, source, nowMsVal);
    out.pldBody = std::to_string(recordTimeSec) + "\x01_pld\x01" + buildPldJson(ctx, use, source, playedSeconds, nowMsVal);
    return out;
}

std::array<std::uint8_t, 32> rsaWrap(const std::array<std::uint8_t, 32>& keyA) {
    const std::uint8_t* N = rsaModulus();
    if (std::memcmp(keyA.data(), N, 32) >= 0) throw std::runtime_error("NCBL keyA >= modulus");
    BCRYPT_ALG_HANDLE alg{};
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_RSA_ALGORITHM, nullptr, 0) != 0)
        throw std::runtime_error("NCBL RSA provider unavailable");
    struct AlgGuard { BCRYPT_ALG_HANDLE h; ~AlgGuard() { if (h) BCryptCloseAlgorithmProvider(h, 0); } } ag{alg};
    std::uint8_t blob[24 + 3 + 32]{};
    writeLe32(blob, 0x31415352u); // BCRYPT_RSAPUBLIC_MAGIC "RSA1"
    writeLe32(blob + 4, 256);
    writeLe32(blob + 8, 3);
    writeLe32(blob + 12, 32);
    blob[24] = 0x01; blob[25] = 0x00; blob[26] = 0x01;
    std::memcpy(blob + 27, N, 32);
    BCRYPT_KEY_HANDLE key{};
    if (BCryptImportKeyPair(alg, nullptr, BCRYPT_RSAPUBLIC_BLOB, &key, blob, sizeof(blob), 0) != 0)
        throw std::runtime_error("NCBL RSA import failed");
    struct KeyGuard { BCRYPT_KEY_HANDLE h; ~KeyGuard() { if (h) BCryptDestroyKey(h); } } kg{key};
    std::array<std::uint8_t, 32> out{};
    ULONG result = 0;
    if (BCryptEncrypt(key, const_cast<PUCHAR>(keyA.data()), 32, nullptr, nullptr, 0,
                      out.data(), 32, &result, 0) != 0 || result != 32)
        throw std::runtime_error("NCBL RSA wrap failed");
    return out;
}

std::vector<std::uint8_t> chacha20Ietf(const std::uint8_t key[32], const std::uint8_t nonce[12],
                                       std::uint32_t counter, const std::uint8_t* in, std::size_t len) {
    std::vector<std::uint8_t> out(len);
    if (len) crypto_chacha20_ietf(out.data(), in, len, key, nonce, counter);
    return out;
}

std::vector<std::uint8_t> zstdCompress(std::string_view body) {
    const std::size_t cap = ZSTD_compressBound(body.size());
    std::vector<std::uint8_t> out(cap);
    static const char empty[] = "";
    const void* src = body.empty() ? static_cast<const void*>(empty) : static_cast<const void*>(body.data());
    const std::size_t n = ZSTD_compress(out.data(), cap, src, body.size(), 3);
    if (ZSTD_isError(n)) throw std::runtime_error("NCBL zstd compression failed");
    out.resize(n);
    return out;
}

RandomMaterial randomMaterial() {
    RandomMaterial r;
    randomBytes(r.keyA.data(), r.keyA.size());
    if (r.keyA[0] >= 0xA3) r.keyA[0] = 0xA2;
    randomBytes(r.uuid.data(), r.uuid.size());
    r.uuid[6] = std::uint8_t((r.uuid[6] & 0x0f) | 0x40);
    r.uuid[8] = std::uint8_t((r.uuid[8] & 0x3f) | 0x80);
    std::uint8_t sb[2]{};
    randomBytes(sb, 2);
    r.baseSeq = readLe16(sb);
    return r;
}

std::vector<std::uint8_t> encryptNCBL(std::string_view metaJson, std::string_view body,
                                      const std::array<std::uint8_t, 32>& keyAIn,
                                      const std::array<std::uint8_t, 16>& uuid,
                                      std::uint32_t baseSeq, std::uint32_t maxFrame) {
    if (maxFrame == 0 || maxFrame > 0xffffu) throw std::runtime_error("NCBL maxFrame out of range");
    if (metaJson.size() > 60000) throw std::runtime_error("NCBL meta too large");
    auto keyA = keyAIn;
    if (keyA[0] >= 0xA3) keyA[0] = 0xA2;
    const auto keyB = rsaWrap(keyA);
    std::uint8_t nonce[12]{};
    std::memcpy(nonce, uuid.data(), 12);
    const std::uint32_t counter = readLe32(uuid.data() + 12) >> 2;

    const auto metaCipher = chacha20Ietf(keyB.data(), nonce, counter,
        reinterpret_cast<const std::uint8_t*>(metaJson.data()), metaJson.size());
    if (metaCipher.size() > 0xffffu || 70 + 4 + metaCipher.size() > 0xffffu)
        throw std::runtime_error("NCBL meta block too large");
    const std::uint16_t headerLen = std::uint16_t(70 + 4 + metaCipher.size());

    const auto compressed = zstdCompress(body);
    std::vector<std::uint8_t> trailing;
    trailing.reserve(compressed.size() + 32);
    std::uint32_t seq = baseSeq;
    std::size_t off = 0;
    bool first = true;
    while (off < compressed.size() || first) {
        const std::size_t n = std::min<std::size_t>(maxFrame, compressed.size() - off);
        const auto cipher = n ? chacha20Ietf(keyA.data(), nonce, counter, compressed.data() + off, n)
                              : std::vector<std::uint8_t>{};
        appendLe16(trailing, std::uint16_t(n));
        appendLe32(trailing, seq);
        trailing.insert(trailing.end(), cipher.begin(), cipher.end());
        seq++;
        off += n;
        first = false;
        if (compressed.empty()) break;
    }
    if (trailing.size() > 0xffffffffu) throw std::runtime_error("NCBL payload too large");
    const std::uint32_t frameCount = seq - baseSeq;

    std::vector<std::uint8_t> out(70, 0);
    std::memcpy(out.data(), "NCBL", 4);
    writeLe32(out.data() + 4, 3);
    writeLe16(out.data() + 8, headerLen);
    std::memcpy(out.data() + 10, uuid.data(), 16);
    std::memcpy(out.data() + 26, keyB.data(), 32);
    writeLe32(out.data() + 58, baseSeq);
    writeLe32(out.data() + 62, baseSeq + frameCount - 1);
    writeLe32(out.data() + 66, std::uint32_t(trailing.size()));

    out.reserve(70 + 4 + metaCipher.size() + trailing.size());
    appendLe16(out, std::uint16_t(0x4343));
    appendLe16(out, std::uint16_t(metaCipher.size()));
    out.insert(out.end(), metaCipher.begin(), metaCipher.end());
    out.insert(out.end(), trailing.begin(), trailing.end());
    return out;
}

std::vector<std::uint8_t> encryptNCBL(std::string_view metaJson, std::string_view body,
                                      RandomMaterial& random, std::uint32_t maxFrame) {
    return encryptNCBL(metaJson, body, random.keyA, random.uuid, random.baseSeq, maxFrame);
}

std::string randomUuidHex() {
    std::array<std::uint8_t, 16> u{};
    randomBytes(u.data(), u.size());
    return toHex(u.data(), u.size());
}

std::string makeUploadFileName() {
    const std::uint32_t first = 10000u + randomU32() % 90000u;
    const std::uint64_t second = 1u + (static_cast<std::uint64_t>(randomU32()) % 4294967295ULL);
    char buf[64]{};
    std::snprintf(buf, sizeof(buf), "op_%05u_0_%llu", first, static_cast<unsigned long long>(second));
    return buf;
}

Multipart buildMultipart(const std::vector<std::uint8_t>& payload, const std::string& boundary,
                         const std::string& fileName) {
    Multipart out;
    out.boundary = boundary;
    out.fileName = fileName;
    const std::string head = "--" + boundary + "\r\n"
        "Content-Disposition: form-data; name=\"file\"; filename=\"" + fileName + "\"\r\n"
        "Content-Type: multipart/form-data\r\n\r\n";
    const std::string tail = "\r\n--" + boundary + "--\r\n";
    out.body.reserve(head.size() + payload.size() + tail.size());
    out.body.insert(out.body.end(), head.begin(), head.end());
    out.body.insert(out.body.end(), payload.begin(), payload.end());
    out.body.insert(out.body.end(), tail.begin(), tail.end());
    return out;
}

} // namespace music::ncbl

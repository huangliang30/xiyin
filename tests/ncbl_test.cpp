#include "ncbl.hpp"
#include <windows.h>
#include <bcrypt.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using namespace music::ncbl;

namespace {
void require(bool c, const char* why) { if (!c) throw std::runtime_error(why); }
std::vector<std::uint8_t> fromHex(std::string_view h) {
    auto val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    require(h.size() % 2 == 0, "bad hex");
    std::vector<std::uint8_t> out(h.size() / 2);
    for (std::size_t i = 0; i < out.size(); ++i) {
        int hi = val(h[i * 2]), lo = val(h[i * 2 + 1]);
        require(hi >= 0 && lo >= 0, "bad hex digit");
        out[i] = std::uint8_t((hi << 4) | lo);
    }
    return out;
}
std::string toHex(const std::uint8_t* p, std::size_t n) {
    static constexpr char hex[] = "0123456789abcdef";
    std::string out;
    for (std::size_t i = 0; i < n; ++i) { out += hex[p[i] >> 4]; out += hex[p[i] & 15]; }
    return out;
}
std::string hexOf(const std::vector<std::uint8_t>& v) { return toHex(v.data(), v.size()); }
std::array<std::uint8_t, 32> sha256(std::string_view data) {
    BCRYPT_ALG_HANDLE alg{};
    require(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0, "sha provider");
    BCRYPT_HASH_HANDLE hash{};
    require(BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0, "sha create");
    require(BCryptHashData(hash, reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())), ULONG(data.size()), 0) == 0, "sha data");
    std::array<std::uint8_t, 32> digest{};
    require(BCryptFinishHash(hash, digest.data(), 32, 0) == 0, "sha finish");
    BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(alg, 0);
    return digest;
}
std::string sha256Hex(std::string_view data) {
    const auto d = sha256(data);
    return toHex(d.data(), d.size());
}
std::string sha256HexVec(const std::vector<std::uint8_t>& v) {
    return sha256Hex(std::string_view(reinterpret_cast<const char*>(v.data()), v.size()));
}
std::uint16_t le16(const std::vector<std::uint8_t>& v, std::size_t off) {
    return std::uint16_t(v[off]) | (std::uint16_t(v[off + 1]) << 8);
}
std::uint32_t le32(const std::vector<std::uint8_t>& v, std::size_t off) {
    return std::uint32_t(v[off]) | (std::uint32_t(v[off + 1]) << 8) | (std::uint32_t(v[off + 2]) << 16) | (std::uint32_t(v[off + 3]) << 24);
}
} // namespace

int main() try {
    // 1) RFC 8439 section 2.3.2 ChaCha20 vector (counter=1).
    const auto key = fromHex("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f");
    const auto nonceBytes = fromHex("000000000000004a00000000");
    const std::string rfcPlain = "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen would be it.";
    const auto rfcExpected = fromHex("6e2e359a2568f98041ba0728dd0d6981e97e7aec1d4360c20a27afccfd9fae0bf91b65c5524733ab8f593dabcd62b3571639d624e65152ab8f530c359f0861d807ca0dbf500d6a6156a38e088a22b65e52bc514d16ccf806818ce91ab77937365af90bbf74a35be6b40b8eedf2785e42874d");
    require(hexOf(chacha20Ietf(key.data(), nonceBytes.data(), 1, reinterpret_cast<const std::uint8_t*>(rfcPlain.data()), rfcPlain.size())) == hexOf(rfcExpected), "RFC8439 ChaCha20 vector mismatch");
    // in-place round-trip / arbitrary lengths
    for (std::size_t n : {std::size_t(0), std::size_t(1), std::size_t(63), std::size_t(64), std::size_t(65), std::size_t(1000)}) {
        std::vector<std::uint8_t> data(n);
        for (std::size_t i = 0; i < n; ++i) data[i] = std::uint8_t(i * 37 + 11);
        auto c = chacha20Ietf(key.data(), nonceBytes.data(), 0xfffffff0u, data.data(), data.size());
        auto p = chacha20Ietf(key.data(), nonceBytes.data(), 0xfffffff0u, c.data(), c.size());
        require(p == data, "ChaCha20 round-trip mismatch");
    }

    // 2) RSA-256 wrap vector.
    std::array<std::uint8_t, 32> keyA{};
    const auto keyABytes = fromHex("0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20");
    std::copy(keyABytes.begin(), keyABytes.end(), keyA.begin());
    const auto keyB = rsaWrap(keyA);
    require(hexOf(std::vector<std::uint8_t>(keyB.begin(), keyB.end())) ==
            "6bbe1d33edab42781e9413abedb5d845a16ac5cbd798efc8f4bf5c57d8a11719", "RSA wrap vector mismatch");

    // 3) NCBL primary deterministic vector (zstd on Node v24.22.3).
    const auto uuidBytes = fromHex("00112233445566778899aabbccddeeff");
    std::array<std::uint8_t, 16> uuid{};
    std::copy(uuidBytes.begin(), uuidBytes.end(), uuid.begin());
    const std::string meta = "{\"test\":\"meta\",\"n\":1}";
    const std::string body = "hello NCBL body";
    const auto vec = encryptNCBL(meta, body, keyA, uuid, 0x1234);
    const std::string expectedHex = "4e43424c030000005f0000112233445566778899aabbccddeeff6bbe1d33edab42781e9413abedb5d845a16ac5cbd798efc8f4bf5c57d8a1171934120000341200001e0000004343150087f1ea08b035034016a8e2e2a2b2fec8c6880fb0d4180034120000f238af125d85cdad3511f1c6fc8f26d68a461da5ef0c3968";
    require(hexOf(vec) == expectedHex, "NCBL primary vector mismatch (zstd params/JSON?)");
    require(vec.size() == 125 && le16(vec, 8) == 95 && le32(vec, 58) == 4660 && le32(vec, 62) == 4660 && le32(vec, 66) == 30, "NCBL primary header mismatch");
    require(le16(vec, 70) == 0x4343 && le16(vec, 72) == 21, "NCBL meta block header mismatch");
    require(le16(vec, 95) == 24 && le32(vec, 97) == 4660, "NCBL frame header mismatch");

    // 4) Empty body vector (one empty frame).
    const auto emptyVec = encryptNCBL(meta, "", keyA, uuid, 0x1234);
    require(emptyVec.size() == 110 && sha256HexVec(emptyVec) == "1752b5a3b99b5be8abd607b9a91531d7f1fc0bd77b3cb0b4312dc717f63a6fb2", "NCBL empty-body vector mismatch");
    require(le32(emptyVec, 62) == 4660 && le32(emptyVec, 66) == 15, "NCBL empty-body frame fields mismatch");

    // 5) Multi-frame vector: 80000-byte deterministic body from SHA-256 counter blocks.
    std::vector<std::uint8_t> bigBody;
    for (int i = 0; bigBody.size() < 80000; ++i) {
        const std::string seed = "xiyin-ncbl-vector-" + std::to_string(i);
        const auto d = sha256(seed);
        bigBody.insert(bigBody.end(), d.begin(), d.end());
    }
    bigBody.resize(80000);
    require(sha256HexVec(bigBody) == "330f2edb5146708c11a035ea75e7655fa5b37dc702239cbadfcc427f91674d73", "multi-frame body hash mismatch");
    const auto bigVec = encryptNCBL(meta, std::string_view(reinterpret_cast<const char*>(bigBody.data()), bigBody.size()), keyA, uuid, 0x1234);
    require(bigVec.size() == 80125 && sha256HexVec(bigVec) == "3369425540ef7a04876f7f5b9160a079f562621943d905c5dcc5e0e39d0fa660", "NCBL multi-frame vector mismatch");
    require(le32(bigVec, 58) == 4660 && le32(bigVec, 62) == 4662 && le32(bigVec, 66) == 80030, "NCBL multi-frame header mismatch");
    {
        std::size_t off = le16(bigVec, 8);
        const std::uint32_t lens[3] = {32768, 32768, 14476};
        const std::uint32_t seqs[3] = {4660, 4661, 4662};
        for (int i = 0; i < 3; ++i) {
            require(off + 6 <= bigVec.size() && le16(bigVec, off) == lens[i] && le32(bigVec, off + 2) == seqs[i], "NCBL multi-frame frame table mismatch");
            off += 6 + lens[i];
        }
        require(off == bigVec.size(), "NCBL multi-frame final offset mismatch");
    }

    // 6) PLV/PLD golden vectors (Date.now frozen at 1700000000000).
    ScrobbleContext ctx;
    ctx.app.id = ""; ctx.app.urs = ""; ctx.app.pid = "";
    ctx.app.nsm = "1.0.0"; ctx.app.cid = "aabbcc.1700000000000.01.0"; ctx.app.channel = "netease";
    ctx.app.version = "3.1.35"; ctx.app.versionCode = "205293"; ctx.app.buildCode = ""; ctx.app.buildType = "release"; ctx.app.packageId = "";
    ctx.device.id = ""; ctx.device.ti = ""; ctx.device.sign = ""; ctx.device.model = "";
    ctx.device.nnid = ","; ctx.device.nuid = ""; ctx.device.csrf = "";
    ctx.device.systemType = "pc"; ctx.device.systemVersion = "Microsoft-Windows-10-Professional-build-19045-64bit";
    ctx.auth.id = ""; ctx.auth.token = "TEST_TOKEN"; ctx.auth.sessionId = ""; ctx.auth.vipType = "";
    ctx.startTime = 0; ctx.processId = 12345;
    SongInfo song; song.id = 518066366; song.name = "Test Song"; song.artist = "Test Artist";
    song.bitrate = 320; song.level = "exhigh"; song.vip = false; song.timeSeconds = 291;
    SourceInfo source; source.id = "36780169"; source.type = "track"; source.name = "list";
    const auto rec = buildRecords(ctx, song, source, 291, 291, 1700000000, 1700000000000LL);
    require(rec.plvBody.size() == 834 && sha256Hex(rec.plvBody) == "9be38870a009f8620cb88f7f868d9705a6c3c651236739c3f8a54846e466ac7f", "PLV golden vector mismatch");
    require(rec.pldBody.size() == 840 && sha256Hex(rec.pldBody) == "6d9bb769941ddff9cefa887d6b9c1b74be3f8367cce518785cff8b788ea50000", "PLD golden vector mismatch");
    require(rec.plvBody.rfind("1700000000\x01_plv\x01{", 0) == 0, "PLV record prefix mismatch");
    require(rec.pldBody.rfind("1700000000\x01_pld\x01{", 0) == 0, "PLD record prefix mismatch");

    // 7) Context extraction: no URL decoding, forced os=pc, defaults, cookie/meta differences.
    const auto c = extractContext("MUSIC_U=abc+def==; __csrf=cs; NMTID=nt; os=osx; appver=3.1.35; versioncode=205293; WNMCID=wmc; WEVNSM=1.0.0");
    require(c.device.systemType == "pc", "context must force os=pc");
    require(c.auth.token == "abc+def==" && c.device.csrf == "cs" && c.device.ti == "nt", "cookie values must stay raw");
    require(c.app.cid == "wmc" && c.app.version == "3.1.35" && c.app.versionCode == "205293", "explicit cookie fields");
    require(c.device.systemVersion == "Microsoft-Windows-10-Professional-build-19045-64bit" && c.app.channel == "netease", "context defaults");
    const std::string metaJson = buildMetaJson(c);
    const std::string cookieStr = buildCookieStr(c);
    require(metaJson.find("\"MUSIC_U\":\"abc+def==\"") != std::string::npos, "meta MUSIC_U escaped/raw");
    require(metaJson.find("__remember_me") == std::string::npos, "meta must not contain __remember_me");
    require(cookieStr.find("MUSIC_U=abc+def==") != std::string::npos, "cookie raw value");
    require(cookieStr.find("__remember_me=true") != std::string::npos, "cookie __remember_me");
    require(cookieStr.find("os=pc") != std::string::npos && cookieStr.find("appver=3.1.35.205293") != std::string::npos, "cookie identity fields");

    // 8) keyA clamping (0xff -> 0xa2) and multipart structure.
    std::array<std::uint8_t, 32> high{};
    high[0] = 0xff;
    const auto clamped = encryptNCBL(meta, body, high, uuid, 0x1234);
    auto clampedKey = high;
    clampedKey[0] = 0xA2;
    const auto expectedKeyB = rsaWrap(clampedKey);
    require(std::memcmp(clamped.data() + 26, expectedKeyB.data(), 32) == 0, "keyA clamp mismatch");
    const std::vector<std::uint8_t> payload = {'A', 'B', 0, 1, 2};
    const auto mp = buildMultipart(payload, "00112233445566778899aabbccddeeff", "op_12345_0_42");
    const std::string expectedMp = "--00112233445566778899aabbccddeeff\r\n"
        "Content-Disposition: form-data; name=\"file\"; filename=\"op_12345_0_42\"\r\n"
        "Content-Type: multipart/form-data\r\n\r\n";
    const std::string expectedTail = "\r\n--00112233445566778899aabbccddeeff--\r\n";
    std::string mpStr(reinterpret_cast<const char*>(mp.body.data()), mp.body.size());
    require(mpStr.rfind(expectedMp, 0) == 0, "multipart head mismatch");
    require(mpStr.size() == expectedMp.size() + payload.size() + expectedTail.size(), "multipart length mismatch");
    require(mpStr.substr(mpStr.size() - expectedTail.size()) == expectedTail, "multipart tail mismatch");

    std::cout << "ncbl: ok\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << "ncbl test failed: " << e.what() << "\n";
    return 1;
}

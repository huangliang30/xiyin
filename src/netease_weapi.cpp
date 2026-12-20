#include "netease_weapi.hpp"
#include <windows.h>
#include <bcrypt.h>
#include <wincrypt.h>
#include <algorithm>
#include <array>
#include <stdexcept>
#include <vector>

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "crypt32.lib")

namespace music::netease {
namespace {

constexpr char kPresetKey[] = "0CoJUm6Qyw8W8jud";
constexpr char kIv[] = "0102030405060708";
constexpr char kBase62[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
// Netease weapi RSA public modulus / exponent (e = 65537).
constexpr char kModulusHex[] =
    "e0b509f6259df8642dbc35662901477df22677ec152b5ff68ace615bb7b725152b3ab17a876aea8a5aa76d2e417629ec4"
    "ee341f56135fccf695280104e0312ecbda92557c93870114af6c9d05c4f7f0c3685b7a46bee255932575cce10b424d813"
    "cfe4875d3e82047b97ddef52741d546b8e289dc6935b3ece0462db0a22b8e7";

std::string urlEncode(std::string_view s) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') out += char(c);
        else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
    }
    return out;
}

std::vector<unsigned char> hexDecode(std::string_view hex) {
    auto val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    if (hex.size() % 2) throw std::runtime_error("加密参数无效");
    std::vector<unsigned char> out(hex.size() / 2);
    for (size_t i = 0; i < out.size(); ++i) {
        int hi = val(hex[i * 2]), lo = val(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) throw std::runtime_error("加密参数无效");
        out[i] = (unsigned char)((hi << 4) | lo);
    }
    return out;
}

std::string base64(std::string_view raw) {
    DWORD needed = 0;
    if (!CryptBinaryToStringA(reinterpret_cast<const BYTE*>(raw.data()), DWORD(raw.size()),
                              CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &needed) || !needed)
        throw std::runtime_error("编码失败");
    std::string out(needed, '\0');
    if (!CryptBinaryToStringA(reinterpret_cast<const BYTE*>(raw.data()), DWORD(raw.size()),
                              CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, out.data(), &needed))
        throw std::runtime_error("编码失败");
    out.resize(needed);
    while (!out.empty() && out.back() == '\0') out.pop_back();
    return out;
}

std::string aesCbcEncrypt(std::string_view key, std::string_view plain) {
    BCRYPT_ALG_HANDLE alg{};
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, nullptr, 0) != 0)
        throw std::runtime_error("加密组件不可用");
    struct Alg { BCRYPT_ALG_HANDLE h; ~Alg() { BCryptCloseAlgorithmProvider(h, 0); } } ag{alg};
    if (BCryptSetProperty(alg, BCRYPT_CHAINING_MODE,
                          reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_CBC)),
                          ULONG(sizeof(BCRYPT_CHAIN_MODE_CBC)), 0) != 0)
        throw std::runtime_error("加密组件不可用");
    BCRYPT_KEY_HANDLE keyHandle{};
    if (BCryptGenerateSymmetricKey(alg, &keyHandle, nullptr, 0,
                                   reinterpret_cast<PUCHAR>(const_cast<char*>(key.data())), ULONG(key.size()), 0) != 0)
        throw std::runtime_error("加密失败");
    struct Key { BCRYPT_KEY_HANDLE h; ~Key() { BCryptDestroyKey(h); } } kg{keyHandle};
    std::array<unsigned char, 16> iv{};
    std::copy_n(reinterpret_cast<const unsigned char*>(kIv), 16, iv.begin());
    ULONG needed = 0;
    if (BCryptEncrypt(keyHandle, reinterpret_cast<PUCHAR>(const_cast<char*>(plain.data())), ULONG(plain.size()),
                      nullptr, iv.data(), ULONG(iv.size()), nullptr, 0, &needed, BCRYPT_BLOCK_PADDING) != 0 || !needed)
        throw std::runtime_error("加密失败");
    std::string out(needed, '\0');
    std::copy_n(reinterpret_cast<const unsigned char*>(kIv), 16, iv.begin());
    if (BCryptEncrypt(keyHandle, reinterpret_cast<PUCHAR>(const_cast<char*>(plain.data())), ULONG(plain.size()),
                      nullptr, iv.data(), ULONG(iv.size()), reinterpret_cast<PUCHAR>(out.data()), ULONG(out.size()),
                      &needed, BCRYPT_BLOCK_PADDING) != 0)
        throw std::runtime_error("加密失败");
    out.resize(needed);
    return out;
}

std::string rsaEncryptHex(std::string_view secretKey) {
    auto modulus = hexDecode(kModulusHex);
    const std::array<unsigned char, 3> exp{0x01, 0x00, 0x01};
    std::vector<unsigned char> blob(sizeof(BCRYPT_RSAKEY_BLOB) + exp.size() + modulus.size());
    auto* hdr = reinterpret_cast<BCRYPT_RSAKEY_BLOB*>(blob.data());
    hdr->Magic = BCRYPT_RSAPUBLIC_MAGIC;
    hdr->BitLength = ULONG(modulus.size() * 8);
    hdr->cbPublicExp = ULONG(exp.size());
    hdr->cbModulus = ULONG(modulus.size());
    std::copy(exp.begin(), exp.end(), blob.data() + sizeof(BCRYPT_RSAKEY_BLOB));
    std::copy(modulus.begin(), modulus.end(), blob.data() + sizeof(BCRYPT_RSAKEY_BLOB) + exp.size());
    BCRYPT_ALG_HANDLE alg{};
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_RSA_ALGORITHM, nullptr, 0) != 0)
        throw std::runtime_error("加密组件不可用");
    struct Alg { BCRYPT_ALG_HANDLE h; ~Alg() { BCryptCloseAlgorithmProvider(h, 0); } } ag{alg};
    BCRYPT_KEY_HANDLE key{};
    if (BCryptImportKeyPair(alg, nullptr, BCRYPT_RSAPUBLIC_BLOB, &key, blob.data(), ULONG(blob.size()), 0) != 0)
        throw std::runtime_error("加密失败");
    struct Key { BCRYPT_KEY_HANDLE h; ~Key() { BCryptDestroyKey(h); } } kg{key};
    // Netease weapi uses raw RSA (no PKCS#1 padding) on the REVERSED secret string:
    // encSecKey = rsa_nopad(reverse(secretKey))^e mod n. CNG wants a modulus-sized
    // big-endian block, so left-pad the 16 reversed key bytes with zeros.
    if (secretKey.size() > modulus.size()) throw std::runtime_error("加密参数过长");
    std::vector<unsigned char> block(modulus.size(), 0);
    for (size_t i = 0; i < secretKey.size(); ++i)
        block[block.size() - 1 - i] = static_cast<unsigned char>(secretKey[i]);
    ULONG needed = 0;
    if (BCryptEncrypt(key, block.data(), ULONG(block.size()), nullptr, nullptr, 0, nullptr, 0, &needed, 0) != 0)
        throw std::runtime_error("加密失败");
    std::vector<unsigned char> out(needed);
    if (BCryptEncrypt(key, block.data(), ULONG(block.size()), nullptr, nullptr, 0, out.data(), ULONG(out.size()),
                      &needed, 0) != 0)
        throw std::runtime_error("加密失败");
    out.resize(needed);
    static constexpr char hex[] = "0123456789abcdef";
    std::string hexOut;
    hexOut.reserve(out.size() * 2);
    for (unsigned char b : out) { hexOut += hex[b >> 4]; hexOut += hex[b & 15]; }
    return hexOut;
}

} // namespace

WeApiPayload weapiEncrypt(std::string_view json, std::string_view csrfToken) {
    // csrf_token is derived from __csrf cookie if present; caller passes it.
    std::string first = aesCbcEncrypt(kPresetKey, json);
    std::string b64First = base64(first);
    // Random 16-char secret key from base62 (same distribution as browser implementation).
    std::array<unsigned char, 16> seed{};
    if (BCryptGenRandom(nullptr, seed.data(), ULONG(seed.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
        throw std::runtime_error("随机数生成失败");
    std::string secret(16, 'a');
    for (size_t i = 0; i < 16; ++i) secret[i] = kBase62[seed[i] % (sizeof(kBase62) - 1)];
    std::string second = aesCbcEncrypt(secret, b64First);
    WeApiPayload out;
    out.params = urlEncode(base64(second));
    out.encSecKey = urlEncode(rsaEncryptHex(secret));
    return out;
}

} // namespace music::netease

#pragma once
// Netease weapi request encryption (AES-128-CBC double encryption + RSA-published encSecKey).
// Uses only Windows CNG/BCrypt and CryptoAPI base64; no third-party crypto library.
#include <string>
#include <string_view>

namespace music::netease {

struct WeApiPayload {
    std::string params;    // url-encoded base64 ciphertext
    std::string encSecKey; // url-encoded hex RSA ciphertext
};

// `json` is the plain JSON request object, e.g. {"name":"test","csrf_token":""}.
WeApiPayload weapiEncrypt(std::string_view json, std::string_view csrfToken = {});

} // namespace music::netease

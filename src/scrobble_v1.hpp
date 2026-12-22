#pragma once
// scrobble_v1 protocol adapter: builds PLV/PLD uploads via NCBLEncoder and
// posts NCBL multipart payloads to clientlog3. No UI/D3D/cover dependencies.
#include "ncbl.hpp"
#include <string>
#include <string_view>

namespace music::scrobblev1 {

enum class UploadErrorClass {
    None,
    ProtocolEncoding,
    Crypto,
    Compression,
    Multipart,
    Tls,
    Network,
    Auth,
    ServerRejected,
    RiskControl,
    UnknownResponse
};
const char* errorClassName(UploadErrorClass cls);

struct UploadReport {
    bool plvAccepted = false;
    bool pldAccepted = false;
    bool accepted = false;        // both PLV and PLD accepted by server receipt
    bool responseUnknown = false; // request may have reached server but outcome unknown
    bool retryable = false;
    std::string plvFileName, pldFileName;
    int httpStatus = 0;
    int serverCode = 0;
    bool ratePresent = false;
    long long rate = -1;
    UploadErrorClass error = UploadErrorClass::None;
    std::string errorDetail; // human readable, never contains cookies/tokens
};

// Build the NCBL context from a provider session snapshot. Raw cookie values are
// preserved (no URL decoding), os is forced to "pc" per scrobble_v1.js.
ncbl::ScrobbleContext makeContext(std::string_view accountId, std::string_view cookieHeader);

// Uploads PLV (unless already accepted) then PLD; PLV failure prevents PLD send.
// `playedSeconds` is the actually listened duration, `totalSeconds` the track duration.
UploadReport upload(const ncbl::ScrobbleContext& ctx, const ncbl::SongInfo& song, const ncbl::SourceInfo& source,
                    int playedSeconds, int totalSeconds, bool plvAlreadyAccepted = false,
                    bool pldAlreadyAccepted = false, const std::string& baseUrl = ncbl::kClientlogHost,
                    int timeoutSeconds = 15);

} // namespace music::scrobblev1

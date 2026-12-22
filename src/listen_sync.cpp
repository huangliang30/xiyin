#include "listen_sync.hpp"
#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <random>
#include <utility>

#pragma comment(lib, "bcrypt.lib")

namespace music::listensync {
namespace {

std::string dayKey(std::int64_t ts) {
    std::time_t t = static_cast<std::time_t>(ts);
    std::tm lt{};
    if (localtime_s(&lt, &t) != 0) return {};
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d", lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday);
    return buf;
}
std::string weekStartKey(std::int64_t ts) {
    std::time_t t = static_cast<std::time_t>(ts);
    std::tm lt{};
    if (localtime_s(&lt, &t) != 0) return {};
    const int daysSinceMonday = (lt.tm_wday + 6) % 7;
    return dayKey(ts - std::int64_t(daysSinceMonday) * 86400);
}
std::string monthPrefix(std::int64_t ts) {
    std::time_t t = static_cast<std::time_t>(ts);
    std::tm lt{};
    if (localtime_s(&lt, &t) != 0) return {};
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "%04d-%02d", lt.tm_year + 1900, lt.tm_mon + 1);
    return buf;
}
std::string makeSessionId(std::int64_t nowSeconds) {
    static std::atomic<std::uint64_t> counter{0};
    static thread_local std::mt19937_64 rng([] {
        std::random_device rd;
        std::seed_seq seq{rd(), rd(), rd(), rd()};
        return std::mt19937_64(seq);
    }());
    char buf[64]{};
    std::snprintf(buf, sizeof(buf), "ls-%lld-%llu-%016llx", static_cast<long long>(nowSeconds),
                  static_cast<unsigned long long>(++counter), static_cast<unsigned long long>(rng()));
    return buf;
}

void writeSessionV2(std::ostream& out, const PlaySession& s) {
    out << std::quoted(s.sessionId) << ' ' << std::quoted(s.songId) << ' ' << std::quoted(s.accountKey) << ' '
        << std::quoted(s.title) << ' ' << std::quoted(s.artist) << ' ' << std::quoted(s.album) << ' '
        << std::quoted(s.sourceId) << ' ' << std::quoted(s.sourcePlaylist) << ' ' << std::quoted(s.endReason) << ' '
        << s.startedAt << ' ' << s.endedAt << ' ' << s.lastAttemptAt << ' ' << s.nextAttemptAt << ' '
        << s.actualListenSeconds << ' ' << s.durationSeconds << ' ' << s.completionRatio << ' '
        << int(s.syncState) << ' ' << s.retryCount << ' ' << (s.deliveryUnknown ? 1 : 0) << ' '
        << (s.plvAccepted ? 1 : 0) << ' ' << (s.pldAccepted ? 1 : 0) << ' '
        << std::quoted(s.plvFileName) << ' ' << std::quoted(s.pldFileName) << ' '
        << s.uploadHttpStatus << ' ' << s.uploadServerCode << ' '
        << std::quoted(s.lastErrorClass) << ' ' << std::quoted(s.lastError) << ' '
        << (s.clockAnomaly ? 1 : 0) << ' ' << (s.recovered ? 1 : 0) << ' '
        << s.verifyOutcome << ' ' << s.verifyAttempts << ' ' << s.verifyLastAt << ' ' << s.verifyNextAt;
}
bool readSessionV2(std::istream& in, PlaySession& s) {
    int state = 0, deliveryUnknown = 0, plv = 0, pld = 0, anomaly = 0, rec = 0;
    if (!(in >> std::quoted(s.sessionId) >> std::quoted(s.songId) >> std::quoted(s.accountKey) >>
          std::quoted(s.title) >> std::quoted(s.artist) >> std::quoted(s.album) >> std::quoted(s.sourceId) >>
          std::quoted(s.sourcePlaylist) >> std::quoted(s.endReason) >> s.startedAt >> s.endedAt >>
          s.lastAttemptAt >> s.nextAttemptAt >> s.actualListenSeconds >> s.durationSeconds >> s.completionRatio >>
          state >> s.retryCount >> deliveryUnknown >> plv >> pld >> std::quoted(s.plvFileName) >>
          std::quoted(s.pldFileName) >> s.uploadHttpStatus >> s.uploadServerCode >> std::quoted(s.lastErrorClass) >>
          std::quoted(s.lastError) >> anomaly >> rec >> s.verifyOutcome >> s.verifyAttempts >> s.verifyLastAt >>
          s.verifyNextAt))
        return false;
    s.syncState = static_cast<SyncState>(std::clamp(state, 0, 4));
    s.deliveryUnknown = deliveryUnknown != 0;
    s.plvAccepted = plv != 0;
    s.pldAccepted = pld != 0;
    s.clockAnomaly = anomaly != 0;
    s.recovered = rec != 0;
    return true;
}
void writeSessionV3(std::ostream& out, const PlaySession& s) {
    writeSessionV2(out, s);
    out << ' ' << s.uploadChannel;
}
bool readSessionV3(std::istream& in, PlaySession& s) {
    if (!readSessionV2(in, s)) return false;
    int channel = 0;
    if (!(in >> channel)) return false;
    s.uploadChannel = std::clamp(channel, 0, 1);
    return true;
}
// Legacy (version 1) session layout used before scrobble_v1 integration.
bool readSessionV1(std::istream& in, PlaySession& s, std::string& legacyAccount) {
    int state = 0, rec = 0;
    if (!(in >> std::quoted(s.sessionId) >> std::quoted(s.songId) >> std::quoted(s.sourceId) >>
          std::quoted(legacyAccount) >> std::quoted(s.title) >> std::quoted(s.artist) >> std::quoted(s.album) >>
          std::quoted(s.sourcePlaylist) >> std::quoted(s.endReason) >> s.startedAt >> s.endedAt >>
          s.lastAttemptAt >> s.actualListenSeconds >> s.durationSeconds >> s.completionRatio >> state >>
          s.retryCount >> std::quoted(s.lastError) >> rec))
        return false;
    s.recovered = rec != 0;
    // legacy: 0 Pending, 1 Synced, 2 Ineligible, 3 Dispatching, 4 Failed, 5 LocalOnly
    switch (state) {
    case 0: s.syncState = SyncState::UploadPending; break;
    case 1: s.syncState = SyncState::UploadAccepted; s.verifyOutcome = 0; break;
    case 3: s.syncState = SyncState::UploadPending; s.deliveryUnknown = true; break;
    case 4: s.syncState = SyncState::UploadFailed; s.lastErrorClass = "legacy_failed"; break;
    default: s.syncState = SyncState::LocalRecorded; break;
    }
    s.accountKey = legacyAccount.empty() ? std::string{} : accountKeyFor(legacyAccount);
    return true;
}

} // namespace

std::string accountKeyFor(std::string_view uid) {
    if (uid.empty()) return {};
    const std::string input = "xiyin.listen.account|" + std::string(uid);
    BCRYPT_ALG_HANDLE alg{};
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) return {};
    struct AlgGuard { BCRYPT_ALG_HANDLE h; ~AlgGuard() { if (h) BCryptCloseAlgorithmProvider(h, 0); } } ag{alg};
    BCRYPT_HASH_HANDLE hash{};
    if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) != 0) return {};
    struct HashGuard { BCRYPT_HASH_HANDLE h; ~HashGuard() { if (h) BCryptDestroyHash(h); } } hg{hash};
    if (BCryptHashData(hash, reinterpret_cast<PUCHAR>(const_cast<char*>(input.data())), ULONG(input.size()), 0) != 0) return {};
    std::uint8_t digest[32]{};
    if (BCryptFinishHash(hash, digest, 32, 0) != 0) return {};
    static constexpr char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (unsigned char b : digest) { out += hex[b >> 4]; out += hex[b & 15]; }
    return out;
}

void ListenSync::configure(std::filesystem::path file, Policy policy) {
    file_ = std::move(file);
    policy_ = policy;
}

bool ListenSync::save() const {
    if (file_.empty()) return false;
    std::error_code ec;
    if (!file_.parent_path().empty()) std::filesystem::create_directories(file_.parent_path(), ec);
    std::filesystem::path temp = file_;
    temp += L".tmp";
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out << "3\n";
    out << std::setprecision(17);
    out << "totals " << totalSeconds_ << ' ' << lastAcceptedAt_ << ' ' << lastVerifiedAt_ << '\n';
    out << "pending " << pending_.size() << '\n';
    for (const auto& s : pending_) { writeSessionV3(out, s); out << '\n'; }
    out << "history " << history_.size() << '\n';
    for (const auto& s : history_) { writeSessionV3(out, s); out << '\n'; }
    out << "days " << days_.size() << '\n';
    for (const auto& [key, d] : days_)
        out << std::quoted(d.date.empty() ? key : d.date) << ' ' << d.seconds << ' ' << d.played << ' ' << d.valid << '\n';
    out << "songs " << songs_.size() << '\n';
    for (const auto& [key, s] : songs_)
        out << std::quoted(s.songId.empty() ? key : s.songId) << ' ' << std::quoted(s.title) << ' '
            << std::quoted(s.artist) << ' ' << std::quoted(s.album) << ' ' << s.seconds << ' ' << s.plays << ' '
            << s.validPlays << ' ' << s.lastPlayedAt << '\n';
    out << "artists " << artists_.size() << '\n';
    for (const auto& [key, a] : artists_)
        out << std::quoted(a.artist.empty() ? key : a.artist) << ' ' << a.seconds << ' ' << a.plays << '\n';
    out << "active " << (hasActive_ ? 1 : 0) << '\n';
    if (hasActive_) { writeSessionV3(out, active_); out << '\n'; }
    out.close();
    if (!out) return false;
    return MoveFileExW(temp.c_str(), file_.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
}

bool ListenSync::load() {
    hasActive_ = false; active_ = PlaySession{};
    wasPlaying_ = false; lastPosition_ = 0; persistedListen_ = 0;
    hasObserveSample_ = false; lastObserveUtc_ = 0;
    pending_.clear(); history_.clear(); days_.clear(); songs_.clear(); artists_.clear();
    totalSeconds_ = 0; lastAcceptedAt_ = 0; lastVerifiedAt_ = 0;
    if (file_.empty()) return false;
    std::error_code ec;
    if (!std::filesystem::exists(file_, ec)) return false;
    std::ifstream in(file_, std::ios::binary);
    if (!in) return false;
    int version = 0;
    if (!(in >> version) || (version != 1 && version != 2 && version != 3)) return false;
    auto readSession = [&](PlaySession& s) {
        if (version == 3) return readSessionV3(in, s);
        if (version == 2) return readSessionV2(in, s);
        std::string legacyAccount;
        return readSessionV1(in, s, legacyAccount);
    };
    std::string tag;
    std::size_t n = 0;
    if (version >= 2) {
        if (!(in >> tag >> totalSeconds_ >> lastAcceptedAt_ >> lastVerifiedAt_) || tag != "totals") return false;
    } else {
        if (!(in >> tag >> totalSeconds_ >> lastAcceptedAt_) || tag != "totals") return false;
        lastVerifiedAt_ = 0;
    }
    if (!(in >> tag >> n) || tag != "pending" || n > 5000) return false;
    for (std::size_t i = 0; i < n; ++i) {
        PlaySession s;
        if (!readSession(s)) break;
        pending_.push_back(std::move(s));
    }
    if (!(in >> tag >> n) || tag != "history" || n > kMaxHistory + 100) return false;
    for (std::size_t i = 0; i < n; ++i) {
        PlaySession s;
        if (!readSession(s)) break;
        history_.push_back(std::move(s));
    }
    if (!(in >> tag >> n) || tag != "days" || n > 10000) return false;
    for (std::size_t i = 0; i < n; ++i) {
        DayStats d;
        if (!(in >> std::quoted(d.date) >> d.seconds >> d.played >> d.valid)) break;
        if (!d.date.empty()) days_[d.date] = d;
    }
    if (!(in >> tag >> n) || tag != "songs" || n > 100000) return false;
    for (std::size_t i = 0; i < n; ++i) {
        SongStats s;
        if (!(in >> std::quoted(s.songId) >> std::quoted(s.title) >> std::quoted(s.artist) >> std::quoted(s.album) >>
              s.seconds >> s.plays >> s.validPlays >> s.lastPlayedAt)) break;
        if (!s.songId.empty()) songs_[s.songId] = std::move(s);
    }
    if (!(in >> tag >> n) || tag != "artists" || n > 100000) return false;
    for (std::size_t i = 0; i < n; ++i) {
        ArtistStats a;
        if (!(in >> std::quoted(a.artist) >> a.seconds >> a.plays)) break;
        if (!a.artist.empty()) artists_[a.artist] = std::move(a);
    }
    int activeFlag = 0;
    if (in >> tag >> activeFlag && tag == "active" && activeFlag == 1) {
        PlaySession s;
        const bool ok = readSession(s);
        if (ok) { active_ = std::move(s); hasActive_ = true; }
    }
    // Reconcile pending -> history (pending holds authoritative sync state).
    for (const auto& p : pending_) syncHistoryFromPending(p);
    for (const auto& p : pending_) {
        const bool inHistory = std::any_of(history_.begin(), history_.end(),
            [&](const PlaySession& h) { return h.sessionId == p.sessionId; });
        if (!inHistory) history_.push_back(p);
    }
    if (history_.size() > kMaxHistory) history_.resize(kMaxHistory);
    bool changed = version != 3;
    if (hasActive_) {
        PlaySession crash = active_;
        hasActive_ = false;
        active_ = PlaySession{};
        const std::int64_t end = crash.endedAt > 0 ? crash.endedAt
            : crash.startedAt + std::int64_t(std::ceil(crash.actualListenSeconds));
        finalize(std::move(crash), "interrupt", end, true);
        changed = true;
    }
    if (changed) save();
    return true;
}

PlaySession ListenSync::finalize(PlaySession s, const std::string& endReason, std::int64_t endedAt, bool recovered) {
    s.endedAt = endedAt;
    s.endReason = endReason;
    s.recovered = recovered;
    if (s.durationSeconds > 0) s.completionRatio = std::clamp(s.actualListenSeconds / s.durationSeconds, 0.0, 1.0);
    else s.completionRatio = 0;
    const bool valid = s.durationSeconds > 0
        ? (s.actualListenSeconds >= policy_.minListenSeconds && s.completionRatio >= policy_.validRatio)
        : (s.actualListenSeconds >= policy_.fallbackValidSeconds);
    s.syncState = (valid && !s.accountKey.empty()) ? SyncState::UploadPending : SyncState::LocalRecorded;
    s.retryCount = 0;
    s.lastAttemptAt = 0; s.nextAttemptAt = 0;
    s.deliveryUnknown = false;
    s.plvAccepted = false; s.pldAccepted = false;
    s.plvFileName.clear(); s.pldFileName.clear();
    s.uploadHttpStatus = 0; s.uploadServerCode = 0;
    s.lastErrorClass.clear(); s.lastError.clear();
    s.verifyOutcome = 0; s.verifyAttempts = 0; s.verifyLastAt = 0; s.verifyNextAt = 0;
    if (s.actualListenSeconds > 0 && !s.songId.empty()) {
        totalSeconds_ += s.actualListenSeconds;
        const auto key = dayKey(s.startedAt);
        auto& day = days_[key];
        day.date = key;
        day.seconds += s.actualListenSeconds;
        if (s.actualListenSeconds >= 1.0) day.played++;
        if (valid) day.valid++;
        auto& song = songs_[s.songId];
        if (song.songId.empty()) song.songId = s.songId;
        if (!s.title.empty()) song.title = s.title;
        if (!s.artist.empty()) song.artist = s.artist;
        if (!s.album.empty()) song.album = s.album;
        song.seconds += s.actualListenSeconds;
        if (s.actualListenSeconds >= 1.0) song.plays++;
        if (valid) song.validPlays++;
        if (s.startedAt > song.lastPlayedAt) song.lastPlayedAt = s.startedAt;
        if (!s.artist.empty()) {
            auto& artist = artists_[s.artist];
            if (artist.artist.empty()) artist.artist = s.artist;
            artist.seconds += s.actualListenSeconds;
            if (s.actualListenSeconds >= 1.0) artist.plays++;
        }
    }
    history_.insert(history_.begin(), s);
    if (history_.size() > kMaxHistory) history_.resize(kMaxHistory);
    if (s.syncState != SyncState::LocalRecorded) pending_.push_back(s);
    return s;
}

bool ListenSync::beginSession(const SessionInput& input, std::int64_t nowUtcSeconds) {
    if (input.songId.empty() || nowUtcSeconds <= 0) return false;
    if (hasActive_) endSession("ui", nowUtcSeconds);
    PlaySession s;
    s.sessionId = makeSessionId(nowUtcSeconds);
    s.songId = input.songId;
    s.accountKey = input.accountKey;
    s.title = input.title; s.artist = input.artist; s.album = input.album;
    s.sourceId = input.sourceId; s.sourcePlaylist = input.sourcePlaylist;
    s.startedAt = nowUtcSeconds;
    s.durationSeconds = std::max(0.0, input.durationSeconds);
    s.uploadChannel = std::clamp(input.uploadChannel, 0, 1);
    s.syncState = SyncState::LocalRecorded;
    active_ = std::move(s);
    hasActive_ = true;
    wasPlaying_ = false; lastPosition_ = 0; persistedListen_ = 0;
    hasObserveSample_ = false;
    save();
    return true;
}

void ListenSync::observePlayback(bool playing, double positionSeconds, double durationSeconds, std::int64_t nowUtcSeconds) {
    if (!hasActive_) return;
    // Wall/steady delta comparison detects system clock jumps without influencing
    // actual listened duration (which comes solely from audio position deltas).
    const auto nowSteady = std::chrono::steady_clock::now();
    if (hasObserveSample_) {
        const double steadyDelta = std::chrono::duration<double>(nowSteady - lastObserveSteady_).count();
        const double wallDelta = double(nowUtcSeconds - lastObserveUtc_);
        if (std::abs(wallDelta - steadyDelta) > 5.0) active_.clockAnomaly = true;
    }
    hasObserveSample_ = true;
    lastObserveUtc_ = nowUtcSeconds;
    lastObserveSteady_ = nowSteady;
    if (durationSeconds > 0) active_.durationSeconds = durationSeconds;
    if (playing) {
        if (!wasPlaying_) {
            wasPlaying_ = true;
            lastPosition_ = positionSeconds;
        } else {
            const double delta = positionSeconds - lastPosition_;
            if (delta > 0.0 && delta <= policy_.maxPositionStep) active_.actualListenSeconds += delta;
            lastPosition_ = positionSeconds;
        }
    } else {
        wasPlaying_ = false;
        lastPosition_ = positionSeconds;
    }
    if (active_.durationSeconds > 0 && active_.actualListenSeconds > active_.durationSeconds)
        active_.actualListenSeconds = active_.durationSeconds;
}

void ListenSync::noteSeek(double positionSeconds) { lastPosition_ = positionSeconds; }

std::optional<PlaySession> ListenSync::endSession(const std::string& endReason, std::int64_t nowUtcSeconds) {
    if (!hasActive_) return std::nullopt;
    PlaySession s = active_;
    hasActive_ = false;
    active_ = PlaySession{};
    wasPlaying_ = false; lastPosition_ = 0; persistedListen_ = 0; hasObserveSample_ = false;
    if (nowUtcSeconds < s.startedAt) { s.clockAnomaly = true; nowUtcSeconds = s.startedAt; }
    s = finalize(std::move(s), endReason, nowUtcSeconds, false);
    save();
    return s;
}

bool ListenSync::checkpoint(std::int64_t nowUtcSeconds, bool force) {
    if (!hasActive_) return false;
    if (nowUtcSeconds > active_.endedAt) active_.endedAt = nowUtcSeconds;
    if (!force && active_.actualListenSeconds - persistedListen_ < double(policy_.checkpointSeconds)) return false;
    persistedListen_ = active_.actualListenSeconds;
    return save();
}

int ListenSync::backoffSeconds(int retryCount) {
    if (retryCount <= 0) return 0;
    const int exp = std::min(retryCount - 1, 6);
    return std::min(300, 5 * (1 << exp));
}

std::optional<PlaySession> ListenSync::nextPending(const std::string& accountKey, std::int64_t nowUtcSeconds) const {
    if (accountKey.empty()) return std::nullopt;
    for (const auto& s : pending_) {
        if (s.accountKey != accountKey || s.syncState != SyncState::UploadPending) continue;
        if (s.retryCount > policy_.maxRetries) continue;
        if (s.nextAttemptAt > 0 && nowUtcSeconds < s.nextAttemptAt) continue;
        return s;
    }
    return std::nullopt;
}

std::optional<PlaySession> ListenSync::findPending(const std::string& sessionId) {
    for (const auto& s : pending_) if (s.sessionId == sessionId) return s;
    return std::nullopt;
}
void ListenSync::syncHistoryFromPending(const PlaySession& s) {
    for (auto& h : history_) if (h.sessionId == s.sessionId) { h = s; return; }
}

void ListenSync::markSending(const std::string& sessionId, std::int64_t nowUtcSeconds) {
    for (auto& s : pending_) {
        if (s.sessionId != sessionId) continue;
        s.deliveryUnknown = true;
        s.lastAttemptAt = nowUtcSeconds;
        s.nextAttemptAt = nowUtcSeconds + 60; // allow read-only verification before any resend
        syncHistoryFromPending(s);
        break;
    }
    save();
}

void ListenSync::markUploadProgress(const std::string& sessionId, bool plvAccepted, bool pldAccepted,
                                    const std::string& plvFileName, const std::string& pldFileName,
                                    int httpStatus, int serverCode, std::int64_t nowUtcSeconds) {
    for (auto& s : pending_) {
        if (s.sessionId != sessionId) continue;
        if (plvAccepted) { s.plvAccepted = true; if (!plvFileName.empty()) s.plvFileName = plvFileName; }
        if (pldAccepted) { s.pldAccepted = true; if (!pldFileName.empty()) s.pldFileName = pldFileName; }
        s.uploadHttpStatus = httpStatus;
        s.uploadServerCode = serverCode;
        s.lastAttemptAt = nowUtcSeconds;
        if (s.plvAccepted && s.pldAccepted) {
            s.syncState = SyncState::UploadAccepted;
            s.deliveryUnknown = false;
            s.retryCount = 0;
            s.nextAttemptAt = 0;
            s.lastErrorClass.clear(); s.lastError.clear();
            s.verifyOutcome = 0; s.verifyAttempts = 0;
            s.verifyNextAt = nowUtcSeconds + 15;
            lastAcceptedAt_ = nowUtcSeconds;
        }
        syncHistoryFromPending(s);
        break;
    }
    save();
}

void ListenSync::markUploadFailed(const std::string& sessionId, const std::string& errorClass, const std::string& error,
                                  std::int64_t nowUtcSeconds, bool retryable, bool responseUnknown,
                                  int httpStatus, int serverCode) {
    for (auto& s : pending_) {
        if (s.sessionId != sessionId) continue;
        s.retryCount++;
        s.lastAttemptAt = nowUtcSeconds;
        s.deliveryUnknown = responseUnknown;
        s.lastErrorClass = errorClass;
        s.lastError = error;
        s.uploadHttpStatus = httpStatus;
        s.uploadServerCode = serverCode;
        if (retryable && s.retryCount <= policy_.maxRetries) {
            s.syncState = SyncState::UploadPending;
            s.nextAttemptAt = nowUtcSeconds + backoffSeconds(s.retryCount);
        } else {
            s.syncState = SyncState::UploadFailed;
            s.nextAttemptAt = 0;
        }
        syncHistoryFromPending(s);
        break;
    }
    save();
}

bool ListenSync::requeueFailed(const std::string& sessionId, const std::string& accountKey,
                               std::int64_t nowUtcSeconds) {
    if (sessionId.empty() || accountKey.empty()) return false;
    for (auto& s : pending_) {
        if (s.sessionId != sessionId) continue;
        if (s.accountKey != accountKey || s.syncState != SyncState::UploadFailed) return false;
        if (s.deliveryUnknown) return false;
        if (s.lastErrorClass == "auth" || s.lastErrorClass == "risk_control") return false;
        s.syncState = SyncState::UploadPending;
        s.retryCount = 0;
        s.nextAttemptAt = 0;
        s.lastAttemptAt = nowUtcSeconds;
        s.deliveryUnknown = false;
        syncHistoryFromPending(s);
        save();
        return true;
    }
    return false;
}

void ListenSync::markAccountMismatch(const std::string& sessionId, std::int64_t nowUtcSeconds) {
    for (auto& s : pending_) {
        if (s.sessionId != sessionId) continue;
        s.deliveryUnknown = false;
        s.nextAttemptAt = nowUtcSeconds + 30;
        syncHistoryFromPending(s);
        break;
    }
    save();
}

void ListenSync::markVerified(const std::string& sessionId, std::int64_t nowUtcSeconds) {
    for (auto it = pending_.begin(); it != pending_.end(); ++it) {
        if (it->sessionId != sessionId) continue;
        PlaySession verified = *it;
        pending_.erase(it);
        verified.syncState = SyncState::ServerVerified;
        verified.verifyOutcome = 1;
        verified.verifyLastAt = nowUtcSeconds;
        verified.deliveryUnknown = false;
        for (auto& h : history_) if (h.sessionId == sessionId) h = verified;
        lastVerifiedAt_ = nowUtcSeconds;
        break;
    }
    save();
}

void ListenSync::markVerificationAttempt(const std::string& sessionId, bool verified, std::int64_t nowUtcSeconds,
                                         int maxAttempts) {
    if (verified) { markVerified(sessionId, nowUtcSeconds); return; }
    for (auto& s : pending_) {
        if (s.sessionId != sessionId) continue;
        if (s.syncState != SyncState::UploadAccepted && !(s.syncState == SyncState::UploadPending && s.deliveryUnknown))
            break;
        s.verifyAttempts++;
        s.verifyLastAt = nowUtcSeconds;
        s.verifyNextAt = nowUtcSeconds + (s.verifyAttempts == 1 ? 60 : (s.verifyAttempts == 2 ? 300 : 1800));
        s.verifyOutcome = s.verifyAttempts >= maxAttempts ? 2 : 0;
        syncHistoryFromPending(s);
        break;
    }
    save();
}

std::vector<PlaySession> ListenSync::verificationCandidates(std::int64_t nowUtcSeconds) const {
    std::vector<PlaySession> out;
    for (const auto& s : pending_) {
        if (s.verifyOutcome == 1 || s.verifyAttempts >= 3) continue;
        const bool accepted = s.syncState == SyncState::UploadAccepted;
        const bool unknown = s.syncState == SyncState::UploadPending && s.deliveryUnknown;
        if (!accepted && !unknown) continue;
        if (s.verifyNextAt > 0 && nowUtcSeconds < s.verifyNextAt) continue;
        out.push_back(s);
    }
    return out;
}

Stats ListenSync::stats(std::int64_t nowUtcSeconds, int topN) const {
    Stats out;
    out.totalSeconds = totalSeconds_;
    out.lastAcceptedAt = lastAcceptedAt_;
    out.lastVerifiedAt = lastVerifiedAt_;
    const std::string today = dayKey(nowUtcSeconds);
    const std::string monday = weekStartKey(nowUtcSeconds);
    const std::string month = monthPrefix(nowUtcSeconds);
    std::vector<DayStats> allDays;
    allDays.reserve(days_.size());
    for (const auto& [key, d] : days_) {
        if (key == today) {
            out.todaySeconds += d.seconds;
            out.todayPlayedSongs += d.played;
            out.todayValidPlays += d.valid;
        }
        if (key >= monday && key <= today) out.weekSeconds += d.seconds;
        if (key.rfind(month, 0) == 0) out.monthSeconds += d.seconds;
        DayStats copy = d;
        if (copy.date.empty()) copy.date = key;
        allDays.push_back(std::move(copy));
    }
    if (hasActive_ && active_.actualListenSeconds > 0) {
        const auto startDay = dayKey(active_.startedAt);
        out.totalSeconds += active_.actualListenSeconds;
        if (startDay == today) {
            out.todaySeconds += active_.actualListenSeconds;
            if (active_.actualListenSeconds >= 1.0) out.todayPlayedSongs += 1;
        }
        if (startDay >= monday && startDay <= today) out.weekSeconds += active_.actualListenSeconds;
        if (startDay.rfind(month, 0) == 0) out.monthSeconds += active_.actualListenSeconds;
    }
    std::sort(allDays.begin(), allDays.end(), [](const DayStats& a, const DayStats& b) { return a.date > b.date; });
    if (allDays.size() > 7) allDays.resize(7);
    out.days = std::move(allDays);
    for (const auto& s : pending_) {
        if (s.syncState == SyncState::UploadPending) out.pendingCount++;
        else if (s.syncState == SyncState::UploadFailed) out.failedCount++;
        else if (s.syncState == SyncState::UploadAccepted) out.acceptedUnverifiedCount++;
    }
    const std::size_t recentCount = std::min<std::size_t>(30, history_.size());
    out.recentSessions.assign(history_.begin(), history_.begin() + recentCount);
    out.topSongs.reserve(songs_.size());
    for (const auto& [key, s] : songs_) { (void)key; out.topSongs.push_back(s); }
    std::sort(out.topSongs.begin(), out.topSongs.end(), [](const SongStats& a, const SongStats& b) {
        if (a.seconds != b.seconds) return a.seconds > b.seconds;
        if (a.plays != b.plays) return a.plays > b.plays;
        return a.songId < b.songId;
    });
    if (static_cast<int>(out.topSongs.size()) > std::max(0, topN)) out.topSongs.resize(static_cast<std::size_t>(std::max(0, topN)));
    out.topArtists.reserve(artists_.size());
    for (const auto& [key, a] : artists_) { (void)key; out.topArtists.push_back(a); }
    std::sort(out.topArtists.begin(), out.topArtists.end(), [](const ArtistStats& a, const ArtistStats& b) {
        if (a.seconds != b.seconds) return a.seconds > b.seconds;
        return a.artist < b.artist;
    });
    if (static_cast<int>(out.topArtists.size()) > std::max(0, topN)) out.topArtists.resize(static_cast<std::size_t>(std::max(0, topN)));
    return out;
}

} // namespace music::listensync

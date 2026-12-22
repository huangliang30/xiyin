#pragma once
// 听歌历史与时长同步（本地采集 / 统计 / 持久化队列 / scrobble_v1 五态状态机）。
// 与 UI、D3D11、封面、网络实现解耦：本模块只处理数据、状态与持久化。
#include <cstdint>
#include <chrono>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace music::listensync {

// scrobble_v1 五态状态机（接口回执与账号入账严格分开）。
enum class SyncState : int {
    LocalRecorded = 0, // 本地播放记录已保存（不足阈值/未登录等，仅本地统计）
    UploadPending = 1, // 有效播放、等待上传/重试
    UploadAccepted = 2, // PLV 与 PLD 均被服务端接受（successfiles 命中），等待账号入账核对
    ServerVerified = 3, // 只读服务端查询已确认入账
    UploadFailed = 4  // 终止失败（不可重试或重试耗尽/风控/鉴权）
};

enum class UploadChannel : int {
    ScrobbleV1 = 0,
    Weblog = 1
};

// Provider 暴露给上传适配器的内存账号会话快照，禁止持久化/记录日志。
struct AccountSession {
    std::string accountId;
    std::string cookieHeader;
};

struct SessionInput {
    std::string songId, title, artist, album, sourceId, sourcePlaylist, accountKey;
    double durationSeconds = 0.0;
    int uploadChannel = 0; // UploadChannel selected when this play began
};

struct PlaySession {
    std::string sessionId, songId, accountKey;
    std::string title, artist, album, sourceId, sourcePlaylist;
    std::string endReason;
    std::int64_t startedAt = 0, endedAt = 0; // UTC seconds
    double actualListenSeconds = 0, durationSeconds = 0, completionRatio = 0;
    SyncState syncState = SyncState::LocalRecorded;
    int uploadChannel = 0; // per-session provider; never switch a pending session mid-flight
    int retryCount = 0;
    std::int64_t lastAttemptAt = 0, nextAttemptAt = 0;
    bool recovered = false;
    bool deliveryUnknown = false; // 已发送但没有明确响应，结果不确定
    bool plvAccepted = false, pldAccepted = false;
    std::string plvFileName, pldFileName;
    int uploadHttpStatus = 0, uploadServerCode = 0;
    std::string lastErrorClass, lastError;
    bool clockAnomaly = false;
    int verifyOutcome = 0; // 0=pending/unknown, 1=verified, 2=unconfirmed
    int verifyAttempts = 0;
    std::int64_t verifyLastAt = 0, verifyNextAt = 0;
};

struct DayStats {
    std::string date;
    double seconds = 0;
    int played = 0;
    int valid = 0;
};

struct SongStats {
    std::string songId, title, artist, album;
    double seconds = 0;
    int plays = 0, validPlays = 0;
    std::int64_t lastPlayedAt = 0;
};

struct ArtistStats {
    std::string artist;
    double seconds = 0;
    int plays = 0;
};

struct Stats {
    double todaySeconds = 0, weekSeconds = 0, monthSeconds = 0, totalSeconds = 0;
    int todayPlayedSongs = 0, todayValidPlays = 0;
    int pendingCount = 0, failedCount = 0, acceptedUnverifiedCount = 0;
    std::int64_t lastAcceptedAt = 0, lastVerifiedAt = 0;
    std::vector<PlaySession> recentSessions; // newest first
    std::vector<DayStats> days;              // newest date first (recent days)
    std::vector<SongStats> topSongs;
    std::vector<ArtistStats> topArtists;
};

struct Policy {
    double validRatio = 0.90;          // 研究假设；可通过配置调整，不视为官方规则
    double minListenSeconds = 1.0;
    double fallbackValidSeconds = 60.0; // 时长为 0 时的兜底有效秒数
    double maxPositionStep = 2.0;      // 音频位置单步最大有效增量（更大视为 seek/跳变）
    int checkpointSeconds = 15;        // 活动会话检查点间隔（累计秒，非每秒写盘）
    int maxRetries = 5;
};

// 网易云服务端读取的数据（只读快照，与本地统计分开呈现）。
struct ServerSong {
    std::string songId, title, artist, album, cover;
    std::int64_t playTime = 0; // 最近播放为毫秒时间戳；今日收听为秒级（按上游原始值保存）
    int playCount = 0;
};
struct ServerData {
    bool loggedIn = false, ok = false;
    std::string error;
    bool recentOk = false;
    int recentTotal = 0;
    std::vector<ServerSong> recent;
    bool weekRankOk = false;
    std::vector<ServerSong> weekRanking;
    bool todayOk = false;
    std::vector<ServerSong> todaySongs;
    std::int64_t weekMinutes = 0, monthMinutes = 0;
    int weekListenDays = 0;
    std::int64_t totalDurationSeconds = 0;
};

// 账号持久化键：SHA-256("xiyin.listen.account|"+uid) 的十六进制（不持久化明文 uid）。
std::string accountKeyFor(std::string_view uid);

class ListenSync {
public:
    ListenSync() = default;
    void configure(std::filesystem::path file, Policy policy = {});
    bool load(); // 兼容读取旧版格式并迁移为当前五态
    bool save() const;
    const Policy& policy() const { return policy_; }
    void setPolicy(Policy p) { policy_ = p; }

    // 会话采集（音频位置增量；UTC 仅用于时间戳，实际时长由单调位置增量产生）
    bool beginSession(const SessionInput& input, std::int64_t nowUtcSeconds);
    void observePlayback(bool playing, double positionSeconds, double durationSeconds, std::int64_t nowUtcSeconds);
    void noteSeek(double positionSeconds);
    bool active() const { return hasActive_; }
    const PlaySession& activeSession() const { return active_; }
    std::optional<PlaySession> endSession(const std::string& endReason, std::int64_t nowUtcSeconds);
    bool checkpoint(std::int64_t nowUtcSeconds, bool force = false);

    // 上传队列（仅匹配账号键、五态迁移；投递未知有独立标志）
    std::optional<PlaySession> nextPending(const std::string& accountKey, std::int64_t nowUtcSeconds) const;
    void markSending(const std::string& sessionId, std::int64_t nowUtcSeconds);
    void markUploadProgress(const std::string& sessionId, bool plvAccepted, bool pldAccepted,
                            const std::string& plvFileName, const std::string& pldFileName,
                            int httpStatus, int serverCode, std::int64_t nowUtcSeconds);
    void markUploadFailed(const std::string& sessionId, const std::string& errorClass, const std::string& error,
                          std::int64_t nowUtcSeconds, bool retryable, bool responseUnknown,
                          int httpStatus = 0, int serverCode = 0);
    // Manual retry for a terminal failed record of the current account. Keeps the
    // sessionId and PLV/PLD acceptance bits; refuses unknown outcomes and auth/risk blocks.
    bool requeueFailed(const std::string& sessionId, const std::string& accountKey, std::int64_t nowUtcSeconds);
    void markAccountMismatch(const std::string& sessionId, std::int64_t nowUtcSeconds);
    void markVerified(const std::string& sessionId, std::int64_t nowUtcSeconds);
    void markVerificationAttempt(const std::string& sessionId, bool verified, std::int64_t nowUtcSeconds,
                                 int maxAttempts = 3);
    std::vector<PlaySession> verificationCandidates(std::int64_t nowUtcSeconds) const;

    // 本地统计
    Stats stats(std::int64_t nowUtcSeconds, int topN = 10) const;

    static constexpr std::size_t kMaxHistory = 1500;

private:
    PlaySession finalize(PlaySession session, const std::string& endReason, std::int64_t endedAt, bool recovered);
    std::optional<PlaySession> findPending(const std::string& sessionId);
    void syncHistoryFromPending(const PlaySession& s);
    static int backoffSeconds(int retryCount);

    std::filesystem::path file_;
    Policy policy_{};

    bool hasActive_ = false;
    PlaySession active_;
    bool wasPlaying_ = false;
    double lastPosition_ = 0;
    double persistedListen_ = 0;
    bool hasObserveSample_ = false;
    std::int64_t lastObserveUtc_ = 0;
    std::chrono::steady_clock::time_point lastObserveSteady_{};

    std::vector<PlaySession> pending_; // UploadPending / UploadAccepted / UploadFailed（oldest first）
    std::vector<PlaySession> history_; // 所有已结束会话（newest first，封顶 kMaxHistory）
    std::map<std::string, DayStats> days_;
    std::unordered_map<std::string, SongStats> songs_;
    std::unordered_map<std::string, ArtistStats> artists_;
    double totalSeconds_ = 0;
    std::int64_t lastAcceptedAt_ = 0;
    std::int64_t lastVerifiedAt_ = 0;
};

} // namespace music::listensync

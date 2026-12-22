#pragma once
// Pure queue helper for VIP auto-skip: picks the next not-yet-skipped track
// sequentially in the existing queue, honoring no-repeat vs loop/shuffle wrap.
#include "music_provider.hpp"
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

namespace music::playback {

inline std::string skipKey(const Track& t) {
    return t.id.empty() ? (t.title + "\x1f" + t.artist) : t.id;
}

// repeat: 0=off, 1=list loop, 2=single loop. Shuffle allows wrap like loop.
// Returns std::nullopt when the queue is exhausted or every candidate was already tried.
inline std::optional<int> nextSkippableIndex(const std::vector<Track>& queue, int current,
                                             const std::unordered_set<std::string>& skippedKeys,
                                             int repeat, bool shuffle) {
    const int n = int(queue.size());
    if (n <= 0 || current < 0 || current >= n) return std::nullopt;
    for (int k = 1; k <= n; ++k) {
        int idx = current + k;
        if (idx >= n) {
            if (repeat == 0 && !shuffle) break;
            idx %= n;
        }
        if (idx == current) continue;
        const std::string key = skipKey(queue[size_t(idx)]);
        if (skippedKeys.count(key)) continue;
        return idx;
    }
    return std::nullopt;
}

// Per-round VIP skip state owned by the UI/playback controller.
// - beginFailure(): ignores duplicate callbacks for the same request and paused users.
// - reset(): called on any manual/ordinary start (old request callbacks are also
//   rejected by the request-id check in the caller).
// - finish(): ends one skip round; duplicate callbacks for the finished request stay ignored.
class VipSkipState {
public:
    void reset() {
        handledRequest_ = kNoRequest;
        active_ = false;
        skipped_.clear();
    }
    void finish() {
        active_ = false;
        skipped_.clear();
    }
    bool beginFailure(std::uint64_t request, bool playRequested) {
        if (request == handledRequest_) return false;
        handledRequest_ = request;
        if (!playRequested) return false;
        active_ = true;
        return true;
    }
    void noteSkipped(const Track& track) { skipped_.insert(skipKey(track)); }
    std::optional<int> next(const std::vector<Track>& queue, int current, int repeat, bool shuffle) const {
        return nextSkippableIndex(queue, current, skipped_, repeat, shuffle);
    }
    bool active() const { return active_; }
    std::size_t skippedCount() const { return skipped_.size(); }
private:
    static constexpr std::uint64_t kNoRequest = ~std::uint64_t{0};
    std::uint64_t handledRequest_ = kNoRequest;
    bool active_ = false;
    std::unordered_set<std::string> skipped_;
};

} // namespace music::playback

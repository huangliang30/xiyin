#include "playback_queue.hpp"
#include <iostream>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <vector>

using namespace music;
using namespace music::playback;

namespace {
void require(bool c, const char* why) { if (!c) throw std::runtime_error(why); }
Track track(const char* id) { Track t; t.id = id; t.songId = id; return t; }
} // namespace

int main() try {
    // Case A: VIP followed by playable track.
    {
        std::vector<Track> q{track("vip-a"), track("normal-b")};
        std::unordered_set<std::string> skipped{skipKey(q[0])};
        auto n = nextSkippableIndex(q, 0, skipped, 0, false);
        require(n && *n == 1, "next playable track selected");
    }
    // Case B: three consecutive VIP tracks then a playable one.
    {
        std::vector<Track> q{track("vip-a"), track("vip-b"), track("vip-c"), track("normal-d")};
        std::unordered_set<std::string> skipped;
        int current = 0;
        skipped.insert(skipKey(q[size_t(current)]));
        std::vector<int> visited;
        for (;;) {
            auto n = nextSkippableIndex(q, current, skipped, 0, false);
            if (!n) break;
            visited.push_back(*n);
            skipped.insert(skipKey(q[size_t(*n)]));
            current = *n;
            if (q[size_t(current)].id == "normal-d") break;
        }
        require((visited == std::vector<int>{1, 2, 3}), "three VIP skipped in order");
    }
    // Case C: all VIP -> no candidate under every loop/shuffle mode (bounded).
    {
        std::vector<Track> q{track("vip-a"), track("vip-b"), track("vip-c")};
        for (int repeat : {0, 1, 2}) {
            for (bool shuffle : {false, true}) {
                std::unordered_set<std::string> skipped;
                int current = 0;
                skipped.insert(skipKey(q[size_t(current)]));
                for (int guard = 0; guard < 10; ++guard) {
                    auto n = nextSkippableIndex(q, current, skipped, repeat, shuffle);
                    if (!n) break;
                    skipped.insert(skipKey(q[size_t(*n)]));
                    current = *n;
                }
                require(!nextSkippableIndex(q, current, skipped, repeat, shuffle), "all VIP terminates");
                require(skipped.size() == q.size(), "all VIP keys visited exactly once");
            }
        }
    }
    // Case D: single VIP track with single-loop must not retry the same track.
    {
        std::vector<Track> q{track("vip-only")};
        std::unordered_set<std::string> skipped{skipKey(q[0])};
        require(!nextSkippableIndex(q, 0, skipped, 2, false), "single VIP single-loop terminates");
        require(!nextSkippableIndex(q, 0, skipped, 1, true), "single VIP list-loop terminates");
    }
    // Case E: loop modes; repeat-off stops at end, list loop wraps to unskipped track,
    // single loop also allows searching past the unplayable current track.
    {
        std::vector<Track> q{track("normal-a"), track("vip-b"), track("normal-c")};
        std::unordered_set<std::string> skipped{skipKey(q[1])};
        auto offAtEnd = nextSkippableIndex(q, 2, skipped, 0, false);
        require(!offAtEnd, "repeat off does not wrap from last track");
        auto listWrap = nextSkippableIndex(q, 2, {skipKey(q[2])}, 1, false);
        require(listWrap && *listWrap == 0, "list loop wraps to first playable");
        auto singleFromVip = nextSkippableIndex(q, 1, {skipKey(q[1])}, 2, false);
        require(singleFromVip && *singleFromVip == 2, "single loop still advances from VIP");
    }
    // Duplicate entries: skipping by track key avoids retrying duplicate copies.
    {
        std::vector<Track> q{track("vip-a"), track("vip-a"), track("normal-b")};
        std::unordered_set<std::string> skipped{skipKey(q[0])};
        auto n = nextSkippableIndex(q, 0, skipped, 0, false);
        require(n && *n == 2, "duplicate VIP entry skipped");
    }
    // Queue reorder while skipping: list-loop scan still finds the playable track.
    {
        std::vector<Track> q{track("vip-a"), track("vip-b"), track("normal-c")};
        std::unordered_set<std::string> skipped{skipKey(q[0]), skipKey(q[1])};
        std::swap(q[1], q[2]); // current was vip-b now at index 2
        auto n = nextSkippableIndex(q, 2, skipped, 1, false);
        require(n && *n == 1 && q[1].id == "normal-c", "reorder-safe list-loop skip");
    }
    // State guards: duplicate failure callbacks, paused user, manual reset, finished round.
    {
        playback::VipSkipState s;
        std::vector<Track> q{track("vip-a"), track("normal-b")};
        s.noteSkipped(q[0]);
        require(s.beginFailure(7, true), "first failure starts round");
        require(s.active() && s.skippedCount() == 1, "round state tracked");
        require(!s.beginFailure(7, true), "duplicate callback ignored");
        require(!s.beginFailure(8, false), "paused user failure not handled");
        s.finish();
        require(!s.active() && s.skippedCount() == 0, "finish clears round");
        require(!s.beginFailure(8, true), "finished request duplicate stays ignored");
        s.reset();
        require(s.beginFailure(9, true), "new request after manual reset handled");
    }
    std::cout << "vip_skip: ok\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << "vip_skip test failed: " << e.what() << "\n";
    return 1;
}

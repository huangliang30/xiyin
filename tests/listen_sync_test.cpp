#include "listen_sync.hpp"
#include <chrono>
#include <cmath>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

using namespace music::listensync;

namespace {
void require(bool cond, const char* why) { if (!cond) throw std::runtime_error(why); }
bool near(double a, double b, double eps = 0.08) { return std::abs(a - b) <= eps; }

struct TempDir {
    std::filesystem::path dir;
    TempDir() {
        dir = std::filesystem::current_path() / (L"listen-sync-test-" +
            std::to_wstring(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(dir);
    }
    ~TempDir() { std::error_code ec; std::filesystem::remove_all(dir, ec); }
};

SessionInput input(const char* id, double duration, const std::string& accountKey) {
    SessionInput s;
    s.songId = id;
    s.title = std::string("Song ") + id;
    s.artist = "Artist";
    s.album = "Album";
    s.sourceId = "playlist42";
    s.sourcePlaylist = "Test Playlist";
    s.accountKey = accountKey;
    s.durationSeconds = duration;
    return s;
}

// Feed real engine-position deltas: 0.5s steps. First call establishes baseline.
void play(ListenSync& ls, double seconds, double duration, double startPos, std::int64_t t) {
    ls.observePlayback(true, startPos, duration, t);
    int steps = int(std::lround(seconds / 0.5));
    double pos = startPos;
    for (int i = 1; i <= steps; ++i) {
        pos += 0.5;
        ls.observePlayback(true, pos, duration, t);
    }
}

const PlaySession* recentById(const Stats& st, const std::string& id) {
    for (const auto& r : st.recentSessions) if (r.sessionId == id) return &r;
    return nullptr;
}
} // namespace

int main() try {
    const std::int64_t now = 1797900000;
    TempDir tmp;
    const std::string keyA = accountKeyFor("acctA");
    const std::string keyB = accountKeyFor("acctB");
    require(keyA.size() == 64 && keyA == accountKeyFor("acctA") && keyA != keyB, "account key hash");
    require(accountKeyFor("").empty(), "empty account key");

    // 1) Valid session -> UploadPending; same song twice -> distinct sessions; account isolation.
    ListenSync ls;
    ls.configure(tmp.dir / L"main.txt");
    require(!ls.load(), "fresh file should not load");
    require(ls.beginSession(input("1001", 10.0, keyA), now), "begin 1001");
    play(ls, 9.0, 10.0, 0.0, now);
    require(near(ls.stats(now).totalSeconds, 9.0), "active session counted live");
    auto s1 = ls.endSession("playend", now + 20);
    require(s1 && s1->syncState == SyncState::UploadPending, "valid session pending");
    require(s1->accountKey == keyA && near(s1->completionRatio, 0.9), "key and ratio");
    auto st = ls.stats(now + 20);
    require(st.pendingCount == 1 && st.failedCount == 0 && st.acceptedUnverifiedCount == 0, "pending count");
    require(near(st.todaySeconds, 9.0) && st.todayValidPlays == 1, "today aggregates");

    require(ls.beginSession(input("1001", 10.0, keyA), now + 30), "begin loop 2");
    play(ls, 9.5, 10.0, 0.0, now + 30);
    auto s2 = ls.endSession("playend", now + 50);
    require(s2 && s2->sessionId != s1->sessionId && s2->syncState == SyncState::UploadPending, "loop creates separate session");
    require(ls.stats(now + 50).pendingCount == 2, "two pending sessions");

    require(ls.beginSession(input("2001", 10.0, keyB), now + 60), "begin account B");
    play(ls, 9.0, 10.0, 0.0, now + 60);
    auto sB = ls.endSession("playend", now + 80);
    require(sB && sB->syncState == SyncState::UploadPending && sB->accountKey == keyB, "account B pending");
    auto pA = ls.nextPending(keyA, now + 80);
    require(pA && pA->sessionId == s1->sessionId, "account A selects own oldest");
    auto pB = ls.nextPending(keyB, now + 80);
    require(pB && pB->sessionId == sB->sessionId, "account B gets only its record");

    // 2) Below threshold / no account -> LocalRecorded only.
    ListenSync lu;
    lu.configure(tmp.dir / L"under.txt");
    require(lu.beginSession(input("1002", 10.0, keyA), now), "begin under threshold");
    play(lu, 2.0, 10.0, 0.0, now);
    auto su = lu.endSession("ui", now + 5);
    require(su && su->syncState == SyncState::LocalRecorded, "below threshold local only");
    auto stu = lu.stats(now + 5);
    require(stu.pendingCount == 0 && stu.todayPlayedSongs == 1 && stu.todayValidPlays == 0, "invalid session stays local");
    require(lu.beginSession(input("1003", 10.0, ""), now + 10), "begin unbound account");
    play(lu, 9.5, 10.0, 0.0, now + 10);
    auto sun = lu.endSession("playend", now + 20);
    require(sun && sun->syncState == SyncState::LocalRecorded, "no account -> local only");

    // 3) Paused / seek time not counted.
    ListenSync lp;
    lp.configure(tmp.dir / L"pause.txt");
    require(lp.beginSession(input("1004", 10.0, keyA), now), "begin pause/seek");
    lp.observePlayback(true, 0.0, 10.0, now);
    lp.observePlayback(true, 1.0, 10.0, now);
    lp.observePlayback(false, 1.5, 10.0, now);
    lp.noteSeek(50.0);
    lp.observePlayback(true, 50.0, 10.0, now);
    lp.observePlayback(true, 51.0, 10.0, now);
    lp.observePlayback(true, 52.0, 10.0, now);
    auto sp = lp.endSession("ui", now + 5);
    require(sp && near(sp->actualListenSeconds, 3.0), "paused/seek excluded");

    // 4) Five-state transitions: PLV then PLD; accepted != verified; deliveryUnknown.
    ListenSync lt;
    lt.configure(tmp.dir / L"states.txt");
    require(lt.beginSession(input("3001", 10.0, keyA), now), "begin state test");
    play(lt, 9.0, 10.0, 0.0, now);
    auto st1 = lt.endSession("playend", now + 20);
    require(st1 && st1->syncState == SyncState::UploadPending, "state pending");
    const auto id = st1->sessionId;
    lt.markSending(id, now + 21);
    require(lt.nextPending(keyA, now + 22) == std::nullopt, "sending waits before resend/verification");
    auto retrySession = lt.nextPending(keyA, now + 100);
    require(retrySession && retrySession->deliveryUnknown, "unknown response persisted");
    lt.markUploadProgress(id, true, false, "plv-file", "", 200, 200, now + 100);
    lt.markUploadFailed(id, "network", "timeout", now + 100, true, false, 200, 0);
    auto stAfterPartial = lt.stats(now + 100);
    const auto* part = recentById(stAfterPartial, id);
    require(part && part->plvAccepted && !part->pldAccepted && part->syncState == SyncState::UploadPending, "PLV accepted then PLD failure retries PLD only");
    require(part->uploadHttpStatus == 200 && part->uploadServerCode == 0, "failed attempt persists HTTP/server status");
    require(stAfterPartial.pendingCount == 1 && stAfterPartial.failedCount == 0, "partial upload still pending");
    auto p3 = lt.nextPending(keyA, now + 200);
    require(p3 && p3->sessionId == id && p3->plvAccepted, "next attempt sees PLV accepted");
    lt.markUploadProgress(id, true, true, "plv-file", "pld-file", 200, 200, now + 200);
    auto acceptedStats = lt.stats(now + 200);
    require(acceptedStats.pendingCount == 0 && acceptedStats.acceptedUnverifiedCount == 1 && acceptedStats.lastAcceptedAt == now + 200, "accepted waits for verification");
    require(acceptedStats.lastVerifiedAt == 0, "acceptance is not server verification");
    const auto* acc = recentById(acceptedStats, id);
    require(acc && acc->syncState == SyncState::UploadAccepted && acc->plvAccepted && acc->pldAccepted, "accepted state flags");
    require(lt.verificationCandidates(now + 214).empty() && lt.verificationCandidates(now + 215).size() == 1, "verification scheduled after 15s");
    lt.markVerificationAttempt(id, false, now + 220);
    auto unconfirmed = lt.stats(now + 220);
    const auto* uc = recentById(unconfirmed, id);
    require(uc && uc->syncState == SyncState::UploadAccepted && uc->verifyAttempts == 1 && uc->verifyOutcome == 0, "unmatched verification stays accepted");
    lt.markVerificationAttempt(id, true, now + 300);
    auto verified = lt.stats(now + 300);
    require(verified.acceptedUnverifiedCount == 0 && verified.lastVerifiedAt == now + 300, "verified count/time");
    const auto* vv = recentById(verified, id);
    require(vv && vv->syncState == SyncState::ServerVerified && vv->verifyOutcome == 1, "SERVER_VERIFIED only after verification");

    // 5) Unknown response can be verified from UploadPending+deliveryUnknown.
    ListenSync lk;
    lk.configure(tmp.dir / L"unknown.txt");
    require(lk.beginSession(input("4001", 10.0, keyA), now), "begin unknown");
    play(lk, 9.0, 10.0, 0.0, now);
    auto su1 = lk.endSession("playend", now + 20);
    lk.markSending(su1->sessionId, now + 21);
    lk.markUploadFailed(su1->sessionId, "network", "connection reset", now + 22, true, true);
    auto stUnknown = lk.stats(now + 22);
    require(stUnknown.pendingCount == 1 && stUnknown.failedCount == 0, "unknown stays pending");
    const auto* un = recentById(stUnknown, su1->sessionId);
    require(un && un->deliveryUnknown && un->retryCount == 1, "unknown flag");
    auto cand = lk.verificationCandidates(now + 30);
    require(cand.size() == 1 && cand[0].deliveryUnknown, "unknown response is a verification candidate");
    lk.markVerificationAttempt(su1->sessionId, true, now + 30);
    require(lk.stats(now + 30).recentSessions[0].syncState == SyncState::ServerVerified, "unknown verified without resend");

    // 6) Retry exhaustion -> UploadFailed; non-retryable; account mismatch.
    ListenSync lr;
    lr.configure(tmp.dir / L"retry.txt");
    require(lr.beginSession(input("5001", 10.0, keyA), now), "begin retry");
    play(lr, 9.0, 10.0, 0.0, now);
    auto sr = lr.endSession("playend", now + 20);
    auto rid = sr->sessionId;
    auto tr = now + 21;
    for (int i = 0; i < 6; ++i) {
        lr.markSending(rid, tr);
        lr.markUploadFailed(rid, "network", "retryable", tr + 1, true, false);
        tr += 10;
    }
    auto str = lr.stats(tr);
    require(str.failedCount == 1 && str.pendingCount == 0, "retries exhausted -> failed");
    const auto* rf = recentById(str, rid);
    require(rf && rf->syncState == SyncState::UploadFailed, "failed state");
    require(rf->retryCount == 6 && rf->lastErrorClass == "network" && rf->lastError == "retryable", "failure details persisted");

    ListenSync ln;
    ln.configure(tmp.dir / L"nonretry.txt");
    require(ln.beginSession(input("5002", 10.0, keyA), now), "begin nonretry");
    play(ln, 9.0, 10.0, 0.0, now);
    auto sn = ln.endSession("playend", now + 20);
    ln.markUploadFailed(sn->sessionId, "risk_control", "risk", now + 21, false, false);
    auto lns = ln.stats(now + 21);
    const auto* nf = recentById(lns, sn->sessionId);
    require(lns.failedCount == 1 && nf && nf->syncState == SyncState::UploadFailed, "non-retryable failure");
    require(!ln.requeueFailed(sn->sessionId, keyA, now + 22), "risk failure cannot be manually retried");

    ListenSync lq;
    lq.configure(tmp.dir / L"requeue.txt");
    require(lq.beginSession(input("5004", 10.0, keyA), now), "begin requeue");
    play(lq, 9.0, 10.0, 0.0, now);
    auto sq = lq.endSession("playend", now + 20);
    lq.markUploadProgress(sq->sessionId, true, false, "pf", "", 200, 0, now + 21);
    lq.markUploadFailed(sq->sessionId, "server_rejected", "invalid upload response", now + 22, false, false, 200, 0);
    require(!lq.requeueFailed(sq->sessionId, "wrong-account", now + 23), "requeue requires current account");
    require(lq.requeueFailed(sq->sessionId, keyA, now + 23), "manual requeue accepted");
    auto lqs = lq.stats(now + 23);
    const auto* qf = recentById(lqs, sq->sessionId);
    require(lqs.pendingCount == 1 && lqs.failedCount == 0 && qf && qf->syncState == SyncState::UploadPending &&
            qf->retryCount == 0 && qf->plvAccepted && !qf->pldAccepted, "requeue preserves session/partial acceptance");
    auto qnext = lq.nextPending(keyA, now + 23);
    require(qnext && qnext->sessionId == sq->sessionId, "requeued record uses existing upload pump");
    lq.markSending(sq->sessionId, now + 24);
    lq.markUploadFailed(sq->sessionId, "network", "timeout", now + 25, false, true, 0, 0);
    require(!lq.requeueFailed(sq->sessionId, keyA, now + 26), "unknown outcome cannot be blindly retried");

    ListenSync lm;
    lm.configure(tmp.dir / L"mismatch.txt");
    require(lm.beginSession(input("5003", 10.0, keyA), now), "begin mismatch");
    play(lm, 9.0, 10.0, 0.0, now);
    auto sm = lm.endSession("playend", now + 20);
    lm.markSending(sm->sessionId, now + 21);
    lm.markAccountMismatch(sm->sessionId, now + 22);
    require(lm.nextPending(keyA, now + 51) == std::nullopt && lm.nextPending(keyA, now + 52), "mismatch backs off without consuming retry");

    // 7) Persistence round-trip of accepted + verification attempt.
    ListenSync ps;
    ps.configure(tmp.dir / L"persist.txt");
    require(ps.beginSession(input("6001", 10.0, keyA), now), "begin persist");
    play(ps, 9.0, 10.0, 0.0, now);
    auto sp1 = ps.endSession("playend", now + 20);
    ps.markSending(sp1->sessionId, now + 21);
    ps.markUploadProgress(sp1->sessionId, true, true, "pf1", "pf2", 200, 200, now + 22);
    ps.markVerificationAttempt(sp1->sessionId, false, now + 60);
    ListenSync ps2;
    ps2.configure(tmp.dir / L"persist.txt");
    require(ps2.load(), "load persisted v2");
    auto pss = ps2.stats(now + 60);
    require(pss.acceptedUnverifiedCount == 1 && pss.lastAcceptedAt == now + 22, "persisted accepted state");
    const auto* pr = recentById(pss, sp1->sessionId);
    require(pr && pr->syncState == SyncState::UploadAccepted && pr->plvAccepted && pr->pldAccepted &&
            pr->plvFileName == "pf1" && pr->pldFileName == "pf2" && pr->verifyAttempts == 1, "persisted flags/filenames");

    // 8) Crash recovery (active session) — recorded once, not duplicated.
    ListenSync pc;
    pc.configure(tmp.dir / L"crash.txt");
    require(pc.beginSession(input("7001", 10.0, keyA), now), "begin crash");
    play(pc, 9.0, 10.0, 0.0, now);
    require(pc.checkpoint(now + 30, true), "checkpoint active");
    ListenSync pc2;
    pc2.configure(tmp.dir / L"crash.txt");
    require(pc2.load(), "load crash file");
    auto cst = pc2.stats(now + 31);
    require(cst.recentSessions.size() == 1 && cst.recentSessions[0].recovered && cst.recentSessions[0].syncState == SyncState::UploadPending, "recovered valid session pending");
    require(near(cst.recentSessions[0].actualListenSeconds, 9.0), "recovered duration");
    ListenSync pc3;
    pc3.configure(tmp.dir / L"crash.txt");
    require(pc3.load(), "reload after recovery");
    require(pc3.stats(now + 32).recentSessions.size() == 1 && pc3.stats(now + 32).pendingCount == 1, "recovery not duplicated");

    // 9) Clock rollback/forward: actual duration unaffected, no negative time.
    ListenSync lc;
    lc.configure(tmp.dir / L"clock.txt");
    require(lc.beginSession(input("8001", 10.0, keyA), now), "begin clock");
    lc.observePlayback(true, 0.0, 10.0, now);
    lc.observePlayback(true, 1.0, 10.0, now);
    lc.observePlayback(true, 2.0, 10.0, now + 3600); // wall jump forward
    require(near(lc.activeSession().actualListenSeconds, 2.0), "wall jump does not inflate duration");
    require(lc.activeSession().clockAnomaly, "wall jump detected");
    auto sc = lc.endSession("ui", now - 100); // wall rollback
    require(sc && near(sc->actualListenSeconds, 2.0) && sc->endedAt >= sc->startedAt && sc->clockAnomaly, "rollback clamped/flagged");

    // 9b) Per-session upload channel survives persistence (v3) and legacy v2 defaults to scrobble_v1.
    {
        ListenSync lch;
        lch.configure(tmp.dir / L"channel.txt");
        auto in = input("8002", 10.0, keyA);
        in.uploadChannel = 1;
        require(lch.beginSession(in, now), "begin channel");
        play(lch, 9.0, 10.0, 0.0, now);
        auto sch = lch.endSession("playend", now + 20);
        require(sch && sch->uploadChannel == 1, "channel recorded in session");
        ListenSync lch2;
        lch2.configure(tmp.dir / L"channel.txt");
        require(lch2.load(), "load channel v3");
        auto chst = lch2.stats(now + 20);
        require(chst.recentSessions.size() == 1 && chst.recentSessions[0].uploadChannel == 1,
                "channel persisted in v3");
    }

    // 10) Legacy v1 migration (raw accountId -> hashed key; Pending -> UploadPending).
    {
        const auto legacyFile = tmp.dir / L"legacy.txt";
        std::ofstream out(legacyFile, std::ios::binary | std::ios::trunc);
        out << "1\n";
        out << "totals 0 0\n";
        out << "pending 1\n";
        out << std::quoted("legacy-session") << ' ' << std::quoted("518066366") << ' ' <<
            std::quoted("36780169") << ' ' << std::quoted("legacyUser") << ' ' << std::quoted("Old Song") << ' ' <<
            std::quoted("Old Artist") << ' ' << std::quoted("") << ' ' << std::quoted("") << ' ' <<
            std::quoted("playend") << ' ' << std::int64_t(1700000000) << ' ' << std::int64_t(1700000100) << ' ' <<
            std::int64_t(0) << ' ' << 9.0 << ' ' << 10.0 << ' ' << 0.9 << ' ' << 0 << ' ' << 0 << ' ' <<
            std::quoted("") << ' ' << 0 << '\n';
        out << "history 0\n" << "days 0\n" << "songs 0\n" << "artists 0\n" << "active 0\n";
    }
    ListenSync lmig;
    lmig.configure(tmp.dir / L"legacy.txt");
    require(lmig.load(), "load legacy v1");
    auto lmst = lmig.stats(now);
    require(lmst.pendingCount == 1 && lmst.recentSessions.size() == 1 && lmst.recentSessions[0].syncState == SyncState::UploadPending, "legacy state migrated");
    require(lmst.recentSessions[0].accountKey == accountKeyFor("legacyUser"), "legacy account id hashed");
    auto lmp = lmig.nextPending(accountKeyFor("legacyUser"), now);
    require(lmp && lmp->sessionId == "legacy-session", "legacy pending selectable");

    std::cout << "listen_sync: ok\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << "listen_sync test failed: " << e.what() << "\n";
    return 1;
}

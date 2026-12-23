#pragma once

// The soak harness's drop copy: one session that hears every participant's
// reports, resumes each stream after any disconnect, and checks each for a gap
// or a duplicate; and a reader that takes a whole stream again from 0.

#include "SoakClients.h"

#include <set>

namespace soak {

// ── The drop copy ───────────────────────────────────────────────────────────
class DropCopy {
public:
    DropCopy(Shared& sh, std::vector<ParticipantId> covers, std::string user, std::string secret)
        : sh_(sh), covers_(std::move(covers)), user_(std::move(user)), secret_(std::move(secret)) {}
    ~DropCopy() { join(); }
    void start() { th_ = std::thread([this] { run(); }); }
    void join() {
        if (th_.joinable()) th_.join();
    }
    std::map<ParticipantId, StreamTrack> streams() const {
        std::lock_guard<std::mutex> l(m_);
        return streams_;
    }
    std::atomic<uint64_t> reports{0}, disconnectsWhileUp{0}, preResumeDropped{0};

private:
    void run() {
        uint64_t myEpoch = 0;
        while (!sh_.stop) {
            if (!conn_.open()) {
                if (!sh_.engineUp || sh_.epoch == 0) {
                    sleepSec(0.02);
                    continue;
                }
                if (!connect()) {
                    sleepSec(0.2);
                    continue;
                }
                myEpoch = sh_.epoch;
            }
            Frame f;
            const int got = conn_.next(f, 200);
            if (got == 1 && !f.isAnswer()) onReport(f);
            if (got < 0 && sh_.engineUp && myEpoch == sh_.epoch) ++disconnectsWhileUp;
        }
        conn_.close();
    }

    bool connect() {
        if (!conn_.connect(sh_.gatewayPort)) return false;
        resumed_.clear();
        uint64_t req = 1;
        if (!ask(makeGatewayLogin(user_, secret_, req++))) return false;
        for (ParticipantId p : covers_) {
            uint64_t after;
            {
                std::lock_guard<std::mutex> l(m_);
                after = streams_[p].last;
            }
            if (!ask(makeGatewayResume(p, after, req++))) {
                sh_.fail.add("drop_copy_resume_refused", "participant " + std::to_string(p));
                return false;
            }
            resumed_.insert(p);
        }
        return true;
    }

    template <typename F>
    bool ask(const F& frame) {
        if (!conn_.send(frame)) return false;
        Frame f;
        for (double t0 = monoSec(); monoSec() - t0 < 30;) {
            const int got = conn_.next(f, 1000);
            if (got < 0) return false;
            if (got == 0) continue;
            if (!f.isAnswer()) {
                onReport(f);
                continue;
            }
            return f.r.type == kAck;
        }
        conn_.close();
        return false;
    }

    void onReport(const Frame& f) {
        if (!f.tagged) {
            sh_.fail.add("drop_copy_untagged_report", "");
            return;
        }
        std::lock_guard<std::mutex> l(m_);
        // A drop copy hears live reports from its login on; a participant's
        // before its resume's Ack are in the replay that follows it.
        if (!resumed_.count(ParticipantId{f.stream.participant})) {
            ++preResumeDropped;
            return;
        }
        ++reports;
        StreamTrack& s = streams_[ParticipantId{f.stream.participant}];
        if (!s.apply(f.stream.streamSeq, f.r)) {
            sh_.fail.add(f.stream.streamSeq <= s.last ? "drop_copy_duplicate" : "drop_copy_gap",
                         "participant " + std::to_string(f.stream.participant) + " got " +
                             std::to_string(f.stream.streamSeq) + " after " + std::to_string(s.last));
            return;
        }
        sh_.cps.put(true, f.stream.participant, s.last, s.digest);
    }

    Shared& sh_;
    const std::vector<ParticipantId> covers_;
    const std::string user_, secret_;
    Conn conn_;
    std::thread th_;
    mutable std::mutex m_;
    std::map<ParticipantId, StreamTrack> streams_;
    std::set<ParticipantId> resumed_;
};

// Read one participant's whole stream from 0 on a fresh session (reconnecting
// if the port cuts it), and return its track. `user` may be a drop copy.
// `each`, if given, sees every report.
inline StreamTrack readStreamFromZero(uint16_t port, const std::string& user,
                                      const std::string& secret, ParticipantId p,
                                      uint64_t& end, std::string& err,
                                      const std::function<void(const Frame&)>& each = {}) {
    StreamTrack t;
    Conn conn;
    end = 0;
    for (double deadline = monoSec() + 1800; monoSec() < deadline;) {
        if (!conn.open()) {
            if (!conn.connect(port)) return t;
            Frame f;
            const auto answer = [&] {
                while (conn.next(f, 10000) == 1)
                    if (f.isAnswer()) return f.r.type == kAck;
                return false;
            };
            if (!conn.send(makeGatewayLogin(user, secret, 1)) || !answer()) {
                err = "login refused";
                return t;
            }
            if (!conn.send(makeGatewayResume(p, t.last, 2)) || !answer()) {
                err = "resume from " + std::to_string(t.last) + " refused";
                return t;
            }
            if (end == 0) end = f.r.sequenceId;
        }
        if (t.last >= end) return t;
        Frame f;
        const int got = conn.next(f, 5000);
        if (got < 0) continue;   // cut: resume where it stopped
        if (got == 0) {
            err = "stalled at " + std::to_string(t.last) + " of " + std::to_string(end);
            return t;
        }
        if (f.isAnswer() || !f.tagged || f.stream.participant != p) continue;
        if (!t.apply(f.stream.streamSeq, f.r)) {
            err = "gap or duplicate at " + std::to_string(f.stream.streamSeq);
            return t;
        }
        if (each) each(f);
    }
    err = "did not finish within 30 minutes";
    return t;
}

}  // namespace soak

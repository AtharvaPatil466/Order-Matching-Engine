// A voting node's threads and sockets (include/ReplicationQuorum.h). What the
// messages mean is QuorumCore's; here is only who says what to whom, and when.
//
//   listener    accepts; one thread for each connection a peer opens: a replica
//               that joins this primary, or a candidate that asks for a vote
//   follower    while this node is a replica, dials the peers in turn until one
//               is the primary, and takes its records; while it is primary,
//               tells the peers that do not follow it its term
//   promotion   on the caller's thread, with one short thread for each peer
//
// `mu` guards the core and every sink call. No thread of the engine takes it.

#include "ReplicationQuorum.h"

#include "QuorumCopy.h"
#include "QuorumCore.h"
#include "ReplicationConn.h"
#include "StructuredLog.h"

#include <condition_variable>
#include <cstdlib>
#include <list>
#include <thread>

namespace OrderMatcher {

using namespace repl;

namespace {

// Records a replica writes with one sync.
constexpr size_t kMaxAppend = 8 * kMaxBatchRecords;
// An idle replica hears of a commit this much later at most; under load the
// next records carry it.
constexpr milliseconds kCommitNotice{10};
constexpr milliseconds kVoteRetry{50};
constexpr int kMaxRounds = 3;
// A peer that cannot be reached may not keep this node from the next one.
constexpr milliseconds kDialLimit{2000};
constexpr milliseconds kAnnounce{1000};
// After a copy that failed here, a full disk say.
constexpr milliseconds kCopyRetry{5000};
// ponytail: a peer that floods the port can keep others out for peerTimeout;
// only peers with a certificate reach it (docs/Runbook.md, the sidecar).
constexpr size_t kMaxConnections = 16;
constexpr const char* kNotPrimary = "this node is not the primary";

// Ends a poll() from another thread, at most one byte ahead.
class Wake {
public:
    ~Wake() {
        for (const int fd : fds_)
            if (fd >= 0) ::close(fd);
    }
    bool open() {
        if (fds_[0] >= 0) return true;
        if (::pipe(fds_) != 0) return false;
        for (const int fd : fds_) ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
        return true;
    }
    int fd() const { return fds_[0]; }
    // Before looking at what the waker changes. Both exchange: the one that
    // comes second sees what the first did.
    void arm() {
        char drained[16];
        while (::read(fds_[0], drained, sizeof drained) > 0) {}
        armed_.exchange(true);
    }
    // Never blocks: a byte that does not fit has others before it.
    void raise() {
        if (!armed_.exchange(false)) return;
        const char c = 0;
        while (::write(fds_[1], &c, 1) < 0 && errno == EINTR) {}
    }

private:
    int fds_[2] = {-1, -1};
    std::atomic<bool> armed_{false};
};

// One line per protocol step for the trace checker, in the file named by the
// environment. A line is written before anyone can see what it tells of.
class TraceFile {
public:
    TraceFile() {
        const char* path = std::getenv("OB_REPLICATION_TRACE");
        if (path == nullptr || *path == '\0') return;
        fd_ = ::open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
        if (fd_ < 0) complain(path);
    }
    ~TraceFile() {
        if (fd_ >= 0) ::close(fd_);
    }
    TraceFile(const TraceFile&) = delete;
    TraceFile& operator=(const TraceFile&) = delete;
    bool on() const { return fd_ >= 0; }
    // `line` is a JSON object; the clock is the host's, so that the files of
    // nodes on one host can be merged.
    void write(std::string line) {
        timespec now{};
        ::clock_gettime(CLOCK_MONOTONIC, &now);
        line.back() = ',';
        line += "\"ts\":" + num(static_cast<uint64_t>(now.tv_sec) * 1000000000ull +
                                static_cast<uint64_t>(now.tv_nsec)) + "}\n";
        if (::write(fd_, line.data(), line.size()) != static_cast<ssize_t>(line.size()) && !failed_) {
            failed_ = true;
            complain("OB_REPLICATION_TRACE");
        }
    }

private:
    static void complain(const char* what) {
        std::fprintf(stderr, "[Quorum] the trace is incomplete: %s: %s.\n", what, std::strerror(errno));
    }
    int  fd_{-1};
    bool failed_{false};
};

std::vector<std::string> idsOf(const std::vector<QuorumPeer>& peers) {
    std::vector<std::string> ids;
    for (const QuorumPeer& p : peers) ids.push_back(p.nodeId);
    return ids;
}

std::mutex  startedMu;             // held while the free requestPromotion runs
QuorumNode* started = nullptr;

}  // namespace

struct QuorumNode::Impl {
    struct Peer {
        QuorumPeer at;
        Wake       wake;            // its sender's
        // Under statusMu:
        bool       connected{false};
        uint64_t   acked{0};
        uint64_t   connection{0};   // the newest one; an older one ends itself
        Clock::time_point copiedUntil{};   // it has the files and is starting again
    };
    struct Session {
        std::thread       thread;
        std::atomic<bool> done{false};
    };
    // One round of asking for votes.
    struct Ballot {
        uint64_t          term;
        LogPosition       last;
        Clock::time_point deadline;
        bool              won{false};       // these under mu
        size_t            refusals{0};
        std::string       why;
    };

    Journal&              journal;
    CommitPoint&          commit;
    ReplicationSink&      sink;
    ReplicationIdentity   self;
    QuorumOptions         options;
    std::atomic<uint64_t> configHash;
    TraceFile             traceFile;

    std::mutex            mu;         // the core, and every sink call
    QuorumCore            core;

    mutable std::mutex      statusMu;   // taken alone or after `mu`, never before it
    std::condition_variable moved;      // an ack, a commit, a connection or stop
    std::vector<std::unique_ptr<Peer>> peers;
    std::string           following;    // the primary's id, "" for none
    std::string           lastRefusal;
    uint64_t              primaryDurable{0};
    uint64_t              connections{0};
    Clock::time_point     lastAck{};
    bool                  everAcked{false};
    bool                  stopping{false};
    std::atomic<uint64_t> toldCommit{0};

    StopSignal            stop;
    std::mutex            promoteMu;    // one promotion at a time
    std::mutex            roundMu;      // guards opening `round` against stop()
    StopSignal            round;        // ends one Ballot
    std::thread           listener, follower;
    Clock::time_point     announceAt{};   // the follower's
    Wake                  newTerm;        // ends its wait for a primary that is over
    std::list<Session>    sessions;     // the listener's
    int                   listenFd{-1};
    uint16_t              port{0};
    std::atomic<bool>     running{false};
    bool                  ran{false};

    Impl(Journal& j, ReplicationSink& s, CommitPoint& c, ReplicationIdentity id, QuorumOptions o)
        : journal(j), commit(c), sink(s), self(std::move(id)), options(std::move(o)),
          configHash(self.configHash),
          core(j, s, self.nodeId, idsOf(options.peers), options.journalOnly,
               traceFile.on() ? QuorumCore::Trace([this](const std::string& l) { traceFile.write(l); })
                              : QuorumCore::Trace{}) {
        for (const QuorumPeer& p : options.peers) {
            peers.push_back(std::make_unique<Peer>());
            peers.back()->at = p;
        }
    }

    // ── Shared ──

    ReplicationIdentity identity() const {
        ReplicationIdentity id = self;
        id.configHash = configHash.load();
        return id;
    }

    Peer* find(const std::string& id) {
        for (auto& p : peers)
            if (p->at.nodeId == id) return p.get();
        return nullptr;
    }

    // What the core now knows, for the rest of the process. Never under `mu`.
    void publish() {
        if (core.role() == QuorumCore::Role::Deposed) commit.depose();
        const uint64_t index = core.commitIndex();
        commit.advanceTo(index);
        uint64_t told = toldCommit.load();
        while (told < index && !toldCommit.compare_exchange_weak(told, index)) {}
        if (told >= index) return;
        for (auto& p : peers) p->wake.raise();
        std::lock_guard<std::mutex> lock(statusMu);
        moved.notify_all();
    }

    void hear(uint64_t term) {
        if (term <= core.term()) return;
        std::string err;
        bool ok;
        {
            std::lock_guard<std::mutex> lock(mu);
            ok = core.hear(term, err);
        }
        newTerm.raise();
        publish();
        if (!ok) std::fprintf(stderr, "[Quorum] term %llu could not be stored: %s.\n",
                              static_cast<unsigned long long>(term), err.c_str());
    }

    // Logged when it is not what the last one was: a node asks again for ever.
    void refused(const std::string& why) {
        {
            std::lock_guard<std::mutex> lock(statusMu);
            if (lastRefusal == why) return;
            lastRefusal = why;
        }
        std::fprintf(stderr, "[Quorum] %s: %s.\n", self.nodeId.c_str(), why.c_str());
        obSink().log(obEvent("quorum.refused", LogSeverity::Warn).kv("node", self.nodeId).kv("reason", why));
    }

    void linkLog(const char* event, const std::string& peer, const std::string& why) const {
        std::fprintf(stderr, "[Quorum] %s: %s %s%s%s.\n", self.nodeId.c_str(), event, peer.c_str(),
                     why.empty() ? "" : ": ", why.c_str());
        obSink().log(obEvent("quorum.link").kv("node", self.nodeId).kv("event", std::string(event))
                         .kv("peer", peer).kv("reason", why));
    }

    // Why a peer that says it is `them` is not talked to; "" when it is.
    std::string strangeness(const repl::Hello& them, bool& member) {
        member = them.clusterId == self.clusterId && find(them.nodeId) != nullptr;
        if (them.clusterId != self.clusterId)
            return "cluster id differs: " + self.clusterId + " here, " + them.clusterId + " there";
        if (!member) return "node " + them.nodeId + " is not one of this node's peers";
        if (them.recordBytes != sizeof(JournalEntry))
            return "journal record size differs: " + num(sizeof(JournalEntry)) + " here, " +
                   num(them.recordBytes) + " there";
        return mismatch(identity(), identityOf(them));
    }

    // ── The listener ──

    void listen() {
        while (!stop.raised()) {
            pollfd p[2] = {{listenFd, POLLIN, 0}, {stop.fd(), POLLIN, 0}};
            ::poll(p, 2, -1);
            if (stop.raised()) break;
            const int fd = ::accept(listenFd, nullptr, nullptr);
            for (auto s = sessions.begin(); s != sessions.end();) {
                if (!s->done.load()) { ++s; continue; }
                s->thread.join();
                s = sessions.erase(s);
            }
            if (fd < 0) {
                if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR && errno != ECONNABORTED)
                    stop.waitFor(kStalledPoll);   // out of descriptors, say: do not spin
                continue;
            }
            if (sessions.size() >= kMaxConnections) {
                ::close(fd);
                continue;
            }
            Session& s = sessions.emplace_back();
            s.thread = std::thread([this, fd, &s] {
                {
                    Conn conn(fd, stop);
                    answer(conn);
                }
                s.done.store(true);
            });
        }
        for (Session& s : sessions) s.thread.join();
        sessions.clear();
    }

    void answer(Conn& conn) {
        std::string why;
        const auto frame = conn.await(options.peerTimeout, why);
        repl::Hello hello;
        if (!frame) return refused("no handshake: " + why);
        if ((frame->type != FrameType::Join && frame->type != FrameType::VoteRequest &&
             frame->type != FrameType::Ask) ||
            !decode(frame->payload, hello)) {
            refused("no handshake: the first frame is neither a Join nor a VoteRequest");
            return conn.refuse(0, "this node is one of a quorum and takes a Join or a VoteRequest");
        }
        bool member = false;
        why = strangeness(hello, member);
        if (!why.empty()) {
            refused("refused " + hello.nodeId + ": " + why);
            // A stranger's term means nothing here, and this one nothing there.
            return conn.refuse(member ? core.term() : 0, why);
        }
        if (frame->type == FrameType::VoteRequest) return vote(conn, hello);
        if (frame->type == FrameType::Ask) return tell(conn);

        hear(hello.term);
        uint64_t term;
        bool leads;
        {
            std::lock_guard<std::mutex> lock(mu);
            term = core.term();
            leads = core.role() == QuorumCore::Role::Primary;
        }
        if (!leads) return conn.refuse(term, kNotPrimary);
        conn.queue(encode(FrameType::Welcome, helloOf(identity(), term, {journal.durableIndex(), 0}, 0)));
        Peer& peer = *find(hello.nodeId);
        uint64_t mine;
        {
            std::lock_guard<std::mutex> lock(statusMu);
            mine = peer.connection = ++connections;
            peer.connected = true;
            peer.acked = 0;   // not known in this term, on this connection
            lastRefusal.clear();
        }
        peer.wake.raise();   // an older connection's thread looks up and leaves
        linkLog("shipping to", hello.nodeId, "");
        ship(conn, peer, mine, term, hello.last, why);
        {
            std::lock_guard<std::mutex> lock(statusMu);
            if (peer.connection == mine) peer.connected = false;
            moved.notify_all();
        }
        linkLog("lost", hello.nodeId, why);
    }

    // To a node with an empty disk.
    void tell(Conn& conn) {
        LogPosition last;
        std::string why;
        uint64_t term;
        bool ok, blank;
        {
            std::lock_guard<std::mutex> lock(mu);
            ok = core.lastDurable(last, why);
            term = core.term();
            blank = core.blank();
        }
        if (!ok) return conn.refuse(term, why);
        conn.lastWords(encode(blank ? FrameType::TellBlank : FrameType::Tell,
                              helloOf(identity(), term, last, 0)));
    }

    void vote(Conn& conn, const repl::Hello& hello) {
        std::string why;
        bool yes;
        {
            std::lock_guard<std::mutex> lock(mu);
            yes = core.vote(hello.nodeId, hello.term, hello.last, why);
        }
        newTerm.raise();
        publish();
        if (yes) {
            linkLog("voted for", hello.nodeId, "term " + num(hello.term));
            return conn.lastWords(encode(FrameType::VoteGrant, helloOf(identity(), hello.term, {}, 0)));
        }
        linkLog("refused a vote to", hello.nodeId, why);
        conn.refuse(core.term(), why);
    }

    // ── A primary's sender ──

    // Of the term `led`, and no other: a witness may lead again, and its journal
    // may have been cut in between, which the feed would not know.
    void ship(Conn& conn, Peer& peer, uint64_t mine, uint64_t led, LogPosition theirs, std::string& why) {
        const milliseconds heartbeat = std::min(milliseconds(1000), options.peerTimeout / 4);
        QuorumFeed feed(journal.path(), theirs);
        repl::Append message;
        auto sentAt = Clock::now();
        uint64_t toldIt = 0;   // the commit index of the last message
        std::unique_ptr<CopySource> copy;   // it is sent the files, and starts again
        while (!stop.raised()) {
            peer.wake.arm();
            const bool open = conn.pull();
            if (!takeReplies(conn, peer, feed, why)) return;
            if (!open) {
                why = "it closed the connection";
                return;
            }
            {
                std::lock_guard<std::mutex> lock(statusMu);
                if (peer.connection != mine) {
                    why = "it connected again";
                    return;
                }
            }
            feed.dropIfReplaced();   // stalled or not
            uint64_t durable, term, committed;
            {
                std::lock_guard<std::mutex> lock(mu);
                durable = core.shippable();
                core.advance();
                term = core.term();
                committed = core.commitIndex();
                if (core.role() != QuorumCore::Role::Primary || term != led)
                    why = "this node leads no more in term " + num(led);
            }
            publish();
            if (!why.empty()) return conn.refuse(term, why);

            bool more = false;
            const auto since = Clock::now() - sentAt;
            if (copy) {
                if (conn.idle() && !copy->done()) {
                    auto chunk = copy->next(why);
                    if (chunk.empty()) return conn.refuse(term, why);
                    conn.queue(std::move(chunk));
                    more = true;
                }
                std::lock_guard<std::mutex> lock(statusMu);
                if (copy->done()) peer.copiedUntil = Clock::now() + options.copyGrace;
            } else if (conn.idle()) {
                auto got = feed.next(term, committed, durable, kMaxBatchRecords, message, why);
                if (got == QuorumFeed::Next::Copy) {
                    linkLog("sends its files to", peer.at.nodeId, why);
                    why.clear();
                    if (auto from = CopySource::open(journal.path(), options.reportStore, term, committed, why))
                        copy = std::make_unique<CopySource>(std::move(*from));
                    if (copy) {
                        conn.queue(encode(copy->begin()));
                        more = true;
                    } else {
                        got = QuorumFeed::Next::Failed;
                    }
                }
                if (got == QuorumFeed::Next::Failed) {
                    refused(peer.at.nodeId + " cannot follow: " + why);
                    return conn.refuse(term, why);
                }
                if (got == QuorumFeed::Next::Nothing &&
                    (since >= heartbeat || (committed > toldIt && since >= kCommitNotice)) &&
                    feed.heartbeat(term, committed, durable, message))
                    got = QuorumFeed::Next::Message;
                if (got == QuorumFeed::Next::Message) {
                    conn.queue(encode(message));
                    sentAt = Clock::now();
                    toldIt = committed;
                    more = true;
                }
            }
            if (!conn.push()) {
                why = std::string("sending: ") + std::strerror(errno);
                return;
            }
            if (conn.silence() > options.peerTimeout) {
                why = "it said nothing for " + num(static_cast<uint64_t>(options.peerTimeout.count())) + " ms";
                return;
            }
            conn.wait(!conn.idle() ? kStalledPoll : more ? milliseconds(0)
                      : committed > toldIt ? kCommitNotice : std::min(kStalledPoll, heartbeat),
                      peer.wake.fd());
        }
        why = "stopped";
    }

    // False ends the connection.
    bool takeReplies(Conn& conn, Peer& peer, QuorumFeed& feed, std::string& why) {
        repl::Frame frame;
        for (;;) {
            const Next got = conn.next(frame, why);
            if (got == Next::NeedMore) return true;
            if (got == Next::Bad) return false;
            repl::Refuse refusal;
            repl::AppendReply reply;
            if (frame.type == FrameType::Refuse && decode(frame.payload, refusal)) {
                why = "it refused: " + refusal.reason;
                refused(peer.at.nodeId + " refused this primary's records: " + refusal.reason);
                hear(refusal.term);
                return false;
            }
            if (frame.type == FrameType::CopyAck) continue;   // that it came says that the peer lives
            if (frame.type != FrameType::AppendReply || !decode(frame.payload, reply) ||
                (reply.matched && reply.at.index > feed.sent().index)) {
                why = "it sent an answer that cannot be: sent through " + num(feed.sent().index);
                return false;
            }
            hear(reply.term);
            if (reply.term != core.term()) {
                why = "it is in term " + num(reply.term) + ", this node in " + num(core.term());
                return false;
            }
            uint64_t acked;
            {
                std::lock_guard<std::mutex> lock(mu);
                core.acked(peer.at.nodeId, reply);
                acked = core.ackedBy(peer.at.nodeId);
            }
            publish();
            feed.answer(reply);
            std::lock_guard<std::mutex> lock(statusMu);
            peer.acked = acked;
            lastAck = Clock::now();
            everAcked = true;
            moved.notify_all();
        }
    }

    // ── A replica's end ──

    void follow() {
        milliseconds backoff = options.minBackoff;
        size_t turn = 0;
        while (!stop.raised()) {
            std::string why;
            const bool there = journalIsThere(why);
            if (!there) refused(why);
            if (!there || !canFollow()) {
                if (core.role() == QuorumCore::Role::Primary) announce();
                stop.waitFor(kStalledPoll);
                continue;
            }
            if (!core.heardAll()) {
                askAll();
                if (!core.heardAll()) {
                    stop.waitFor(options.maxBackoff);
                    continue;
                }
            }
            const QuorumPeer& peer = options.peers[turn++ % options.peers.size()];
            const int fd = dial(peer.host, peer.port, std::min(kDialLimit, options.peerTimeout), stop);
            if (fd >= 0) {
                Conn conn(fd, stop);
                if (join(conn, peer)) backoff = options.minBackoff;   // it was the primary: now try the next
            }
            if (turn % options.peers.size() == 0) {
                stop.waitFor(backoff);
                backoff = std::min(backoff * 2, options.maxBackoff);
            }
        }
    }

    // This node's disk is empty: every other node's term, before it follows one.
    void askAll() {
        std::string missing;
        for (const QuorumPeer& peer : options.peers) {
            std::string why = "not reached";
            const int fd = dial(peer.host, peer.port, std::min(kDialLimit, options.peerTimeout), stop);
            if (fd >= 0) {
                Conn conn(fd, stop);
                conn.queue(encode(FrameType::Ask, helloOf(identity(), core.term(), {}, 0)));
                const auto frame = conn.await(std::min(kDialLimit, options.peerTimeout), why);
                repl::Hello hello;
                repl::Refuse refusal;
                bool member = false;
                if (frame && frame->type == FrameType::Refuse && decode(frame->payload, refusal))
                    why = refusal.reason;
                else if (frame && (frame->type == FrameType::Tell || frame->type == FrameType::TellBlank) &&
                         decode(frame->payload, hello) && (why = strangeness(hello, member)).empty() &&
                         hello.nodeId == peer.nodeId) {
                    const bool blank = frame->type == FrameType::TellBlank;
                    std::lock_guard<std::mutex> lock(mu);
                    if (!core.told(peer.nodeId, hello.term, hello.last, blank, why)) return;
                    if (!core.blank()) break;
                    if (blank) why = "its disk is empty too";
                }
            }
            if (!why.empty()) missing += "; " + peer.nodeId + ": " + why;
        }
        if (core.heardAll()) {
            std::lock_guard<std::mutex> lock(statusMu);
            lastRefusal.clear();
        } else {
            refused("its disk is empty, and it follows and votes only once every other node has told it its "
                    "term" + missing);
        }
    }

    // Tell the peers that do not follow this primary its term, and hear theirs.
    // Without it a primary that was cut off and replaced would never learn of
    // it: it dials nobody, its successor neither, and the others are content.
    void announce() {
        if (Clock::now() < announceAt) return;
        announceAt = Clock::now() + kAnnounce;
        for (const auto& p : peers) {
            {
                std::lock_guard<std::mutex> lock(statusMu);
                if (p->connected) continue;
            }
            const int fd = dial(p->at.host, p->at.port, kDialLimit, stop);
            if (fd < 0) continue;
            Conn conn(fd, stop);
            conn.queue(encode(FrameType::Join, helloOf(identity(), core.term(), {}, 0)));
            std::string why;
            const auto frame = conn.await(kDialLimit, why);
            repl::Refuse refusal;
            repl::Hello hello;
            bool member = false;
            if (frame && frame->type == FrameType::Refuse && decode(frame->payload, refusal))
                hear(refusal.term);
            else if (frame && frame->type == FrameType::Welcome && decode(frame->payload, hello) &&
                     strangeness(hello, member).empty())
                hear(hello.term);   // it is primary of a later term
        }
    }

    bool journalIsThere(std::string& why) {
        std::lock_guard<std::mutex> lock(mu);
        return core.journalIsThere(why);
    }

    bool canFollow() {
        if (core.role() != QuorumCore::Role::Follower) return false;
        std::lock_guard<std::mutex> lock(mu);
        return core.fault().empty();
    }

    // True when the peer took this node as its replica.
    bool join(Conn& conn, const QuorumPeer& peer) {
        LogPosition last;
        uint64_t term;
        {
            std::lock_guard<std::mutex> lock(mu);
            if (core.role() != QuorumCore::Role::Follower) return false;
            last = sink.last();
            term = core.term();
        }
        conn.queue(encode(FrameType::Join, helloOf(identity(), term, last, 0)));
        std::string why;
        const auto frame = conn.await(std::min(kDialLimit, options.peerTimeout), why);
        if (!frame) return false;
        repl::Refuse refusal;
        repl::Hello hello;
        if (frame->type == FrameType::Refuse && decode(frame->payload, refusal)) {
            hear(refusal.term);
            if (refusal.reason != kNotPrimary) refused(peer.nodeId + " refused this node: " + refusal.reason);
            return false;
        }
        if (frame->type != FrameType::Welcome || !decode(frame->payload, hello)) {
            refused(peer.nodeId + " did not answer the handshake");
            return false;
        }
        bool member = false;
        why = strangeness(hello, member);
        if (why.empty() && hello.nodeId != peer.nodeId) why = "node " + hello.nodeId + " answers at its address";
        if (!why.empty()) {
            refused("cannot follow " + peer.nodeId + ": " + why);
            conn.refuse(0, why);
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(statusMu);
            following = peer.nodeId;
            primaryDurable = 0;
            lastRefusal.clear();
        }
        linkLog("following", peer.nodeId, "");
        receive(conn, peer, hello.term, why);
        {
            std::lock_guard<std::mutex> lock(statusMu);
            following.clear();
        }
        linkLog("stopped following", peer.nodeId, why);
        return true;
    }

    // `term`: of the primary at the other end.
    void receive(Conn& conn, const QuorumPeer& peer, uint64_t term, std::string& why) {
        repl::Frame frame;
        std::optional<CopyTarget> copy;
        while (!stop.raised()) {
            newTerm.arm();
            if (core.role() != QuorumCore::Role::Follower) {
                why = "this node is no replica now";
                return;
            }
            // It voted, perhaps. The new primary has no quorum while this node
            // waits here, so not for this one's silence, nor to be read by it:
            // it hears of the term by its own announcements too.
            if (core.term() > term) {
                why = "term " + num(core.term()) + " is newer than its " + num(term);
                conn.queue(encode(repl::Refuse{core.term(), why}));
                (void)conn.push();
                return;
            }
            if (!journalIsThere(why)) {
                refused(why);
                return conn.refuse(core.term(), why);
            }
            const bool open = conn.pull();
            repl::Append all;
            bool any = false;
            for (;;) {
                const Next got = conn.next(frame, why);
                if (got == Next::NeedMore) break;
                if (got == Next::Bad) return;
                repl::Append one;
                repl::Refuse refusal;
                if (frame.type == FrameType::Refuse && decode(frame.payload, refusal)) {
                    why = "it refused: " + refusal.reason;
                    refused(peer.nodeId + " refused this node: " + refusal.reason);
                    return hear(refusal.term);
                }
                if (frame.type == FrameType::CopyBegin || frame.type == FrameType::CopyData) {
                    if (any && !takeOne(conn, peer, all, why)) return;
                    any = false;
                    if (!takeCopy(conn, peer, frame, copy, why)) {
                        refused("takes no files of " + peer.nodeId + ": " + why);
                        conn.refuse(core.term(), why);
                        copy.reset();
                        stop.waitFor(kCopyRetry);
                        return;
                    }
                    continue;
                }
                if (frame.type != FrameType::Append || !decode(frame.payload, one)) {
                    why = "it sent what is not an Append";
                    return;
                }
                if (any && !joinOnto(all, one)) {
                    if (!takeOne(conn, peer, all, why)) return;
                    any = false;
                }
                if (!any) all = std::move(one);
                any = true;
            }
            if (any && !takeOne(conn, peer, all, why)) return;
            if (!open || !conn.push()) {
                why = "it closed the connection";
                return;
            }
            if (conn.silence() > options.peerTimeout) {
                why = "it said nothing for " + num(static_cast<uint64_t>(options.peerTimeout.count())) + " ms";
                return;
            }
            conn.wait(kStalledPoll, newTerm.fd());
        }
        why = "stopped";
    }

    // A piece of the primary's files. With the last one they replace this
    // node's, and the process ends.
    bool takeCopy(Conn& conn, const QuorumPeer& peer, const repl::Frame& frame,
                  std::optional<CopyTarget>& copy, std::string& why) {
        const auto may = [&](const repl::CopyBegin& b) {
            std::lock_guard<std::mutex> lock(mu);
            return core.mayCopy(peer.nodeId, b, why);
        };
        if (frame.type == FrameType::CopyBegin) {
            repl::CopyBegin b;
            if (copy || !decode(frame.payload, b)) return (why = "it sent what is not a CopyBegin"), false;
            if (!options.restart)
                return (why = "a copy of the primary's journal is needed, and this node takes none"), false;
            if (!options.journalOnly && options.reportStore.empty() != (b.storeBytes == b.kNoStore))
                return (why = "a copy of the primary's journal is needed, and one of the two has no report "
                              "store: an engine that trades has to lead"), false;
            if (!may(b)) return false;
            linkLog("takes the files of", peer.nodeId, "its journal through record " + num(b.through.index));
            copy.emplace(journal.path(), options.reportStore, b);
        } else if (!copy || !copy->write(frame.payload, why)) {
            if (why.empty()) why = "it sent files without a CopyBegin";
            return false;
        }
        conn.queue(repl::encodeCopyAck(copy->received()));
        if (!copy->whole()) return true;
        if (!copy->check(why)) return false;
        std::lock_guard<std::mutex> lock(mu);   // no vote, and no write, from here to the end
        if (!core.mayCopy(peer.nodeId, copy->begin(), why)) return false;
        core.leaveForCopy(peer.nodeId, copy->begin());
        if (!copy->install(why)) {
            std::fprintf(stderr, "[Quorum] %s: %s.\n", self.nodeId.c_str(), why.c_str());
        } else {
            core.trace("Copy", ",\"from\":\"" + peer.nodeId + "\",\"i\":" + num(copy->begin().through.index));
        }
        options.restart();   // also when a rename failed: what is on the disk is whole either way
        return (why = "this node has the primary's files and has to restart"), false;
    }

    // Records that follow on each other are written with one sync.
    static bool joinOnto(repl::Append& all, repl::Append& next) {
        const LogPosition end = all.records.empty()
            ? all.previous : LogPosition{all.records.back().logIndex, all.records.back().term};
        if (next.term != all.term || next.previous.index != end.index || next.previous.term != end.term ||
            all.records.size() + next.records.size() > kMaxAppend)
            return false;
        all.records.insert(all.records.end(), next.records.begin(), next.records.end());
        all.commitIndex = std::max(all.commitIndex, next.commitIndex);
        all.durableIndex = std::max(all.durableIndex, next.durableIndex);
        return true;
    }

    // Durable, then answered, then applied: the primary waits for no book.
    bool takeOne(Conn& conn, const QuorumPeer& peer, const repl::Append& m, std::string& why) {
        repl::AppendReply reply;
        QuorumCore::Took took;
        {
            std::lock_guard<std::mutex> lock(mu);
            took = core.take(peer.nodeId, m, reply, why);
        }
        publish();
        if (took != QuorumCore::Took::Answered) {
            refused("took nothing from " + peer.nodeId + ": " + why);
            conn.refuse(core.term(), why);
            return false;
        }
        conn.queue(encode(reply));
        (void)conn.push();   // a dead socket is found by the next pull()
        {
            std::lock_guard<std::mutex> lock(statusMu);
            primaryDurable = std::max(primaryDurable, m.durableIndex);
            lastAck = Clock::now();
            everAcked = true;
        }
        std::lock_guard<std::mutex> lock(mu);
        return core.applyCommitted(why);
    }

    // ── A candidate ──

    bool promote(uint64_t& newTerm, std::string& err) {
        std::lock_guard<std::mutex> one(promoteMu);
        const auto deadline = Clock::now() + options.voteTimeout;
        for (int k = 0; k < kMaxRounds; ++k) {
            if (stop.raised() || !running) return (err = "replication is not running"), false;
            Ballot ballot{0, {}, deadline, false, 0, {}};
            {
                std::lock_guard<std::mutex> lock(mu);
                if (core.role() == QuorumCore::Role::Primary) {
                    newTerm = core.term();
                    return true;
                }
                if (!core.journalIsThere(err)) return false;   // before a vote is asked for
                if (!core.campaign(ballot.term, ballot.last, err)) return false;
            }
            if (hold(ballot)) {
                newTerm = ballot.term;
                publish();
                linkLog("is primary", self.nodeId, "term " + num(newTerm));
                return true;
            }
            err = "not elected in term " + num(ballot.term) + ballot.why;
            // A higher term was heard: ask again above it.
            if (core.term() <= ballot.term || Clock::now() >= deadline) break;
        }
        return false;
    }

    bool hold(Ballot& ballot) {
        {
            std::lock_guard<std::mutex> lock(roundMu);
            if (!round.open() || stop.raised()) round.raise();
        }
        std::vector<std::thread> asking;
        for (const QuorumPeer& peer : options.peers)
            asking.emplace_back([this, &peer, &ballot] { ask(peer, ballot); });
        for (std::thread& t : asking) t.join();
        std::lock_guard<std::mutex> lock(mu);
        if (!ballot.won) core.giveUp();
        return ballot.won;
    }

    // Until it answers, or the round is over. Asking twice is harmless: a voter
    // gives the same candidate the same vote again.
    void ask(const QuorumPeer& peer, Ballot& ballot) {
        std::string why = "not reached";
        while (!round.raised() && Clock::now() < ballot.deadline) {
            const auto left = std::chrono::duration_cast<milliseconds>(ballot.deadline - Clock::now()) +
                              milliseconds(1);
            const int fd = dial(peer.host, peer.port, left, round);
            if (fd >= 0) {
                Conn conn(fd, round);
                conn.queue(encode(FrameType::VoteRequest, helloOf(identity(), ballot.term, ballot.last, 0)));
                const auto frame = conn.await(left, why);
                repl::Hello grant;
                repl::Refuse refusal;
                if (frame && frame->type == FrameType::VoteGrant && decode(frame->payload, grant) &&
                    grant.clusterId == self.clusterId && grant.nodeId == peer.nodeId)
                    return count(peer, ballot, grant.term);
                if (frame && frame->type == FrameType::Refuse && decode(frame->payload, refusal))
                    return refuse(peer, ballot, refusal);
            }
            round.waitFor(kVoteRetry);
        }
        std::lock_guard<std::mutex> lock(mu);
        ballot.why += "; " + peer.nodeId + ": " + why;
    }

    void count(const QuorumPeer& peer, Ballot& ballot, uint64_t term) {
        std::lock_guard<std::mutex> lock(mu);
        if (ballot.won || !core.granted(peer.nodeId, term)) return;
        std::string err;
        ballot.won = core.win(err);
        if (!ballot.won) ballot.why += "; " + err;
        round.raise();
    }

    void refuse(const QuorumPeer& peer, Ballot& ballot, const repl::Refuse& refusal) {
        hear(refusal.term);
        std::lock_guard<std::mutex> lock(mu);
        ballot.why += "; " + peer.nodeId + ": " + refusal.reason;
        ++ballot.refusals;
        if (core.term() > ballot.term || options.peers.size() + 1 - ballot.refusals < core.quorum())
            round.raise();
    }

    // ── Checkpoints ──

    // The journal's rewrite gate, on the checkpoint's thread. It must not take
    // `mu`: a replica's checkpoint runs inside a sink call, which holds it.
    bool mayDrop(uint64_t index) {
        if (core.role() != QuorumCore::Role::Primary) return index <= core.commitIndex();
        if (options.syncJournal) options.syncJournal();
        const auto deadline = Clock::now() + options.checkpointWait;
        std::unique_lock<std::mutex> lock(statusMu);
        const auto wanted = [&] {   // by a connected replica
            return journal.bytesOnDisk() < options.checkpointHoldBytes &&
                   std::any_of(peers.begin(), peers.end(), [&](const auto& p) {
                       return p->acked < index && (p->connected || Clock::now() < p->copiedUntil);
                   });
        };
        while (!stopping && Clock::now() < deadline && (index > core.commitIndex() || wanted()))
            moved.wait_until(lock, std::min(deadline, Clock::now() + kStalledPoll));
        if (index > core.commitIndex()) {
            std::fprintf(stderr, "[Quorum] checkpoint put off: record %llu is not committed.\n",
                         static_cast<unsigned long long>(index));
            return false;
        }
        if (stopping || !wanted()) return true;
        std::fprintf(stderr, "[Quorum] checkpoint put off: a replica still needs records through %llu.\n",
                     static_cast<unsigned long long>(index));
        return false;
    }
};

// ── The class ───────────────────────────────────────────────────────────────

QuorumNode::QuorumNode(Journal& journal, ReplicationSink& sink, CommitPoint& commit,
                       ReplicationIdentity self, QuorumOptions options)
    : impl_(std::make_unique<Impl>(journal, sink, commit, std::move(self), std::move(options))) {}

QuorumNode::~QuorumNode() { stop(); }

bool QuorumNode::start(std::string& err) {
    Impl& i = *impl_;
    if (i.ran) return (err = "replication: a node is started once"), false;
    if (!validIdentity(i.self, err)) return false;
    if (i.peers.empty()) return (err = "replication: a quorum needs peers"), false;
    for (const auto& p : i.peers) {
        ReplicationIdentity id = i.self;
        id.nodeId = p->at.nodeId;
        if (!validIdentity(id, err)) return false;
        if (id.nodeId == i.self.nodeId || i.find(id.nodeId) != p.get())
            return (err = "replication: node id " + id.nodeId + " is there twice"), false;
        if (!p->wake.open()) return (err = std::string("replication: no pipe: ") + std::strerror(errno)), false;
    }
    if (!i.stop.open() || !i.newTerm.open()) return (err = std::string("replication: no pipe: ") + std::strerror(errno)), false;
    if (!syncOpenedFile(i.journal, err)) return false;
    CopyTarget::discard(i.journal.path(), i.options.reportStore);
    {
        std::lock_guard<std::mutex> lock(i.mu);
        if (!i.core.start(err)) return false;
    }
    i.port = i.options.port;
    if ((i.listenFd = listenOn(i.options.bindAddress, i.port, err)) < 0) return false;
    {
        std::lock_guard<std::mutex> lock(i.statusMu);
        i.stopping = false;
    }
    i.journal.setRewriteGate([&i](uint64_t index) { return i.mayDrop(index); });
    i.journal.setDurableWake([&i] { for (auto& p : i.peers) p->wake.raise(); });
    i.running = i.ran = true;
    i.listener = std::thread([&i] { i.listen(); });
    i.follower = std::thread([&i] { i.follow(); });
    std::lock_guard<std::mutex> lock(startedMu);
    started = this;
    return true;
}

void QuorumNode::stop() {
    Impl& i = *impl_;
    if (!i.running) return;
    i.stop.raise();
    {
        std::lock_guard<std::mutex> lock(i.roundMu);
        i.round.raise();
    }
    {
        std::lock_guard<std::mutex> lock(startedMu);
        if (started == this) started = nullptr;
    }
    {
        std::lock_guard<std::mutex> lock(i.statusMu);
        i.stopping = true;
        i.moved.notify_all();
    }
    std::lock_guard<std::mutex> promotion(i.promoteMu);
    i.listener.join();
    i.follower.join();
    i.journal.setDurableWake({});
    i.journal.setRewriteGate({});
    ::close(i.listenFd);
    i.listenFd = -1;
    i.running = false;
}

uint16_t QuorumNode::boundPort() const { return impl_->port; }
void QuorumNode::setConfigHash(uint64_t hash) { impl_->configHash.store(hash); }

bool QuorumNode::requestPromotion(uint64_t& newTerm, std::string& err) {
    return impl_->promote(newTerm, err);
}

ReplicationStatus QuorumNode::status() const {
    const Impl& i = *impl_;
    ReplicationStatus s;
    const auto role = i.core.role();
    const bool primary = role == QuorumCore::Role::Primary || role == QuorumCore::Role::Deposed;
    s.role = primary ? ReplicationStatus::Role::Primary : ReplicationStatus::Role::Standby;
    s.term = i.core.term();
    s.higherTermSeen = role == QuorumCore::Role::Deposed;
    s.journalOnly = i.options.journalOnly;
    s.blank = i.core.blank();
    s.committedIndex = i.core.commitIndex();
    s.durableIndex = i.journal.durableIndex();
    std::lock_guard<std::mutex> lock(i.statusMu);
    for (const auto& p : i.peers) {
        const bool up = primary ? p->connected : p->at.nodeId == i.following;
        s.peers.push_back({p->at.nodeId, up, primary ? p->acked : 0});
        s.connected = s.connected || up;
    }
    s.peer = primary ? std::string() : i.following;
    // A primary's lag is what a failover may lose: nothing a client was told of.
    s.shippedIndex = primary ? s.durableIndex : std::max(i.primaryDurable, s.durableIndex);
    s.ackedIndex = primary ? s.committedIndex : s.durableIndex;
    s.lagRecords = s.shippedIndex - std::min(s.shippedIndex, s.ackedIndex);
    s.lagBytes = s.lagRecords * sizeof(JournalEntry);
    s.lastRefusal = i.lastRefusal;
    if (i.everAcked) s.secondsSinceAck = std::chrono::duration<double>(Clock::now() - i.lastAck).count();
    return s;
}

bool requestPromotion(uint64_t& newTerm, std::string& err) {
    std::lock_guard<std::mutex> lock(startedMu);
    if (started == nullptr) return (err = "this process runs no quorum node"), false;
    return started->requestPromotion(newTerm, err);
}

}  // namespace OrderMatcher

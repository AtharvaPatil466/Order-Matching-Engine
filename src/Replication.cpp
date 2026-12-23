// The two ends of the replication link (include/ReplicationLink.h).

#include "ReplicationLink.h"

#include "JournalTail.h"
#include "ReplicationWire.h"
#include "StructuredLog.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>
#include <thread>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0   // macOS: SO_NOSIGPIPE is set per socket instead
#endif

namespace OrderMatcher {

namespace {

using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;
using Next = repl::FrameReader::Next;

// Unparsed input kept per connection before reading stops: a few full batches.
constexpr size_t kMaxBuffered = 1u << 20;
// Records the standby hands its sink at once: one sync covers them all.
constexpr size_t kMaxAppend = 8 * repl::kMaxBatchRecords;
// How long an end that refused waits for the other to read why.
constexpr milliseconds kGoodbye{1000};
// ponytail: the idle shipper looks for new records once a millisecond, which
// adds up to that to the loss window; have the commit wake it if that matters.
constexpr milliseconds kIdlePoll{1};
constexpr milliseconds kStalledPoll{100};

std::string num(uint64_t v) { return std::to_string(v); }

// A pipe that ends every poll() once stop() is called.
class StopSignal {
public:
    ~StopSignal() { closeAll(); }
    bool open() {
        closeAll();
        stopped_.store(false);
        return ::pipe(fds_) == 0;
    }
    void raise() {
        stopped_.store(true);
        const char c = 0;
        while (fds_[1] >= 0 && ::write(fds_[1], &c, 1) < 0 && errno == EINTR) {}
    }
    bool raised() const { return stopped_.load(); }
    int  fd() const { return fds_[0]; }
    // True once raised, within `d`.
    bool waitFor(milliseconds d) const {
        pollfd p{fds_[0], POLLIN, 0};
        ::poll(&p, 1, static_cast<int>(d.count()));
        return raised();
    }

private:
    void closeAll() {
        for (int& fd : fds_) {
            if (fd >= 0) ::close(fd);
            fd = -1;
        }
    }
    int fds_[2] = {-1, -1};
    std::atomic<bool> stopped_{false};
};

// One connection: whole frames in and out of a non-blocking socket. Nothing
// here blocks but wait(), which stop() ends.
class Conn {
public:
    Conn(int fd, const StopSignal& stop) : fd_(fd), stop_(stop), heard_(Clock::now()) {
        ::fcntl(fd_, F_SETFL, ::fcntl(fd_, F_GETFL, 0) | O_NONBLOCK);
        const int one = 1;
        ::setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
        ::setsockopt(fd_, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    }
    ~Conn() { ::close(fd_); }
    Conn(const Conn&) = delete;
    Conn& operator=(const Conn&) = delete;

    // Take in what has arrived. False once the peer is gone.
    bool pull() {
        uint8_t buf[64 * 1024];
        while (in_.buffered() < kMaxBuffered) {
            const ssize_t n = ::recv(fd_, buf, sizeof buf, 0);
            if (n > 0) {
                in_.feed(buf, static_cast<size_t>(n));
                heard_ = Clock::now();
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            return n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
        }
        return true;
    }

    Next next(repl::Frame& f, std::string& err) { return in_.next(f, err); }

    // One frame at a time: the caller queues when idle() and pushes until it is.
    void queue(std::vector<uint8_t> frame) {
        if (idle()) {
            out_ = std::move(frame);
            sent_ = 0;
        } else {
            out_.insert(out_.end(), frame.begin(), frame.end());
        }
    }
    bool idle() const { return sent_ == out_.size(); }
    bool push() {
        while (!idle()) {
            const ssize_t n = ::send(fd_, out_.data() + sent_, out_.size() - sent_, MSG_NOSIGNAL);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) return errno == EAGAIN || errno == EWOULDBLOCK;
            sent_ += static_cast<size_t>(n);
        }
        return true;
    }

    // Until there is something to read, room for what is queued, or `d` is over.
    void wait(milliseconds d) const {
        pollfd p[2] = {{fd_, static_cast<short>(POLLIN | (idle() ? 0 : POLLOUT)), 0},
                       {stop_.fd(), POLLIN, 0}};
        ::poll(p, 2, static_cast<int>(d.count()));
    }

    milliseconds silence() const {
        return std::chrono::duration_cast<milliseconds>(Clock::now() - heard_);
    }

    // The peer's next frame; nullopt when it is gone, silent or unreadable.
    std::optional<repl::Frame> await(milliseconds limit, std::string& err) {
        const auto deadline = Clock::now() + limit;
        repl::Frame f;
        while (!stop_.raised()) {
            const bool open = pull();
            const Next got = in_.next(f, err);
            if (got == Next::Ok) return f;
            if (got == Next::Bad) return std::nullopt;
            if (!open || !push()) {
                err = "the peer closed the connection";
                return std::nullopt;
            }
            if (Clock::now() >= deadline) {
                err = "the peer said nothing for " + num(static_cast<uint64_t>(limit.count())) + " ms";
                return std::nullopt;
            }
            wait(kStalledPoll);
        }
        err = "stopped";
        return std::nullopt;
    }

    // Say why, and give the peer time to read it: closing a socket with unread
    // input resets the connection, and the reason with it.
    void refuse(uint64_t term, const std::string& reason) {
        queue(repl::encode(repl::Refuse{term, reason}));
        const auto deadline = Clock::now() + kGoodbye;
        bool said = false;
        while (!stop_.raised() && Clock::now() < deadline) {
            if (!push()) return;
            if (idle() && !said) {
                ::shutdown(fd_, SHUT_WR);
                said = true;
            }
            uint8_t sink[4096];
            const ssize_t n = ::recv(fd_, sink, sizeof sink, 0);
            if (n > 0) continue;
            if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) return;
            wait(milliseconds(50));
        }
    }

private:
    int                  fd_;
    const StopSignal&    stop_;
    repl::FrameReader    in_;
    std::vector<uint8_t> out_;
    size_t               sent_{0};
    Clock::time_point    heard_;
};

// Why these two may not replicate, naming both values; "" when they may.
std::string mismatch(const ReplicationIdentity& primary, uint64_t primaryTerm,
                     const ReplicationIdentity& standby, uint64_t standbyTerm) {
    const auto differ = [](const char* what, const std::string& p, const std::string& s) {
        return std::string(what) + " differs: primary " + p + ", standby " + s;
    };
    if (primary.clusterId != standby.clusterId)
        return differ("cluster id", primary.clusterId, standby.clusterId);
    if (primary.nodeId == standby.nodeId)
        return "both ends are node " + primary.nodeId;
    if (primary.journalFormat != standby.journalFormat)
        return differ("journal format", "v" + num(primary.journalFormat),
                      "v" + num(standby.journalFormat));
    if (primary.journalFormat != JOURNAL_FORMAT_CURRENT)
        return "both journals are in format v" + num(primary.journalFormat) +
               ", which has no terms; a checkpoint rewrites one as v" + num(JOURNAL_FORMAT_CURRENT);
    if (primary.configHash != standby.configHash) {
        char p[24], s[24];
        std::snprintf(p, sizeof p, "%016llx", static_cast<unsigned long long>(primary.configHash));
        std::snprintf(s, sizeof s, "%016llx", static_cast<unsigned long long>(standby.configHash));
        return differ("configuration hash", p, s);
    }
    if (primaryTerm < standbyTerm)
        return differ("term", num(primaryTerm), num(standbyTerm)) +
               ": a newer primary was promoted, stop this one";
    if (primaryTerm > standbyTerm)
        return differ("term", num(primaryTerm), num(standbyTerm)) +
               ": copy the primary's journal and term file";
    return {};
}

ReplicationIdentity identityOf(const repl::Hello& h) {
    return {h.clusterId, h.nodeId, h.configHash, h.journalFormat};
}

repl::Hello helloOf(const ReplicationIdentity& id, uint64_t term, LogPosition last,
                    uint32_t digest) {
    repl::Hello h;
    h.clusterId = id.clusterId;
    h.nodeId = id.nodeId;
    h.configHash = id.configHash;
    h.journalFormat = id.journalFormat;
    h.term = term;
    h.last = last;
    h.lastDigest = digest;
    return h;
}

bool validIdentity(const ReplicationIdentity& id, std::string& err) {
    for (const auto& [what, value] : {std::pair{"cluster id", &id.clusterId},
                                      std::pair{"node id", &id.nodeId}}) {
        if (value->empty() || value->size() > repl::kMaxIdBytes || !repl::printable(*value)) {
            err = std::string("replication: the ") + what + " must be 1 to " +
                  num(repl::kMaxIdBytes) + " printable ASCII characters";
            return false;
        }
    }
    return true;
}

// What both ends keep for status() and the log.
class LinkState {
public:
    explicit LinkState(ReplicationStatus::Role role) { s_.role = role; }

    // Under `mu`:
    std::mutex              mu;
    std::condition_variable changed;   // connected, acked or stopping
    ReplicationStatus       s_;
    Clock::time_point       lastAck_{};
    bool                    everAcked_{false};
    bool                    stopping{false};

    void connected(const std::string& peer, uint64_t acked, uint64_t shipped) {
        {
            std::lock_guard<std::mutex> lock(mu);
            s_.peer = peer;
            s_.connected = true;
            s_.ackedIndex = acked;
            s_.shippedIndex = shipped;
            s_.lastRefusal.clear();
            lastAck_ = Clock::now();
            everAcked_ = true;
            changed.notify_all();
        }
        std::fprintf(stderr, "[Replication] %s: connected to %s, at record %llu.\n", name(),
                     peer.c_str(), static_cast<unsigned long long>(acked));
        obSink().log(obEvent("replication.connected")
                         .kv("role", std::string(name()))
                         .kv("peer", peer)
                         .kv("index", static_cast<unsigned long long>(acked)));
    }

    void acked(uint64_t index) {
        std::lock_guard<std::mutex> lock(mu);
        s_.ackedIndex = index;
        lastAck_ = Clock::now();
        changed.notify_all();
    }

    void shipped(uint64_t index) {
        std::lock_guard<std::mutex> lock(mu);
        s_.shippedIndex = index;
    }

    void disconnected(const std::string& why) {
        std::string peer;
        {
            std::lock_guard<std::mutex> lock(mu);
            if (!s_.connected) return;
            s_.connected = false;
            peer = s_.peer;
            changed.notify_all();
        }
        std::fprintf(stderr, "[Replication] %s: lost %s: %s.\n", name(), peer.c_str(), why.c_str());
        obSink().log(obEvent("replication.disconnected", LogSeverity::Warn)
                         .kv("role", std::string(name()))
                         .kv("peer", peer)
                         .kv("reason", why));
    }

    // Logged when it is not what the last attempt was refused for: a standby
    // retries every couple of seconds until someone acts.
    void refused(const std::string& why, bool higherTerm = false) {
        {
            std::lock_guard<std::mutex> lock(mu);
            if (higherTerm) s_.higherTermSeen = true;
            if (s_.lastRefusal == why) return;
            s_.lastRefusal = why;
        }
        std::fprintf(stderr, "[Replication] %s: REFUSED: %s\n", name(), why.c_str());
        obSink().log(obEvent("replication.refused", LogSeverity::Error)
                         .kv("role", std::string(name()))
                         .kv("reason", why));
    }

    ReplicationStatus snapshot() {
        std::lock_guard<std::mutex> lock(mu);
        ReplicationStatus out = s_;
        if (everAcked_)
            out.secondsSinceAck = std::chrono::duration<double>(Clock::now() - lastAck_).count();
        return out;
    }

private:
    const char* name() const {
        return s_.role == ReplicationStatus::Role::Primary ? "primary" : "standby";
    }
};

}  // namespace

// ── The primary ─────────────────────────────────────────────────────────────

struct ReplicationShipper::Impl {
    Journal&                  journal;
    ReplicationIdentity       self;
    ReplicationShipperOptions options;
    std::atomic<uint64_t>     configHash;
    LinkState                 link{ReplicationStatus::Role::Primary};
    StopSignal                stop;
    std::thread               thread;
    JournalTail               tail;      // the thread's
    uint64_t                  term{0};   // fixed while started
    int                       listenFd{-1};
    uint16_t                  port{0};

    Impl(Journal& j, ReplicationIdentity id, ReplicationShipperOptions o)
        : journal(j), self(std::move(id)), options(std::move(o)), configHash(self.configHash),
          tail(j.path()) {}

    bool listen(std::string& err) {
        const auto fail = [&](const std::string& what) {
            err = "replication: " + what + " " + options.bindAddress + ":" + num(options.port) +
                  (errno != 0 ? std::string(": ") + std::strerror(errno) : std::string());
            if (listenFd >= 0) ::close(listenFd);
            listenFd = -1;
            return false;
        };
        errno = 0;
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(options.port);
        if (::inet_pton(AF_INET, options.bindAddress.c_str(), &addr.sin_addr) != 1)
            return fail("not an IPv4 address to bind:");
        listenFd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listenFd < 0) return fail("no socket for");
        const int one = 1;
        ::setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        sockaddr_in bound{};
        socklen_t len = sizeof bound;
        if (::bind(listenFd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 ||
            ::listen(listenFd, 4) != 0 ||
            ::getsockname(listenFd, reinterpret_cast<sockaddr*>(&bound), &len) != 0)
            return fail("cannot listen on");
        ::fcntl(listenFd, F_SETFL, ::fcntl(listenFd, F_GETFL, 0) | O_NONBLOCK);
        port = ntohs(bound.sin_port);
        return true;
    }

    // What an earlier process wrote was read back at open and may still be
    // only in the page cache (Journal::durableIndex).
    bool syncOpenedFile(std::string& err) {
        const int fd = ::open(journal.path().c_str(), O_RDWR);
        if (fd < 0 && errno == ENOENT) return true;
        const bool ok = fd >= 0 && Journal::syncFd(fd);
        if (!ok) err = "replication: cannot sync " + journal.path() + ": " + std::strerror(errno);
        if (fd >= 0) ::close(fd);
        return ok;
    }

    void run() {
        while (!stop.raised()) {
            pollfd p[2] = {{listenFd, POLLIN, 0}, {stop.fd(), POLLIN, 0}};
            ::poll(p, 2, -1);
            if (stop.raised()) return;
            const int fd = ::accept(listenFd, nullptr, nullptr);
            if (fd < 0) {
                if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR &&
                    errno != ECONNABORTED)
                    stop.waitFor(kStalledPoll);   // out of descriptors, say: do not spin
                continue;
            }
            // One standby. Another waits in the listen queue until this one goes.
            Conn conn(fd, stop);
            serve(conn);
            tail.close();
        }
    }

    void serve(Conn& conn) {
        std::string why;
        const auto frame = conn.await(options.peerTimeout, why);
        repl::Hello hello;
        if (!frame) return link.refused("no handshake: " + why);
        if (frame->type != repl::FrameType::Hello || !repl::decode(frame->payload, hello))
            return link.refused("no handshake: the first frame is not a Hello");
        why = refusalOf(hello);
        if (!why.empty()) {
            link.refused(why, hello.term > term);
            return conn.refuse(term, why);
        }
        conn.queue(repl::encode(repl::FrameType::Welcome,
                                helloOf(identity(), term, {journal.durableIndex(), 0}, 0)));
        link.connected(hello.nodeId, hello.last.index, hello.last.index);
        ship(conn, hello.last, why);
        link.disconnected(why);
    }

    ReplicationIdentity identity() const {
        ReplicationIdentity id = self;
        id.configHash = configHash.load();
        return id;
    }

    // Why this standby may not follow; "" when its journal is a prefix of ours,
    // as far as its last record can tell.
    std::string refusalOf(const repl::Hello& hello) {
        std::string why = mismatch(identity(), term, identityOf(hello), hello.term);
        if (!why.empty()) return why;
        if (hello.recordBytes != sizeof(JournalEntry))
            return "journal record size differs: primary " + num(sizeof(JournalEntry)) +
                   ", standby " + num(hello.recordBytes);
        const uint64_t durable = journal.durableIndex();
        const LogPosition theirs = hello.last;
        if (theirs.index > durable)
            return "the standby holds records the primary does not: primary's last is " +
                   num(durable) + ", standby's " + num(theirs.index);
        uint64_t ourTerm = 0;
        uint32_t ourDigest = 0;
        switch (tail.at(theirs.index, ourTerm, ourDigest, why)) {
        case JournalTail::Got::Unreadable: return why;
        case JournalTail::Got::Behind:     return needsCopy(theirs.index);
        case JournalTail::Got::Ok:         break;
        }
        if (ourTerm != theirs.term)
            return "record " + num(theirs.index) + " differs: primary's is of term " +
                   num(ourTerm) + ", standby's of term " + num(theirs.term);
        if (ourDigest != 0 && hello.lastDigest != 0 && ourDigest != hello.lastDigest) {
            char both[64];
            std::snprintf(both, sizeof both, "primary's digest is %08x, standby's %08x",
                          ourDigest, hello.lastDigest);
            return "record " + num(theirs.index) + " differs: " + both;
        }
        return {};
    }

    std::string needsCopy(uint64_t theirs) const {
        return "a copy of the primary's journal is needed: a checkpoint dropped the records the "
               "standby lacks; primary's journal continues from " + num(tail.covered().index) +
               ", standby's last is " + num(theirs);
    }

    void ship(Conn& conn, LogPosition sent, std::string& why) {
        const milliseconds heartbeat = std::min(milliseconds(1000), options.peerTimeout / 4);
        LogPosition queued = sent;   // `sent` once the socket has taken the frame
        uint64_t acked = sent.index;
        auto lastBatch = Clock::now();
        std::vector<JournalEntry> records;
        repl::Frame frame;
        while (!stop.raised()) {
            const bool open = conn.pull();
            for (;;) {
                const Next got = conn.next(frame, why);
                if (got == Next::NeedMore) break;
                if (got == Next::Bad || !takeReply(frame, queued.index, acked, why)) return;
            }
            if (!open) {
                why = "the standby closed the connection";
                return;
            }

            // Every time round, stalled or not: a replaced file held open keeps
            // its disk space, and nothing the standby still needs is in it that
            // a checkpoint did not wait for, or give up on.
            tail.dropIfReplaced();
            const uint64_t durable = journal.durableIndex();
            if (conn.idle()) {
                if (queued.index < durable) {
                    const auto got = tail.read(queued.index + 1, durable, repl::kMaxBatchRecords,
                                               records, why);
                    if (got != JournalTail::Got::Ok) {
                        if (got == JournalTail::Got::Behind) why = needsCopy(queued.index);
                        link.refused(why);
                        return conn.refuse(term, why);
                    }
                    const LogPosition end{records.back().logIndex, records.back().term};
                    conn.queue(repl::encode(repl::Batch{term, queued, durable, std::move(records)}));
                    records.clear();
                    queued = end;
                    lastBatch = Clock::now();
                } else if (Clock::now() - lastBatch >= heartbeat) {
                    conn.queue(repl::encode(repl::Batch{term, queued, durable, {}}));
                    lastBatch = Clock::now();
                }
            }
            if (!conn.push()) {
                why = std::string("sending: ") + std::strerror(errno);
                return;
            }
            if (conn.idle() && sent.index != queued.index) {
                sent = queued;
                link.shipped(sent.index);
            }
            if (conn.silence() > options.peerTimeout) {
                why = "the standby said nothing for " +
                      num(static_cast<uint64_t>(options.peerTimeout.count())) + " ms";
                return;
            }
            conn.wait(!conn.idle() ? kStalledPoll
                      : queued.index < journal.durableIndex() ? milliseconds(0) : kIdlePoll);
        }
        why = "stopped";
    }

    // An Ack, or the standby's refusal. False ends the connection.
    bool takeReply(const repl::Frame& frame, uint64_t shippedTo, uint64_t& acked,
                   std::string& why) {
        repl::Ack ack;
        repl::Refuse refusal;
        if (frame.type == repl::FrameType::Refuse && repl::decode(frame.payload, refusal)) {
            why = "the standby refused: " + refusal.reason;
            link.refused(why, refusal.term > term);
            return false;
        }
        if (frame.type != repl::FrameType::Ack || !repl::decode(frame.payload, ack) ||
            ack.term != term || ack.index < acked || ack.index > shippedTo) {
            why = "the standby sent an acknowledgement that cannot be: sent through " +
                  num(shippedTo) + ", acknowledged through " + num(acked);
            return false;
        }
        acked = ack.index;
        link.acked(acked);
        return true;
    }

    // The journal's rewrite gate, on the checkpoint's thread, no lock held.
    bool mayDrop(uint64_t index) {
        if (options.syncJournal) options.syncJournal();
        const auto deadline = Clock::now() + options.checkpointWait;
        std::unique_lock<std::mutex> lock(link.mu);
        const auto needed = [&] {
            return link.s_.connected && !link.stopping && link.s_.ackedIndex < index;
        };
        const auto tooLarge = [&] { return journal.bytesOnDisk() >= options.checkpointHoldBytes; };
        while (needed() && !tooLarge() && Clock::now() < deadline)
            link.changed.wait_for(lock, kStalledPoll);
        const bool behind = link.s_.ackedIndex < index && !link.s_.peer.empty();
        const bool hold = needed() && !tooLarge();
        const uint64_t acked = link.s_.ackedIndex;
        lock.unlock();
        if (!behind) return true;
        obSink().log(obEvent(hold ? "replication.checkpoint_held"
                                  : "replication.checkpoint_past_standby", LogSeverity::Warn)
                         .kv("checkpoint", static_cast<unsigned long long>(index))
                         .kv("acked", static_cast<unsigned long long>(acked)));
        std::fprintf(stderr,
                     hold ? "[Replication] primary: a checkpoint at record %llu waits: the standby "
                            "has %llu.\n"
                          : "[Replication] primary: a checkpoint drops the records through %llu and "
                            "the standby has %llu: it will need a copy of the journal.\n",
                     static_cast<unsigned long long>(index), static_cast<unsigned long long>(acked));
        return !hold;
    }
};

ReplicationShipper::ReplicationShipper(Journal& journal, ReplicationIdentity self,
                                       ReplicationShipperOptions options)
    : impl_(std::make_unique<Impl>(journal, std::move(self), std::move(options))) {}

ReplicationShipper::~ReplicationShipper() { stop(); }

bool ReplicationShipper::start(std::string& err) {
    Impl& i = *impl_;
    if (i.thread.joinable()) {
        err = "replication: already started";
        return false;
    }
    if (!validIdentity(i.self, err) || !i.syncOpenedFile(err) || !i.listen(err)) return false;
    if (!i.stop.open()) {
        err = std::string("replication: no pipe: ") + std::strerror(errno);
        ::close(i.listenFd);
        i.listenFd = -1;
        return false;
    }
    i.term = i.journal.term();
    {
        std::lock_guard<std::mutex> lock(i.link.mu);
        i.link.stopping = false;
        i.link.s_.term = i.term;
    }
    i.journal.setRewriteGate([&i](uint64_t index) { return i.mayDrop(index); });
    i.thread = std::thread([&i] { i.run(); });
    return true;
}

void ReplicationShipper::stop() {
    Impl& i = *impl_;
    if (!i.thread.joinable()) return;
    {
        std::lock_guard<std::mutex> lock(i.link.mu);
        i.link.stopping = true;
        i.link.changed.notify_all();
    }
    i.stop.raise();
    i.thread.join();
    i.journal.setRewriteGate(nullptr);
    ::close(i.listenFd);
    i.listenFd = -1;
}

uint16_t ReplicationShipper::boundPort() const { return impl_->port; }
void ReplicationShipper::setConfigHash(uint64_t hash) { impl_->configHash.store(hash); }

ReplicationStatus ReplicationShipper::status() const {
    // Read first: an ack for a record made durable meanwhile must not make the
    // lag negative.
    ReplicationStatus s = impl_->link.snapshot();
    const uint64_t durable = impl_->journal.durableIndex();
    s.lagRecords = durable > s.ackedIndex ? durable - s.ackedIndex : 0;
    s.lagBytes = s.lagRecords * sizeof(JournalEntry);
    return s;
}

// ── The standby ─────────────────────────────────────────────────────────────

struct ReplicationReceiver::Impl {
    ReplicationSink&           sink;
    ReplicationIdentity        self;
    ReplicationReceiverOptions options;
    LinkState                  link{ReplicationStatus::Role::Standby};
    StopSignal                 stop;
    std::thread                thread;

    Impl(ReplicationSink& s, ReplicationIdentity id, ReplicationReceiverOptions o)
        : sink(s), self(std::move(id)), options(std::move(o)) {}

    void run() {
        milliseconds backoff = options.minBackoff;
        while (!stop.raised()) {
            const int fd = connect();
            if (fd >= 0) {
                Conn conn(fd, stop);
                if (follow(conn)) backoff = options.minBackoff;
            }
            if (stop.waitFor(backoff)) return;
            backoff = std::min(backoff * 2, options.maxBackoff);
        }
    }

    int connect() {
        // ponytail: getaddrinfo blocks, and stop() with it, for as long as a
        // resolver takes to give up; name the primary by address to avoid it.
        addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo* found = nullptr;
        if (::getaddrinfo(options.host.c_str(), num(options.port).c_str(), &hints, &found) != 0 ||
            !found)
            return -1;
        int fd = ::socket(found->ai_family, found->ai_socktype, found->ai_protocol);
        bool ok = fd >= 0;
        if (ok) {
            ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
            ok = ::connect(fd, found->ai_addr, found->ai_addrlen) == 0;
            if (!ok && errno == EINPROGRESS) {
                pollfd p[2] = {{fd, POLLOUT, 0}, {stop.fd(), POLLIN, 0}};
                ::poll(p, 2, static_cast<int>(options.peerTimeout.count()));
                int failed = ETIMEDOUT;
                socklen_t len = sizeof failed;
                ok = !stop.raised() && (p[0].revents & POLLOUT) &&
                     ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &failed, &len) == 0 && failed == 0;
            }
        }
        ::freeaddrinfo(found);
        if (!ok && fd >= 0) ::close(fd);
        return ok ? fd : -1;
    }

    // True when something was taken from the primary (its heartbeats count).
    // A handshake alone is not enough to reconnect at once: a sink that takes
    // nothing would have the two ends shaking hands as fast as they can.
    bool follow(Conn& conn) {
        const uint64_t term = sink.term();
        const LogPosition last = sink.last();
        std::string why;
        conn.queue(repl::encode(repl::FrameType::Hello, helloOf(self, term, last, sink.lastDigest())));
        const auto frame = conn.await(options.peerTimeout, why);
        if (!frame) {
            if (!stop.raised()) link.refused("no handshake: " + why);
            return false;
        }
        repl::Refuse refusal;
        if (frame->type == repl::FrameType::Refuse && repl::decode(frame->payload, refusal)) {
            link.refused("the primary refused: " + refusal.reason);
            return false;
        }
        repl::Hello primary;
        if (frame->type != repl::FrameType::Welcome || !repl::decode(frame->payload, primary)) {
            link.refused("no handshake: the first frame is not a Welcome");
            return false;
        }
        why = mismatch(identityOf(primary), primary.term, self, term);
        if (!why.empty()) {
            link.refused(why);
            conn.refuse(term, why);
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(link.mu);
            link.s_.term = term;
        }
        link.connected(primary.nodeId, last.index, std::max(primary.last.index, last.index));
        bool tookAny = false;
        take(conn, term, last, tookAny, why);
        link.disconnected(why);
        return tookAny;
    }

    void take(Conn& conn, const uint64_t term, LogPosition at, bool& tookAny, std::string& why) {
        std::vector<JournalEntry> records;
        repl::Frame frame;
        bool canAnswer = true;
        while (!stop.raised()) {
            const bool open = conn.pull();
            // Everything that has arrived goes to the sink in one piece, for one
            // sync: one per frame would fall behind a primary that sends a
            // record at a time.
            records.clear();
            bool heard = false;
            uint64_t durableThere = 0;
            while (records.size() < kMaxAppend) {
                const Next got = conn.next(frame, why);
                if (got == Next::NeedMore) break;
                if (got == Next::Bad) return refuse(conn, why);
                repl::Batch batch;
                repl::Refuse refusal;
                if (frame.type == repl::FrameType::Refuse && repl::decode(frame.payload, refusal)) {
                    why = "the primary refused: " + refusal.reason;
                    return link.refused(why);
                }
                if (frame.type != repl::FrameType::Batch || !repl::decode(frame.payload, batch))
                    return refuse(conn, why = "a frame that is not a batch of records");
                if (batch.term != term)
                    return refuse(conn, why = "the stream changed term: primary " +
                                              num(batch.term) + ", standby " + num(term));
                if (batch.previous.index != at.index || batch.previous.term != at.term)
                    return refuse(conn, why = "a batch does not follow the last record: primary " +
                                              num(batch.previous.index) + " of term " +
                                              num(batch.previous.term) + ", standby " +
                                              num(at.index) + " of term " + num(at.term));
                if (!Journal::continuesLog(at, term, batch.records, why)) return refuse(conn, why);
                records.insert(records.end(), batch.records.begin(), batch.records.end());
                durableThere = batch.durableIndex;
                heard = true;
            }
            if (heard) {
                // Now, not at the handshake: this node may have been promoted
                // since, and then takes nothing from the term before (§5.3).
                if (const uint64_t now = sink.term(); now != term)
                    return refuse(conn, why = "term differs: primary " + num(term) + ", standby " +
                                              num(now) + ": a newer primary was promoted, stop this one");
                if (!records.empty() && !sink.append(records, why))
                    return refuse(conn, why = "the standby did not take the records: " + why);
                tookAny = true;
                link.shipped(std::max(durableThere, at.index));
                link.acked(at.index);
                if (canAnswer) conn.queue(repl::encode(repl::Ack{term, at.index}));
            }
            canAnswer = canAnswer && conn.push();
            if (heard) continue;
            // Only once nothing it sent is left unread: what a dying primary
            // got onto the wire is not lost, whether or not it can be answered.
            if (!open || !canAnswer) {
                why = "the primary closed the connection";
                return;
            }
            if (conn.silence() > options.peerTimeout) {
                why = "the primary said nothing for " +
                      num(static_cast<uint64_t>(options.peerTimeout.count())) + " ms";
                return;
            }
            conn.wait(kStalledPoll);
        }
        why = "stopped";
    }

    void refuse(Conn& conn, const std::string& why) {
        link.refused(why);
        conn.refuse(sink.term(), why);
    }
};

ReplicationReceiver::ReplicationReceiver(ReplicationSink& sink, ReplicationIdentity self,
                                         ReplicationReceiverOptions options)
    : impl_(std::make_unique<Impl>(sink, std::move(self), std::move(options))) {}

ReplicationReceiver::~ReplicationReceiver() { stop(); }

bool ReplicationReceiver::start(std::string& err) {
    Impl& i = *impl_;
    if (i.thread.joinable()) {
        err = "replication: already started";
        return false;
    }
    if (!validIdentity(i.self, err)) return false;
    if (i.options.host.empty() || i.options.port == 0) {
        err = "replication: no primary to connect to";
        return false;
    }
    if (!i.stop.open()) {
        err = std::string("replication: no pipe: ") + std::strerror(errno);
        return false;
    }
    i.thread = std::thread([&i] { i.run(); });
    return true;
}

void ReplicationReceiver::stop() {
    Impl& i = *impl_;
    if (!i.thread.joinable()) return;
    i.stop.raise();
    i.thread.join();
}

ReplicationStatus ReplicationReceiver::status() const {
    ReplicationStatus s = impl_->link.snapshot();
    s.lagRecords = s.shippedIndex > s.ackedIndex ? s.shippedIndex - s.ackedIndex : 0;
    s.lagBytes = s.lagRecords * sizeof(JournalEntry);
    return s;
}

}  // namespace OrderMatcher

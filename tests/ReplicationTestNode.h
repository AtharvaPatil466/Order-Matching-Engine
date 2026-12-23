#pragma once
// A standby's sink over a real journal and term file, a proxy that cuts the
// link where a test says, and a peer that speaks the protocol by hand: for the
// replication link's tests.

#include "Journal.h"
#include "ReplicationLink.h"
#include "ReplicationWire.h"
#include "TempPath.h"
#include "TermStore.h"

#include <arpa/inet.h>
#include <atomic>
#include <cassert>
#include <csignal>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <optional>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace repltest {

using namespace OrderMatcher;

inline std::string freshPath(const std::string& name) {
    const std::string path = uniqueTempPath("repl_" + name + ".wal");
    for (const char* suffix : {"", ".term", ".tmp", ".torn"}) std::remove((path + suffix).c_str());
    return path;
}

inline void removeJournal(const std::string& path) {
    for (const char* suffix : {"", ".term", ".tmp", ".torn"}) std::remove((path + suffix).c_str());
}

// Wait for the work, however slow the build; ctest's TIMEOUT is the limit.
inline void until(const std::function<bool()>& done) {
    while (!done()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

inline ReplicationIdentity node(const char* id) { return {"venue-test", id, 0xC0FFEE, 4}; }

inline ReplicationReceiverOptions to(uint16_t port) {
    ReplicationReceiverOptions o;
    o.port = port;
    o.minBackoff = std::chrono::milliseconds(1);
    o.maxBackoff = std::chrono::milliseconds(20);
    return o;
}

// The record as it is everywhere: without its position in one file.
inline bool sameRecord(JournalEntry a, JournalEntry b) {
    a.sequenceNumber = b.sequenceNumber = 0;
    a.checksum = b.checksum = 0;
    return std::memcmp(&a, &b, sizeof a) == 0;
}

// The log's records in a journal file, without a checkpoint's own.
inline std::vector<JournalEntry> logOf(const std::string& path) {
    Journal j(path);
    assert(!j.recoveryFailed());
    auto all = j.readAll(true, true);
    std::erase_if(all, [](const JournalEntry& e) { return e.logIndex == 0; });
    return all;
}

inline void addOrder(Journal& j, uint64_t id, Quantity qty = 10) {
    j.logAddOrder(id, 7, 1, Side::Buy, 10000, qty, OrderType::Limit);
}

inline void image(Journal& snap) {
    for (uint64_t i = 1; i <= 3; ++i)
        snap.logSnapshot(i, 7, 1, Side::Buy, 10000, 10, OrderType::Limit);
}

// A standby without its books: the journal, the durable term, and what was
// handed over. `primary`, when set, is held to invariant 2 at every append.
class JournalSink : public ReplicationSink {
public:
    explicit JournalSink(const std::string& path, uint64_t term = 1,
                         const Journal* primary = nullptr)
        : journal_(path), terms_(path + ".term"), primary_(primary) {
        std::string err;
        assert(!journal_.recoveryFailed() && terms_.load(err));
        if (terms_.term() == 0) assert(terms_.advanceTo(term, err));
        term_ = terms_.term();
        assert(journal_.setTerm(term_));
        last_ = journal_.lastIndex();
    }

    LogPosition last() override { return journal_.lastPosition(); }
    uint64_t term() override { return term_; }
    uint32_t lastDigest() override { return journal_.lastDigest(); }
    bool append(std::span<const JournalEntry> entries, std::string& err) override {
        {
            std::unique_lock<std::mutex> lock(mu_);
            ++waiting_;
            moved_.notify_all();
            moved_.wait(lock, [this] { return !held_; });
            --waiting_;
        }
        assert(!entries.empty() && entries.front().logIndex == last_ + 1 && "a gap or a repeat");
        if (primary_ && entries.back().logIndex > primary_->durableIndex()) {
            std::printf("record %llu shipped, durable is %llu\n",
                        (unsigned long long)entries.back().logIndex,
                        (unsigned long long)primary_->durableIndex());
            assert(false && "a record was shipped before it was durable on the primary");
        }
        const bool took = journal_.appendReplicated(entries, err);
        last_ = journal_.lastIndex();   // a disk may take some of them
        assert(journal_.durableIndex() == last_ && journal_.pendingEntries() == 0);
        if (!took) return false;
        assert(last_ == entries.back().logIndex);
        ++appends_;
        return true;
    }

    // What promote() does to the term: durable, then used.
    void raiseTerm(uint64_t to) {
        std::string err;
        assert(terms_.advanceTo(to, err));
        term_ = to;
    }

    void hold() { set(true); }
    void release() { set(false); }
    void awaitHeld() {
        std::unique_lock<std::mutex> lock(mu_);
        moved_.wait(lock, [this] { return waiting_ > 0; });
    }

    uint64_t lastIndex() const { return last_; }   // any thread
    uint64_t appends() const { return appends_; }

private:
    void set(bool held) {
        std::lock_guard<std::mutex> lock(mu_);
        held_ = held;
        moved_.notify_all();
    }

    Journal journal_;
    TermStore terms_;
    const Journal* primary_;
    std::atomic<uint64_t> term_{0}, last_{0}, appends_{0};
    std::mutex mu_;
    std::condition_variable moved_;
    bool held_{false};
    int waiting_{0};
};

inline int listenOn(uint16_t& port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof addr;
    const bool ok = fd >= 0 && ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0 &&
                    ::listen(fd, 8) == 0 &&
                    ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0;
    assert(ok);
    (void)ok;
    port = ntohs(addr.sin_port);
    return fd;
}

inline int dial(uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    if (fd >= 0 && ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0) return fd;
    if (fd >= 0) ::close(fd);
    return -1;
}

inline bool sendAll(int fd, const uint8_t* p, size_t n) {
    while (n > 0) {
#ifdef MSG_NOSIGNAL
        const ssize_t w = ::send(fd, p, n, MSG_NOSIGNAL);
#else
        const ssize_t w = ::send(fd, p, n, 0);
#endif
        if (w <= 0) return false;
        p += w;
        n -= static_cast<size_t>(w);
    }
    return true;
}

// Forwards one connection at a time and cuts the FIRST once `down` bytes have
// gone to the standby or `up` to the primary. Counts what passed.
class CuttingProxy {
public:
    static constexpr size_t kNoLimit = SIZE_MAX;
    CuttingProxy(uint16_t primary, size_t down, size_t up) : primary_(primary), down_(down), up_(up) {
        listen_ = listenOn(port_);
        thread_ = std::thread([this] { run(); });
    }
    ~CuttingProxy() {
        stop_ = true;
        thread_.join();
        ::close(listen_);
    }
    uint16_t port() const { return port_; }
    bool cut() const { return cut_; }
    size_t downBytes() const { return downSeen_; }
    size_t upBytes() const { return upSeen_; }

private:
    void run() {
        while (!stop_) {
            pollfd p{listen_, POLLIN, 0};
            if (::poll(&p, 1, 20) <= 0) continue;
            const int standby = ::accept(listen_, nullptr, nullptr);
            const int primary = dial(primary_);
            if (standby >= 0 && primary >= 0) forward(standby, primary);
            if (standby >= 0) ::close(standby);
            if (primary >= 0) ::close(primary);
            first_ = false;
        }
    }
    void forward(int standby, int primary) {
        size_t down = first_ ? down_ : kNoLimit, up = first_ ? up_ : kNoLimit;
        while (!stop_) {
            pollfd p[2] = {{standby, POLLIN, 0}, {primary, POLLIN, 0}};
            if (::poll(p, 2, 20) <= 0) continue;
            if (p[1].revents && !move(primary, standby, down, downSeen_)) return;
            if (p[0].revents && !move(standby, primary, up, upSeen_)) return;
        }
    }
    bool move(int from, int to, size_t& left, std::atomic<size_t>& seen) {
        uint8_t buf[4096];
        const ssize_t n = ::recv(from, buf, sizeof buf, 0);
        if (n <= 0) return false;
        const size_t pass = std::min(static_cast<size_t>(n), left);
        if (!sendAll(to, buf, pass)) return false;
        seen += pass;
        if (left != kNoLimit) left -= pass;
        if (left == 0) cut_ = true;
        return left != 0;
    }

    uint16_t primary_, port_{0};
    size_t down_, up_;
    int listen_{-1};
    bool first_{true};
    std::atomic<bool> stop_{false}, cut_{false};
    std::atomic<size_t> downSeen_{0}, upSeen_{0};
    std::thread thread_;
};

// The protocol by hand, blocking.
class RawPeer {
public:
    explicit RawPeer(int fd) : fd_(fd) {
        assert(fd_ >= 0);
        const int one = 1;
        ::setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);   // sent is on its way
#ifdef SO_NOSIGPIPE
        ::setsockopt(fd_, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    }
    ~RawPeer() { ::close(fd_); }
    RawPeer(const RawPeer&) = delete;
    RawPeer& operator=(const RawPeer&) = delete;

    void send(const std::vector<uint8_t>& bytes) { (void)sendAll(fd_, bytes.data(), bytes.size()); }
    void finish() { ::shutdown(fd_, SHUT_WR); }
    // Closing resets the connection, as a killed process with unread input does.
    void resetOnClose() {
        const linger now{1, 0};
        ::setsockopt(fd_, SOL_SOCKET, SO_LINGER, &now, sizeof now);
    }
    // The next frame; nullopt once the other end has closed.
    std::optional<repl::Frame> receive() {
        repl::Frame f;
        std::string err;
        for (;;) {
            const auto got = in_.next(f, err);
            if (got == repl::FrameReader::Next::Ok) return f;
            assert(got != repl::FrameReader::Next::Bad);
            uint8_t buf[4096];
            const ssize_t n = ::recv(fd_, buf, sizeof buf, 0);
            if (n <= 0) return std::nullopt;
            in_.feed(buf, static_cast<size_t>(n));
        }
    }

private:
    int fd_;
    repl::FrameReader in_;
};

inline repl::Hello hello(const ReplicationIdentity& id, uint64_t term = 1, LogPosition last = {}) {
    repl::Hello h;
    h.clusterId = id.clusterId;
    h.nodeId = id.nodeId;
    h.configHash = id.configHash;
    h.journalFormat = id.journalFormat;
    h.term = term;
    h.last = last;
    return h;
}

}  // namespace repltest

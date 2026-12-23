#pragma once
// ReplicationConn — the socket under both kinds of replication (Replication.cpp,
// ReplicationQuorum.cpp): one connection's frames, a signal that ends every
// wait, and the handshake's comparisons. Internal to those two files.

#include "Journal.h"
#include "ReplicationLink.h"
#include "ReplicationWire.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <vector>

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

namespace OrderMatcher::repl {

using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;
using Next = FrameReader::Next;

// Unparsed input kept per connection before reading stops: a few full batches.
inline constexpr size_t kMaxBuffered = 1u << 20;
// How long an end that said its last waits for the other to read why.
inline constexpr milliseconds kGoodbye{1000};
inline constexpr milliseconds kStalledPoll{100};

inline std::string num(uint64_t v) { return std::to_string(v); }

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

    // Until there is something to read, here or in `alsoFd`, room for what is
    // queued, or `d` is over.
    void wait(milliseconds d, int alsoFd = -1) const {
        pollfd p[3] = {{fd_, static_cast<short>(POLLIN | (idle() ? 0 : POLLOUT)), 0},
                       {stop_.fd(), POLLIN, 0}, {alsoFd, POLLIN, 0}};
        ::poll(p, 3, static_cast<int>(d.count()));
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
        lastWords(repl::encode(repl::Refuse{term, reason}));
    }
    void lastWords(std::vector<uint8_t> frame) {
        queue(std::move(frame));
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

inline std::string differ(const char* what, const std::string& p, const std::string& s) {
    return std::string(what) + " differs: primary " + p + ", standby " + s;
}

// Why these two may not replicate, naming both values, their
// terms aside; "" when they may.
inline std::string mismatch(const ReplicationIdentity& primary, const ReplicationIdentity& standby) {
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
    return {};
}

inline ReplicationIdentity identityOf(const repl::Hello& h) {
    return {h.clusterId, h.nodeId, h.configHash, h.journalFormat};
}

inline repl::Hello helloOf(const ReplicationIdentity& id, uint64_t term, LogPosition last,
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

inline bool validIdentity(const ReplicationIdentity& id, std::string& err) {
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

// Listens on address:port (0: any, and `port` says which). -1 with `err`.
inline int listenOn(const std::string& address, uint16_t& port, std::string& err) {
    int listenFd = -1;
    const auto fail = [&](const std::string& what) {
        err = "replication: " + what + " " + address + ":" + num(port) +
              (errno != 0 ? std::string(": ") + std::strerror(errno) : std::string());
        if (listenFd >= 0) ::close(listenFd);
        return -1;
    };
    errno = 0;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (::inet_pton(AF_INET, address.c_str(), &addr.sin_addr) != 1)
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
    return listenFd;
}

// What an earlier process wrote was read back at open and may still be
// only in the page cache (Journal::durableIndex).
inline bool syncOpenedFile(const Journal& journal, std::string& err) {
    const int fd = ::open(journal.path().c_str(), O_RDWR);
    if (fd < 0 && errno == ENOENT) return true;
    const bool ok = fd >= 0 && Journal::syncFd(fd);
    if (!ok) err = "replication: cannot sync " + journal.path() + ": " + std::strerror(errno);
    if (fd >= 0) ::close(fd);
    return ok;
}

// A connected socket, or -1.
inline int dial(const std::string& host, uint16_t port, milliseconds limit, const StopSignal& stop) {
    // ponytail: getaddrinfo blocks, and stop() with it, for as long as a
    // resolver takes to give up; name the primary by address to avoid it.
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* found = nullptr;
    if (::getaddrinfo(host.c_str(), num(port).c_str(), &hints, &found) != 0 ||
        !found)
        return -1;
    int fd = ::socket(found->ai_family, found->ai_socktype, found->ai_protocol);
    bool ok = fd >= 0;
    if (ok) {
        ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
        ok = ::connect(fd, found->ai_addr, found->ai_addrlen) == 0;
        if (!ok && errno == EINPROGRESS) {
            pollfd p[2] = {{fd, POLLOUT, 0}, {stop.fd(), POLLIN, 0}};
            ::poll(p, 2, static_cast<int>(limit.count()));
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

}  // namespace OrderMatcher::repl

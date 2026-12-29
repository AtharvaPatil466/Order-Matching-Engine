#pragma once

// ItchSnapshotService — a late joiner gets the book (GLIMPSE-style). A
// subscriber connects over TCP and logs in with SoupBinTCP (a blank session or
// the feed's own; another is refused 'J' 'S'). The service then copies the
// feed's ItchBookMirror and sends it, every message as SoupBinTCP Sequenced
// Data:
//   'S' 'O'   start of messages (stock locate 0): clear every book
//   per stock locate, ascending: its last 'R', its last 'H', then an 'A' per
//             resting order in time priority (the order's current shares)
//   'G'       End of Snapshot: 'G' and then 20 ASCII digits, zero-padded —
//             the sequence number of the first live message the snapshot does
//             NOT contain
// then SoupBinTCP End of Session ('Z'), and closes. A subscriber applies the
// snapshot, then every live message numbered at or above the 'G' number
// (buffered meanwhile; lower numbers are already in the snapshot) and holds
// exactly the book of a subscriber that saw every message. An order executed
// to zero is not in the snapshot; the 'D' that follows it on the live feed
// finds nothing, which a subscriber ignores. (MatchingRules Rule 13.11.)
//
// The cut: the mirror's lock, which the publishing thread takes per message,
// is held for one copy of the books and never across a send, so a snapshot
// costs the publisher one copy and a slow subscriber costs it nothing.
//
// Bounds (ItchSnapshotLimits): concurrent connections (more are closed at
// once), connections per second per peer address (a token bucket; over it,
// closed at once), the time from connect to Login Request, and the time from
// Login Accepted to the last byte: a subscriber that stops reading is dropped
// when that runs out. The kernel send buffer is capped per connection. A
// thread per connection, as ItchRetransmissionService has; binds loopback by
// default.

#include "ItchBookMirror.h"
#include "ItchProtocol.h"
#include "RateLimiter.h"
#include "SoupBinTcpSession.h"
#include "StopSignal.h"
#include "StructuredLog.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0  // macOS: SO_NOSIGPIPE is set per socket instead
#endif

namespace OrderMatcher {

constexpr uint8_t ITCH_MT_END_OF_SNAPSHOT   = 'G';
constexpr size_t  ITCH_SIZE_END_OF_SNAPSHOT = 21;

// 'G' and `nextSeq` as 20 ASCII digits, zero-padded (any uint64 fits).
inline size_t encodeEndOfSnapshot(uint8_t* out, uint64_t nextSeq) {
    out[0] = ITCH_MT_END_OF_SNAPSHOT;
    for (size_t i = ITCH_SIZE_END_OF_SNAPSHOT - 1; i >= 1; --i) {
        out[i] = static_cast<uint8_t>('0' + nextSeq % 10);
        nextSeq /= 10;
    }
    return ITCH_SIZE_END_OF_SNAPSHOT;
}

struct ItchSnapshotLimits {
    size_t   maxClients     = 8;      // concurrent connections
    uint64_t connectsPerSec = 1;      // per peer address, after the burst
    uint64_t connectBurst   = 4;
    uint64_t loginTimeoutMs = 5000;   // connect to Login Request
    uint64_t sendTimeoutMs  = 10000;  // Login Accepted to the last byte of 'Z'
};

class ItchSnapshotService {
public:
    ItchSnapshotService(const ItchBookMirror& mirror, std::string session)
        : mirror_(mirror), session_(std::move(session)) {}

    ~ItchSnapshotService() { stop(); }

    ItchSnapshotService(const ItchSnapshotService&)            = delete;
    ItchSnapshotService& operator=(const ItchSnapshotService&) = delete;

    // Before start().
    void setBindAddress(std::string ip) { bindIp_ = std::move(ip); }
    void setLimits(ItchSnapshotLimits limits) { limits_ = limits; }

    bool start(uint16_t port = 0, int backlog = 16) {
        if (running_.load()) return false;
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) return false;
        const int one = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port   = htons(port);
        if (::inet_pton(AF_INET, bindIp_.c_str(), &addr.sin_addr) != 1 ||
            ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) < 0 ||
            ::listen(fd, backlog) < 0) {
            ::close(fd);
            return false;
        }
        socklen_t len = sizeof addr;
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
        boundPort_ = ntohs(addr.sin_port);
        peers_.setDefaultRate(limits_.connectsPerSec, limits_.connectBurst);
        if (!stop_.open()) {
            ::close(fd);
            return false;
        }
        listenFd_ = fd;
        running_.store(true);
        acceptor_ = std::thread([this] { acceptLoop(); });
        return true;
    }

    void stop() {
        if (!running_.exchange(false)) return;
        stop_.raise();
        if (acceptor_.joinable()) acceptor_.join();
        ::close(listenFd_);
        {
            const std::lock_guard<std::mutex> lock(mu_);
            for (const int fd : openFds_) ::shutdown(fd, SHUT_RDWR);
        }
        const std::lock_guard<std::mutex> lock(workersMu_);
        for (auto& w : workers_)
            if (w.thread.joinable()) w.thread.join();
        workers_.clear();
    }

    uint16_t boundPort()            const { return boundPort_; }
    uint64_t snapshotsServed()      const { return served_.load(); }
    uint64_t connectionsRejected()  const { return rejected_.load(); }   // over maxClients
    uint64_t connectionsThrottled() const { return throttled_.load(); }  // over the peer's rate
    uint64_t clientsDropped()       const { return dropped_.load(); }    // login or send timed out
    size_t   activeConnections()    const { return active_.load(); }

private:
    using Clock = std::chrono::steady_clock;
    static constexpr size_t kFlushBytes = 64 * 1024;   // send as the snapshot is encoded
    static constexpr int    kSendBuffer = 256 * 1024;  // kernel bytes per connection
    static constexpr int    kPollMs     = 100;         // how often a wait looks at stop()

    struct Worker {
        std::thread                        thread;
        std::shared_ptr<std::atomic<bool>> done;
    };

    void acceptLoop() {
        while (!stop_.raised()) {
            sockaddr_in peer{};
            socklen_t len = sizeof peer;
            const int fd = stop_.accept(listenFd_, reinterpret_cast<sockaddr*>(&peer), &len);
            if (fd < 0) continue;
            reapFinished();
            // ponytail: one bucket per peer address, never evicted; bounded by
            // the addresses that can reach the bind interface (loopback by default).
            if (!peers_.allow(ntohl(peer.sin_addr.s_addr))) {
                ++throttled_;
                refuse(fd, "itch_snapshot_connection_throttled");
                continue;
            }
            if (active_.load() >= limits_.maxClients) {
                ++rejected_;
                refuse(fd, "itch_snapshot_connection_refused");
                continue;
            }
            {
                const std::lock_guard<std::mutex> lock(mu_);
                openFds_.insert(fd);
            }
            ++active_;
            auto done = std::make_shared<std::atomic<bool>>(false);
            const std::lock_guard<std::mutex> lock(workersMu_);
            workers_.push_back({std::thread([this, fd, done] {
                                    serve(fd);
                                    {
                                        const std::lock_guard<std::mutex> l(mu_);
                                        openFds_.erase(fd);
                                    }
                                    ::close(fd);
                                    --active_;
                                    done->store(true);
                                }),
                                done});
        }
    }

    void refuse(int fd, const char* event) {
        obSink().log(obEvent(event, LogSeverity::Warn)
                         .kv("active", static_cast<long long>(active_.load())));
        ::close(fd);
    }

    // Join the connection threads that have finished; the acceptor only.
    void reapFinished() {
        const std::lock_guard<std::mutex> lock(workersMu_);
        auto finished = [](Worker& w) {
            if (!w.done->load()) return false;
            w.thread.join();
            return true;
        };
        workers_.erase(std::remove_if(workers_.begin(), workers_.end(), finished), workers_.end());
    }

    void serve(int fd) {
        const int one = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
        ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
        ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &kSendBuffer, sizeof kSendBuffer);
        // Non-blocking, so a deadline can hold: macOS blocks a send() on a
        // full buffer even with MSG_DONTWAIT.
        ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);

        std::string out;  // what the session has written and the socket has not taken
        SoupBinTcpSession soup([&out](std::string_view b) { out.append(b.data(), b.size()); },
                               session_);
        soup.setOnLoginRequest([this](const SoupLoginRequest& r) -> char {
            return r.session.empty() || r.session == session_ ? char{0}
                                                              : SOUP_LOGIN_REJECT_SESSION_NOT_AVAILABLE;
        });
        if (!awaitLogin(fd, soup)) {
            if (!soup.closed()) {  // no login in time; a refused one has its 'J' to send
                ++dropped_;
                obSink().log(obEvent("itch_snapshot_no_login", LogSeverity::Warn));
                return;
            }
            flush(fd, out, Clock::now() + std::chrono::milliseconds(kPollMs));
            return;
        }
        const Clock::time_point by = Clock::now() + std::chrono::milliseconds(limits_.sendTimeoutMs);
        if (!sendSnapshot(fd, soup, out, by)) {
            ++dropped_;
            obSink().log(obEvent("itch_snapshot_client_dropped", LogSeverity::Warn)
                             .kv("send_timeout_ms", static_cast<unsigned long long>(limits_.sendTimeoutMs)));
            return;
        }
        ++served_;
        closeGracefully(fd, by);
    }

    bool awaitLogin(int fd, SoupBinTcpSession& soup) {
        const Clock::time_point by = Clock::now() + std::chrono::milliseconds(limits_.loginTimeoutMs);
        char buf[512];
        while (running_.load() && !soup.loggedIn() && !soup.closed()) {
            const int wait = waitMs(by);
            if (wait == 0) return false;
            pollfd p{fd, POLLIN, 0};
            const int r = ::poll(&p, 1, wait);
            if (r < 0 && errno != EINTR) return false;
            if (r <= 0) continue;
            const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
            if (n < 0 && wouldBlock()) continue;
            if (n <= 0 || !soup.feed(buf, static_cast<size_t>(n), nowMs())) break;
        }
        return soup.loggedIn() && !soup.closed();
    }

    // Copy the mirror (the only moment the publisher can wait on this), then
    // encode and send it, flushing every kFlushBytes.
    bool sendSnapshot(int fd, SoupBinTcpSession& soup, std::string& out, Clock::time_point by) {
        const ItchBookMirror::Image img = mirror_.capture();
        auto put = [&](const void* p, size_t n) {
            soup.sendSequenced(p, n);
            return out.size() < kFlushBytes || flush(fd, out, by);
        };
        uint8_t buf[ITCH_SIZE_END_OF_SNAPSHOT];
        if (!put(buf, encodeSystemEvent(buf, 0, 0, itchTimeOfDayNs(), ITCH_SE_START_OF_MESSAGES)))
            return false;
        if (!img.day.empty() && !put(img.day.data(), img.day.size())) return false;
        for (const ItchBookMirror::LocateImage& li : img.locates) {
            if (!li.directory.empty() && !put(li.directory.data(), li.directory.size())) return false;
            if (!li.state.empty() && !put(li.state.data(), li.state.size())) return false;
            for (const ItchBookMirror::AddFrame& a : li.orders)
                if (!put(a.data(), a.size())) return false;
        }
        if (!put(buf, encodeEndOfSnapshot(buf, img.nextSeq))) return false;
        soup.endSession();
        return flush(fd, out, by);
    }

    // Send all of `out` by `by`, or fail: a peer that stops reading is dropped,
    // never waited on past its deadline.
    bool flush(int fd, std::string& out, Clock::time_point by) {
        size_t sent = 0;
        while (sent < out.size()) {
            const ssize_t n = ::send(fd, out.data() + sent, out.size() - sent, MSG_NOSIGNAL);
            if (n > 0) {
                sent += static_cast<size_t>(n);
                continue;
            }
            if (n == 0 || !wouldBlock()) return false;
            const int wait = waitMs(by);
            if (wait == 0 || !running_.load()) return false;
            pollfd p{fd, POLLOUT, 0};
            ::poll(&p, 1, wait);
        }
        out.clear();
        return true;
    }

    // Close after the peer has read everything: half-close, then read to its
    // EOF (or the deadline). Closing with its unread bytes (a heartbeat) in
    // our receive buffer would send a reset that can destroy the snapshot's
    // tail in the peer's.
    void closeGracefully(int fd, Clock::time_point by) {
        ::shutdown(fd, SHUT_WR);
        char buf[512];
        for (int wait = waitMs(by); wait > 0 && running_.load(); wait = waitMs(by)) {
            pollfd p{fd, POLLIN, 0};
            if (::poll(&p, 1, wait) <= 0) continue;
            const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
            if (n == 0 || (n < 0 && !wouldBlock())) return;
        }
    }

    static bool wouldBlock() { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR; }

    // Milliseconds left until `by`, at most kPollMs; 0 once it has passed.
    static int waitMs(Clock::time_point by) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(by - Clock::now()).count();
        return left <= 0 ? 0 : static_cast<int>(std::min<long long>(left, kPollMs));
    }

    static uint64_t nowMs() {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                         Clock::now().time_since_epoch()).count());
    }

    const ItchBookMirror& mirror_;
    const std::string     session_;
    std::string           bindIp_{"127.0.0.1"};
    ItchSnapshotLimits    limits_;
    RateLimiter           peers_;

    std::atomic<bool>     running_{false};
    int                   listenFd_{-1};   // written only while acceptLoop() does not run
    StopSignal            stop_;
    uint16_t              boundPort_{0};
    std::thread           acceptor_;
    std::mutex            workersMu_;
    std::vector<Worker>   workers_;
    std::mutex            mu_;
    std::unordered_set<int> openFds_;

    std::atomic<uint64_t> served_{0};
    std::atomic<uint64_t> rejected_{0};
    std::atomic<uint64_t> throttled_{0};
    std::atomic<uint64_t> dropped_{0};
    std::atomic<size_t>   active_{0};
};

}  // namespace OrderMatcher

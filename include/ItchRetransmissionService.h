#pragma once

// ItchRetransmissionService — SoupBinTCP-over-TCP gap-recovery
// service that replays journaled MoldUDP64 messages to subscribers
// that detect a sequence gap on the multicast feed.
//
// Wire protocol (re-request packet, sent by subscriber over
// SoupBinTCP as UnsequencedData):
//   Byte 0   :  Request type tag (1 byte, must be 'R')
//   Bytes 1-8:  Starting sequence number (uint64, big-endian)
//   Bytes 9-10: Count of messages requested (uint16, big-endian)
//                  count == 0 means "from start to end of journal"
// Total payload: 11 bytes.
//
// Real Nasdaq uses a different exact format (see "Sequenced Data
// Re-request" packet in the Nasdaq SoupBinTCP spec);
// this is the same shape with our tag instead of a multi-byte
// header. Documented inline so consumers know what to expect.
//
// Response: the service streams each found message back as a
// SoupBinTCP SequencedData packet, in sequence order, then leaves the
// connection open for follow-up re-requests until the subscriber
// disconnects. If the range starts below what the journal holds (or the
// journal is empty), the numbers below it are gone for good: after the
// messages it does hold, the service sends EndOfSession ('Z') and closes.
// A range wholly above the journal (not yet published) gets nothing.
//
// Composition: a TCP server (acceptor + per-connection thread). Each connection runs a SoupBinTcpSession;
// the session's app-payload callback parses the re-request and
// streams the response.

#include "MoldPacketJournal.h"
#include "WireBytes.h"  // readU16BE / readU64BE
#include "RateLimiter.h"
#include "StructuredLog.h"
#include "SoupBinTcpSession.h"
#include "StopSignal.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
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

constexpr char ITCH_RETRANSMIT_REQUEST_TAG = 'R';
constexpr size_t ITCH_RETRANSMIT_REQUEST_BYTES = 11;

// Per-request replay cap. The re-request count field is a uint16 (max
// 65535) and count==0 means "from startSeq to the end of the journal";
// either lets a single subscriber ask the server to stream an unbounded
// run of messages, pinning the per-connection thread and starving other
// requests. The service clamps the work served per re-request to this
// many messages — a subscriber needing more simply issues a follow-up
// request from the next uncovered sequence. Sized to comfortably cover
// realistic multicast gaps while keeping any one request bounded.
constexpr uint16_t ITCH_RETRANSMIT_MAX_REPLAY = 1024;

// Concurrency and budget bounds.
//
// A re-request is ~11 bytes on the wire and can return up to
// ITCH_RETRANSMIT_MAX_REPLAY sequenced messages. That per-request clamp bounds
// ONE request; nothing bounded how many a subscriber could issue, or how many
// subscribers could connect. The service spawns an OS thread per accepted
// connection, so an unbounded accept loop is also an unbounded thread count —
// and every thread object stayed in workerThreads_ until stop(), so even a
// polite client reconnecting in a loop grew the vector without limit.
//
// These are deliberately generous: a genuine subscriber recovering a gap
// issues a short burst of re-requests and stops. Anything sustained past this
// is not gap recovery.
constexpr size_t   ITCH_RETRANSMIT_MAX_CONNECTIONS  = 64;
constexpr uint64_t ITCH_RETRANSMIT_REQS_PER_SEC     = 50;
constexpr uint64_t ITCH_RETRANSMIT_REQ_BURST        = 200;

// How long a connection may hold its slot without using it. The cap above made
// the slots worth holding: with neither limit, that many clients that never
// logged in, or stopped reading, shut every subscriber out of recovery.
struct ItchRetransmitLimits {
    uint64_t loginTimeoutMs = 5000;    // connect to Login Request
    uint64_t sendTimeoutMs  = 10000;   // the whole answer to one re-request
};

// Synchronous helper: validate and parse a re-request payload from
// the wire. Returns true on a well-formed request.
struct ItchRetransmitRequest {
    uint64_t startSeq;
    uint16_t count;
};

inline bool parseRetransmitRequest(const uint8_t* p, size_t len,
                                   ItchRetransmitRequest& out) {
    if (len != ITCH_RETRANSMIT_REQUEST_BYTES) return false;
    if (p[0] != static_cast<uint8_t>(ITCH_RETRANSMIT_REQUEST_TAG)) return false;
    out.startSeq = readU64BE(p + 1);
    out.count    = readU16BE(p + 9);
    return true;
}

class ItchRetransmissionService {
public:
    using LoginValidator = SoupBinTcpSession::OnLoginRequest;

    ItchRetransmissionService(MoldPacketJournal& journal,
                              std::string serverSession)
        : journal_(journal), serverSession_(std::move(serverSession)) {}

    ~ItchRetransmissionService() { stop(); }

    ItchRetransmissionService(const ItchRetransmissionService&) = delete;
    ItchRetransmissionService& operator=(const ItchRetransmissionService&) = delete;

    void setLoginValidator(LoginValidator v) { loginValidator_ = std::move(v); }

    void setLimits(ItchRetransmitLimits limits) { limits_ = limits; }   // before start()

    // The IPv4 address start() listens on. Loopback by default: it bound every
    // interface (INADDR_ANY), so a host's re-request port was open to any
    // network it sat on. Set the venue's recovery interface before start().
    void setBindAddress(std::string ip) { bindIp_ = std::move(ip); }

    bool start(uint16_t port = 0, int backlog = 16) {
        if (running_.load()) return false;

        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) return false;
        int opt = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        if (::inet_pton(AF_INET, bindIp_.c_str(), &addr.sin_addr) != 1 ||
            ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
            ::close(fd); return false;
        }
        if (::listen(fd, backlog) < 0) {
            ::close(fd); return false;
        }
        sockaddr_in bound{};
        socklen_t boundLen = sizeof(bound);
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&bound), &boundLen);
        boundPort_ = ntohs(bound.sin_port);

        if (!stop_.open()) {
            ::close(fd); return false;
        }
        listenFd_ = fd;
        running_.store(true);
        acceptorThread_ = std::thread(
            &ItchRetransmissionService::acceptorLoop, this);
        return true;
    }

    void stop() {
        if (!running_.exchange(false)) return;
        stop_.raise();
        if (acceptorThread_.joinable()) acceptorThread_.join();
        ::close(listenFd_);

        {
            std::lock_guard<std::mutex> lock(connsMutex_);
            for (int fd : openFds_) ::shutdown(fd, SHUT_RDWR);
        }
        {
            std::lock_guard<std::mutex> lock(threadsMutex_);
            for (auto& [t, done] : workerThreads_) {
                if (t.joinable()) t.join();
            }
            workerThreads_.clear();
        }
        openFds_.clear();
    }

    uint16_t boundPort()              const { return boundPort_; }
    bool     isRunning()              const { return running_.load(); }
    uint64_t requestsServed()         const { return requestsServed_.load(); }
    uint64_t messagesReplayedTotal()  const { return messagesReplayedTotal_.load(); }
    uint64_t requestsThrottled()      const { return requestsThrottled_.load(); }
    uint64_t requestsAgedOut()        const { return requestsAgedOut_.load(); }
    uint64_t connectionsRejected()    const { return connectionsRejected_.load(); }
    uint64_t connectionsDropped()     const { return connectionsDropped_.load(); }   // over a limit
    size_t   activeConnections()      const { return activeConnections_.load(); }

private:
    void acceptorLoop() {
        while (!stop_.raised()) {
            sockaddr_in peer{};
            socklen_t peerLen = sizeof(peer);
            int fd = stop_.accept(listenFd_, reinterpret_cast<sockaddr*>(&peer), &peerLen);
            if (fd < 0) continue;
            int one = 1;
            ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

            // Retire threads whose connection has ended. Without this the
            // vector grew by one std::thread for every connection ever
            // accepted — a client reconnecting in a loop exhausted memory even
            // while holding only one connection open at a time.
            reapFinishedConnections();

            // Cap concurrency. Each connection owns an OS thread, so an
            // unbounded accept loop is an unbounded thread count: a few
            // thousand sockets is all it takes to exhaust the process. Refuse
            // past the cap by closing immediately — a subscriber that cannot
            // be served should find out now, not by being queued behind a
            // flood.
            if (activeConnections_.load(std::memory_order_relaxed) >=
                ITCH_RETRANSMIT_MAX_CONNECTIONS) {
                ++connectionsRejected_;
                obSink().log(obEvent("itch_retransmit_connection_refused",
                                     LogSeverity::Warn)
                                 .kv("active", (long long)activeConnections_.load()));
                ::close(fd);
                continue;
            }

            {
                std::lock_guard<std::mutex> lock(connsMutex_);
                openFds_.insert(fd);
            }
            activeConnections_.fetch_add(1, std::memory_order_relaxed);
            auto done = std::make_shared<std::atomic<bool>>(false);
            {
                std::lock_guard<std::mutex> lock(threadsMutex_);
                workerThreads_.emplace_back(
                    std::thread([this, fd, done] {
                        connectionLoop(fd);
                        activeConnections_.fetch_sub(1, std::memory_order_relaxed);
                        done->store(true, std::memory_order_release);
                    }),
                    done);
            }
        }
    }

    // Join and drop every connection thread that has finished. Called from the
    // acceptor only, so it never blocks a live connection.
    void reapFinishedConnections() {
        std::lock_guard<std::mutex> lock(threadsMutex_);
        for (auto it = workerThreads_.begin(); it != workerThreads_.end();) {
            if (it->second->load(std::memory_order_acquire)) {
                if (it->first.joinable()) it->first.join();
                it = workerThreads_.erase(it);
            } else {
                ++it;
            }
        }
    }

    using Clock = std::chrono::steady_clock;

    static bool wouldBlock() { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR; }

    // Send all of `bytes` by `by`, or fail. stop() shuts the socket down, which
    // ends the wait.
    static bool sendBy(int fd, std::string_view bytes, Clock::time_point by) {
        while (!bytes.empty()) {
            const ssize_t n = ::send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL);
            if (n > 0) {
                bytes.remove_prefix(static_cast<size_t>(n));
                continue;
            }
            if (n == 0 || !wouldBlock()) return false;
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(by - Clock::now()).count();
            if (left <= 0) return false;
            pollfd p{fd, POLLOUT, 0};
            ::poll(&p, 1, static_cast<int>(std::min<long long>(left, 1000)));
        }
        return true;
    }

    void drop(const char* event) {
        ++connectionsDropped_;
        obSink().log(obEvent(event, LogSeverity::Warn));
    }

    void connectionLoop(int fd) {
#ifdef SO_NOSIGPIPE
        const int one = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        // Non-blocking, so sendBy's deadline can hold.
        ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
        const std::chrono::milliseconds sendLimit(limits_.sendTimeoutMs);
        const Clock::time_point loginBy =
            Clock::now() + std::chrono::milliseconds(limits_.loginTimeoutMs);
        Clock::time_point sendDeadline = Clock::now() + sendLimit;
        bool sendFailed = false;   // nothing more is sent, and the loop below ends
        auto soup = std::make_shared<SoupBinTcpSession>(
            [&](std::string_view bytes) {
                sendFailed = sendFailed || !sendBy(fd, bytes, sendDeadline);
            },
            serverSession_);
        // Always enforce that a re-request names THIS service's session
        // (or leaves it blank = "current"). A login that asks for a
        // different session is a cross-session replay attempt and is
        // refused before any journal access. The caller's custom
        // validator (if any) runs only after the session check passes.
        const std::string expectedSession = serverSession_;
        LoginValidator userValidator = loginValidator_;
        soup->setOnLoginRequest(
            [expectedSession, userValidator](const SoupLoginRequest& req) -> char {
                if (!req.session.empty() && req.session != expectedSession) {
                    return SOUP_LOGIN_REJECT_SESSION_NOT_AVAILABLE;
                }
                if (userValidator) return userValidator(req);
                return char{0};
            });

        auto* journalPtr = &journal_;
        auto requestsCtr = &requestsServed_;
        auto messagesCtr = &messagesReplayedTotal_;
        auto throttledCtr = &requestsThrottled_;
        auto agedOutCtr = &requestsAgedOut_;
        auto budget = std::make_shared<TokenBucket>(ITCH_RETRANSMIT_REQS_PER_SEC,
                                                    ITCH_RETRANSMIT_REQ_BURST);
        std::weak_ptr<SoupBinTcpSession> soupWeak = soup;

        soup->setOnAppPayload(
            [journalPtr, requestsCtr, messagesCtr, throttledCtr, agedOutCtr,
             budget, soupWeak, sendLimit, &sendDeadline, &sendFailed]
            (const uint8_t* p, size_t n, bool /*sequenced*/) {
                if (sendFailed) return;
                sendDeadline = Clock::now() + sendLimit;   // for the whole answer
                ItchRetransmitRequest req;
                if (!parseRetransmitRequest(p, n, req)) return;
                ++*requestsCtr;

                // Per-connection budget. Without it the per-request clamp
                // bounds a single reply but not the stream: a client could
                // issue re-requests back to back and make the venue spend all
                // its egress replaying the journal at one subscriber. Over
                // budget, drop the request silently rather than replying —
                // answering "you are going too fast" to a flood is itself a
                // reply, and doubles the work the flood was trying to cause.
                if (!budget->tryConsume(nowNs())) {
                    ++*throttledCtr;
                    return;
                }


                auto s = soupWeak.lock();
                if (!s) return;
                // Bound the per-request work: clamp count==0 ("to end of
                // journal") and any count above the cap down to
                // ITCH_RETRANSMIT_MAX_REPLAY, so one slow subscriber can't
                // monopolize the connection thread streaming an unbounded
                // run. A client needing more issues a follow-up
                // re-request from the next uncovered sequence.
                uint16_t replayCount = req.count;
                if (replayCount == 0 || replayCount > ITCH_RETRANSMIT_MAX_REPLAY) {
                    replayCount = ITCH_RETRANSMIT_MAX_REPLAY;
                }
                // Send what the journal holds of the range. Count, then send:
                // a client that has the last frame must already see it
                // counted (GTS-2 — the reverse order made tests that read the
                // counter on receipt flaky under TSan).
                bool     delivered = false;
                uint64_t firstSeq  = 0;
                journalPtr->replayRange(req.startSeq, replayCount,
                    [&](uint64_t seq, const uint8_t* data, size_t len) {
                        if (!delivered) firstSeq = seq;
                        delivered = true;
                        ++*messagesCtr;
                        s->sendSequenced(data, len);
                    });
                // Unavailable range. A range that starts below what the
                // journal holds — evicted, or never in it (numbers from before
                // a restart, or skipped by the feed's sequence reservation) —
                // can never be served, and a short stream alone is
                // indistinguishable from a complete one: the subscriber would
                // believe it filled a gap that is gone. So after what the
                // journal does hold, EndOfSession: the protocol's "re-establish
                // and re-sync". (An empty journal holds nothing a subscriber
                // can have seen a gap in, so it is unavailable too; it used to
                // answer with silence.) A range wholly above the journal is
                // not yet published, and gets nothing: the live feed carries it.
                const bool unavailable = delivered
                    ? firstSeq > req.startSeq
                    : journalPtr->size() == 0 || req.startSeq < journalPtr->lowestSeq();
                if (unavailable) {
                    ++*agedOutCtr;
                    obSink().log(obEvent("itch_retransmit_aged_out", LogSeverity::Warn)
                                     .kv("requested_start", (long long)req.startSeq)
                                     .kv("oldest_retained", (long long)journalPtr->lowestSeq()));
                    s->endSession();
                    return;
                }
                // No terminator: the connection stays open so the
                // subscriber can issue further re-requests, and closes
                // when the peer disconnects (poll loop below exits).
            });

        constexpr int kPollTimeoutMs = 100;
        std::vector<char> buf(4096);
        while (running_.load() && !soup->closed()) {
            if (!soup->loggedIn() && Clock::now() >= loginBy) {
                drop("itch_retransmit_no_login");
                break;
            }
            pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLIN;
            int n = ::poll(&pfd, 1, kPollTimeoutMs);
            uint64_t now = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
            if (n < 0) break;
            sendDeadline = Clock::now() + sendLimit;
            if (n > 0) {
                if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) break;
                if (pfd.revents & POLLIN) {
                    ssize_t r = ::recv(fd, buf.data(), buf.size(), 0);
                    if (r < 0 && wouldBlock()) continue;
                    if (r <= 0) break;
                    if (!soup->feed(buf.data(),
                                    static_cast<size_t>(r), now)) break;
                }
            }
            if (!soup->tick(now)) break;
            if (sendFailed) {
                drop("itch_retransmit_client_dropped");
                break;
            }
        }

        ::close(fd);
        {
            std::lock_guard<std::mutex> lock(connsMutex_);
            openFds_.erase(fd);
        }
    }

    MoldPacketJournal&       journal_;
    std::string              serverSession_;
    LoginValidator           loginValidator_;
    std::string              bindIp_{"127.0.0.1"};
    ItchRetransmitLimits     limits_;

    std::atomic<bool>        running_{false};
    // ponytail: atomic — stop() writes -1 while acceptorLoop() reads it on
    // another thread (TSan data race on the plain int otherwise).
    int                      listenFd_{-1};   // written only while acceptorLoop() does not run
    StopSignal               stop_;
    uint16_t                 boundPort_{0};

    std::thread              acceptorThread_;
    // Thread plus a flag it sets on exit, so the acceptor can reap finished
    // connections without blocking on live ones.
    std::vector<std::pair<std::thread, std::shared_ptr<std::atomic<bool>>>>
                             workerThreads_;
    std::mutex               threadsMutex_;
    std::atomic<uint64_t>    requestsThrottled_{0};
    std::atomic<uint64_t>    requestsAgedOut_{0};
    std::atomic<size_t>      activeConnections_{0};
    std::atomic<uint64_t>    connectionsRejected_{0};
    std::atomic<uint64_t>    connectionsDropped_{0};
    std::mutex               connsMutex_;
    std::unordered_set<int>  openFds_;

    std::atomic<uint64_t>    requestsServed_{0};
    std::atomic<uint64_t>    messagesReplayedTotal_{0};
};

// Helper: build a re-request packet payload (the 11 bytes that go
// inside a SoupBinTCP UnsequencedData wrapper). Caller wraps with
// soupWriteEnvelope().
inline size_t buildRetransmitRequest(uint8_t* out, uint64_t startSeq,
                                     uint16_t count) {
    out[0] = static_cast<uint8_t>(ITCH_RETRANSMIT_REQUEST_TAG);
    writeU64BE(out + 1, startSeq);
    writeU16BE(out + 9, count);
    return ITCH_RETRANSMIT_REQUEST_BYTES;
}

}  // namespace OrderMatcher

#pragma once

// ItchUdpTransport — real UDP transport for ITCH-over-MoldUDP64.
//
// Publisher: opens a UDP socket; every flush()/heartbeat()/EOS call
// on the underlying MoldUDP64Publisher writes one datagram via
// sendto() to a configurable address (multicast group in
// production; unicast loopback in tests).
//
// Subscriber: binds a UDP socket; a background thread loops on
// recvfrom() and feeds MoldUDP64Subscriber. The subscriber's
// gap-detection / EOS callbacks fire from that thread.
//
// Multicast vs unicast: the codec doesn't care. Real Nasdaq feeds
// use IP multicast (e.g. 224.0.x.y:port) with IGMP join; this
// transport supports IP_ADD_MEMBERSHIP if you call
// joinMulticastGroup() on the subscriber before start(). Tests use
// plain unicast on 127.0.0.1 to avoid OS-level routing config.

// ─── Group topology: one sequencer per group ────────────────────────────────
//
// The sequence space lives in MoldUDP64Publisher::nextSeq_, one per
// ItchUdpPublisher (mold_, below), and a subscriber holds exactly ONE
// nextExpectedSeq_ and ONE expectedSession_ (MoldUDP64Subscriber, MoldUDP64.h).
// So one group carries one ItchUdpPublisher. ItchVenueFeed is that shape for a
// whole venue: one ItchUdpPublisher, every book's ItchPublisher feeding it.
// ItchMarketDataFeed is the one-book stack and owns its own ItchUdpPublisher.
//
// Aim two of those (two ItchMarketDataFeeds, or a feed per book) at the same
// destIp:destPort and two independent sequence spaces interleave on one group:
// either a permanent gap storm (same session id, two counters fighting over one
// expectation) or the silent loss of every symbol but one (distinct session
// ids — the others are counted in sessionMismatches_ and dropped before
// delivery). Nothing in the code rejects that configuration; use ItchVenueFeed.

#include "MoldUDP64.h"

#include <arpa/inet.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace OrderMatcher {

// ─── Publisher ──────────────────────────────────────────────────────────────

class ItchUdpPublisher {
public:
    ItchUdpPublisher(std::string session, size_t mtu = MOLD_DEFAULT_MTU)
        : session_(std::move(session)), mtu_(mtu) {}

    ~ItchUdpPublisher() { stop(); }

    ItchUdpPublisher(const ItchUdpPublisher&) = delete;
    ItchUdpPublisher& operator=(const ItchUdpPublisher&) = delete;

    // Before start(): send every datagram a second time, to this address, right
    // after the first (line B). A subscriber takes both and keeps whichever copy
    // of a number arrives first, so a datagram lost on one line is covered by
    // the other. `interfaceIp`, for a multicast line, is this host's address on
    // the network it leaves by; "" lets the routing table pick.
    void setLineB(const std::string& ip, uint16_t port, const std::string& interfaceIp = {}) {
        b_.ip = ip;
        b_.port = port;
        b_.interfaceIp = interfaceIp;
    }
    // The same for the first line (A).
    void setInterface(const std::string& interfaceIp) { a_.interfaceIp = interfaceIp; }

    // Configure the destination. For multicast set destIp to the
    // group address (e.g. "239.0.0.1"); IP_MULTICAST_TTL defaults
    // to 1, override before start() if you need wider scope. False if either
    // line cannot be opened.
    bool start(const std::string& destIp, uint16_t destPort,
               uint8_t multicastTtl = 1) {
        if (running_.load(std::memory_order_relaxed)) return false;
        a_.ip = destIp;
        a_.port = destPort;
        if (!a_.open(multicastTtl) || (!b_.ip.empty() && !b_.open(multicastTtl))) {
            a_.close();
            b_.close();
            return false;
        }

        // Create the MoldUDP64Publisher with a sink that does sendto().
        // Capturing this by value (the lambda outlives `this`-only
        // construction issues since the lambda lives in mold_) is
        // safe because mold_'s lifetime is bounded by stop()/dtor.
        mold_.reset(new MoldUDP64Publisher(
            session_,
            [this](std::string_view bytes) {
                if (beforeSend_) beforeSend_();
                a_.send(bytes);
                if (b_.fd >= 0) b_.send(bytes);
            },
            mtu_));
        // A restart continues the sequence under the same session. Starting
        // again at 1 made every subscriber drop the new messages as
        // duplicates, and the feed's journal hold two messages per reused
        // number (MD-7). A new process resumes the same way only if the
        // caller persists nextSequence() (MoldSeqPersistenceTest, P3-3).
        mold_->setNextSequence(resumeSeq_);

        running_.store(true, std::memory_order_relaxed);
        return true;
    }

    void stop() {
        if (!running_.load(std::memory_order_relaxed)) return;
        running_.store(false, std::memory_order_relaxed);
        if (mold_) {
            mold_->flush();          // don't lose buffered messages
            resumeSeq_ = mold_->nextSequence();
        }
        a_.close();
        b_.close();
        mold_.reset();
    }

    // Pass-through API to MoldUDP64Publisher. Available only when
    // start() has succeeded; calling before then is a no-op.
    uint64_t publish(const void* payload, uint16_t len) {
        if (!mold_) return 0;
        return mold_->addMessage(payload, len);
    }

    // Before start(): the sequence the first packet carries (a persisted
    // high-water, P3-3). Ignored while running.
    void setNextSequence(uint64_t seq) {
        if (!running_.load(std::memory_order_relaxed)) resumeSeq_ = seq;
    }
    void releasePublishThread() { if (mold_) mold_->releasePublishThread(); }

    // Before start(): called on the publishing thread immediately before
    // every datagram this publisher sends (data, heartbeat, End of Session),
    // whatever sends it. The venue feed writes its retransmission store here,
    // so every number a datagram carries is stored before it leaves.
    void setBeforeSend(std::function<void()> hook) { beforeSend_ = std::move(hook); }

    void flush()             { if (mold_) mold_->flush(); }
    void sendHeartbeat()     { if (mold_) mold_->sendHeartbeat(); }
    void sendEndOfSession()  { if (mold_) mold_->sendEndOfSession(); }
    uint64_t nextSequence() const {
        return mold_ ? mold_->nextSequence() : resumeSeq_;
    }
    // Messages in the open datagram: numbered from nextSequence(), not yet sent.
    size_t pendingCount() const { return mold_ ? mold_->pendingCount() : 0; }
    // On line A; line B's own are the two below.
    uint64_t datagramsSent() const { return a_.sent.load(std::memory_order_relaxed); }
    // sendto() refusals (a full send buffer, EMSGSIZE, unreachable...). The sequence the
    // datagram carried is still consumed, so subscribers see a gap and recover
    // it from the retransmission journal.
    uint64_t sendFailures()  const { return a_.failed.load(std::memory_order_relaxed); }
    uint64_t datagramsSentB() const { return b_.sent.load(std::memory_order_relaxed); }
    uint64_t sendFailuresB()  const { return b_.failed.load(std::memory_order_relaxed); }

private:
    // One destination, with a socket of its own.
    struct Line {
        std::string ip;
        uint16_t    port{0};
        std::string interfaceIp;
        int         fd{-1};
        sockaddr_in dest{};
        std::atomic<uint64_t> sent{0};
        std::atomic<uint64_t> failed{0};

        bool open(uint8_t ttl) {
            dest = {};
            dest.sin_family = AF_INET;
            dest.sin_port = htons(port);
            in_addr from{};
            if (::inet_pton(AF_INET, ip.c_str(), &dest.sin_addr) != 1) return false;
            if (!interfaceIp.empty() && ::inet_pton(AF_INET, interfaceIp.c_str(), &from) != 1) return false;
            fd = ::socket(AF_INET, SOCK_DGRAM, 0);
            if (fd < 0) return false;
            // send() does not wait for room, so there should be some for a burst
            // (a start of day). The host may allow less (Linux: net.core.wmem_max).
            const int buffer = 4 << 20;
            ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buffer, sizeof buffer);
            // Harmless on unicast destinations.
            ::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
            if (!interfaceIp.empty() &&
                ::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &from, sizeof(from)) != 0) {
                close();
                return false;
            }
            return true;
        }
        void close() {
            if (fd >= 0) ::close(fd);
            fd = -1;
        }
        // Never waits: the caller answers orders too, and sends on the other line.
        // A card that takes nothing fills the buffer, and then costs its own line
        // each datagram, as a loss does.
        void send(std::string_view bytes) {
            const ssize_t n = ::sendto(fd, bytes.data(), bytes.size(), MSG_DONTWAIT,
                                       reinterpret_cast<const sockaddr*>(&dest), sizeof(dest));
            (n == static_cast<ssize_t>(bytes.size()) ? sent : failed)
                .fetch_add(1, std::memory_order_relaxed);
        }
    };

    std::string                              session_;
    size_t                                   mtu_;
    Line                                     a_;
    Line                                     b_;   // unused while its ip is ""
    std::atomic<bool>                        running_{false};
    std::unique_ptr<MoldUDP64Publisher>      mold_;
    std::function<void()>                    beforeSend_;   // set before start()
    uint64_t                                 resumeSeq_{1};  // next seq after a restart
};

// ─── Subscriber ─────────────────────────────────────────────────────────────

class ItchUdpSubscriber {
public:
    ItchUdpSubscriber() = default;
    ~ItchUdpSubscriber() { stop(); }

    ItchUdpSubscriber(const ItchUdpSubscriber&) = delete;
    ItchUdpSubscriber& operator=(const ItchUdpSubscriber&) = delete;

    // Bind to listenIp:listenPort and start the receive thread.
    // For multicast subscriptions, also call joinMulticastGroup()
    // before start() (or right after — the IP_ADD_MEMBERSHIP works
    // either way as long as the fd is bound).
    bool start(const std::string& listenIp, uint16_t listenPort) {
        if (running_.load()) return false;
        fd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (fd_ < 0) return false;
        int one = 1;
        ::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port   = htons(listenPort);
        if (::inet_pton(AF_INET, listenIp.c_str(), &addr.sin_addr) != 1) {
            ::close(fd_); fd_ = -1; return false;
        }
        if (::bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
            ::close(fd_); fd_ = -1; return false;
        }
        sockaddr_in bound{};
        socklen_t boundLen = sizeof(bound);
        ::getsockname(fd_, reinterpret_cast<sockaddr*>(&bound), &boundLen);
        boundPort_ = ntohs(bound.sin_port);

        // 100ms recv timeout so the recv thread can notice stop().
        timeval tv{0, 100 * 1000};
        ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        running_.store(true);
        recvThread_ = std::thread(&ItchUdpSubscriber::recvLoop, this);
        return true;
    }

    void stop() {
        if (!running_.exchange(false)) return;
        if (fd_ >= 0) ::shutdown(fd_, SHUT_RDWR);
        if (recvThread_.joinable()) recvThread_.join();
        if (fd_ >= 0) { ::close(fd_); fd_ = -1; }
    }

    // Join an IPv4 multicast group on the bound socket. groupIp is
    // e.g. "239.0.0.1"; interfaceIp can be "0.0.0.0" to let the
    // kernel pick (typical for loopback tests).
    bool joinMulticastGroup(const std::string& groupIp,
                            const std::string& interfaceIp = "0.0.0.0") {
        if (fd_ < 0) return false;
        ip_mreq req{};
        if (::inet_pton(AF_INET, groupIp.c_str(), &req.imr_multiaddr) != 1) {
            return false;
        }
        if (::inet_pton(AF_INET, interfaceIp.c_str(), &req.imr_interface) != 1) {
            return false;
        }
        return ::setsockopt(fd_, IPPROTO_IP, IP_ADD_MEMBERSHIP,
                            &req, sizeof(req)) == 0;
    }

    uint16_t boundPort() const { return boundPort_; }

    // Pass-through to expose the underlying subscriber state. Note:
    // the receive thread is the writer for the subscriber's state;
    // counters are observed best-effort under no synchronization,
    // suitable for assertions in tests after the publisher has
    // finished and the subscriber has caught up.
    MoldUDP64Subscriber& mold() { return mold_; }

private:
    void recvLoop() {
        std::vector<uint8_t> buf(64 * 1024);
        while (running_.load()) {
            ssize_t n = ::recvfrom(fd_, buf.data(), buf.size(), 0,
                                   nullptr, nullptr);
            if (n <= 0) continue;  // timeout or interrupted
            mold_.feedPacket(buf.data(), static_cast<size_t>(n));
        }
    }

    std::atomic<bool>       running_{false};
    int                     fd_{-1};
    uint16_t                boundPort_{0};
    std::thread             recvThread_;
    MoldUDP64Subscriber     mold_;
};

}  // namespace OrderMatcher

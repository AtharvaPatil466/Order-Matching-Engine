#pragma once

// A gateway client that speaks the report-stream extensions (lane dropcopy):
// reads plain and tagged frames, resumes, and keeps the reports that arrive
// between answers. Shared by GatewayReportReplayTest and OrderEngineDropCopyTest.
// A failed CHECK aborts; a test that owns a child process kills it on SIGABRT.

#include "GatewayTestClient.h"

#include <cstdio>
#include <cstdlib>
#include <functional>
#include <vector>

namespace OrderMatcher {

#define CHECK(cond, what)                                                           \
    do {                                                                            \
        if (!(cond)) {                                                              \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, (what));   \
            std::abort();                                                           \
        }                                                                           \
    } while (0)

constexpr auto kAck = GatewayResponse::Type::Ack;
constexpr auto kError = GatewayResponse::Type::Error;
constexpr auto kTrade = GatewayResponse::Type::TradeNotification;
constexpr auto kUpdate = GatewayResponse::Type::OrderUpdateNotification;

// One frame off the wire: a plain V2 response, or a tagged report.
struct Frame {
    GatewayResponseHeader header{};
    GatewayResponse r{};
    GatewayReportStream stream{};
    bool tagged{false};
    bool isAnswer() const { return r.type == kAck || r.type == kError; }
};

inline bool sendAll(int fd, const void* b, size_t n) {
    auto* p = static_cast<const char*>(b);
    while (n) {
        const ssize_t k = ::send(fd, p, n, MSG_NOSIGNAL);
        if (k < 0 && errno == EINTR) continue;   // see TestClient::recvAll
        if (k <= 0) return false;
        p += k;
        n -= static_cast<size_t>(k);
    }
    return true;
}

inline bool recvAll(int fd, void* b, size_t n) {
    auto* p = static_cast<char*>(b);
    while (n) {
        const ssize_t k = ::recv(fd, p, n, 0);
        if (k < 0 && errno == EINTR) continue;   // see TestClient::recvAll
        if (k <= 0) return false;
        p += k;
        n -= static_cast<size_t>(k);
    }
    return true;
}

template <typename F>
bool sendFrame(int fd, const F& frame) {
    const uint32_t len = htonl(sizeof frame);
    return sendAll(fd, &len, sizeof len) && sendAll(fd, &frame, sizeof frame);
}

inline bool readFrame(int fd, Frame& f) {
    uint32_t len = 0;
    if (!recvAll(fd, &len, sizeof len)) return false;
    len = ntohl(len);
    f = Frame{};
    if (len == sizeof(GatewayResponseV2)) {
        return recvAll(fd, &f.header, sizeof f.header) && recvAll(fd, &f.r, sizeof f.r) &&
               f.header.flags == 0;
    }
    if (len == sizeof(GatewayStreamReportV2)) {
        f.tagged = true;
        return recvAll(fd, &f.header, sizeof f.header) && recvAll(fd, &f.r, sizeof f.r) &&
               recvAll(fd, &f.stream, sizeof f.stream) &&
               f.header.flags == GATEWAY_RESPONSE_FLAG_STREAM &&
               f.header.payloadSize == sizeof(GatewayResponse) + sizeof(GatewayReportStream);
    }
    return false;
}

// One logged-in session. Answers come back in order; every report that
// arrives on the way is kept.
struct Session {
    TestClient c;
    std::vector<Frame> reports;
    uint64_t nextRequestId{1};

    Session(uint16_t port, const char* user, const char* secret, int rcvBuf = 0) {
        CHECK(c.connect(port, rcvBuf), "connect");
        c.setRecvTimeout(5);
        CHECK(c.sendLogin(user, secret, nextRequestId++), "send login");
        CHECK(answer().r.type == kAck, "login refused");
    }
    Frame answer() {
        Frame f;
        for (;;) {
            CHECK(readFrame(c.fd(), f), "no answer");
            if (f.isAnswer()) return f;
            reports.push_back(f);
        }
    }
    Frame request(const OrderRequest& r) {
        CHECK(c.sendOrderV2(r, nextRequestId++), "send order");
        return answer();
    }
    Frame resume(ParticipantId p, uint64_t afterSeq) {
        CHECK(sendFrame(c.fd(), makeGatewayResume(p, afterSeq, nextRequestId++)), "send resume");
        return answer();
    }
    // Read reports until `pred` holds for one; false when none comes.
    bool await(const std::function<bool(const Frame&)>& pred) {
        for (const auto& f : reports)
            if (pred(f)) return true;
        Frame f;
        while (readFrame(c.fd(), f)) {
            reports.push_back(f);
            if (pred(f)) return true;
        }
        return false;
    }
    // The next `n` reports, after those already kept.
    std::vector<Frame> take(size_t n) {
        std::vector<Frame> got;
        Frame f;
        while (got.size() < n && readFrame(c.fd(), f)) {
            CHECK(!f.isAnswer(), "an answer nobody asked for");
            got.push_back(f);
        }
        return got;
    }
};

inline auto streamSeq(ParticipantId p, uint64_t seq) {
    return [=](const Frame& f) {
        return f.tagged && f.stream.participant == p && f.stream.streamSeq == seq;
    };
}

}  // namespace OrderMatcher

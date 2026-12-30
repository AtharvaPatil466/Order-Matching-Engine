// AdminServerEndpointsTest — verifies the /prometheus and /health
// endpoints over real HTTP sockets. The Prometheus endpoint returns the
// metrics registry's text exposition; /health returns a small JSON
// status. Both shape-checked.
//
// Why a real-socket test rather than a unit-level call: the response
// shape (HTTP headers, content-type) is part of the contract for
// Prometheus scrapers and k8s liveness probes, and a unit test wouldn't
// catch a header mistake.

#include "AdminServer.h"
#include "MatchingEngine.h"
#include "Metrics.h"

#include <arpa/inet.h>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

using namespace OrderMatcher;

namespace {

int connectTo(uint16_t port) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

// Minimal HTTP GET. Returns the full response or "" on failure.
std::string httpGet(uint16_t port, const std::string& path) {
    const int fd = connectTo(port);
    if (fd < 0) return {};
    std::string req = "GET " + path + " HTTP/1.1\r\nHost: localhost\r\n\r\n";
    ::send(fd, req.data(), req.size(), MSG_NOSIGNAL);

    std::string out;
    char buf[4096];
    for (;;) {
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        out.append(buf, size_t(n));
    }
    ::close(fd);
    return out;
}

// The unsigned value of `key` in a flat JSON body, or UINT64_MAX if absent.
uint64_t jsonU64(const std::string& body, const std::string& key) {
    const size_t at = body.find("\"" + key + "\":");
    if (at == std::string::npos) return UINT64_MAX;
    return std::strtoull(body.c_str() + at + key.size() + 3, nullptr, 10);
}

// Scrape the endpoints that read worker-owned state while an async worker
// is matching. Roadmap 1.7-G3 (THR-14): /audit read the book's level counts
// with no lock, racing the worker that mutates them. Run under TSan.
// LF-8: /metrics computed pendingOrders = submitted - processed from two
// separate reads, so a processed count that moved past the submitted one
// read before it wrapped to ~1.8e19.
// /otr read the book's participant-stats hash map with no lock while the
// worker inserted into it, and /auction read the trading state the worker
// writes on every Halted/Continuous flip. /otr reads book 0 only, so the flow
// covers symbols 0 and 1, and a toggler flips symbol 1's state throughout.
void scrapeUnderLiveFlow() {
    constexpr SymbolId kSyms = 2;  // symbols 0 and 1
    // At least kMinScrapes, then on to kScrapes while the budget lasts. Each
    // read waits for the book's lock, and a worker that never idles (a slow
    // runner under TSan) hands it over rarely: 2000 fixed scrapes took 15 s
    // on one CI runner and passed the 120 s limit on the next.
    constexpr int kScrapes = 2000;
    constexpr int kMinScrapes = 200;
    constexpr auto kBudget = std::chrono::seconds(20);
    constexpr OrderId kProducers = 16;
    MatchingEngine engine;
    for (SymbolId s = 0; s < kSyms; ++s) engine.addSymbol(s);
    engine.startAsync(1);
    AdminServer admin(engine, 0);
    admin.setAuthDisabled(true);
    assert(admin.start() && "admin server failed to bind");

    std::atomic<bool> stop{false};
    // Many paced producers: the worker keeps up, so the queue sits near empty,
    // and a producer preempted between its push and its submitted count lets
    // processed run ahead of submitted — the realistic route to the wrap.
    std::vector<std::thread> producers;
    for (OrderId base = 1; base <= kProducers; ++base) {
        producers.emplace_back([&, base] {
            // Levels come and go: alternating sides over a spread of prices.
            for (OrderId id = base; !stop.load(std::memory_order_acquire); id += kProducers) {
                const SymbolId sym = static_cast<SymbolId>(id % kSyms);
                const Side side = ((id / kSyms) % 2) ? Side::Buy : Side::Sell;
                const Price px = 100 + static_cast<Price>(id % 9);
                engine.submitOrder(sym, id, static_cast<ParticipantId>(7 + id % 3), side, px, 1,
                                   OrderType::Limit);
                std::this_thread::sleep_for(std::chrono::microseconds(20));
            }
        });
    }

    std::thread toggler([&] {
        for (bool halt = true; !stop.load(std::memory_order_acquire); halt = !halt) {
            engine.setTradingStateBatch({1}, halt ? TradingState::Halted
                                                  : TradingState::Continuous);
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
    });

    const auto deadline = std::chrono::steady_clock::now() + kBudget;
    int scrapes = 0;
    for (; scrapes < kScrapes &&
           (scrapes < kMinScrapes || std::chrono::steady_clock::now() < deadline);
         ++scrapes) {
        const std::string audit = httpGet(admin.port(), "/audit?symbolId=1");
        assert(audit.find("\"bidLevels\":") != std::string::npos);

        const std::string otr = httpGet(admin.port(), "/otr?participantId=7");
        assert(otr.find("\"ordersSubmitted\":") != std::string::npos);
        const std::string auction = httpGet(admin.port(), "/auction?symbolId=1");
        assert(auction.find("\"tradingState\":") != std::string::npos);

        const std::string metrics = httpGet(admin.port(), "/metrics");
        const uint64_t submitted = jsonU64(metrics, "submitted");
        const uint64_t pending = jsonU64(metrics, "pendingOrders");
        if (submitted == UINT64_MAX || pending > submitted) {
            std::fprintf(stderr, "/metrics: pendingOrders %llu with submitted %llu\n",
                         static_cast<unsigned long long>(pending),
                         static_cast<unsigned long long>(submitted));
            std::abort();
        }
    }

    stop.store(true, std::memory_order_release);
    for (auto& t : producers) t.join();
    toggler.join();
    admin.stop();
    engine.stopAsync();
    std::printf("/audit, /metrics, /otr and /auction under live order flow: ok (%d scrapes)\n",
                scrapes);
}

}  // namespace

// A client that sends its request a byte at a time, each well within the time a
// read may take, held the port for as long as it went on: no probe was answered,
// and no /controls.
void probeIsAnsweredBesideADrippingClient(uint16_t port) {
    const int fd = connectTo(port);
    assert(fd >= 0 && ::send(fd, "G", 1, MSG_NOSIGNAL) == 1);
    std::atomic<bool> answered{false};
    std::thread probe([&] {
        assert(httpGet(port, "/health").find("\"status\":\"ok\"") != std::string::npos);
        answered.store(true);
    });
    constexpr int kDrips = 100;   // ten seconds of them
    int drips = 0;
    for (; drips < kDrips && !answered.load(); ++drips) {
        (void)::send(fd, "E", 1, MSG_NOSIGNAL);   // fails once the server has hung up
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    const bool inTime = answered.load();
    ::close(fd);
    probe.join();
    assert(inTime && "a dripping client held the probe");
    std::puts("/health: answered beside a client that drips its request");
}

int main() {
    MatchingEngine engine;
    engine.start();

    // Bump a metric to make the Prometheus output non-trivial.
    auto& c = MetricsRegistry::instance().counter(
        "admin_test_marker_total", "test marker");
    c.increment();
    c.increment();

    // Port 0: the OS picks, start() reports. The pid-derived port this used
    // to guess is in the ephemeral range, so anything else on the machine
    // could already hold it — and start() had no way to say the bind failed.
    AdminServer admin(engine, 0);
    // This test exercises endpoint bodies, not auth — opt out explicitly,
    // since start() now refuses to listen without a token by default.
    admin.setAuthDisabled(true);
    assert(admin.start() && "admin server failed to bind");
    const uint16_t port = admin.port();

    // ---- /prometheus -------------------------------------------------------
    {
        auto resp = httpGet(port, "/prometheus");
        if (resp.empty()) {
            std::fprintf(stderr, "no response for /prometheus on port %u\n", port);
            std::abort();
        }
        // Headers contain the right Content-Type.
        assert(resp.find("HTTP/1.1 200 OK") != std::string::npos);
        assert(resp.find("Content-Type: text/plain; version=0.0.4")
               != std::string::npos &&
               "Prometheus endpoint must return text/plain;version=0.0.4");
        // Body contains our test counter and its TYPE annotation.
        assert(resp.find("# TYPE admin_test_marker_total counter")
               != std::string::npos);
        assert(resp.find("admin_test_marker_total 2") != std::string::npos);
        std::puts("/prometheus: shape OK, counter exported");
    }

    // ---- /health -----------------------------------------------------------
    {
        auto resp = httpGet(port, "/health");
        assert(resp.find("HTTP/1.1 200 OK") != std::string::npos);
        assert(resp.find("Content-Type: application/json") != std::string::npos);
        assert(resp.find("\"status\":\"ok\"") != std::string::npos);
        std::puts("/health: ok");
    }

    probeIsAnsweredBesideADrippingClient(port);

    // ---- Discovery -------------------------------------------------------
    {
        auto resp = httpGet(port, "/");
        assert(resp.find("/prometheus") != std::string::npos &&
               "discovery JSON should advertise the prometheus endpoint");
        assert(resp.find("/health") != std::string::npos);
        std::puts("/: discovery advertises new endpoints");
    }

    admin.stop();
    engine.stop();

    scrapeUnderLiveFlow();
    std::puts("AdminServerEndpointsTest passed");
    return 0;
}

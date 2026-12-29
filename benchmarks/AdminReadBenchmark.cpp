// AdminReadBenchmark — what an admin read of a book waits, and what it costs
// the worker, while that worker is idle and while it is saturated.
//
// One symbol, one async worker, a standing book of --orders per level on ten
// levels a side. Producers push crossing pairs flat out, so the ring stays
// full (its depth at each read is printed: that is what "saturated" means
// here). Two readers are timed: MatchingEngine::getSnapshot called directly,
// which is the lock and nothing else, and HTTP GETs through AdminServer.
// /metrics takes no book lock, so its row is what the admin thread, the socket
// and the busy CPUs cost by themselves.
//
// The worker's rate is taken over the same seconds with no reader, a paced one
// and one that reads without a pause.
//
// Usage: AdminReadBenchmark [--seconds S] [--orders N] [--journal PATH]
//                           [--sync group|immediate]
//   S per arm (default 1). PATH is created and removed. Under group commit (the
//   default) the worker syncs at a step end, one in 64 while more is queued, as
//   under OrderEngine's order port; under immediate each append syncs.

#include "AdminServer.h"
#include "MatchingEngine.h"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace OrderMatcher;
using Clock = std::chrono::steady_clock;

namespace {

constexpr SymbolId kSym = 0;
constexpr Price    kMid = 10000;
constexpr int      kLevels = 10;
constexpr int      kProducers = 2;
constexpr uint32_t kMaxDeferredSyncs = 64;   // TcpGateway's

bool httpGet(uint16_t port, const char* path) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return false;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bool ok = ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0;
    const std::string req = std::string("GET ") + path + " HTTP/1.1\r\n\r\n";
    ok = ok && ::send(fd, req.data(), req.size(), 0) == static_cast<ssize_t>(req.size());
    size_t got = 0;
    char buf[4096];
    while (ok) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        got += static_cast<size_t>(n);
    }
    ::close(fd);
    return ok && got > 0;
}

// Reads for `seconds`, `pauseUs` apart, and prints the wait.
void timeReads(const char* state, const char* name, double seconds, int pauseUs,
               const MatchingEngine& engine, const std::function<void()>& read) {
    std::vector<double> us;
    double depth = 0;
    const auto start = Clock::now();
    const auto end = start + std::chrono::duration<double>(seconds);
    const uint64_t processed = engine.getProcessedCount();
    while (Clock::now() < end) {
        // The two counters are not read together: an estimate.
        depth += static_cast<double>(engine.getSubmittedCount()) -
                 static_cast<double>(engine.getProcessedCount());
        const auto t0 = Clock::now();
        read();
        us.push_back(std::chrono::duration<double, std::micro>(Clock::now() - t0).count());
        if (pauseUs) std::this_thread::sleep_for(std::chrono::microseconds(pauseUs));
    }
    const double secs = std::chrono::duration<double>(Clock::now() - start).count();
    const double rate = static_cast<double>(engine.getProcessedCount() - processed) / secs;
    std::sort(us.begin(), us.end());
    const auto at = [&](double q) { return us[static_cast<size_t>(q * double(us.size() - 1))]; };
    std::printf("%-9s %-22s %8zu %10.1f %10.1f %10.1f %12.1f %8.0f %9.2f\n", state, name,
                us.size(), at(0.5), at(0.9), at(0.99), us.back(),
                depth / static_cast<double>(us.size()), rate / 1e3);
}

}  // namespace

int main(int argc, char** argv) {
    double seconds = 1;
    int orders = 10;
    std::string journal;
    bool immediate = false;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!std::strcmp(argv[i], "--seconds")) seconds = std::atof(argv[i + 1]);
        else if (!std::strcmp(argv[i], "--orders")) orders = std::atoi(argv[i + 1]);
        else if (!std::strcmp(argv[i], "--journal")) journal = argv[i + 1];
        else if (!std::strcmp(argv[i], "--sync")) immediate = !std::strcmp(argv[i + 1], "immediate");
        else { std::fprintf(stderr, "unknown argument %s\n", argv[i]); return 2; }
    }

    MatchingEngine engine;
    engine.addSymbol(kSym);
    if (!journal.empty()) {
        std::remove(journal.c_str());
        engine.enableJournal(journal, immediate ? Journal::SyncPolicy::Immediate
                                                : Journal::SyncPolicy::GroupCommit);
        engine.setStepEndHook([&engine, steps = 0u](size_t worker) mutable {
            if (++steps < kMaxDeferredSyncs && engine.moreQueued(worker)) return;
            steps = 0;
            engine.syncJournalForReports();
        });
    }
    engine.startAsync(1, 8192);
    AdminServer admin(engine, 0);
    admin.setAuthDisabled(true);
    if (!admin.start()) return 1;

    OrderId next = 1;
    for (int l = 1; l <= kLevels; ++l)
        for (int n = 0; n < orders; ++n) {
            engine.submitOrder(kSym, next++, 1, Side::Buy, kMid - 5 - Price(l), 100, OrderType::Limit);
            engine.submitOrder(kSym, next++, 1, Side::Sell, kMid + 5 + Price(l), 100, OrderType::Limit);
        }
    engine.waitForDrain();

    std::printf("wait in us; depth is the ring's at a read; kops/s is the worker's\n");
    std::printf("%-9s %-22s %8s %10s %10s %10s %12s %8s %9s\n", "worker", "read", "reads", "p50",
                "p90", "p99", "max", "depth", "kops/s");
    const auto arms = [&](const char* state) {
        timeReads(state, "none", seconds, 1000, engine, [] {});
        const auto snap = [&] { (void)engine.getSnapshot(kSym, 10); };
        timeReads(state, "getSnapshot, 1 ms", seconds, 1000, engine, snap);
        timeReads(state, "getSnapshot, no pause", seconds, 0, engine, snap);
        for (const char* path : {"/metrics", "/book?symbolId=0", "/audit?symbolId=0",
                                 "/auction?symbolId=0", "/otr?participantId=1"})
            timeReads(state, path, seconds, 1000, engine, [&] {
                if (!httpGet(admin.port(), path)) std::fprintf(stderr, "%s: no answer\n", path);
            });
    };
    arms("idle");

    std::atomic<bool> stop{false};
    std::vector<std::thread> producers;
    for (int p = 0; p < kProducers; ++p)
        producers.emplace_back([&, p] {
            // Each its own price, so a pair always closes itself.
            OrderId id = next + static_cast<OrderId>(p);
            for (bool sell = true; !stop.load(std::memory_order_relaxed); sell = !sell) {
                while (!stop.load(std::memory_order_relaxed) &&
                       !engine.submitOrder(kSym, id, static_cast<ParticipantId>(sell ? 2 : 3),
                                           sell ? Side::Sell : Side::Buy, kMid + Price(p), 1,
                                           OrderType::Limit).isAccepted()) {}
                id += kProducers;
            }
        });
    arms("saturated");
    stop.store(true, std::memory_order_relaxed);
    for (auto& t : producers) t.join();
    admin.stop();
    engine.stopAsync();
    if (!journal.empty()) std::remove(journal.c_str());
    return 0;
}

// ReportStoreBenchmark — what the report store's write policy costs (lane
// dropcopy): one pwrite and one sync per pass of the gateway's report pump.
//
// Part 1, the store alone: passes of k reports (append k, flush once), for
// k = 1, 16, 256, 4096: the mean per pass and per report, and append alone.
// Part 2, the order port: one session sending IOCs lockstep against a resting
// maker (each request its own pass), with and without a store; and the same
// IOCs pipelined 200 at a time, so a pass runs many and syncs once. Then both
// with a store and a journal, alone, shipping it to a standby, and waiting for
// that standby's sync as a quorum of two disks (--peers) does.
// Part 3 (lane pipeline), the OrderEngine binary as deployed: its own journal
// at the binary's default policy, with and without --report-store, over
// loopback: lockstep (one session, one request in flight), pipelined (one
// session, 200 in flight), and four sessions on four symbols (four workers) at
// once, each lockstep. A maker rests a large sell on each symbol and
// disconnects, so every IOC fills one lot and reports to both sides.
//
// Usage: ReportStoreBenchmark [directory for the files, default the temp dir]
//                             [OrderEngine binary [-- its extra arguments]]
// Given the binary, only part 3 runs; it binds ports 30100-30199.

#include "BenchStandby.h"
#include "GatewayProcess.h"
#include "GatewayTestClient.h"
#include "MatchingEngine.h"
#include "ParticipantAuth.h"
#include "ReportStore.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

using namespace OrderMatcher;
using Clock = std::chrono::steady_clock;

namespace {

double usSince(Clock::time_point t0) {
    return std::chrono::duration<double, std::micro>(Clock::now() - t0).count();
}

std::string pathIn(const std::string& dir, const char* name) {
    return dir + "/ob_reportstore_bench_" + std::to_string(::getpid()) + "_" + name;
}

void storeAlone(const std::string& dir) {
    GatewayResponse r{};
    r.type = GatewayResponse::Type::TradeNotification;
    std::printf("store alone (%zu-byte records)\n", ReportStore::kRecordBytes);
    for (const size_t k : {size_t{1}, size_t{16}, size_t{256}, size_t{4096}}) {
        const std::string path = pathIn(dir, "alone");
        std::filesystem::remove(path);
        ReportStore s;
        std::string err;
        if (!s.open(path, err)) {
            std::fprintf(stderr, "%s\n", err.c_str());
            std::exit(1);
        }
        const size_t passes = k >= 256 ? 50 : 500;
        double appendUs = 0;
        const auto t0 = Clock::now();
        for (size_t p = 0; p < passes; ++p) {
            const auto a0 = Clock::now();
            for (size_t i = 0; i < k; ++i) s.append(static_cast<ParticipantId>(i % 8), r);
            appendUs += usSince(a0);
            s.flush();
        }
        const double total = usSince(t0);
        std::printf("  k=%5zu  %zu passes  per pass %9.1f us  per report %8.2f us  "
                    "append alone %.3f us/report\n",
                    k, passes, total / passes, total / (passes * k), appendUs / (passes * k));
        std::filesystem::remove(path);
    }
}

OrderRequest order(ParticipantId p, OrderId id, Side side, Quantity qty, OrderType type) {
    OrderRequest r{};
    r.type = OrderRequest::Type::NewOrder;
    r.orderId = id;
    r.participantId = p;
    r.side = side;
    r.price = 100;
    r.qty = qty;
    r.orderType = type;
    r.tif = TimeInForce::GTC;
    return r;
}

// Mean microseconds per IOC: lockstep (pipeline 1) or `pipeline` in flight.
// With `journal`, the engine journals there as the binary does, and with
// `standby` ships that journal to one; with `quorum` nothing leaves before that
// one has synced it too.
double orderPort(const std::string& store, size_t pipeline, size_t iocs,
                 const std::string& journal = "", bool standby = false, bool quorum = false) {
    CommitPoint commit;
    MatchingEngine engine;
    engine.addSymbol(0);
    if (!journal.empty()) {
        std::filesystem::remove(journal);
        if (!engine.enableJournal(journal)) std::exit(1);
    }
    if (quorum) engine.setCommitPoint(&commit);
    ParticipantAuth auth;
    auth.addCredential("maker", "m", {1});
    auth.addCredential("taker", "t", {2});
    TcpGateway gateway(engine);
    gateway.setParticipantAuth(&auth);
    gateway.enableExecutionReports();
    std::string err;
    if (!store.empty() && !gateway.openReportStore(store, err)) {
        std::fprintf(stderr, "%s\n", err.c_str());
        std::exit(1);
    }
    engine.startAsync(1);
    gateway.start(0);
    std::optional<BenchStandby> follower;
    if (standby) follower.emplace(*engine.getJournal(), [&engine] { engine.syncDurableIndex(); },
                                  quorum ? &commit : nullptr);
    TestClient maker, taker;
    GatewayResponse resp{};
    maker.connect(gateway.port());
    taker.connect(gateway.port());
    maker.setRecvTimeout(5);
    taker.setRecvTimeout(5);
    // Answers and reports in V1 framing: these sessions never resume, so their
    // frames are the plain ones whatever the store does.
    GatewayResponseV2 v2{};
    maker.sendLogin("maker", "m");
    maker.recvResponseV2(v2);
    taker.sendLogin("taker", "t");
    taker.recvResponseV2(v2);
    maker.sendOrder(order(1, 1, Side::Sell, 1'000'000'000, OrderType::Limit));
    while (maker.recvResponse(resp) && resp.type != GatewayResponse::Type::Ack) {}
    // The maker never reads its fills: give it a socket the kernel drains.
    const auto t0 = Clock::now();
    size_t sent = 0, answered = 0;
    while (answered < iocs) {
        while (sent < iocs && sent - answered < pipeline)
            taker.sendOrder(order(2, ++sent, Side::Buy, 1, OrderType::IOC));
        if (!taker.recvResponse(resp)) break;
        if (resp.type == GatewayResponse::Type::Ack || resp.type == GatewayResponse::Type::Error)
            ++answered;
    }
    const double us = usSince(t0) / static_cast<double>(iocs);
    follower.reset();
    gateway.stop();
    engine.stopAsync();
    return us;
}

// ── Part 3: the binary ──────────────────────────────────────────────────────

constexpr size_t kSessions = 4;

struct Binary {
    std::string path;
    std::vector<std::string> extra;   // after "--" on our command line
    std::string dir;
};

// One OrderEngine on the first port from 30100 up that it binds, with a maker
// resting on each of kSessions symbols. 0 if it did not boot.
struct Engine {
    pid_t pid{-1};
    uint16_t port{0};
    std::string journal, store;
    ~Engine() {
        if (pid > 0) {
            kill(pid, SIGTERM);
            waitpid(pid, nullptr, 0);
        }
        std::filesystem::remove(journal);
        if (!store.empty()) std::filesystem::remove(store);
    }
};

bool boot(const Binary& b, bool withStore, Engine& e) {
    static uint16_t next = 30100;
    e.journal = pathIn(b.dir, "journal");
    e.store = withStore ? pathIn(b.dir, "store") : "";
    std::filesystem::remove(e.journal);
    if (withStore) std::filesystem::remove(e.store);
    for (int attempt = 0; attempt < 8 && e.pid <= 0; ++attempt) {
        if (next + gwtest::kAdminPortOffset >= 30200) next = 30100;
        e.port = next;
        next += 12;
        std::vector<std::string> args{"--journal", e.journal, "--no-participant-auth",
                                      "--admin-no-auth",
                                      "--port", std::to_string(e.port + gwtest::kAdminPortOffset),
                                      "--symbols", std::to_string(kSessions),
                                      "--threads", std::to_string(kSessions)};
        if (withStore) args.insert(args.end(), {"--report-store", e.store});
        args.insert(args.end(), b.extra.begin(), b.extra.end());
        // The engine's own output goes to a log next to its journal.
        std::fflush(stdout);
        std::fflush(stderr);
        const int out = dup(STDOUT_FILENO), err = dup(STDERR_FILENO);
        const int log = ::open(pathIn(b.dir, "engine.log").c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        dup2(log, STDOUT_FILENO);
        dup2(log, STDERR_FILENO);
        e.pid = gwtest::startEngine(b.path.c_str(), e.port, args);
        dup2(out, STDOUT_FILENO);
        dup2(err, STDERR_FILENO);
        for (const int fd : {out, err, log}) ::close(fd);
    }
    if (e.pid <= 0) return false;
    for (SymbolId s = 0; s < kSessions; ++s) {
        gwtest::Client maker;
        if (!maker.connect(e.port)) return false;
        OrderRequest sell = order(1, 1 + s, Side::Sell, 1'000'000'000, OrderType::Limit);
        sell.symbolId = s;
        GatewayResponse r{};
        if (!maker.send(sell) || !maker.answerFor(sell.orderId, r) ||
            r.type != GatewayResponse::Type::Ack)
            return false;
    }   // the maker disconnects: its reports are undelivered (or stored)
    return true;
}

struct Lat { double mean, p50, p99; };

Lat summarize(std::vector<double> us) {
    std::sort(us.begin(), us.end());
    double sum = 0;
    for (double v : us) sum += v;
    return {sum / static_cast<double>(us.size()), us[us.size() / 2], us[us.size() * 99 / 100]};
}

// `iocs` IOCs on `symbol` as participant `p`, `pipeline` in flight; each
// answer's microseconds since its request was sent, in `lat` when lockstep.
// False if an answer was missing or not an Ack.
bool drive(uint16_t port, SymbolId symbol, ParticipantId p, size_t pipeline, size_t iocs,
           std::vector<double>* lat) {
    gwtest::Client c;
    if (!c.connect(port)) return false;
    size_t sent = 0, answered = 0;
    Clock::time_point at;
    while (answered < iocs) {
        while (sent < iocs && sent - answered < pipeline) {
            OrderRequest ioc = order(p, ++sent, Side::Buy, 1, OrderType::IOC);
            ioc.symbolId = symbol;
            at = Clock::now();
            if (!c.send(ioc)) return false;
        }
        GatewayResponse r{};
        if (!c.next(r)) return false;
        if (r.type == GatewayResponse::Type::Error) return false;
        if (r.type != GatewayResponse::Type::Ack) continue;
        ++answered;
        if (lat && pipeline == 1) lat->push_back(usSince(at));
    }
    return true;
}

void binary(const Binary& b) {
    std::printf("OrderEngine binary (%s%s), journal in %s\n", b.path.c_str(),
                b.extra.empty() ? "" : " + extra arguments", b.dir.c_str());
    constexpr size_t kLockstep = 400, kPipelined = 4000, kPerSession = 200;
    for (const bool withStore : {false, true}) {
        const char* label = withStore ? "--report-store" : "journal only  ";
        {
            Engine e;
            std::vector<double> lat;
            if (!boot(b, withStore, e) || !drive(e.port, 0, 2, 1, kLockstep, &lat)) {
                std::printf("  %s lockstep: FAILED\n", label);
                continue;
            }
            const Lat l = summarize(lat);
            std::printf("  %s lockstep        %zu IOCs  mean %8.1f us  p50 %8.1f us  p99 %8.1f us"
                        "  (%7.0f/s)\n",
                        label, kLockstep, l.mean, l.p50, l.p99, 1e6 / l.mean);
        }
        {
            Engine e;
            if (!boot(b, withStore, e)) {
                std::printf("  %s pipelined: FAILED to boot\n", label);
                continue;
            }
            const auto t0 = Clock::now();
            const bool ok = drive(e.port, 0, 2, 200, kPipelined, nullptr);
            const double us = usSince(t0);
            std::printf("  %s 200 in flight   %zu IOCs  %8.1f us per IOC  (%7.0f/s)%s\n", label,
                        kPipelined, us / kPipelined, 1e6 * kPipelined / us, ok ? "" : "  FAILED");
        }
        {
            Engine e;
            if (!boot(b, withStore, e)) {
                std::printf("  %s %zu sessions: FAILED to boot\n", label, kSessions);
                continue;
            }
            std::vector<std::vector<double>> lat(kSessions);
            std::vector<int> ok(kSessions, 0);
            std::vector<std::thread> sessions;
            const auto t0 = Clock::now();
            for (size_t s = 0; s < kSessions; ++s)
                sessions.emplace_back([&, s] {
                    ok[s] = drive(e.port, static_cast<SymbolId>(s), 2 + s, 1, kPerSession, &lat[s]);
                });
            for (auto& t : sessions) t.join();
            const double us = usSince(t0);
            std::vector<double> all;
            for (const auto& v : lat) all.insert(all.end(), v.begin(), v.end());
            const bool good = std::count(ok.begin(), ok.end(), 1) == static_cast<long>(kSessions);
            const Lat l = summarize(all.empty() ? std::vector<double>{0} : all);
            std::printf("  %s %zu sessions x %zu lockstep, one symbol each  mean %8.1f us  "
                        "p99 %8.1f us  (%7.0f/s all)%s\n",
                        label, kSessions, kPerSession, l.mean, l.p99,
                        1e6 * kSessions * kPerSession / us, good ? "" : "  FAILED");
        }
    }
}

}  // namespace

int main(int argc, char** argv) {
    const std::string dir = argc > 1 ? argv[1] : std::filesystem::temp_directory_path().string();
    if (argc > 2) {
        Binary b{argv[2], {}, dir};
        for (int i = 3; i < argc; ++i)
            if (std::string(argv[i]) != "--") b.extra.emplace_back(argv[i]);
        binary(b);
        return 0;
    }
    storeAlone(dir);
    // ponytail: the maker never reads, so keep each run under the 1 MiB that
    // gets a session reaped plus what the kernel buffers.
    constexpr size_t kIocs = 2000;
    std::printf("order port, %zu IOCs, mean per IOC\n", kIocs);
    for (const size_t pipeline : {size_t{1}, size_t{200}}) {
        const std::string store = pathIn(dir, "port");
        std::filesystem::remove(store);
        const double without = orderPort("", pipeline, kIocs);
        const double with = orderPort(store, pipeline, kIocs);
        std::filesystem::remove(store);
        std::printf("  %s  no store %8.1f us  store %8.1f us  (+%.1f us)\n",
                    pipeline == 1 ? "lockstep " : "200 in flight", without, with, with - without);
        const std::string journal = pathIn(dir, "port_journal");
        const auto journaled = [&](bool standby, bool quorum = false) {
            const double us = orderPort(store, pipeline, kIocs, journal, standby, quorum);
            std::filesystem::remove(store);
            std::filesystem::remove(journal);
            return us;
        };
        const double alone = journaled(false), followed = journaled(true);
        std::printf("  %s  store and journal %8.1f us  and a standby %8.1f us  (%+.1f us)\n",
                    pipeline == 1 ? "lockstep " : "200 in flight", alone, followed, followed - alone);
        const double held = journaled(true, true);
        std::printf("  %s  and waiting for its sync  %8.1f us  (%+.1f us)\n",
                    pipeline == 1 ? "lockstep " : "200 in flight", held, held - alone);
    }
    return 0;
}

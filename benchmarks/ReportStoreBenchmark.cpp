// ReportStoreBenchmark — what the report store's write policy costs (lane
// dropcopy): one pwrite and one sync per pass of the gateway's report pump.
//
// Part 1, the store alone: passes of k reports (append k, flush once), for
// k = 1, 16, 256, 4096: the mean per pass and per report, and append alone.
// Part 2, the order port: one session sending IOCs lockstep against a resting
// maker (each request its own pass), with and without a store; and the same
// IOCs pipelined 200 at a time, so a pass runs many and syncs once.
//
// Usage: ReportStoreBenchmark [directory for the files, default the temp dir]

#include "GatewayTestClient.h"
#include "MatchingEngine.h"
#include "ParticipantAuth.h"
#include "ReportStore.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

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
double orderPort(const std::string& store, size_t pipeline, size_t iocs) {
    MatchingEngine engine;
    engine.addSymbol(0);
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
    gateway.stop();
    engine.stopAsync();
    return us;
}

}  // namespace

int main(int argc, char** argv) {
    const std::string dir = argc > 1 ? argv[1] : std::filesystem::temp_directory_path().string();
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
    }
    return 0;
}

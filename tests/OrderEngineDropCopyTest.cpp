// OrderEngineDropCopyTest — report streams through the real binary (lane
// dropcopy): OrderEngine with --report-store and a drop-copy credential.
//
// A maker rests an order with a resume point and leaves; a taker fills it; the
// drop copy, covering every participant, hears both sides tagged. kill -9 the
// engine the moment the taker hears its fill. On restart, on the same journal
// and store, the maker resumes after the rest and is sent the fill it missed,
// numbered as before the crash; the drop copy's order is refused; /metrics
// counts what happened.
//
// Before, OrderEngine had no store: the maker's fill was dropped and counted,
// and nothing on any port could send it again.
//
// Usage: OrderEngineDropCopyTest <path-to-OrderEngine>

#include "GatewayProcess.h"
#include "GatewayStreamClient.h"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>

#include <sys/stat.h>

using namespace OrderMatcher;
using namespace gwtest;

namespace {

constexpr SymbolId      kSymbol = 1;
constexpr ParticipantId kMaker  = 7;
constexpr ParticipantId kTaker  = 8;

constexpr uint16_t kFirstGatewayPort = 31800;
constexpr uint16_t kFirstAdminPort   = 31850;

pid_t g_engine = -1;

// A failed CHECK aborts: take the engine down with it.
void killEngineOnAbort(int) {
    if (g_engine > 0) kill(g_engine, SIGKILL);
    std::signal(SIGABRT, SIG_DFL);
    std::raise(SIGABRT);
}

struct Ports { uint16_t gateway; uint16_t admin; };

Ports boot(const char* bin, int slot, const std::string& journal, const std::string& store,
           const std::string& creds) {
    for (int i = slot; i < slot + 5; ++i) {
        const Ports p{static_cast<uint16_t>(kFirstGatewayPort + i),
                      static_cast<uint16_t>(kFirstAdminPort + i)};
        g_engine = startEngine(bin, p.gateway,
                               {"--journal", journal, "--report-store", store, "--port",
                                std::to_string(p.admin), "--admin-no-auth",
                                "--participant-credentials", creds, "--symbols", "2",
                                "--threads", "2"});
        if (g_engine > 0) return p;
    }
    CHECK(false, "OrderEngine never opened its order-entry port");
    return {};
}

OrderRequest limit(ParticipantId who, OrderId id, Side side, Price price, Quantity qty) {
    OrderRequest r{};
    r.type          = OrderRequest::Type::NewOrder;
    r.symbolId      = kSymbol;
    r.orderId       = id;
    r.participantId = who;
    r.side          = side;
    r.price         = price;
    r.qty           = qty;
    r.orderType     = OrderType::Limit;
    r.tif           = TimeInForce::GTC;
    return r;
}

long long metric(uint16_t admin, const std::string& name) {
    const std::string body = httpGet(admin, "/metrics");
    const size_t at = body.find("\"" + name + "\":");
    return at == std::string::npos ? -1
                                   : std::strtoll(body.c_str() + at + name.size() + 3, nullptr, 10);
}

void tradeThenKill(const char* bin, const std::string& journal, const std::string& store,
                   const std::string& creds) {
    const Ports p = boot(bin, 0, journal, store, creds);
    Session dropCopy(p.gateway, "audit", "dc-secret");
    {
        Session maker(p.gateway, "maker", "m-secret");
        CHECK(maker.resume(kMaker, 0).r.type == kAck, "resume refused by OrderEngine");
        CHECK(maker.request(limit(kMaker, 1, Side::Sell, 10000, 10)).r.type == kAck, "rest");
        CHECK(maker.await(streamSeq(kMaker, 1)), "the rest was not report 1");
    }
    Session taker(p.gateway, "taker", "t-secret");
    CHECK(taker.request(limit(kTaker, 1, Side::Buy, 10000, 4)).r.type == kAck, "cross");
    CHECK(taker.await([](const Frame& f) { return f.r.type == kTrade; }), "taker fill");
    // Both fills reach the drop copy before the kill: the gateway writes the
    // buyer's report first, so the taker can hold its fill while the seller's
    // copies are still being written.
    CHECK(dropCopy.await([](const Frame& f) {
              return f.tagged && f.stream.participant == kTaker && f.r.type == kTrade;
          }),
          "the drop copy missed the taker's fill");
    CHECK(dropCopy.await(streamSeq(kMaker, 2)), "the drop copy missed the maker's fill");
    // The maker's fill went to the store in the same sync as the taker's, so
    // it survives the kill (restartAndResume replays it).
    kill(g_engine, SIGKILL);
    waitpid(g_engine, nullptr, 0);
    g_engine = -1;
    std::puts("tradeThenKill passed");
}

void restartAndResume(const char* bin, const std::string& journal, const std::string& store,
                      const std::string& creds) {
    const Ports p = boot(bin, 5, journal, store, creds);
    Session maker(p.gateway, "maker", "m-secret");
    const Frame ack = maker.resume(kMaker, 1);
    CHECK(ack.r.type == kAck && ack.r.sequenceId == 2, "the stream did not survive kill -9");
    const std::vector<Frame> missed = maker.take(1);
    CHECK(missed.size() == 1 && missed[0].stream.streamSeq == 2 && missed[0].r.type == kTrade &&
              missed[0].r.orderId == 1 && missed[0].r.orderUpdate.filledQty == 4 &&
              missed[0].r.orderUpdate.remainingQty == 6,
          "the fill missed before the crash was not replayed after it");

    Session dropCopy(p.gateway, "audit", "dc-secret");
    const Frame refused = dropCopy.request(limit(kMaker, 9, Side::Sell, 10000, 1));
    CHECK(refused.r.type == kError, "OrderEngine took an order from a drop copy");
    // The restored rest still trades, and numbering carries on.
    Session taker(p.gateway, "taker", "t-secret");
    CHECK(taker.request(limit(kTaker, 2, Side::Buy, 10000, 6)).r.type == kAck, "cross again");
    CHECK(maker.await(streamSeq(kMaker, 3)), "numbering did not carry on after the restart");
    CHECK(dropCopy.await(streamSeq(kMaker, 3)), "the drop copy missed the live fill");

    CHECK(metric(p.admin, "gatewayResumesServed") == 1, "gatewayResumesServed");
    CHECK(metric(p.admin, "gatewayReportsReplayed") == 1, "gatewayReportsReplayed");
    CHECK(metric(p.admin, "gatewayDropCopySessions") == 1, "gatewayDropCopySessions");
    CHECK(metric(p.admin, "gatewayReportsStored") >= 5, "gatewayReportsStored");
    CHECK(metric(p.admin, "gatewayReportStoreBytes") > 0, "gatewayReportStoreBytes");
    CHECK(metric(p.admin, "gatewayReportStoreFailed") == 0, "gatewayReportStoreFailed");
    // -1 when /metrics does not carry it.
    CHECK(metric(p.admin, "gatewayReportsWithheld") == 0, "gatewayReportsWithheld");
    CHECK(metric(p.admin, "gatewayReportsUndelivered") == 0, "gatewayReportsUndelivered");
    CHECK(stopCleanly(g_engine), "OrderEngine did not stop cleanly");
    g_engine = -1;
    std::puts("restartAndResume passed");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <path-to-OrderEngine>\n", argv[0]);
        return 2;
    }
    std::signal(SIGABRT, killEngineOnAbort);
    const std::string journal = tempJournalPath("ob_engine_dropcopy");
    const std::string store = uniqueTempPath("ob_engine_dropcopy.reports");
    const std::string creds = uniqueTempPath("ob_engine_dropcopy.creds");
    std::remove(journal.c_str());
    std::remove(store.c_str());
    {
        std::ofstream out(creds);
        out << "maker:m-secret:" << kMaker << "\n"
            << "taker:t-secret:" << kTaker << "\n"
            << "audit:dc-secret:*:drop-copy\n";
    }
    chmod(creds.c_str(), 0600);

    tradeThenKill(argv[1], journal, store, creds);
    restartAndResume(argv[1], journal, store, creds);

    std::remove(journal.c_str());
    std::remove(store.c_str());
    std::remove(creds.c_str());
    std::puts("OrderEngineDropCopyTest passed");
    return 0;
}

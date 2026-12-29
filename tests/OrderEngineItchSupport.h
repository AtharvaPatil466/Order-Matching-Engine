#pragma once
//
// OrderEngineItchSupport — what the OrderEngine ITCH end-to-end tests share:
// an engine process booted with the --itch-* flags on a slot of fixed ports,
// its files (credentials, bands, journal, sequence file, store), an order-port
// trader, and the comparison of an ItchFeedClient's books with the admin /book
// view. Included by OrderEngineItchFeedTest.cpp and OrderEngineItchTier2Test.cpp;
// each file has its own port layout.

#include "GatewayProcess.h"
#include "GatewayTestClient.h"
#include "ItchFeedClient.h"
#include "TempPath.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

using namespace OrderMatcher;
using OrderMatcher::testing::ItchFeedClient;

namespace {

constexpr const char*   kUser      = "firm-a";
constexpr const char*   kSecret    = "not-a-real-secret";
constexpr const char*   kSession   = "OBTEST";
constexpr ParticipantId kMaker     = 7;
constexpr ParticipantId kTaker     = 8;
constexpr SymbolId      kSymbols   = 2;
constexpr int           kWaitMs    = 15000;   // a sanitizer run is slow

// Slot `s` of a layout: order entry first+s, admin first+stride+s, the TCP
// retransmission and UDP re-request ports first+2*stride+s (TCP and UDP ports
// are separate, so they share the number), snapshots first+3*stride+s.
struct Layout {
    uint16_t first;
    uint16_t stride;
    int      tries;   // slots tried from the first one given
};

struct Ports {
    uint16_t gateway = 0;
    uint16_t admin = 0;
    uint16_t retransmit = 0;
    uint16_t request = 0;
    uint16_t snapshot = 0;
};

Ports portsAt(const Layout& l, int slot) {
    const auto at = [&](int k) { return static_cast<uint16_t>(l.first + k * l.stride + slot); };
    return {at(0), at(1), at(2), at(2), at(3)};
}

// The feed's services a boot runs, on its slot's ports.
enum Service : unsigned { kRetransmit = 1, kRequest = 2, kSnapshot = 4 };

// One engine process; killed if a check fails before it is stopped.
struct Engine {
    pid_t pid = -1;
    Ports ports;
    const char* binary = ORDER_ENGINE_BIN;
    ~Engine() { kill9(); }
    void kill9() {
        if (pid <= 0) return;
        kill(pid, SIGKILL);
        waitpid(pid, nullptr, 0);
        pid = -1;
    }
    bool stop() {
        const bool clean = gwtest::stopCleanly(pid);
        pid = -1;
        return clean;
    }
};

// What every case's engine shares: credentials, a band per symbol, a journal,
// a sequence file and a retransmission store path (used only by a boot given
// --itch-store), all owned by this process.
struct Files {
    std::string creds = uniqueTempPath("itch_e2e.creds");
    std::string config = uniqueTempPath("itch_e2e.conf");
    std::string journal = gwtest::tempJournalPath("itch_e2e");
    std::string seq = uniqueTempPath("itch_e2e.seq");
    std::string store = uniqueTempPath("itch_e2e.store");

    explicit Files(const std::string& tag) {
        for (std::string* f : {&creds, &config, &journal, &seq, &store}) {
            *f += tag;
            std::remove(f->c_str());
        }
        std::ofstream(creds) << kUser << ":" << kSecret << ":" << kMaker << "," << kTaker << "\n";
        std::ofstream conf(config);
        conf << "log_sink = null\n";
        for (SymbolId s = 0; s < kSymbols; ++s) {
            conf << "instrument." << s << ".min_price = 5000\n"
                 << "instrument." << s << ".max_price = 15000\n";
        }
    }
    ~Files() {
        for (const std::string* f : {&creds, &config, &journal, &seq, &store})
            std::remove(f->c_str());
    }
};

// A file's bytes, and whether it existed, so a failed boot can be undone.
struct Saved {
    bool        existed = false;
    std::string bytes;
};

Saved save(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    return {true, std::string(std::istreambuf_iterator<char>(in), {})};
}

void restore(const std::string& path, const Saved& s) {
    if (!s.existed) {
        std::remove(path.c_str());
        return;
    }
    std::ofstream(path, std::ios::binary | std::ios::trunc) << s.bytes;
}

// Boot on the first slot from `firstSlot` (`layout.tries` tries) whose ports
// are free. An attempt that a taken port refuses may already have started the
// feed, which reserves a sequence block in the seq file and writes the start
// of day to the store: the next slot must find the files as this boot did, or
// a first boot resumes as a restart (a resync per symbol, numbering past the
// reservation) and the store refuses a sequence file behind it.
void boot(Engine& e, const Files& files, uint16_t feedPort, const Layout& layout, int firstSlot,
          unsigned services, const std::vector<std::string>& extra = {}) {
    const Saved seq = save(files.seq);
    const Saved journal = save(files.journal);
    const Saved store = save(files.store);
    for (int slot = firstSlot; slot < firstSlot + layout.tries; ++slot) {
        restore(files.seq, seq);
        restore(files.journal, journal);
        restore(files.store, store);
        const Ports p = portsAt(layout, slot);
        std::vector<std::string> args{
            "--config", files.config, "--journal", files.journal,
            "--port", std::to_string(p.admin), "--admin-no-auth",
            "--participant-credentials", files.creds,
            "--symbols", std::to_string(kSymbols), "--threads", "2",
            "--itch-dest", "127.0.0.1:" + std::to_string(feedPort),
            "--itch-session", kSession, "--itch-seq-file", files.seq};
        if (services & kRetransmit)
            args.insert(args.end(), {"--itch-retransmit-port", std::to_string(p.retransmit)});
        if (services & kRequest)
            args.insert(args.end(), {"--itch-request-port", std::to_string(p.request)});
        if (services & kSnapshot)
            args.insert(args.end(), {"--itch-snapshot-port", std::to_string(p.snapshot)});
        args.insert(args.end(), extra.begin(), extra.end());
        e.pid = gwtest::startEngine(e.binary, p.gateway, args);
        if (e.pid > 0) {
            e.ports = p;
            return;
        }
    }
    FAIL() << "OrderEngine did not boot with the ITCH flags (slots " << firstSlot << "+)";
}

// ── Order entry ────────────────────────────────────────────────────────────

class Trader {
public:
    explicit Trader(uint16_t port) {
        connected_ = c_.connect(port);
        if (!connected_) return;
        c_.setRecvTimeout(10);
        GatewayResponseV2 r{};
        connected_ = c_.sendLogin(kUser, kSecret) && c_.recvResponseV2(r) &&
                     r.response.type == GatewayResponse::Type::Ack;
    }
    bool ok() const { return connected_; }

    // Send and wait for the answer, skipping execution reports.
    bool acked(const OrderRequest& req) {
        GatewayResponseV2 r{};
        if (!c_.sendOrderV2(req, req.orderId) || !c_.recvResponseV2(r)) return false;
        while (r.response.type == GatewayResponse::Type::TradeNotification ||
               r.response.type == GatewayResponse::Type::OrderUpdateNotification) {
            if (!c_.recvResponseV2(r)) return false;
        }
        return r.response.type == GatewayResponse::Type::Ack;
    }

    // Send every order before reading any answer, then wait for an Ack each.
    bool burst(const std::vector<OrderRequest>& reqs) {
        for (const OrderRequest& req : reqs) {
            if (!c_.sendOrderV2(req, req.orderId)) return false;
        }
        size_t acks = 0;
        GatewayResponseV2 r{};
        while (acks < reqs.size()) {
            if (!c_.recvResponseV2(r)) return false;
            if (r.response.type == GatewayResponse::Type::Ack) {
                ++acks;
            } else if (r.response.type != GatewayResponse::Type::TradeNotification &&
                       r.response.type != GatewayResponse::Type::OrderUpdateNotification) {
                return false;
            }
        }
        return true;
    }

private:
    TestClient c_;
    bool connected_ = false;
};

OrderRequest limit(SymbolId s, OrderId id, ParticipantId who, Side side, Price px, Quantity qty) {
    OrderRequest r{};
    r.type = OrderRequest::Type::NewOrder;
    r.symbolId = s;
    r.orderId = id;
    r.participantId = who;
    r.side = side;
    r.price = px;
    r.qty = qty;
    r.orderType = OrderType::Limit;
    r.tif = TimeInForce::GTC;
    return r;
}

OrderRequest iceberg(SymbolId s, OrderId id, Side side, Price px, Quantity qty, Quantity shown) {
    OrderRequest r = limit(s, id, kMaker, side, px, qty);
    r.orderType = OrderType::Iceberg;
    r.displayQty = shown;
    return r;
}

OrderRequest cancel(SymbolId s, OrderId id) {
    OrderRequest r = limit(s, id, kMaker, Side::Buy, 0, 0);
    r.type = OrderRequest::Type::Cancel;
    return r;
}

// Rests on both sides, a partial fill, an iceberg slice consumed and refreshed,
// a cancel. Ids are distinct per symbol. Ten levels a side at most, the
// depth /book shows.
void tradeEverything(Trader& t, SymbolId s) {
    const OrderId b = 1000 * (s + 1);
    ASSERT_TRUE(t.acked(limit(s, b + 1, kMaker, Side::Buy, 10000, 100)));
    ASSERT_TRUE(t.acked(limit(s, b + 2, kMaker, Side::Buy, 9990, 50)));
    ASSERT_TRUE(t.acked(limit(s, b + 3, kMaker, Side::Sell, 10050, 80)));
    ASSERT_TRUE(t.acked(limit(s, b + 4, kTaker, Side::Sell, 10000, 30)));   // partial fill
    ASSERT_TRUE(t.acked(iceberg(s, b + 5, Side::Sell, 10040, 200, 20)));
    ASSERT_TRUE(t.acked(limit(s, b + 6, kTaker, Side::Buy, 10040, 30)));    // slice, refresh, 10
    ASSERT_TRUE(t.acked(cancel(s, b + 2)));
    ASSERT_TRUE(t.acked(limit(s, b + 7, kTaker, Side::Buy, 9980, 40)));
}

// ── /book, and the client's book against it ────────────────────────────────

struct BookSide {
    std::map<Price, Quantity> levels;
    long long orders = 0;
};

// One side of /book's JSON: [{"price":P,"qty":Q,"orders":N},...].
BookSide parseSide(const std::string& body, const std::string& side) {
    BookSide out;
    const size_t open = body.find("\"" + side + "\":[");
    if (open == std::string::npos) return out;
    const size_t close = body.find(']', open);
    for (size_t at = body.find("\"price\":", open); at != std::string::npos && at < close;
         at = body.find("\"price\":", at + 1)) {
        const Price px = std::strtoll(body.c_str() + at + 8, nullptr, 10);
        const size_t q = body.find("\"qty\":", at);
        const size_t n = body.find("\"orders\":", at);
        out.levels[px] = static_cast<Quantity>(std::strtoll(body.c_str() + q + 6, nullptr, 10));
        out.orders += std::strtoll(body.c_str() + n + 9, nullptr, 10);
    }
    return out;
}

// "" when the client's book of `s` equals /book, otherwise what differs.
std::string bookDiff(const ItchFeedClient& client, uint16_t admin, SymbolId s) {
    const std::string body = gwtest::httpGet(admin, "/book?symbolId=" + std::to_string(s));
    if (body.empty()) return "/book did not answer";
    const BookSide bids = parseSide(body, "bids");
    const BookSide asks = parseSide(body, "asks");
    std::string diff;
    if (client.depth(s, Side::Buy) != bids.levels) diff += " bids differ;";
    if (client.depth(s, Side::Sell) != asks.levels) diff += " asks differ;";
    if (static_cast<long long>(client.liveOrders(s)) != bids.orders + asks.orders)
        diff += " client holds " + std::to_string(client.liveOrders(s)) + " orders;";
    return diff.empty() ? diff : "symbol " + std::to_string(s) + ":" + diff + " /book " + body;
}

// Wait for every symbol's book to match /book; the last difference if not.
std::string converge(const ItchFeedClient& client, uint16_t admin) {
    std::string diff;
    ItchFeedClient::waitUntil([&] {
        diff.clear();
        for (SymbolId s = 0; s < kSymbols && diff.empty(); ++s) diff = bookDiff(client, admin, s);
        return diff.empty();
    }, kWaitMs);
    return diff;
}

// A counter from the admin /metrics JSON, or -1 when it is not there.
long long metric(uint16_t admin, const std::string& name) {
    const std::string body = gwtest::httpGet(admin, "/metrics");
    const size_t at = body.find("\"" + name + "\":");
    return at == std::string::npos ? -1
                                   : std::strtoll(body.c_str() + at + name.size() + 3, nullptr, 10);
}

// The same counter from /prometheus ("name value" on a line of its own), or -1.
long long prometheusMetric(uint16_t admin, const std::string& name) {
    const std::string body = "\n" + gwtest::httpGet(admin, "/prometheus");
    const size_t at = body.find("\n" + name + " ");
    return at == std::string::npos ? -1
                                   : std::strtoll(body.c_str() + at + name.size() + 2, nullptr, 10);
}

bool sawEvent(const ItchFeedClient& client, char code, size_t times = 1) {
    return ItchFeedClient::waitUntil([&] {
        const std::vector<char> ev = client.systemEvents();
        return static_cast<size_t>(std::count(ev.begin(), ev.end(), code)) >= times;
    }, kWaitMs);
}

}  // namespace

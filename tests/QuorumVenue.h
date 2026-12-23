#pragma once
// A primary of a quorum without its peers: the engine, order port, report store
// and ITCH feed as OrderEngine wires them, held to a CommitPoint the test moves
// by hand (QuorumAckTest, DeposedPrimaryCannotAckTest, UncommittedNeverLeavesTest).

#include "GatewayStreamClient.h"
#include "ItchVenueFeed.h"
#include "ParticipantAuth.h"
#include "ReplicationQuorum.h"
#include "StandbyNode.h"

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <netinet/in.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace OrderMatcher {
struct TcpGatewayTestAccess {
    static void setStoreSyncWindow(TcpGateway& g, std::function<void()> fn) {
        g.storeSyncWindow_ = std::move(fn);
    }
    static void setTakenWindow(TcpGateway& g, std::function<void()> fn) {
        g.takenWindow_ = std::move(fn);
    }
    static void setMaxHeld(TcpGateway& g, size_t n) { g.maxHeld_ = n; }
};
}  // namespace OrderMatcher

namespace quorumtest {
using namespace OrderMatcher;
using reportflow::NodeFiles;

constexpr ParticipantId kMaker = 1, kTaker = 2;

inline OrderRequest limit(ParticipantId p, OrderId id, Side side, Price px, Quantity qty) {
    OrderRequest r{};
    r.type = OrderRequest::Type::NewOrder;
    r.symbolId = 0;
    r.orderId = id;
    r.participantId = p;
    r.side = side;
    r.price = px;
    r.qty = qty;
    r.orderType = OrderType::Limit;
    r.tif = TimeInForce::GTC;
    return r;
}

// Wait for the work, however slow the build; ctest's TIMEOUT is the limit.
template <typename F>
void until(F&& done) {
    while (!done()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

// One thread stops at arrive() until release(); another waits for it to get there.
struct Hold {
    std::mutex mu;
    std::condition_variable cv;
    bool reached{false}, released{false};
    void arrive() {
        std::unique_lock<std::mutex> lock(mu);
        reached = true;
        cv.notify_all();
        cv.wait(lock, [&] { return released; });
    }
    void awaitArrival() {
        std::unique_lock<std::mutex> lock(mu);
        cv.wait(lock, [&] { return reached; });
    }
    void release() {
        std::lock_guard<std::mutex> lock(mu);
        released = true;
        cv.notify_all();
    }
};

// Where the ITCH feed's datagrams go.
struct Subscriber {
    int fd{-1};
    uint16_t port{0};
    Subscriber() {
        fd = ::socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        CHECK(::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0, "bind");
        socklen_t n = sizeof a;
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &n);
        port = ntohs(a.sin_port);
    }
    ~Subscriber() { ::close(fd); }
    // Every message type waiting on the socket, in order: "SRHA".
    std::string take() {
        std::string types;
        uint8_t b[2048];
        for (ssize_t n; (n = ::recv(fd, b, sizeof b, MSG_DONTWAIT)) > 0;)
            for (size_t at = 20; at + 2 < static_cast<size_t>(n);) {   // MoldUDP64's header
                types += static_cast<char>(b[at + 2]);
                at += 2u + (static_cast<size_t>(b[at]) << 8 | b[at + 1]);
            }
        return types;
    }
    std::string await(size_t atLeast) {
        std::string got;
        until([&] { return (got += take()).size() >= atLeast; });
        return got;
    }
};

struct Venue {
    NodeFiles files;
    CommitPoint commit;
    MatchingEngine engine;
    ParticipantAuth auth;
    Subscriber subscriber;
    std::unique_ptr<ItchVenueFeed> feed;
    TcpGateway gateway{engine};
    std::atomic<uint64_t> passes{0};
    bool stopped{false};

    // `listener`: hears book 0 in the ITCH feed's place, on the same thread.
    explicit Venue(const char* name, bool replicated = true, EventListener* listener = nullptr)
        : files(name) {
        reportflow::configureNode(engine);
        auth.addCredential("maker", "m-secret", {kMaker});
        auth.addCredential("taker", "t-secret", {kTaker});
        auth.addDropCopyCredential("dc-all", "a-secret", {});
        gateway.setParticipantAuth(&auth);
        if (replicated) engine.setCommitPoint(&commit);
        CHECK(reportflow::boot(engine, files.journal, false) == 0, "boot");
        ItchVenueFeedConfig c;
        c.session = "QUORUM";
        c.destIp = "127.0.0.1";
        c.destPort = subscriber.port;
        c.heartbeatIntervalNs = 0;
        feed = std::make_unique<ItchVenueFeed>(c);
        std::string err;
        feed->addBook(*engine.getOrderBook(0));
        CHECK(feed->start(err) && feed->publishStartOfDay({engine.getOrderBook(0)->displayedSnapshot()}, err),
              err.c_str());
        (void)subscriber.await(3);   // S, R, H
        feed->releasePublishThread();
        engine.getOrderBook(0)->setEventListener(listener ? listener : &feed->listener(0));
        gateway.enableExecutionReports();
        CHECK(gateway.openReportStore(files.store, err), err.c_str());
        gateway.setTickHandler([this] { feed->tick(); ++passes; });
        gateway.setLoopEndHandler([this] { feed->releasePublishThread(); });
    }
    void start() {
        engine.startAsync(2);
        CHECK(gateway.start(0), "gateway start");
    }
    void stop() {
        if (stopped) return;
        stopped = true;
        gateway.stop();
        engine.stopAsync();
    }
    ~Venue() {
        engine.setCommitWait(std::chrono::milliseconds(1));
        stop();
    }
    uint16_t port() const { return gateway.port(); }

    // Every record so far is on this node's disk, at least `n` of them, and the
    // event thread has had every chance to tell what it may of them, the report
    // store's sync included. Returns the last one.
    uint64_t settle(uint64_t n = 1) {
        until([&] { return engine.durableIndex() >= n; });
        engine.waitForDrain();
        engine.syncDurableIndex();
        const uint64_t from = passes;
        until([&] { return passes >= from + 12; });
        return engine.durableIndex();
    }
    void commitAll() { commit.advanceTo(settle()); }
};

// The last record a journal file's checkpoint covers.
inline uint64_t covered(const std::string& journal) {
    JournalFileHeader h{};
    FILE* f = std::fopen(journal.c_str(), "rb");
    CHECK(f, "open");
    const size_t n = std::fread(&h, sizeof h, 1, f);
    std::fclose(f);
    return n == 1 ? h.coveredIndex : 0;
}

// Nothing waiting on the socket right now.
inline bool quiet(const Session& s) {
    char b;
    return ::recv(s.c.fd(), &b, 1, MSG_PEEK | MSG_DONTWAIT) < 0;
}

}  // namespace quorumtest

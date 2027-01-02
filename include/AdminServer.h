#pragma once

#include "MatchingEngine.h"
#include "ReplicationLink.h"
#include "StopSignal.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <list>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace OrderMatcher {

// What a replicating node gives its admin port (GET /replication, POST
// /promote). Called on the admin thread, but status() on the probe thread as
// well, for /readyz, which may ask while promote() runs.
struct ReplicationControl {
    std::function<ReplicationIdentity()> identity;
    std::function<ReplicationStatus()> status;
    // Makes a standby the primary: true with the new term, false with why not.
    // It may take as long as opening the order port does.
    std::function<bool(uint64_t& newTerm, std::string& err)> promote;
    // One JSON line for each promotion asked for with the token and for its
    // outcome, synced before it is acted on.
    std::string auditPath;
    // A node of a quorum (--peers): the vote decides a promotion, not the
    // operator's word.
    bool quorum{false};
};

class AdminServer {
public:
    AdminServer(MatchingEngine& engine, uint16_t port);
    ~AdminServer();

    // False if the port could not be served — refused for want of a token,
    // or socket/bind/listen failed. This used to return void and give up
    // with a line on stderr, so a caller could not tell a listening admin
    // port from a missing one, and neither could a test.
    [[nodiscard]] bool start();
    void stop();

    // The port actually bound, which is what the caller asked for unless it
    // asked for 0 and let the OS choose. Meaningful only after a successful
    // start(). Without this, callers that wanted an ephemeral port had to
    // guess one instead and hope nothing else held it.
    uint16_t port() const { return port_; }

    // All endpoints except /health and /readyz require an
    // "Authorization: Bearer <token>" header. Call before start().
    //
    // Authentication is REQUIRED by default: start() refuses to listen
    // unless either a token is set here or setAuthDisabled(true) is called
    // explicitly. The admin surface exposes the full order book (/book),
    // participant risk state, and — when OB_CHAOS_INJECT is on — order
    // injection, on whatever setBindAddress() exposes. An empty-token default
    // meant a deployment that simply forgot to configure a token served all
    // of that to anyone with network reach, silently. Forgetting is now a
    // startup failure rather than an open port.
    void setAdminToken(const std::string& token) { adminToken_ = token; }

    // Explicit opt-out from the auth requirement, for local development and
    // tests. Deliberately verbose and deliberately not the default: running
    // the admin port unauthenticated has to be a decision someone made, not
    // a config they omitted.
    void setAuthDisabled(bool disabled) { authDisabled_ = disabled; }

    // IPv4 address to listen on. Call before start(). Loopback by default: the
    // port used to bind INADDR_ANY, so every interface of the host served the
    // book and risk state (all of it, under setAuthDisabled). A deployment
    // reached from off-box — a published container port, a k8s probe — widens
    // it on purpose, e.g. "0.0.0.0". start() refuses an unparseable address.
    void setBindAddress(const std::string& address) { bindAddress_ = address; }

    // The replication endpoints and gauges (replicationRole and on). Call
    // before start(), once. Without it GET /replication says the node
    // replicates nothing and POST /promote refuses.
    //
    // POST /promote is a security boundary: it makes this node trade. It needs
    // the bearer token, and refuses outright under setAuthDisabled; a body of
    // exactly kPromoteConfirmation, because two nodes cannot tell a dead primary
    // from an unreachable one and phase 1 has no quorum to fence it; a node
    // that is a standby; and one whose primary is not still connected to it.
    // In a quorum the last two are not asked for: the vote moves a majority to
    // the new term first, and the old primary can acknowledge nothing after it.
    static constexpr const char* kPromoteConfirmation = "old primary is dead";
    void setReplication(ReplicationControl control);

    // Readiness gate — false until the caller signals the engine is
    // ready to serve traffic. Flipped via setReady(true) after warm-up
    // (journal replay, risk-limit load, peer handshake, etc.).
    // /readyz returns 200 when ready, 503 otherwise.
    void setReady(bool r) { ready_.store(r, std::memory_order_release); }

    // Asked once the node is ready: null to say so, else the status /readyz
    // answers 503 with ("no_quorum"). Probe thread. Call before start().
    void setReadyCheck(std::function<const char*()> check) { readyCheck_ = std::move(check); }
    // A deposed primary's books may hold records a newer primary cuts, so the
    // views of them (/book, /auction, /audit) answer 503 once this says so.
    void setDeposedCheck(std::function<bool()> deposed) { deposedCheck_ = std::move(deposed); }

    // One more counter or gauge on /metrics, as "name":value, and on
    // /prometheus as an untyped sample of the same name, read on every
    // request from the admin thread (so `read` must be safe there: an atomic).
    // For what the engine does not own: the gateway's report queue, the ITCH
    // feed. Call before start().
    void addMetric(std::string name, std::function<uint64_t()> read) {
        extraMetrics_.emplace_back(std::move(name), std::move(read));
    }
    bool isReady() const { return ready_.load(std::memory_order_acquire); }

    // Requests that may wait for the one being served; the next is refused 503.
    static constexpr size_t kMaxQueued = 16;

private:
    friend struct AdminServerTestAccess;
    // The probe thread accepts, reads each request, and answers /health and
    // /readyz itself, so that neither waits for a read of a busy book, a
    // promotion or a checkpoint. The admin thread serves the rest, one at a time.
    void listenLoop();
    void serveLoop();
    struct Request { int socket; std::string text; };
    bool readRequest(int clientSocket, std::string& request) const;
    void handleRequest(int clientSocket, std::string& request);

    std::string buildHttpResponse(const std::string& body,
                                  const char* contentType = "application/json") const;
    std::string generateMetricsResponse() const;
    std::string generatePrometheusResponse() const;
    std::string generateHealthResponse() const;
    std::string generateOtrResponse(ParticipantId pid) const;
    std::string generateBookResponse(SymbolId sym) const;
    std::string generateAuctionResponse(SymbolId sym) const;
    std::string generateAuditResponse(SymbolId sym) const;
    std::string generateJournalHeadResponse() const;
    std::string generateVersionResponse() const;
    std::string generateReadyzResponse() const;
    // A whole 503 response carrying `body` (buildHttpResponse always says 200).
    static std::string serviceUnavailable(const std::string& body);
    // A whole response with any other status line, e.g. "409 Conflict".
    static std::string httpResponse(const char* status, const std::string& body);
    // AdminReplication.cpp. `from` is the caller's address, for the audit.
    std::string generateReplicationResponse() const;
    std::string handlePromote(const std::string& body, const std::string& from);
    std::string readBook(SymbolId sym, const std::function<std::string()>& read);
    // AdminControls.cpp. `query` names the one change, `from` the caller.
    std::string generateControlsResponse() const;
    std::string handleControls(const std::string& query, const std::string& from);
    // One change to the trading controls, made on a thread of its own: it waits
    // for workers and for the disk, and either may not come back.
    struct ControlChange {
        bool aboutSymbols{false};
        std::string action, target;
        // A block's sweep: its end in each worker's ring (submitKill), 0 where
        // the ring had no room. Read only once `sweepQueued`.
        std::vector<uint64_t> sweepEnds;
        std::atomic<bool> sweepQueued{false};
        std::future<bool> stored;   // last: its destructor waits for that thread
    };
    bool runControl(ControlChange& change, uint64_t id, const std::string& from);
    std::string unsweptWorkers(const ControlChange& change) const;
    bool auditPromotion(const char* event, const std::string& from, const std::string& detail) const;
    // Chaos-only order injection (guarded by OB_CHAOS_INJECT=1 env
    // AND, if OB_CHAOS_TOKEN is set, a matching X-Chaos-Token header).
    // Not exposed unless the env var is set at process start — the
    // gate is checked once in the constructor and cached.
    std::string generateChaosOrderResponse(const std::string& query,
                                           const std::string& token);

    MatchingEngine& engine_;
    uint16_t port_;
    // Written only while listenLoop() does not run.
    int serverSocket_{-1};
    StopSignal stop_;   // ends listenLoop()
    std::atomic<bool> running_{false};
    std::thread listenThread_;
    std::thread serveThread_;
    std::mutex queueMutex_;
    std::condition_variable queueCv_;   // a request came, or running_ fell
    std::deque<Request> queue_;

    // The changes not known to be finished, oldest first. The admin thread's
    // only, and stop()'s once that is joined.
    // ponytail: a thread for each; an operator has a handful at a time.
    std::list<ControlChange> controlChanges_;
    // How long the port waits for a change before it answers 202, and for a read
    // of a book before it answers 503: as long as a checkpoint gives a worker.
    std::chrono::milliseconds stuckWait_{5000};
    // The reads of a book that outlasted stuckWait_. Used as controlChanges_ is.
    std::map<SymbolId, std::future<std::string>> bookReads_;

    // Captured at construction from OB_CHAOS_INJECT — guards the
    // /chaos/order endpoint at parse time. Compiled in unconditionally
    // so the binary is identical across environments; activation is
    // environment-only.
    bool chaosInjectEnabled_{false};

    // Shared-secret token for /chaos/order. Captured from
    // OB_CHAOS_TOKEN at startup. When set AND chaosInjectEnabled_,
    // requests must carry a matching `X-Chaos-Token` header.
    // Empty token = inject open to anyone with network reach
    // (logged as a security warning at startup).
    std::string chaosToken_;

    // Bearer token for all non-/health admin endpoints. Empty is only a
    // legal configuration alongside authDisabled_ — see setAdminToken().
    std::string adminToken_;

    // Explicit "I know this port is unauthenticated" acknowledgement.
    bool authDisabled_{false};

    std::string bindAddress_{"127.0.0.1"};

    std::vector<std::pair<std::string, std::function<uint64_t()>>> extraMetrics_;

    ReplicationControl replication_;   // .status empty: replicates nothing

    // Readiness flag — starts false. Set via setReady(true) once the
    // engine has completed start-up (journal replay, warm-up, etc.).
    std::atomic<bool> ready_{false};
    std::function<const char*()> readyCheck_;
    std::function<bool()> deposedCheck_;
};

} // namespace OrderMatcher

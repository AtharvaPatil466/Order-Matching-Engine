#pragma once

#include "MatchingEngine.h"
#include "ParticipantAuth.h"
#include <string>
#include <string_view>
#include <vector>
#include <thread>
#include <atomic>
#include <unordered_map>
#include <unordered_set>
#include <functional>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <chrono>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <variant>

// POSIX networking
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>

// Event loop: kqueue on macOS, epoll on Linux
#ifdef __APPLE__
#include <sys/event.h>
#define USE_KQUEUE 1
#elif defined(__linux__)
#include <sys/epoll.h>
#define USE_EPOLL 1
#endif

namespace OrderMatcher {

constexpr uint32_t GATEWAY_PROTOCOL_MAGIC = 0x4F424757; // "OBGW"
constexpr uint16_t GATEWAY_PROTOCOL_V1 = 1;
constexpr uint16_t GATEWAY_PROTOCOL_V2 = 2;
constexpr uint32_t GATEWAY_MAX_FRAME_SIZE = 1024 * 1024;
constexpr uint16_t GATEWAY_REQUEST_HEADER_SIZE = 24;
constexpr uint16_t GATEWAY_RESPONSE_HEADER_SIZE = 24;

// Frame kind rides in the V2 header's `flags` word, which was reserved and has
// only ever been sent as zero. Zero still means "this payload is an
// OrderRequest", so every existing client keeps working untouched and no
// version bump is needed. Unknown bits are rejected rather than ignored —
// quietly dropping a flag is how an authenticated frame gets downgraded into
// an unauthenticated one.
constexpr uint32_t GATEWAY_FLAG_LOGIN  = 1u << 0;
// Resume (lane dropcopy): after its login, a session asks for one
// participant's execution reports after a point in that participant's report
// stream; payload GatewayResumeRequest. See "Report streams" below.
constexpr uint32_t GATEWAY_FLAG_RESUME = 1u << 1;
// Heartbeat: a header and no payload. See "Heartbeats" below.
constexpr uint32_t GATEWAY_FLAG_HEARTBEAT = 1u << 2;
constexpr uint32_t GATEWAY_FLAGS_KNOWN =
    GATEWAY_FLAG_LOGIN | GATEWAY_FLAG_RESUME | GATEWAY_FLAG_HEARTBEAT;

#pragma pack(push, 1)
struct GatewayRequestHeader {
    uint32_t magic{GATEWAY_PROTOCOL_MAGIC};
    uint16_t version{GATEWAY_PROTOCOL_V2};
    uint16_t headerSize{GATEWAY_REQUEST_HEADER_SIZE};
    uint32_t payloadSize{sizeof(OrderRequest)};
    uint32_t flags{0};
    uint64_t clientRequestId{0};
};

struct GatewayRequestV2 {
    GatewayRequestHeader header{};
    OrderRequest request{};
};

// Login payload (header.flags & GATEWAY_FLAG_LOGIN). Fixed-width fields rather
// than length-prefixed strings, matching the rest of this protocol; the
// gateway reads them with strnlen, so an unterminated field is truncated, not
// run off the end of.
struct GatewayLoginRequest {
    char user[32];
    char secret[64];
};

struct GatewayLoginV2 {
    GatewayRequestHeader header{};
    GatewayLoginRequest  login{};
};

// Resume payload (header.flags & GATEWAY_FLAG_RESUME, never with LOGIN).
struct GatewayResumeRequest {
    uint64_t participant{0};
    uint64_t afterSeq{0};    // the last stream sequence the client holds; 0 for all
};

struct GatewayResumeV2 {
    GatewayRequestHeader header{};
    GatewayResumeRequest resume{};
};

struct GatewayHeartbeatV2 {
    GatewayRequestHeader header{};
};
#pragma pack(pop)

// Build a login frame. One place knows the wire rules — the flag bit, the
// payload size, and that both fields truncate rather than overrun — so a
// client cannot get them subtly wrong.
inline GatewayLoginV2 makeGatewayLogin(std::string_view user,
                                       std::string_view secret,
                                       uint64_t clientRequestId = 0) {
    GatewayLoginV2 frame{};
    frame.header.payloadSize     = sizeof(GatewayLoginRequest);
    frame.header.flags           = GATEWAY_FLAG_LOGIN;
    frame.header.clientRequestId = clientRequestId;
    user.copy(frame.login.user, sizeof(frame.login.user) - 1);
    secret.copy(frame.login.secret, sizeof(frame.login.secret) - 1);
    return frame;
}

inline GatewayResumeV2 makeGatewayResume(uint64_t participant, uint64_t afterSeq,
                                         uint64_t clientRequestId = 0) {
    GatewayResumeV2 frame{};
    frame.header.payloadSize     = sizeof(GatewayResumeRequest);
    frame.header.flags           = GATEWAY_FLAG_RESUME;
    frame.header.clientRequestId = clientRequestId;
    frame.resume.participant     = participant;
    frame.resume.afterSeq        = afterSeq;
    return frame;
}

inline GatewayHeartbeatV2 makeGatewayHeartbeat(uint64_t clientRequestId = 0) {
    GatewayHeartbeatV2 frame{};
    frame.header.payloadSize     = 0;
    frame.header.flags           = GATEWAY_FLAG_HEARTBEAT;
    frame.header.clientRequestId = clientRequestId;
    return frame;
}

// Heartbeats. A session that sends nothing for 60 s is closed, so one with
// nothing to say sends a GATEWAY_FLAG_HEARTBEAT frame (every 20 s is ample).
// It is answered with an Ack carrying its clientRequestId, orderId and
// sequenceId 0. The Ack takes its place in request order, behind the answers
// of requests sent before it: it says the gateway has dealt with everything
// up to it, not merely that the socket is open. Optional: any frame from a
// logged-in session refreshes the clock, and a client that never sends one is
// treated as before. Like login and resume it is a V2 frame.
//
// On a gateway with participant auth only a logged-in session has a clock to
// refresh. Until its login succeeds a connection has 60 s from its accept,
// whatever it sends; a heartbeat before then is refused with an Error, the
// connection staying up for the login.

// The term in a login's Ack. Its sequenceId is the term of the primary that
// answers, on a node that replicates (docs/HighAvailability.md §7), else 0. A
// term only rises, and a primary of a later one has ended every earlier one:
// what an earlier primary was sent and did not have committed never will be. So
// a client that was given no answer to an order, and then logs in under a
// HIGHER term than the one it sent it in, resumes its reports and reads to the
// number the resume's Ack names. A report that names the order says what became
// of it; if none does, the order does not exist and is sent again. Under the
// same term it is still on its way, and must not be.

// Ack and Error answer the request named by the V2 header's clientRequestId.
// TradeNotification and OrderUpdateNotification are execution reports: sent
// unasked, with clientRequestId 0, to every session that may act for the
// order's participant, once the journal entry behind them is durable. Only
// on a gateway with enableExecutionReports() (OrderEngine's) on an async
// engine. A client reads Type before anything else.
//
//   TradeNotification       one fill of the session's order, to the aggressor
//                           and to each maker. `trade` is the execution, with
//                           the contra side's order and participant zeroed;
//                           `orderUpdate` is this order after it: filledQty is
//                           cumulative, remainingQty the leaves, status
//                           PartiallyFilled or Filled.
//   OrderUpdateNotification every status change of the order: Accepted, a
//                           cancel the engine made (Cancelled for IOC/FOK/
//                           Market remainders, expiry, kill switch, session end;
//                           CancelledBySTP), and Rejected for a new order the
//                           book refused after its Ack. Also the outcome of a
//                           cancel, modify or replace: the order restated, or
//                           its unchanged state with the refusal's reason, or
//                           Rejected/OrderNotFound when there is no such order.
//
// orderId fields are always the client's own id (see gatewayOrderId).
struct GatewayResponse {
    enum class Type : uint8_t {
        Ack = 1,
        TradeNotification = 2,
        OrderUpdateNotification = 3,
        Error = 4
    };

    Type type;
    uint8_t padding[3];
    OrderId orderId;
    RejectReason rejectReason{RejectReason::None};
    uint64_t sequenceId{0};
    Trade trade;
    OrderUpdate orderUpdate;
    char errorMessage[128];
};

// Zero the bytes of a response, `raw`, that belong to no field. A struct copied
// from a stack slot brings that slot's old bytes with it (OrderBook's fill
// buffer is raw storage), and a client may be sent none of this process's
// memory; it also makes the same report the same bytes on every node.
inline void clearReportPadding(void* raw) {
    constexpr size_t kTrade = offsetof(GatewayResponse, trade);
    constexpr size_t kUpdate = offsetof(GatewayResponse, orderUpdate);
    constexpr struct { size_t from, to; } kGaps[] = {
        {offsetof(GatewayResponse, padding), offsetof(GatewayResponse, orderId)},
        {offsetof(GatewayResponse, rejectReason) + sizeof(RejectReason), offsetof(GatewayResponse, sequenceId)},
        {kTrade + offsetof(Trade, auctionCross) + sizeof(bool), kUpdate},
        {kUpdate + offsetof(OrderUpdate, status) + sizeof(OrderStatus), kUpdate + offsetof(OrderUpdate, filledQty)},
        {kUpdate + offsetof(OrderUpdate, rejectReason) + sizeof(RejectReason), kUpdate + offsetof(OrderUpdate, timestamp)},
    };
    for (const auto& gap : kGaps) std::memset(static_cast<char*>(raw) + gap.from, 0, gap.to - gap.from);
}

#pragma pack(push, 1)
struct GatewayResponseHeader {
    uint32_t magic{GATEWAY_PROTOCOL_MAGIC};
    uint16_t version{GATEWAY_PROTOCOL_V2};
    uint16_t headerSize{GATEWAY_RESPONSE_HEADER_SIZE};
    uint32_t payloadSize{sizeof(GatewayResponse)};
    uint32_t flags{0};
    uint64_t clientRequestId{0};
};

struct GatewayResponseV2 {
    GatewayResponseHeader header{};
    GatewayResponse response{};
};
#pragma pack(pop)

// ── Report streams (lane dropcopy) ──────────────────────────────────────────
//
// With a report store (TcpGateway::openReportStore), each participant's
// execution reports form a stream numbered from 1, gap-free, that survives
// restarts: a report is written and synced to the store before it leaves for
// any socket, so a client never holds a number a restart cannot replay.
//
// What decides the numbers. On an engine with a journal a stream is a function
// of that journal: the participant's reports in the order of the records that
// caused them, and within one record in the order the book told them. An update
// no record causes (a post-only or FOK refusal, a cancel of an unknown id) is
// given one, an Outcome record, before anyone hears of it. So a restart makes
// again whatever was journaled and not yet stored (ReportRebuild.h), with the
// same numbers, and any node replaying the journal numbers every stream alike.
// The times in a stored report are its record's.
//
// Resume. After its login a session sends one GATEWAY_FLAG_RESUME frame per
// participant whose missed reports it wants: "after afterSeq". The answer is
// an Ack whose sequenceId is the stream's last number at that moment; then the
// reports afterSeq+1..that number, in order, paced so the backlog never fills
// the session's output; then that participant's live reports, never
// interleaved with the replay. Refused with an Error, the connection staying
// up: before a login, for a participant the credential does not cover, on a
// gateway without participant auth or without a store, and for an afterSeq
// beyond the stream's end (the message names the end: after a store reset
// streams restart at 1, and the client resumes from 0).
// A client drops a participant's reports that reach it between its login and
// that resume's Ack: they are live, sent before the gateway knew of the
// resume, and the replay repeats every one of them past afterSeq.
//
// A burst. With a store, a session owed more reports than its output holds is
// sent the rest from the store as it reads, in order, as after a resume; it
// need not ask. One that takes no byte of what it is owed for the idle timeout
// (60 s) is disconnected, whatever it sends and a drop copy too.
//
// Tagged reports. A session that has had a resume acknowledged, and every
// drop-copy session, receives each report as a V2 frame with
// GATEWAY_RESPONSE_FLAG_STREAM in the header's flags and payloadSize
// sizeof(GatewayResponse) + sizeof(GatewayReportStream): the response, then
// its participant and stream number (0 on a gateway without a store). Every
// other session gets exactly the frames it got before.
//
// Drop copy. A drop-copy credential (ParticipantAuth) logs in like any
// other; its session hears every report of the participants it covers, tagged,
// can resume each, and each order it sends is refused with an Error. It is
// never closed for being silent; any other session is, after 60 s in which it
// sends nothing ("Heartbeats" above).
constexpr uint32_t GATEWAY_RESPONSE_FLAG_STREAM = 1u << 0;

#pragma pack(push, 1)
struct GatewayReportStream {
    uint64_t participant{0};
    uint64_t streamSeq{0};
};

struct GatewayStreamReportV2 {
    GatewayResponseHeader header{};
    GatewayResponse       response{};
    GatewayReportStream   stream{};
};
#pragma pack(pop)

// The text a client sees after "Rejected: " for each reason.
const char* rejectReasonToString(RejectReason reason);

// Order ids on this port belong to the participant that sent them (MIDS-3).
// The book sees (participant << 54) | clientId, so two participants' ids can
// never meet in a book: one cannot probe which ids another has live, squat an
// id to have the owner's order refused, or reach another's order by id. Every
// id the gateway sends back is the client's own. A client id above
// kMaxClientOrderId, or a participant id at or above kMaxParticipants, is
// refused on every request type.
constexpr unsigned kClientOrderIdBits = 54;
constexpr OrderId kMaxClientOrderId = (OrderId{1} << kClientOrderIdBits) - 1;
static_assert(kMaxParticipants <= (ParticipantId{1} << (64 - kClientOrderIdBits)),
              "a participant id must fit above the client's order id");
constexpr OrderId gatewayOrderId(ParticipantId participant, OrderId clientId) {
    return (participant << kClientOrderIdBits) | clientId;
}
constexpr OrderId clientOrderId(OrderId gatewayId) { return gatewayId & kMaxClientOrderId; }
constexpr ParticipantId gatewayOrderOwner(OrderId gatewayId) {
    return gatewayId >> kClientOrderIdBits;
}

struct TcpGatewayTestAccess;

// Turns what a book tells into the execution reports its owners get, keeping
// each live order's cumulative and leaves on the way. The order port's event
// thread runs one over live events, a restart one over the replayed journal's
// (ReportRebuild.h), so both make the same report of the same event.
class ExecutionReports {
public:
    struct Report { ParticipantId participant{0}; GatewayResponse resp{}; };
    // An order already resting: its fills are counted from here.
    void rest(SymbolId symbol, OrderId id, Quantity cum, Quantity leaves) {
        legs_[symbol][id] = Leg{cum, leaves};
    }
    // `own`'s side of `t`. `recordTime`, if not 0, replaces the event's time.
    Report fill(const Trade& t, OrderId own, Side side, uint64_t recordTime = 0);
    Report update(const OrderUpdate& u, SymbolId symbol, uint64_t recordTime = 0);

private:
    friend struct TcpGatewayTestAccess;

    // An order's cumulative and leaves, as its events have told them.
    struct Leg { Quantity cum{0}; Quantity leaves{0}; };
    // By symbol, then order: a book scopes ids by symbol, and one participant
    // may use an id on two. An order's entry ends with its last update; one lost
    // to a full queue (reportsDropped) leaves its entry until a restart.
    std::unordered_map<SymbolId, std::unordered_map<OrderId, Leg>> legs_;
};

class ReportStore;

class TcpGateway {
public:
    explicit TcpGateway(MatchingEngine& engine);
    ~TcpGateway();

    TcpGateway(const TcpGateway&) = delete;
    TcpGateway& operator=(const TcpGateway&) = delete;

    // IPv4 address to listen on. Call before start(); start() refuses one that
    // does not parse. Loopback by default: the port speaks no TLS, so a client
    // off this host comes through a TLS sidecar (deploy/tls), and OrderEngine
    // refuses any other address unless --gateway-allow-plaintext.
    void setBindAddress(const std::string& address) { bindAddress_ = address; }

    bool start(uint16_t port, int backlog = 128);
    // Answers what was read, closes every session and returns true. False when a
    // worker finished none of the requests it was given for kStopWait, or one sync
    // of the report store took that long: it is wedged, or its disk is. Requests it
    // has not finished are then not answered, reports not stored are not sent,
    // sessions are left open, and the process should end at once without a final
    // checkpoint (std::_Exit; as after a kill -9, the journal has every
    // acknowledged order). MatchingEngine::stopAsync() waits for that worker
    // without a bound. A checkpoint after stop() waits for the store no longer
    // either: it is refused, and stop() returns false again. A later stop() tries
    // again; the destructor does so until it succeeds, since the workers and the
    // event thread use this object.
    bool stop();
    bool isRunning() const { return running_; }
    uint16_t port() const { return port_; }
    size_t clientCount() const {
        std::lock_guard<std::mutex> lock(clientsMutex_);
        return clients_.size();
    }

    // IP whitelist: if empty, all IPs allowed. If non-empty, only listed IPs accepted.
    void addAllowedIP(const std::string& ip) {
        struct in_addr addr;
        if (inet_pton(AF_INET, ip.c_str(), &addr) == 1) {
            allowedIPs_.insert(addr.s_addr);
        }
    }

    void clearAllowedIPs() { allowedIPs_.clear(); }

    // H7: install the credential store. With one configured, a connection must
    // send a login frame (GATEWAY_FLAG_LOGIN) before any order, and may only
    // act as a participant its credential covers. With none, the gateway keeps
    // the pre-H7 behaviour and takes req.participantId on trust.
    void setParticipantAuth(const ParticipantAuth* auth) { auth_ = auth; }

    // On a node that replicates, before start(): the term it is primary of, for
    // the login's answer ("The term in a login's Ack" above).
    void setTerm(uint64_t term) { term_ = term; }

    // Tell participants what happened to their orders (fills, engine cancels,
    // post-ack rejects), and hold the books' existing listener (the market-
    // data feed) to the same rule. Call once, after replay and after the
    // books' listeners are set, and BEFORE engine.startAsync(): it installs a
    // listener on every book and the engine's step-end hook.
    //
    // A worker never writes a socket. What a request produces goes into one
    // preallocated queue; at the end of the request the worker syncs the
    // journal (a no-op under Immediate) and marks the request's events
    // releasable, or withheld if the journal halted. This thread delivers
    // them in order. A session that does not read is disconnected when its
    // queued output reaches kMaxWriteBufBytes; a full queue drops and counts.
    // Sync engines are untouched: their own DurabilityGate covers them.
    //
    // A dropped event of a book with a downstream marks that book: at its
    // worker's next step end that is durable, the gateway cuts the book's
    // displayed state under its lock (OrderBook::displayedSnapshotLocked) and
    // queues it, still under that lock, as a BookSnapshotEvent for the
    // downstream. Every event of the book queued before it happened before the
    // cut, every one after it after, so the snapshot reaches the feed in order.
    // If it cannot be queued the book stays marked. A book whose worker runs no
    // further request waits for its worker's next step end: the expiry sweep's
    // (startExpiryTimer), which OrderEngine runs. Execution reports lost to a
    // full queue stay lost.
    //
    // `queueSlots`: the report queue's size, a power of two. Smaller than the
    // default only in tests that need it to overflow.
    void enableExecutionReports(size_t queueSlots = kReportQueueSlots);

    uint64_t reportsDropped() const { return reportsDropped_.load(std::memory_order_relaxed); }
    // Snapshots queued for a feed that lost events (queued, not necessarily
    // delivered: a later refused write withholds it like any event).
    uint64_t snapshotsQueued() const { return snapshotsQueued_.load(std::memory_order_relaxed); }
    // Books whose feed lost events and has no snapshot queued yet.
    uint64_t booksAwaitingResync() const {
        return booksAwaitingResync_.load(std::memory_order_relaxed);
    }
    uint64_t reportsWithheld() const { return reportsWithheld_.load(std::memory_order_relaxed); }
    uint64_t reportsUndelivered() const {
        return reportsUndelivered_.load(std::memory_order_relaxed);
    }

    // Report streams ("Report streams" above). Back them with the store at
    // `path`, created if absent; call after enableExecutionReports() and before
    // engine.startAsync(). False, with `error` saying why, when the file cannot
    // be used. Without one, reports to an absent session are lost and resume is
    // refused. It takes the store as it is: a caller that replays a journal
    // opens the store itself, brings it up to the journal (ReportRebuild.h) and
    // hands it to adoptReportStore.
    //
    // On an engine with a journal, reports are then released in journal order
    // ("Report streams"), a full report queue spills instead of dropping, and a
    // checkpoint waits until the reports of the records it drops are stored.
    bool openReportStore(const std::string& path, std::string& error);
    bool adoptReportStore(std::unique_ptr<ReportStore> store, std::string& error);
    // Reports in the store (this run's and earlier runs'), its size in bytes,
    // and whether it has failed: from then on reports are withheld and every
    // request is refused until a restart.
    uint64_t reportsStored() const;
    uint64_t reportStoreBytes() const;
    bool reportStoreFailed() const;
    // Fails the store if its file is no longer under its name; false once it has
    // failed. Any thread, once the store is open.
    bool checkReportStoreFile();
    // The number of the store sync running now, from 1, or 0. Any thread.
    uint64_t reportStoreSyncInProgress() const;
    uint64_t resumesServed() const { return resumesServed_.load(std::memory_order_relaxed); }
    uint64_t reportsReplayed() const { return reportsReplayed_.load(std::memory_order_relaxed); }
    uint64_t dropCopySessions() const { return dropCopySessions_.load(std::memory_order_relaxed); }

    // Quorum replication (MatchingEngine::setCommitPoint, taken up by
    // adoptReportStore; docs/HighAvailability.md 5.2). Nothing then leaves for a
    // record above the commit index: no answer, no report (to an owner, a drop
    // copy or the store) and no event to a market-data feed. All of them leave
    // through releaseInJournalOrder, so one bound holds them all.
    //   No quorum: requests wait, at most kMaxWaitingAnswers per session, and
    //   kMaxHeld events and requests in all; past that each is refused
    //   (QueueBackpressure). Feeds go quiet (heartbeats go on).
    //   Deposed: every frame is refused and nothing more is released, answers
    //   already waiting included. The process then exits (QuorumGate.h).
    //   Stopping: what a quorum has not taken within the engine's commit wait is
    //   not answered.
    // It needs a report store and a journal; start() fails without them.
    //
    // Records durable here that no quorum has yet; how long the commit index has
    // stood still with any waiting; answers waiting. All 0 without a commit
    // point. Any thread, as of the event thread's last pass.
    uint64_t recordsUncommitted() const { return uncommitted_.load(std::memory_order_relaxed); }
    uint64_t commitStalledMs() const { return commitStalledMs_.load(std::memory_order_relaxed); }
    uint64_t answersWaiting() const { return answersWaiting_.load(std::memory_order_relaxed); }
    bool deposed() const { return commit_ && commit_->deposed(); }

private:
    friend struct TcpGatewayFuzzAccess;  // fuzz/fuzz_gateway_engine.cpp drives feedBytes
    friend struct TcpGatewayTestAccess;  // DaySweepWorkerTest, GatewayPipelineTest: the seams below

    // Per-client state for partial read buffering and write queueing
    struct ClientState {
        std::vector<char> readBuf;
        size_t readPos{0};
        struct sockaddr_in addr;
        // Write-side output buffering. Bounded: a client that stops reading
        // must not be able to make the gateway queue unbounded memory on its
        // behalf (writeBufOverflowed marks it for reaping).
        std::vector<char> writeBuf;
        bool writeBufOverflowed{false};
        // When the client last took a byte of writeBuf, or writeBuf began to fill.
        std::chrono::steady_clock::time_point lastDrained;
        // Idle timeout tracking
        std::chrono::steady_clock::time_point lastActivity;
        uint16_t protocolVersion{GATEWAY_PROTOCOL_V1};
        uint64_t lastClientRequestId{0};
        // Who this connection proved it is. Default-constructed permits
        // nothing, so a session that never logged in fails closed.
        AuthorizedIdentity identity;
        // With auth off, the participants this session has claimed: its
        // execution reports are theirs.
        std::vector<ParticipantId> claimed;
        // Reports go out tagged with their stream (a resume was acknowledged,
        // or a drop copy logged in).
        bool tagged{false};
        // Participants whose stream this session is catching up on, after a
        // resume or because it was owed too much at once (sendReport): their
        // live reports wait in the store until `next` passes its end.
        struct Replay { ParticipantId participant; uint64_t next; };
        std::vector<Replay> replays;
        // Acks at the durable point (D7): what this session is owed, in the
        // order it was owed. An answer whose request is not yet durable waits
        // here, and every answer after it waits behind it, so answers keep
        // their requests' order. A report waits only behind a frame already
        // held (heldFrames()): its own request's answer was released before
        // it, so if that answer is not out it is held. (A kill switch's alone
        // comes after: its cancels go out as each worker makes them, its Ack
        // once all have.) A report never waits
        // behind a later request's answer alone: a session that pipelines
        // always has one waiting, and would buffer every report here.
        // Each frame keeps the framing of its moment.
        struct Owed {
            bool waiting{false};          // an answer awaiting its step end
            uint64_t answerNo{0};
            GatewayResponse resp{};
            uint64_t clientRequestId{0};
            uint16_t version{GATEWAY_PROTOCOL_V1};
            bool hasStream{false};
            GatewayReportStream stream{};
        };
        std::deque<Owed> owed;
        size_t waiting{0};                // answers in `owed` still waiting
        uint64_t answersOwed{0};          // numbers this session's answers
        uint64_t connId{0};               // tells a reused fd from this session
        bool readsPaused{false};          // kMaxWaitingAnswers reached
        bool writeArmed{false};           // epoll: EPOLLOUT is registered
        // Frames in `owed` released but held behind a waiting answer.
        size_t heldFrames() const { return owed.size() - waiting; }
    };

    // One event a worker produced, or the end of one request (StepEnd).
    struct Report {
        enum class Kind : uint8_t { Trade, Update, MarketData, BookVisible, Uncross,
                                    TradingState, Snapshot, StepEnd };
        Kind kind{Kind::StepEnd};
        // StepEnd: did it sync (it may defer to the worker's next one), and if
        // so may every request up to it on this worker be shown?
        bool synced{false};
        bool durable{false};
        uint32_t worker{0};
        SymbolId symbol{0};            // the book an event came from
        uint64_t taken{0};             // StepEnd: requestsTaken(worker) there
        // In journal order (ordered_): the record that caused the event and its
        // time; for a StepEnd, `index` is the step's last record and `first`
        // its first. `control`: of a request no client awaits.
        uint64_t index{0};
        uint64_t first{0};
        uint64_t time{0};
        bool control{false};
        EventListener* downstream{nullptr};
        // ponytail: a snapshot rides the ring by value; its orders stay
        // allocated in the slot until the ring laps it. Rare, so no pool.
        std::variant<Trade, OrderUpdate, MarketDataUpdate, BookVisibleUpdate, UncrossReport,
                     TradingStateUpdate, BookSnapshotEvent> event;
    };

    // Installed on each book: hands its events to the gateway's queue.
    struct BookTap : EventListener {
        TcpGateway* gw{nullptr};
        SymbolId symbol{0};
        OrderBook* book{nullptr};
        EventListener* downstream{nullptr};
        // An event of this book was dropped: its downstream needs a snapshot.
        // Set and cleared on the book's worker, the only thread that emits its
        // events; atomic because every worker's step end scans every tap.
        std::atomic<bool> resync{false};
        void onTrade(const Trade& t) override { gw->capture(*this, Report::Kind::Trade, t); }
        void onOrderUpdate(const OrderUpdate& u) override {
            gw->capture(*this, Report::Kind::Update, u);
        }
        void onMarketData(const MarketDataUpdate& u) override {
            gw->capture(*this, Report::Kind::MarketData, u);
        }
        void onBookVisible(const BookVisibleUpdate& u) override {
            gw->capture(*this, Report::Kind::BookVisible, u);
        }
        void onUncross(const UncrossReport& r) override {
            gw->capture(*this, Report::Kind::Uncross, r);
        }
        void onTradingState(const TradingStateUpdate& u) override {
            gw->capture(*this, Report::Kind::TradingState, u);
        }
    };

    // One worker's reports on their way to journal order (ordered_).
    struct Mark { uint64_t first, last, taken; bool synced, durable; };   // an ended step
    struct alignas(64) Lane {
        // The worker's: how many events and step ends it has handed over, and,
        // when the queue was full, those since (in order, under mu).
        std::atomic<uint64_t> pushed{0};
        uint64_t lastIndex{0};
        std::atomic<bool> spilling{false};
        std::mutex mu;
        std::vector<Report> spill;     // under mu
        uint64_t spillFrom{0};         // under mu: `pushed` when it began
        // The event thread's: what it took and has not released.
        uint64_t popped{0};
        uint64_t seenIndex{0};         // of the last item taken
        uint64_t endedIndex{0};        // of the last step end taken
        bool inControl{false};         // the last item taken is of a control step
        std::deque<Report> events;
        std::deque<Mark> steps;
    };
    Lane& lane(size_t worker);
    // Worker: hand one over, never dropping it.
    void enqueueOrdered(Report& r);
    // Event thread: take what the workers handed over, then answer, number and
    // deliver everything the watermark has passed.
    void takeOrdered();
    void take(Lane& l, Report& r);
    void releaseInJournalOrder();
    // Any thread: true once every report of the records through `index` is
    // stored; false when that cannot be (a failed store, a halted journal).
    bool storeReportsThrough(uint64_t index);

    template <typename E>
    void capture(BookTap& tap, Report::Kind kind, const E& e);
    void onStepEnd(size_t worker);
    // Worker thread, at a durable step end: queue a snapshot of each of this
    // worker's books awaiting one.
    void queueResyncs(size_t worker);
    void pumpReports();
    // The request ending at a.target in `worker`'s ring is owed its answer.
    struct Awaited;
    void await(size_t worker, Awaited a);
    // A synced step end of `worker` covers every request up to `taken`: their
    // answers go out, Ack if `durable`, else Error (JournalHalted).
    void releaseAnswers(size_t worker, uint64_t taken, bool durable);
    // One waiting answer goes out, as `refused` if that is not None.
    void settleAnswer(int fd, uint64_t connId, uint64_t answerNo, RejectReason refused);
    // The last record that may be told: `durable`, or less while a quorum lags.
    uint64_t releasePoint(uint64_t durable) const {
        return commit_ ? std::min(durable, commit_->committed()) : durable;
    }
    void noteCommitState(uint64_t durable, uint64_t point);
    // stop(): wait for the event loop to end (`loop`), or else for the workers to
    // finish what is queued now. False: kStopWait went by with none of it done.
    bool awaitStop(bool loop);
    bool answerWhatWasRead();
    // Synced step ends a full queue dropped, released as if they had arrived.
    void releaseLostStepEnds();
    // Write what `state` is owed up to its first answer still waiting.
    void flushOwed(int fd, ClientState& state);
    void resumePausedReads();
    void setReadInterest(int fd, ClientState& state, bool on);
    void deliver(const Report& r);
    void sendToParticipant(ParticipantId p, const GatewayResponse& resp);
    // Event thread, each pass: send the reports of a store sync that has
    // finished, then hand what was released since to the next sync.
    void releaseReports();
    // The store-sync thread: one sync per flush the event thread begins.
    void storeSyncLoop();
    // After the event thread has stopped: finish the sync in flight, then store
    // and send what is left (44b610a). False: a sync took kStopWait.
    bool drainReportStore();
    void sendReport(ParticipantId p, const GatewayResponse& resp, uint64_t streamSeq);
    // Event thread, each pass: feed catching-up sessions from the store.
    void pumpReplays();
    bool serves(const ClientState& state, ParticipantId p) const;
    // Every place a session gains or loses participants keeps sessionsOf_ and
    // hearsAll_ to it: a login, a first claim, removeClient.
    void indexIdentity(int fd, const ClientState& state);
    void indexParticipant(int fd, ParticipantId p);
    void unindex(int fd, const ClientState& state);
    void reapOverflowed();

    // What one framed request turned out to be. The two payloads are small and
    // a connection sends at most a handful of logins, so they sit side by side
    // rather than in a variant.
    struct DecodedFrame {
        enum class Kind { Order, Login, Resume, Heartbeat };
        Kind                 kind{Kind::Order};
        OrderRequest         order{};
        GatewayLoginRequest  login{};
        GatewayResumeRequest resume{};
    };

    void eventLoop();
    void handleAccept();
    void handleClientData(int fd);
    // Frame + decode + submit every whole frame currently buffered in `state`.
    // Extracted from handleClientData so kernel and kernel-bypass transports
    // share one framer. Returns false if the client was removed (caller stops).
    bool feedBytes(int fd, ClientState& state);
    void processMessage(int fd, ClientState& state, const OrderRequest& req);
    static GatewayResponse answerTo(OrderId clientId, const SubmitResult& result);
    // Returns false when the connection must be closed. It does NOT remove the
    // client itself: feedBytes still holds a reference into clients_ for this
    // fd, so the caller does the removal once it is done with `state`.
    bool handleLogin(int fd, ClientState& state, const GatewayLoginRequest& login);
    void handleResume(int fd, ClientState& state, const GatewayResumeRequest& resume);
    void handleHeartbeat(int fd, const ClientState& state);
    void refuseDeposed(int fd, const DecodedFrame& frame);
    // With auth on, a connection that has not logged in is not kept alive by
    // what it sends.
    bool refreshesIdleClock(const ClientState& state) const {
        return !(auth_ && auth_->enabled()) || state.identity.valid();
    }
    void removeClient(int fd);
    // `unsolicited`: an execution report, sent with clientRequestId 0;
    // `stream`: and tagged with its stream (GATEWAY_RESPONSE_FLAG_STREAM).
    // An answer behind one still waiting, or a report behind a held frame,
    // waits too (ClientState::owed).
    bool sendResponse(int fd, const GatewayResponse& resp, bool unsolicited = false,
                      const GatewayReportStream* stream = nullptr);
    // Frame and write one response now, as `version` frames it.
    bool writeResponse(int fd, ClientState& state, const GatewayResponse& resp,
                       uint16_t version, uint64_t clientRequestId,
                       const GatewayReportStream* stream);
    bool decodeFrame(ClientState& state, uint32_t msgLen, DecodedFrame& out,
                     GatewayResponse& errorResp);
    bool isIPAllowed(uint32_t ip) const;
    void flushWriteBuffer(int fd);
    void checkIdleTimeouts();

    static void setNonBlocking(int fd);
    void addToEventLoop(int fd);
    void addWriteToEventLoop(int fd);
    void removeWriteFromEventLoop(int fd);
    void removeFromEventLoop(int fd);
    void wakeEventLoop();
    // Run a pass now: a store sync finished (any thread). Coalesced: one byte
    // until the event thread has taken it.
    void wakeForWork();

    MatchingEngine& engine_;
    int listenFd_;
    int evFd_;           // kqueue or epoll fd
    uint16_t port_{0};
    std::string bindAddress_{"127.0.0.1"};
    std::atomic<bool> running_;
    std::thread eventThread_;

    std::unordered_map<int, ClientState> clients_;
    mutable std::mutex clientsMutex_;
    // Event thread: the sessions a participant's reports may go to, so a report
    // does not look at every session, and the drop copies of every participant.
    // serves() still decides.
    std::unordered_map<ParticipantId, std::vector<int>> sessionsOf_;
    std::vector<int> hearsAll_;
    std::unordered_set<uint32_t> allowedIPs_;  // IPv4 addresses in network byte order

    // Graceful shutdown: self-pipe to wake event loop
    int shutdownPipe_[2] = {-1, -1};
    // How long stop() lets the workers go without finishing a request, or the
    // report store without finishing a sync. Only a disk
    // sync can hold a sound worker for long: Linux gives one disk command 30 s
    // before it resets the device and tries again, so a sync that ends well can
    // take longer than that. Twice it, and under the 90 s systemd waits before it
    // kills. Each request finished starts it again: a long queue is not a wedge.
    static constexpr std::chrono::seconds kStopWait{60};
    std::chrono::milliseconds stopWait_{kStopWait};   // less only in a test
    std::atomic<bool> loopEnded_{false};
    bool stopCutShort_{false};          // stop() has work left; under standInMu_
    // Work for the event thread (wakeForWork): a byte here runs a pass.
    int wakePipe_[2] = {-1, -1};
    std::atomic<bool> wakePending_{false};

    // Idle timeout (default 60 seconds)
    const ParticipantAuth* auth_{nullptr};
    uint64_t term_{0};   // setTerm
    std::chrono::seconds idleTimeout_{60};

    // Ceiling on one client's queued outbound bytes. A slow reader is not
    // idle: it keeps sending, refreshing lastActivity. With a report store its
    // reports stop at kReplayHighWater and wait there, and one that takes
    // nothing for the idle timeout is cut; without one this is the only bound.
    // ponytail: fixed byte cap, no per-client tuning until a deployment needs it.
    static constexpr size_t kMaxWriteBufBytes = 1u << 20;  // 1 MiB
    // A replay tops a session's output up to half the cap, so the live reports
    // of its other participants still fit, and reads at most this many reports
    // per session per pass, so one long backlog cannot hold the event thread.
    static constexpr size_t kReplayHighWater = kMaxWriteBufBytes / 2;
    static constexpr size_t kReplayPerPass = 4096;
    // Released reports that begin a store sync mid-pass if none is running.
    static constexpr size_t kMaxReleasedPerSync = 4096;

    std::function<void()> tick_;
    std::function<void()> loopEnd_;

    // Execution reports (enableExecutionReports). The queue is filled by the
    // workers and drained by the event thread; the rest is event-thread only.
    // ponytail: one queue for every worker, per-worker rings if it contends.
    static constexpr size_t kReportQueueSlots = 1u << 15;
    std::unique_ptr<MpscQueue<Report>> reports_;
    std::vector<std::unique_ptr<BookTap>> taps_;
    std::vector<std::vector<Report>> held_;            // per worker, awaiting a synced StepEnd

    // Acks at the durable point (D7); event thread only, the lost list aside.
    // A request accepted on an async engine is answered when a synced step end
    // of its worker covers it (Report::taken >= its target), in its session's
    // order. Per worker, in submission order. A kill switch waits on every
    // worker; they share one Sweep, and the last to end settles the answer.
    struct Sweep { size_t left; RejectReason refused; };
    struct Awaited {
        int fd; uint64_t connId; uint64_t answerNo; uint64_t target;
        std::shared_ptr<Sweep> sweep;
    };
    std::vector<std::deque<Awaited>> awaited_;
    size_t sweepShares_{0};             // in awaited_ beyond one for each answer
    CommitPoint* commit_{nullptr};      // set before the workers start
    // Events and ended requests taken and not released, over every worker: what
    // a lost quorum makes this process hold. About 300 bytes each.
    static constexpr size_t kMaxHeld = 1u << 18;
    size_t maxHeld_{kMaxHeld};          // less only in a test
    size_t heldItems_{0};
    uint64_t lastPoint_{0};
    std::chrono::steady_clock::time_point pointMovedAt_{};
    std::atomic<uint64_t> uncommitted_{0};
    std::atomic<uint64_t> commitStalledMs_{0};
    std::atomic<uint64_t> answersWaiting_{0};
    // Per worker: the latest synced step end seen, and whether it was durable.
    std::vector<uint64_t> syncedThrough_;
    std::vector<uint8_t> syncedDurable_;
    std::vector<int> resumeReads_;      // sessions to read again after this pump
    uint64_t nextConnId_{1};
    // A synced step end the queue had no room for: the worker files it here.
    struct LostStepEnd { uint32_t worker; uint64_t taken; bool durable; };
    std::mutex lostMu_;
    std::vector<LostStepEnd> lost_;     // under lostMu_
    std::atomic<uint64_t> stepEndsLost_{0};
    uint64_t stepEndsLostSeen_{0};
    // A session with this many answers waiting is not read until half have
    // gone out, so a client that pipelines without bound is slowed by TCP, as
    // when each request was answered before the next was read, rather than
    // filling the workers' rings (their overflow answers QueueBackpressure).
    static constexpr size_t kMaxWaitingAnswers = 256;
    // Under a batching journal a step end defers its sync while its worker's
    // next request is already queued, at most this many in a row.
    static constexpr uint32_t kMaxDeferredSyncs = 64;
    ExecutionReports builder_;
    std::atomic<uint64_t> reportsDropped_{0};
    std::atomic<uint64_t> reportsWithheld_{0};
    std::atomic<uint64_t> reportsUndelivered_{0};
    std::atomic<uint64_t> snapshotsQueued_{0};
    std::atomic<uint64_t> booksAwaitingResync_{0};

    // Report streams (openReportStore); event thread only, counters and the
    // sync handoff aside. A report is stored before any socket sees it: it
    // waits in released_ until a flush takes it, then in syncing_ until that
    // flush is synced (on storeSync_) and ended, and goes out in release order.
    // One flush in flight; one sync covers whatever was released while the
    // previous one ran.
    //
    // Journal order (ordered_: a store and a journal). The event thread releases
    // the workers' events merged by record index, up to a watermark no event
    // still to come can be under (releaseInJournalOrder). storedThrough_ is the
    // index through which every report is on disk.
    bool ordered_{false};               // set before the workers start
    std::once_flag lanesOnce_;
    std::unique_ptr<Lane[]> lanes_;
    size_t laneCount_{0};
    uint64_t haltedAt_{MatchingEngine::kNeverDurable};   // nothing from here on is released
    uint64_t releasedThrough_{0};
    uint64_t syncingThrough_{0};
    std::atomic<uint64_t> storedThrough_{0};
    // Held by whoever stands in for the event thread: start() and stop(), and a
    // checkpoint after stop() (storeReportsThrough).
    std::mutex standInMu_;
    bool stopped_{false};               // under standInMu_, or the event thread's
    struct Released { ParticipantId participant; uint64_t seq; GatewayResponse resp; };
    std::unique_ptr<ReportStore> store_;
    std::vector<Released> released_;     // released, not yet taken by a flush
    std::vector<Released> syncing_;      // taken by the flush in flight
    std::atomic<bool> storeSyncing_{false};   // a flush is in flight; the event thread's
    std::thread storeSync_;              // from start() to the destructor
    std::mutex storeSyncMu_;
    std::condition_variable storeSyncCv_;
    bool storeSyncGo_{false};            // under storeSyncMu_: a flush is begun
    bool storeSyncQuit_{false};          // under storeSyncMu_
    std::atomic<int> storeSyncDone_{0};  // 0 syncing or idle, 1 synced, 2 failed
    std::atomic<uint64_t> resumesServed_{0};
    std::atomic<uint64_t> reportsReplayed_{0};
    std::atomic<uint64_t> dropCopySessions_{0};
    // Test seam, set only through TcpGatewayTestAccess before the workers
    // start: runs on the worker between a step end's journal sync and its
    // push, the window a write from another thread could fall into. Unset, it
    // costs one test per step end, next to the sync's lock and flush.
    std::function<void(size_t worker)> stepEndWindow_;
    // Test seam, set only through TcpGatewayTestAccess before start(): runs on
    // the thread that syncs the report store, before each of its syncs.
    std::function<void()> storeSyncWindow_;
    // Test seam, as above: runs on the event thread between taking what the
    // workers handed over and releasing it in journal order.
    std::function<void()> takenWindow_;

public:
    void setIdleTimeout(std::chrono::seconds timeout) { idleTimeout_ = timeout; }

    // Periodic work that must run on the event thread — the thread that
    // processes orders — such as the expiry sweep on a synchronous engine.
    // Called at least every 10 ms (each event-loop pass). Set before start().
    void setTickHandler(std::function<void()> fn) { tick_ = std::move(fn); }

    // The event thread's last act. stop() then delivers what the workers still
    // hand over, market data too, on its caller's thread: whatever takes one
    // publishing thread at a time is given up here. Set before start().
    void setLoopEndHandler(std::function<void()> fn) { loopEnd_ = std::move(fn); }
};
} // namespace OrderMatcher

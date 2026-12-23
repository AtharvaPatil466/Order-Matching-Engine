#pragma once

// The soak harness's clients: one session per participant that sends a paced,
// mixed order flow and keeps a model of its own orders from its execution
// reports, and one drop-copy session that hears every participant. Both
// resume their streams after any disconnect or restart and check every
// stream for a gap or a duplicate.

#include "GatewayStreamClient.h"   // Frame, sendFrame, makeGatewayLogin/Resume
#include "SoakProcess.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <tuple>
#include <unordered_map>

namespace soak {

constexpr size_t kReportBytes = ReportStore::kResponseBytes;   // what the store keeps
constexpr double kHeartbeatSec = 20;                           // quiet this long: send one
constexpr uint64_t kCheckpointEvery = 1024;                    // digests compared at these numbers

inline uint64_t fnv(uint64_t h, const void* p, size_t n) {
    const auto* b = static_cast<const unsigned char*>(p);
    for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 1099511628211ull;
    return h;
}

// One participant's stream as a client saw it: the last number and a digest
// of every report 1..last.
struct StreamTrack {
    uint64_t last{0};
    uint64_t digest{1469598103934665603ull};
    bool apply(uint64_t seq, const GatewayResponse& r) {
        if (seq != last + 1) return false;
        digest = fnv(fnv(digest, &seq, sizeof seq), &r, kReportBytes);
        last = seq;
        return true;
    }
};

// Failures by kind, with the first few details of each.
class Failures {
public:
    void add(const std::string& kind, const std::string& detail) {
        std::lock_guard<std::mutex> l(m_);
        if (++counts_[kind] <= 5)
            details_.push_back("[t+" + std::to_string(long(monoSec())) + "s] " + kind + ": " + detail);
    }
    std::map<std::string, uint64_t> counts() const {
        std::lock_guard<std::mutex> l(m_);
        return counts_;
    }
    std::vector<std::string> details() const {
        std::lock_guard<std::mutex> l(m_);
        return details_;
    }

private:
    mutable std::mutex m_;
    std::map<std::string, uint64_t> counts_;
    std::vector<std::string> details_;
};

// A participant's digest at every kCheckpointEvery-th number, from its own
// session and from the drop copy; the two must agree.
class Checkpoints {
public:
    explicit Checkpoints(Failures& f) : fail_(f) {}
    void put(bool fromDropCopy, ParticipantId p, uint64_t seq, uint64_t digest) {
        if (seq % kCheckpointEvery) return;
        std::lock_guard<std::mutex> l(m_);
        auto& mine = fromDropCopy ? copy_ : own_;
        auto& other = fromDropCopy ? own_ : copy_;
        const auto key = std::make_pair(p, seq);
        const auto it = other.find(key);
        if (it == other.end()) {
            mine[key] = digest;
            return;
        }
        ++compared;
        if (it->second != digest)
            fail_.add("drop_copy_digest_mismatch", "participant " + std::to_string(p) +
                                                       " report " + std::to_string(seq));
        other.erase(it);
    }
    std::atomic<uint64_t> compared{0};

private:
    Failures& fail_;
    std::mutex m_;
    std::map<std::pair<ParticipantId, uint64_t>, uint64_t> own_, copy_;
};

// Buffered framing over one order-port connection.
class Conn {
public:
    ~Conn() { close(); }
    bool open() const { return fd_ >= 0; }
    bool connect(uint16_t port) {
        close();
        fd_ = dialLoopback(port, 5);
        have_ = 0;
        return fd_ >= 0;
    }
    void close() {
        if (fd_ >= 0) ::close(fd_);
        fd_ = -1;
    }
    template <typename F>
    bool send(const F& frame) {
        if (fd_ < 0 || !sendFrame(fd_, frame)) {
            close();
            return false;
        }
        return true;
    }
    // 1: a frame; 0: none within timeoutMs; -1: closed, failed or not a frame.
    int next(Frame& f, int timeoutMs) {
        const double deadline = monoSec() + timeoutMs / 1000.0;
        for (;;) {
            if (const int got = parse(f)) return got;
            const int wait = std::max(0, int((deadline - monoSec()) * 1000));
            pollfd p{fd_, POLLIN, 0};
            const int ready = ::poll(&p, 1, wait);
            if (ready == 0) return 0;
            if (ready < 0 && errno == EINTR) continue;
            if (buf_.size() < have_ + 65536) buf_.resize(have_ + 65536);
            const ssize_t n = ready < 0 ? -1 : ::recv(fd_, buf_.data() + have_, 65536, 0);
            if (n < 0 && ready > 0 && errno == EINTR) continue;
            if (n <= 0) {
                close();
                return -1;
            }
            have_ += size_t(n);
        }
    }

private:
    int parse(Frame& f) {
        if (fd_ < 0) return -1;
        if (have_ < 4) return 0;
        uint32_t len = 0;
        std::memcpy(&len, buf_.data(), 4);
        len = ntohl(len);
        if (len != sizeof(GatewayResponseV2) && len != sizeof(GatewayStreamReportV2)) {
            close();
            return -1;
        }
        if (have_ < 4 + len) return 0;
        const char* p = buf_.data() + 4;
        f = Frame{};
        std::memcpy(&f.header, p, sizeof f.header);
        std::memcpy(static_cast<void*>(&f.r), p + sizeof f.header, sizeof f.r);
        f.tagged = len == sizeof(GatewayStreamReportV2);
        if (f.tagged) std::memcpy(&f.stream, p + sizeof f.header + sizeof f.r, sizeof f.stream);
        std::memmove(buf_.data(), buf_.data() + 4 + len, have_ - 4 - len);
        have_ -= 4 + len;
        return 1;
    }
    int fd_{-1};
    std::vector<char> buf_;
    size_t have_{0};
};

// What the harness tells every client thread.
struct Shared {
    uint16_t gatewayPort{0};
    size_t symbols{4};
    Price minPrice{50000}, maxPrice{150000}, midStart{100000};
    double ratePerParticipant{50};
    size_t maxResting{150};
    bool dayOrders{true};   // a session schedule ends them; without one they are refused
    double gtdMinLifeSec{5}, gtdMaxLifeSec{60};
    uint64_t seed{1};
    std::unique_ptr<std::atomic<int64_t>[]> mid;   // per symbol, walked by every participant

    std::atomic<bool> stop{false};       // threads exit
    std::atomic<bool> load{false};       // send new requests
    std::atomic<bool> engineUp{false};   // an engine answers on the order port
    std::atomic<bool> noNewGtd{false};   // the end is within a GTD's life
    bool keepHistory{false};             // clients keep each ack and digest, for a failover
    std::atomic<uint64_t> epoch{0};      // engine life, bumped once it is ready

    std::mutex crashM;                   // a kill -9's durable state, for one epoch
    uint64_t crashEpoch{0};
    std::shared_ptr<const Durable> durable;

    Failures fail;
    Checkpoints cps{fail};
};

// One answer to a request, with the reports that came before it handled.
enum class Answer { Ack, Error, Lost };

// ── A trading participant ───────────────────────────────────────────────────
class Participant {
public:
    struct ModelOrder {
        SymbolId symbol{0};
        Side side{Side::Buy};
        OrderType type{OrderType::Limit};
        TimeInForce tif{TimeInForce::GTC};
        Price price{0};
        Price pendingPrice{0};   // a replace in flight
        Quantity leaves{0}, cum{0};
        bool acked{false}, reported{false};
    };
    struct Counters {   // read by the sampler
        std::atomic<uint64_t> sent{0}, acks{0}, errors{0}, reports{0}, fills{0};
        std::atomic<uint64_t> bookRejects{0}, cancelsNotFound{0}, staleNotFound{0};
        std::atomic<uint64_t> disconnectsUnderLoad{0}, disconnectsIdle{0}, reconnects{0};
        std::atomic<uint64_t> orphanResting{0}, endedUnreported{0}, leavesCorrected{0};
        std::atomic<uint64_t> inflightAtCrash{0}, dayCancels{0}, expiries{0};
        std::atomic<uint64_t> preResumeDropped{0};   // live reports before the resume's Ack
        std::atomic<uint64_t> takenBack{0};          // reports of records a failover lost
    };

    Participant(Shared& sh, ParticipantId id, std::string user, std::string secret)
        : sh_(sh), id_(id), user_(std::move(user)), secret_(std::move(secret)) {}
    ~Participant() { join(); }

    void start() { th_ = std::thread([this] { run(); }); }
    void join() {
        if (th_.joinable()) th_.join();
    }

    ParticipantId id() const { return id_; }
    const std::string& user() const { return user_; }
    const std::string& secret() const { return secret_; }
    Counters c;
    std::atomic<uint64_t> readyEpoch{0};   // caught up (and reconciled) on this life
    std::atomic<bool> idle{true};          // no request in flight
    std::atomic<bool> drain{false}, drained{false};
    std::map<std::string, uint64_t> rejectReasons() const {
        std::lock_guard<std::mutex> l(m_);
        return rejects_;
    }

    // Round trips of this interval, in microseconds; the call clears them.
    std::vector<double> takeRtts() {
        std::lock_guard<std::mutex> l(rttM_);
        std::vector<double> out;
        out.swap(rtt_);
        return out;
    }
    // The bytes of report `seq` as this client was sent them (keepHistory).
    std::string reportBytes(uint64_t seq) const {
        std::lock_guard<std::mutex> l(m_);
        return seq == 0 || seq > history_.size() ? std::string{} : history_[seq - 1];
    }
    StreamTrack stream() const {
        std::lock_guard<std::mutex> l(m_);
        return stream_;
    }
    // Resting limit orders: (symbol, side, price) -> (qty, count).
    void restingLevels(std::map<std::tuple<SymbolId, int, Price>, std::pair<Quantity, uint32_t>>& out,
                       size_t& gtd, size_t& day) const {
        std::lock_guard<std::mutex> l(m_);
        for (const auto& [cid, o] : orders_) {
            if (!o.reported || o.leaves == 0 || o.type != OrderType::Limit) continue;
            auto& lv = out[{o.symbol, int(o.side), o.price}];
            lv.first += o.leaves;
            lv.second += 1;
            if (o.tif == TimeInForce::GTD) ++gtd;
            if (o.tif == TimeInForce::DAY) ++day;
        }
    }
    // Every new order the engine acknowledged (keepHistory).
    std::vector<OrderId> ackedOrders() const {
        std::lock_guard<std::mutex> l(m_);
        return acked_;
    }
    size_t liveOrders() const {
        std::lock_guard<std::mutex> l(m_);
        return orders_.size();
    }

private:
    void run() {
        std::mt19937_64 rng(sh_.seed * 1000003u + id_);
        uint64_t myEpoch = 0;
        double nextSend = monoSec();
        while (!sh_.stop) {
            if (!conn_.open() || myEpoch != sh_.epoch.load()) {
                if (conn_.open()) conn_.close();
                if (!sh_.engineUp || sh_.epoch == 0) {
                    sleepSec(0.02);
                    continue;
                }
                const uint64_t e = sh_.epoch.load();
                if (!catchUp(e, myEpoch == e)) {
                    sleepSec(0.2);
                    continue;
                }
                myEpoch = e;
                readyEpoch = e;
                nextSend = monoSec();
            }
            if (drain && !drained) {
                drainAll();
                drained = true;
                continue;
            }
            const double now = monoSec();
            // The gateway closes a participant's session silent for 60 s.
            if (now - lastSent_ > kHeartbeatSec) {
                if (request(makeGatewayHeartbeat(nextReq_++)) == Answer::Error)
                    sh_.fail.add("heartbeat_refused", "participant " + std::to_string(id_) +
                                                          ": " + lastError_);
                continue;
            }
            if (!sh_.load || now < nextSend) {
                pump(sh_.load ? std::min(nextSend - now, 0.05) : 0.05);
                continue;
            }
            nextSend = std::max(nextSend + 1.0 / sh_.ratePerParticipant, now - 1.0);
            act(rng);
        }
        conn_.close();
    }

    // Connect, log in, resume after the last report held. After a kill -9,
    // take the reports stored before it, then make the model the durable book.
    bool catchUp(uint64_t e, bool sameLife) {
        std::shared_ptr<const Durable> durable;
        {
            std::lock_guard<std::mutex> l(sh_.crashM);
            if (sh_.crashEpoch == e && !reconciled_[e]) durable = sh_.durable;
        }
        if (durable && durable->failover) takeBack(durable->streamEnd.at(id_));
        if (!conn_.connect(sh_.gatewayPort)) return false;
        resumed_ = false;
        if (sameLife) ++c.reconnects;
        if (request(makeGatewayLogin(user_, secret_, nextReq_++)) != Answer::Ack) {
            sh_.fail.add("login_refused", user_);
            return false;
        }
        uint64_t end = 0;
        if (request(makeGatewayResume(id_, stream().last, nextReq_++), &end) != Answer::Ack) {
            if (conn_.open())
                sh_.fail.add("resume_refused", "participant " + std::to_string(id_) +
                                                   " after " + std::to_string(stream().last) +
                                                   ": " + lastError_);
            return false;
        }
        resumed_ = true;
        if (durable) {
            const auto it = durable->storeLast.find(id_);
            const uint64_t stored = it == durable->storeLast.end() ? 0 : it->second;
            if (stored < stream().last)
                sh_.fail.add("store_lost_reports", "participant " + std::to_string(id_) + " held " +
                                                       std::to_string(stream().last) +
                                                       ", store had " + std::to_string(stored));
            // Every report of a journaled record, those the crash kept from the
            // store included, before the model is held against the book.
            const auto whole = durable->streamEnd.find(id_);
            if (!readUntil(whole == durable->streamEnd.end() ? 0 : whole->second)) return false;
            reconcile(*durable);
            reconciled_[e] = true;
        }
        return readUntil(end);
    }

    // After a failover: reports past the promoted standby's stream are of
    // records that died with the primary. Its stream goes on from `end` with
    // other ones, so this client forgets those, back to the digest it had there.
    void takeBack(uint64_t end) {
        std::lock_guard<std::mutex> l(m_);
        if (stream_.last <= end) return;
        c.takenBack += stream_.last - end;
        stream_ = StreamTrack{};
        if (end > 0) stream_ = StreamTrack{end, digests_[end - 1]};
        digests_.resize(end);
        history_.resize(end);
    }

    bool readUntil(uint64_t seq) {
        const double deadline = monoSec() + 300;
        while (stream().last < seq) {
            if (monoSec() > deadline) {
                sh_.fail.add("resume_stalled", "participant " + std::to_string(id_) + " at " +
                                                   std::to_string(stream().last) + " of " +
                                                   std::to_string(seq));
                return false;
            }
            if (!pump(1.0)) return false;
        }
        return true;
    }

    // The model after a kill -9 is the replayed journal's book, nothing else.
    // Its reports have said so already: a difference is one that was lost.
    void reconcile(const Durable& d) {
        std::lock_guard<std::mutex> l(m_);
        if (c.takenBack > 0) return adopt(d);
        const uint64_t before = c.orphanResting + c.endedUnreported + c.leavesCorrected;
        for (auto it = orders_.begin(); it != orders_.end();) {
            ModelOrder& o = it->second;
            const OrderId bookId = gatewayOrderId(id_, it->first);
            const auto dur = d.orders.find(bookId);
            if (dur != d.orders.end()) {
                if (!o.reported && o.acked) ++c.orphanResting;
                if (!o.acked) ++c.inflightAtCrash;
                if (o.reported && (o.leaves != dur->second.leaves || o.cum != dur->second.cum))
                    ++c.leavesCorrected;
                o.leaves = dur->second.leaves;
                o.cum = dur->second.cum;
                o.price = dur->second.price;
                o.pendingPrice = 0;
                o.reported = o.acked = true;
                ++it;
                continue;
            }
            // An acked order with no report must be in the journal: the ack
            // waits for its entry. (One with a report was journaled before the
            // report left; a checkpoint may have compacted it away since.)
            if (o.acked && !o.reported && !d.journaled.count(bookId) && d.failover) {
                // Lost with the primary: FailoverHarness checks it was past the
                // last shipped record.
            } else if (o.acked && !o.reported && !d.journaled.count(bookId))
                sh_.fail.add("acked_order_not_journaled",
                             "participant " + std::to_string(id_) + " order " +
                                 std::to_string(it->first) + " was acked; the journal never had it");
            else if (o.acked)
                ++c.endedUnreported;
            else
                ++c.inflightAtCrash;
            it = orders_.erase(it);
        }
        for (const auto& [bookId, dur] : d.orders) {
            if (gatewayOrderOwner(bookId) != id_ || orders_.count(clientOrderId(bookId))) continue;
            sh_.fail.add("journal_holds_ended_order",
                         "participant " + std::to_string(id_) + " order " +
                             std::to_string(clientOrderId(bookId)) +
                             " rests after the restart; its owner was told it ended");
        }
        if (const uint64_t lost = c.orphanResting + c.endedUnreported + c.leavesCorrected - before)
            sh_.fail.add("crash_lost_reports", "participant " + std::to_string(id_) + ": " +
                                                   std::to_string(lost) +
                                                   " orders whose reports do not match the book");
    }

    // The model of a client that took reports back cannot be held against the
    // book: it becomes the book.
    void adopt(const Durable& d) {
        orders_.clear();
        for (const auto& [bookId, dur] : d.orders) {
            if (gatewayOrderOwner(bookId) != id_) continue;
            ModelOrder& o = orders_[clientOrderId(bookId)];
            o.symbol = dur.symbol;
            o.side = dur.side;
            o.price = dur.price;
            o.leaves = dur.leaves;
            o.cum = dur.cum;
            o.acked = o.reported = true;
        }
    }

    // Read whatever arrives within `sec`; false when the connection is gone.
    bool pump(double sec) {
        Frame f;
        int got = conn_.next(f, int(sec * 1000));
        while (got == 1) {
            if (f.isAnswer())
                sh_.fail.add("unasked_answer", "participant " + std::to_string(id_));
            else
                onReport(f);
            got = conn_.next(f, 0);
        }
        if (got < 0) lost();
        return got >= 0;
    }

    void lost() {
        conn_.close();
        if (sh_.engineUp) {
            if (sh_.load) ++c.disconnectsUnderLoad;
            else ++c.disconnectsIdle;
        }
    }

    // Send and wait for its answer (30 s); reports on the way are applied.
    template <typename F>
    Answer request(const F& frame, uint64_t* seqOut = nullptr, bool timed = false) {
        const uint64_t want = frame.header.clientRequestId;
        if (!conn_.send(frame)) {
            lost();
            return Answer::Lost;
        }
        const double t0 = monoSec();
        lastSent_ = t0;
        Frame f;
        while (monoSec() - t0 < 30) {
            const int got = conn_.next(f, 1000);
            if (got < 0) {
                lost();
                return Answer::Lost;
            }
            if (got == 0) continue;
            if (!f.isAnswer()) {
                onReport(f);
                continue;
            }
            if (f.header.clientRequestId != want) {
                sh_.fail.add("answer_out_of_order", "participant " + std::to_string(id_));
                continue;
            }
            if (timed) {
                std::lock_guard<std::mutex> l(rttM_);
                rtt_.push_back((monoSec() - t0) * 1e6);
            }
            if (seqOut) *seqOut = f.r.sequenceId;
            if (f.r.type == kAck) return Answer::Ack;
            lastError_.assign(f.r.errorMessage, strnlen(f.r.errorMessage, sizeof f.r.errorMessage));
            return Answer::Error;
        }
        if (sh_.engineUp)
            sh_.fail.add("no_answer_30s", "participant " + std::to_string(id_));
        conn_.close();
        return Answer::Lost;
    }

    void onReport(const Frame& f) {
        // A session hears its participant's live reports from its login on;
        // those before the resume's Ack are in the replay that follows it.
        if (!resumed_) {
            ++c.preResumeDropped;
            return;
        }
        if (!f.tagged || f.stream.participant != id_) {
            sh_.fail.add("untagged_or_foreign_report", "participant " + std::to_string(id_));
            return;
        }
        std::lock_guard<std::mutex> l(m_);
        ++c.reports;
        if (!stream_.apply(f.stream.streamSeq, f.r)) {
            sh_.fail.add(f.stream.streamSeq <= stream_.last ? "stream_duplicate" : "stream_gap",
                         "participant " + std::to_string(id_) + " got " +
                             std::to_string(f.stream.streamSeq) + " after " +
                             std::to_string(stream_.last));
            return;
        }
        if (sh_.keepHistory) {
            digests_.push_back(stream_.digest);
            history_.emplace_back(reinterpret_cast<const char*>(&f.r), kReportBytes);
        }
        sh_.cps.put(false, id_, stream_.last, stream_.digest);
        const auto it = orders_.find(f.r.orderId);
        if (it == orders_.end()) return;   // a cancel that raced its fill, or a crash-window id
        ModelOrder& o = it->second;
        const OrderUpdate& u = f.r.orderUpdate;
        const bool wasLive = o.reported;
        o.reported = true;
        if (f.r.type == kTrade) {
            ++c.fills;
            o.leaves = u.remainingQty;
            o.cum = u.filledQty;
            if (u.status == OrderStatus::Filled) orders_.erase(it);
            return;
        }
        if (u.status == OrderStatus::Triggered) return;
        if (isTerminalStatus(u.status)) {
            if (u.status == OrderStatus::Rejected) {
                const bool notFound = f.r.rejectReason == RejectReason::OrderNotFound;
                if (notFound && wasLive) {
                    ++c.staleNotFound;   // the engine does not have an order we believe rests
                    sh_.fail.add("live_order_not_found",
                                 "participant " + std::to_string(id_) + " order " +
                                     std::to_string(f.r.orderId));
                } else if (notFound) {
                    ++c.cancelsNotFound;
                } else {
                    ++c.bookRejects;
                    ++rejects_[rejectReasonToString(f.r.rejectReason)];
                }
            } else if (u.status == OrderStatus::Cancelled && o.tif == TimeInForce::DAY &&
                       f.r.rejectReason == RejectReason::None && !cancelling_.count(f.r.orderId)) {
                ++c.dayCancels;
            } else if (u.status == OrderStatus::Cancelled && o.tif == TimeInForce::GTD &&
                       !cancelling_.count(f.r.orderId)) {
                ++c.expiries;
            }
            if (const auto d = drainCum_.find(f.r.orderId); d != drainCum_.end()) {
                if (u.status == OrderStatus::Cancelled && u.filledQty != d->second)
                    sh_.fail.add("drain_fills_differ",
                                 "participant " + std::to_string(id_) + " order " +
                                     std::to_string(f.r.orderId) + ": engine filled " +
                                     std::to_string(u.filledQty) + ", reports said " +
                                     std::to_string(d->second));
                drainCum_.erase(d);
            }
            cancelling_.erase(f.r.orderId);
            orders_.erase(it);
            return;
        }
        if (f.r.rejectReason == RejectReason::None && o.pendingPrice) o.price = o.pendingPrice;
        o.pendingPrice = 0;
        o.leaves = u.remainingQty;
        o.cum = u.filledQty;
    }

    OrderId pickResting(std::mt19937_64& rng) {
        std::lock_guard<std::mutex> l(m_);
        std::vector<OrderId> ids;
        for (const auto& [cid, o] : orders_)
            if (o.reported && o.leaves > 0 && o.type == OrderType::Limit && !o.pendingPrice)
                ids.push_back(cid);
        if (ids.empty()) return 0;
        return ids[std::uniform_int_distribution<size_t>(0, ids.size() - 1)(rng)];
    }

    Quantity paretoQty(std::mt19937_64& rng) {
        const double u = std::uniform_real_distribution<double>(1e-9, 1.0)(rng);
        return Quantity(std::clamp(std::pow(u, -1.0 / 1.5), 1.0, 1000.0));
    }

    // One request of the flow: passive and aggressive limits, IOC, market,
    // DAY and GTD orders, cancels and replaces.
    void act(std::mt19937_64& rng) {
        std::uniform_real_distribution<double> u01(0, 1);
        const SymbolId sym = SymbolId(std::uniform_int_distribution<size_t>(0, sh_.symbols - 1)(rng));
        const Side side = u01(rng) < 0.5 ? Side::Buy : Side::Sell;
        const int64_t sign = side == Side::Buy ? 1 : -1;
        std::atomic<int64_t>& midRef = sh_.mid[sym];
        const int64_t mid = midRef.load();
        const int64_t drift = mid > sh_.midStart ? -1 : 1;   // revert to the start
        midRef.store(std::clamp<int64_t>(mid + 10 * (std::uniform_int_distribution<int>(-1, 1)(rng) +
                                                     (u01(rng) < 0.1 ? drift : 0)),
                                         sh_.minPrice + 5000, sh_.maxPrice - 5000));
        const size_t resting = liveOrders();
        double r = u01(rng);
        if (resting > sh_.maxResting) r = 0.6 + 0.4 * r;   // cancels and replaces only

        OrderRequest q{};
        q.symbolId = sym;
        q.participantId = id_;
        q.side = side;
        q.qty = paretoQty(rng);
        q.tif = TimeInForce::GTC;
        q.orderType = OrderType::Limit;
        OrderId target = 0;
        if (r >= 0.6) target = pickResting(rng);
        if (r < 0.6 || target == 0) {
            q.type = OrderRequest::Type::NewOrder;
            q.orderId = nextClientId_++;
            if (r < 0.42 || target == 0) {   // passive
                q.price = Price(mid - sign * 10 * std::uniform_int_distribution<int>(1, 20)(rng));
                const double t = u01(rng);
                if (t < 0.1 && sh_.dayOrders) q.tif = TimeInForce::DAY;
                else if (t < 0.3 && !sh_.noNewGtd) {
                    q.tif = TimeInForce::GTD;
                    const double life = std::uniform_real_distribution<double>(
                        sh_.gtdMinLifeSec, sh_.gtdMaxLifeSec)(rng);
                    q.expiryTime = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                std::chrono::system_clock::now().time_since_epoch())
                                                .count()) +
                                   uint64_t(life * 1e9);
                }
            } else {   // aggressive
                q.price = Price(mid + sign * 10 * std::uniform_int_distribution<int>(1, 5)(rng));
                const double t = u01(rng);
                if (t < 0.5) q.orderType = OrderType::IOC;
                else if (t < 0.8) q.orderType = OrderType::Limit;
                else {
                    q.orderType = OrderType::Market;
                    q.price = 0;
                }
            }
            std::lock_guard<std::mutex> l(m_);
            ModelOrder& o = orders_[OrderId{q.orderId}];   // a copy: `q` is packed
            o.symbol = sym;
            o.side = side;
            o.type = q.orderType;
            o.tif = q.tif;
            o.price = q.price;
        } else {
            std::lock_guard<std::mutex> l(m_);
            ModelOrder& o = orders_[target];
            q.orderId = target;
            q.symbolId = o.symbol;
            q.side = o.side;
            if (r < 0.85) {
                q.type = OrderRequest::Type::Cancel;
                cancelling_.insert(target);
            } else {
                q.type = OrderRequest::Type::CancelReplace;
                const int64_t s = o.side == Side::Buy ? 1 : -1;
                q.newPrice = Price(int64_t(o.price) - s * 10 * std::uniform_int_distribution<int>(-1, 3)(rng));
                q.newQty = o.cum + paretoQty(rng);
                o.pendingPrice = q.newPrice;
            }
        }
        send(q);
    }

    void send(const OrderRequest& q) {
        GatewayRequestV2 frame{};
        frame.header.clientRequestId = nextReq_++;
        frame.request = q;
        idle = false;
        ++c.sent;
        const Answer a = request(frame, nullptr, true);
        idle = true;
        std::lock_guard<std::mutex> l(m_);
        const auto it = orders_.find(OrderId{q.orderId});
        if (a == Answer::Ack) {
            ++c.acks;
            if (sh_.keepHistory && q.type == OrderRequest::Type::NewOrder) acked_.push_back(OrderId{q.orderId});
            if (q.type == OrderRequest::Type::NewOrder && it != orders_.end()) it->second.acked = true;
            return;
        }
        if (a == Answer::Error) {
            ++c.errors;
            ++rejects_["error: " + lastError_];
            if (it == orders_.end()) return;
            if (q.type == OrderRequest::Type::NewOrder) orders_.erase(it);
            else it->second.pendingPrice = 0;
        }
        // Lost: the outcome is the durable state's to say (reconcile).
    }

    // End of the run: cancel everything the model holds; each outcome must
    // be the model's (filled as much as it thinks), then nothing is left.
    void drainAll() {
        std::vector<std::pair<OrderId, ModelOrder>> todo;
        {
            std::lock_guard<std::mutex> l(m_);
            for (const auto& [cid, o] : orders_) todo.emplace_back(cid, o);
        }
        for (const auto& [cid, o] : todo) {
            OrderRequest q{};
            q.type = OrderRequest::Type::Cancel;
            q.symbolId = o.symbol;
            q.orderId = cid;
            q.participantId = id_;
            q.side = o.side;
            {
                std::lock_guard<std::mutex> l(m_);
                cancelling_.insert(cid);
                drainCum_[cid] = o.cum;
            }
            send(q);
        }
        const double deadline = monoSec() + 60;
        while (liveOrders() > 0 && monoSec() < deadline && pump(0.5)) {}
        if (const size_t left = liveOrders())
            sh_.fail.add("drain_incomplete", "participant " + std::to_string(id_) + ": " +
                                                 std::to_string(left) + " orders not cancelled");
    }

    Shared& sh_;
    const ParticipantId id_;
    const std::string user_, secret_;
    Conn conn_;
    std::thread th_;
    uint64_t nextReq_{1};
    double lastSent_{0};
    OrderId nextClientId_{1};
    std::string lastError_;
    std::map<uint64_t, bool> reconciled_;
    bool resumed_{false};

    mutable std::mutex m_;   // the model and the stream
    StreamTrack stream_;
    std::vector<uint64_t> digests_;   // stream_.digest at each number, from 1 (keepHistory)
    std::vector<std::string> history_;   // each report's bytes, likewise
    std::vector<OrderId> acked_;      // (keepHistory)
    std::unordered_map<OrderId, ModelOrder> orders_;
    std::set<OrderId> cancelling_;
    std::map<OrderId, Quantity> drainCum_;
    std::map<std::string, uint64_t> rejects_;

    std::mutex rttM_;
    std::vector<double> rtt_;
};

}  // namespace soak

#pragma once

// The chaos suite's load and its witnesses: clients that send uniquely numbered
// orders and write down every answer and report they get, and a listener that
// writes down every order the market-data feeds name. They judge nothing; what
// they heard is held against the nodes at the end (ChaosChecker.h).
//
// A client has one request in flight. No answer in `kAnswerSec` makes it hang up
// and go on with a NEW order. The old one it settles as docs/Runbook.md §10 tells
// a client to: once it is logged in under a later term and has read its reports
// to the end the resume named, a report has named the order, or it was never
// committed and is sent again under its own id. A client either roams (after a failure it
// tries the next node) or is pinned to one, so that a node cut off from the
// others, or deposed, goes on being asked.

#include "../soak/SoakClients.h"
#include "ChaosChecker.h"
#include "ItchFeedClient.h"
#include "ItchProtocol.h"
#include "MoldUDP64.h"

namespace chaos {

using namespace OrderMatcher;
using soak::monoSec;
using soak::sleepSec;

constexpr double kAnswerSec = 2;

struct Venue {   // what the harness tells the clients
    std::vector<uint16_t> orderPorts;   // by node; the witness has none
    size_t symbols{4};
    Price mid{100000};
    double ratePerClient{50};
    uint64_t seed{1};
    bool kills{true};                   // clients send kill switches too
    std::atomic<bool> stop{false}, load{false};
};

class Recorder {
public:
    void sent(const ClientOrder& o, double at) { with([&](History& h) { h.sentAt[o] = at; }); }
    void ack(const AckSeen& a) { with([&](History& h) { h.acks.push_back(a); }); }
    void kill(const KillSeen& k) { with([&](History& h) { h.kills.push_back(k); }); }
    void killBroken(const std::string& what) { with([&](History& h) { h.killsBroken.push_back(what); }); }
    void report(const ReportSeen& r) { with([&](History& h) { h.reports.push_back(r); }); }
    void md(const MdSeen& m) { with([&](History& h) { h.md.push_back(m); }); }
    void streamBroken(const std::string& why) { with([&](History& h) { h.streamsBroken.push_back(why); }); }
    // The poller's: `node` says it is primary of `term`. Once a term and node.
    void elected(int node, uint64_t term, double at) {
        with([&](History& h) {
            for (const Elected& e : h.elections)
                if (e.node == node && e.term == term) return;
            h.elections.push_back({node, term, at});
        });
    }
    void witnessTook(const std::string& what) { with([&](History& h) { h.witnessTook.push_back(what); }); }
    void duplicate(const std::string& what) { with([&](History& h) { h.duplicates.push_back(what); }); }
    void feedSession(uint64_t term, int node) {
        with([&](History& h) {
            if (const auto [it, isNew] = h.feedSessions.emplace(term, node); !isNew && it->second != node)
                h.feedBroken.push_back("nodes " + std::to_string(it->second) + " and " + std::to_string(node) +
                                       " both published in the session of term " + std::to_string(term));
        });
    }
    void feedBroken(const std::string& what) { with([&](History& h) { h.feedBroken.push_back(what); }); }
    void subscriberEnds(const std::string& its, const std::string& theirs, const std::string& error) {
        with([&](History& h) {
            h.subscriberBook = its;
            h.primaryBook = theirs;
            h.subscriberError = error;
        });
    }
    void cutOff(const CutOff& c) { with([&](History& h) { h.cutOffs.push_back(c); }); }
    History copy() const {
        std::lock_guard<std::mutex> l(m_);
        return h_;
    }
    size_t acks() const {
        std::lock_guard<std::mutex> l(m_);
        return h_.acks.size();
    }

private:
    template <typename F>
    void with(F&& f) {
        std::lock_guard<std::mutex> l(m_);
        f(h_);
    }
    mutable std::mutex m_;
    History h_;
};

// The digest the checker compares a report by: its number and what a store keeps of it.
inline uint64_t reportDigest(uint64_t seq, const GatewayResponse& r) {
    return soak::fnv(soak::fnv(1469598103934665603ull, &seq, sizeof seq), &r, soak::kReportBytes);
}

class Client {
public:
    static constexpr int kMaxLifeMs = 4000;   // of an order that expires
    Client(Venue& v, Recorder& rec, ParticipantId id, std::string secret, int pinnedTo)
        : v_(v), rec_(rec), id_(id), secret_(std::move(secret)), pinned_(pinnedTo),
          node_(pinnedTo >= 0 ? pinnedTo : 0), rng_(v.seed * 1000003u + id),
          killRng_(v.seed * 1000033u + id) {}
    ~Client() { join(); }
    void start() { th_ = std::thread([this] { run(); }); }
    void join() {
        if (th_.joinable()) th_.join();
    }
    std::atomic<uint64_t> unanswered{0}, refused{0}, logins{0}, resumesDeposed{0};
    std::atomic<uint64_t> foundCommitted{0}, sentAgain{0};   // of the unanswered, under a later term

private:
    void run() {
        double next = monoSec();
        while (!v_.stop) {
            if (!conn_.open() && !attach()) {
                if (pinned_ < 0) node_ = (node_ + 1) % int(v_.orderPorts.size());
                sleepSec(0.05);
                next = monoSec();
                continue;
            }
            const double now = monoSec();
            if (!v_.load || now < next) {
                read(v_.load ? std::min(next - now, 0.05) : 0.05);
                continue;
            }
            next = std::max(next + 1.0 / v_.ratePerClient, now - 0.2);
            act();
        }
        conn_.close();
    }

    bool attach() {
        if (v_.orderPorts[size_t(node_)] == 0 || !conn_.connect(v_.orderPorts[size_t(node_)])) return false;
        resumed_ = false;
        if (ask(makeGatewayLogin("p" + std::to_string(id_), secret_, nextRequest_++)) != Said::Ack) {
            conn_.close();
            return false;
        }
        term_ = answered_;
        const Said s = ask(makeGatewayResume(id_, last_, nextRequest_++));
        if (s == Said::Error && refusedAsDeposed(error_)) {   // deposed since the login
            ++resumesDeposed;
            conn_.close();
            return false;
        }
        if (s == Said::Error) {   // the node does not hold what another one told us
            rec_.streamBroken("participant " + std::to_string(id_) + " after report " +
                               std::to_string(last_) + " on node " + std::to_string(node_) + ": " + error_);
            killed_.clear();
            last_ = 0;            // the phase 1 build: take the new stream from the start
            conn_.close();
            return false;
        }
        if (s != Said::Ack) return false;
        resumed_ = true;
        const uint64_t end = answered_;
        for (const double until = monoSec() + kAnswerSec; last_ < end && conn_.open();) {
            if (monoSec() > until) {
                conn_.close();
                return false;
            }
            read(0.05);
        }
        if (!conn_.open()) return false;
        ++logins;
        return true;
    }

    enum class Said { Ack, Error, Nothing };

    template <typename F>
    Said ask(const F& frame) {
        const uint64_t want = frame.header.clientRequestId;
        if (!conn_.send(frame)) return Said::Nothing;
        soak::Frame f;
        for (const double end = monoSec() + kAnswerSec; monoSec() < end;) {
            const int got = conn_.next(f, 100);
            if (got < 0) return Said::Nothing;
            if (got == 0) continue;
            if (!f.isAnswer()) {
                heard(f);
                continue;
            }
            if (f.header.clientRequestId != want) continue;
            answered_ = f.r.sequenceId;
            if (f.r.type == kAck) return Said::Ack;
            error_.assign(f.r.errorMessage, strnlen(f.r.errorMessage, sizeof f.r.errorMessage));
            return Said::Error;
        }
        conn_.close();
        return Said::Nothing;
    }

    void heard(const soak::Frame& f) {
        if (!f.tagged || f.stream.participant != id_) return;
        rec_.report({{id_, f.r.orderId}, f.stream.streamSeq, reportDigest(f.stream.streamSeq, f.r), node_,
                     monoSec()});
        // Live reports before the resume's answer come again after it.
        if (resumed_ && f.stream.streamSeq != last_ + 1)
            rec_.streamBroken("participant " + std::to_string(id_) + " got report " +
                              std::to_string(f.stream.streamSeq) + " after " + std::to_string(last_) +
                              " from node " + std::to_string(node_));
        if (resumed_) last_ = f.stream.streamSeq;
        // The stream is in journal order, and the cancels were in the journal
        // before the kill switch's Ack, which was before this order was sent.
        if (resumed_ && f.r.orderId > killedBefore_ && !killed_.empty()) {
            rec_.killBroken("participant " + std::to_string(id_) + ": order " + std::to_string(*killed_.begin()) +
                            " and " + std::to_string(killed_.size() - 1) + " more were open after its kill switch, at report " +
                            std::to_string(f.stream.streamSeq) + " of order " + std::to_string(f.r.orderId) +
                            " from node " + std::to_string(node_));
            killed_.clear();
        }
        foundCommitted += unsettled_.erase(f.r.orderId);
        inFlightReported_ = inFlightReported_ || f.r.orderId == inFlight_;
        const OrderUpdate& u = f.r.orderUpdate;
        if (f.r.rejectReason == RejectReason::DuplicateOrderId || u.rejectReason == RejectReason::DuplicateOrderId)
            rec_.duplicate("participant " + std::to_string(id_) + " is told by node " + std::to_string(node_) +
                           " that its order " + std::to_string(f.r.orderId) + " is already there");
        if (f.r.type == kTrade ? u.status == OrderStatus::Filled : isTerminalStatus(u.status)) {
            resting_.erase(std::remove(resting_.begin(), resting_.end(), f.r.orderId), resting_.end());
            killed_.erase(f.r.orderId);
        }
    }

    void read(double sec) {
        soak::Frame f;
        for (int got = conn_.next(f, int(sec * 1000)); got == 1; got = conn_.next(f, 0))
            if (!f.isAnswer()) heard(f);
    }

    // Limits on both sides of a fixed mid, so that they rest and cross; some
    // with a short life, so that the engine writes records nobody asked for;
    // and cancels, which keep the book small.
    void act() {
        // Under a later term than an order was sent in, silence is an answer.
        for (const auto& [order, sent] : unsettled_)
            if (sent.term < term_) {
                const OrderRequest q = sent.request;
                unsettled_.erase(order);
                ++sentAgain;
                return submit(q);
            }
        // By a generator of its own: with kills off, a seed's orders are what they were.
        if (v_.kills && resting_.size() >= kRestingToKill &&
            std::uniform_int_distribution<int>(0, 199)(killRng_) == 0)
            return kill();
        const auto pick = [&](int lo, int hi) { return std::uniform_int_distribution<int>(lo, hi)(rng_); };
        OrderRequest q{};
        q.participantId = id_;
        const bool cancels = !resting_.empty() && (resting_.size() > 60 || pick(0, 99) < 25);
        if (cancels) {
            const size_t at = size_t(pick(0, int(resting_.size()) - 1));
            q.type = OrderRequest::Type::Cancel;
            q.orderId = resting_[at];
            q.symbolId = SymbolId(q.orderId % v_.symbols);
            resting_.erase(resting_.begin() + long(at));
        } else {
            q.type = OrderRequest::Type::NewOrder;
            q.orderId = ++lastOrder_;
            q.symbolId = SymbolId(q.orderId % v_.symbols);
            q.side = pick(0, 1) ? Side::Buy : Side::Sell;
            q.qty = Quantity(pick(1, 100));
            q.price = Price(v_.mid + (q.side == Side::Buy ? -10 : 10) * pick(-3, 20));
            q.orderType = pick(0, 9) == 0 ? OrderType::IOC : OrderType::Limit;
            q.tif = TimeInForce::GTC;
            if (q.orderType == OrderType::Limit && pick(0, 9) == 0) {
                q.tif = TimeInForce::GTD;
                q.expiryTime = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                            std::chrono::system_clock::now().time_since_epoch()).count()) +
                               uint64_t(pick(1000, kMaxLifeMs)) * 1'000'000;
            }
        }
        submit(q);
    }

    // Every order that rests must end, and its report come before any of an
    // order sent later (heard). Unanswered, it may or may not have run.
    void kill() {
        GatewayRequestV2 frame{};
        frame.header.clientRequestId = nextRequest_++;
        frame.request.type = OrderRequest::Type::KillSwitch;
        frame.request.participantId = id_;
        const double at = monoSec();
        const Said s = ask(frame);
        if (s != Said::Ack) {
            ++(s == Said::Error ? refused : unanswered);
            return;
        }
        rec_.kill({id_, node_, at, monoSec()});
        killed_.insert(resting_.begin(), resting_.end());   // those not heard to end yet
        killedBefore_ = lastOrder_;
    }

    void submit(const OrderRequest& q) {
        const bool cancels = q.type == OrderRequest::Type::Cancel;
        const ClientOrder order{id_, q.orderId};
        GatewayRequestV2 frame{};
        frame.header.clientRequestId = nextRequest_++;
        frame.request = q;
        const double at = monoSec();
        if (!cancels) rec_.sent(order, at);
        inFlight_ = cancels ? 0 : q.orderId;
        inFlightReported_ = false;
        const Said s = ask(frame);
        inFlight_ = 0;
        if (s == Said::Ack) {
            rec_.ack({order, !cancels, node_, at, monoSec()});
            if (!cancels && q.orderType == OrderType::Limit) resting_.push_back(q.orderId);
        } else if (s == Said::Error) {
            ++refused;
            if (error_.find("duplicate") != std::string::npos)
                rec_.duplicate("participant " + std::to_string(id_) + ", order " + std::to_string(q.orderId) +
                               ", node " + std::to_string(node_) + ": " + error_);
        } else {
            ++unanswered;
            if (!cancels && !inFlightReported_) unsettled_[q.orderId] = {q, term_};
        }
    }

    Venue& v_;
    Recorder& rec_;
    const ParticipantId id_;
    const std::string secret_;
    const int pinned_;
    int node_;
    std::mt19937_64 rng_;
    std::thread th_;
    soak::Conn conn_;
    uint64_t nextRequest_{1}, last_{0};
    OrderId lastOrder_{0};
    bool resumed_{false};
    std::string error_;
    uint64_t term_{0}, answered_{0};   // the primary's, and the last answer's sequenceId
    struct Unanswered { OrderRequest request; uint64_t term; };
    std::map<OrderId, Unanswered> unsettled_;
    OrderId inFlight_{0};
    bool inFlightReported_{false};
    std::vector<OrderId> resting_;
    // Enough that they cannot all have ended unheard: a kill switch with nothing
    // to cancel writes no record, and its Ack waits for no quorum.
    static constexpr size_t kRestingToKill = 10;
    std::mt19937_64 killRng_;
    std::set<OrderId> killed_;         // open when a kill switch was acknowledged, not heard to end
    OrderId killedBefore_{0};          // the last order sent before it
};

// Every order the ITCH feeds name: one UDP socket for each node, so that it is
// known who said what. All of it goes on to one subscriber, which hears the
// nodes as one multicast group, follows the venue from term to term and must end
// with the book (MatchingRules Rule 13.12). Each node serves re-requests on the
// port after its feed's.
class FeedListener {
public:
    static constexpr const char* kSession = "CH";   // the term follows
    ~FeedListener() {
        stop_ = true;
        if (th_.joinable()) th_.join();
        for (const pollfd& p : fds_) ::close(p.fd);
        if (forward_ >= 0) ::close(forward_);
    }
    bool start(const std::vector<uint16_t>& ports, Recorder& rec, std::string& err) {
        ports_ = ports;
        numbers_.resize(ports.size());
        subscriber_.followTerms([this](uint64_t term) {
            std::lock_guard<std::mutex> l(m_);
            return uint16_t(ports_[size_t(sender_[term])] + 1);
        });
        forward_ = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (forward_ < 0 || !subscriber_.start()) {
            err = "the subscriber's socket";
            return false;
        }
        ::fcntl(forward_, F_SETFD, FD_CLOEXEC);
        for (const uint16_t port : ports) {
            const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
            ::fcntl(fd, F_SETFD, FD_CLOEXEC);
            int big = 4 << 20;
            ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &big, sizeof big);
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_port = htons(port);
            a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            fds_.push_back({fd, POLLIN, 0});
            if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
                err = "feed port " + std::to_string(port) + ": " + std::strerror(errno);
                return false;
            }
        }
        th_ = std::thread([this, &rec] {
            while (!stop_)
                if (::poll(fds_.data(), nfds_t(fds_.size()), 50) > 0)
                    for (size_t n = 0; n < fds_.size(); ++n)
                        if (fds_[n].revents & POLLIN) take(int(n), rec);
        });
        return true;
    }
    const OrderMatcher::testing::ItchFeedClient& subscriber() const { return subscriber_; }

private:
    // One node, one session, each number once, whatever was sent under it.
    void number(int node, const MoldHeader& h, Recorder& rec) {
        const std::string base = kSession;
        const bool isTerm = h.session.size() == base.size() + 6 && h.session.compare(0, base.size(), base) == 0 &&
                            h.session.find_first_not_of("0123456789", base.size()) == std::string::npos;
        if (!isTerm) {
            rec.feedBroken("node " + std::to_string(node) + " published in session '" + h.session + "'");
            return;
        }
        const uint64_t term = std::stoull(h.session.substr(base.size()));
        Numbers& n = numbers_[size_t(node)];
        if (n.term != term) {
            n = {term, 1};
            rec.feedSession(term, node);
            std::lock_guard<std::mutex> l(m_);
            sender_[term] = node;
        }
        if (h.messageCount == MOLD_HEARTBEAT || h.messageCount == MOLD_END_OF_SESSION) return;
        // Loopback keeps a sender's order: a number below the next was used before.
        if (h.sequenceNumber < n.next)
            rec.feedBroken("node " + std::to_string(node) + " sent number " + std::to_string(h.sequenceNumber) +
                           " of session " + h.session + " after " + std::to_string(n.next - 1));
        n.next = h.sequenceNumber + h.messageCount;
    }

    void take(int node, Recorder& rec) {
        uint8_t b[65536];
        const ssize_t len = ::recv(fds_[size_t(node)].fd, b, sizeof b, 0);
        MoldHeader h;
        if (len <= 0 || !moldReadHeader(b, size_t(len), h)) return;
        number(node, h, rec);
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_port = htons(subscriber_.port());
        to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        // One that is lost here is one the network lost: it is asked for again.
        ::sendto(forward_, b, size_t(len), 0, reinterpret_cast<sockaddr*>(&to), sizeof to);
        if (h.messageCount == MOLD_END_OF_SESSION) return;
        const double at = monoSec();
        for (size_t p = MOLD_HEADER_BYTES, i = 0; i < h.messageCount && p + 2 <= size_t(len); ++i) {
            const size_t n = readU16BE(b + p);
            const uint8_t* msg = b + p + 2;
            p += 2 + n;
            if (p > size_t(len)) return;
            if (n >= 19 && std::strchr("AFECXD", msg[0])) {   // each names an order at byte 11
                const OrderId id = readU64BE(msg + 11);
                rec.md({{gatewayOrderOwner(id), clientOrderId(id)}, node, at});
            }
        }
    }
    struct Numbers { uint64_t term{0}, next{1}; };
    std::vector<uint16_t> ports_;
    std::vector<Numbers> numbers_;
    std::mutex m_;
    std::map<uint64_t, int> sender_;   // term -> node
    OrderMatcher::testing::ItchFeedClient subscriber_{kSession};
    int forward_{-1};
    std::atomic<bool> stop_{false};
    std::vector<pollfd> fds_;
    std::thread th_;
};

}  // namespace chaos

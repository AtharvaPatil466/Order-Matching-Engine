// OrderPathBenchmark: what a client waits, from sending an order to reading its
// answer, against the OrderEngine binary over loopback TCP.
//
// The engine is a process of its own, given by path, so one build of this client
// times any build of the engine. The latency gate (.github/workflows/benchmark-gate.yml)
// runs the PR's client against the PR's engine and the merge base's, so the two
// sides differ in the engine alone. Everything OrderEngine does to an order is
// inside the time: the socket, the session's checks, price band and position limit,
// the queue to a worker, matching, the journal's sync and the answer's way back.
//
//   order-port        one session on one symbol and one worker, one request at a time
//   order-port-async  four sessions, each on a symbol of its own, over two workers,
//                     each keeping eight requests in flight: orders queue. They
//                     share a login, so each is also sent the reports of the others
//
// The journal is in memory where there is /dev/shm, so that this times our code and
// not a disk. --dir puts it on one: not a gated workload, because on hosted runners
// identical builds then differ by up to 31% (scripts/check_benchmark_regression.py).
//
// The flow is a function of the seed: 45% orders that rest behind the touch, 45%
// cancels of one of them, 10% IOCs that fill one lot at the touch. The run fails if
// any request is not acknowledged or any IOC does not report its fill to both sides.
//
// LISTENER: whatever OrderEngine attaches. Clock: steady_clock, ~20 ns a reading.

#include "GatewayProcess.h"
#include "GatewayStreamClient.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <numeric>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

using namespace OrderMatcher;
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

namespace {

struct Workload {
    const char* name;
    size_t      sessions;   // one symbol each
    size_t      workers;
    size_t      inFlight;   // per session
};

// The gate's limits (scripts/check_benchmark_regression.py) were measured on these:
// change one, or the flow below, and its noise has to be measured again.
constexpr Workload kWorkloads[] = {
    {"order-port", 1, 1, 1},
    {"order-port-async", 4, 2, 8},
};

constexpr const char* kUser = "bench";
constexpr const char* kSecret = "bench-only-not-a-secret";
constexpr ParticipantId kMaker = 1, kTaker = 2;
constexpr Price    kBid = 99'990, kAsk = 100'010;    // the touch, inside the band
constexpr Quantity kTouchQty = 1'000'000;            // more than the IOCs take
constexpr size_t   kMaxResting = 2000;
constexpr uint16_t kFirstPort = 30800;
constexpr int      kPortTries = 10;

struct Options {
    std::string engine, output = "order_path_results.json", dir;
    Workload    workload = kWorkloads[0];
    uint64_t    seed = 42;
    size_t      orders = 20'000;   // per session, a tenth of them more to warm up
};

OrderRequest request(OrderRequest::Type type, SymbolId symbol, OrderId id, ParticipantId who,
                     Side side, Price price, Quantity qty, OrderType orderType) {
    OrderRequest r{};
    r.type = type;
    r.symbolId = symbol;
    r.orderId = id;
    r.participantId = who;
    r.side = side;
    r.price = price;
    r.qty = qty;
    r.orderType = orderType;
    r.tif = TimeInForce::GTC;
    return r;
}

// Never empties the touch and never cancels an order that is gone.
std::vector<OrderRequest> makeFlow(uint64_t seed, SymbolId symbol, size_t count) {
    using Type = OrderRequest::Type;
    std::mt19937_64 rng(seed + symbol);
    std::vector<OrderRequest> flow{
        request(Type::NewOrder, symbol, 1, kMaker, Side::Buy, kBid, kTouchQty, OrderType::Limit),
        request(Type::NewOrder, symbol, 2, kMaker, Side::Sell, kAsk, kTouchQty, OrderType::Limit)};
    std::vector<std::pair<OrderId, Side>> resting;
    OrderId next = 3;
    while (flow.size() < count) {
        const auto kind = rng() % 100;
        const Side side = rng() % 2 == 0 ? Side::Buy : Side::Sell;
        if (kind < 10) {
            flow.push_back(request(Type::NewOrder, symbol, next++, kTaker, side,
                                   side == Side::Buy ? kAsk : kBid, 1, OrderType::IOC));
        } else if ((kind < 55 || resting.empty()) && resting.size() < kMaxResting) {
            const auto away = static_cast<Price>(1 + rng() % 2000);
            flow.push_back(request(Type::NewOrder, symbol, next, kMaker, side,
                                   side == Side::Buy ? kBid - away : kAsk + away,
                                   static_cast<Quantity>(1 + rng() % 100), OrderType::Limit));
            resting.emplace_back(next++, side);
        } else {
            std::swap(resting[rng() % resting.size()], resting.back());
            flow.push_back(request(Type::Cancel, symbol, resting.back().first, kMaker,
                                   resting.back().second, 0, 0, OrderType::Limit));
            resting.pop_back();
        }
    }
    return flow;
}

struct SessionResult {
    std::vector<double> ns;
    std::string error;
};

// Sends `flow`, never more than `inFlight` unanswered, and times each answer.
SessionResult drive(uint16_t port, const std::vector<OrderRequest>& flow, size_t inFlight,
                    size_t warmup) {
    TestClient c;
    Frame f;
    if (!c.connect(port)) return {{}, "cannot connect"};
    c.setRecvTimeout(10);
    if (!c.sendLogin(kUser, kSecret, 0) || !readFrame(c.fd(), f) || f.r.type != kAck)
        return {{}, "login refused"};

    SessionResult out;
    out.ns.reserve(flow.size());
    std::vector<Clock::time_point> sentAt(flow.size());
    size_t sent = 0, answered = 0, trades = 0;
    const auto iocs = static_cast<size_t>(std::count_if(flow.begin(), flow.end(),
        [](const OrderRequest& r) { return r.orderType == OrderType::IOC; }));
    // A fill's reports can follow its answer: read on until the last has come.
    while (answered < flow.size() || trades < 2 * iocs) {
        while (sent < flow.size() && sent - answered < inFlight) {
            sentAt[sent] = Clock::now();
            if (!c.sendOrderV2(flow[sent], sent)) return {{}, "send failed"};
            ++sent;
        }
        if (!readFrame(c.fd(), f))
            return {{}, "no frame after " + std::to_string(answered) + " answers and " +
                            std::to_string(trades) + " of " + std::to_string(2 * iocs) + " fills"};
        // Every session hears the fills of all of them: they share their participants.
        if (f.r.type == kTrade && f.r.trade.symbolId == flow[0].symbolId) ++trades;
        if (!f.isAnswer()) continue;
        const auto now = Clock::now();
        if (f.r.type != kAck || f.header.clientRequestId != answered)
            return {{}, "request " + std::to_string(answered) + " was not acknowledged in turn: " +
                            std::string(f.r.errorMessage,
                                        ::strnlen(f.r.errorMessage, sizeof f.r.errorMessage))};
        if (answered >= warmup)
            out.ns.push_back(std::chrono::duration<double, std::nano>(now - sentAt[answered]).count());
        ++answered;
    }
    return out;
}

// OrderEngine with the controls a venue runs with: credentials, a price band for
// every symbol, position limits and a journal. Its output goes to engine.log.
class Engine {
public:
    explicit Engine(fs::path dir) : dir_(std::move(dir)) {}
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;
    ~Engine() {
        if (pid_ > 0) {
            ::kill(pid_, SIGKILL);
            ::waitpid(pid_, nullptr, 0);
        }
    }

    bool boot(const Options& o) {
        std::ofstream(dir_ / "participants.cred")
            << kUser << ':' << kSecret << ':' << kMaker << ',' << kTaker << '\n';
        fs::permissions(dir_ / "participants.cred", fs::perms::owner_read | fs::perms::owner_write);
        std::ofstream conf(dir_ / "engine.conf");
        for (size_t s = 0; s < o.workload.sessions; ++s)
            conf << "instrument." << s << ".min_price = 1\ninstrument." << s
                 << ".max_price = 200000\n";
        conf << "participants = " << kMaker << ',' << kTaker << '\n';
        for (const ParticipantId p : {kMaker, kTaker})
            conf << "participant." << p << ".position_limit = 1000000000\n";
        conf.close();
        for (int i = 0; i < kPortTries && pid_ <= 0; ++i) {
            port_ = static_cast<uint16_t>(kFirstPort + 2 * i);
            pid_ = quietly([&] {
                return gwtest::startEngine(o.engine.c_str(), port_,
                    {"--config", (dir_ / "engine.conf").string(),
                     "--participant-credentials", (dir_ / "participants.cred").string(),
                     "--journal", (dir_ / "engine.wal").string(), "--admin-no-auth",
                     "--port", std::to_string(port_ + 1),
                     "--symbols", std::to_string(o.workload.sessions),
                     "--threads", std::to_string(o.workload.workers)});
            });
        }
        return pid_ > 0;
    }
    uint16_t port() const { return port_; }
    uintmax_t journalBytes() const {
        std::error_code ec;
        const auto n = fs::file_size(dir_ / "engine.wal", ec);
        return ec ? 0 : n;
    }
    bool stop() { return gwtest::stopCleanly(std::exchange(pid_, -1)); }
    void printLog() const {
        std::ifstream log(dir_ / "engine.log");
        std::fprintf(stderr, "--- engine.log ---\n%s\n",
                     std::string(std::istreambuf_iterator<char>(log), {}).c_str());
    }

private:
    // Runs `start` with stdout and stderr on engine.log, for the child to inherit.
    template <typename F>
    pid_t quietly(F start) {
        std::fflush(nullptr);
        const int out = ::dup(STDOUT_FILENO), err = ::dup(STDERR_FILENO);
        const int log = ::open((dir_ / "engine.log").c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
        ::dup2(log, STDOUT_FILENO);
        ::dup2(log, STDERR_FILENO);
        const pid_t pid = start();
        ::dup2(out, STDOUT_FILENO);
        ::dup2(err, STDERR_FILENO);
        for (const int fd : {out, err, log}) ::close(fd);
        return pid;
    }
    fs::path dir_;
    uint16_t port_{0};
    pid_t    pid_{-1};
};

// The fields scripts/check_benchmark_regression.py reads. tsc_ns_ratio is 1: the
// clock already counts nanoseconds, so there is no calibration to disagree on.
bool writeJson(const Options& o, std::vector<double>& ns) {
    std::sort(ns.begin(), ns.end());
    const auto at = [&](double p) {
        return ns[static_cast<size_t>(p * static_cast<double>(ns.size() - 1))];
    };
    const double mean = std::accumulate(ns.begin(), ns.end(), 0.0) / static_cast<double>(ns.size());
    std::printf("%s: %zu answers  p50 %.0f ns  p99 %.0f ns  mean %.0f ns\n", o.workload.name,
                ns.size(), at(0.50), at(0.99), mean);
    std::ofstream out(o.output);
    out << "{\"benchmark\": \"OrderPathBenchmark\", \"seed\": " << o.seed
        << ", \"iterations\": 1, \"mode\": \"full\", \"workload\": \"" << o.workload.name
        << "\", \"tsc_ns_ratio\": 1.0, \"count\": " << ns.size()
        << ",\n \"latency_ns\": {\"p50\": " << at(0.50) << ", \"p90\": " << at(0.90)
        << ", \"p99\": " << at(0.99) << ", \"p999\": " << at(0.999) << ", \"mean\": " << mean
        << ", \"min\": " << ns.front() << ", \"max\": " << ns.back() << "}}\n";
    out.close();
    if (!out) std::fprintf(stderr, "cannot write %s\n", o.output.c_str());
    return static_cast<bool>(out);
}

int fail(const Engine& engine, const std::string& why) {
    std::fprintf(stderr, "FAILED: %s\n", why.c_str());
    engine.printLog();
    return 1;
}

int run(const Options& o, const fs::path& dir) {
    const size_t warmup = o.orders / 10;
    std::vector<std::vector<OrderRequest>> flows;
    for (size_t s = 0; s < o.workload.sessions; ++s)
        flows.push_back(makeFlow(o.seed, static_cast<SymbolId>(s), warmup + o.orders));

    Engine engine(dir);
    if (!engine.boot(o)) return fail(engine, "the engine did not start");
    std::vector<SessionResult> results(flows.size());
    std::vector<std::thread> clients;
    for (size_t s = 0; s < flows.size(); ++s)
        clients.emplace_back([&, s] {
            results[s] = drive(engine.port(), flows[s], o.workload.inFlight, warmup);
        });
    for (auto& t : clients) t.join();
    // A journal that was not written would make a faster engine. Read before the
    // stop, whose checkpoint empties it.
    const uintmax_t journaled = engine.journalBytes();

    std::vector<double> all;
    for (const SessionResult& r : results) {
        if (!r.error.empty()) return fail(engine, r.error);
        all.insert(all.end(), r.ns.begin(), r.ns.end());
    }
    if (journaled < flows.size() * flows[0].size() * sizeof(JournalEntry))
        return fail(engine, "only " + std::to_string(journaled) + " bytes were journaled");
    if (!engine.stop()) return fail(engine, "the engine did not stop cleanly");
    return writeJson(o, all) ? 0 : 1;
}

int usage() {
    std::fprintf(stderr, "Usage: OrderPathBenchmark --engine PATH [--workload NAME] [--orders N]\n"
                         "         [--seed S] [--output PATH] [--dir DIR]\n\n"
                         "  order-port (default)  one session, one request at a time\n"
                         "  order-port-async      four sessions and symbols, two workers, 8 in flight\n");
    return 2;
}

}  // namespace

int main(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; i += 2) {
        const std::string_view flag = argv[i];
        if (i + 1 >= argc) return usage();
        const char* value = argv[i + 1];
        if (flag == "--engine") o.engine = value;
        else if (flag == "--output") o.output = value;
        else if (flag == "--dir") o.dir = value;
        else if (flag == "--seed") o.seed = std::strtoull(value, nullptr, 10);
        else if (flag == "--orders") o.orders = std::strtoull(value, nullptr, 10);
        else if (flag == "--workload") {
            const auto* w = std::find_if(std::begin(kWorkloads), std::end(kWorkloads),
                [&](const Workload& k) { return std::string_view(k.name) == value; });
            if (w == std::end(kWorkloads)) return usage();
            o.workload = *w;
        } else return usage();
    }
    if (o.engine.empty() || o.orders < 100) return usage();

    std::error_code ec;
    const fs::path parent = !o.dir.empty()                   ? fs::path(o.dir)
                            : fs::is_directory("/dev/shm", ec) ? fs::path("/dev/shm")
                                                               : fs::temp_directory_path();
    const fs::path dir = parent / ("ob-order-path-" + std::to_string(::getpid()));
    if (!fs::create_directory(dir, ec)) {
        std::fprintf(stderr, "cannot make %s\n", dir.c_str());
        return 1;
    }
    const int rc = run(o, dir);
    fs::remove_all(dir, ec);
    return rc;
}

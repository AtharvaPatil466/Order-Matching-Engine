// SoakHarness — runs the OrderEngine binary as docs/Runbook.md deploys it
// (journal, report store, credentials with a drop copy, admin token, ITCH with
// its store, a session schedule) and drives it over the order port for as long
// as asked, optionally kill -9-ing and restarting it under load. Every interval
// it samples the process and the engine into series.csv; at the end it stops
// the engine cleanly, restarts it, and checks the book and every report stream.
// The verdict and its reasons go to summary.txt (Runbook §12 says how to read
// it). Exit 0: PASS; 1: FAIL; 2: the harness could not run.
//
// Usage: SoakHarness --engine PATH --out DIR [--minutes M] [--rate R]
//          [--participants P] [--symbols S] [--threads T] [--interval SEC]
//          [--warmup-min W] [--restart-every-min K] [--session-schedule auto|off|SPEC]
//          [--port-base B] [--seed N] [--max-resting N]

#include "soak/SoakDropCopy.h"

#include <cinttypes>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <sstream>

using namespace soak;

namespace {

struct Config {
    std::string engine, out, schedule{"auto"};
    double minutes{6}, rate{200}, interval{10}, warmupMin{1}, restartEveryMin{0};
    size_t participants{4}, symbols{4}, threads{2}, maxResting{150};
    uint16_t portBase{30200};
    uint64_t seed{1};
};

bool parseArgs(int argc, char** argv, Config& c) {
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (i + 1 >= argc) return false;
        const char* v = argv[++i];
        if (a == "--engine") c.engine = v;
        else if (a == "--out") c.out = v;
        else if (a == "--minutes") c.minutes = std::atof(v);
        else if (a == "--rate") c.rate = std::atof(v);
        else if (a == "--participants") c.participants = size_t(std::atoi(v));
        else if (a == "--symbols") c.symbols = size_t(std::atoi(v));
        else if (a == "--threads") c.threads = size_t(std::atoi(v));
        else if (a == "--interval") c.interval = std::atof(v);
        else if (a == "--warmup-min") c.warmupMin = std::atof(v);
        else if (a == "--restart-every-min") c.restartEveryMin = std::atof(v);
        else if (a == "--session-schedule") c.schedule = v;
        else if (a == "--port-base") c.portBase = uint16_t(std::atoi(v));
        else if (a == "--seed") c.seed = std::strtoull(v, nullptr, 10);
        else if (a == "--max-resting") c.maxResting = size_t(std::atoi(v));
        else return false;
    }
    return !c.engine.empty() && !c.out.empty() && c.minutes > 0 && c.rate > 0 &&
           c.participants > 0 && c.participants < 900 && c.symbols > 0 && c.interval > 0;
}

std::string hhmm(long minuteOfDay) {
    char b[32];
    std::snprintf(b, sizeof b, "%02ld:%02ld", minuteOfDay / 60, minuteOfDay % 60);
    return b;
}

// Pre-open, open, closing auction and close at whole minutes inside the run,
// the close leaving time for the end checks; for a run of a day or more the
// close is 23:58 UTC so the next day's pre-open and open fall inside it.
// Empty, with `why`, when that cannot fit in today's UTC date.
std::string autoSchedule(double minutes, std::string& why) {
    const long now = long(std::time(nullptr) / 60 % 1440);
    const long g = std::clamp(long(minutes / 30), 1L, 10L);
    const long pre = now + g + (minutes < 60 ? 0 : 1), open = pre + g;
    long close = minutes >= 1440 ? 1438 : now + long(minutes) - g;
    const long closeAuction = close - g;
    if (closeAuction <= open || close > 1439) {
        why = "a run of " + std::to_string(long(minutes)) + " min starting " + hhmm(now) +
              " UTC cannot fit pre-open, open, closing auction and close before midnight UTC";
        return {};
    }
    return hhmm(pre) + "," + hhmm(open) + "," + hhmm(closeAuction) + "," + hhmm(close);
}

// ── /book ───────────────────────────────────────────────────────────────────
using Levels = std::vector<std::tuple<Price, Quantity, uint32_t>>;

Levels parseSide(const std::string& body, const std::string& side) {
    Levels out;
    size_t at = body.find("\"" + side + "\":[");
    if (at == std::string::npos) return out;
    const size_t end = body.find(']', at);
    for (at = body.find('{', at); at != std::string::npos && at < end; at = body.find('{', at + 1)) {
        const std::string obj = body.substr(at, body.find('}', at) - at);
        out.emplace_back(Price(jsonNum(obj, "price")), Quantity(jsonNum(obj, "qty")),
                         uint32_t(jsonNum(obj, "orders")));
    }
    return out;
}

// ── The run ─────────────────────────────────────────────────────────────────
struct Sample {
    double t{0};
    uint64_t epoch{0};
    bool restart{false}, continuous{true};
    ProcStats ps;
    double sinceBoot{0};
    long long requests{0}, journalBytes{0}, storeBytes{0}, itchStoreBytes{0}, reportsStored{0};
    double p50{0}, p99{0};
};

class Soak {
public:
    explicit Soak(Config c) : cfg_(std::move(c)) {}
    int run();

private:
    std::string path(const std::string& name) const { return cfg_.out + "/run/" + name; }
    void event(const std::string& what) {
        std::ofstream(cfg_.out + "/events.log", std::ios::app)
            << "[t+" << long(monoSec() - t0_) << "s] " << what << "\n";
        std::printf("[soak t+%lds] %s\n", long(monoSec() - t0_), what.c_str());
        std::fflush(stdout);
    }
    bool setup(std::string& err);
    bool boot(const std::string& why);
    void sample(bool restarted);
    void itchLoop();
    bool waitReady(uint64_t e, double limit);
    bool waitIdle(double limit);
    bool quiesce(double limit);
    std::string bookMismatch();
    void crashRestart();
    void endChecks();
    int judge();
    std::string metrics() { return httpGet(engine_.adminPort, "/metrics", engine_.token); }

    Config cfg_;
    Shared sh_;
    Engine engine_;
    std::vector<std::unique_ptr<Participant>> parts_;
    std::unique_ptr<DropCopy> dropCopy_;
    std::thread itch_;
    std::atomic<uint64_t> itchDatagrams_{0}, itchMessages_{0}, itchGaps_{0}, itchJumps_{0};
    std::atomic<bool> itchBooted_{false};   // the next jump is a new life's block
    std::atomic<double> lastBoot_{0};
    std::vector<Sample> samples_;
    std::ofstream csv_;
    double t0_{0};
    std::string scheduleSpec_;
    uint64_t kills_{0};
    uint64_t regenerated_{0};   // reports the restarts had to make again
    double bootSecMax_{0};
    std::vector<std::string> endNotes_;
    std::set<std::string> statesSeen_;
};

bool Soak::setup(std::string& err) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (fs::exists(cfg_.out + "/run", ec)) {
        err = cfg_.out + "/run exists: give each soak its own --out";
        return false;
    }
    fs::create_directories(cfg_.out + "/run", ec);
    fs::create_directories(cfg_.out + "/scratch", ec);
    if (ec) {
        err = "cannot create " + cfg_.out + ": " + ec.message();
        return false;
    }
    std::vector<ParticipantId> ids;
    {
        std::ofstream cred(path("participants.conf"));
        for (size_t i = 0; i < cfg_.participants; ++i) {
            const ParticipantId p = 100 + i;
            ids.push_back(p);
            cred << "p" << p << ":soak-secret-" << p << ":" << p << "\n";
        }
        cred << "audit:soak-dropcopy-secret:*:drop-copy\n";
    }
    ::chmod(path("participants.conf").c_str(), 0600);
    {
        std::ofstream conf(path("engine.conf"));
        for (size_t s = 0; s < cfg_.symbols; ++s)
            conf << "instrument." << s << ".min_price = " << sh_.minPrice << "\n"
                 << "instrument." << s << ".max_price = " << sh_.maxPrice << "\n";
        conf << "participants = ";
        for (size_t i = 0; i < ids.size(); ++i) conf << (i ? "," : "") << ids[i];
        conf << "\n";
        for (ParticipantId p : ids) conf << "participant." << p << ".position_limit = 1000000000\n";
        const long perPart = long(cfg_.rate / double(cfg_.participants));
        conf << "rate_limit.default_rate = " << std::max(1000L, 10 * perPart) << "\n"
             << "rate_limit.default_burst = 100\n";
    }
    if (cfg_.schedule == "auto") {
        scheduleSpec_ = autoSchedule(cfg_.minutes, err);
        if (scheduleSpec_.empty()) return false;
    } else if (cfg_.schedule != "off") {
        scheduleSpec_ = cfg_.schedule;
    }
    // The scheduler fires nothing on a Saturday or Sunday (UTC).
    const long today = long(std::time(nullptr) / 86400);
    for (long d = today; d <= today + long(cfg_.minutes / 1440); ++d)
        if (!scheduleSpec_.empty() && (d + 4) % 7 >= 5)   // 1970-01-01 was a Thursday
            endNotes_.push_back("the run spans a UTC weekend day: no session phase fires on it");
    const uint16_t b = cfg_.portBase;
    engine_.bin = cfg_.engine;
    engine_.logPath = cfg_.out + "/engine.log";
    engine_.token = "soak-admin-token-" + std::to_string(cfg_.seed);
    engine_.gatewayPort = b;
    engine_.adminPort = uint16_t(b + 1);
    engine_.env = {"OB_ADMIN_TOKEN=" + engine_.token};
    engine_.args = {"--threads", std::to_string(cfg_.threads), "--symbols",
                    std::to_string(cfg_.symbols), "--port", std::to_string(b + 1),
                    "--gateway-port", std::to_string(b), "--config", path("engine.conf"),
                    "--journal", path("journal.wal"), "--report-store", path("reports.store"),
                    "--participant-credentials", path("participants.conf"),
                    "--itch-dest", "127.0.0.1:" + std::to_string(b + 2),
                    "--itch-seq-file", path("itch.seq"), "--itch-store", path("itch.store"),
                    "--itch-retransmit-port", std::to_string(b + 3)};
    if (!scheduleSpec_.empty()) {
        engine_.args.push_back("--session-schedule");
        engine_.args.push_back(scheduleSpec_);
    }
    sh_.gatewayPort = b;
    sh_.symbols = cfg_.symbols;
    sh_.ratePerParticipant = cfg_.rate / double(cfg_.participants);
    sh_.maxResting = cfg_.maxResting;
    sh_.dayOrders = !scheduleSpec_.empty();
    sh_.seed = cfg_.seed;
    sh_.gtdMaxLifeSec = std::clamp(cfg_.minutes * 60 / 10, 10.0, 120.0);
    sh_.mid.reset(new std::atomic<int64_t>[cfg_.symbols]);
    for (size_t s = 0; s < cfg_.symbols; ++s) sh_.mid[s] = sh_.midStart;
    for (ParticipantId p : ids)
        parts_.push_back(std::make_unique<Participant>(sh_, p, "p" + std::to_string(p),
                                                       "soak-secret-" + std::to_string(p)));
    dropCopy_ = std::make_unique<DropCopy>(sh_, ids, "audit", "soak-dropcopy-secret");
    csv_.open(cfg_.out + "/series.csv");
    csv_ << "t_s,epoch,restart,states,rss_kb,fds,threads,requests,acks,errors,reports,"
            "dropcopy_reports,dropcopy_lag,rtt_n,rtt_p50_us,rtt_p99_us,rtt_p999_us,rtt_max_us,"
            "journal_bytes,store_bytes,itch_store_bytes,reports_stored,live_orders,"
            "reports_dropped,reports_withheld,store_failed,queue_dropped,backpressure,rate_limited,itch_halted,"
            "itch_store_failed,journal_write_failures,books_awaiting_resync,undelivered,"
            "resumes_served,reports_replayed,dropcopy_sessions,dropcopy_disconnects,"
            "participant_reconnects,itch_messages,itch_gaps\n";
    return true;
}

bool Soak::boot(const std::string& why) {
    std::string err;
    double took = 0;
    itchBooted_ = true;
    if (!engine_.start(err, took)) {
        sh_.fail.add("engine_boot_failed", why + ": " + err + "\n" + engine_.logTail(15));
        return false;
    }
    bootSecMax_ = std::max(bootSecMax_, took);
    lastBoot_ = monoSec();
    sh_.engineUp = true;
    ++sh_.epoch;
    event(why + ": OrderEngine pid " + std::to_string(engine_.pid) + " ready in " +
          std::to_string(took).substr(0, 5) + " s, life " + std::to_string(sh_.epoch.load()));
    return true;
}

bool Soak::waitReady(uint64_t e, double limit) {
    for (const double end = monoSec() + limit; monoSec() < end; sleepSec(0.05)) {
        bool all = true;
        for (auto& p : parts_) all = all && p->readyEpoch >= e;
        if (all) return true;
    }
    sh_.fail.add("participants_not_caught_up", "life " + std::to_string(e));
    return false;
}

bool Soak::waitIdle(double limit) {
    for (const double end = monoSec() + limit; monoSec() < end; sleepSec(0.02)) {
        bool all = true;
        for (auto& p : parts_) all = all && p->idle;
        if (all) return true;
    }
    return false;
}

// Every participant's stream and the drop copy's agree and stay still for 2 s.
bool Soak::quiesce(double limit) {
    std::string last;
    double stableSince = monoSec();
    for (const double end = monoSec() + limit; monoSec() < end; sleepSec(0.1)) {
        const auto dc = dropCopy_->streams();
        std::string now;
        bool agree = true;
        for (auto& p : parts_) {
            const uint64_t mine = p->stream().last;
            const auto it = dc.find(p->id());
            agree = agree && (mine == 0 ? it == dc.end() || it->second.last == 0
                                        : it != dc.end() && it->second.last == mine);
            now += std::to_string(mine) + ",";
        }
        if (!agree || now != last) {
            last = now;
            stableSince = monoSec();
        } else if (monoSec() - stableSince > 2) {
            return true;
        }
    }
    return false;
}

// The participants' resting limit orders against /book, every symbol, ten levels a side.
std::string Soak::bookMismatch() {
    std::map<std::tuple<SymbolId, int, Price>, std::pair<Quantity, uint32_t>> model;
    size_t gtd = 0, day = 0;
    for (auto& p : parts_) p->restingLevels(model, gtd, day);
    for (size_t s = 0; s < cfg_.symbols; ++s) {
        int code = 0;
        const std::string body =
            httpGet(engine_.adminPort, "/book?symbolId=" + std::to_string(s), engine_.token, &code);
        if (code != 200) return "/book?symbolId=" + std::to_string(s) + " answered " + std::to_string(code);
        for (const int side : {int(Side::Buy), int(Side::Sell)}) {
            Levels want;
            for (const auto& [k, v] : model)
                if (std::get<0>(k) == s && std::get<1>(k) == side)
                    want.emplace_back(std::get<2>(k), v.first, v.second);
            if (side == int(Side::Buy)) std::reverse(want.begin(), want.end());
            if (want.size() > 10) want.resize(10);
            const Levels got = parseSide(body, side == int(Side::Buy) ? "bids" : "asks");
            if (got != want)
                return "symbol " + std::to_string(s) + (side == int(Side::Buy) ? " bids" : " asks") +
                       ": /book has " + std::to_string(got.size()) + " levels, the reports " +
                       std::to_string(want.size()) + " (body " + body.substr(0, 300) + ")";
        }
    }
    return {};
}

void Soak::itchLoop() {
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    int big = 8 << 20;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &big, sizeof big);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(uint16_t(cfg_.portBase + 2));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
        sh_.fail.add("itch_bind_failed", std::strerror(errno));
        ::close(fd);
        return;
    }
    uint64_t expect = 0;
    unsigned char buf[2048];
    while (!sh_.stop) {
        pollfd p{fd, POLLIN, 0};
        if (::poll(&p, 1, 200) <= 0) continue;
        const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
        if (n < 20) continue;
        uint64_t seq = 0;
        for (int i = 10; i < 18; ++i) seq = seq << 8 | buf[i];
        const uint16_t count = uint16_t(buf[18] << 8 | buf[19]);
        ++itchDatagrams_;
        itchMessages_ += count == 0xFFFF ? 0 : count;
        // A new engine life may skip numbers (Runbook §8): not a loss.
        if (expect && seq > expect) (itchBooted_.exchange(false) ? itchJumps_ : itchGaps_) += seq - expect;
        else if (seq == expect) itchBooted_ = false;
        if (count != 0xFFFF) expect = std::max(expect, seq + count);
    }
    ::close(fd);
}

void Soak::sample(bool restarted) {
    Sample s;
    s.t = monoSec() - t0_;
    s.epoch = sh_.epoch;
    s.restart = restarted;
    s.sinceBoot = monoSec() - lastBoot_;
    s.ps = engine_.pid > 0 ? procStats(engine_.pid) : ProcStats{};
    const std::string m = metrics();
    const std::string prom = httpGet(engine_.adminPort, "/prometheus", engine_.token);
    std::string states;
    for (size_t sym = 0; sym < cfg_.symbols; ++sym) {
        const std::string body = httpGet(engine_.adminPort, "/auction?symbolId=" + std::to_string(sym), engine_.token);
        const size_t at = body.find("\"tradingState\":\"");
        const std::string st = at == std::string::npos ? "?" : body.substr(at + 16, body.find('"', at + 16) - at - 16);
        s.continuous = s.continuous && st == "Continuous";
        if (states.find(st) == std::string::npos) states += (states.empty() ? "" : "|") + st;
        statesSeen_.insert(st);
    }
    std::vector<double> rtt;
    long long acks = 0, errors = 0, reports = 0, live = 0, reconnects = 0;
    uint64_t lag = 0;
    const auto dc = dropCopy_->streams();
    for (auto& p : parts_) {
        const auto r = p->takeRtts();
        rtt.insert(rtt.end(), r.begin(), r.end());
        s.requests += p->c.sent;
        acks += p->c.acks;
        errors += p->c.errors;
        reports += p->c.reports;
        live += p->liveOrders();
        reconnects += p->c.reconnects;
        const auto it = dc.find(p->id());
        const uint64_t mine = p->stream().last, theirs = it == dc.end() ? 0 : it->second.last;
        lag += mine > theirs ? mine - theirs : theirs - mine;
    }
    std::sort(rtt.begin(), rtt.end());
    const auto pct = [&](double q) { return rtt.empty() ? 0.0 : rtt[size_t(q * double(rtt.size() - 1))]; };
    s.p50 = pct(0.5);
    s.p99 = pct(0.99);
    s.journalBytes = fileBytes(path("journal.wal"));
    s.storeBytes = fileBytes(path("reports.store"));
    s.itchStoreBytes = fileBytes(path("itch.store"));
    s.reportsStored = jsonNum(m, "gatewayReportsStored");
    // Counters that mean something was lost; each must stay 0.
    const std::vector<std::pair<std::string, long long>> loss = {
        {"reports_dropped", jsonNum(m, "gatewayReportsDropped")},
        {"reports_withheld", jsonNum(m, "gatewayReportsWithheld")},
        {"store_failed", jsonNum(m, "gatewayReportStoreFailed")},
        {"queue_dropped", jsonNum(m, "queueDropped")},
        {"backpressure", jsonNum(m, "backpressureRejected")},
        {"rate_limited", jsonNum(m, "rateLimited")},
        {"itch_halted", jsonNum(m, "itchHalted")},
        {"itch_store_failed", jsonNum(m, "itchStoreFailed")},
        {"journal_write_failures", std::max(0LL, promNum(prom, "journal_write_failures_total"))},
        {"books_awaiting_resync", jsonNum(m, "gatewayBooksAwaitingResync")}};
    std::ostringstream row;
    row << std::fixed << std::setprecision(1) << s.t << "," << s.epoch << "," << restarted << ","
        << states << "," << s.ps.rssKb << "," << s.ps.fds << "," << s.ps.threads << ","
        << s.requests << "," << acks << "," << errors << "," << reports << ","
        << dropCopy_->reports << "," << lag << "," << rtt.size() << "," << s.p50 << "," << s.p99
        << "," << pct(0.999) << "," << (rtt.empty() ? 0 : rtt.back()) << "," << s.journalBytes
        << "," << s.storeBytes << "," << s.itchStoreBytes << "," << s.reportsStored << "," << live;
    for (const auto& [name, v] : loss) {
        row << "," << v;
        if (v > 0 && !(name == "rate_limited" || name == "backpressure"))
            sh_.fail.add("loss_counter_" + name, std::to_string(v) + " at t+" + std::to_string(long(s.t)) + "s");
        if (v < 0 && name != "itch_store_failed" && !m.empty())
            sh_.fail.add("metric_missing", name);
    }
    row << "," << std::max(0LL, promNum(prom, "gateway_reports_undelivered_total")) << ","
        << jsonNum(m, "gatewayResumesServed") << "," << jsonNum(m, "gatewayReportsReplayed") << ","
        << jsonNum(m, "gatewayDropCopySessions") << "," << dropCopy_->disconnectsWhileUp << ","
        << reconnects << "," << itchMessages_ << "," << itchGaps_ << "\n";
    csv_ << row.str();
    csv_.flush();
    samples_.push_back(s);
}

void Soak::crashRestart() {
    sh_.engineUp = false;
    engine_.kill9();
    ++kills_;
    const double tKill = monoSec();
    std::vector<ParticipantId> ids;
    for (auto& p : parts_) ids.push_back(p->id());
    auto d = std::make_shared<Durable>(readDurable(path("journal.wal"), path("reports.store"),
                                                   cfg_.out + "/scratch", cfg_.symbols, sh_.minPrice,
                                                   sh_.maxPrice, ids));
    if (!d->error.empty()) sh_.fail.add("durable_read_failed", d->error);
    sh_.load = false;
    {
        std::lock_guard<std::mutex> l(sh_.crashM);
        sh_.crashEpoch = sh_.epoch + 1;
        sh_.durable = d;
    }
    if (!boot("kill -9 #" + std::to_string(kills_) + " (" + std::to_string(d->orders.size()) +
              " orders durable), restart")) return;
    if (!waitReady(sh_.epoch, 600)) return;
    std::string bad;
    for (int i = 0; i < 5 && !(bad = bookMismatch()).empty(); ++i) sleepSec(1);
    if (!bad.empty()) sh_.fail.add("book_after_crash_differs", bad);
    uint64_t orphans = 0, ended = 0, corrected = 0;
    for (auto& p : parts_) {
        orphans += p->c.orphanResting;
        ended += p->c.endedUnreported;
        corrected += p->c.leavesCorrected;
    }
    event("caught up after kill -9 #" + std::to_string(kills_) + " in " +
          std::to_string(long(monoSec() - tKill)) + " s; so far, acked orders whose reports a crash lost: " +
          std::to_string(orphans) + " resting, " + std::to_string(ended) + " ended; models corrected " +
          std::to_string(corrected) + "; reports the restart had to make again " +
          std::to_string(d->regenerated));
    regenerated_ += d->regenerated;
    sh_.load = true;
}

void Soak::endChecks() {
    sh_.load = false;
    if (!waitIdle(60)) sh_.fail.add("end_requests_stuck", "a request had no answer at the end");
    if (!quiesce(120)) sh_.fail.add("end_streams_never_agreed", "participants and drop copy never agreed");
    size_t gtd = 0, day = 0;
    {
        std::map<std::tuple<SymbolId, int, Price>, std::pair<Quantity, uint32_t>> unused;
        for (auto& p : parts_) p->restingLevels(unused, gtd, day);
    }
    endNotes_.push_back("resting at the end: " + std::to_string(gtd) + " GTD, " + std::to_string(day) + " DAY");
    if (const std::string bad = bookMismatch(); !bad.empty()) sh_.fail.add("end_book_differs_from_reports", bad);
    std::vector<std::string> before;
    for (size_t s = 0; s < cfg_.symbols; ++s)
        before.push_back(httpGet(engine_.adminPort, "/book?symbolId=" + std::to_string(s), engine_.token));
    // A clean stop, a restart on the same journal and store, the same book.
    sh_.engineUp = false;
    double took = 0;
    const bool clean = engine_.stop(120, took);
    endNotes_.push_back("clean stop took " + std::to_string(took).substr(0, 5) + " s, exit " +
                        (clean ? "0" : "status " + std::to_string(engine_.lastExit)));
    if (!clean) sh_.fail.add("end_stop_not_clean", engine_.logTail(15));
    if (!boot("end check: restart after a clean stop") || !waitReady(sh_.epoch, 600)) return;
    for (size_t s = 0; s < cfg_.symbols; ++s) {
        const std::string after =
            httpGet(engine_.adminPort, "/book?symbolId=" + std::to_string(s), engine_.token);
        if (after != before[s])
            sh_.fail.add("end_book_changed_by_restart", "symbol " + std::to_string(s) + ": before " +
                                                            before[s].substr(0, 200) + " after " +
                                                            after.substr(0, 200));
    }
    // Every stream, read again from 0, is the one its owner and the drop copy saw.
    const auto dc = dropCopy_->streams();
    for (auto& p : parts_) {
        const StreamTrack live = p->stream();
        for (const bool asDropCopy : {false, true}) {
            uint64_t end = 0;
            std::string err;
            const StreamTrack again = readStreamFromZero(
                sh_.gatewayPort, asDropCopy ? "audit" : p->user(),
                asDropCopy ? "soak-dropcopy-secret" : p->secret(), p->id(), end, err);
            const std::string who = (asDropCopy ? "drop copy for " : "participant ") + std::to_string(p->id());
            if (!err.empty()) sh_.fail.add("end_resume_from_zero_failed", who + ": " + err);
            else if (end != live.last || again.last != live.last || again.digest != live.digest)
                sh_.fail.add("end_resume_from_zero_differs",
                             who + ": live " + std::to_string(live.last) + " reports, store " +
                                 std::to_string(end) + ", read " + std::to_string(again.last) +
                                 (again.digest == live.digest ? "" : ", digests differ"));
        }
        const auto it = dc.find(p->id());
        if (it == dc.end() ? live.last != 0 : it->second.last != live.last || it->second.digest != live.digest)
            sh_.fail.add("end_drop_copy_differs", "participant " + std::to_string(p->id()));
    }
    // Cancel everything the reports say rests; nothing may be left.
    for (auto& p : parts_) p->drain = true;
    for (const double end = monoSec() + 300; monoSec() < end; sleepSec(0.05)) {
        bool all = true;
        for (auto& p : parts_) all = all && p->drained;
        if (all) break;
    }
    for (size_t s = 0; s < cfg_.symbols; ++s) {
        const std::string body = httpGet(engine_.adminPort, "/book?symbolId=" + std::to_string(s), engine_.token);
        if (!parseSide(body, "bids").empty() || !parseSide(body, "asks").empty())
            sh_.fail.add("end_book_not_empty_after_drain", "symbol " + std::to_string(s) + ": " + body.substr(0, 300));
    }
    sh_.engineUp = false;
    if (!engine_.stop(120, took)) sh_.fail.add("final_stop_not_clean", engine_.logTail(15));
}


int Soak::run() {
    std::string err;
    if (!setup(err)) {
        std::fprintf(stderr, "SoakHarness: %s\n", err.c_str());
        return 2;
    }
    t0_ = monoSec();
    event("soak " + std::to_string(cfg_.minutes) + " min, " + std::to_string(long(cfg_.rate)) +
          " requests/s over " + std::to_string(cfg_.participants) + " participants, " +
          std::to_string(cfg_.symbols) + " symbols, restart every " +
          std::to_string(cfg_.restartEveryMin) + " min, session schedule " +
          (scheduleSpec_.empty() ? "off" : scheduleSpec_ + " UTC"));
    itch_ = std::thread([this] { itchLoop(); });
    bool ok = boot("start");
    if (ok) {
        for (auto& p : parts_) p->start();
        dropCopy_->start();
        ok = waitReady(1, 120);
    }
    if (ok) {
        sh_.load = true;
        const double end = t0_ + cfg_.minutes * 60;
        double nextSample = monoSec() + cfg_.interval;
        double nextKill = cfg_.restartEveryMin > 0 ? monoSec() + cfg_.restartEveryMin * 60 : 1e18;
        bool restarted = false;
        while (monoSec() < end) {
            if (!engine_.alive()) {
                sh_.fail.add("engine_died", "wait status " + std::to_string(engine_.lastExit) + "\n" +
                                                engine_.logTail(20));
                break;
            }
            if (monoSec() > end - sh_.gtdMaxLifeSec - 5) sh_.noNewGtd = true;
            if (monoSec() >= nextKill && monoSec() < end - 60) {
                crashRestart();
                restarted = true;
                nextKill += cfg_.restartEveryMin * 60;
                if (!engine_.alive()) break;
            }
            if (monoSec() >= nextSample) {
                sample(restarted);
                restarted = false;
                nextSample += cfg_.interval;
            }
            sleepSec(0.05);
        }
        if (engine_.alive()) endChecks();
    }
    sh_.stop = true;
    for (auto& p : parts_) p->join();
    dropCopy_->join();
    itch_.join();
    engine_.kill9();
    return judge();
}

// Least-squares slope of (seconds, KiB) points, as MiB a day.
double growthPerDayMb(const std::vector<std::pair<double, double>>& pts) {
    double st = 0, sy = 0, stt = 0, sty = 0;
    for (const auto& [t, y] : pts) {
        st += t; sy += y; stt += t * t; sty += t * y;
    }
    const double n = double(pts.size()), den = n * stt - st * st;
    return den == 0 ? 0 : (n * sty - st * sy) / den * 86400 / 1024;
}

double median(std::vector<double> v) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

// First-quarter and last-quarter medians of a series; {0,0} when it is short.
std::pair<double, double> ends(const std::vector<double>& v, size_t minLen) {
    if (v.size() < minLen) return {0, 0};
    const size_t k = std::max<size_t>(2, v.size() / 4);
    return {median({v.begin(), v.begin() + long(k)}), median({v.end() - long(k), v.end()})};
}

std::string fmt(double v, int prec = 1) {
    std::ostringstream o;
    o << std::fixed << std::setprecision(prec) << v;
    return o.str();
}

int Soak::judge() {
    std::vector<std::string> reasons, notes, warns;
    for (const auto& [kind, n] : sh_.fail.counts()) reasons.push_back(kind + " x" + std::to_string(n));
    // Footprint, per engine life, after its warm-up.
    const double warm = cfg_.warmupMin * 60;
    std::map<uint64_t, std::vector<const Sample*>> lives;
    for (const Sample& s : samples_)
        if (s.sinceBoot >= warm && s.ps.rssKb > 0) lives[s.epoch].push_back(&s);
    bool judgedFootprint = false;
    for (const auto& [life, v] : lives) {
        if (v.size() < 4 || v.back()->t - v.front()->t < 600) continue;
        judgedFootprint = true;
        // RSS less the store's index (4 bytes a report, by design), as a line over time.
        std::vector<std::pair<double, double>> pts;
        for (const Sample* s : v)
            pts.emplace_back(s->t, double(s->ps.rssKb) - 4.0 * double(s->reportsStored) / 1024);
        const double perDayMb = growthPerDayMb(pts), baseMb = double(v.front()->ps.rssKb) / 1024;
        const double limitMb = std::max(64.0, 0.25 * baseMb);
        long long fdMin = v.front()->ps.fds, fdMax = fdMin, thMin = v.front()->ps.threads, thMax = thMin;
        for (const Sample* s : v) {
            fdMax = std::max(fdMax, s->ps.fds); fdMin = std::min(fdMin, s->ps.fds);
            thMax = std::max(thMax, s->ps.threads); thMin = std::min(thMin, s->ps.threads);
        }
        notes.push_back("life " + std::to_string(life) + ": RSS " + fmt(baseMb) + " -> " +
                        fmt(double(v.back()->ps.rssKb) / 1024) + " MiB over " +
                        fmt((v.back()->t - v.front()->t) / 60) + " min; growth beyond the store index " +
                        fmt(perDayMb) + " MiB/day (limit " + fmt(limitMb) + "); fds " +
                        std::to_string(fdMin) + "-" + std::to_string(fdMax) + "; threads " +
                        std::to_string(thMin) + "-" + std::to_string(thMax));
        if (perDayMb > limitMb) reasons.push_back("rss_growth life " + std::to_string(life) + ": " + fmt(perDayMb) + " MiB/day");
        if (fdMax - v.front()->ps.fds > 4) reasons.push_back("fd_growth life " + std::to_string(life));
        if (thMax - thMin > 2) reasons.push_back("thread_count_changed life " + std::to_string(life));
    }
    if (!judgedFootprint)
        warns.push_back("footprint not judged: no engine life ran 10 min past its warm-up");
    // Latency and bytes per request, over steady intervals only.
    std::vector<double> p50, p99, jb, sb, ib;
    for (size_t i = 1; i < samples_.size(); ++i) {
        const Sample &a = samples_[i - 1], &b = samples_[i];
        if (b.restart || !b.continuous || b.sinceBoot < warm || b.epoch != a.epoch || !a.continuous) continue;
        if (b.p50 > 0) { p50.push_back(b.p50); p99.push_back(b.p99); }
        const double dr = double(b.requests - a.requests);
        if (dr <= 0 || b.journalBytes < a.journalBytes) continue;   // a checkpoint shrank the journal
        jb.push_back(double(b.journalBytes - a.journalBytes) / dr);
        sb.push_back(double(b.storeBytes - a.storeBytes) / dr);
        ib.push_back(double(b.itchStoreBytes - a.itchStoreBytes) / dr);
    }
    if (const auto [b50, t50] = ends(p50, 8); b50 > 0) {
        const auto [b99, t99] = ends(p99, 8);
        notes.push_back("round trip p50 " + fmt(b50) + " -> " + fmt(t50) + " us, p99 " + fmt(b99) +
                        " -> " + fmt(t99) + " us (first vs last quarter of steady intervals)");
        if (t50 > 4 * b50) reasons.push_back("latency_drift p50 x" + fmt(t50 / b50));
        if (t99 > 4 * b99) warns.push_back("p99 drift x" + fmt(t99 / b99) + " (not judged: a shared host moves it)");
    } else {
        warns.push_back("latency drift not judged: fewer than 8 steady intervals");
    }
    for (const auto& [name, v] : {std::make_pair("journal", &jb), std::make_pair("report store", &sb),
                                  std::make_pair("ITCH store", &ib)}) {
        const auto [first, last] = ends(*v, 8);
        if (first <= 0) {
            warns.push_back(std::string(name) + " bytes per request not judged: fewer than 8 steady intervals");
            continue;
        }
        notes.push_back(std::string(name) + " bytes per request " + fmt(first) + " -> " + fmt(last));
        if (last > 1.5 * first || last < first / 1.5)
            reasons.push_back(std::string("bytes_per_request_drift ") + name);
    }
    // Counts.
    Participant::Counters sum;
    std::map<std::string, uint64_t> rejects;
    for (auto& p : parts_) {
        for (const auto& [k, n] : p->rejectReasons()) rejects[k] += n;
#define ADD(f) sum.f += p->c.f.load()
        ADD(sent); ADD(acks); ADD(errors); ADD(reports); ADD(fills); ADD(bookRejects);
        ADD(cancelsNotFound); ADD(staleNotFound); ADD(disconnectsUnderLoad); ADD(disconnectsIdle);
        ADD(reconnects); ADD(orphanResting); ADD(endedUnreported); ADD(leavesCorrected);
        ADD(inflightAtCrash); ADD(dayCancels); ADD(expiries); ADD(preResumeDropped);
#undef ADD
    }
    if (sum.disconnectsUnderLoad > 0)
        warns.push_back(std::to_string(sum.disconnectsUnderLoad.load()) + " participant disconnects under load");
    const bool pass = reasons.empty();
    std::ofstream o(cfg_.out + "/summary.txt");
    o << "VERDICT: " << (pass ? "PASS" : "FAIL") << "\n";
    for (const auto& r : reasons) o << "  reason: " << r << "\n";
    for (const auto& w : warns) o << "  warning: " << w << "\n";
    o << "\nrun: " << cfg_.minutes << " min (" << fmt((monoSec() - t0_) / 60) << " min wall), "
      << cfg_.rate << " requests/s target, " << cfg_.participants << " participants, "
      << cfg_.symbols << " symbols, " << cfg_.threads << " workers, interval " << cfg_.interval
      << " s, warm-up " << cfg_.warmupMin << " min, kill -9 every " << cfg_.restartEveryMin
      << " min, session schedule " << (scheduleSpec_.empty() ? "off" : scheduleSpec_) << ", seed "
      << cfg_.seed << "\nengine: " << cfg_.engine << "\n\n";
    o << "requests " << sum.sent << " (acks " << sum.acks << ", errors " << sum.errors
      << "), reports " << sum.reports << ", fills " << sum.fills << ", drop copy reports "
      << dropCopy_->reports << ", digests compared with the drop copy " << sh_.cps.compared << "\n";
    o << "achieved rate " << fmt(double(sum.sent) / std::max(1.0, cfg_.minutes * 60)) << " requests/s\n";
    o << "kill -9 restarts " << kills_ << "; acked orders whose reports a crash lost: "
      << sum.orphanResting << " still resting, " << sum.endedUnreported << " ended; models corrected "
      << sum.leavesCorrected << "; reports made again from the journal " << regenerated_
      << "; requests in flight at a kill " << sum.inflightAtCrash
      << "; slowest boot " << fmt(bootSecMax_) << " s\n";
    o << "book rejects " << sum.bookRejects << ", cancels of an order already gone "
      << sum.cancelsNotFound << ", DAY orders cancelled by the close " << sum.dayCancels
      << ", GTD expiries " << sum.expiries << "\n";
    o << "participant disconnects: under load " << sum.disconnectsUnderLoad << ", while paused "
      << sum.disconnectsIdle << "; reconnects within an engine life " << sum.reconnects
      << "; drop copy disconnects while the engine was up " << dropCopy_->disconnectsWhileUp
      << "; live reports dropped before a resume's Ack (the replay repeats them): participants "
      << sum.preResumeDropped << ", drop copy " << dropCopy_->preResumeDropped << "\n";
    o << "ITCH: " << itchDatagrams_ << " datagrams, " << itchMessages_ << " messages, "
      << itchGaps_ << " numbers missing (loopback UDP, not judged), " << itchJumps_
      << " skipped at restarts\n";
    o << "trading states seen:";
    for (const auto& s : statesSeen_) o << " " << s;
    o << "\n\n";
    for (const auto& n : notes) o << n << "\n";
    for (const auto& n : endNotes_) o << n << "\n";
    o << "\nrejects and errors by reason:\n";
    for (const auto& [k, n] : rejects) o << "  " << k << ": " << n << "\n";
    o << "\nfailure details (first 5 of each kind):\n";
    for (const auto& d : sh_.fail.details()) o << "  " << d << "\n";
    o.close();
    std::ifstream in(cfg_.out + "/summary.txt");
    std::cout << in.rdbuf();
    return pass ? 0 : 1;
}

}  // namespace

// The judging rules on series whose answer is known: ctest SoakHarnessSelfTest.
int selfTest() {
    int bad = 0;
    const auto expect = [&](bool ok, const char* what) {
        if (!ok) std::fprintf(stderr, "self-test FAILED: %s\n", what);
        bad += !ok;
    };
    std::vector<std::pair<double, double>> flat, leak, noisy;
    for (int i = 0; i < 60; ++i) {
        flat.emplace_back(60.0 * i, 20480);
        leak.emplace_back(60.0 * i, 20480 + 1024.0 * i);   // 1 MiB a minute
        noisy.emplace_back(60.0 * i, 20480 + (i % 2 ? 4096 : -4096));
    }
    expect(std::abs(growthPerDayMb(flat)) < 1e-9, "flat RSS has no growth");
    expect(std::abs(growthPerDayMb(leak) - 1440) < 1e-6, "1 MiB/min is 1440 MiB/day");
    expect(std::abs(growthPerDayMb(noisy)) < 64, "alternating RSS is not a leak");
    std::vector<double> steady(40, 100.0), drifting;
    for (int i = 0; i < 40; ++i) drifting.push_back(100.0 * (1 + i / 4));
    expect(ends(steady, 8) == std::make_pair(100.0, 100.0), "a steady series has equal ends");
    expect(ends(drifting, 8).second > 4 * ends(drifting, 8).first, "a 10x climb shows at the ends");
    expect(ends(steady, 41).first == 0, "a short series is not judged");
    StreamTrack t;
    GatewayResponse r{};
    expect(t.apply(1, r) && t.apply(2, r), "1, 2 is a stream");
    const uint64_t d = t.digest;
    expect(!t.apply(2, r) && !t.apply(4, r) && t.last == 2 && t.digest == d, "a duplicate and a gap are refused");
    StreamTrack u;
    r.orderId = 9;
    expect(u.apply(1, GatewayResponse{}) && u.apply(2, r) && u.digest != d, "the digest covers the report");
    std::puts(bad ? "SoakHarness self-test FAILED" : "SoakHarness self-test passed");
    return bad ? 1 : 0;
}

int main(int argc, char** argv) {
    if (argc == 2 && std::string(argv[1]) == "--self-test") return selfTest();
    Config cfg;
    if (!parseArgs(argc, argv, cfg)) {
        std::fprintf(stderr,
                     "usage: %s --engine PATH --out DIR [--minutes M] [--rate R] [--participants P]\n"
                     "       [--symbols S] [--threads T] [--interval SEC] [--warmup-min W]\n"
                     "       [--restart-every-min K] [--session-schedule auto|off|SPEC]\n"
                     "       [--port-base B] [--seed N] [--max-resting N]\n",
                     argv[0]);
        return 2;
    }
    std::signal(SIGPIPE, SIG_IGN);
    return Soak(cfg).run();
}

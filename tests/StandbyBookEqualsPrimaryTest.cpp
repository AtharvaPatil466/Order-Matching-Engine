// StandbyBookEqualsPrimaryTest — a standby that has taken a primary's journal
// through record N holds what a primary cut at N holds (docs/HighAvailability.md
// 11, phase 1; invariants 1 to 3): every order with all it carries, trade ids,
// event numbers, sessions, positions, kill switches, and every participant's
// report stream, number for number.
//
// A venue runs a random flow of every order type on several books and workers,
// with auctions, kills, throttles and a halted symbol, behind the order port with
// a report store. A standby then takes its journal in random batches. At many
// cuts it is compared with a node that boots on the primary's journal cut there,
// and at the end with the live venue itself.
//   plain       the standby runs throughout
//   restarts    it is stopped and booted again at every cut
//   checkpoints it takes its own checkpoints as it goes, and restarts from them
//   copy        it is made from a copy of a primary that has checkpointed, whose
//               report store was copied later and is ahead of the journal
//   refusals    what it does when it cannot be equal: it stops, stays up, and is
//               not promoted (a record its books refuse, a report that is not the
//               stored one, a store that is not the primary's, a full disk)

#include "FaultInjector.h"
#include "StandbyNode.h"
#include "TempPath.h"

#include <csignal>
#include <filesystem>
#include <random>
#include <sys/resource.h>

using namespace OrderMatcher;
using namespace reportflow;
namespace fs = std::filesystem;

namespace {

struct Files {
    std::string journal, store;
    explicit Files(const std::string& name)
        : journal(uniqueTempPath("standby_" + name + ".wal")), store(journal + ".reports") {
        clear();
    }
    ~Files() { clear(); }
    void clear() const {
        for (const char* end : {"", ".term", ".standby", ".reports", ".tmp", ".torn"})
            fs::remove(journal + end);
    }
};

// Runs the venue over `f`, and returns the state it ends in.
std::string livePrimary(const Files& f, uint32_t seed, int requests, bool cleanStop) {
    MatchingEngine engine;
    configureNode(engine);
    auto store = std::make_unique<ReportStore>();
    std::string err;
    CHECK(store->open(f.store, err), err.c_str());
    ReportRebuild rebuild(*store);
    engine.setReplayListener(&rebuild);
    CHECK(boot(engine, f.journal, false) == 0, "the primary boots");
    engine.setReplayListener(nullptr);
    CHECK(rebuild.finish(err), err.c_str());
    TcpGateway gateway(engine);
    gateway.enableExecutionReports();
    CHECK(gateway.adoptReportStore(std::move(store), err), err.c_str());
    engine.startAsync(3);
    engine.startExpiryTimer(3);
    CHECK(gateway.start(0), "gateway start");
    std::vector<std::thread> flow;
    for (SymbolId s = 0; s < kSymbols; ++s)
        flow.emplace_back(trade, std::ref(engine), s, seed * 17 + s, requests);
    std::vector<SymbolId> all;
    for (SymbolId s = 0; s < kSymbols; ++s) all.push_back(s);
    for (int round = 0; round < 3; ++round) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        engine.setTradingStateBatch(all, TradingState::AuctionOpen);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        engine.setTradingStateBatch(all, TradingState::Continuous);
        engine.killSwitch(1 + static_cast<ParticipantId>(round) % kParticipants);
        engine.getKillSwitch().throttle(4, 0.5);
        engine.getKillSwitch().haltSymbol(2);
        engine.setKillSwitch(true);
        engine.setKillSwitch(false);
        engine.getKillSwitch().reset();
    }
    for (auto& t : flow) t.join();
    engine.getKillSwitch().throttle(5, 0.25);
    engine.getKillSwitch().haltSymbol(1);
    engine.stopExpiryTimer();
    engine.waitForDrain();
    gateway.stop();
    const std::string state = stateOf(engine);
    if (cleanStop) (void)engine.gracefulShutdown();
    engine.stopAsync();
    CHECK(gateway.reportsDropped() == 0, "a report was dropped: its number is gone");
    return state;
}

// The primary cut at `through`: its journal ends there, and it boots.
struct CutPrimary {
    Files f;
    MatchingEngine engine;
    ReportStore store;
    CutPrimary(const std::string& journal, uint64_t through) : f("cut") {
        fs::copy_file(journal, f.journal);
        fs::resize_file(f.journal, sizeof(JournalFileHeader) + through * sizeof(JournalEntry));
        configureNode(engine);
        std::string err;
        CHECK(store.open(f.store, err), err.c_str());
        ReportRebuild rebuild(store);
        engine.setReplayListener(&rebuild);
        CHECK(boot(engine, f.journal, false) == 0, "the cut primary boots");
        engine.setReplayListener(nullptr);
        CHECK(rebuild.finish(err), err.c_str());
    }
};

// The standby's log is the primary's, record for record, as far as both hold.
void samePrefix(const std::vector<JournalEntry>& primary, const std::string& standby) {
    const std::vector<JournalEntry> mine = logOf(standby);
    for (const JournalEntry& e : mine) {
        const uint64_t index = e.logIndex;
        CHECK(index <= primary.back().logIndex, "the standby has a record the primary has not");
        const JournalEntry& p = primary[index - primary.front().logIndex];
        CHECK(p.logIndex == index && p.term == e.term &&
                  Journal::recordDigest(p) == Journal::recordDigest(e),
              "a record differs");
    }
}

std::string stateNow(StandbyNode& n) {
    n.engine.finishReplay();   // positions are worked out here
    std::string s = stateOf(n.engine);
    n.engine.beginReplay();
    return s;
}

void follows(const char* name, uint32_t seed, bool restarts, size_t checkpointAt) {
    Files primary("primary"), standby("standby");
    const std::string live = livePrimary(primary, seed, 700, false);
    const std::vector<JournalEntry> log = logOf(primary.journal);
    CHECK(log.size() > 1000 && log.front().logIndex == 1, "the whole journal is there");

    auto node = std::make_unique<StandbyNode>(standby.journal, standby.store, nullptr, checkpointAt);
    CHECK(node->ok(), node->err.c_str());
    std::mt19937 rng(seed);
    size_t at = 0, cuts = 0, checkpoints = 0;
    const size_t every = log.size() / 12;
    while (at < log.size()) {
        const size_t n = std::min<size_t>(1 + rng() % 60, log.size() - at);
        CHECK(node->standby->append({log.data() + at, n}, node->err), node->err.c_str());
        const size_t before = at;
        at += n;
        CHECK(node->standby->last().index == at, "it says how far it is");
        if (at / every == before / every && at != log.size()) continue;
        ++cuts;
        if (restarts) {
            node.reset();
            node = std::make_unique<StandbyNode>(standby.journal, standby.store, nullptr, checkpointAt);
            CHECK(node->ok(), node->err.c_str());
        }
        if (logOf(standby.journal).size() < at) ++checkpoints;
        CutPrimary cut(primary.journal, at);
        sameState(stateOf(cut.engine), stateNow(*node), "at record " + std::to_string(at));
        sameStreams(cut.store, *node->store, 0);
        samePrefix(log, standby.journal);
    }
    sameState(live, stateNow(*node), "the live venue's end");
    ReportStore liveStore;
    CHECK(liveStore.open(primary.store, node->err), node->err.c_str());
    sameStreams(liveStore, *node->store, 20);
    CHECK((checkpoints > 0) == (checkpointAt < log.size()), "the checkpoints that were asked for");
    std::printf("PASS %s, seed %u: %zu records, %zu cuts, %zu of them behind a checkpoint\n", name,
                seed, log.size(), cuts, checkpoints);
}

void aCopyOfARunningVenueFollows(uint32_t seed) {
    Files primary("primary"), standby("standby");
    (void)livePrimary(primary, seed, 300, true);
    fs::copy_file(primary.journal, standby.journal);
    fs::copy_file(primary.journal + ".term", standby.journal + ".term");
    const std::string live = livePrimary(primary, seed + 1, 300, false);
    fs::copy_file(primary.store, standby.store);   // later than the journal, so ahead of it
    const std::vector<JournalEntry> log = logOf(primary.journal);
    CHECK(!log.empty() && log.front().logIndex > 1, "the primary has checkpointed");

    StandbyNode node(standby.journal, standby.store);
    CHECK(node.ok(), node.err.c_str());
    const uint64_t had = node.store->reportsStored();
    for (size_t at = 0; at < log.size(); at += 50)
        CHECK(node.standby->append({log.data() + at, std::min<size_t>(50, log.size() - at)}, node.err),
              node.err.c_str());
    sameState(live, stateNow(node), "a standby made from a copy");
    CHECK(node.store->reportsStored() == had, "a report it had was stored again");
    ReportStore liveStore;
    CHECK(liveStore.open(primary.store, node.err), node.err.c_str());
    sameStreams(liveStore, *node.store, 1);
    std::puts("PASS copy: a checkpointed primary's journal, and its store copied later");
}

// ── What it does when it cannot be equal ────────────────────────────────────

// A few orders of a primary whose band is as wide as configure() makes it.
std::vector<JournalEntry> shortLog(const Files& f) {
    {
        MatchingEngine e;
        configureNode(e);
        CHECK(boot(e, f.journal, false) == 0, "boot");
        e.start();
        for (OrderId id = 1; id <= 6; ++id)
            (void)e.submitOrder(0, id, 1 + static_cast<ParticipantId>(id % 2),
                                id % 2 ? Side::Buy : Side::Sell, id < 5 ? 1000 : 3000, 5,
                                OrderType::Limit);
        e.stop();
    }
    return logOf(f.journal);
}

void stopped(StandbyNode& n, const std::vector<JournalEntry>& log, size_t from, const char* says) {
    std::string err;
    CHECK(!n.standby->append({log.data() + from, log.size() - from}, err), "the batch is refused");
    CHECK(err.find(says) != std::string::npos, err.c_str());
    CHECK(n.standby->fault() == err && n.standby->status().lastRefusal == err, "and it says so");
    const LogPosition at = n.standby->last();
    std::string again;
    CHECK(!n.standby->append({log.data() + at.index, log.size() - at.index}, again) && again == err,
          "it takes nothing more");
    CHECK(n.standby->last().index == at.index, "not even into its journal");
    uint64_t term = 0;
    CHECK(!n.standby->promote(term, again) && again == err, "it is not promoted");
    CHECK(term == 0 && n.standby->term() == 1 && !n.standby->promoted(), "and stays in its term");
    n.standby->stopLinkIfFaulted();
    CHECK(n.linkStopped, "it lets go of the primary");
}

void aRecordItsBooksRefuseStopsIt() {
    Files primary("primary"), standby("standby");
    const std::vector<JournalEntry> log = shortLog(primary);
    StandbyNode n(standby.journal, standby.store);
    CHECK(n.ok(), n.err.c_str());
    n.engine.getOrderBook(0)->setPriceRange(1, 2000);   // configured apart: 3000 is outside
    CHECK(n.standby->append({log.data(), 2}, n.err), n.err.c_str());
    stopped(n, log, 2, "the two nodes differ");
    std::puts("PASS refusal: a record the books refuse");
}

void aReportThatIsNotTheStoredOneStopsIt() {
    Files primary("primary"), standby("standby");
    const std::vector<JournalEntry> log = shortLog(primary);
    {
        ReportStore other;   // marked through 1, then a report nobody of this log caused
        std::string err;
        CHECK(other.open(standby.store, err) && other.mark(1), "store");
        GatewayResponse r{};
        r.orderId = 77;
        CHECK(other.append(1, r) == 1 && other.flush(), "a stranger's report");
    }
    StandbyNode n(standby.journal, standby.store);
    CHECK(n.ok(), n.err.c_str());
    CHECK(n.standby->append({log.data(), 1}, n.err), n.err.c_str());
    stopped(n, log, 1, "are not the stored ones");
    std::puts("PASS refusal: a report that is not the stored one");
}

void aStoreThatIsNotThePrimarysRefusesToStart() {
    Files primary("primary"), standby("standby");
    (void)shortLog(primary);
    {
        MatchingEngine e;
        configureNode(e);
        CHECK(boot(e, primary.journal, false) == 0, "boot");
        e.checkpoint();
    }
    fs::copy_file(primary.journal, standby.journal);
    StandbyNode n(standby.journal, standby.store);   // an empty store: it would number from 1
    CHECK(n.rc == 0 && !n.ok() && n.err.find("Copy the primary's store") != std::string::npos,
          ("a store that is not the primary's: " + n.err).c_str());
    std::puts("PASS refusal: a new report store beside a checkpointed journal");
}

// Invariant 2: a record the disk refused is not in the books.
void nothingIsAppliedThatIsNotDurable() {
    Files primary("primary"), standby("standby");
    const std::vector<JournalEntry> log = shortLog(primary);
    StandbyNode n(standby.journal, standby.store);
    CHECK(n.ok(), n.err.c_str());
    CHECK(n.standby->append({log.data(), 2}, n.err), n.err.c_str());
    const std::string before = stateOf(n.engine);
    std::signal(SIGXFSZ, SIG_IGN);
    rlimit was{};
    CHECK(::getrlimit(RLIMIT_FSIZE, &was) == 0, "getrlimit");
    rlimit full = was;
    full.rlim_cur = fs::file_size(standby.journal) + 10;   // no room for a record
    CHECK(::setrlimit(RLIMIT_FSIZE, &full) == 0, "setrlimit");
    std::string err;
    const bool taken = n.standby->append({log.data() + 2, log.size() - 2}, err);
    CHECK(::setrlimit(RLIMIT_FSIZE, &was) == 0, "setrlimit back");
    CHECK(!taken && stateOf(n.engine) == before, "the disk refused them and the books have them");
    stopped(n, log, 2, "the journal cannot be written");
    StandbyNode again(standby.journal, standby.store);   // the disk has room again
    CHECK(again.ok() && again.standby->last().index == 2, again.err.c_str());
    CHECK(again.standby->append({log.data() + 2, log.size() - 2}, err), err.c_str());
    std::puts("PASS refusal: a full disk");
}

#ifdef OB_ENABLE_FAULT_INJECTION
// And what the disk took of a batch before it failed is: it is not sent again.
void aPartOfABatchIsApplied() {
    Files primary("primary"), standby("standby");
    const std::vector<JournalEntry> log = shortLog(primary);
    StandbyNode n(standby.journal, standby.store);
    CHECK(n.ok(), n.err.c_str());
    auto& faults = FaultInjector::instance();
    faults.arm("journal.commit.short_write", 1.0);
    std::string err;
    const bool taken = n.standby->append(log, err);
    faults.reset();
    const uint64_t durable = n.standby->last().index;
    CHECK(!taken && durable < log.size(), "the disk took a part");
    CHECK(logOf(standby.journal).size() == durable, "which is what the file holds");
    {
        CutPrimary cut(primary.journal, durable);
        sameState(stateOf(cut.engine), stateNow(n), "after a part of a batch");
    }
    CHECK(n.standby->fault().empty(), "it goes on");
    CHECK(n.standby->append({log.data() + durable, log.size() - durable}, err), err.c_str());
    CutPrimary cut(primary.journal, log.size());
    sameState(stateOf(cut.engine), stateNow(n), "once the rest came");
    sameStreams(cut.store, *n.store, 0);
    std::puts("PASS a batch the disk took a part of");
}
#endif

}  // namespace

int main() {
    follows("plain", 1, false, 1'000'000);
    follows("restarts", 2, true, 1'000'000);
    follows("checkpoints", 3, false, 300);
    follows("checkpoints and restarts", 4, true, 300);
    aCopyOfARunningVenueFollows(5);
    aRecordItsBooksRefuseStopsIt();
    aReportThatIsNotTheStoredOneStopsIt();
    aStoreThatIsNotThePrimarysRefusesToStart();
    nothingIsAppliedThatIsNotDurable();
#ifdef OB_ENABLE_FAULT_INJECTION
    aPartOfABatchIsApplied();
#endif
    return 0;
}

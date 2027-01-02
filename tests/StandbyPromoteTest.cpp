// StandbyPromoteTest — a promotion makes a standby the primary of a new term,
// durably and once (docs/HighAvailability.md 5.3 and 11, phase 1; invariants 5
// and 6).
//
//   promotes  the promoted node trades on: the next record continues the log in
//             the new term, a client's stream continues its numbers, and nothing
//             of the old primary is taken any more
//   order     the term is on disk before anything uses it, and the standby mark
//             outlives it until then
//   crash     killed at every step, it restarts as a standby or as a primary of
//             the new term, never as a primary of the old one, with every record
//   retry     a step that fails is taken again by the next call, in the same term
//   live      asked while records arrive: what was taken is applied, whole
//   ahead     a store ahead of the journal: no report number is used twice
//   idle      while it follows it admits nothing, expires nothing and journals
//             nothing of its own (invariant 6)
//   day sweep a session's end cancels DAY orders by the primary's records alone
//   gone      with no record coming, it notices that its journal's file was
//             removed or replaced, and is not promoted on it
//   own files its own checkpoints and its promotion are no such thing

#include "ParticipantAuth.h"
#include "StandbyNode.h"
#include "TempPath.h"

#include <atomic>
#include <csignal>
#include <filesystem>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using namespace OrderMatcher;
using namespace reportflow;
namespace fs = std::filesystem;

namespace {

struct Files {
    std::string journal, store;
    explicit Files(const std::string& name)
        : journal(uniqueTempPath("promote_" + name + ".wal")), store(journal + ".reports") {
        clear();
    }
    ~Files() { clear(); }
    void clear() const {
        for (const char* end : {"", ".term", ".term.tmp", ".standby", ".reports", ".tmp", ".torn"})
            fs::remove_all(journal + end);
    }
};

constexpr uint64_t kExpiry = 5'000;
const OrderId kGtd = gatewayOrderId(1, 100);   // participant 1's, on symbol 1

// The old primary's log: resting orders, trades, and a GTD order that expires.
const std::vector<JournalEntry>& oldLog() {
    static const std::vector<JournalEntry> log = [] {
        Files f("primary");
        {
            MatchingEngine e;
            configureNode(e);
            e.setExpiryClock([] { return uint64_t{1'000}; });
            CHECK(boot(e, f.journal, false) == 0, "boot");
            e.start();
            for (OrderId id = 1; id <= 20; ++id)
                (void)e.submitOrder(0, gatewayOrderId(1 + static_cast<ParticipantId>(id % 3), id),
                                    1 + static_cast<ParticipantId>(id % 3),
                                    id % 2 ? Side::Buy : Side::Sell,
                                    1000 + static_cast<Price>(id % 5), 5, OrderType::Limit);
            (void)e.submitOrder(1, kGtd, 1, Side::Buy, 900, 5, OrderType::Limit, 0, 0,
                                TimeInForce::GTD, kExpiry);
            e.stop();
        }
        return logOf(f.journal);
    }();
    return log;
}

// A standby that has taken the old primary's log, and what it opens.
struct Node : StandbyNode {
    TcpGateway gateway{engine};
    int openFailures{0};      // how many times opening fails before it works
    int opened{0};
    Node(const Files& f)
        : StandbyNode(f.journal, f.store, [this](std::string& why) { return open(why); }) {
        engine.setExpiryClock([this] { return clock.load(); });
    }
    ~Node() {
        gateway.stop();
        engine.stopAsync();
    }
    std::atomic<uint64_t> clock{1'000};
    void takeLog() {
        const auto& log = oldLog();
        const size_t from = standby->last().index;
        if (from < log.size())
            CHECK(standby->append({log.data() + from, log.size() - from}, err), err.c_str());
    }
    bool open(std::string& why) {
        ++opened;
        if (openFailures > 0) {
            --openFailures;
            why = "the port is taken";
            return false;
        }
        gateway.enableExecutionReports();
        if (!gateway.adoptReportStore(std::move(store), why)) return false;
        engine.startAsync(2);
        engine.startExpiryTimer(1);
        return gateway.start(0);
    }
};

uint64_t termOnDisk(const Files& f) {
    TermStore t(f.journal + ".term");
    std::string err;
    CHECK(t.load(err), err.c_str());
    return t.term();
}

void itPromotes() {
    Files f("promotes");
    const auto& log = oldLog();
    uint64_t reports1 = 0;
    {
        Node n(f);
        CHECK(n.ok(), n.err.c_str());
        n.takeLog();
        CHECK(n.standby->status().role == ReplicationStatus::Role::Standby &&
                  n.standby->status().term == 1, "a standby in the primary's term");
        reports1 = n.store->last(1);
        CHECK(reports1 > 0, "participant 1 has reports");
        uint64_t term = 0;
        CHECK(n.standby->promote(term, n.err), n.err.c_str());
        CHECK(term == 2 && n.standby->term() == 2 && termOnDisk(f) == 2, "a new term, durable");
        CHECK(n.linkStopped && n.opened == 1 && n.standby->promoted() &&
                  n.standby->status().role == ReplicationStatus::Role::Primary, "and it is open");
        CHECK(!fs::exists(Standby::markPath(f.journal)), "it is nobody's standby");
        std::string err;
        // What the old primary would have sent next, which its journal would take.
        JournalEntry late = log.back();
        late.logIndex = log.size() + 1;
        late.checksum = computeCRC32(&late, offsetof(JournalEntry, checksum));
        CHECK(!n.standby->append({&late, 1}, err), "it takes nothing of the old primary's");
        CHECK(n.standby->promote(term, err) && term == 2 && n.opened == 1, "asked twice, done once");

        CHECK(n.engine.submitOrder(2, gatewayOrderId(1, 500), 1, Side::Buy, 1000, 5, OrderType::Limit).isAccepted(),
              "it trades");
        n.clock = kExpiry + 1;   // its clock, its timer: the GTD order goes
        const auto rests = [&] {   // locked: a worker runs this book now
            bool found = false;
            n.engine.getOrderBook(1)->forEachOrderLocked([&](const Order& o) { found |= o.id == kGtd; });
            return found;
        };
        while (rests()) std::this_thread::yield();
        n.engine.waitForDrain();
        n.gateway.stop();
        n.engine.stopAsync();
    }
    const auto now = logOf(f.journal);
    CHECK(now.size() > log.size() + 1, "its own records follow");
    for (size_t i = 0; i < now.size(); ++i) {
        const uint64_t index = now[i].logIndex, term = now[i].term;
        CHECK(index == i + 1 && term == (i < log.size() ? 1u : 2u), "in order, in the new term");
        if (i < log.size())
            CHECK(Journal::recordDigest(now[i]) == Journal::recordDigest(log[i]), "none was changed");
    }
    ReportStore s;
    std::string err;
    CHECK(s.open(f.store, err), err.c_str());
    CHECK(s.last(1) == reports1 + 2, "Accepted and the expiry are its next two numbers");
    MatchingEngine e;
    configureNode(e);
    CHECK(boot(e, f.journal, false) == 0 && e.getJournal()->term() == 2,
          "and it restarts as the primary of term 2");
    std::puts("PASS promotes");
}

// Runs at every step of a promotion, by its log line.
struct AtStep : StructuredSink {
    std::function<void(const std::string&)> fn;
    explicit AtStep(std::function<void(const std::string&)> f) : fn(std::move(f)) { setObSink(this); }
    ~AtStep() override { setObSink(nullptr); }
    void log(const LogEvent& e) override {
        if (e.name != "standby_promotion") return;
        for (const auto& [key, value] : e.fields)
            if (key == "step") fn(value);
    }
};

const std::vector<std::string>& steps() {
    static const std::vector<std::string> s{"link_stopped", "term_durable", "mark_gone",
                                            "replay_done", "open"};
    return s;
}

void theTermIsDurableBeforeItIsUsed() {
    Files f("order");
    Node n(f);
    CHECK(n.ok(), n.err.c_str());
    n.takeLog();
    std::vector<std::string> seen;
    AtStep at([&](const std::string& step) {
        seen.push_back(step);
        const uint64_t disk = termOnDisk(f);
        CHECK(n.standby->term() <= disk && n.engine.getJournal()->term() <= disk,
              "a term is used that a crash would take back");
        CHECK(disk == 2 || fs::exists(Standby::markPath(f.journal)),
              "without its mark it would start as a primary of the old term");
        CHECK(n.engine.isAsync() == (step == "open"), "nothing runs before the last step");
        JournalEntry late = oldLog().back();   // the old primary's next, in a term still held
        late.logIndex = oldLog().size() + 1;
        late.checksum = computeCRC32(&late, offsetof(JournalEntry, checksum));
        std::string err;
        CHECK(!n.standby->append({&late, 1}, err) && n.standby->last().index == oldLog().size(),
              "it still takes records");
    });
    uint64_t term = 0;
    CHECK(n.standby->promote(term, n.err), n.err.c_str());
    CHECK(seen == steps(), "every step, once, in order");
    std::puts("PASS order");
}

void aCrashAtAnyStepIsSafe() {
    for (const std::string& where : steps()) {
        Files f("crash");
        const pid_t child = ::fork();
        if (child == 0) {
            Node n(f);
            if (!n.ok()) ::_exit(3);
            n.takeLog();
            AtStep at([&](const std::string& step) { if (step == where) ::_exit(0); });
            uint64_t term = 0;
            (void)n.standby->promote(term, n.err);
            ::_exit(4);
        }
        int status = 0;
        CHECK(::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
              ("the child reached " + where).c_str());
        const uint64_t disk = termOnDisk(f);
        {   // started as if it were the primary
            MatchingEngine e;
            configureNode(e);
            const int rc = boot(e, f.journal, false);
            const bool asPrimary = where == "mark_gone" || where == "replay_done" || where == "open";
            CHECK((rc == 0) == asPrimary, ("restarted without --standby-of after " + where).c_str());
            CHECK(rc != 0 || (e.getJournal()->term() == 2 && e.getJournal()->lastIndex() == oldLog().size()),
                  "a primary of the old term, or without a record");
        }
        Node n(f);   // started as it was
        CHECK(n.ok(), n.err.c_str());
        CHECK(n.standby->term() == disk && n.standby->last().index == oldLog().size(),
              "a standby, in the term on disk, with every record");
        uint64_t term = 0;
        CHECK(n.standby->promote(term, n.err), n.err.c_str());
        CHECK(term == disk + 1 && !fs::exists(Standby::markPath(f.journal)), "promoted again");
        CHECK(n.engine.submitOrder(2, gatewayOrderId(1, 500), 1, Side::Buy, 1000, 5, OrderType::Limit).isAccepted(),
              "and it trades");
    }
    std::puts("PASS crash at every step");
}

void aFailedStepIsTakenAgain() {
    Files f("retry");
    Node n(f);
    CHECK(n.ok(), n.err.c_str());
    n.takeLog();
    n.openFailures = 2;
    uint64_t term = 0;
    std::string err;
    fs::create_directory(f.journal + ".term.tmp");   // the term cannot be written
    CHECK(!n.standby->promote(term, err) && err.find("term file") != std::string::npos, err.c_str());
    CHECK(n.linkStopped && n.standby->term() == 1 && termOnDisk(f) == 1 && n.opened == 0,
          "still in the old term, and nothing is open");
    fs::remove(f.journal + ".term.tmp");
    const std::string mark = Standby::markPath(f.journal);
    fs::remove(mark);
    fs::create_directory(mark);                      // the mark cannot be removed
    CHECK(!n.standby->promote(term, err) && err.find(mark) != std::string::npos, err.c_str());
    CHECK(n.standby->term() == 2 && n.opened == 0, "in the new term, nothing open");
    fs::remove(mark);
    for (int i = 0; i < 2; ++i)
        CHECK(!n.standby->promote(term, err) && err == "the port is taken", err.c_str());
    CHECK(!n.standby->promoted() && n.standby->status().role == ReplicationStatus::Role::Standby,
          "not a primary until its port is open");
    CHECK(n.standby->promote(term, err), err.c_str());
    CHECK(term == 2 && termOnDisk(f) == 2 && n.opened == 3, "the same term as when it began");
    CHECK(n.engine.submitOrder(2, gatewayOrderId(1, 500), 1, Side::Buy, 1000, 5, OrderType::Limit).isAccepted(), "trades");

    Files g("closing");
    Node c(g);
    CHECK(c.ok(), c.err.c_str());
    c.standby->close();
    CHECK(c.linkStopped && !c.standby->promote(term, err) && termOnDisk(g) == 1,
          "a node that is shutting down is not promoted");
    std::puts("PASS retry");
}

void itIsPromotedWhileRecordsArrive() {
    Files f("live");
    Node n(f);
    CHECK(n.ok(), n.err.c_str());
    const auto& log = oldLog();
    std::atomic<bool> quit{false};
    std::thread receiver;
    Standby s(n.engine, &n.rebuild);   // the same node, with a link to stop
    CHECK(s.start({[&] {
                       quit = true;
                       if (receiver.joinable()) receiver.join();
                   },
                   nullptr, [&](std::string& why) { return n.open(why); }}, n.err), n.err.c_str());
    std::atomic<size_t> sent{0};
    receiver = std::thread([&] {
        std::string err;
        for (size_t i = 0; i < log.size() && !quit; ++i) {
            if (!s.append({log.data() + i, 1}, err)) return;
            sent = i + 1;
        }
    });
    while (sent < 3) {
        (void)s.status();
        std::this_thread::yield();
    }
    uint64_t term = 0;
    CHECK(s.promote(term, n.err), n.err.c_str());
    CHECK(logOf(f.journal).size() == sent, "what it took is in its journal, and nothing after");
    size_t orders = 0, adds = 0;
    n.engine.getOrderBook(0)->forEachOrderLocked([&](const Order&) { ++orders; });
    MatchingEngine e;
    configureNode(e);
    CHECK(boot(e, f.journal, false) == 0, "boot");
    e.getOrderBook(0)->forEachOrderLocked([&](const Order&) { ++adds; });
    CHECK(orders == adds, "and in its books");
    std::puts("PASS live");
}

void noReportNumberIsUsedTwice() {
    Files f("ahead");
    {   // a store that has the whole log's reports, beside a journal without its end
        Node whole(f);
        CHECK(whole.ok(), whole.err.c_str());
        whole.takeLog();
    }
    fs::resize_file(f.journal, sizeof(JournalFileHeader) + 10 * sizeof(JournalEntry));
    uint64_t told = 0;
    {
        Node n(f);
        CHECK(n.ok(), n.err.c_str());
        CHECK(n.standby->last().index == 10, "the journal lacks the end");
        told = n.store->last(1);
        uint64_t term = 0;
        CHECK(n.standby->promote(term, n.err), n.err.c_str());
        CHECK(n.engine.submitOrder(2, gatewayOrderId(1, 500), 1, Side::Buy, 1000, 5, OrderType::Limit).isAccepted(),
              "it trades");
        n.engine.waitForDrain();
        n.gateway.stop();
        n.engine.stopAsync();
    }
    ReportStore s;
    std::string err;
    CHECK(s.open(f.store, err), err.c_str());
    CHECK(s.last(1) == told + 1, "its next number follows what the old primary told");
    std::puts("PASS ahead");
}

void whileItFollowsItDoesNothingOfItsOwn() {
    Files f("idle");
    Node n(f);
    CHECK(n.ok(), n.err.c_str());
    n.takeLog();
    n.clock = kExpiry + 1;   // past the GTD order's expiry, which the primary has not cancelled
    const auto before = fs::file_size(f.journal);
    CHECK(!n.engine.isAsync() && !n.gateway.isRunning(), "no worker, no order port");
    CHECK(!n.engine.submitOrder(0, gatewayOrderId(1, 900), 1, Side::Buy, 1000, 1, OrderType::Limit).isAccepted(),
          "an order is refused");
    CHECK(!n.engine.submitCancel(0, gatewayOrderId(3, 20), 3).isAccepted(), "a cancel too");
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(n.engine.getOrderBook(1)->getOrder(kGtd), "it expires nothing");
    // An order that would trade with the expired one's level: the primary's
    // record decides, so replay must not cancel it on this node's clock either.
    JournalEntry e = oldLog().back();
    e.entryType = JournalEntry::Type::AddOrder;
    e.orderId = gatewayOrderId(2, 101);
    e.participantId = 2;
    e.side = Side::Sell;
    e.price = 900;
    e.quantity = 2;
    e.orderType = OrderType::Limit;
    e.timeInForce = TimeInForce::GTC;
    e.expiryTime = 0;
    e.logIndex = oldLog().size() + 1;
    e.checksum = computeCRC32(&e, offsetof(JournalEntry, checksum));
    CHECK(n.standby->append({&e, 1}, n.err), n.err.c_str());
    const Order* left = n.engine.getOrderBook(1)->getOrder(kGtd);
    CHECK(left && left->cumQty == 2, "it traded, as on the primary");
    CHECK(fs::file_size(f.journal) == before + sizeof(JournalEntry) &&
              n.standby->last().index == oldLog().size() + 1,
          "and the journal has the primary's record alone");
    std::puts("PASS idle");
}

// The session's end arrives as the primary's records: the close, then a cancel
// for each DAY order. Between the two the standby has closed and swept nothing.
void itLeavesTheDaySweepToThePrimary() {
    Files p("sweep_primary"), f("sweep");
    const OrderId day = gatewayOrderId(1, 7);
    {
        MatchingEngine e;
        configureNode(e);
        CHECK(boot(e, p.journal, false) == 0, "boot");
        e.start();
        CHECK(e.submitOrder(0, day, 1, Side::Buy, 1000, 5, OrderType::Limit, 0, 0, TimeInForce::DAY)
                  .isAccepted(), "a DAY order");
        (void)e.endTradingSession({0});
        CHECK(!e.getOrderBook(0)->getOrder(day), "the primary sweeps it");
        e.stop();
    }
    const std::vector<JournalEntry> log = logOf(p.journal);
    size_t close = 0;
    while (log[close].entryType != JournalEntry::Type::TradingStateChange) ++close;
    CHECK(close + 1 < log.size(), "the sweep's cancel follows the close");
    Node n(f);
    CHECK(n.ok(), n.err.c_str());
    CHECK(n.standby->append({log.data(), close + 1}, n.err), n.err.c_str());
    CHECK(n.engine.getOrderBook(0)->getTradingState() == TradingState::PostClose, "it has closed");
    CHECK(n.engine.getOrderBook(0)->getOrder(day), "it swept by itself");
    CHECK(logOf(f.journal).size() == close + 1, "and journaled it");
    CHECK(n.standby->append({log.data() + close + 1, log.size() - close - 1}, n.err), n.err.c_str());
    CHECK(!n.engine.getOrderBook(0)->getOrder(day), "the primary's cancel takes it");
    std::puts("PASS day sweep");
}

// The journal's name is given to a copy, or to nothing. What it writes goes on
// into the file it has open, which a restart would not find.
void takeTheFileAway(const Files& f, bool replaced) {
    if (replaced) fs::copy_file(f.journal, f.journal + ".tmp");
    fs::rename(f.journal, f.journal + ".torn");   // names that clear() knows
    if (replaced) fs::rename(f.journal + ".tmp", f.journal);
}

void anIdleStandbyNoticesThatItsJournalIsGone() {
    for (const bool replaced : {true, false}) {
        for (const bool ownerLooks : {true, false}) {   // or the promotion comes first
            Files f("gone");
            Node n(f);
            CHECK(n.ok(), n.err.c_str());
            n.takeLog();
            n.standby->stopLinkIfFaulted();
            CHECK(n.standby->fault().empty() && !n.linkStopped, "a healthy one is left alone");
            takeTheFileAway(f, replaced);
            if (ownerLooks) {
                n.standby->stopLinkIfFaulted();
                CHECK(n.standby->fault().find("removed or replaced") != std::string::npos,
                      "no record comes, and it says nothing");
                CHECK(n.linkStopped && n.engine.getJournal()->halted(), "it takes nothing more");
            }
            uint64_t term = 0;
            std::string err;
            CHECK(!n.standby->promote(term, err) && err.find("removed or replaced") != std::string::npos,
                  "promoted on a journal that no restart finds");
            CHECK(!n.standby->promoted() && n.opened == 0 && termOnDisk(f) == 1 &&
                      fs::exists(Standby::markPath(f.journal)), "nothing of a new term is there");
            CHECK(n.standby->status().lastRefusal.find("removed or replaced") != std::string::npos, "and it shows");
        }
    }
    std::puts("PASS gone");
}

// It puts another file under the name at each checkpoint, with the owner's
// thread looking all the time.
void itsOwnFilesAreNoAlarm() {
    NodeFiles primary("own_primary");
    (void)livePrimary(primary, 7, 300, false);
    const std::vector<JournalEntry> log = logOf(primary.journal);
    Files f("own");
    StandbyNode n(f.journal, f.store, [](std::string&) { return true; }, 40);
    CHECK(n.ok(), n.err.c_str());
    std::atomic<bool> quit{false};
    std::atomic<uint64_t> looks{0};
    std::thread owner([&] {
        while (!quit) {
            n.standby->stopLinkIfFaulted();
            ++looks;
        }
    });
    const auto inode = [&] {
        struct stat st{};
        return ::stat(f.journal.c_str(), &st) == 0 ? st.st_ino : 0;
    };
    size_t replaced = 0;
    for (size_t i = 0; i < log.size(); i += 10) {
        const auto was = inode();
        CHECK(n.standby->append({log.data() + i, std::min<size_t>(10, log.size() - i)}, n.err), n.err.c_str());
        replaced += inode() != was;
    }
    CHECK(replaced > 3, "its checkpoints replaced the file");
    uint64_t term = 0;
    CHECK(n.standby->promote(term, n.err), n.err.c_str());
    for (const uint64_t seen = looks; looks < seen + 3;) std::this_thread::yield();
    quit = true;
    owner.join();
    CHECK(n.standby->fault().empty() && !n.engine.getJournal()->halted(), "a false alarm");
    std::printf("PASS own files: %zu checkpoints, %llu looks\n", replaced,
                static_cast<unsigned long long>(looks.load()));
}

}  // namespace

int main() {
    (void)oldLog();
    itPromotes();
    theTermIsDurableBeforeItIsUsed();
    aCrashAtAnyStepIsSafe();
    aFailedStepIsTakenAgain();
    itIsPromotedWhileRecordsArrive();
    noReportNumberIsUsedTwice();
    whileItFollowsItDoesNothingOfItsOwn();
    itLeavesTheDaySweepToThePrimary();
    anIdleStandbyNoticesThatItsJournalIsGone();
    itsOwnFilesAreNoAlarm();
    return 0;
}

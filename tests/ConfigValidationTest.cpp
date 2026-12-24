// ConfigValidationTest — P3-7 fail-fast startup config validation.
//
// Verifies validateStartupConfig() refuses every control OrderEngine would
// otherwise start without (a symbol's band, participants' position limits)
// unless waived, refuses keys nothing applies, and accepts a valid config. Uses Config::loadMap so no files are needed except for the
// journal-path writability check.

#include "Config.h"
#include "ConfigValidator.h"
#include "TempPath.h"

#include <cassert>
#include <iostream>
#include <string>
#include <vector>

using namespace OrderMatcher;

static int passed = 0;
#define SECTION(name) std::cout << "  " << name << "..." << std::flush
#define PASS() do { ++passed; std::cout << " PASS\n"; } while (0)

// True iff any error mentions `needle`.
static bool hasError(const ConfigValidationResult& r, const std::string& needle) {
    for (const auto& e : r.errors)
        if (e.find(needle) != std::string::npos) return true;
    return false;
}

// Config is non-copyable (holds a mutex), so fill a caller-owned instance.
// One symbol, banded; one participant, limited.
static void fillValidConfig(Config& cfg) {
    cfg.loadMap({
        {"instrument.0.min_price", "990000"},
        {"instrument.0.max_price", "1010000"},   // 20001 levels < 200001
        {"participants", "10"},
        {"participant.10.position_limit", "5000000"},
    });
}

static ConfigValidationResult check(const Config& cfg, ControlWaivers w = {},
                                    size_t capacity = FlatPriceMap::DEFAULT_CAPACITY) {
    return validateStartupConfig(cfg, /*numSymbols=*/1, w, capacity);
}

static void expectError(const ConfigValidationResult& r, const std::string& needle) {
    if (r.ok || !hasError(r, needle)) {
        std::cout << "\n    wanted an error with: " << needle;
        for (auto& e : r.errors) std::cout << "\n    got: " << e;
        assert(false);
    }
}

void test_valid_config_passes() {
    SECTION("Valid config passes");
    Config cfg; fillValidConfig(cfg);
    auto r = check(cfg);
    if (!r.ok) for (auto& e : r.errors) std::cout << "\n    unexpected: " << e;
    assert(r.ok);
    assert(r.errors.empty());
    PASS();
}

void test_empty_config_needs_waivers() {
    SECTION("Empty config: refused without waivers, passes with both");
    Config cfg;
    auto r = check(cfg);
    expectError(r, "--no-price-band");
    expectError(r, "--no-risk-limits");
    assert(check(cfg, {true, true}).ok);
    PASS();
}

void test_waiver_does_not_excuse_a_bad_band() {
    SECTION("A waiver allows an absent band, not a broken one");
    Config cfg; fillValidConfig(cfg);
    cfg.set("instrument.0.max_price", "1");
    expectError(check(cfg, {true, true}), "min_price");
    Config half; half.loadMap({{"instrument.0.min_price", "5"}});
    expectError(check(half, {true, true}), "set both");
    PASS();
}

void test_min_ge_max() {
    SECTION("min_price >= max_price, or min_price <= 0, rejected");
    Config cfg; fillValidConfig(cfg);
    cfg.set("instrument.0.min_price", "1010000");
    cfg.set("instrument.0.max_price", "1000000");
    expectError(check(cfg), "min_price");
    Config zero; fillValidConfig(zero);
    zero.set("instrument.0.min_price", "0");
    expectError(check(zero), "0 < min_price");
    PASS();
}

void test_unapplied_keys_refused() {
    SECTION("per-participant otr_limit is refused, not certified");
    Config cfg; fillValidConfig(cfg);
    cfg.set("participant.10.otr_limit", "1");
    expectError(check(cfg), "is not applied");
    PASS();
}

void test_tick_and_lot() {
    SECTION("tick_size and lot_size: whole numbers above 0 that leave a price to trade at");
    for (const char* key : {"instrument.0.tick_size", "instrument.0.lot_size"}) {
        for (const char* good : {"1", "100"}) {
            Config cfg; fillValidConfig(cfg);
            cfg.set(key, good);
            assert(check(cfg).ok);
        }
        for (const char* bad : {"0", "-100", "0.01", "1.5", "100x", "ten", "", "+5",
                                "99999999999999999999"}) {
            Config cfg; fillValidConfig(cfg);
            cfg.set(key, bad);
            expectError(check(cfg), std::string(key) + " ('" + bad + "')");
            expectError(check(cfg, {true, true}), key);   // a waived band excuses neither
        }
    }
    Config decimal; fillValidConfig(decimal);
    decimal.set("instrument.0.tick_size", "0.00005");
    expectError(check(decimal), "0.0001");     // the message names the unit
    expectError(check(decimal), "100 is 0.01");

    // [990000, 1010000] holds 1000000 and no multiple of 600000.
    Config wide; fillValidConfig(wide);
    wide.set("instrument.0.tick_size", "1000000");
    assert(check(wide).ok);
    wide.set("instrument.0.tick_size", "600000");
    expectError(check(wide), "no price");

    // ITCH's round lot is 32 bits.
    Config lot; fillValidConfig(lot);
    lot.set("instrument.0.lot_size", "4294967295");
    assert(check(lot).ok);
    lot.set("instrument.0.lot_size", "4294967296");
    expectError(check(lot), "lot_size");
    PASS();
}

void test_price_range_exceeds_capacity() {
    SECTION("A band the price map cannot hold is refused, and the message says why");
    Config cfg; fillValidConfig(cfg);
    expectError(check(cfg, {}, /*capacity=*/100), "one level per 0.0001");

    // The real map: 200,000 ticks fits, 200,001 does not.
    Config edge; fillValidConfig(edge);
    edge.set("instrument.0.min_price", "1");
    edge.set("instrument.0.max_price", "200001");
    assert(check(edge).ok);
    edge.set("instrument.0.max_price", "200002");
    const auto r = check(edge);
    expectError(r, "200002 price levels");
    expectError(r, "widest band is 200000 ticks");
    PASS();
}

void test_every_symbol_needs_a_band() {
    SECTION("Every symbol 0..N-1 needs a band");
    Config cfg; fillValidConfig(cfg);
    const auto r = validateStartupConfig(cfg, /*numSymbols=*/2, {});
    expectError(r, "symbol 1 has no price band");
    PASS();
}

void test_participant_limits() {
    SECTION("Participant ids and position limits");
    Config missing; missing.loadMap({{"participants", "20"}});
    expectError(check(missing, {true, false}), "position_limit not set");
    Config zero; zero.loadMap({{"participants", "20"}, {"participant.20.position_limit", "0"}});
    expectError(check(zero, {true, false}), "must be > 0");
    Config bad; bad.loadMap({{"participants", "x,1024"}});
    const auto r = check(bad, {true, false});
    expectError(r, "'x' is not a participant id");
    expectError(r, "'1024' is not a participant id");
    PASS();
}

void test_risk_coverage() {
    SECTION("A credentialed participant without a limit is refused unless waived");
    Config cfg; fillValidConfig(cfg);
    ConfigValidationResult r;
    validateRiskCoverage(cfg, {10, 11}, /*waived=*/false, r);
    expectError(r, "participant 11 can trade");
    assert(!hasError(r, "participant 10 "));
    ConfigValidationResult w;
    validateRiskCoverage(cfg, {10, 11}, /*waived=*/true, w);
    assert(w.ok);
    PASS();
}

void test_rate_limit() {
    SECTION("rate_limit: both > 0 or neither");
    Config both; fillValidConfig(both);
    both.loadMap({{"rate_limit.default_rate", "100"}, {"rate_limit.default_burst", "10"}});
    assert(check(both).ok);
    for (const char* bad : {"rate_limit.default_rate", "rate_limit.default_burst"}) {
        Config one; fillValidConfig(one);
        one.set(bad, "5");
        expectError(check(one), "must both be set and > 0");
    }
    Config zero; fillValidConfig(zero);
    zero.loadMap({{"rate_limit.default_rate", "0"}, {"rate_limit.default_burst", "10"}});
    expectError(check(zero), "must both be set and > 0");
    PASS();
}

void test_journal_path_writable() {
    SECTION("Journal path writability");
    assert(!isJournalPathWritable("/nonexistent_dir_p37_xyz/journal.wal"));
    assert(isJournalPathWritable(uniqueTempPath("cfgval_journal.wal")));

    // Lane dropcopy: the report store gets the same check, and its own file.
    ConfigValidationResult rs;
    validateReportStore("", "j.wal", rs);
    validateReportStore(uniqueTempPath("cfgval.reports"), "j.wal", rs);
    assert(rs.ok);
    validateReportStore("/nonexistent_dir_p37_xyz/reports", "j.wal", rs);
    validateReportStore("same.wal", "same.wal", rs);
    assert(!rs.ok && rs.errors.size() == 2);
    PASS();
}

// worker_cores is checked against an explicit allowed set, so every case runs
// on every platform; {} stands for one with no affinity mask (macOS).
// `needle` nullptr: must pass and return `want`.
static void checkWorkerCores(const char* spec, size_t workers, const std::vector<int>& allowed,
                             const char* needle, const std::vector<int>& want = {}) {
    Config cfg;
    cfg.set("worker_cores", spec);
    ConfigValidationResult r;
    const std::vector<int> cores = validateWorkerCores(cfg, workers, allowed, r);
    if (needle == nullptr) {
        if (!r.ok) for (auto& e : r.errors) std::cout << "\n    unexpected: " << e;
        assert(r.ok && cores == want);
        return;
    }
    if (r.ok || !hasError(r, needle)) {
        std::cout << "\n    '" << spec << "' wanted an error with: " << needle;
        for (auto& e : r.errors) std::cout << "\n    got: " << e;
        assert(false);
    }
    assert(cores.empty());
}

void test_worker_cores() {
    SECTION("worker_cores: a bad list is rejected, never ignored");
    const std::vector<int> allowed = {2, 3, 4, 5};
    checkWorkerCores("2,3,4,5", 4, allowed, nullptr, {2, 3, 4, 5});
    checkWorkerCores(" 5 , 4 ", 2, allowed, nullptr, {5, 4});
    checkWorkerCores("2,3,4", 2, allowed, nullptr, {2, 3, 4});  // extras unused
    checkWorkerCores("2,3", 4, allowed, "names 2 CPU(s) for 4 worker threads");
    checkWorkerCores("", 1, allowed, "names 0 CPU(s) for 1 worker threads");
    checkWorkerCores("0,2", 2, allowed, "CPU 0 is not one this process may run on (2-5)");
    checkWorkerCores("2,3,9", 2, allowed, "CPU 9 is not one this process may run on");
    checkWorkerCores("2,2", 2, allowed, "CPU 2 is named twice");
    checkWorkerCores("2-5", 4, allowed, "'2-5' is not a CPU number");
    checkWorkerCores("2,x", 2, allowed, "'x' is not a CPU number");
    checkWorkerCores("-1", 1, allowed, "'-1' is not a CPU number");
    checkWorkerCores("2", 1, {}, "no CPU affinity mask");
    Config unset;
    ConfigValidationResult r;
    assert(validateWorkerCores(unset, 4, allowed, r).empty() && r.ok);
    PASS();
}

// Lane tls: the order port stays on loopback (127.0.0.0/8) unless plaintext is
// accepted by name; an address that is not IPv4 is refused either way.
void test_gateway_bind() {
    SECTION("gateway bind: off loopback only with --gateway-allow-plaintext");
    const auto check = [](const char* bind, bool allow, const char* want) {
        ConfigValidationResult r;
        validateGatewayBind(bind, allow, r);
        assert(want ? !r.ok && hasError(r, want) : r.ok);
    };
    for (const char* loopback : {"127.0.0.1", "127.0.0.2", "127.255.255.254"}) {
        check(loopback, false, nullptr);
        check(loopback, true, nullptr);
    }
    for (const char* wide : {"0.0.0.0", "10.0.0.1", "128.0.0.1", "192.0.2.1"}) {
        check(wide, false, "is not loopback");
        check(wide, true, nullptr);
    }
    for (const char* bad : {"localhost", "", "::1", "127.0.0.1:9001"}) {
        check(bad, false, "not an IPv4 address");
        check(bad, true, "not an IPv4 address");
    }
    PASS();
}

// Lane pipeline: --journal-sync takes group or immediate, nothing else.
void test_journal_sync() {
    SECTION("journal sync: group or immediate");
    ConfigValidationResult r;
    assert(validateJournalSync("group", r) == JournalSyncSetting::Group && r.ok);
    assert(validateJournalSync("immediate", r) == JournalSyncSetting::Immediate && r.ok);
    for (const char* bad : {"", "Group", "fsync", "none"}) {
        ConfigValidationResult rb;
        validateJournalSync(bad, rb);
        assert(!rb.ok && hasError(rb, "want group or immediate"));
    }
    PASS();
}

// Lane ops: --cluster-id, --node-id, --replicate-listen, --standby-of. Every
// refusal names its flag; both ends of the link stay on loopback unless
// plaintext is accepted by name, as the order port does.
void test_replication() {
    SECTION("replication flags: refused unless whole, on loopback and with a journal");
    const ReplicationFlags primary{.clusterId = "venue-1", .nodeId = "node-a",
                                   .listen = "127.0.0.1:30300"};
    const ReplicationFlags standby{.clusterId = "venue-1", .nodeId = "node-b",
                                   .standbyOf = "127.0.0.1:30301"};
    const auto refused = [](ReplicationFlags f, const char* want) {
        ConfigValidationResult r;
        validateReplication(f, r);
        expectError(r, want);
    };
    const auto accepted = [](const ReplicationFlags& f) {
        ConfigValidationResult r;
        const ReplicationSettings s = validateReplication(f, r);
        assert(r.ok);
        return s;
    };

    assert(!accepted({}).enabled());                       // off unless asked for
    assert(!accepted({.journalWaived = true}).enabled());  // and nothing else is checked
    const ReplicationSettings p = accepted(primary);
    assert(p.ships() && !p.isStandby() && p.listenIp == "127.0.0.1" && p.listenPort == 30300);
    assert(p.clusterId == "venue-1" && p.nodeId == "node-a");
    const ReplicationSettings s = accepted(standby);
    assert(s.isStandby() && !s.ships() && s.primaryIp == "127.0.0.1" && s.primaryPort == 30301);
    ReplicationFlags both = standby;                       // ships once promoted
    both.listen = "127.0.0.1:0";
    assert(accepted(both).isStandby() && accepted(both).ships());

    // An option without a link would change nothing.
    refused({.clusterId = "venue-1"}, "--cluster-id is set but");
    refused({.nodeId = "node-a"}, "--node-id is set but");
    refused({.allowPlaintext = true}, "--replicate-allow-plaintext is set but");
    // Both names, always, and only characters a log line and a certificate can hold.
    for (const char* bad : {"", "a b", "a/b", "caf\xc3\xa9", "a\nb",
                            "0123456789012345678901234567890123"}) {
        ReplicationFlags f = primary;
        f.clusterId = bad;
        refused(f, "--cluster-id");
        f = primary;
        f.nodeId = bad;
        refused(f, "--node-id");
    }
    // Addresses.
    for (const char* bad : {"30300", "localhost:30300", "127.0.0.1", "127.0.0.1:", ":30300",
                            "127.0.0.1:65536", "127.0.0.1:30300x", "::1:30300"}) {
        ReplicationFlags f = primary;
        f.listen = bad;
        refused(f, "--replicate-listen");
        f = standby;
        f.standbyOf = bad;
        refused(f, "--standby-of");
    }
    ReplicationFlags noPort = standby;
    noPort.standbyOf = "127.0.0.1:0";
    refused(noPort, "--standby-of");
    // The journal holds every order and participant: loopback, or by name.
    for (const char* wide : {"0.0.0.0:30300", "192.0.2.1:30300"}) {
        ReplicationFlags f = primary;
        f.listen = wide;
        refused(f, "is not loopback");
        f.allowPlaintext = true;
        accepted(f);
        f = standby;
        f.standbyOf = wide;
        refused(f, "is not loopback");
        f.allowPlaintext = true;
        accepted(f);
    }
    // No journal, nothing to ship or keep; no token, no way to promote.
    ReplicationFlags f = primary;
    f.journalWaived = true;
    refused(f, "--no-journal");
    f = standby;
    f.adminAuthDisabled = true;
    refused(f, "--admin-no-auth");
    f = primary;
    f.adminAuthDisabled = true;
    accepted(f);
    PASS();
}

// Lane chaos: --peers and --journal-only, the three nodes of phase 2.
void test_quorum_flags() {
    SECTION("quorum flags: an odd cluster, every peer named once, never with --standby-of");
    const ReplicationFlags node{.clusterId = "venue-1", .nodeId = "node-a",
                                .listen = "127.0.0.1:30400",
                                .peers = "node-b=127.0.0.1:30401,node-c=127.0.0.1:30402",
                                .hasReportStore = true};
    const auto refused = [](ReplicationFlags f, const char* want) {
        ConfigValidationResult r;
        validateReplication(f, r);
        expectError(r, want);
    };
    const auto with = [&](auto change) {
        ReplicationFlags f = node;
        change(f);
        return f;
    };
    ConfigValidationResult r;
    ReplicationSettings s = validateReplication(node, r);
    assert(r.ok && s.enabled() && s.hasQuorum() && !s.isStandby() && !s.journalOnly);
    assert(s.peers.size() == 2 && s.peers[0].nodeId == "node-b" && s.peers[0].host == "127.0.0.1" &&
           s.peers[0].port == 30401 && s.peers[1].nodeId == "node-c" && s.peers[1].port == 30402);
    s = validateReplication(with([](auto& f) { f.journalOnly = true; f.hasReportStore = false; }), r);
    assert(r.ok && s.journalOnly);

    refused(with([](auto& f) { f.standbyOf = "127.0.0.1:30401"; }), "--peers and --standby-of");
    refused(with([](auto& f) { f.listen = ""; }), "--replicate-listen");
    refused({.clusterId = "venue-1", .nodeId = "node-a", .listen = "127.0.0.1:30400",
             .journalOnly = true}, "--journal-only");
    refused({.journalOnly = true}, "--journal-only");
    // Two voters lose their quorum with either one: no better than phase 1, and it looks it.
    refused(with([](auto& f) { f.peers = "node-b=127.0.0.1:30401"; }), "an even number");
    refused(with([](auto& f) { f.peers += ",node-d=127.0.0.1:30403"; }), "an even number");
    // A node counted twice would be a quorum of one.
    refused(with([](auto& f) { f.peers = "node-b=127.0.0.1:30401,node-b=127.0.0.1:30402"; }), "twice");
    refused(with([](auto& f) { f.peers = "node-b=127.0.0.1:30401,node-c=127.0.0.1:30401"; }), "twice");
    refused(with([](auto& f) { f.peers = "node-a=127.0.0.1:30401,node-c=127.0.0.1:30402"; }), "this node");
    refused(with([](auto& f) { f.peers = "node-b=127.0.0.1:30400,node-c=127.0.0.1:30402"; }), "this node");
    for (const char* bad : {"node-b", "node-b=", "=127.0.0.1:30401", "node-b=127.0.0.1:0", "node b=127.0.0.1:1",
                            "node-b=localhost:30401", "", "node-c=127.0.0.1:30402,"})
        refused(with([&](auto& f) { f.peers = std::string(bad) + ",node-c=127.0.0.1:30402"; }), "--peers");
    refused(with([](auto& f) { f.peers = "node-b=192.0.2.1:9100,node-c=127.0.0.1:30402"; }), "is not loopback");
    ConfigValidationResult open;
    validateReplication(with([](auto& f) {
        f.peers = "node-b=192.0.2.1:9100,node-c=127.0.0.1:30402";
        f.allowPlaintext = true;
    }), open);
    assert(open.ok);
    // Promotion takes the token, a witness's too: it may lead to hand its records on.
    refused(with([](auto& f) { f.adminAuthDisabled = true; }), "--admin-no-auth");
    refused(with([](auto& f) {
        f.adminAuthDisabled = f.journalOnly = true;
        f.hasReportStore = false;
    }), "--admin-no-auth");
    refused(with([](auto& f) { f.journalWaived = true; }), "--no-journal");
    // A witness has no book: nothing to report or publish.
    refused(with([](auto& f) { f.journalOnly = true; }), "a witness has no book");
    refused(with([](auto& f) { f.journalOnly = f.publishes = true; f.hasReportStore = false; }),
            "a witness has no book");
    // Every other node may be the primary a client resumes with.
    refused(with([](auto& f) { f.hasReportStore = false; }), "--peers needs --report-store");
    PASS();
}

int main() {
    std::cout << "\n═══ Config Validation (P3-7) Tests ═══\n\n";

    test_valid_config_passes();
    test_empty_config_needs_waivers();
    test_waiver_does_not_excuse_a_bad_band();
    test_min_ge_max();
    test_unapplied_keys_refused();
    test_tick_and_lot();
    test_price_range_exceeds_capacity();
    test_every_symbol_needs_a_band();
    test_participant_limits();
    test_risk_coverage();
    test_rate_limit();
    test_journal_path_writable();
    test_worker_cores();
    test_gateway_bind();
    test_journal_sync();
    test_replication();
    test_quorum_flags();

    std::cout << "\n─── Results: " << passed << " passed ───\n";
    std::cout << "\nAll config validation tests passed.\n\n";
    return 0;
}

// ConfigHashTest — the hash two nodes compare before one follows the other
// (include/ConfigHash.h). Every setting that changes what is admitted or
// matched changes it; a secret, a path or a comment does not, and no secret
// shows in the text an operator is told to diff.

#include "ConfigHash.h"
#include "TempPath.h"

#include <cassert>
#include <cstdio>
#include <fstream>
#include <functional>
#include <string>

using namespace OrderMatcher;

namespace {

struct Inputs {
    std::unordered_map<std::string, std::string> cfg{
        {"instrument.0.min_price", "100"}, {"instrument.0.max_price", "900"},
        {"instrument.1.min_price", "200"}, {"instrument.1.max_price", "800"},
        {"participants", "10,20"},
        {"participant.10.position_limit", "1000"}, {"participant.20.position_limit", "2000"},
        {"rate_limit.default_rate", "500"}, {"rate_limit.default_burst", "50"},
        {"log_sink", "null"}};
    size_t symbols = 2;
    std::string schedule = "13:00,13:30,19:55,20:00";
    std::string credentials = "firm-a:s3cret:10,20\naudit:0ther:*:drop-copy\n";
    size_t pool = 10000;
    uint64_t dwell = 300;
};

MatchingSettings settings(const Inputs& in) {
    Config cfg;
    cfg.loadMap(in.cfg);
    const std::string path = uniqueTempPath("cred");
    std::ofstream(path) << in.credentials;
    ParticipantAuth auth;
    std::string err;
    assert(auth.loadFromFile(path, &err) > 0);
    std::remove(path.c_str());
    MatchingSettings m = matchingSettings(cfg, in.symbols, in.schedule, auth);
    m.orderPoolCapacity = in.pool;
    m.volatilityDwellNs = in.dwell;
    return m;
}

}  // namespace

int main() {
    const uint64_t base = settings({}).hash();
    assert(settings({}).hash() == base);

    const std::pair<const char*, std::function<void(Inputs&)>> differs[] = {
        {"a band", [](Inputs& i) { i.cfg["instrument.1.max_price"] = "801"; }},
        {"no band", [](Inputs& i) {
             i.cfg.erase("instrument.1.min_price");
             i.cfg.erase("instrument.1.max_price"); }},
        {"a tick size", [](Inputs& i) { i.cfg["instrument.1.tick_size"] = "100"; }},
        {"a lot size", [](Inputs& i) { i.cfg["instrument.1.lot_size"] = "100"; }},
        {"the symbol count", [](Inputs& i) { i.symbols = 3; }},
        {"a position limit", [](Inputs& i) { i.cfg["participant.20.position_limit"] = "2001"; }},
        {"a participant", [](Inputs& i) { i.cfg["participants"] = "10"; }},
        {"the rate", [](Inputs& i) { i.cfg["rate_limit.default_rate"] = "501"; }},
        {"the burst", [](Inputs& i) { i.cfg["rate_limit.default_burst"] = "51"; }},
        {"the schedule", [](Inputs& i) { i.schedule.clear(); }},
        {"a credential's ids", [](Inputs& i) { i.credentials = "firm-a:s3cret:10\naudit:0ther:*:drop-copy\n"; }},
        {"a credential's user", [](Inputs& i) { i.credentials = "firm-b:s3cret:10,20\naudit:0ther:*:drop-copy\n"; }},
        {"a drop copy's kind", [](Inputs& i) { i.credentials = "firm-a:s3cret:10,20\naudit:0ther:10,20\n"; }},
        {"the order pool", [](Inputs& i) { i.pool = 9999; }},
        {"the auction dwell", [](Inputs& i) { i.dwell = 301; }},
    };
    for (const auto& [what, change] : differs) {
        Inputs in;
        change(in);
        if (settings(in).hash() == base) {
            std::printf("FAIL: %s does not change the hash\n", what);
            return 1;
        }
    }

    const std::pair<const char*, std::function<void(Inputs&)>> same[] = {
        {"a secret", [](Inputs& i) { i.credentials = "firm-a:changed:10,20\naudit:0ther:*:drop-copy\n"; }},
        {"the order of lines and ids", [](Inputs& i) { i.credentials = "audit:0ther:*:drop-copy\nfirm-a:s3cret:20,10\n"; }},
        {"the order of participants", [](Inputs& i) { i.cfg["participants"] = "20, 10"; }},
        {"a key nothing here reads", [](Inputs& i) { i.cfg["log_sink"] = "stderr"; }},
    };
    for (const auto& [what, change] : same) {
        Inputs in;
        change(in);
        if (settings(in).hash() != base) {
            std::printf("FAIL: %s changes the hash\n", what);
            return 1;
        }
    }

    const std::string text = settings({}).text();
    assert(text.find("s3cret") == std::string::npos && text.find("0ther") == std::string::npos);
    assert(text.find("credential = firm-a:10,20\n") != std::string::npos);
    assert(text.find("credential = audit:*:drop-copy\n") != std::string::npos);
    assert(text.find("instrument.1.band = 200..800\n") != std::string::npos);
    // Unset, neither adds a line: the hash is the one a build without them made.
    assert(text.find("tick_size") == std::string::npos && text.find("lot_size") == std::string::npos);
    Inputs moved;
    moved.cfg["rate_limit.default_rate"] = "501";
    assert(differences(text, settings(moved).text()) == "  - rate_limit = 500/50\n  + rate_limit = 501/50\n");
    assert(differences(text, text).empty());
    assert(hex64(0xab) == "00000000000000ab");
    std::puts("PASS: every setting that changes matching changes the hash; secrets do not and are not shown");
    return 0;
}

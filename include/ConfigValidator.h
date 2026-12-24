#pragma once

// ConfigValidator — startup config validation with fail-fast semantics (P3-7).
//
// A production venue must NEVER start in a silently-degraded state. This module
// checks what OrderEngine applies from its config, and on ANY failure the
// caller prints every specific problem and exit(1)s. There is no partial /
// best-effort start, and nothing is validated that the engine then ignores
// (SURF-4: tick, lot and OTR keys were certified and never applied).
//
// Config schema (key=value; see Config.h for the file/env format):
//
//   instrument.<s>.min_price  = <int64>     # symbol s's band, in ticks of 0.0001;
//   instrument.<s>.max_price  = <int64>     # every s in 0 .. --symbols-1
//   instrument.<s>.tick_size  = <int64>     # optional, in units of 0.0001 as the
//   instrument.<s>.lot_size   = <int64>     # band is (100 is 0.01); default 1
//
//   participants = 10,20                    # comma-separated ParticipantIds
//   participant.<id>.position_limit = <int64>   # must be set AND > 0
//
//   rate_limit.default_rate  = <int64>      # both > 0, or neither
//   rate_limit.default_burst = <int64>
//
//   worker_cores = 2,3,4,5                  # validateWorkerCores(), below
//
//   itch_dest = 239.1.1.1:26400             # validateItchFeed(), below; the
//   itch_session, itch_seq_file, ...        # --itch-* flags win over these
//
// Validated invariants:
//   * per symbol: both band keys, unless the band is waived (--no-price-band);
//     0 < min_price < max_price; and the band fits a book's price map. Every
//     book has one level per 0.0001, whatever the symbol's tick, over FlatPriceMap::DEFAULT_CAPACITY
//     (200,001) levels, so the widest band is 200,000 ticks = 20.0000.
//     tick_size and lot_size are whole numbers above 0, the band holds a
//     multiple of the tick, and the lot fits ITCH's 32-bit round lot.
//   * participants: non-empty unless risk limits are waived (--no-risk-limits);
//     each id below kMaxParticipants with a position_limit > 0.
//     participant.<id>.otr_limit is refused: the engine's OTR throttle is one
//     engine-wide setting, not per participant, and the file does not set it.

#include "Config.h"
#include "FlatPriceMap.h"
#include "MoldUDP64.h"  // MOLD_SESSION_BYTES
#include "ReplicationQuorum.h"  // QuorumPeer
#include "Types.h"
#include "Utils.h"

#include <arpa/inet.h>  // inet_pton
#include <algorithm>
#include <charconv>
#include <cstdint>
#include <limits>
#include <set>
#include <string>
#include <unistd.h>   // access(), W_OK
#include <utility>
#include <vector>

namespace OrderMatcher {

struct ConfigValidationResult {
    bool ok = true;
    std::vector<std::string> errors;

    void fail(const std::string& msg) {
        ok = false;
        errors.push_back(msg);
    }
};

// Controls OrderEngine may start without, each only when waived by name. A
// waiver allows the control to be absent; one that is configured still applies.
struct ControlWaivers {
    bool priceBand = false;   // --no-price-band / OB_NO_PRICE_BAND=1
    bool riskLimits = false;  // --no-risk-limits / OB_NO_RISK_LIMITS=1
};

namespace detail {

// Split a comma-separated list, trimming whitespace around each element and
// dropping empty tokens. Small and dependency-free on purpose.
inline std::vector<std::string> splitCsv(const std::string& s) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < s.size()) {
        size_t comma = s.find(',', i);
        if (comma == std::string::npos) comma = s.size();
        size_t a = i, b = comma;
        while (a < b && (s[a] == ' ' || s[a] == '\t')) ++a;
        while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) --b;
        if (b > a) out.push_back(s.substr(a, b - a));
        i = comma + 1;
    }
    return out;
}

// instrument.<s>.tick_size / lot_size. Read strictly: getInt64 takes "1.5" as 1
// and "0.01" as 0, and a tick in the wrong unit would refuse honest orders.
inline void validateIncrements(const Config& cfg, size_t symbol, ConfigValidationResult& result) {
    const std::string prefix = "instrument." + std::to_string(symbol) + ".";
    const auto read = [&](const char* name, int64_t max, const char* unit) -> int64_t {
        const std::string key = prefix + name;
        if (!cfg.has(key)) return 1;
        const std::string text = cfg.getString(key);
        int64_t value = 0;
        const char* end = text.data() + text.size();
        const auto [at, ec] = std::from_chars(text.data(), end, value);
        if (ec == std::errc{} && at == end && value > 0 && value <= max) return value;
        result.fail(key + " ('" + text + "') must be a whole number from 1 to " +
                    std::to_string(max) + unit);
        return 1;
    };
    const int64_t tick = read("tick_size", std::numeric_limits<int64_t>::max(),
                              ", in units of 0.0001 as min_price is: 100 is 0.01");
    (void)read("lot_size", std::numeric_limits<uint32_t>::max(), "");
    if (!cfg.has(prefix + "max_price")) return;
    const int64_t maxPrice = cfg.getInt64(prefix + "max_price");
    if (maxPrice / tick * tick < cfg.getInt64(prefix + "min_price"))
        result.fail(prefix + "tick_size (" + std::to_string(tick) + ") leaves no price to trade "
                    "at: the symbol's band holds no multiple of it");
}

inline void validateBand(const Config& cfg, size_t symbol, bool waived, size_t capacity,
                         ConfigValidationResult& result) {
    const std::string prefix = "instrument." + std::to_string(symbol) + ".";
    const std::string label = "symbol " + std::to_string(symbol);
    const bool hasMin = cfg.has(prefix + "min_price");
    const bool hasMax = cfg.has(prefix + "max_price");
    if (!hasMin && !hasMax) {
        if (!waived) {
            result.fail(label + " has no price band: set " + prefix + "min_price and " +
                        prefix + "max_price, or pass --no-price-band (OB_NO_PRICE_BAND=1) to "
                        "let its first resting order centre the band");
        }
        return;
    }
    if (!hasMin || !hasMax) {
        result.fail(label + ": set both " + prefix + "min_price and " + prefix + "max_price");
        return;
    }
    const int64_t minPrice = cfg.getInt64(prefix + "min_price");
    const int64_t maxPrice = cfg.getInt64(prefix + "max_price");
    if (minPrice <= 0 || minPrice >= maxPrice) {
        result.fail(label + ": need 0 < min_price (" + std::to_string(minPrice) +
                    ") < max_price (" + std::to_string(maxPrice) + ")");
        return;
    }
    const uint64_t span = static_cast<uint64_t>(maxPrice) - static_cast<uint64_t>(minPrice);
    if (span >= static_cast<uint64_t>(capacity)) {
        result.fail(label + ": band [" + std::to_string(minPrice) + ", " +
                    std::to_string(maxPrice) + "] is " + std::to_string(span + 1) +
                    " price levels; a book holds " + std::to_string(capacity) +
                    " levels (FlatPriceMap), one level per 0.0001 whatever the symbol's "
                    "tick_size, so the widest band is " + std::to_string(capacity - 1) +
                    " ticks. Narrow the band");
    }
}

}  // namespace detail

// True iff a journal file at `path` could be created/appended — i.e. its parent
// directory exists and is writable. Does NOT create the file.
inline bool isJournalPathWritable(const std::string& path) {
    if (path.empty()) return false;
    const auto slash = path.find_last_of('/');
    const std::string dir = slash == std::string::npos ? "." : slash == 0 ? "/" : path.substr(0, slash);
    return ::access(dir.c_str(), W_OK) == 0;
}

// Why isJournalPathWritable() said no, naming the user: in the Docker image that
// is uid 10002, and a volume an older image wrote belongs to root.
inline std::string notWritableReason() {
    return "parent directory does not exist or is not writable by this process (uid " +
           std::to_string(::geteuid()) + "; in Docker, docs/Runbook.md section 11, "
           "\"The engine's user\")";
}

// The ids `participants` names; each bad entry is reported in `result`.
inline std::vector<ParticipantId> configuredParticipants(const Config& cfg,
                                                         ConfigValidationResult& result) {
    std::vector<ParticipantId> ids;
    for (const std::string& tok : detail::splitCsv(cfg.getString("participants", ""))) {
        uint32_t id = 0;
        const auto [end, ec] = std::from_chars(tok.data(), tok.data() + tok.size(), id);
        if (ec != std::errc() || end != tok.data() + tok.size() || id >= kMaxParticipants) {
            result.fail("participants: '" + tok + "' is not a participant id below " +
                        std::to_string(kMaxParticipants));
            continue;
        }
        ids.push_back(static_cast<ParticipantId>(id));
    }
    return ids;
}

// rate_limit.default_rate / default_burst: both > 0, or neither set. The
// default token bucket for every participant (messages a second, and how many
// it may send at once); unset, there is no rate limit.
inline void validateRateLimit(const Config& cfg, ConfigValidationResult& result) {
    if (!cfg.has("rate_limit.default_rate") && !cfg.has("rate_limit.default_burst")) return;
    if (cfg.getInt64("rate_limit.default_rate") <= 0 ||
        cfg.getInt64("rate_limit.default_burst") <= 0) {
        result.fail("rate_limit.default_rate and rate_limit.default_burst must both be set "
                    "and > 0 (messages a second per participant, and the burst it may send "
                    "at once), or neither");
    }
}

// Validate startup config for an engine of `numSymbols` books. Pure — returns
// every problem found (does not exit), so the caller can print them all at
// once. `priceMapCapacity` defaults to the engine's real FlatPriceMap size;
// overridable for tests.
inline ConfigValidationResult validateStartupConfig(
    const Config& cfg, size_t numSymbols, ControlWaivers waivers,
    size_t priceMapCapacity = FlatPriceMap::DEFAULT_CAPACITY) {
    ConfigValidationResult result;

    for (size_t s = 0; s < numSymbols; ++s) {
        detail::validateBand(cfg, s, waivers.priceBand, priceMapCapacity, result);
        detail::validateIncrements(cfg, s, result);
    }

    const size_t errorsBefore = result.errors.size();
    const std::vector<ParticipantId> participants = configuredParticipants(cfg, result);
    if (participants.empty() && result.errors.size() == errorsBefore && !waivers.riskLimits) {
        result.fail("no per-participant risk limits: set participants = <id,...> and "
                    "participant.<id>.position_limit for each, or pass --no-risk-limits "
                    "(OB_NO_RISK_LIMITS=1) to trade without position limits");
    }
    for (const ParticipantId id : participants) {
        const std::string prefix = "participant." + std::to_string(id) + ".";
        const std::string label = "participant " + std::to_string(id);
        if (!cfg.has(prefix + "position_limit")) {
            result.fail(label + ": position_limit not set");
        } else if (cfg.getInt64(prefix + "position_limit") <= 0) {
            result.fail(label + ": position_limit (" +
                        std::to_string(cfg.getInt64(prefix + "position_limit")) +
                        ") must be > 0");
        }
        if (cfg.has(prefix + "otr_limit")) {
            result.fail(label + ": otr_limit is not applied: the order-to-trade throttle "
                        "is engine-wide, not per participant; remove the key");
        }
    }
    validateRateLimit(cfg, result);
    return result;
}

// Every participant the order port will serve as must have a position limit,
// unless risk limits are waived. `credentialed` is ParticipantAuth's ids.
inline void validateRiskCoverage(const Config& cfg,
                                 const std::vector<ParticipantId>& credentialed,
                                 bool waived, ConfigValidationResult& result) {
    if (waived) return;
    ConfigValidationResult ignored;  // validateStartupConfig reported these
    const std::vector<ParticipantId> limited = configuredParticipants(cfg, ignored);
    for (const ParticipantId id : credentialed) {
        if (std::find(limited.begin(), limited.end(), id) == limited.end()) {
            result.fail("participant " + std::to_string(id) + " can trade (credentials) but "
                        "has no position limit: add it to participants and set participant." +
                        std::to_string(id) + ".position_limit, or pass --no-risk-limits "
                        "(OB_NO_RISK_LIMITS=1)");
        }
    }
}

// worker_cores = 2,3,4,5 (OB_WORKER_CORES): the CPU each async worker pins
// itself to, in worker order, numbered as `taskset -c` numbers them. Without it
// worker i takes the i-th CPU the process may run on. Never ignored: unless
// every entry is a CPU number in `allowed` (Utils::allowedCpus(); empty where
// there is no affinity mask, so any list fails there), none repeats, and there
// is one per worker, it is a startup error. Returns the list; empty when the
// key is unset or wrong.
inline std::vector<int> validateWorkerCores(const Config& cfg, size_t workers,
                                            const std::vector<int>& allowed,
                                            ConfigValidationResult& result) {
    if (!cfg.has("worker_cores")) return {};
    const std::string spec = cfg.getString("worker_cores");
    std::vector<int> cores;
    for (const std::string& tok : detail::splitCsv(spec)) {
        int cpu = -1;
        const auto [end, ec] = std::from_chars(tok.data(), tok.data() + tok.size(), cpu);
        if (ec != std::errc() || end != tok.data() + tok.size() || cpu < 0) {
            result.fail("worker_cores '" + spec + "': '" + tok + "' is not a CPU number");
            return {};
        }
        cores.push_back(cpu);
    }
    if (const std::string err = Utils::workerCoresError(cores, workers, allowed); !err.empty()) {
        result.fail("worker_cores '" + spec + "': " + err);
        return {};
    }
    return cores;
}

// ── ITCH market-data feed (--itch-*) ────────────────────────────────────
//
// Off unless a destination is set. Each value is the flag, then OB_ITCH_*,
// then the itch_* config key; "" means unset. Every value is checked before
// anything is replayed, and a bad one refuses to boot naming its flag. So does
// a feed option without a feed: it would change nothing, and an ignored
// setting looks exactly like one that took effect.
struct ItchFeedFlags {
    std::string dest;            // --itch-dest IPV4:PORT        (OB_ITCH_DEST)
    std::string destB;           // --itch-dest-b IPV4:PORT      (OB_ITCH_DEST_B)
    std::string interfaceA;      // --itch-interface ADDR        (OB_ITCH_INTERFACE)
    std::string interfaceB;      // --itch-interface-b ADDR      (OB_ITCH_INTERFACE_B)
    std::string session;         // --itch-session S             (OB_ITCH_SESSION)
    std::string seqFile;         // --itch-seq-file PATH         (OB_ITCH_SEQ_FILE)
    std::string retransmitPort;  // --itch-retransmit-port P     (OB_ITCH_RETRANSMIT_PORT)
    std::string retransmitBind;  // --itch-retransmit-bind ADDR  (OB_ITCH_RETRANSMIT_BIND)
    std::string ttl;             // --itch-ttl N                 (OB_ITCH_TTL)
    std::string store;           // --itch-store PATH            (OB_ITCH_STORE)
    std::string requestPort;     // --itch-request-port P        (OB_ITCH_REQUEST_PORT)
    std::string requestBind;     // --itch-request-bind ADDR     (OB_ITCH_REQUEST_BIND)
    std::string snapshotPort;    // --itch-snapshot-port P       (OB_ITCH_SNAPSHOT_PORT)
    std::string snapshotBind;    // --itch-snapshot-bind ADDR    (OB_ITCH_SNAPSHOT_BIND)
    std::string heartbeatMs;     // --itch-heartbeat-ms N        (OB_ITCH_HEARTBEAT_MS)
    bool replicated = false;     // this node replicates: the session carries its term
};

inline constexpr const char* kDefaultItchSession = "OBENGINE";
// A node that replicates publishes each term in a session of its own: this name
// (or --itch-session, at most 4 characters), then the term in 6 digits.
inline constexpr const char* kDefaultReplicatedItchSession = "OB";
inline constexpr size_t kItchTermDigits = 6;

// What the feed runs with, once validateItchFeed has passed it.
struct ItchFeedSettings {
    bool enabled = false;
    std::string session = kDefaultItchSession;
    std::string destIp;
    uint16_t destPort = 0;
    std::string destIpB;                       // "": one line
    uint16_t destPortB = 0;
    std::string interfaceA;                    // "": the routing table picks
    std::string interfaceB;
    uint8_t ttl = 1;
    std::string seqFile;                       // "" only with --no-journal
    std::string retransmitBind = "127.0.0.1";  // loopback, like the admin port
    uint16_t retransmitPort = 0;               // 0: no retransmission service
    std::string storeFile;                     // "": the re-request window is in memory only
    std::string requestBind = "127.0.0.1";     // UDP MoldUDP64 re-request (Rule 13.8)
    uint16_t requestPort = 0;                  // 0: no re-request server
    std::string snapshotBind = "127.0.0.1";    // late-joiner snapshots (Rule 13.11)
    uint16_t snapshotPort = 0;                 // 0: no snapshot service
    uint32_t heartbeatMs = 1000;               // idle time before a heartbeat; 0: none
};

namespace detail {

template <typename T>
bool parseWhole(const std::string& text, T& out) {
    const char* end = text.data() + text.size();
    const auto [at, ec] = std::from_chars(text.data(), end, out);
    return !text.empty() && ec == std::errc() && at == end;
}

inline bool isIpv4(const std::string& text) {
    in_addr addr{};
    return ::inet_pton(AF_INET, text.c_str(), &addr) == 1;
}

inline void checkItchDest(const std::string& text, const char* flag, std::string& ip,
                          uint16_t& port, ConfigValidationResult& result) {
    const size_t colon = text.rfind(':');
    if (colon == std::string::npos || !isIpv4(text.substr(0, colon)) ||
        !parseWhole(text.substr(colon + 1), port) || port == 0) {
        result.fail(std::string(flag) + " '" + text + "': expected IPV4:PORT with a port from 1 to "
                    "65535, e.g. 239.1.1.1:26400");
    } else {
        ip = text.substr(0, colon);
    }
}

// The address multicast leaves by. Only for a multicast destination: the
// routing table alone decides where unicast goes.
inline void checkItchInterface(const std::string& text, const char* flag, const std::string& destIp,
                               std::string& out, ConfigValidationResult& result) {
    if (text.empty()) return;
    in_addr dest{};
    const bool multicast = ::inet_pton(AF_INET, destIp.c_str(), &dest) == 1 &&
                           IN_MULTICAST(ntohl(dest.s_addr));
    if (!isIpv4(text)) {
        result.fail(std::string(flag) + " '" + text + "': not an IPv4 address (this host's, on the "
                    "network the line leaves by)");
    } else if (!multicast) {
        result.fail(std::string(flag) + " needs a multicast group as its line's destination: "
                    "anything else leaves where the routing table says");
    } else {
        out = text;
    }
}

// One of the feed's listening services: a port where 0 runs none, and a bind
// that is loopback unless set and refused without a service to bind.
inline void checkItchService(const std::string& portText, const std::string& bindText,
                             const char* portFlag, const char* bindFlag, const char* service,
                             uint16_t& port, std::string& bind, ConfigValidationResult& result) {
    if (!portText.empty() && !parseWhole(portText, port)) {
        result.fail(std::string(portFlag) + " '" + portText + "': not a number from 0 to 65535 "
                    "(0 runs no " + service + ")");
    }
    if (bindText.empty()) return;
    if (!isIpv4(bindText)) {
        result.fail(std::string(bindFlag) + " '" + bindText + "': not an IPv4 address");
    } else if (port == 0) {
        result.fail(std::string(bindFlag) + " is set but there is no " + service + ": set " +
                    portFlag + ", or remove it");
    } else {
        bind = bindText;
    }
}

}  // namespace detail

// Check the --itch-* values. `journalWaived` is --no-journal: only then may the
// sequence file be left out, because only then does a restart begin from an
// empty book anyway.
inline ItchFeedSettings validateItchFeed(const ItchFeedFlags& f, bool journalWaived,
                                         ConfigValidationResult& result) {
    ItchFeedSettings s;
    if (f.dest.empty()) {
        const std::pair<const char*, const std::string*> options[] = {
            {"--itch-dest-b", &f.destB}, {"--itch-interface", &f.interfaceA},
            {"--itch-interface-b", &f.interfaceB},
            {"--itch-session", &f.session}, {"--itch-seq-file", &f.seqFile},
            {"--itch-retransmit-port", &f.retransmitPort},
            {"--itch-retransmit-bind", &f.retransmitBind}, {"--itch-ttl", &f.ttl},
            {"--itch-store", &f.store}, {"--itch-request-port", &f.requestPort},
            {"--itch-request-bind", &f.requestBind}, {"--itch-snapshot-port", &f.snapshotPort},
            {"--itch-snapshot-bind", &f.snapshotBind}, {"--itch-heartbeat-ms", &f.heartbeatMs}};
        for (const auto& [flag, value] : options) {
            if (!value->empty()) {
                result.fail(std::string(flag) + " is set but the ITCH feed is off: set "
                            "--itch-dest IPV4:PORT (OB_ITCH_DEST), or remove it");
            }
        }
        return s;
    }
    s.enabled = true;

    detail::checkItchDest(f.dest, "--itch-dest", s.destIp, s.destPort, result);
    if (!f.destB.empty()) {
        if (f.destB == f.dest) {
            result.fail("--itch-dest-b is the same as --itch-dest: a second copy on the same "
                        "address is lost with the first; give it its own group or port");
        } else {
            detail::checkItchDest(f.destB, "--itch-dest-b", s.destIpB, s.destPortB, result);
        }
    }
    detail::checkItchInterface(f.interfaceA, "--itch-interface", s.destIp, s.interfaceA, result);
    detail::checkItchInterface(f.interfaceB, "--itch-interface-b", s.destIpB, s.interfaceB, result);

    if (f.replicated) s.session = kDefaultReplicatedItchSession;
    if (!f.session.empty()) {
        const bool printable = std::all_of(f.session.begin(), f.session.end(),
                                           [](char c) { return c > ' ' && c < 0x7F; });
        if (f.session.size() > MOLD_SESSION_BYTES || !printable) {
            result.fail("--itch-session '" + f.session + "': 1 to " +
                        std::to_string(MOLD_SESSION_BYTES) + " printable characters with no "
                        "spaces (the MoldUDP64 session field)");
        } else if (f.replicated && f.session.size() > MOLD_SESSION_BYTES - kItchTermDigits) {
            result.fail("--itch-session '" + f.session + "': at most " +
                        std::to_string(MOLD_SESSION_BYTES - kItchTermDigits) + " characters on a node "
                        "that replicates: the term follows in " + std::to_string(kItchTermDigits) +
                        " digits, so that each primary's feed is a session of its own");
        } else {
            s.session = f.session;
        }
    }

    if (f.seqFile.empty()) {
        if (!journalWaived) {
            result.fail("--itch-seq-file: required with a journal. Without it a restarted feed "
                        "starts its sequence at 1 again and subscribers drop every new message "
                        "as a duplicate; set --itch-seq-file PATH (OB_ITCH_SEQ_FILE)");
        }
    } else if (!isJournalPathWritable(f.seqFile)) {
        result.fail("--itch-seq-file '" + f.seqFile +
                    "': " + notWritableReason());
    } else {
        s.seqFile = f.seqFile;
    }

    // The store is numbered in the feed's session, which only the sequence
    // file carries across a restart; without one a restart numbers from 1 into
    // a store that already holds 1. A store without a sequence file refuses.
    if (!f.store.empty()) {
        if (f.seqFile.empty()) {
            result.fail("--itch-store needs --itch-seq-file: the store is numbered in the feed's "
                        "session, which only the sequence file carries across a restart; set "
                        "--itch-seq-file PATH (OB_ITCH_SEQ_FILE), or remove --itch-store");
        } else if (f.store == f.seqFile) {
            result.fail("--itch-store is the sequence file '" + f.seqFile + "': give each its own "
                        "path");
        } else if (!isJournalPathWritable(f.store)) {
            result.fail("--itch-store '" + f.store +
                        "': " + notWritableReason());
        } else {
            s.storeFile = f.store;
        }
    }

    detail::checkItchService(f.retransmitPort, f.retransmitBind, "--itch-retransmit-port",
                             "--itch-retransmit-bind", "retransmission service", s.retransmitPort,
                             s.retransmitBind, result);
    detail::checkItchService(f.requestPort, f.requestBind, "--itch-request-port",
                             "--itch-request-bind", "UDP re-request server", s.requestPort,
                             s.requestBind, result);
    detail::checkItchService(f.snapshotPort, f.snapshotBind, "--itch-snapshot-port",
                             "--itch-snapshot-bind", "snapshot service", s.snapshotPort,
                             s.snapshotBind, result);

    if (!f.ttl.empty() && !detail::parseWhole(f.ttl, s.ttl)) {
        result.fail("--itch-ttl '" + f.ttl + "': not a number from 0 to 255 (the multicast TTL)");
    }

    // A subscriber learns of a lost last datagram only from the next
    // heartbeat; past a minute that is no longer what a heartbeat is for.
    constexpr uint32_t kMaxHeartbeatMs = 60000;
    if (!f.heartbeatMs.empty() &&
        (!detail::parseWhole(f.heartbeatMs, s.heartbeatMs) || s.heartbeatMs > kMaxHeartbeatMs)) {
        result.fail("--itch-heartbeat-ms '" + f.heartbeatMs + "': not a number from 0 to " +
                    std::to_string(kMaxHeartbeatMs) + " (milliseconds idle before a heartbeat; "
                    "0 sends none)");
    }
    return s;
}

// What a replicated node's feed runs with in `term` (MatchingRules Rule 13.12):
// a session no other term has, whose number and store files are its own too. A
// new primary cannot know the last number the old one sent, and a number used
// twice in one session is dropped by every subscriber as a duplicate.
inline bool itchFeedOfTerm(ItchFeedSettings& s, uint64_t term, std::string& error) {
    const std::string digits = std::to_string(term);
    if (digits.size() > kItchTermDigits) {
        error = "term " + digits + " does not fit the ITCH session's " +
                std::to_string(kItchTermDigits) + " digits";
        return false;
    }
    s.session += std::string(kItchTermDigits - digits.size(), '0') + digits;
    if (!s.seqFile.empty()) s.seqFile += "." + s.session;
    if (!s.storeFile.empty()) s.storeFile += "." + s.session;
    return true;
}

// ── Order port bind (--gateway-bind) ────────────────────────────────────
//
// The order port carries every login secret and every order, and OrderEngine
// speaks no TLS: a sidecar terminates it in front of a loopback port
// (deploy/tls). So the port binds loopback, and an address off loopback is
// refused unless the operator accepts plaintext by name, the way
// --no-participant-auth accepts unauthenticated orders.
inline bool isLoopbackIpv4(const std::string& text) {
    in_addr addr{};
    return ::inet_pton(AF_INET, text.c_str(), &addr) == 1 && (ntohl(addr.s_addr) >> 24) == 127;
}

inline void validateGatewayBind(const std::string& bind, bool allowPlaintext,
                                ConfigValidationResult& result) {
    if (!detail::isIpv4(bind)) {
        result.fail("--gateway-bind '" + bind + "': not an IPv4 address");
    } else if (!allowPlaintext && !isLoopbackIpv4(bind)) {
        result.fail("--gateway-bind '" + bind + "' is not loopback, and the order port speaks no "
                    "TLS: every login secret and order would cross the network in plaintext. Bind "
                    "127.0.0.1 behind the TLS sidecar (deploy/tls, docs/Runbook.md §8), or pass "
                    "--gateway-allow-plaintext (OB_GATEWAY_ALLOW_PLAINTEXT=1) to accept that on "
                    "purpose");
    }
}

// ── Replication (--replicate-listen, --standby-of) ──────────────────────
//
// Off unless one of the two is set (docs/HighAvailability.md §11, phase 1). A
// primary listens for its standby; a standby dials the primary and serves no
// orders until POST /promote. With both, the node listens once it is promoted.
//
// --peers makes it a node of a quorum instead (phase 2): it names the OTHER
// voting nodes and where this one dials each. Every node listens, starts as a
// replica, and may be promoted by a vote; --journal-only makes it a witness,
// which votes and keeps the journal; promoted, it only hands its records on.
// The link carries the journal, so every order and participant, and
// OrderEngine speaks no TLS: both ends stay on loopback behind the sidecars in
// deploy/tls unless --replicate-allow-plaintext, as the order port does.
struct ReplicationFlags {
    std::string clusterId{};         // --cluster-id S             (OB_CLUSTER_ID)
    std::string nodeId{};            // --node-id S                (OB_NODE_ID)
    std::string listen{};            // --replicate-listen IP:PORT (OB_REPLICATE_LISTEN)
    std::string standbyOf{};         // --standby-of IP:PORT       (OB_STANDBY_OF)
    std::string peers{};             // --peers ID=IP:PORT,...     (OB_PEERS)
    bool journalOnly = false;        // --journal-only             (OB_JOURNAL_ONLY)
    bool allowPlaintext = false;     // --replicate-allow-plaintext
    bool journalWaived = false;      // --no-journal
    bool adminAuthDisabled = false;  // --admin-no-auth
    bool hasReportStore = false;     // --report-store
    bool publishes = false;          // --itch-dest
};

struct ReplicationSettings {
    std::string clusterId, nodeId;
    std::string listenIp;    // "": ships to nobody
    uint16_t listenPort = 0;
    std::string primaryIp;   // "": not a standby
    uint16_t primaryPort = 0;
    std::vector<QuorumPeer> peers;   // the other voters; empty: no quorum
    bool journalOnly = false;

    bool ships() const { return !listenIp.empty(); }
    bool isStandby() const { return !primaryIp.empty(); }
    bool hasQuorum() const { return !peers.empty(); }
    bool enabled() const { return ships() || isStandby(); }
};

namespace detail {

// A cluster or node id: it goes into log lines, JSON and certificate names.
inline void checkReplicationId(const char* flag, const std::string& id,
                               ConfigValidationResult& result) {
    constexpr size_t kMaxIdBytes = 32;
    const bool plain = std::all_of(id.begin(), id.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '-' || c == '_' || c == '.';
    });
    if (id.empty() || id.size() > kMaxIdBytes || !plain) {
        result.fail(std::string(flag) + " '" + id + "': replication needs 1 to " +
                    std::to_string(kMaxIdBytes) + " letters, digits, '-', '_' or '.'");
    }
}

inline void checkReplicationAddress(const char* flag, const std::string& text, bool allowPlaintext,
                                    uint16_t minPort, std::string& ip, uint16_t& port,
                                    ConfigValidationResult& result) {
    if (text.empty()) return;
    const size_t colon = text.rfind(':');
    const std::string host = text.substr(0, colon);
    if (colon == std::string::npos || !isIpv4(host) ||
        !parseWhole(text.substr(colon + 1), port) || port < minPort) {
        result.fail(std::string(flag) + " '" + text + "': expected IPV4:PORT with a port from " +
                    std::to_string(minPort) + " to 65535, e.g. 127.0.0.1:9100");
    } else if (!allowPlaintext && !isLoopbackIpv4(host)) {
        result.fail(std::string(flag) + " '" + text + "' is not loopback, and the replication "
                    "link speaks no TLS: every order would cross the network in plaintext, and "
                    "anyone who reaches it could read the journal or feed the standby one. Use "
                    "127.0.0.1 with the mutual-TLS sidecars (deploy/tls, docs/Runbook.md §10), "
                    "or pass --replicate-allow-plaintext (OB_REPLICATE_ALLOW_PLAINTEXT=1) to "
                    "accept that on purpose");
    } else {
        ip = host;
    }
}

// "ID=IPV4:PORT,ID=IPV4:PORT", the voters besides this node.
inline std::vector<QuorumPeer> parsePeers(const ReplicationFlags& f, const ReplicationSettings& self,
                                          ConfigValidationResult& result) {
    std::vector<QuorumPeer> peers;
    std::set<std::string> ids{self.nodeId}, addresses;
    const std::string listen = self.listenIp + ":" + std::to_string(self.listenPort);
    for (size_t at = 0, end; at <= f.peers.size(); at = end + 1) {
        end = std::min(f.peers.find(',', at), f.peers.size());
        const std::string item = f.peers.substr(at, end - at);
        const size_t eq = item.find('=');
        if (eq == std::string::npos || eq + 1 == item.size()) {
            result.fail("--peers '" + item + "': expected ID=IPV4:PORT for each other node, "
                        "separated by commas");
            continue;
        }
        QuorumPeer peer{item.substr(0, eq), {}, 0};
        checkReplicationId("--peers", peer.nodeId, result);
        checkReplicationAddress("--peers", item.substr(eq + 1), f.allowPlaintext, 1, peer.host,
                                peer.port, result);
        if (peer.nodeId == self.nodeId || item.substr(eq + 1) == listen)
            result.fail("--peers '" + item + "' is this node: name only the others");
        else if (!ids.insert(peer.nodeId).second || !addresses.insert(item.substr(eq + 1)).second)
            result.fail("--peers '" + item + "': that node or address is there twice, and one "
                        "node would count as two votes");
        peers.push_back(std::move(peer));
    }
    if (peers.size() % 2 != 0)
        result.fail("--peers names " + std::to_string(peers.size()) + ": the others must be an even "
                    "number (two, for a cluster of three), so that a majority survives a loss");
    return peers;
}

}  // namespace detail

inline ReplicationSettings validateReplication(const ReplicationFlags& f,
                                               ConfigValidationResult& result) {
    ReplicationSettings s;
    if (f.listen.empty() && f.standbyOf.empty() && f.peers.empty()) {
        const std::pair<const char*, bool> options[] = {
            {"--journal-only", f.journalOnly},
            {"--cluster-id", !f.clusterId.empty()}, {"--node-id", !f.nodeId.empty()},
            {"--replicate-allow-plaintext", f.allowPlaintext}};
        for (const auto& [flag, isSet] : options) {
            if (isSet) {
                result.fail(std::string(flag) + " is set but this node replicates nothing: set "
                            "--replicate-listen (a primary), --standby-of (a standby) or "
                            "--peers (a node of a quorum), or remove it");
            }
        }
        return s;
    }
    detail::checkReplicationId("--cluster-id", f.clusterId, result);
    detail::checkReplicationId("--node-id", f.nodeId, result);
    s.clusterId = f.clusterId;
    s.nodeId = f.nodeId;
    detail::checkReplicationAddress("--replicate-listen", f.listen, f.allowPlaintext, 0,
                                    s.listenIp, s.listenPort, result);
    detail::checkReplicationAddress("--standby-of", f.standbyOf, f.allowPlaintext, 1,
                                    s.primaryIp, s.primaryPort, result);
    if (!f.peers.empty()) {
        if (!f.standbyOf.empty())
            result.fail("--peers and --standby-of exclude each other: a node of a quorum finds its "
                        "primary among its peers");
        if (f.listen.empty())
            result.fail("--peers needs --replicate-listen: any node may become the primary, and "
                        "the others dial it there");
        s.peers = detail::parsePeers(f, s, result);
    }
    s.journalOnly = f.journalOnly;
    if (f.journalOnly && f.peers.empty())
        result.fail("--journal-only needs --peers: a witness only votes and keeps the journal");
    // A client whose primary died asks the next one for what it did not hear.
    if (!f.peers.empty() && !f.journalOnly && !f.hasReportStore)
        result.fail("--peers needs --report-store: without one, the reports a primary had not "
                    "delivered when it died are lost to the client that goes on with the next");
    if (f.journalOnly && (f.hasReportStore || f.publishes))
        result.fail("--journal-only with --report-store or --itch-dest: a witness has no book to "
                    "report or publish from");
    if (f.journalWaived) {
        result.fail("--no-journal with replication: the journal is what is replicated; set "
                    "--journal PATH");
    }
    if ((!f.standbyOf.empty() || !f.peers.empty()) && f.adminAuthDisabled) {
        result.fail("--admin-no-auth on a node that can be promoted: POST /promote takes the admin "
                    "token, so this node could never be promoted; set --admin-token (OB_ADMIN_TOKEN)");
    }
    return s;
}

// Lane dropcopy: the report store (--report-store), off when empty. Its own
// file: a checkpoint rewrites the journal, and the store's header refuses any
// other file at boot anyway.
inline void validateReportStore(const std::string& store, const std::string& journal,
                                ConfigValidationResult& result) {
    if (store.empty()) return;
    if (store == journal) {
        result.fail("--report-store is the journal '" + journal + "': give each its own path");
    } else if (!isJournalPathWritable(store)) {
        result.fail("--report-store '" + store +
                    "': " + notWritableReason());
    }
}

// Lane pipeline: the journal's sync policy (--journal-sync). `group` batches
// appends and syncs at a worker's step end, shared by the requests queued
// behind it; `immediate` syncs inside every append. Either way the order port
// answers a request only once its entry is synced (TcpGateway, D7).
enum class JournalSyncSetting { Group, Immediate };

inline JournalSyncSetting validateJournalSync(const std::string& text,
                                              ConfigValidationResult& result) {
    if (text == "group") return JournalSyncSetting::Group;
    if (text == "immediate") return JournalSyncSetting::Immediate;
    result.fail("--journal-sync '" + text + "': want group or immediate");
    return JournalSyncSetting::Group;
}

}  // namespace OrderMatcher

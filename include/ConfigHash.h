#pragma once
// ConfigHash — the settings that decide what this engine admits and matches, as
// text and as one number (docs/HighAvailability.md §6.4).
//
// None of them is in the journal. A standby with another band, limit or
// schedule would replay the primary's records into another book, or trade by
// other rules once promoted, so the replication handshake carries the hash and
// a node whose hash differs is refused. The hash cannot say what differs: the
// text can, so a replicating node logs it at boot, one setting a line, and an
// operator diffs the two logs.
//
// Credentials are named by user and participant ids, never by secret: two nodes
// whose secrets differ hash alike. Not covered either: the build (/version).

#include "Config.h"
#include "ConfigValidator.h"   // configuredParticipants
#include "ParticipantAuth.h"

#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace OrderMatcher {

struct MatchingSettings {
    std::vector<std::pair<int64_t, int64_t>> bands;   // per symbol; {0,0}: centred on its first rest
    std::map<std::string, int64_t> increments;        // each tick_size / lot_size key that is set
    std::map<ParticipantId, int64_t> positionLimits;
    int64_t rate = 0, burst = 0;                      // 0: no rate limit
    std::string sessionSchedule;                      // "": none
    std::vector<std::string> credentials;             // ParticipantAuth::describe()
    // As the books were built (OrderBook reads them itself): a full pool sheds
    // orders, and the dwell decides when a volatility auction reopens.
    size_t orderPoolCapacity = 0;
    uint64_t volatilityDwellNs = 0;

    // One "key = value" a line, in a fixed order.
    std::string text() const {
        std::string out;
        const auto line = [&](const std::string& key, const std::string& value) {
            out += key + " = " + value + "\n";
        };
        line("symbols", std::to_string(bands.size()));
        for (size_t s = 0; s < bands.size(); ++s)
            line("instrument." + std::to_string(s) + ".band",
                 std::to_string(bands[s].first) + ".." + std::to_string(bands[s].second));
        for (const auto& [key, value] : increments) line(key, std::to_string(value));
        for (const auto& [id, limit] : positionLimits)
            line("participant." + std::to_string(id) + ".position_limit", std::to_string(limit));
        line("rate_limit", std::to_string(rate) + "/" + std::to_string(burst));
        line("session_schedule", sessionSchedule);
        for (const std::string& c : credentials) line("credential", c);
        line("order_pool_capacity", std::to_string(orderPoolCapacity));
        line("volatility_auction_dwell_ns", std::to_string(volatilityDwellNs));
        return out;
    }

    // FNV-1a. It tells a mistake from a match; it is not a defence against
    // someone who wants a collision (the link's mutual TLS is).
    uint64_t hash() const {
        uint64_t h = 14695981039346656037ull;
        for (const char c : text()) h = (h ^ static_cast<unsigned char>(c)) * 1099511628211ull;
        return h;
    }
};

// What `cfg` asks for. The two book sizes are the caller's to add.
inline MatchingSettings matchingSettings(const Config& cfg, size_t numSymbols,
                                         const std::string& sessionSchedule,
                                         const ParticipantAuth& auth) {
    MatchingSettings m;
    for (size_t s = 0; s < numSymbols; ++s) {
        const std::string key = "instrument." + std::to_string(s) + ".";
        m.bands.emplace_back(cfg.getInt64(key + "min_price"), cfg.getInt64(key + "max_price"));
        for (const char* name : {"tick_size", "lot_size"})
            if (cfg.has(key + name)) m.increments[key + name] = cfg.getInt64(key + name);
    }
    ConfigValidationResult ignored;   // validateStartupConfig reported these
    for (const ParticipantId id : configuredParticipants(cfg, ignored))
        m.positionLimits[id] =
            cfg.getInt64("participant." + std::to_string(id) + ".position_limit");
    m.rate = cfg.getInt64("rate_limit.default_rate");
    m.burst = cfg.getInt64("rate_limit.default_burst");
    m.sessionSchedule = sessionSchedule;
    m.credentials = auth.describe();
    return m;
}

// The lines of `before` that `after` lacks, then the reverse: "  - was" and
// "  + is", for whoever has to find the difference.
inline std::string differences(const std::string& before, const std::string& after) {
    const auto missing = [](const std::string& from, const std::string& in, const char* mark) {
        std::string out;
        for (size_t at = 0, end; (end = from.find('\n', at)) != std::string::npos; at = end + 1) {
            const std::string line = from.substr(at, end + 1 - at);
            if (in.rfind(line, 0) != 0 && in.find("\n" + line) == std::string::npos)
                out += mark + line;
        }
        return out;
    };
    return missing(before, after, "  - ") + missing(after, before, "  + ");
}

inline std::string hex64(uint64_t v) {
    char b[24];
    std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(v));
    return b;
}

}  // namespace OrderMatcher

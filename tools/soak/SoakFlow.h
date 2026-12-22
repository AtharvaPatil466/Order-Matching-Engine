#pragma once

// What SoakHarness and FailoverHarness share about a run: the credentials and
// configuration the engine starts with, waiting for the clients, and the book
// their reports describe against /book.

#include "SoakClients.h"

namespace soak {

using Participants = std::vector<std::unique_ptr<Participant>>;

inline std::string soakSecret(ParticipantId p) { return "soak-secret-" + std::to_string(p); }
constexpr const char* kDropCopySecret = "soak-dropcopy-secret";

// participants.conf (one credential each and a drop copy) and engine.conf (a
// band for every symbol, a position limit for everyone, the rate limit).
inline void writeVenue(const std::string& dir, const std::vector<ParticipantId>& ids, size_t symbols,
                       Price minPrice, Price maxPrice, long ratePerParticipant) {
    const std::string credentials = dir + "/participants.conf";
    std::ofstream cred(credentials);
    for (const ParticipantId p : ids) cred << "p" << p << ":" << soakSecret(p) << ":" << p << "\n";
    cred << "audit:" << kDropCopySecret << ":*:drop-copy\n";
    ::chmod(credentials.c_str(), 0600);
    std::ofstream conf(dir + "/engine.conf");
    for (size_t s = 0; s < symbols; ++s)
        conf << "instrument." << s << ".min_price = " << minPrice << "\n"
             << "instrument." << s << ".max_price = " << maxPrice << "\n";
    conf << "participants = ";
    for (size_t i = 0; i < ids.size(); ++i) conf << (i ? "," : "") << ids[i];
    conf << "\n";
    for (const ParticipantId p : ids) conf << "participant." << p << ".position_limit = 1000000000\n";
    conf << "rate_limit.default_rate = " << std::max(1000L, 10 * ratePerParticipant) << "\n"
         << "rate_limit.default_burst = 100\n";
}

// Every participant caught up on life `e`.
inline bool waitReady(Shared& sh, const Participants& parts, uint64_t e, double limit) {
    for (const double end = monoSec() + limit; monoSec() < end; sleepSec(0.05)) {
        bool all = true;
        for (auto& p : parts) all = all && p->readyEpoch >= e;
        if (all) return true;
    }
    sh.fail.add("participants_not_caught_up", "life " + std::to_string(e));
    return false;
}

// No participant has a request in flight.
inline bool waitIdle(const Participants& parts, double limit) {
    for (const double end = monoSec() + limit; monoSec() < end; sleepSec(0.02)) {
        bool all = true;
        for (auto& p : parts) all = all && p->idle;
        if (all) return true;
    }
    return false;
}

// ── /book ───────────────────────────────────────────────────────────────────
using Levels = std::vector<std::tuple<Price, Quantity, uint32_t>>;

inline Levels parseSide(const std::string& body, const std::string& side) {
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

// The participants' resting limit orders against /book, every symbol, ten levels a side.
inline std::string bookMismatch(const Participants& parts, size_t symbols, uint16_t adminPort,
                                const std::string& token) {
    std::map<std::tuple<SymbolId, int, Price>, std::pair<Quantity, uint32_t>> model;
    size_t gtd = 0, day = 0;
    for (auto& p : parts) p->restingLevels(model, gtd, day);
    for (size_t s = 0; s < symbols; ++s) {
        int code = 0;
        const std::string body =
            httpGet(adminPort, "/book?symbolId=" + std::to_string(s), token, &code);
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

}  // namespace soak

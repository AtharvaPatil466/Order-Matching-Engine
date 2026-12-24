// AdminControls — the operator's trading controls on the admin port:
// GET /controls says what is halted and who is blocked, POST /controls?X=N
// changes one thing. They are the engine's graduated kill switch
// (GraduatedKillSwitch.h): journaled, so a restart and a promoted standby keep
// them, until they are released here.

#include "AdminServer.h"
#include "StructuredLog.h"

#include <charconv>
#include <iostream>

namespace OrderMatcher {

namespace {

bool whole(std::string_view text, uint64_t& out) {
    const char* const end = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(text.data(), end, out);
    return ec == std::errc{} && ptr == end;
}

template <typename T>
std::string list(const std::vector<T>& ids) {
    std::string out = "[";
    for (const T id : ids) out += (out.size() > 1 ? "," : "") + std::to_string(id);
    return out + "]";
}

}  // namespace

std::string AdminServer::generateControlsResponse() const {
    const GraduatedKillSwitch::PersistentState s = engine_.getKillSwitch().persistentState();
    std::vector<ParticipantId> blocked;
    for (const auto& [participant, fraction] : s.throttles)
        if (fraction <= 0.0) blocked.push_back(participant);
    return std::string("{\"allHalted\":") + (s.globalHalt ? "true" : "false") +
           ",\"haltedSymbols\":" + list(s.haltedSymbols) + ",\"blockedParticipants\":" + list(blocked) + "}";
}

std::string AdminServer::handleControls(const std::string& query, const std::string& from) {
    const auto refuse = [](const char* status, const std::string& why) {
        return httpResponse(status, "{\"error\":\"" + why + "\"}");
    };
    // As POST /promote: --admin-no-auth opens the views, not the venue.
    if (adminToken_.empty())
        return refuse("403 Forbidden", "trading controls need an admin token, and this port runs without one");
    // A replica's journal holds its primary's records and nothing else.
    if (replication_.status && replication_.status().role != ReplicationStatus::Role::Primary)
        return refuse("409 Conflict", "this node is not the primary: ask the primary");
    if (deposedCheck_ && deposedCheck_())
        return refuse("409 Conflict", "this primary was replaced: ask the new one");
    if (!isReady()) return refuse("503 Service Unavailable", "the engine is not ready");
    const auto journalHalted = [this] { return engine_.getJournal() && engine_.getJournal()->halted(); };
    if (journalHalted())
        return refuse("503 Service Unavailable", "the journal is halted: nothing trades until a restart");

    const size_t eq = query.find('=');
    const std::string action = query.substr(0, eq);
    const std::string target = eq == std::string::npos ? "" : query.substr(eq + 1);
    const bool aboutSymbols = action == "halt" || action == "resume";
    if (!aboutSymbols && action != "block" && action != "unblock")
        return refuse("400 Bad Request", "one of ?halt=SYMBOL, ?halt=all, ?resume=SYMBOL, ?resume=all, "
                                         "?block=PARTICIPANT, ?unblock=PARTICIPANT");
    const bool all = aboutSymbols && target == "all";
    uint64_t id = 0;
    if (!all && !whole(target, id)) return refuse("400 Bad Request", action + " needs a whole number");
    if (aboutSymbols && !all && (id > UINT32_MAX || !engine_.getOrderBook(static_cast<SymbolId>(id))))
        return refuse("404 Not Found", "no such symbol");
    if (!aboutSymbols && id >= MatchingEngine::MAX_PARTICIPANTS)
        return refuse("404 Not Found", "no such participant");

    GraduatedKillSwitch& controls = engine_.getKillSwitch();
    if (action == "halt") {
        all ? controls.globalHalt() : controls.haltSymbol(static_cast<SymbolId>(id));
    } else if (action == "resume") {
        all ? controls.releaseGlobalHalt() : controls.unhaltSymbol(static_cast<SymbolId>(id));
    } else if (action == "unblock") {
        controls.clearThrottle(id);
    } else {
        // Refuse its orders first, so none lands behind the sweep.
        controls.throttle(id, 0.0);
        engine_.killSwitch(id);
    }
    const bool stored = engine_.syncJournalForReports();
    obSink().log(obEvent("trading_control", LogSeverity::Warn)
                     .kv("action", action)
                     .kv("target", target)
                     .kv("from", from)
                     .kv("stored", static_cast<long long>(stored)));
    std::cerr << "[Controls] " << action << " " << target << " by " << from
              << (stored ? "" : " (NOT stored: the journal is halted)") << std::endl;
    if (!stored)
        return refuse("503 Service Unavailable", "the journal refused it: nothing trades until a restart, "
                                                 "which will not have it. Ask again then");
    return httpResponse("200 OK", generateControlsResponse());
}

}  // namespace OrderMatcher

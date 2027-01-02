// AdminControls — the operator's trading controls on the admin port:
// GET /controls says what is halted and who is blocked, POST /controls?X=N
// changes one thing. They are the engine's graduated kill switch
// (GraduatedKillSwitch.h): journaled, so a restart and a promoted standby keep
// them, until they are released here.
//
// A change waits for the workers and the disk, and a stuck one must not hold the
// port just when an operator needs it. So each runs on a thread of its own, and
// after stuckWait_ the answer is 202: in force, but not finished. 200 still
// means that it is made and durable.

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

// On the change's own thread. What it refuses, it refuses from its first step on.
bool AdminServer::runControl(ControlChange& change, uint64_t id, const std::string& from) {
    GraduatedKillSwitch& controls = engine_.getKillSwitch();
    const bool all = change.target == "all";
    if (change.action == "halt") {
        all ? controls.globalHalt() : controls.haltSymbol(static_cast<SymbolId>(id));
    } else if (change.action == "resume") {
        all ? controls.releaseGlobalHalt() : controls.unhaltSymbol(static_cast<SymbolId>(id));
    } else if (change.action == "unblock") {
        controls.clearThrottle(id);
    } else {
        // Refuse its orders first, so none lands behind the sweep.
        controls.throttle(id, 0.0);
        // Queued on every worker before any is waited for, so a full ring does
        // not keep the sweep from the workers after it, and a 202 can name who
        // has not swept. killSwitch() sweeps again, and counts what is left.
        if (engine_.isAsync()) {
            (void)engine_.submitKill(id, change.sweepEnds);
            change.sweepQueued.store(true, std::memory_order_release);
        }
        engine_.killSwitch(id);
    }
    const bool stored = engine_.syncJournalForReports();
    obSink().log(obEvent("trading_control", LogSeverity::Warn)
                     .kv("action", change.action)
                     .kv("target", change.target)
                     .kv("from", from)
                     .kv("stored", static_cast<long long>(stored)));
    // One write: another change's thread may print as well.
    std::cerr << "[Controls] " + change.action + " " + change.target + " by " + from +
                     (stored ? "\n" : " (NOT stored: the journal is halted)\n")
              << std::flush;
    return stored;
}

// Every worker until the sweep is queued: none has it yet.
std::string AdminServer::unsweptWorkers(const ControlChange& change) const {
    const bool queued = change.sweepQueued.load(std::memory_order_acquire);
    std::vector<size_t> unswept;
    for (size_t w = 0; w < engine_.workerCount(); ++w)
        if (!queued || w >= change.sweepEnds.size() || change.sweepEnds[w] == 0 ||
            engine_.requestsDone(w) < change.sweepEnds[w])
            unswept.push_back(w);
    return list(unswept);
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

    controlChanges_.remove_if([](const ControlChange& c) {
        return c.stored.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    });
    const std::string name = all ? target : std::to_string(id);
    auto change = controlChanges_.end();   // the last unfinished one about the same
    for (auto it = controlChanges_.begin(); it != controlChanges_.end(); ++it)
        if (it->aboutSymbols == aboutSymbols && it->target == name) change = it;
    const bool found = change != controlChanges_.end();
    // Its sweep may still be to come, and would cancel what the participant sends
    // once it is released.
    if (found && action == "unblock" && change->action == "block")
        return refuse("409 Conflict", "block " + name + " is not finished: unblock it once ?block=" + name +
                                          " answers 200");
    // Asked again, an unfinished change is waited for, not made twice.
    if (!found || change->action != action) {
        change = controlChanges_.emplace(controlChanges_.end());
        change->aboutSymbols = aboutSymbols;
        change->action = action;
        change->target = name;
        // Without a thread to spare, std::async makes it on this one, at get(). By
        // name, not moved in: AdminServer::readBook says why.
        const auto make = [this, &c = *change, id, from] { return runControl(c, id, from); };
        change->stored = std::async(make);
    }
    const bool finished = change->stored.wait_for(stuckWait_) != std::future_status::timeout;
    bool refused = false;
    std::string pending;
    if (finished) {
        refused = !change->stored.get();
        controlChanges_.erase(change);
    } else {
        pending = "{\"pending\":\"" + action + " " + name + "\"" +
                  (action == "block" ? ",\"unsweptWorkers\":" + unsweptWorkers(*change) : "") +
                  ",\"controls\":" + generateControlsResponse() + "}";
        // Read after the workers: once the journal halts they pass a sweep by.
        refused = journalHalted();
    }
    if (refused)
        return refuse("503 Service Unavailable", "the journal refused it: nothing trades until a restart, "
                                                 "which will not have it. Ask again then");
    if (finished) return httpResponse("200 OK", generateControlsResponse());
    std::cerr << "[Controls] " + action + " " + name + " by " + from + " is NOT finished\n" << std::flush;
    return httpResponse("202 Accepted", pending);
}

}  // namespace OrderMatcher

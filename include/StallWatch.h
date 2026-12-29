#pragma once
// What a running engine waits for without an end: a worker inside a request, a
// report-store sync, a checkpoint. Told after a minute without progress and never
// acted on: the rest may still trade, and to stop it is the operator's decision
// (docs/Runbook.md 5, "Something is stuck").

#include "FailureWatch.h"
#include "MatchingEngine.h"
#include "TcpGateway.h"

#include <functional>
#include <string>

namespace OrderMatcher {

// As long as TcpGateway::stop() gives a worker, for the reason there.
constexpr std::chrono::seconds kStallAfter{60};

// Each text names how far the thing has come, so progress starts the minute again.
// `serving`: the workers run and the order port is open.
inline void watchStalls(FailureWatch& watch, const MatchingEngine& engine,
                        const TcpGateway& gateway, size_t workers, std::function<bool()> serving) {
    for (size_t w = 0; w < workers; ++w)
        watch.add(AlertLevel::Critical, "Worker", [&engine, serving, w]() -> std::string {
            if (!serving()) return "";
            const uint64_t done = engine.requestsDone(w);
            if (done >= engine.requestsQueued(w)) return "";
            return "worker " + std::to_string(w) + " has finished nothing since request " +
                   std::to_string(done) + ": no request on its books is answered "
                   "(docs/Runbook.md §5)";
        }, kStallAfter);
    watch.add(AlertLevel::Critical, "ReportStore", [&gateway, serving]() -> std::string {
        const uint64_t sync = serving() ? gateway.reportStoreSyncInProgress() : 0;
        return sync == 0 ? "" : "sync " + std::to_string(sync) + " of the report store has not "
                                "returned: no execution report leaves (docs/Runbook.md §5)";
    }, kStallAfter);
    watch.add(AlertLevel::Critical, "Checkpoint", [&engine, serving]() -> std::string {
        const uint64_t running = serving() ? engine.checkpointInProgress() : 0;
        return running == 0 ? "" : "checkpoint " + std::to_string(running) + " has not finished: the "
                                   "journal grows until it does (docs/Runbook.md §5)";
    }, kStallAfter);
}

}  // namespace OrderMatcher

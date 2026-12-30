#pragma once
// QuorumGate — how a binary holds a node to its commit point (docs/
// HighAvailability.md 5.2, 5.3): nothing leaves for a record no quorum has.
//
// For a node with --peers, in this order:
//   1. engine.setCommitPoint(&commit), before bootJournal(..., follow = true).
//      Standby, TcpGateway::adoptReportStore and checkpoints take it from there;
//      this is the whole of the gating. The order port then refuses to start
//      without a report store.
//   2. showQuorum(admin, gateway, commit), before admin.start().
//   3. exitIfDeposed(commit), in the main loop and before a graceful stop.
// Destroyed in the reverse order: the replication threads first (they call into
// the gateway through CommitPoint::onAdvance), then the gateway, the engine,
// and `commit` last.
//
// Without --peers none of the three is called and nothing changes.

#include "AdminServer.h"
#include "MatchingEngine.h"
#include "ReplicationQuorum.h"
#include "StructuredLog.h"
#include "TcpGateway.h"

#include <cstdint>
#include <cstdlib>
#include <iostream>

namespace OrderMatcher {

// EX_TEMPFAIL: start it again. It comes back as a replica.
inline constexpr int kDeposedExitCode = 75;

// The commit index standing still this long with a record waiting is a lost
// quorum, to whoever asks /readyz. It decides nothing else.
inline constexpr uint64_t kNoQuorumMs = 1000;

// /readyz: 503 "no_quorum" or "deposed". Gauges, 0 while all is well:
//   gatewayRecordsUncommitted   durable here, not yet on a quorum
//   gatewayCommitStalledMs      how long the commit index has stood still with any
//   gatewayAnswersWaiting       requests taken and not yet answered
//   gatewayDeposed              1 from the step-down to the exit
inline void showQuorum(AdminServer& admin, const TcpGateway& gateway, const CommitPoint& commit) {
    admin.setReadyCheck([&]() -> const char* {
        if (commit.deposed()) return "deposed";
        return gateway.commitStalledMs() >= kNoQuorumMs ? "no_quorum" : nullptr;
    });
    admin.setDeposedCheck([&] { return commit.deposed(); });
    admin.addMetric("gatewayRecordsUncommitted", [&] { return gateway.recordsUncommitted(); });
    admin.addMetric("gatewayCommitStalledMs", [&] { return gateway.commitStalledMs(); });
    admin.addMetric("gatewayAnswersWaiting", [&] { return gateway.answersWaiting(); });
    admin.addMetric("gatewayDeposed", [&] { return uint64_t{commit.deposed()}; });
}

// A primary that heard a newer term ends here, at once: no drain, no final
// checkpoint, no answer to what waits, no end of a market-data session. Its
// books may hold records the new primary never had, so nothing of them may be
// written or told; its journal is as good as after a kill -9, which every start
// recovers from. The supervisor starts it again, as a replica.
inline void exitIfDeposed(const CommitPoint& commit) {
    if (!commit.deposed()) return;
    obSink().log(obEvent("deposed_exit", LogSeverity::Error)
                     .kv("committed", (unsigned long long)commit.committed())
                     .kv("exit_code", (long long)kDeposedExitCode));
    std::cerr << "[Replication] DEPOSED: another node is primary in a newer term. This process stops\n"
                 "              now; what it had not acknowledged may be lost. Exit code "
              << kDeposedExitCode << ":\n              start it again and it follows the new primary."
              << std::endl;
    obSink().flush(kLogFlushLimit);
    std::_Exit(kDeposedExitCode);
}

}  // namespace OrderMatcher

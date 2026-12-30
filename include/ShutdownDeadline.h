#pragma once
// The end of a clean stop that nothing else bounds: the last checkpoint, and the
// files closed after it. One disk write that never returns held the process there
// for good. While one of these lives, the process has `limit` to get past it, and
// is then ended as a kill -9 would end it: a checkpoint replaces the journal only
// by its last rename, so the journal still has every acknowledged order.

#include "StructuredLog.h"

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <thread>

namespace OrderMatcher {

// Longer than the minute the report store has within the last checkpoint: that
// one says which of the two disks it is.
constexpr std::chrono::seconds kShutdownLimit{120};

class ShutdownDeadline {
public:
    explicit ShutdownDeadline(std::chrono::milliseconds limit = kShutdownLimit)
        : watch_([this, limit] {
              std::unique_lock<std::mutex> lock(mu_);
              if (cv_.wait_for(lock, limit, [this] { return done_; })) return;
              std::cerr << "[Engine] FATAL: the last checkpoint or what follows it did not finish, most "
                           "likely stuck in a disk write. Exiting;\n"
                           "         the next start replays the journal (docs/Runbook.md §5)." << std::endl;
              obSink().flush(kLogFlushLimit);
              std::_Exit(1);
          }) {}

    ~ShutdownDeadline() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            done_ = true;
        }
        cv_.notify_one();
        watch_.join();
    }

    ShutdownDeadline(const ShutdownDeadline&) = delete;
    ShutdownDeadline& operator=(const ShutdownDeadline&) = delete;

private:
    std::mutex mu_;
    std::condition_variable cv_;
    bool done_{false};
    std::thread watch_;   // last: it uses the others
};

}  // namespace OrderMatcher

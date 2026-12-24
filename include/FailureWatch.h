#pragma once
// Sends an alert when something the engine cannot repair by itself has failed:
// once when it starts, again when it changes, and again only after it cleared.

#include "AlertDispatcher.h"

#include <chrono>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace OrderMatcher {

class FailureWatch {
public:
    using Clock = std::chrono::steady_clock;
    using Probe = std::function<std::string()>;   // what is wrong; "" when nothing is
    using Fire  = std::function<void(AlertLevel, const std::string& source, const std::string& what)>;

    // `after`: how long it must have been so, for what often repairs itself.
    void add(AlertLevel level, std::string source, Probe probe, Clock::duration after = {}) {
        watched_.push_back({level, std::move(source), std::move(probe), after, {}, {}, {}});
    }

    void check(const Fire& fire, Clock::time_point now = Clock::now()) {
        for (auto& w : watched_) {
            std::string what = w.probe();
            if (what != w.seen) {
                w.seen = std::move(what);
                w.since = now;
            }
            if (w.seen.empty()) w.said.clear();
            if (w.seen == w.said || now - w.since < w.after) continue;
            w.said = w.seen;
            fire(w.level, w.source, w.said);
        }
    }

private:
    struct Watched {
        AlertLevel        level;
        std::string       source;
        Probe             probe;
        Clock::duration   after;
        std::string       seen;    // now
        Clock::time_point since;   // when `seen` last changed
        std::string       said;    // the last alert
    };
    std::vector<Watched> watched_;
};

}  // namespace OrderMatcher

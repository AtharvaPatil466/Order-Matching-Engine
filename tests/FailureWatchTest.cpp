// One alert when a failure starts, one when it changes, none while it lasts.
#include "FailureWatch.h"

#include <cassert>
#include <cstdio>

int main() {
    using namespace OrderMatcher;
    using namespace std::chrono_literals;
    std::string disk, link;
    FailureWatch watch;
    watch.add(AlertLevel::Fatal, "Journal", [&] { return disk; });
    watch.add(AlertLevel::Critical, "Replication", [&] { return link; }, 10s);
    std::vector<std::string> sent;
    auto now = FailureWatch::Clock::now();
    const auto after = [&](std::chrono::seconds s) {
        now += s;
        sent.clear();
        watch.check([&](AlertLevel l, const std::string& source, const std::string& what) {
            assert(l == (source == "Journal" ? AlertLevel::Fatal : AlertLevel::Critical));
            sent.push_back(what);
        }, now);
        return sent;
    };
    using Sent = std::vector<std::string>;
    assert(after(0s).empty());
    disk = "halted";
    assert(after(1s) == Sent{"halted"});
    assert(after(1s).empty() && after(3600s).empty());

    link = "b";   // back within the ten seconds: nobody is told
    assert(after(1s).empty() && after(9s).empty());
    link.clear();
    assert(after(1s).empty());
    link = "b";
    assert(after(1s).empty() && after(9s).empty());
    assert(after(1s) == Sent{"b"});
    link = "b, c";   // worse: said again
    assert(after(1s).empty());
    assert(after(10s) == Sent{"b, c"});
    link.clear();
    assert(after(1s).empty());
    link = "b, c";
    assert(after(1s).empty());
    assert(after(10s) == Sent{"b, c"} && "not said again after it had cleared");
    std::puts("FailureWatchTest passed");
}

#pragma once
// A warm standby in the benchmark's own process: a shipper on `primary` and,
// over loopback, a receiver writing and syncing a second journal beside it. It
// shares this machine's CPUs and disk, which a deployed standby does not, so
// what it costs here is an upper bound on what attaching one costs a primary.
// The books are not applied: that work is the standby's, on its own host.
// With OB_BENCH_STANDBY_NO_DISK set it takes the records and writes nothing,
// which leaves the shipper's own cost and takes away the shared disk's.

#include "Journal.h"
#include "ReplicationLink.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <string>
#include <thread>

class BenchStandby {
public:
    BenchStandby(OrderMatcher::Journal& primary, std::function<void()> syncJournal)
        : path_(primary.path() + ".standby"), primary_(primary), sink_(path_),
          shipper_(primary, {"bench", "primary", 0, OrderMatcher::JOURNAL_FORMAT_CURRENT},
                   options(std::move(syncJournal))) {
        std::string err;
        if (!shipper_.start(err)) fail(err);
        OrderMatcher::ReplicationReceiverOptions to;
        to.port = shipper_.boundPort();
        receiver_ = std::make_unique<OrderMatcher::ReplicationReceiver>(
            sink_, OrderMatcher::ReplicationIdentity{"bench", "standby", 0,
                                                     OrderMatcher::JOURNAL_FORMAT_CURRENT}, to);
        if (!receiver_->start(err)) fail(err);
        while (!shipper_.status().connected) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    // Right after the load: how far behind it was, and that it did follow.
    ~BenchStandby() {
        const auto s = shipper_.status();
        while (shipper_.status().ackedIndex < primary_.durableIndex())
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        std::printf("  standby: %llu records behind when the load ended, then caught up at %llu\n",
                    static_cast<unsigned long long>(s.lagRecords),
                    static_cast<unsigned long long>(shipper_.status().ackedIndex));
        receiver_->stop();
        shipper_.stop();
        std::remove(path_.c_str());
    }

private:
    struct Sink : OrderMatcher::ReplicationSink {
        explicit Sink(const std::string& path) : journal((std::remove(path.c_str()), path)) {}
        OrderMatcher::LogPosition last() override { return noDisk ? taken : journal.lastPosition(); }
        uint64_t term() override { return journal.term(); }
        bool append(std::span<const OrderMatcher::JournalEntry> e, std::string& err) override {
            if (!noDisk) return journal.appendReplicated(e, err);
            taken = {e.back().logIndex, e.back().term};
            return true;
        }
        const bool noDisk = std::getenv("OB_BENCH_STANDBY_NO_DISK") != nullptr;
        OrderMatcher::LogPosition taken{};
        OrderMatcher::Journal journal;
    };
    static OrderMatcher::ReplicationShipperOptions options(std::function<void()> sync) {
        OrderMatcher::ReplicationShipperOptions o;
        o.syncJournal = std::move(sync);
        return o;
    }
    [[noreturn]] static void fail(const std::string& err) {
        std::fprintf(stderr, "%s\n", err.c_str());
        std::exit(1);
    }

    std::string path_;
    OrderMatcher::Journal& primary_;
    Sink sink_;
    OrderMatcher::ReplicationShipper shipper_;
    std::unique_ptr<OrderMatcher::ReplicationReceiver> receiver_;
};

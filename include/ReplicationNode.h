#pragma once
// ReplicationNode — what OrderEngine's main keeps about replication besides the
// link itself: who this node is, the configuration its peers must share, and
// a pair's shipper on the primary, or a quorum's node (docs/HighAvailability.md
// §11, phases 1 and 2).

#include "AdminServer.h"   // ReplicationControl
#include "ConfigHash.h"
#include "ConfigValidator.h"
#include "MatchingEngine.h"
#include "ReplicationLink.h"
#include "ReplicationQuorum.h"

#include <atomic>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>

namespace OrderMatcher {

// EX_TEMPFAIL: start it again. It comes back as a replica.
inline constexpr int kRestartExitCode = 75;

class ReplicationNode {
public:
    // Once the books are built: `matching` gets their sizes here.
    void configure(ReplicationSettings settings, MatchingSettings matching, MatchingEngine& engine) {
        settings_ = std::move(settings);
        matching_ = std::move(matching);
        if (const OrderBook* book = engine.getOrderBook(0)) {
            matching_.orderPoolCapacity = book->poolCapacity();
            matching_.volatilityDwellNs = book->getVolatilityAuctionDwellNs();
        }
        if (const Journal* j = engine.getJournal()) format_ = j->formatVersion();
        hash_ = matching_.hash();
        if (!settings_.enabled()) return;
        std::cout << "[Replication] Node " << settings_.nodeId << " of cluster "
                  << settings_.clusterId << ", configuration hash " << hex64(hash_)
                  << ". The other node must have the same; its log lists the same lines:\n";
        const std::string text = matching_.text();
        for (size_t at = 0, end; (end = text.find('\n', at)) != std::string::npos; at = end + 1)
            std::cout << "[Replication]   " << text.substr(at, end - at) << "\n";
    }

    const ReplicationSettings& settings() const { return settings_; }

    // Any thread: a reload changes the hash.
    ReplicationIdentity identity() const {
        return {settings_.clusterId, settings_.nodeId, hash_.load(), format_};
    }

    // A primary's end of the link; does nothing without --replicate-listen.
    // After the journal has its term and before the order port opens, so a
    // standby that is waiting misses no more than it must.
    bool startShipping(MatchingEngine& engine, std::string& err) {
        if (!settings_.ships() || settings_.hasQuorum() || shipper_) return true;
        ReplicationShipperOptions options;
        options.bindAddress = settings_.listenIp;
        options.port = settings_.listenPort;
        options.syncJournal = [&engine] { engine.syncDurableIndex(); };
        auto shipper = std::make_unique<ReplicationShipper>(*engine.getJournal(), identity(),
                                                            std::move(options));
        if (!shipper->start(err)) return false;
        shipper_ = std::move(shipper);
        std::cout << "[Replication] Primary: shipping the journal to a standby on "
                  << settings_.listenIp << ":" << shipper_->boundPort()
                  << ". Asynchronous: an order acknowledged and not yet shipped is lost with this "
                     "node\n";
        return true;
    }
    // A node of a quorum (--peers): takes the primary's records into `sink`, or
    // the others' votes. Once the journal is open, and before the admin port.
    bool joinQuorum(MatchingEngine& engine, ReplicationSink& sink, CommitPoint& commit,
                    const std::string& reportStore, std::string& err) {
        QuorumOptions options;
        options.bindAddress = settings_.listenIp;
        options.port = settings_.listenPort;
        options.peers = settings_.peers;
        options.journalOnly = settings_.journalOnly;
        options.reportStore = reportStore;
        options.restart = [] {
            std::cerr << "[Replication] This node lacked records that the primary has no more, and now has the\n"
                         "              primary's files. This process stops; start it again (exit code "
                      << kRestartExitCode << ")\n              and it goes on from them." << std::endl;
            obSink().flush(kLogFlushLimit);
            std::_Exit(kRestartExitCode);   // nothing in memory may reach the new files
        };
        options.syncJournal = [&engine] { engine.syncDurableIndex(); };
        auto node = std::make_unique<QuorumNode>(*engine.getJournal(), sink, commit, identity(),
                                                 std::move(options));
        if (!node->start(err)) return false;
        quorum_ = std::move(node);
        return true;
    }
    QuorumNode* quorum() const { return quorum_.get(); }

    // After the engine's final checkpoint (ReplicationLink.h).
    void stopShipping() {
        if (shipper_) shipper_->stop();
        if (quorum_) quorum_->stop();
    }
    const ReplicationShipper* shipper() const { return shipper_.get(); }

    // GET /replication and the gauges of a primary, which cannot be promoted.
    ReplicationControl primaryControl(std::string auditPath) {
        return {[this] { return identity(); }, [this] { return shipper_->status(); }, nullptr,
                std::move(auditPath)};
    }

    // May a reload to `next` go ahead? No, with `err` saying what differs, when
    // it changes the hash under an attached standby (or on a standby, `isStandby`):
    // the two would then admit by different rules, and the next handshake would
    // fail during the incident that needs it. Otherwise the rate limit, the one
    // setting a reload applies, is in the hash from here on.
    bool acceptReload(const MatchingSettings& next, bool isStandby, std::string& err) {
        if (!settings_.enabled()) return true;
        MatchingSettings asked = next;
        asked.orderPoolCapacity = matching_.orderPoolCapacity;
        asked.volatilityDwellNs = matching_.volatilityDwellNs;
        if (asked.hash() == hash_) return true;
        MatchingSettings applied = matching_;
        if (asked.rate != 0) {   // a file without a rate leaves the running one
            applied.rate = asked.rate;
            applied.burst = asked.burst;
        }
        const uint64_t before = hash_;
        // Before looking for a standby: one that attaches from here on is held
        // to the new hash.
        // Not on a standby, where a promotion may be creating the shipper on the
        // admin server's thread.
        const auto offer = [&](uint64_t hash) {
            if (shipper_) shipper_->setConfigHash(hash);
            if (quorum_) quorum_->setConfigHash(hash);
        };
        if (!isStandby) offer(applied.hash());
        if (isStandby || (shipper_ && shipper_->status().connected) ||
            (quorum_ && quorum_->status().connected)) {
            if (!isStandby) offer(before);
            err = "configuration hash " + hex64(before) + " would become " + hex64(asked.hash()) +
                  " while " + (isStandby ? "this node is a standby" : "a standby is attached") +
                  ":\n" + differences(matching_.text(), asked.text()) +
                  "  Change both nodes in one maintenance step (docs/Runbook.md §10)";
            return false;
        }
        matching_ = std::move(applied);
        hash_ = matching_.hash();
        return true;
    }

private:
    ReplicationSettings settings_;
    MatchingSettings matching_;
    uint32_t format_{JOURNAL_FORMAT_CURRENT};
    std::atomic<uint64_t> hash_{0};
    std::unique_ptr<ReplicationShipper> shipper_;
    std::unique_ptr<QuorumNode> quorum_;
};

}  // namespace OrderMatcher

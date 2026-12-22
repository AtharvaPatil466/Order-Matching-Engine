// StandbyRefusesLowerTermTest — once a node holds a term, durably, it takes
// nothing from a primary of a lower one (invariant 5): not at the handshake,
// not on a connection that was open when it was promoted, and not after a
// restart. The old primary hears of the newer term.

#include "ReplicationTestNode.h"

using namespace repltest;

int main() {
    const std::string pPath = freshPath("term_p"), sPath = freshPath("term_s");
    Journal old(pPath, Journal::SyncPolicy::Immediate);
    ReplicationShipper shipper(old, node("a"));
    std::string err;
    assert(shipper.start(err));
    addOrder(old, 1);
    {
        JournalSink sink(sPath, 1, &old);
        ReplicationReceiver receiver(sink, node("b"), to(shipper.boundPort()));
        assert(receiver.start(err));
        until([&] { return shipper.status().ackedIndex == 1; });
        assert(!shipper.status().higherTermSeen);

        // Promoted while the connection is up, before its receiver is stopped.
        sink.raiseTerm(2);
        addOrder(old, 2);
        until([&] { return shipper.status().higherTermSeen; });
        until([&] { return !receiver.status().lastRefusal.empty(); });
        const std::string why = receiver.status().lastRefusal;
        assert(why.find("primary 1") != std::string::npos && why.find("standby 2") != std::string::npos);
        assert(sink.lastIndex() == 1 && "a record of the old term was taken after the promotion");
        receiver.stop();
    }
    {   // A restart reads the term back.
        JournalSink sink(sPath, 1, &old);
        assert(sink.term() == 2);
        ReplicationReceiver receiver(sink, node("b"), to(shipper.boundPort()));
        assert(receiver.start(err));
        until([&] { return !receiver.status().lastRefusal.empty(); });
        assert(sink.appends() == 0 && !receiver.status().connected);
        assert(shipper.status().lastRefusal.find("a newer primary was promoted") != std::string::npos);
        receiver.stop();
    }
    assert(logOf(sPath).size() == 1);
    shipper.stop();
    removeJournal(pPath);
    removeJournal(sPath);
    std::puts("StandbyRefusesLowerTermTest passed");
    return 0;
}

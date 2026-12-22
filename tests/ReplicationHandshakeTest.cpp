// ReplicationHandshakeTest — two nodes that differ do not replicate (invariant
// 7): cluster id, configuration hash, journal format, term, or the record at
// the standby's last index. Both ends keep and log a reason that names both
// values, and the standby is handed nothing. A peer that does not speak the
// protocol is dropped without either end stopping. And the frame decoder
// refuses what no encoder writes.

#include "ReplicationTestNode.h"

#include <random>

using namespace repltest;

namespace {

// Three records, the first two of term 1; the primary's node term is `term`.
struct Primary {
    std::string path;
    Journal journal;
    ReplicationShipper shipper;
    explicit Primary(ReplicationIdentity id = node("a"), uint64_t term = 1)
        : path(freshPath("hs_p")), journal(path, Journal::SyncPolicy::Immediate),
          shipper(journal, std::move(id)) {
        addOrder(journal, 1);
        addOrder(journal, 2);
        assert(journal.setTerm(term));
        addOrder(journal, 3);
        std::string err;
        assert(shipper.start(err));
    }
    ~Primary() {
        shipper.stop();
        removeJournal(path);
    }
};

void has(const std::string& text, std::initializer_list<const char*> parts) {
    for (const char* part : parts) {
        if (text.find(part) == std::string::npos) std::printf("'%s' lacks '%s'\n", text.c_str(), part);
        assert(text.find(part) != std::string::npos);
    }
}

// `prepare` fills the standby's journal first. Both ends must refuse, saying
// every one of `parts`, and the sink must be handed nothing.
void refused(Primary& p, ReplicationIdentity standby, uint64_t term,
             const std::function<void(Journal&)>& prepare, std::initializer_list<const char*> parts) {
    const std::string path = freshPath("hs_s");
    {
        Journal j(path, Journal::SyncPolicy::Immediate);
        if (prepare) prepare(j);
    }
    JournalSink sink(path, term);
    ReplicationReceiver receiver(sink, std::move(standby), to(p.shipper.boundPort()));
    std::string err;
    assert(receiver.start(err));
    until([&] { return !receiver.status().lastRefusal.empty(); });
    has(receiver.status().lastRefusal, parts);
    has(p.shipper.status().lastRefusal, parts);
    assert(!receiver.status().connected && !p.shipper.status().connected && sink.appends() == 0);
    receiver.stop();
    removeJournal(path);
    std::printf("  %s\n", p.shipper.status().lastRefusal.c_str());
}

void everyDifference() {
    Primary p;
    auto other = node("b");
    other.clusterId = "venue-prod";
    refused(p, other, 1, nullptr, {"cluster id", "venue-test", "venue-prod"});
    other = node("b");
    other.configHash = 0xBEEF;
    refused(p, other, 1, nullptr, {"configuration hash", "0000000000c0ffee", "000000000000beef"});
    other = node("b");
    other.journalFormat = 3;
    refused(p, other, 1, nullptr, {"journal format", "v4", "v3"});
    refused(p, node("a"), 1, nullptr, {"both ends are node a"});
    refused(p, node("b"), 2, nullptr, {"term", "primary 1", "standby 2", "stop this one"});
    assert(p.shipper.status().higherTermSeen);

    // More records than the primary has.
    refused(p, node("b"), 1, [](Journal& j) { for (int i = 1; i <= 4; ++i) addOrder(j, 9); },
            {"holds records the primary does not", "is 3", "standby's 4"});
    // The same index and term, written by another node: only the content tells.
    refused(p, node("b"), 1, [](Journal& j) { for (int i = 1; i <= 2; ++i) addOrder(j, 9); },
            {"record 2 differs", "primary's digest", "standby's"});

    // A changed configuration counts from the next handshake.
    p.shipper.setConfigHash(0xBEEF);
    refused(p, node("b"), 1, nullptr, {"configuration hash", "primary 000000000000beef",
                                       "standby 0000000000c0ffee"});
}

void termsMustBeEqual() {
    Primary p(node("a"), 5);
    refused(p, node("b"), 4, nullptr, {"term", "primary 5", "standby 4", "copy"});
    // Equal node terms, and a last record of another term.
    refused(p, node("b"), 5, [](Journal& j) {
        assert(j.setTerm(2));
        for (int i = 1; i <= 2; ++i) addOrder(j, 9);
    }, {"record 2 differs", "of term 1", "of term 2"});
    assert(!p.shipper.status().higherTermSeen);
}

// The standby checks too: a primary that lets it in is not believed.
void theStandbyChecksToo() {
    uint16_t port = 0;
    const int listener = listenOn(port);
    const std::string path = freshPath("hs_s2");
    JournalSink sink(path);
    ReplicationReceiver receiver(sink, node("b"), to(port));
    std::string err;
    assert(receiver.start(err));
    auto wrong = node("a");
    wrong.clusterId = "elsewhere";
    {
        RawPeer primary(::accept(listener, nullptr, nullptr));
        assert(primary.receive()->type == repl::FrameType::Hello);
        primary.send(repl::encode(repl::FrameType::Welcome, hello(wrong)));
        const auto answer = primary.receive();
        repl::Refuse r;
        assert(answer && answer->type == repl::FrameType::Refuse && repl::decode(answer->payload, r));
        has(r.reason, {"cluster id", "elsewhere", "venue-test"});
    }
    // A batch that skips a record, one of a term above the stream's, and a
    // record whose CRC is wrong: each refused, none handed over.
    const std::string from = freshPath("hs_from");
    {
        Journal j(from, Journal::SyncPolicy::Immediate);
        for (int i = 1; i <= 3; ++i) addOrder(j, 1);
    }
    const auto records = logOf(from);
    JournalEntry newer = records[0], damaged = records[0];
    newer.term = 2;
    newer.checksum = computeCRC32(&newer, offsetof(JournalEntry, checksum));
    damaged.quantity += 1;
    const std::pair<repl::Batch, const char*> bad[] = {
        {{1, {1, 1}, 3, {records[1]}}, "does not follow the last record"},
        {{1, {0, 0}, 3, {records[1]}}, "is not the next index"},
        {{1, {0, 0}, 3, {newer}}, "above this node's"},
        {{1, {0, 0}, 3, {damaged}}, "fails its CRC"},
        {{2, {0, 0}, 3, {records[0]}}, "the stream changed term"},
    };
    for (const auto& [batch, why] : bad) {
        RawPeer primary(::accept(listener, nullptr, nullptr));
        assert(primary.receive()->type == repl::FrameType::Hello);
        primary.send(repl::encode(repl::FrameType::Welcome, hello(node("a"))));
        primary.send(repl::encode(batch));
        const auto answer = primary.receive();
        repl::Refuse r;
        assert(answer && answer->type == repl::FrameType::Refuse && repl::decode(answer->payload, r));
        has(r.reason, {why});
    }
    assert(sink.appends() == 0);
    receiver.stop();
    ::close(listener);
    removeJournal(path);
    removeJournal(from);
}

// Strangers on the port, then the standby: it is served all the same.
void strangersAreDropped() {
    Primary p;
    {
        RawPeer http(dial(p.shipper.boundPort()));
        const std::string text = "GET / HTTP/1.1\r\nHost: x\r\n\r\n";
        http.send({text.begin(), text.end()});
        assert(!http.receive());
    }
    has(p.shipper.status().lastRefusal, {"does not speak the replication protocol"});
    {
        RawPeer future(dial(p.shipper.boundPort()));
        auto f = repl::encode(repl::FrameType::Hello, hello(node("b")));
        writeU16BE(f.data() + 4, 2);
        repl::sealFrame(f);
        future.send(f);
        assert(!future.receive());
    }
    has(p.shipper.status().lastRefusal, {"protocol version", "here 1", "there 2"});
    {   // an acknowledgement of what was never sent
        RawPeer liar(dial(p.shipper.boundPort()));
        liar.send(repl::encode(repl::FrameType::Hello, hello(node("b"))));
        assert(liar.receive()->type == repl::FrameType::Welcome);
        liar.send(repl::encode(repl::Ack{1, 4}));
        while (liar.receive()) {}
        assert(p.shipper.status().ackedIndex == 0);
    }
    const std::string path = freshPath("hs_s3");
    JournalSink sink(path, 1, &p.journal);
    ReplicationReceiver receiver(sink, node("b"), to(p.shipper.boundPort()));
    std::string err;
    assert(receiver.start(err));
    until([&] { return p.shipper.status().ackedIndex == 3; });
    assert(p.shipper.status().lastRefusal.empty());
    receiver.stop();
    removeJournal(path);
}

void badArguments() {
    Primary p;
    JournalSink sink(freshPath("hs_s4"));
    std::string err;
    auto id = node("b");
    id.nodeId.clear();
    assert(!ReplicationReceiver(sink, id, to(1)).start(err) && err.find("node id") != std::string::npos);
    id = node("b");
    id.clusterId = "two\nlines";
    assert(!ReplicationShipper(p.journal, id).start(err) && err.find("cluster id") != std::string::npos);
    ReplicationShipperOptions taken;
    taken.port = p.shipper.boundPort();
    assert(!ReplicationShipper(p.journal, node("c"), taken).start(err) &&
           err.find("cannot listen on 127.0.0.1") != std::string::npos);
    assert(!p.shipper.start(err) && err.find("already started") != std::string::npos);
    removeJournal(uniqueTempPath("repl_hs_s4.wal"));
}

// The decoder: every encoding survives any split; no single changed byte does.
void decoder() {
    using namespace repl;
    Batch b{7, {4, 6}, 99, std::vector<JournalEntry>(2)};
    b.records[1].orderId = 5;
    const std::vector<std::vector<uint8_t>> frames = {
        encode(FrameType::Hello, hello(node("b"), 3, {8, 2})), encode(Refuse{4, "no\nway"}),
        encode(b), encode(Ack{7, 6})};
    std::vector<uint8_t> all;
    for (const auto& f : frames) all.insert(all.end(), f.begin(), f.end());
    for (size_t chunk = 1; chunk <= all.size(); ++chunk) {
        FrameReader in;
        std::vector<Frame> got;
        Frame f;
        std::string err;
        for (size_t i = 0; i < all.size(); i += chunk) {
            in.feed(all.data() + i, std::min(chunk, all.size() - i));
            while (in.next(f, err) == FrameReader::Next::Ok) got.push_back(f);
        }
        assert(got.size() == 4 && in.buffered() == 0);
        Hello h;
        Refuse r;
        Batch back;
        Ack a;
        assert(decode(got[0].payload, h) && h.nodeId == "b" && h.term == 3 && h.last.index == 8);
        assert(decode(got[1].payload, r) && r.term == 4 && r.reason == "no?way");
        assert(decode(got[2].payload, back) && back.previous.term == 6 && back.records.size() == 2 &&
               back.records[1].orderId == 5 && back.durableIndex == 99);
        assert(decode(got[3].payload, a) && a.term == 7 && a.index == 6);
    }
    for (const auto& frame : frames) {
        for (size_t i = 0; i < frame.size(); ++i) {
            auto changed = frame;
            changed[i] ^= 0x10;
            FrameReader in;
            Frame f;
            std::string err;
            in.feed(changed.data(), changed.size());
            assert(in.next(f, err) != FrameReader::Next::Ok && "a changed byte got through");
        }
    }
    // A length over its type's limit is refused from the header alone.
    auto huge = newFrame(FrameType::Ack, 16);
    writeU32BE(huge.data() + 8, 0xFFFFFFF0u);
    FrameReader in;
    Frame f;
    std::string err;
    in.feed(huge.data(), kFrameHeaderBytes);
    assert(in.next(f, err) == FrameReader::Next::Bad && !err.empty());
    err.clear();
    assert(in.next(f, err) == FrameReader::Next::Bad && !err.empty() && "bad is final, and says why");
    // Well-framed payloads that lie about themselves.
    Batch out;
    std::vector<uint8_t> lie(kBatchFixedBytes + sizeof(JournalEntry));
    writeU32BE(lie.data() + 32, 2);
    assert(!decode(lie, out));
    writeU32BE(lie.data() + 32, 1);
    assert(decode(lie, out));
    lie[kBatchFixedBytes + offsetof(JournalEntry, hidden)] = 2;
    assert(!decode(lie, out) && "a bool that is neither");
}

}  // namespace

int main() {
    decoder();
    everyDifference();
    termsMustBeEqual();
    theStandbyChecksToo();
    strangersAreDropped();
    badArguments();
    std::puts("ReplicationHandshakeTest passed");
    return 0;
}

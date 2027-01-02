#pragma once
// For the quorum's tests: a sink that records what it was told to apply, a link
// between two nodes that a test cuts and stalls, and three nodes on such links.

#include "ReplicationQuorum.h"
#include "ReplicationTestNode.h"

#include <array>
#include <memory>

namespace repltest {

// What Standby does with a quorum, without its books.
struct QuorumSink : ReplicationSink {
    Journal&              journal;
    std::atomic<uint64_t> through{0};   // applied
    explicit QuorumSink(Journal& j) : journal(j) {}
    LogPosition last() override { return journal.lastPosition(); }
    uint64_t term() override { return journal.term(); }
    bool append(std::span<const JournalEntry> e, std::string& err) override {
        return journal.appendReplicated(e, err);
    }
    bool truncateTo(uint64_t index, std::string& err) override {
        assert(index >= through && "a record the book holds was cut");
        return journal.truncateTo(index, err);
    }
    bool commit(uint64_t index, std::string&) override {
        assert(index > through && index <= journal.durableIndex());
        through = index;
        return true;
    }
    bool beginTerm(uint64_t term, std::string& err) override {
        if (!journal.setTerm(term)) return (err = "the journal refused the term"), false;
        journal.logTermStart();
        journal.flush();
        return true;
    }
    bool check(std::string& err) override { return JournalOnlySink(journal).check(err); }
};

// One direction of dialling: `from` dials port(), and reaches `to`'s port. Cut,
// it closes what is open and what comes; stalled, it keeps all of it open and
// moves nothing.
class Link {
public:
    enum class State { Up, Cut, Stalled };
    Link() {
        listen_ = listenOn(port_);
        thread_ = std::thread([this] { run(); });
    }
    ~Link() {
        stop_ = true;
        thread_.join();
        ::close(listen_);
    }
    uint16_t port() const { return port_; }
    void to(uint16_t target) { target_ = target; }
    // Cut once this many more bytes have passed, both ways together.
    void cutAfter(int64_t bytes) { left_ = bytes; }
    bool isCut() const { return state_ == State::Cut; }
    void set(State s) {
        state_ = s;
        const uint64_t seen = turns_;   // what was under way is over
        until([&] { return turns_ >= seen + 2; });
    }

private:
    struct Pair { int a, b; };
    void run() {
        std::vector<Pair> pairs;
        const auto drop = [](const Pair& p) { ::close(p.a); ::close(p.b); };
        while (!stop_) {
            ++turns_;
            const State s = state_;
            if (s == State::Cut) {
                for (const Pair& p : pairs) drop(p);
                pairs.clear();
            }
            std::vector<pollfd> fds{{listen_, POLLIN, 0}};
            if (s == State::Up)
                for (const Pair& p : pairs) {
                    fds.push_back({p.a, POLLIN, 0});
                    fds.push_back({p.b, POLLIN, 0});
                }
            ::poll(fds.data(), static_cast<nfds_t>(fds.size()), 2);
            for (size_t k = pairs.size(); s == State::Up && k-- > 0;) {
                if ((fds[1 + 2 * k].revents && !move(pairs[k].a, pairs[k].b)) ||
                    (fds[2 + 2 * k].revents && !move(pairs[k].b, pairs[k].a))) {
                    drop(pairs[k]);
                    pairs.erase(pairs.begin() + static_cast<std::ptrdiff_t>(k));
                }
            }
            if (fds[0].revents) {
                const int a = ::accept(listen_, nullptr, nullptr);
                const int b = a >= 0 && s != State::Cut && target_ != 0 ? dial(target_) : -1;
                if (a >= 0 && b >= 0) pairs.push_back({a, b});
                else if (a >= 0) ::close(a);
            }
        }
        for (const Pair& p : pairs) drop(p);
    }
    bool move(int from, int to) {
        uint8_t buf[65536];
        const ssize_t n = ::recv(from, buf, sizeof buf, 0);
        if (n > 0 && left_ >= 0 && (left_ -= n) < 0) {
            state_ = State::Cut;
            return false;
        }
        return n > 0 && sendAll(to, buf, static_cast<size_t>(n));
    }

    uint16_t port_{0};
    int listen_{-1};
    std::atomic<uint16_t> target_{0};
    std::atomic<State> state_{State::Up};
    std::atomic<uint64_t> turns_{0};
    std::atomic<int64_t> left_{-1};
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

struct QuorumTestNode {
    std::string                 path;
    std::unique_ptr<Journal>    journal;
    std::unique_ptr<QuorumSink> sink;
    std::unique_ptr<JournalOnlySink> bare;   // the witness's
    std::unique_ptr<CommitPoint> commit;
    std::unique_ptr<QuorumNode> quorum;

    void write(uint64_t firstId, int n) {
        for (int k = 0; k < n; ++k) addOrder(*journal, firstId + static_cast<uint64_t>(k));
        journal->flush();
    }
    uint64_t committed() const { return commit->committed(); }
};

// Nodes "a", "b" and "c".
class Trio {
public:
    explicit Trio(const std::string& name, int witness = -1) : witness_(witness) {
#ifndef _WIN32
        ::signal(SIGPIPE, SIG_IGN);   // the links write to sockets that the other end closed
#endif
        for (int i = 0; i < 3; ++i) {
            nodes_[at(i)].path = freshPath(name + "_" + id(i));
            boot(i);
        }
    }
    ~Trio() {
        for (int i = 0; i < 3; ++i) {
            halt(i);
            removeJournal(nodes_[at(i)].path);
        }
    }

    static std::string id(int i) { return std::string(1, static_cast<char>('a' + i)); }
    QuorumTestNode& operator[](int i) { return nodes_[at(i)]; }

    QuorumOptions options;   // of what boots next
    void boot(int i) {
        QuorumTestNode& n = nodes_[at(i)];
        n.journal = std::make_unique<Journal>(n.path, Journal::SyncPolicy::GroupCommit, 1u << 20);
        assert(!n.journal->recoveryFailed());
        // A sync when write() asks for one: on a slow disk one a record takes minutes.
        n.journal->setMaxCommitDelay(std::chrono::nanoseconds::max());
        n.sink = std::make_unique<QuorumSink>(*n.journal);
        n.bare = std::make_unique<JournalOnlySink>(*n.journal);
        n.commit = std::make_unique<CommitPoint>();
        QuorumOptions o = options;
        o.journalOnly = i == witness_;
        o.minBackoff = std::chrono::milliseconds(1);
        o.maxBackoff = std::chrono::milliseconds(20);
        for (int k = 0; k < 3; ++k)
            if (k != i) o.peers.push_back({id(k), "127.0.0.1", link(i, k).port()});
        n.quorum = std::make_unique<QuorumNode>(*n.journal, o.journalOnly ? static_cast<ReplicationSink&>(*n.bare) : *n.sink, *n.commit, node(id(i).c_str()), o);
        std::string err;
        const bool ok = n.quorum->start(err);
        if (!ok) std::printf("%s: %s\n", id(i).c_str(), err.c_str());
        assert(ok);
        for (int k = 0; k < 3; ++k)
            if (k != i) link(k, i).to(n.quorum->boundPort());
    }
    void halt(int i) {
        QuorumTestNode& n = nodes_[at(i)];
        n.quorum.reset();
        n.commit.reset();
        n.sink.reset();
        n.bare.reset();
        n.journal.reset();
    }
    Link& link(int from, int to) { return links_[at(from)][at(to)]; }
    // Both ways between two nodes, or between one and both others.
    void set(int a, int b, Link::State s) {
        link(a, b).set(s);
        link(b, a).set(s);
    }
    void alone(int a, Link::State s) {
        for (int k = 0; k < 3; ++k)
            if (k != a) set(a, k, s);
    }
    uint64_t promote(int i) {
        uint64_t term = 0;
        std::string err;
        const bool ok = nodes_[at(i)].quorum->requestPromotion(term, err);
        if (!ok) std::printf("promoting %s: %s\n", id(i).c_str(), err.c_str());
        assert(ok);
        return term;
    }
    void settle(int primary) {   // every record everywhere, and known to be committed
        const uint64_t end = nodes_[at(primary)].journal->lastIndex();
        until([&] {
            for (const auto& n : nodes_)
                if (n.committed() < end) return false;
            return true;
        });
    }

private:
    static size_t at(int i) { return static_cast<size_t>(i); }
    std::array<std::array<Link, 3>, 3> links_;
    std::array<QuorumTestNode, 3> nodes_;
    const int witness_;
};

inline void sameLogs(const std::vector<std::string>& paths) {
    const auto first = logOf(paths.front());
    for (const std::string& p : paths) {
        const auto other = logOf(p);
        assert(other.size() == first.size());
        for (size_t k = 0; k < first.size(); ++k) assert(sameRecord(first[k], other[k]));
    }
}

}  // namespace repltest

// VoteDurabilityTest — a vote is on the disk before it is answered. A voter is
// killed before the term file is replaced, after it, and between the vote and
// its answer; restarted, it never votes for another in a term where a candidate
// may hold its vote. Then the same of a node that is asked over a socket.

#include "QuorumCore.h"
#include "QuorumTestNode.h"

#include <dlfcn.h>
#include <sys/wait.h>

using namespace repltest;

namespace {
enum class Kill { No, BeforeRename, AfterRename, BeforeAnswer };
Kill killAt = Kill::No;
}  // namespace

// The rename is where the new term file takes the old one's place.
extern "C" int rename(const char* from, const char* to) {
    static const auto real =
        reinterpret_cast<int (*)(const char*, const char*)>(::dlsym(RTLD_NEXT, "rename"));
    if (killAt == Kill::BeforeRename) ::kill(::getpid(), SIGKILL);
    const int rc = real(from, to);
    if (killAt == Kill::AfterRename) ::kill(::getpid(), SIGKILL);
    return rc;
}

namespace {

constexpr LogPosition kEnd{3, 1};

struct Voter {
    Journal     journal;
    QuorumSink  sink{journal};
    QuorumCore  core;
    std::string err;
    explicit Voter(const std::string& path)
        : journal(path, Journal::SyncPolicy::Immediate),
          core(journal, sink, "a", {"b", "c"}, false, [](const std::string& line) {
              if (killAt == Kill::BeforeAnswer && line.find("\"Vote\"") != std::string::npos)
                  ::kill(::getpid(), SIGKILL);
          }) {
        const bool ok = core.start(err);
        assert(ok);
        (void)ok;
    }
};

void killedAt(Kill where, bool voteIsThere) {
    const std::string path = freshPath("vote");
    {
        Voter v(path);
        for (uint64_t id = 1; id <= kEnd.index; ++id) addOrder(v.journal, id);
    }
    const pid_t child = ::fork();
    assert(child >= 0);
    if (child == 0) {
        Voter v(path);
        killAt = where;
        (void)v.core.vote("b", 5, kEnd, v.err);
        ::_exit(0);   // not killed: the parent says so
    }
    int how = 0;
    assert(::waitpid(child, &how, 0) == child && WIFSIGNALED(how) && WTERMSIG(how) == SIGKILL);

    Voter v(path);
    assert(v.core.term() == (voteIsThere ? 5u : 1u));
    // Killed before the vote was durable, nobody has it, and another may.
    assert(v.core.vote("c", 5, kEnd, v.err) == !voteIsThere);
    assert(v.core.vote("b", 5, kEnd, v.err) == voteIsThere && "b asks again, and it is the same vote");
    assert(v.core.vote("c", 6, kEnd, v.err) && "the next term is a new vote");
    removeJournal(path);
}

// A candidate's term may reach a voter before its request does, in a refusal or
// a handshake. That is not a vote, and must not cost the candidate one; but only
// the process that heard of the term knows that it gave none.
void aTermHeardIsNotAVote() {
    const std::string path = freshPath("vote_heard");
    {
        Voter v(path);
        assert(v.core.hear(5, v.err) && v.core.term() == 5);
        assert(v.core.vote("b", 5, {}, v.err));
        TermStore disk(path + ".term");
        assert(disk.load(v.err) && disk.term() == 5 && disk.votedFor() == "b");
        assert(!v.core.vote("c", 5, {}, v.err) && v.core.vote("b", 5, {}, v.err));
        assert(v.core.hear(6, v.err));
    }
    {
        Voter v(path);
        assert(!v.core.vote("c", 6, {}, v.err) && v.err.find("not known") != std::string::npos);
        assert(v.core.vote("c", 7, {}, v.err));
    }
    removeJournal(path);
}

void answeredOverASocket() {
    Trio t("vote");
    t.alone(0, Link::State::Cut);
    for (const uint64_t term : {4, 7}) {
        RawPeer b(dial(t[0].quorum->boundPort()));
        b.send(repl::encode(repl::FrameType::VoteRequest, hello(node("b"), term, {0, 0})));
        const auto got = b.receive();
        repl::Hello grant;
        assert(got && got->type == repl::FrameType::VoteGrant && repl::decode(got->payload, grant));
        TermStore disk(t[0].path + ".term");
        std::string err;
        assert(disk.load(err) && disk.term() == term && disk.votedFor() == "b");
        assert(grant.term == term && grant.nodeId == "a");

        RawPeer c(dial(t[0].quorum->boundPort()));
        c.send(repl::encode(repl::FrameType::VoteRequest, hello(node("c"), term, {9, term})));
        const auto second = c.receive();
        repl::Refuse no;
        assert(second && second->type == repl::FrameType::Refuse && repl::decode(second->payload, no) &&
               no.reason.find("went to b") != std::string::npos);
    }
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    killedAt(Kill::BeforeRename, false);
    killedAt(Kill::AfterRename, true);
    killedAt(Kill::BeforeAnswer, true);
    std::puts("killed at each step of a vote: ok");
    aTermHeardIsNotAVote();
    std::puts("a term heard is not a vote: ok");
    answeredOverASocket();
    std::puts("VoteDurabilityTest passed");
    return 0;
}

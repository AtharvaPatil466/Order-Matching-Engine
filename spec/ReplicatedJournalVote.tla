------------------------- MODULE ReplicatedJournalVote -------------------------
\* The vote of ReplicatedJournal.tla in the steps the engine takes it in
\* (src/QuorumCore.cpp). There Elect(c) is one atomic step: a quorum moves to
\* the new term and c is its primary. Here, as in the code:
\*   * Campaign(c): c moves to the next term, votes for itself and asks, with
\*     the last index and term its journal had then. Nothing is taken back if
\*     nobody answers: c stays a replica of that term.
\*   * Grant(v, q): a node answers a request, at any time, any number of times
\*     (requests and grants are never lost from the sets, so every delay and
\*     repeat is covered). It votes if the request's term is newer than its own,
\*     or is its own term and it has voted for the same candidate in it, or
\*     knows that it has voted for nobody in it; and only for a journal at least
\*     as up to date as the durable part of its own. Term and vote are durable
\*     in one write. That it voted for nobody is known only to the process that
\*     learned of the term: after a restart it is "unknown", and no vote is given.
\*   * Hear(n, t): a node learns of a newer term without voting in it (from a
\*     refusal, a handshake, a request it does not grant). A primary steps down.
\*   * Win(c): c counts a quorum of grants of its present term.
\*   * A node in Witnesses keeps the journal and no books. It votes, and may be
\*     elected under the same rule, to hand its records to an engine: it writes
\*     the one record that starts its term, never a client's, ships and commits
\*     like any primary, and gives way to any later term.
\* Everything else is ReplicatedJournal's, without Elect. A node that steps down
\* restarts in the same step, as there; the engine's stops acting at once and
\* restarts later, which is only a node that does nothing for a while.
\*
\* NON-VACUITY. VBUG, one broken cfg each:
\*   "vote_twice"      a voter answers any candidate of the term it is in
\*                     -> OnePrimaryPerTerm
\*   "vote_forgotten"  the vote is not durable with the term: a restarted voter
\*                     takes it that it voted for nobody, and votes again
\*                     -> OnePrimaryPerTerm
\*   "vote_any_log"    a voter does not compare journals -> AckedSurvives
\*   "late_votes"      a candidate counts grants of its earlier terms too
\*                     -> AckedSurvives
\*   "witness_trades"  a witness that leads writes records like an engine
\*                     -> WitnessNeverTrades
\* and two cfgs whose invariant must fail: ReplicatedJournalVoteWitness.cfg
\* (something is acked by a primary that a vote made) and
\* ReplicatedJournalVoteHandoverReached.cfg (a record acked by one engine is
\* passed on in a witness's term, and another engine leads with it).

EXTENDS ReplicatedJournal

CONSTANTS VBUG,
          Witnesses   \* nodes that keep the journal only
ASSUME VBUG \in {"none", "vote_twice", "vote_forgotten", "vote_any_log", "late_votes", "witness_trades"}
ASSUME Witnesses \subseteq Nodes /\ First \notin Witnesses

\* Perms where there is a witness: it is not interchangeable with an engine.
VPerms == Permutations(Nodes \ Witnesses)

VARIABLES
    voted,      \* durable but for "nobody": whom each node voted for in its term
    cand,       \* volatile: the node is waiting for votes of its term
    requests,   \* history: [c, t, lt, len]: c asked for votes in t
    grants      \* history: [v, c, t]: v voted for c in t

voteVars == <<voted, cand, requests, grants>>

VInit ==
    /\ Init
    /\ voted = [n \in Nodes |-> "unknown"]
    /\ cand = [n \in Nodes |-> FALSE]
    /\ requests = {}
    /\ grants = {}

\* n moves to term t: a replica of it, or a primary that stops being one.
MovesTo(n, t) ==
    /\ term'   = [term   EXCEPT ![n] = t]
    /\ role'   = [role   EXCEPT ![n] = "Replica"]
    /\ synced' = [synced EXCEPT ![n] = 0]
    /\ commit' = [commit EXCEPT ![n] = IF role[n] = "Primary" THEN 0 ELSE @]
    /\ book'   = [book   EXCEPT ![n] = IF role[n] = "Primary" THEN <<>> ELSE @]
    /\ UNCHANGED <<log, durable, ackSent, acked, ackers, elected, late, lateAcked, cut>>

Campaign(c) ==
    /\ role[c] = "Replica"
    /\ term[c] < MaxTerm
    /\ durable[c] = Len(log[c])
    /\ MovesTo(c, term[c] + 1)
    /\ voted' = [voted EXCEPT ![c] = c]
    /\ cand' = [cand EXCEPT ![c] = TRUE]
    /\ requests' = requests \cup {[c |-> c, t |-> term[c] + 1,
                                   lt |-> LastTerm(log[c]), len |-> Len(log[c])]}
    /\ UNCHANGED grants

MayVote(v, q) ==
    \/ term[v] < q.t
    \/ /\ term[v] = q.t
       /\ \/ voted[v] = q.c
          \/ voted[v] = "nobody"
          \/ VBUG = "vote_twice"

AsUpToDate(q, l) ==
    \/ VBUG = "vote_any_log"
    \/ q.lt > LastTerm(l)
    \/ q.lt = LastTerm(l) /\ q.len >= Len(l)

Grant(v, q) ==
    /\ v # q.c
    /\ MayVote(v, q)
    /\ AsUpToDate(q, SubSeq(log[v], 1, durable[v]))
    /\ IF term[v] < q.t THEN MovesTo(v, q.t) /\ cand' = [cand EXCEPT ![v] = FALSE]
                        ELSE UNCHANGED vars /\ UNCHANGED cand
    /\ voted' = [voted EXCEPT ![v] = q.c]
    /\ grants' = grants \cup {[v |-> v, c |-> q.c, t |-> q.t]}
    /\ UNCHANGED requests

Hear(n, t) ==
    /\ term[n] < t
    /\ MovesTo(n, t)
    /\ voted' = [voted EXCEPT ![n] = "nobody"]
    /\ cand' = [cand EXCEPT ![n] = FALSE]
    /\ UNCHANGED <<requests, grants>>

Votes(c) == {c} \cup {v \in Nodes : \E g \in grants :
                         g.v = v /\ g.c = c /\ (g.t = term[c] \/ VBUG = "late_votes")}

Win(c) ==
    /\ cand[c]
    /\ Votes(c) \in Quorums
    /\ role' = [role EXCEPT ![c] = "Primary"]
    /\ book' = [book EXCEPT ![c] = log[c]]
    /\ elected' = Max(elected, term[c])
    /\ cand' = [cand EXCEPT ![c] = FALSE]
    /\ UNCHANGED <<term, log, durable, synced, commit, ackSent, acked, ackers, late,
                   lateAcked, cut, voted, requests, grants>>

\* A term learned from an append: the node has voted for nobody in it.
VShip(p, r, k) ==
    /\ Ship(p, r, k)
    /\ voted' = [n \in Nodes |-> IF term'[n] # term[n] THEN "nobody" ELSE voted[n]]
    /\ cand' = [n \in Nodes |-> cand[n] /\ term'[n] = term[n]]
    /\ UNCHANGED <<requests, grants>>

VRestart(n) ==
    /\ Restart(n)
    /\ cand' = [cand EXCEPT ![n] = FALSE]
    /\ voted' = IF VBUG = "vote_forgotten" THEN [voted EXCEPT ![n] = "nobody"]
                 ELSE [voted EXCEPT ![n] = IF @ = "nobody" THEN "unknown" ELSE @]
    /\ UNCHANGED <<requests, grants>>

\* The first record of a term is its TermStart; a witness writes no other.
VWrite(n) ==
    /\ n \in Witnesses /\ VBUG # "witness_trades" => LastTerm(log[n]) # term[n]
    /\ Write(n)

VNext ==
    \/ \E n \in Nodes : (VWrite(n) \/ Sync(n) \/ Commit(n) \/ Apply(n)) /\ UNCHANGED voteVars
    \/ \E n \in Nodes : Campaign(n) \/ Win(n) \/ VRestart(n)
    \/ \E n \in Nodes, q \in requests : Grant(n, q) \/ Hear(n, q.t)
    \/ \E p, r \in Nodes : \E k \in 1..MaxLen : VShip(p, r, k)

VSpec == VInit /\ [][VNext]_<<vars, voteVars>>

\* What two nodes know to be committed is the same, and each still has it: a cut
\* never goes below a commit index.
CommittedAgrees ==
    \A m, n \in Nodes :
        LET i == Min(commit[m], commit[n])
        IN /\ commit[n] <= Len(log[n])
           /\ SubSeq(log[m], 1, i) = SubSeq(log[n], 1, i)

\* No journal holds more than the start of a witness's term by that witness.
WitnessNeverTrades ==
    \A n \in Nodes, w \in Witnesses, t \in 1..MaxTerm :
        Cardinality({i \in 1..Len(log[n]) : log[n][i] = [t |-> t, w |-> w]}) <= 1

\* Must FAIL: the handover is reached. An engine leads with a record that
\* another engine released and one that a witness did, and wrote neither.
NoHandover ==
    ~ \E n \in Nodes \ Witnesses, a, b \in acked :
        /\ role[n] = "Primary"
        /\ a.i < b.i /\ b.i <= Len(log[n])
        /\ a.e.w \notin Witnesses \cup {n} /\ b.e.w \in Witnesses
\* Enough of the behaviours to reach it: no late writes, no cuts, two promotions.
OnTheWay == late = {} /\ ~cut /\ Cardinality(requests) <= 2
=============================================================================

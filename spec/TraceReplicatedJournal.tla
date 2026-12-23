----------------------- MODULE TraceReplicatedJournal -----------------------
\* Trace validation for the replicated journal: is what three real nodes did a
\* behaviour of ReplicatedJournalVote.tla (so of ReplicatedJournal.tla with the
\* vote in the engine's steps)?
\*
\* Each node writes the steps it takes to the file OB_REPLICATION_TRACE names.
\* spec/replication_trace.py puts the nodes' files in one order, turns each line
\* into the steps below, and writes them as module ReplicationTraceData. A step
\* here fires only as the named action with the logged arguments, or, for the
\* lines that only report something, only if the spec's state says the same. If
\* the spec cannot take the step the code took, TLC stops: "Deadlock reached".
\*
\* A run has far more records than TLC wants in a state, so it comes in WINDOWS
\* of a few dozen steps. In one window an entry stands for all the records
\* between two indexes the window mentions; they are of one term. Each window
\* starts in a given state and must END in its given last state, which is the
\* next window's first: so the windows together are one behaviour, and none of
\* the given states is taken on trust.

EXTENDS ReplicatedJournalVote, ReplicationTraceData

VARIABLES w, i     \* which window, and its next step

\* TLC would work Windows out again at every use, which is quadratic.
ASSUME TLCSet(1, Windows)
Given == TLCGet(1)
Win0 == Given[w].first
Last == Given[w].last
St   == Given[w].steps[i]
More == i <= Len(Given[w].steps)

TInit ==
    /\ w \in 1..Len(Given)
    /\ i = 1
    /\ term = Win0.term /\ role = Win0.role /\ log = Win0.log
    /\ durable = Win0.durable /\ synced = Win0.synced /\ commit = Win0.commit
    /\ book = [n \in Nodes |-> SubSeq(Win0.log[n], 1, Win0.applied[n])]
    /\ ackSent = [n \in Nodes |-> [t \in Terms |-> IF t \in DOMAIN Win0.ack[n]
                                                    THEN Win0.ack[n][t] ELSE 0]]
    /\ voted = Win0.voted /\ cand = Win0.cand
    /\ requests = Win0.requests /\ grants = Win0.grants
    /\ elected = Win0.elected
    \* histories, for the invariants: they begin again with each window
    /\ acked = {} /\ ackers = {} /\ late = {} /\ lateAcked = FALSE /\ cut = FALSE

\* The spec's state is the one the next window starts in.
Arrived ==
    /\ term = Last.term /\ role = Last.role /\ log = Last.log
    /\ durable = Last.durable /\ synced = Last.synced /\ commit = Last.commit
    /\ \A n \in Nodes : /\ book[n] = SubSeq(Last.log[n], 1, Last.applied[n])
                        /\ \A t \in DOMAIN Last.ack[n] : ackSent[n][t] = Last.ack[n][t]
    /\ voted = Last.voted /\ cand = Last.cand
    /\ Last.requests \subseteq requests /\ Last.grants \subseteq grants
    /\ elected = Last.elected

Plain(A) == A /\ UNCHANGED voteVars
Loses(n) ==
    /\ term'    = [term    EXCEPT ![n] = 1]
    /\ role'    = [role    EXCEPT ![n] = "Replica"]
    /\ log'     = [log     EXCEPT ![n] = <<>>]
    /\ durable' = [durable EXCEPT ![n] = 0]
    /\ synced'  = [synced  EXCEPT ![n] = 0]
    /\ commit'  = [commit  EXCEPT ![n] = 0]
    /\ book'    = [book    EXCEPT ![n] = <<>>]
    /\ voted'   = [voted   EXCEPT ![n] = "unknown"]
    /\ cand'    = [cand    EXCEPT ![n] = FALSE]
    /\ UNCHANGED <<ackSent, acked, ackers, elected, late, lateAcked, cut, requests, grants>>
Holds(P) == P /\ UNCHANGED <<vars, voteVars>>

Step ==
    \* what a node did
    \/ St[1] = "write"    /\ Plain(VWrite(St[2]))
    \/ St[1] = "sync"     /\ Plain(Sync(St[2]))
    \/ St[1] = "commit"   /\ Plain(CommitTo(St[2], St[3]))
    \/ St[1] = "apply"    /\ Plain(Apply(St[2]))
    \/ St[1] = "ship"     /\ VShip(St[2], St[3], St[4])
    \/ St[1] = "campaign" /\ Campaign(St[2])
                          /\ [c |-> St[2], t |-> St[3], lt |-> St[4], len |-> St[5]] \in requests'
    \/ St[1] = "grant"    /\ \E q \in requests : q.c = St[3] /\ q.t = St[4] /\ Grant(St[2], q)
    \/ St[1] = "hear"     /\ (\E q \in requests : q.t = St[3]) /\ Hear(St[2], St[3])
    \/ St[1] = "win"      /\ Win(St[2]) /\ term[St[2]] = St[3] /\ St[4] \subseteq Votes(St[2])
    \/ St[1] = "restart"  /\ VRestart(St[2])
    \* Not a step of this spec: an empty disk (ReplicatedJournalReplace.tla). That
    \* it then gives no vote it must not is the invariants' to show.
    \/ St[1] = "lose"     /\ Loses(St[2])
    \* what a node said
    \/ St[1] = "length"   /\ Holds(Len(log[St[2]]) = St[3] /\ durable[St[2]] = St[3])
    \/ St[1] = "same"     /\ Holds(/\ Len(log[St[2]]) >= St[4] /\ Len(log[St[3]]) >= St[4]
                                   /\ log[St[2]][St[4]].t = log[St[3]][St[4]].t)
    \/ St[1] = "lacks"    /\ Holds(/\ role[St[2]] = "Primary" /\ log[St[2]][St[4]].t = St[5]
                                   /\ IF Len(log[St[3]]) < St[4] THEN TRUE
                                      ELSE log[St[3]][St[4]].t # St[5])
    \/ St[1] = "acked"    /\ Holds(ackSent[St[2]][term[St[2]]] >= St[3])
    \/ St[1] = "known"    /\ Holds(commit[St[2]] >= St[3])
    \/ St[1] = "term"     /\ Holds(term[St[2]] = St[3])

TNext ==
    \/ More /\ Step /\ i' = i + 1 /\ UNCHANGED w
    \/ ~More /\ Arrived /\ UNCHANGED <<vars, voteVars, w, i>>

TSpec == TInit /\ [][TNext]_<<vars, voteVars, w, i>>
=============================================================================

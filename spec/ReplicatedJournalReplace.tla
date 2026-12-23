------------------------ MODULE ReplicatedJournalReplace ------------------------
\* A voting node that lost its disk and comes back empty under the same node id
\* (docs/HighAvailability.md 5.6). It has forgotten what it acknowledged and whom
\* it voted for. The rule, in the engine's steps (src/QuorumCore.cpp):
\*   * Lose(n): the disk goes. The node starts empty and is `blank`, durably.
\*   * Ask(n, o): a blank node asks EVERY other node for its term, and moves to
\*     the highest. One that is itself blank gives no answer. Every quorum the
\*     lost node was part of has another member, and that one still knows the
\*     term. Until all have answered it takes no records and acknowledges none.
\*   * Meet(n, p): then, following the primary of its term, it notes how far that
\*     primary's journal went. Every record that was acknowledged with the lost
\*     disk's help is in it.
\*   * Cure(n): it has that much on its new disk, and is a voter again. Until
\*     then it votes for nobody and does not stand.
\*   * CureNew(n): or every other node, blank or not, said that it has no record.
\*     Then none was acknowledged with the lost disk's help. A new cluster starts
\*     so, with every node blank, and one may stand before the last has asked.
\* A term it hears of while blank may be one it voted in, so its vote is
\* "unknown", never "nobody". A question or an answer still under way when the
\* disk went belonged to a connection of the dead process, and is gone.
\*
\* The rule needs one thing of the primary that ReplicatedJournal.tla does not ask:
\* it ships only what is durable on its own disk (QuorumCore::shippable). Shipping
\* earlier, it could count the lost disk's answer for a record above the goal.
\*
\* NON-VACUITY. RBUG, one broken cfg each:
\*   "blank_votes"  a blank node votes like any other    -> AckedSurvives
\*   "asks_one"     one answer is enough to follow       -> AckedSurvives
\*   "no_goal"      it votes as soon as all have answered -> AckedSurvives
\*   "one_empty"    one empty node makes the cluster new  -> AckedSurvives
\* and two whose invariants must fail: ReplicatedJournalReplaceReached.cfg (a
\* replaced node's vote elects a primary that has what the lost disk had
\* acknowledged) and ...ReplaceNew.cfg (a new cluster acknowledges something).

EXTENDS ReplicatedJournalVote

CONSTANTS RBUG, MaxLosses
ASSUME RBUG \in {"none", "blank_votes", "asks_one", "no_goal", "one_empty"}

VARIABLES
    blank,      \* durable: the node has not made up for its lost disk
    heard,      \* volatile: heard[n]: the nodes that told blank n their terms
    bare,       \* volatile: bare[n]: the nodes that told blank n they have no record
    goal,       \* volatile: 0, or how far blank n must have the primary's journal, plus 1
    losses,     \* history: how many disks were lost
    helped      \* history: a node that was replaced voted for the primary it follows

repVars == <<blank, heard, bare, goal, losses, helped>>

RInit ==
    /\ VInit
    /\ blank = [n \in Nodes |-> FALSE]
    /\ heard = [n \in Nodes |-> {}]
    /\ bare = [n \in Nodes |-> {}]
    /\ goal = [n \in Nodes |-> 0]
    /\ losses = 0
    /\ helped = FALSE

\* Instead of a first primary (Init), all nodes start with an empty disk.
Fresh ==
    /\ requests = {} /\ losses = 0
    /\ \A n \in Nodes : term[n] = 1 /\ log[n] = <<>> /\ voted[n] = "unknown" /\ ~blank[n]
    /\ role' = [n \in Nodes |-> "Replica"]
    /\ blank' = [n \in Nodes |-> TRUE]
    /\ UNCHANGED <<term, log, durable, synced, commit, book, ackSent, acked, ackers, elected, late, lateAcked, cut>>
    /\ UNCHANGED <<voteVars, heard, bare, goal, losses, helped>>

Lose(n) ==
    /\ losses < MaxLosses
    /\ losses' = losses + 1
    /\ term'    = [term    EXCEPT ![n] = 1]
    /\ role'    = [role    EXCEPT ![n] = "Replica"]
    /\ log'     = [log     EXCEPT ![n] = <<>>]
    /\ durable' = [durable EXCEPT ![n] = 0]
    /\ synced'  = [synced  EXCEPT ![n] = 0]
    /\ commit'  = [commit  EXCEPT ![n] = 0]
    /\ book'    = [book    EXCEPT ![n] = <<>>]
    /\ voted'   = [voted   EXCEPT ![n] = "unknown"]
    /\ cand'    = [cand    EXCEPT ![n] = FALSE]
    /\ requests' = {q \in requests : q.c # n}
    /\ grants'   = {g \in grants : g.c # n}
    /\ blank'   = [blank   EXCEPT ![n] = TRUE]
    /\ heard'   = [heard   EXCEPT ![n] = {}]
    /\ bare'    = [bare    EXCEPT ![n] = {}]
    /\ goal'    = [goal    EXCEPT ![n] = 0]
    \* ackSent stays: a primary remembers what the lost disk acknowledged
    /\ UNCHANGED <<ackSent, acked, ackers, elected, late, lateAcked, cut, helped>>

HeardAll(n) == IF RBUG = "asks_one" THEN heard[n] # {} ELSE heard[n] = Nodes \ {n}

\* A term that a blank node learns of: it may have voted in it.
Forgets(n) == voted' = [voted EXCEPT ![n] = "unknown"]

Ask(n, o) ==
    /\ blank[n] /\ o # n
    /\ o \notin heard[n]
    /\ heard' = [heard EXCEPT ![n] = IF blank[o] THEN @ ELSE @ \cup {o}]
    /\ bare' = [bare EXCEPT ![n] = IF durable[o] = 0 THEN @ \cup {o} ELSE @ \ {o}]
    /\ IF term[o] > term[n]
       THEN MovesTo(n, term[o]) /\ Forgets(n) /\ goal' = [goal EXCEPT ![n] = 0]
       ELSE UNCHANGED vars /\ UNCHANGED <<voted, goal>>
    /\ UNCHANGED <<cand, requests, grants, blank, losses, helped>>

Meet(n, p) ==
    /\ blank[n] /\ HeardAll(n) /\ goal[n] = 0
    /\ role[p] = "Primary" /\ term[p] = term[n]
    /\ goal' = [goal EXCEPT ![n] = durable[p] + 1]
    /\ UNCHANGED <<vars, voteVars, blank, heard, bare, losses, helped>>

Cure(n) ==
    /\ blank[n] /\ HeardAll(n)
    /\ IF RBUG = "no_goal" THEN TRUE
       ELSE goal[n] # 0 /\ Min(durable[n], synced[n]) >= goal[n] - 1
    /\ blank' = [blank EXCEPT ![n] = FALSE]
    /\ heard' = [heard EXCEPT ![n] = {}]
    /\ bare' = [bare EXCEPT ![n] = {}]
    /\ goal' = [goal EXCEPT ![n] = 0]
    /\ UNCHANGED <<vars, voteVars, losses, helped>>

CureNew(n) ==
    /\ blank[n]
    /\ IF RBUG = "one_empty" THEN bare[n] # {} ELSE bare[n] = Nodes \ {n}
    /\ blank' = [blank EXCEPT ![n] = FALSE]
    /\ heard' = [heard EXCEPT ![n] = {}]
    /\ bare' = [bare EXCEPT ![n] = {}]
    /\ goal' = [goal EXCEPT ![n] = 0]
    /\ voted' = [voted EXCEPT ![n] = IF term[n] = 1 THEN "nobody" ELSE @]
    /\ UNCHANGED <<vars, cand, requests, grants, losses, helped>>

MayStand(n) == ~blank[n] \/ RBUG = "blank_votes"

RShip(p, r, k) ==
    /\ blank[r] => HeardAll(r)
    /\ k <= durable[p] \/ term[r] > term[p]
    /\ Ship(p, r, k)
    /\ voted' = [n \in Nodes |-> IF term'[n] = term[n] THEN voted[n]
                                 ELSE IF blank[n] THEN "unknown" ELSE "nobody"]
    /\ cand' = [n \in Nodes |-> cand[n] /\ term'[n] = term[n]]
    /\ goal' = [n \in Nodes |-> IF term'[n] = term[n] THEN goal[n] ELSE 0]
    /\ UNCHANGED <<requests, grants, blank, heard, bare, losses, helped>>

RHear(n, t) ==
    /\ Hear(n, t) /\ ~blank[n]   \* a blank node hears by asking, or from a primary
    /\ UNCHANGED repVars

RNext ==
    \/ \E n \in Nodes : (VWrite(n) \/ Sync(n) \/ Commit(n) \/ Apply(n)) /\ UNCHANGED <<voteVars, repVars>>
    \/ \E n \in Nodes : MayStand(n) /\ Campaign(n) /\ UNCHANGED repVars
    \/ \E n \in Nodes : Win(n) /\ helped' = (helped \/ (losses > 0 /\ (\E a \in acked : a.t < term[n])))
                               /\ UNCHANGED <<blank, heard, bare, goal, losses>>
    \/ \E n \in Nodes : VRestart(n) /\ heard' = [heard EXCEPT ![n] = {}] /\ bare' = [bare EXCEPT ![n] = {}]
                        /\ goal' = [goal EXCEPT ![n] = 0] /\ UNCHANGED <<blank, losses, helped>>
    \/ \E n \in Nodes, q \in requests : \/ MayStand(n) /\ Grant(n, q) /\ UNCHANGED repVars
                                        \/ RHear(n, q.t)
    \/ \E p, r \in Nodes : \E k \in 1..MaxLen : RShip(p, r, k)
    \/ \E n \in Nodes : Lose(n) \/ Cure(n) \/ CureNew(n)
    \/ Fresh
    \/ \E n, o \in Nodes : Ask(n, o) \/ Meet(n, o)

RSpec == RInit /\ [][RNext]_<<vars, voteVars, repVars>>

\* AckedOnQuorum cannot hold while a disk is gone. This does, always: a node that
\* counts as a voter and is not of a term before the ack's has the record, on
\* enough nodes that no quorum of voters is without it.
AckedOnVoters ==
    \A a \in acked : \A Q \in Quorums : \/ \E q \in Q : blank[q]
                                        \/ \E q \in Q : /\ durable[q] >= a.i
                                                        /\ log[q][a.i] = a.e

\* Must FAIL: an election after a loss is reached, with something acked before it.
NoElectionAfterLoss == ~helped
\* Must FAIL: a new cluster, no disk lost, goes to work. (Nobody can stand while
\* all are blank, and term 1 has no primary here: VInit.)
NewNeverActs == ~(losses = 0 /\ acked # {} /\ \E n \in Nodes : blank[n])
=============================================================================

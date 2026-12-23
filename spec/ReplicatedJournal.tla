--------------------------- MODULE ReplicatedJournal ---------------------------
\* The replicated journal recommended in docs/HighAvailability.md: a term-fenced
\* quorum log (the safety core of Raft and Viewstamped Replication) under the
\* engine's journal-first rule. No engine code implements it yet; this models
\* the design, so the implementation can be held to it (HighAvailability.md
\* section 11 lists the tests each phase adds).
\*
\* WHAT IS MODELLED
\*   * Nodes, each with a journal (log), a durable prefix of it (durable), a
\*     durable term (term), and volatile state a crash loses: its role, how
\*     far its log is known to match the primary's (synced), how far it knows
\*     the log is committed (commit), and the book it has applied (book).
\*   * A primary writes an entry and applies it to its book at once (journal
\*     first: the record is written, then the book changes) but releases
\*     nothing for it (no ack, no report, no market data) until the entry is
\*     committed: durable on the primary and acknowledged durable by enough
\*     replicas to make a quorum, in the primary's own term.
\*   * Sync makes a node's whole log durable (group commit: several writes,
\*     one sync). A crash (Restart) keeps the durable prefix and the term and
\*     loses everything else; a primary that is deposed is restarted too, so
\*     no book ever holds an entry that was later cut.
\*   * Ship(p, r, k): primary p sends r the entry at index k with the term of
\*     the entry before it, and r takes it if r's term is not newer and its log
\*     has that previous entry. A primary may send any index of its own log at
\*     any time, which covers a message from its current term that was delayed
\*     or repeated. A replica in a newer term refuses, and the sender learns the
\*     newer term and steps down: that is the fence. Delivery is the sending
\*     step itself; a message delayed past its sender's change of term is not
\*     modelled (HighAvailability.md section 10 says why that is safe to omit).
\*   * A replica acknowledges the highest index that is both durable and known
\*     to match its primary (ackSent, by term); a primary counts any
\*     acknowledgement of its own term, whenever it arrives.
\*   * Elect(c): a promotion. Who asks for it (an operator, an arbiter, a timer)
\*     is not modelled and not trusted: any node may be promoted at any moment,
\*     while the old primary is alive, slow or partitioned. It needs a quorum
\*     whose members durably move to the new term, and whose logs are no more
\*     up to date than c's. The vote is one atomic step (each voter's term rises
\*     strictly, so nobody votes twice in a term).
\*   * A replica applies only entries it knows are committed (Apply).
\*
\* NOT MODELLED: the content of entries (the book is the sequence of entries
\* applied), checkpoints and snapshots (a snapshot is a committed prefix), the
\* report store and market data (derived from committed entries; section 6),
\* membership change, liveness.
\*
\* NON-VACUITY. CONSTANT BUG puts back one finding of the audit of the deleted
\* replication (commit 02f5ebf); each broken cfg must fail on the property
\* named (.github/workflows/tla.yml checks the name):
\*   "no_fencing"         REPL-1: a replica takes appends whatever their term
\*                        -> DeposedCannotAck
\*   "keeps_old_stream"   REPL-2: a promoted node still takes the old
\*                        primary's appends -> AckedSurvives
\*   "ack_before_durable" a replica acknowledges what it has received, not
\*                        what it has synced -> AckedOnQuorum
\*   "add_only_resync"    REPL-4: a rejoining replica skips the previous-entry
\*                        check, keeps its own entries and only adds what it
\*                        lacks -> ResyncedPrefix
\*   "volatile_term"      the term is not durable: a restart takes it from its
\*                        last journal record, so a node votes twice in a term
\*                        and two primaries ack in it -> OneAckerPerTerm
\* And one rule the audit did not name, the one a hand-written primary/backup
\* most easily misses (Raft section 5.4.2, its "Figure 8"):
\*   "commit_old_term"    a primary commits a record of an older term by
\*                        counting the replicas that hold it -> AckedSurvives
\*                        (needs four terms: ReplicatedJournalTerms.cfg)
\* And three witness cfgs, whose invariant must FAIL, show that what the safety
\* properties talk about happens: an ack after a failover, a deposed primary
\* writing after a newer term was elected, a replica's divergent suffix cut.

EXTENDS Naturals, Sequences, FiniteSets, TLC

CONSTANTS
    Nodes,      \* e.g. {n1, n2, n3}
    MaxTerm,    \* terms 1..MaxTerm; term 1 is the first primary's, set at deploy
    MaxLen,     \* longest journal any node may hold
    BUG         \* "none", or one of the variants in the header

ASSUME BUG \in {"none", "no_fencing", "keeps_old_stream", "ack_before_durable",
                "add_only_resync", "volatile_term", "commit_old_term"}

VARIABLES
    term,       \* durable: each node's current term
    role,       \* volatile: "Primary" or "Replica"
    log,        \* each node's journal: a sequence of entries [t |-> term written in, w |-> writer]
    durable,    \* how many of log[n]'s entries are synced
    synced,     \* volatile: log[n] is known to match its primary's log up to here
    commit,     \* volatile: log[n] is known committed up to here
    book,       \* volatile: the entries the node's book has applied, in order
    ackSent,    \* ackSent[n][t]: highest index n has acknowledged durable in term t
    acked,      \* history: [i, e, t]: entry e at index i was first released (acked) in term t
    ackers,     \* history: <<t, n>>: node n released something in term t
    elected,    \* history: highest term any node has been promoted to
    late,       \* history: <<i, e>> written by a primary after a newer term was elected
    lateAcked,  \* history: a primary released, in its own term, an entry of late
    cut         \* history: some replica's divergent suffix was cut by a resync

vars == <<term, role, log, durable, synced, commit, book, ackSent, acked, ackers,
          elected, late, lateAcked, cut>>

\* For SYMMETRY in the cfgs: nodes are interchangeable (Init's choice of the
\* first primary is not, but every property is symmetric, so checking one
\* state of each permutation class is enough for invariants).
Perms == Permutations(Nodes)

Quorums == {Q \in SUBSET Nodes : 2 * Cardinality(Q) > Cardinality(Nodes)}
Terms   == 0..MaxTerm
Entries == [t : 1..MaxTerm, w : Nodes]
Max(a, b) == IF a > b THEN a ELSE b
Min(a, b) == IF a < b THEN a ELSE b
LastTerm(l) == IF l = <<>> THEN 0 ELSE l[Len(l)].t
IsPrefix(s, u) == Len(s) <= Len(u) /\ s = SubSeq(u, 1, Len(s))
Compatible(s, u) == IsPrefix(s, u) \/ IsPrefix(u, s)
\* Raft's election restriction: c's log is at least as up to date as l.
UpToDate(lc, l) == LastTerm(lc) > LastTerm(l) \/
                   (LastTerm(lc) = LastTerm(l) /\ Len(lc) >= Len(l))
\* What a replica acknowledges: durable and matching (the bug drops "durable").
AckIdx(d, s) == IF BUG = "ack_before_durable" THEN s ELSE Min(d, s)

First == CHOOSE n \in Nodes : TRUE

Init ==
    /\ term    = [n \in Nodes |-> 1]
    /\ role    = [n \in Nodes |-> IF n = First THEN "Primary" ELSE "Replica"]
    /\ log     = [n \in Nodes |-> <<>>]
    /\ durable = [n \in Nodes |-> 0]
    /\ synced  = [n \in Nodes |-> 0]
    /\ commit  = [n \in Nodes |-> 0]
    /\ book    = [n \in Nodes |-> <<>>]
    /\ ackSent = [n \in Nodes |-> [t \in Terms |-> 0]]
    /\ acked   = {}
    /\ ackers  = {}
    /\ elected = 1
    /\ late    = {}
    /\ lateAcked = FALSE
    /\ cut     = FALSE

-----------------------------------------------------------------------------
\* A primary takes a request: the journal record first, then the book.
Write(p) ==
    /\ role[p] = "Primary"
    /\ Len(log[p]) < MaxLen
    /\ LET e == [t |-> term[p], w |-> p]
       IN /\ log'  = [log  EXCEPT ![p] = Append(@, e)]
          /\ book' = [book EXCEPT ![p] = Append(@, e)]
          /\ late' = IF elected > term[p] THEN late \cup {<<Len(log[p]) + 1, e>>}
                                          ELSE late
    /\ UNCHANGED <<term, role, durable, synced, commit, ackSent, acked, ackers,
                   elected, lateAcked, cut>>

\* One sync covers everything written so far; a replica then acknowledges.
Sync(n) ==
    /\ durable[n] < Len(log[n])
    /\ durable' = [durable EXCEPT ![n] = Len(log[n])]
    /\ ackSent' = IF role[n] = "Replica"
                  THEN [ackSent EXCEPT ![n][term[n]] =
                            Max(@, AckIdx(Len(log[n]), synced[n]))]
                  ELSE ackSent
    /\ UNCHANGED <<term, role, log, synced, commit, book, acked, ackers, elected,
                   late, lateAcked, cut>>

\* Does r take an append from p?  Only from a term at least its own.
Accepts(p, r) ==
    \/ term[p] >= term[r]
    \/ BUG = "no_fencing"
    \/ BUG = "keeps_old_stream" /\ role[r] = "Primary"

Receive(p, r, k) ==
    LET newTerm == Max(term[p], term[r])
        demoted == role[r] = "Primary" /\ term[p] > term[r]   \* a newer primary
        stays   == role[r] = "Primary" /\ ~demoted            \* only under keeps_old_stream
        sync0   == IF term[p] > term[r] THEN 0 ELSE synced[r]
        commit0 == IF demoted THEN 0 ELSE commit[r]
        book0   == IF demoted THEN <<>> ELSE book[r]
        \* the consistency check: r holds the entry before k, from the same term
        ok      == /\ k - 1 <= Len(log[r])
                   /\ IF k = 1 \/ BUG = "add_only_resync" THEN TRUE
                      ELSE log[r][k - 1].t = log[p][k - 1].t
        has     == Len(log[r]) >= k /\ log[r][k].t = log[p][k].t
        newLog  == IF BUG = "add_only_resync"
                   THEN IF Len(log[r]) >= k THEN log[r] ELSE Append(log[r], log[p][k])
                   ELSE IF has THEN log[r]
                   ELSE Append(SubSeq(log[r], 1, k - 1), log[p][k])
        newDur  == IF newLog = log[r] THEN durable[r] ELSE Min(durable[r], k - 1)
        newSync == IF ok THEN Max(sync0, k) ELSE sync0
    IN /\ term'    = [term EXCEPT ![r] = newTerm]
       /\ role'    = [role EXCEPT ![r] = IF stays THEN "Primary" ELSE "Replica"]
       /\ log'     = [log EXCEPT ![r] = IF ok THEN newLog ELSE log[r]]
       /\ durable' = [durable EXCEPT ![r] = IF ok THEN newDur ELSE durable[r]]
       /\ synced'  = [synced EXCEPT ![r] = newSync]
       /\ commit'  = [commit EXCEPT ![r] =
                         IF ok THEN Max(commit0, Min(commit[p], k)) ELSE commit0]
       \* A primary that keeps applying the old stream applies what it took.
       /\ book'    = [book EXCEPT ![r] =
                         IF stays /\ ok /\ newLog # log[r]
                         THEN Append(book0, log[p][k]) ELSE book0]
       /\ ackSent' = IF ok /\ ~stays
                     THEN [ackSent EXCEPT ![r][term[p]] =
                               Max(@, AckIdx(newDur, newSync))]
                     ELSE ackSent
       /\ cut'     = (cut \/ (ok /\ BUG # "add_only_resync" /\ ~has /\ Len(log[r]) >= k))
       /\ UNCHANGED <<acked, ackers, elected, late, lateAcked>>

\* p sends r the entry at index k. If r is in a newer term it refuses and p
\* steps down (restarts as a replica of that term).
Ship(p, r, k) ==
    /\ role[p] = "Primary"
    /\ r # p
    /\ k \in 1..Len(log[p])
    /\ IF ~Accepts(p, r)
       THEN /\ term'   = [term   EXCEPT ![p] = term[r]]
            /\ role'   = [role   EXCEPT ![p] = "Replica"]
            /\ synced' = [synced EXCEPT ![p] = 0]
            /\ commit' = [commit EXCEPT ![p] = 0]
            /\ book'   = [book   EXCEPT ![p] = <<>>]
            /\ UNCHANGED <<log, durable, ackSent, acked, ackers, elected, late, lateAcked, cut>>
       ELSE Receive(p, r, k)

\* The primary commits through the highest entry of its own term that is
\* durable on a quorum, and releases everything up to it. Or up to an earlier
\* one: it learns of an acknowledgement some time after the replica gave it, so
\* what it knows to be committed may be behind what is.
Committable(p, i) ==
    /\ (log[p][i].t = term[p] \/ BUG = "commit_old_term")
    /\ \E Q \in Quorums : \A q \in Q :
          IF q = p THEN durable[p] >= i ELSE ackSent[q][term[p]] >= i

CommitTo(p, i) ==
    /\ role[p] = "Primary"
    /\ i \in (commit[p] + 1)..Len(log[p])
    /\ \E j \in i..Len(log[p]) : Committable(p, j)
    /\ commit' = [commit EXCEPT ![p] = i]
    \* only an entry's first release is kept: a later one is in a later term
    /\ acked'  = acked \cup {[i |-> j, e |-> log[p][j], t |-> term[p]] :
                              j \in {j \in 1..i : \A a \in acked : a.i # j \/ a.e # log[p][j]}}
    /\ ackers' = ackers \cup {<<term[p], p>>}
    /\ lateAcked' = (lateAcked \/ \E j \in 1..i : /\ <<j, log[p][j]>> \in late
                                                /\ log[p][j].t = term[p])
    /\ UNCHANGED <<term, role, log, durable, synced, book, ackSent, elected, late, cut>>

Commit(p) == \E i \in 1..MaxLen : CommitTo(p, i)

\* A replica's book takes the next committed entry.
Apply(r) ==
    /\ role[r] = "Replica"
    /\ Len(book[r]) < Min(commit[r], Len(log[r]))
    /\ book' = [book EXCEPT ![r] = Append(@, log[r][Len(@) + 1])]
    /\ UNCHANGED <<term, role, log, durable, synced, commit, ackSent, acked, ackers,
                   elected, late, lateAcked, cut>>

\* Promotion of c to a new term t by a quorum Q that durably moves to t.
\* A primary among the voters steps down and restarts.
Elect(c) ==
    \E Q \in Quorums, t \in (term[c] + 1)..MaxTerm :
        /\ c \in Q
        /\ \A q \in Q : term[q] < t /\ UpToDate(log[c], log[q])
        /\ term'    = [n \in Nodes |-> IF n \in Q THEN t ELSE term[n]]
        /\ role'    = [n \in Nodes |-> IF n = c THEN "Primary"
                                       ELSE IF n \in Q THEN "Replica" ELSE role[n]]
        /\ synced'  = [n \in Nodes |-> IF n \in Q THEN 0 ELSE synced[n]]
        /\ commit'  = [n \in Nodes |-> IF n # c /\ n \in Q /\ role[n] = "Primary"
                                       THEN 0 ELSE commit[n]]
        \* the new primary applies its whole journal; a deposed voter restarts
        /\ book'    = [n \in Nodes |-> IF n = c THEN log[c]
                                       ELSE IF n \in Q /\ role[n] = "Primary" THEN <<>>
                                       ELSE book[n]]
        /\ elected' = Max(elected, t)
        /\ UNCHANGED <<log, durable, ackSent, acked, ackers, late, lateAcked, cut>>

\* A crash and restart: the durable journal and the term survive, nothing else.
Restart(n) ==
    /\ log'    = [log    EXCEPT ![n] = SubSeq(@, 1, durable[n])]
    /\ term'   = IF BUG = "volatile_term"
                 THEN [term EXCEPT ![n] = LastTerm(SubSeq(log[n], 1, durable[n]))]
                 ELSE term
    /\ role'   = [role   EXCEPT ![n] = "Replica"]
    /\ synced' = [synced EXCEPT ![n] = 0]
    /\ commit' = [commit EXCEPT ![n] = 0]
    /\ book'   = [book   EXCEPT ![n] = <<>>]
    /\ UNCHANGED <<durable, ackSent, acked, ackers, elected, late, lateAcked, cut>>

Next ==
    \/ \E n \in Nodes : Write(n) \/ Sync(n) \/ Commit(n) \/ Apply(n) \/ Elect(n)
                        \/ Restart(n)
    \/ \E p, r \in Nodes : \E k \in 1..MaxLen : Ship(p, r, k)

Spec == Init /\ [][Next]_vars

-----------------------------------------------------------------------------
TypeOK ==
    /\ term    \in [Nodes -> Terms]
    /\ role    \in [Nodes -> {"Primary", "Replica"}]
    /\ \A n \in Nodes : /\ log[n] \in Seq(Entries) /\ Len(log[n]) <= MaxLen
                        /\ durable[n] \in 0..Len(log[n])
                        /\ synced[n] \in 0..MaxLen /\ commit[n] \in 0..MaxLen
                        /\ book[n] \in Seq(Entries)
    /\ ackSent \in [Nodes -> [Terms -> 0..MaxLen]]
    /\ elected \in 1..MaxTerm
    /\ cut \in BOOLEAN

\* At most one primary per term (election safety).
OnePrimaryPerTerm ==
    \A m, n \in Nodes : m # n /\ role[m] = "Primary" /\ role[n] = "Primary"
                        => term[m] # term[n]

\* At most one node releases anything in a term.
OneAckerPerTerm == \A a, b \in ackers : a[1] = b[1] => a[2] = b[2]

\* Every acked entry is durable, at its index, on a quorum: no single crash,
\* and no crash of a minority, can lose it.
AckedOnQuorum ==
    \A a \in acked : \E Q \in Quorums : \A q \in Q :
        durable[q] >= a.i /\ log[q][a.i] = a.e

\* Every primary of the acking term or a later one holds every acked entry:
\* an ack survives every failover.
AckedSurvives ==
    \A a \in acked, n \in Nodes :
        role[n] = "Primary" /\ term[n] >= a.t
            => Len(log[n]) >= a.i /\ log[n][a.i] = a.e

\* A deposed primary gets nothing it wrote after the newer term's election
\* acked in its own term.
DeposedCannotAck == ~lateAcked

\* After a resync, the part of a replica's journal it has matched against the
\* primary of its term is a prefix of that primary's journal.
ResyncedPrefix ==
    \A p, r \in Nodes :
        role[p] = "Primary" /\ role[r] = "Replica" /\ term[r] = term[p]
            => /\ synced[r] <= Len(log[r]) /\ synced[r] <= Len(log[p])
               /\ SubSeq(log[r], 1, synced[r]) = SubSeq(log[p], 1, synced[r])

\* No book holds an entry its own journal no longer has (nothing to undo).
BookMatchesLog == \A n \in Nodes : IsPrefix(book[n], log[n])

\* Replicas' books agree with each other and with everything released.
BooksAgree ==
    \A m, n \in Nodes : role[m] = "Replica" /\ role[n] = "Replica"
                        => Compatible(book[m], book[n])
BookIsCommitted ==
    \A n \in Nodes, a \in acked :
        role[n] = "Replica" /\ a.i <= Len(book[n]) => book[n][a.i] = a.e

\* Witnesses: each must FAIL (some behaviour reaches what it denies).
NoAckAfterFailover   == \A a \in acked : a.t = 1
NoLateWrite          == late = {}
NoDivergentSuffixCut == ~cut
=============================================================================

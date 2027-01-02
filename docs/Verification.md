# TLA+ Verification Report

> **MatchingEngine.tla** (continuous price-time matching with STP, modify and replace): zero violations at `MatchingEngine.cfg` — 6,982,213 states generated, 2,732,033 distinct, depth 14, complete — and at `MatchingEngineDeep.cfg`, where a fill reaches a level three deep — 29,037,117 generated, 10,637,301 distinct, depth 18, complete — and at `MatchingEngineDeepPrices.cfg`, four orders at two prices with quantities to 2 — 57,474,649 generated, 24,811,017 distinct, depth 17, complete · each of the eight broken variants fails with the counterexample its injected bug should produce · checked by CI on every push (`.github/workflows/tla.yml`) <!-- claim:tla-matching-engine -->

> **Auction.tla** (session state machine through the enforced transition table): zero violations at `Auction.cfg`, `NoReopenAfterClose` included — 478,401 states generated, 199,348 distinct · four broken cfgs fail as required · 2026-10-22 <!-- claim:tla-auction -->

> **Oco and Risk**: Oco.tla · Risk.tla — each verified with a broken-variant sanity check (TLC finds a violation in under 1,000 states); 198 and 800 distinct states. They model library code, but for Risk's position ledger, which `OrderEngine` runs (see Scope) <!-- claim:tla-small-specs -->

> **ReplicatedJournal.tla** (the replicated journal of [HighAvailability.md](HighAvailability.md) §5; the code is `QuorumCore`): zero violations at `ReplicatedJournal.cfg` (301,500 distinct states) and `ReplicatedJournalTerms.cfg` (579,685), and, run by hand, `ReplicatedJournalDeep.cfg` (15,672,623) · each of six broken cfgs, one per finding of the deleted replication's audit and one that commits an older term's record by count, fails on its property, and each of three witnesses fails, so promotion, acks after it, a deposed primary's writes and a resync that cuts a suffix are all reached · checked by CI on every push <!-- claim:tla-replicated-journal -->

> **ReplicatedJournalVote.tla** (the same model with the vote taken in steps: asked for, granted one node at a time, counted late, terms heard without a vote, and a witness that may lead to hand its records over): zero violations at `ReplicatedJournalVote.cfg` (1,158,086 distinct states), `ReplicatedJournalVoteTerms.cfg` (1,370,749), and with a witness `ReplicatedJournalVoteHandover.cfg` (3,043,367) and `ReplicatedJournalVoteHandover2.cfg` (2,154,998) · its five broken cfgs (two votes in a term, a vote forgotten by a restart, a vote for any journal, a vote counted after its term, a witness that trades) and two cfgs that show what is reached (an ack after a vote, a handover) each fail on their property · checked by CI on every push · three real nodes' traces are checked against it ("Trace validation of the quorum" below)

## Scope: what each spec models, and whether OrderEngine runs it

"Runs" means the shipped binary `OrderEngine` (`src/main.cpp`) executes that
code in a production-shaped configuration, not that some test reaches it.
Checked by reading every caller in `src/` on 2027-01-02.

| Spec | Code it models | Run by `OrderEngine`? |
|---|---|---|
| `MatchingEngine.tla` | `OrderBook::match`, `modifyOrder`, `cancelReplace` (Limit orders, default STP) | Yes: every order the gateway accepts |
| `Auction.tla` | `OrderBook::transitionAllowed`, `setTradingStateLocked`, the uncross | Partly by default: the volatility breaker (on, 5%) enters and leaves `VolatilityAuction`; an operator's `POST /controls` halts and resumes; the session phases run only with `--session-schedule` |
| `MpscQueue.tla` | `include/MpscQueue.h`, the per-worker request queue | Yes: `startAsync` (`main.cpp`) |
| `EngineConsumer.tla` | `MatchingEngine::workerLoop` wake-up protocol | Yes |
| `SnapshotLocked.tla` | `OrderBook::getSnapshot` under `bookLock_` | Yes, when the admin server serves `GET /book` or `/audit` |
| `Oco.tla` | `ContingencyManager` behind `MatchingEngine::registerOco` | **No.** Nothing in `src/` outside `MatchingEngine.cpp` calls `registerOco`; no gateway message or admin route creates an OCO pair. Library code, exercised by tests |
| `ReplicatedJournal.tla`, `ReplicatedJournalVote.tla`, `ReplicatedJournalReplace.tla` | The replication protocol of [HighAvailability.md](HighAvailability.md) §5: `QuorumCore` (`src/QuorumCore.cpp`) | Only on a node with `--peers`. `QuorumModelTest` checks the models' properties on the code after every step of random runs |
| `Risk.tla` | `HierarchicalRiskManager` and the position ledger (`tryReserveWorking`) | Partly. `OrderEngine` calls `setPositionLimit` for each configured participant, so the position ledger runs. `mapParticipant` and `setRiskTierLimits` have no caller in `src/`, so `riskActive_` stays false and no tier is checked; the tiers are exercised by tests only. The spec has two tiers; the code has four |

`Oco.tla` and `Risk.tla` stay in CI, in their own step labelled library-only,
because they are cheap and the code they model is public API with tests; the
binary runs only Risk's position ledger. `Snapshot.tla`, which modelled the lockless
`getSnapshot` that no longer exists, is deleted; `SnapshotLockedBroken.cfg`
(`BUG = "reader_unlocked"`) is that model now, and CI requires it to fail.

## Deadlock checking

`spec/check.sh` runs TLC with its deadlock check on (it used to pass
`-deadlock`, which turned the check off for every spec). A state with no
successor fails the run with `Deadlock reached` (exit 11). A spec whose
behaviours legitimately end says so with an explicit terminal step, and each
terminal step is as narrow as the end it describes:

| Spec | Terminal step | Why behaviours end | Kind |
|---|---|---|---|
| `MatchingEngine.tla` | `AllDone`: every order submitted, none resting, no aggressor | `MaxOrders` is spent | bound (modelling artefact) |
| `Auction.tla` | `BudgetSpent`: `eventCount = MaxEvents` | the event budget is spent; with budget left every state has a move on the table | bound (modelling artefact) |
| `EngineConsumer.tla` | `Idle`: every item consumed, worker parked, no wake pending | the producers are done; the worker waits for ever, as `workerLoop` does | real end (quiescence) |
| `Oco.tla` | `Done`: no leg live | every leg is resolved | real end |
| `MpscQueue.tla`, `Risk.tla`, `SnapshotLocked.tla`, `ReplicatedJournal.tla` | none needed | some action is always enabled (in `ReplicatedJournal`, a crash and restart) | — |

Without the terminal steps, TLC reported a deadlock in exactly those three
specs, each at the end named above, and nothing else. `EngineConsumerBroken.cfg`
shows the check has teeth: with the worker sampling its wake counter after the
empty check instead of before it, a push in that window is lost and TLC stops
with `Deadlock reached` (the worker asleep on a non-empty queue).

## MatchingEngine.tla

### What it models

One symbol's continuous book, as `OrderBook::match`, `modifyOrder` and
`cancelReplace` run it (`src/OrderBook.cpp`):

- **Submit**: a Limit order arrives and becomes the in-flight aggressor. While
  one is in flight nothing but Match, StpCancelIncoming and Rest can fire,
  which is how the engine holds the book lock for a whole `addOrder`.
- **Match**: the aggressor fills against the front order of the best opposite
  level it crosses, for the smaller of the two quantities, at the resting
  order's price.
- **StpCancelIncoming**: the front order is the aggressor's own participant's,
  so the aggressor's remainder is cancelled and nothing trades. This is
  `STPMode::DefaultCancelIncoming`, the only mode `OrderEngine` runs (it never
  calls `setSTPMode`).
- **Rest**: the aggressor crosses nothing, and its remainder joins the back of
  its level.
- **Cancel**: a resting order leaves the book.
- **Modify** (`modifyOrder`): a resting order's quantity is reduced in place
  and it keeps its queue position. Zero and increases are refused, as in the
  code.
- **Replace** (`cancelReplace` to a new price, quantity unchanged): the order
  leaves the book, takes a new timestamp and arrives again as an aggressor, so
  it can trade or be STP-cancelled. Replaced to its own price, it rests at the
  back of its level.

Not modelled: Market, IOC, FOK, iceberg and hidden orders; the other three
STP modes (library only, see [Compliance.md](Compliance.md)); a replace that
changes price and quantity together; auctions; pro-rata; risk and admission
checks; the journal and crash recovery; and any concurrency between threads or
symbols. The earlier spec's `ExpireGTD`, `AdvanceTime` and
`GTD_Expiry_Correctness` are gone: no action ever placed a GTD order, so the
invariant held vacuously.

### Properties

| Property | Kind | Says | Broken cfg (`BUG`) that must break it |
|---|---|---|---|
| `NoNegativeQuantity` | invariant | No order's remaining, filled or cancelled quantity is negative | — |
| `NoEmptyRestingOrder` | invariant | Every resting order has quantity left | `MatchingEngineBrokenModify.cfg` (`modify_to_zero`: Modify accepts 0, MATCH-2) |
| `FIFO_Preservation` | invariant | At every level, queue order is timestamp order | `MatchingEngineBrokenReplace.cfg` (`replace_keeps_priority`); `MatchingEngineDeepBrokenSwap.cfg` (`fill_swap_remove`, at the deep bound only) |
| `MatchingConservation` | invariant | For every order, quantity = remaining + filled + cancelled; total filled on buys = total filled on sells | — |
| `NoCrossedBookAfterStep` | invariant | Best bid < best ask whenever both sides rest. Holds in every state, not only between submissions, because the aggressor is off the book while it matches | `MatchingEngineBrokenCross.cfg` (`rest_crossed`) |
| `NoSelfTrade` | invariant | No fill has the same participant on both sides | `MatchingEngineBrokenStp.cfg` (`no_stp`) |
| `PricePriority` | action property | The resting order a fill takes is on the best level of its side | `MatchingEngineBrokenPrice.cfg` (`worst_price_first`) |
| `FIFOExecution` | action property | The resting order a fill takes is the oldest at its level | `MatchingEngineBroken.cfg` (`no_fifo`) |
| `ExecPriceIsPassive` | action property | A fill prints at the resting order's price, never worse than the aggressor's limit | `MatchingEngineBrokenExecPrice.cfg` (`aggressor_price`) |

The action properties are `[][...]_vars` formulas checked on every step TLC
generates. `MatchingConservation` and `NoNegativeQuantity` have no broken cfg,
so nothing yet shows that either can fail.

### Last run

Every number below is from one run on 2026-11-14 of the files in this tree,
through `spec/check.sh` (deadlock check on) with a tlaplus `v1.8.0`
pre-release jar, `-workers auto`, on the Apple Silicon dev box shared with
other jobs. CI and `check.sh` now use the `v1.7.4` release jar (TLC 2.19),
because the `v1.8.0` jar is rebuilt in place and cannot be pinned by hash; a
run on 2026-11-16 with `v1.7.4` gave the same distinct-state count for every
cfg that passes and the expected violation for every broken cfg. Distinct-state counts of an exhaustive run are exact; for a broken cfg
the count when TLC stopped depends on worker scheduling and varies run to run.

```
MatchingEngine.cfg
CONSTANTS MaxOrders = 3, MaxReplaces = 1, Participants = {1, 2},
          Prices = {100, 200}, MaxQty = 3, BUG = "none"
Model checking completed. No error has been found.
6982213 states generated, 2732033 distinct states found, 0 states left on queue.
The depth of the complete state graph search is 14.
Finished in 23s   (exit 0)

MatchingEngineDeep.cfg
CONSTANTS MaxOrders = 4, MaxReplaces = 1, Participants = {1, 2},
          Prices = {100}, MaxQty = 3, BUG = "none"
Model checking completed. No error has been found.
29037117 states generated, 10637301 distinct states found, 0 states left on queue.
The depth of the complete state graph search is 18.
Finished in 01min 54s   (exit 0)
```

And one from 2026-12-30, with the `v1.7.4` jar on a GitHub-hosted runner:

```
MatchingEngineDeepPrices.cfg
CONSTANTS MaxOrders = 4, MaxReplaces = 1, Participants = {1, 2},
          Prices = {100, 200}, MaxQty = 2, BUG = "none"
Model checking completed. No error has been found.
57474649 states generated, 24811017 distinct states found, 0 states left on queue.
The depth of the complete state graph search is 17.
Finished in 06min 04s   (exit 0)
```

The same bound with `MaxQty = 3` was run once, the same day and on the same kind
of runner; at 47 minutes it is too long for every push:

```
690294389 states generated, 236578393 distinct states found, 0 states left on queue.
The depth of the complete state graph search is 18.
Finished in 46min 47s   (exit 0)
```

TLC puts the chance that a hash collision hid a state from that run at 0.6 to 1%.

(2,732,033 is 5,876 more than the 2,726,157 quoted before: the terminal
`AllDone` step that replaced `-deadlock` clears `lastTrade`, which adds one
state per finished behaviour that ended on a fill.)

| Broken cfg | TLC result | Distinct states when it stopped | Exit |
|---|---|---:|---:|
| `MatchingEngineBroken.cfg` | Action property FIFOExecution is violated | 4,534 | 13 |
| `MatchingEngineBrokenPrice.cfg` | Action property PricePriority is violated | 3,709 | 13 |
| `MatchingEngineBrokenExecPrice.cfg` | Action property ExecPriceIsPassive is violated | 420 | 13 |
| `MatchingEngineBrokenCross.cfg` | Invariant NoCrossedBookAfterStep is violated | 572 | 12 |
| `MatchingEngineBrokenStp.cfg` | Invariant NoSelfTrade is violated | 336 | 12 |
| `MatchingEngineBrokenModify.cfg` | Invariant NoEmptyRestingOrder is violated | 336 | 12 |
| `MatchingEngineBrokenReplace.cfg` | Invariant FIFO_Preservation is violated | 4,831 | 12 |
| `MatchingEngineDeepBrokenSwap.cfg` | Invariant FIFO_Preservation is violated | 21,135 | 12 |

### What each bound can reach

At `MatchingEngine.cfg` two orders can rest at one level and a third can
cross both, or two levels can rest on one side and a third can reach both,
so FIFO selection, price priority, partial fills, sweeps, STP and a
re-aggressing replace are all reachable. Three orders on one side can also
rest at one level, so a cancel from the front or middle of a three-deep
queue is reachable there: a variant that swap-erases on every removal fails
`FIFO_Preservation` at this bound in 3,204 distinct states (Cancel of the
front of `<<1, 2, 3>>` leaves `<<3, 2>>`). What it cannot reach is a fill
against a level three deep: that needs a fourth order. So a defect on the
fill path that only shows with two orders behind the one filled, such as
`BUG = "fill_swap_remove"` (a fill that empties an order swap-erases it),
**passes** `MatchingEngine.cfg` — the run covers all 2,732,033 states — and is
found only at `MatchingEngineDeep.cfg`: one price and four orders, so three
rest and a fourth sweeps them (a 3-lot through three 1-lots, a fill in the
middle of a partially filled queue, a replace to the back with orders on both
sides). `MatchingEngineDeepPrices.cfg` puts the fourth order against three that
rest on two levels: a sweep through one level into a next that is two deep, and
a replace between levels with others on both. Its quantities stop at 2, so one
order fills two others at most there; the one run at 3 also covers a sweep that
empties a level two deep and goes on to the next.

### Trace validation (first cut)

`tests/TraceValidationTest.cpp` runs 300 seeded flows on a real `OrderBook`:
Limit orders from two participants at prices 100 and 200, quantity 1–3, up
to 6 orders and 2 replaces per flow, with Cancel, Modify (reduce) and
Replace (new price, same total), default STP and the breaker out of the way.
For each request it records the spec action it corresponds to; for each
arrival (a submit, or a replace that re-aggresses) it records the fills in
the order the book printed them, then whether the order rested or was
STP-cancelled. Everything comes from the `EventListener` and `getOrder`, so
nothing is added to the book. The traces are written as a TLA+ module of
records, and TLC runs `spec/TraceMatchingEngine.tla` over all of them: each
step of `MatchingEngine.tla` may fire only as the trace's next event, with
the same arguments and, for a fill, the same aggressor, resting order, price
and quantity. An event the spec cannot take leaves a state with no
successor, and TLC stops with `Deadlock reached`.

- `TraceValidation.EveryEngineTraceIsABehaviourOfTheSpec`: all 300 traces
  are behaviours of the spec (exit 0). The run also counts what the flows
  reached (2026-11-14: 322 fills, 29 multi-fill sweeps, 314 STP cancels,
  522 replaces, 409 modifies, 411 cancels) and fails if the generator stops
  reaching them.
- `TraceValidation.AReorderedSweepIsRejected`: the same trace with two fills
  of one sweep reported in the other order is rejected (`Deadlock reached`,
  exit 11), so the check has teeth.

Wired: `tla.yml` builds the test and runs it after the jar is fetched, and
fails on a skip. Elsewhere it SKIPs (it needs `java` and
`spec/tla2tools.jar`). Not yet done, and what a second cut would add:

- Coverage is sampled, not exhaustive, and small: 6 orders, 2 replaces.
- Only what the spec models: no Market, IOC, FOK, iceberg, stops, other STP
  modes, quantity-changing replaces, the band or the breaker.
- `OrderBook` is driven directly, not `MatchingEngine` or the gateway, so
  the async path, the journal and the risk layer are outside it.
- Time is not compared: the spec's `Now` counter is abstract, and priority
  is checked through which order each fill takes.
- The trace is TLA+ records, not the JSON lines the review suggested: TLC's
  `Json` and `IOUtils` modules are in the CommunityModules jar, which CI does
  not fetch.
- Its own generator, not `tests/DifferentialFuzzFlow.h`: that flow has no
  replace. Joining them, so one corpus feeds both the RefMatcher comparison
  and the trace check, is the obvious next step.
- First run on GitHub Actions was on the round-8 pull request, with the pinned
  `v1.7.4` jar; it passed.

### Earlier figures

README and other documents used to cite 171,187,419 distinct states
(`MatchingEngine4.cfg`, MaxOrders=4) and 1.26M (`MatchingEngine.cfg`,
MaxOrders=3), and before that 181,004,838. All three came from earlier versions
of this spec: no STP, no Modify or Replace, orders resting before they matched
(so the book could rest crossed), and no price-priority check. They do not
describe the spec in this tree. `MatchingEngine4.cfg` and `MatchingEngine5.cfg`
were deleted with them.

### What it does NOT show

- That the C++ does what the spec does, in general. No refinement mapping
  links the two (`Refinement.tla`, which claimed to be one, never parsed and
  has been deleted). Trace validation (above) checks sampled runs of the
  C++ book against the spec; it is testing, not proof.
- Anything about the price band or the volatility breaker. The spec's
  Replace re-aggresses through the same Match steps as Submit, and since
  3697f79 so does the code: a replace that crosses goes through the same
  `match()` and the same per-print band check as a new order (FORMAL-1, where
  the replace path skipped the breaker, was fixed there and is pinned by
  `PrintBand.CrossingReplaceDoesNotPrintThroughTheBand`). But neither path's
  guard is in the spec, so the spec could not have found FORMAL-1 and cannot
  show it stays fixed; that evidence is the test.
- Anything at scale: 2 participants, 2 prices, quantities 1–3, 3 orders and 1
  replace per behaviour (4 orders at one price in `MatchingEngineDeep.cfg`, and at two prices with
  quantities 1–2 in `MatchingEngineDeepPrices.cfg`).
- Anything about the parts listed under "Not modelled" above.

## Auction.tla

### What it models

The session state machine, with every state change going through the table
`OrderBook::transitionAllowed` enforces (docs/MatchingRules.md Rule 7.7).
`LegalEdges` is that table edge for
edge: any state to `Halted`; `PreOpen` to `Continuous` or `AuctionOpen`;
`AuctionOpen` to `Continuous` or `AuctionClose`; `Continuous` to
`AuctionOpen`, `AuctionClose`, `VolatilityAuction`, `PostClose` or `PreOpen`;
`AuctionClose` to `PostClose`; `VolatilityAuction` to `Continuous`,
`AuctionClose` or `PostClose`; `Halted` to any other state; `PostClose` to
`PreOpen`. It also has the table's three side conditions:
`Continuous -> PreOpen` only before the book's first session,
`PostClose -> PreOpen` only with a trading date later than the closed
session's, and `Halted` only to the state it was halted from (`preHalt`, as
`OrderBook::preHaltState_`) or to `PostClose`: a halt is a pause, not a
route. Books boot in `Continuous`. As in `setTradingStateLocked`, leaving
an auction state for `Continuous` or `PostClose` is the uncross, and every
other change prints nothing. The book is abstract (a sequence of quantities
with no prices), so a crossed book cannot be expressed.

**Not modelled: the cross itself.** The book has no sides, prices, owners
or priority, and its uncross clears the whole book at one price, which the
code does not do (the residual rests). So the spec says nothing about price
discovery (Rule 7.2), allocation (Rule 7.3) or the self-cross plan
(Rule 4.4: a same-owner pair is resolved only when both orders are
executable at the clearing price, iterated to a fixed point, since e902d60).
Those are checked against an independent reference written from the
rulebook on 40,000 random books (`UncrossOracle.*` in
`tests/UncrossOracleTest.cpp`) and pinned by `AuctionSelfCrossPlan.*`; no
TLA+ model of them exists. Adding one means giving `Auction.tla`'s book
sides, limit prices, owners and arrival order, which is a rewrite of the
spec rather than an extension.

| Property | Kind | Says | Broken cfg (`BUG`) that must break it |
|---|---|---|---|
| `ValidTransitions` | action property | Every state change is on `LegalEdges` and meets its side conditions | `AuctionBrokenEdge.cfg` (`postclose_continuous`), `AuctionBrokenDate.cfg` (`same_day_reopen`) |
| `VolatilityEventuallyReopens` | liveness (weak fairness on the reopening) | A `VolatilityAuction` always ends | `AuctionBroken.cfg` (`no_reopen`) |
| `NoMatchOutsideContinuousExceptUncross` | invariant | A trade prints in `Continuous`, or is the uncross of an auction state | — |
| `NoTradeWhileHalted` | invariant | No trade prints in `Halted` or `PostClose` | — |
| `SingleClearingPrice`, `TypeOK` | invariants | An uncross prints one record at one price; types | — |
| `NoReopenAfterClose` | invariant | Once a session reaches `AuctionClose` or `PostClose`, nothing trades or auctions until the next `PreOpen` | `AuctionBrokenHalt.cfg` (`halt_detour`: `Halted -> Continuous` from any pre-halt state) |

### Last run

One run on 2026-10-22 of the files in this tree (TLC2 2026.05.04, 2 workers,
the Apple Silicon dev box).

```
Auction.cfg
CONSTANTS MaxOrders = 3, MaxEvents = 6, MaxDate = 2, Prices = {100, 200}, BUG = "none"

Model checking completed. No error has been found.
478401 states generated, 199348 distinct states found, 0 states left on queue.
The depth of the complete state graph search is 15.
Finished in 26s   (exit 0)
```

| Cfg | TLC result | Distinct states when it stopped | Exit |
|---|---|---:|---:|
| `AuctionBroken.cfg` | Temporal property VolatilityEventuallyReopens was violated (TLC 2.19 prints "Temporal properties were violated"; the cfg checks only this one) | 48,209 | 13 |
| `AuctionBrokenEdge.cfg` | Action property ValidTransitions is violated | 127 | 13 |
| `AuctionBrokenDate.cfg` | Action property ValidTransitions is violated | 1,395 | 13 |
| `AuctionBrokenHalt.cfg` | Invariant NoReopenAfterClose is violated: `Continuous -> AuctionClose -> Halted -> Continuous` | 509 | 12 |

Every one of the 26 edges in `LegalEdges` is taken in some behaviour at
these bounds: for each edge, a run with a property saying that edge is never
taken fails (exit 13). The same check on `PostClose -> Continuous` and
`AuctionClose -> Continuous`, which are not on the table, passes (exit 0).

### A halt is no detour around the table

Before the pause rule, any state could halt and `Halted` could go to
`Continuous`, so the two moves Rule 7.7 took off the table were reachable in
two steps: TLC's shortest counterexample to `NoReopenAfterClose` was
`Continuous -> AuctionClose -> Halted -> Continuous`, and
`Continuous -> PostClose -> Halted -> Continuous` reopened a closed market.
The same detour took an opening or volatility auction to `Continuous`
without its uncross. Now `Halted` resumes only to the state it was halted
from (or the session ends), `NoReopenAfterClose` is in `Auction.cfg`, and
`AuctionBrokenHalt.cfg` puts the detour back and must fail it.

## ReplicatedJournal.tla (`OrderEngine --peers`)

### What it models

The protocol of [HighAvailability.md](HighAvailability.md) §5: a term-fenced quorum journal (Raft's log rules) under the engine's journal-first rule. Three nodes, each with a journal, its synced prefix and a durable term, and volatile state a crash loses (role, how far the journal is known to match the primary's, the commit index, the book). The actions, and what each stands for:

- `Write`: a primary writes a record and applies it to its book (journal first), releasing nothing yet.
- `Sync`: a node syncs everything written (group commit); a replica then acknowledges the highest index that is both synced and known to match its primary.
- `Ship(p, r, k)`: primary `p` sends record `k` to `r`. A replica in a newer term refuses and `p` steps down (and restarts); otherwise `r` adopts the term, checks it holds record `k - 1` from the same term, and if its record at `k` differs, cuts its journal there (durably) and takes `p`'s. `p` may send any record of its journal at any time, which covers a message delayed or repeated within its term.
- `Commit`: a primary commits through the highest record of its own term that is synced on itself and acknowledged by enough replicas for a quorum, or through any earlier one, since it hears of an acknowledgement after it was given. It releases (acks) everything up to there.
- `Apply`: a replica's book takes the next committed record.
- `Elect(c)`: `c` is promoted to a new term by a quorum that durably moves to it, each member's journal no more up to date than `c`'s. Any node, at any moment, while the old primary runs or not: who triggers it is not modelled and not trusted. A primary among the voters steps down and restarts.
- `Restart(n)`: a crash; the synced journal and the term survive, nothing else.

**Abstractions.** A vote is one atomic step. A message is delivered as it is sent; one delayed past its sender's change of term is not modelled, and can only be taken by a node still in that term, where it does what it would have done on time (its record is the only one of that term at that index; the commit index it carries is an older, lower one). Records carry no content; the book is the sequence of records applied. Not modelled: checkpoints and snapshot transfer, the report store and market data, membership change, liveness.

### Properties

| Property | Says | Broken cfg (`BUG`) that must break it |
|---|---|---|
| `OnePrimaryPerTerm` | No two nodes are primary in one term | — (`volatile_term` breaks it on the way to `OneAckerPerTerm`; see below) |
| `OneAckerPerTerm` | At most one node releases anything in a term | `ReplicatedJournalBrokenEpoch.cfg` (`volatile_term`: a restart takes the term from the last journal record; the lease epoch a restart could regress) |
| `AckedOnQuorum` | Every acked record is synced, at its index, on a quorum | `ReplicatedJournalBrokenAck.cfg` (`ack_before_durable`: a replica acknowledges what it received, not what it synced) |
| `AckedSurvives` | Every primary of the acking term or a later one holds every acked record | `ReplicatedJournalBrokenOldStream.cfg` (`keeps_old_stream`: a promoted node still takes the old primary's records; REPL-2); `ReplicatedJournalBrokenOldTerm.cfg` (`commit_old_term`: a primary commits a record of an older term by counting the replicas that hold it, Raft §5.4.2's "Figure 8"; at `ReplicatedJournalTerms.cfg`'s bound) |
| `DeposedCannotAck` | Nothing a primary writes after a newer term was elected is acked in its own term | `ReplicatedJournalBrokenFence.cfg` (`no_fencing`: a replica takes records whatever their term; REPL-1) |
| `ResyncedPrefix` | The part of a replica's journal matched against the primary of its term is a prefix of that primary's journal | `ReplicatedJournalBrokenResync.cfg` (`add_only_resync`: no previous-record check, and a replica never cuts its own records, only adds what it lacks; REPL-4) |
| `BookMatchesLog`, `BooksAgree`, `BookIsCommitted` | No book holds a record its own journal no longer has; replicas' books agree with each other and with every acked record | — |
| `TypeOK` | Types and bounds | — |

Each broken cfg checks only the property it targets, so its failure is that property's. With every property checked (two runs per variant at the same bound on 2026-12-22, the same result both times), `no_fencing` and `add_only_resync` break `ResyncedPrefix` first, `keeps_old_stream` breaks `BookMatchesLog` first, and `volatile_term` breaks `OnePrimaryPerTerm` first (two primaries in a term come before two acks in it); `ack_before_durable` breaks `AckedOnQuorum` either way.

**Witnesses** (non-vacuity of the other kind: the correct spec, an invariant that must FAIL):

| Cfg | Invariant that must fail | Shows that the checked behaviours include |
|---|---|---|
| `ReplicatedJournalWitnessFailover.cfg` | `NoAckAfterFailover` | a promotion followed by an ack in the new term (the deleted `Replication.tla`'s backup could never promote) |
| `ReplicatedJournalWitnessDeposed.cfg` | `NoLateWrite` | a deposed primary that keeps writing after a newer term was elected, so `DeposedCannotAck` is not vacuous |
| `ReplicatedJournalWitnessResync.cfg` | `NoDivergentSuffixCut` | a replica (here the deposed primary) whose divergent record is cut by a resync |

### Last run

One run on 2026-12-23 of the files in this tree, through `spec/check.sh` (pinned `v1.7.4` jar, TLC 2.19, deadlock check on, `-workers auto`) on the Apple Silicon dev box (M3 Pro, 11 cores). Every cfg uses `SYMMETRY Perms` (the three nodes are interchangeable and every property is symmetric).

```
ReplicatedJournal.cfg
CONSTANTS Nodes = {n1, n2, n3}, MaxTerm = 2, MaxLen = 2, BUG = "none"
Model checking completed. No error has been found.
2052724 states generated, 301500 distinct states found, 0 states left on queue.
The depth of the complete state graph search is 26.
Finished in 03s   (exit 0)

ReplicatedJournalTerms.cfg
CONSTANTS Nodes = {n1, n2, n3}, MaxTerm = 4, MaxLen = 1, BUG = "none"
Model checking completed. No error has been found.
3533667 states generated, 579685 distinct states found, 0 states left on queue.
The depth of the complete state graph search is 31.
Finished in 05s   (exit 0)

ReplicatedJournalDeep.cfg
CONSTANTS Nodes = {n1, n2, n3}, MaxTerm = 3, MaxLen = 2, BUG = "none"
Model checking completed. No error has been found.
108462621 states generated, 15672623 distinct states found, 0 states left on queue.
The depth of the complete state graph search is 34.
Finished in 03min 23s   (exit 0)
```

| Cfg | Bound | TLC result | Distinct states | Exit |
|---|---|---|---:|---:|
| `ReplicatedJournal.cfg` | terms 1–2, 2 records | No error; complete, depth 26 | 301,500 | 0 |
| `ReplicatedJournalTerms.cfg` | terms 1–4, 1 record | No error; complete, depth 31 | 579,685 | 0 |
| `ReplicatedJournalDeep.cfg` | terms 1–3, 2 records | No error; complete, depth 34 | 15,672,623 | 0 |
| `ReplicatedJournalBrokenFence.cfg` | terms 1–2, 2 records | `DeposedCannotAck` violated, 8-state trace | 12,709 (at stop) | 12 |
| `ReplicatedJournalBrokenOldStream.cfg` | terms 1–2, 2 records | `AckedSurvives` violated, 10-state trace | 9,842 (at stop) | 12 |
| `ReplicatedJournalBrokenAck.cfg` | terms 1–2, 2 records | `AckedOnQuorum` violated, 6-state trace | 187 (at stop) | 12 |
| `ReplicatedJournalBrokenResync.cfg` | terms 1–2, 2 records | `ResyncedPrefix` violated, 7-state trace | 319 (at stop) | 12 |
| `ReplicatedJournalBrokenEpoch.cfg` | terms 1–2, 2 records | `OneAckerPerTerm` violated, 12-state trace | 86,105 (at stop) | 12 |
| `ReplicatedJournalBrokenOldTerm.cfg` | terms 1–4, 1 record | `AckedSurvives` violated, 10-state trace | 24,075 (at stop) | 12 |
| `ReplicatedJournalWitnessFailover.cfg` | terms 1–2, 2 records | `NoAckAfterFailover` violated, 7-state trace | 939 (at stop) | 12 |
| `ReplicatedJournalWitnessDeposed.cfg` | terms 1–2, 2 records | `NoLateWrite` violated, 5-state trace | 176 (at stop) | 12 |
| `ReplicatedJournalWitnessResync.cfg` | terms 1–2, 2 records | `NoDivergentSuffixCut` violated, 6-state trace | 278 (at stop) | 12 |

The broken and witness cfgs use `ReplicatedJournal.cfg`'s bound, except `ReplicatedJournalBrokenOldTerm.cfg`, which uses `ReplicatedJournalTerms.cfg`'s; their distinct-state count is where TLC stopped, which varies with worker scheduling.

### What each bound can reach

At `ReplicatedJournal.cfg` (terms 1–2, two records) one promotion can happen, while the first primary is alive, partitioned or crashed, and any of the three nodes can be promoted; both records can be written in either term, so a deposed primary can write after the election, and a replica can hold a record of term 1 that the term-2 primary cuts. `ReplicatedJournalTerms.cfg` (terms 1–4, one record) adds up to three promotions: a node deposed and re-elected, a term skipped, a record of term 1 carried by a later primary. `ReplicatedJournalDeep.cfg` (terms 1–3, two records) has two promotions and two records, and takes about three minutes on the 11-core dev box, too long for a required check.

**Why `ReplicatedJournalTerms.cfg` has four terms.** Committing a record of an older term by counting the replicas that hold it (Raft §5.4.2, "Figure 8") loses an acked record only with four terms: the record is written in term 1, another node writes in term 2, the first is re-elected in term 3 and commits the term-1 record by count, and the term-2 node is elected in term 4 and cuts it. With `BUG = "commit_old_term"` the spec passes `ReplicatedJournal.cfg` (two terms; 532,881 distinct), passes terms 1–3 with one record (143,605), and fails at four terms with one record (`ReplicatedJournalBrokenOldTerm.cfg`, that trace, in about a second). It was not run at terms 1–3 with two records (`ReplicatedJournalDeep.cfg`'s bound): an earlier attempt was stopped unfinished, so whether two records let it fail in three terms is not known. So the second CI bound is four terms with one record, which is cheap.

### What it does NOT show

- Anything about the C++ by itself: trace validation (below) checks the runs that were made, not every run.
- Liveness: that a promotion eventually succeeds, or that a replica catches up.
- Anything at scale: three nodes; two terms with two records, four terms with one, and three terms with two by hand.
- The report store, market data, checkpoints and snapshot transfer, membership change, and client behaviour, which the design covers in prose ([HighAvailability.md](HighAvailability.md) §5.5–§7).

### Trace validation of the quorum

With `OB_REPLICATION_TRACE` set, a node writes a line for each protocol step it takes. `spec/replication_trace.py` puts three nodes' files in one order, each line after what caused it (host clock where nothing did), and TLC runs `spec/TraceReplicatedJournal.tla`, in which a step fires only as the `ReplicatedJournalVote.tla` action the line names, with its arguments. A step the spec cannot take stops TLC. A run is cut into windows of 40 lines, numbered from their own smallest index; each must end in the state the next begins in, so together they are one behaviour. `scripts/chaos_ha.sh` does this after every run: seed 2's five minutes of faults are 89,238 lines, and all are steps of the spec (2026-12-23, on the dev box).

Its self-test (in `tla.yml`) takes a hand-written run with a deposed primary, a cut, three kills and a replaced node, and must refuse 22 falsified copies, among them a commit nobody acknowledged, a vote for a shorter journal, a cut that was not made, a restart in an older term and a witness that writes an order.

**What it does not show.** Only steps the code says it took: a step that leaves no line is caught when a later line disagrees with it. A kill can lose the last line, so what the restart reports, its length and term, supplies that step. A node replaced with a copy of the primary's journal (the harness does it when a checkpoint has passed a node, writes a `Copy` line and counts it in the summary) is taken as that primary sending it every record. A message delivered after its sender stepped down is taken as delivered before. The invariants about acknowledged records start again in each window.

## Spec Files

| File | Purpose |
|------|---------|
| `spec/MatchingEngine.tla` | Continuous price-time matching with STP, Modify and Replace (section above) |
| `spec/MatchingEngine.cfg` | The bounds CI checks (MaxOrders=3, MaxReplaces=1) |
| `spec/MatchingEngineDeep.cfg` | One price, MaxOrders=4: a fill reaches a level three deep |
| `spec/MatchingEngineDeepPrices.cfg` | Two prices, MaxOrders=4, MaxQty=2: three orders rest on two levels when a fourth arrives |
| `spec/MatchingEngineDeepBrokenSwap.cfg` | A fill swap-erases: fails at the deep bound, passes at `MatchingEngine.cfg` |
| `spec/TraceMatchingEngine.tla` | Trace validation: `MatchingEngine.tla` constrained to follow a recorded C++ trace (`tests/TraceValidationTest.cpp`) |
| `spec/MatchingEngineBroken*.cfg` | Seven non-vacuity variants, one injected bug each; CI requires each to fail on its property |
| `spec/MpscQueue.tla` | MPSC ring: no item invented or duplicated, per-producer FIFO, every item eventually consumed |
| `spec/MpscQueueBroken.cfg` | Non-vacuity variant: a slot is published before its item is written; CI requires `NoSpuriousItems` to fail |
| `spec/EngineConsumer.tla` | Worker loop wake-up protocol (`MatchingEngine::workerLoop`): no item invented or duplicated, every item eventually consumed, no lost wake-up (deadlock) |
| `spec/EngineConsumerBroken.cfg` | Non-vacuity variant: wake counter sampled after the empty check; CI requires `Deadlock reached` |
| `spec/SnapshotLocked.tla` | Torn-snapshot prevention: `getSnapshot` under `bookLock_` |
| `spec/SnapshotLockedBroken.cfg` | Non-vacuity variant: no lock; CI requires `SnapshotIsPointInTime` to fail |
| `spec/Auction.tla` | Session state machine through the enforced transition table, order admission per state, uncross (section above) |
| `spec/Auction.cfg`, `spec/AuctionBroken*.cfg` | The bounds CI checks; four broken variants CI requires to fail |
| `spec/Oco.tla` | OCO (one-cancels-other) atomicity — cancel sibling on fill. Library only |
| `spec/Oco.cfg` / `spec/OcoBroken.cfg` | Config + broken variant |
| `spec/Risk.tla` | Risk limit enforcement, two tiers: one Firm over Traders T1, T2. The tiers are library only |
| `spec/Risk.cfg` / `spec/RiskBroken.cfg` | Config + broken variant |
| `spec/ReplicatedJournal.tla` | The replicated journal of HighAvailability.md (section above) |
| `spec/ReplicatedJournal.cfg`, `spec/ReplicatedJournalTerms.cfg` | The two bounds CI checks |
| `spec/ReplicatedJournalVote.tla`, `spec/ReplicatedJournalVote*.cfg` | The same with the vote in steps and a witness's handover (top of this page) |
| `spec/ReplicatedJournalReplace.tla`, `spec/ReplicatedJournalReplace*.cfg` | That, with a voter that lost its disk and comes back empty. CI checks `ReplicatedJournalReplace.cfg`, and requires four broken variants and two that show what is reached to fail; `ReplicatedJournalReplaceTerms.cfg` is run by hand |
| `spec/TraceReplicatedJournal.tla`, `spec/replication_trace.py` | Trace validation: `ReplicatedJournalVote.tla` constrained to follow three nodes' traces |
| `spec/ReplicatedJournalDeep.cfg` | The deeper bound, run by hand |
| `spec/ReplicatedJournalBroken*.cfg` | Six non-vacuity variants, one per audit finding and one for the own-term commit rule; CI requires each to fail on its property |
| `spec/ReplicatedJournalWitness*.cfg` | Three witnesses; CI requires each invariant to fail |

## Oco and Risk

Each has a committed broken cfg, with one safety property's enforcement removed, that `tla.yml` requires to fail on that property, so the correct spec's pass is not vacuous for it. The bounds are small: the correct cfgs reach 800 (Risk) and 198 (Oco) distinct states. Of what they model, `OrderEngine` runs only Risk's position ledger (Scope, above). <!-- claim:tla-small-specs -->

| Spec | Property Verified | Broken Variant |
|------|------------------|----------------|
| `Oco.tla` | When one leg of an OCO pair fills, the sibling is cancelled before any further fills; no double-fill | Removing sibling-cancel action → TLC finds a double-fill state |
| `Risk.tla` | Neither tier is breached: `FirmWithinCap`, `TradersWithinCap`, `FirmIsSumOfTraders` — two tiers (Firm over Traders), not four | `BROKEN_NO_FIRM_AGG` (drop the firm-aggregate check) → `FirmWithinCap` violated |

## Reproducing

```bash
cd spec/
# MatchingEngine at the CI bounds (a few minutes):
./check.sh MatchingEngine
# Each broken variant must fail with its property's counterexample, e.g.
# "Action property PricePriority is violated":
./check.sh MatchingEngine MatchingEngineBrokenPrice.cfg
```

Expected output for the correct cfgs: `Model checking completed. No error has been found.`

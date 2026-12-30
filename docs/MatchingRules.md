# Matching Rules

The matching semantics of this engine, written as a venue rulebook rather than a code
walkthrough. Every rule is stated first in plain language; the `file:line` evidence sits
underneath it. A reader who does not read C++ should be able to follow the rules; a reader
who wants to reimplement the engine should be able to do so from this text without opening
`OrderBook.cpp`. That is the bar this document is written to.

**Written against commit `05ea604`.** Line references are exact at that commit and nowhere
else. If you are reading this at a later commit and a citation looks wrong, the citation is
wrong — check the code, then fix this document.

## How to read the status labels

Each rule carries one:

| Label | Meaning |
|---|---|
| **Deliberate — commented and pinned** | The code explains the choice *and* a test fails if it changes. |
| **Deliberate — commented, not pinned** | The code explains the choice. No test would catch a regression. |
| **Undocumented — no test pins this, may be incidental** | The code makes a choice, nothing says why, nothing would notice if it changed. It may be a considered decision whose rationale was never written down, or it may be whatever fell out of the implementation. **From reading the code you cannot tell which.** |
| **Known defect** | Flagged in [§10](#10-suspected-defects). Documented here so the rulebook does not launder it into a rule. |

Where a rule's behaviour genuinely cannot be determined by reading the source — because it
depends on container iteration order or on a race — this document says so instead of
guessing.

## Summary of the seven questions

| # | Question | Answer in one line | Status |
|---|---|---|---|
| 1 | Iceberg under pro-rata | Allocation weight is the **displayed slice**; the refreshed slice **keeps** its list position | Deliberate — commented and pinned ([§3](#3-iceberg-orders)) |
| 2 | STP during allocation | Resolved in a **pre-pass before** allocation; any removal **restarts** the level and re-derives every ratio | Deliberate — commented and pinned ([§4](#4-self-trade-prevention)) |
| 3 | Stop cascades | No second-level election in one sweep; fan-out capped at 64, the rest **latched and deferred** | Deliberate — commented and pinned ([§5](#5-stop-stop-limit-and-market-if-touched)) |
| 4 | Trailing stops / pegs | Full linear rescan of **every** trailing stop and **every** peg on **every** order submission and repriced replace; a repegged order **loses** time priority | Undocumented — no test pins the complexity or the priority loss ([§6](#6-trailing-stops-and-pegged-orders)) |
| 5 | Auction uncross | max volume → min imbalance → nearest reference price → market pressure | Deliberate — commented, thinly pinned ([§7](#7-auctions-and-the-volatility-uncross)) |
| 6 | GTD expiry | **Full linear scan** of the order table, on a **1 Hz background thread**, under the book lock | Undocumented — no test pins the mechanism or its cost ([§8](#8-time-in-force-and-expiry)) |
| 7 | Price type | `int64_t` integer ticks, 4 implied decimals | Deliberate — commented and pinned ([§1](#1-prices-quantities-and-arithmetic)) |

---

## 1. Prices, quantities and arithmetic

### Rule 1.1 — Prices are 64-bit signed integers on a fixed tick grid

A price is an `int64_t` count of ticks. There are 10,000 ticks to one currency unit, so
prices carry exactly four implied decimal places. A price of `1000000` means 100.0000.
There is no floating-point price anywhere in the engine: no price is stored, compared,
matched, published or journalled as a `double`.

> `include/Types.h:10` — `using Price = int64_t;`
> `include/Types.h:202` — `constexpr int64_t PRICE_PRECISION = 10000;`
> `include/Types.h:217,221` — `toDouble()` / `toPrice()` exist for **test and display
> convenience only**; nothing on the matching path calls them.

Quantities are `uint64_t` whole units (`include/Types.h:11`). Order notional is computed in
`__int128` and scaled back down by `PRICE_PRECISION`, because `price × qty` overflows
`int64_t` at venue scale and signed overflow wraps negative — which silently *passes* a risk
cap rather than failing it.

> `include/Types.h:213-215` — `constexpr __int128 orderNotional(Price, Quantity)`

An order with no limit is valued at the highest price it can trade at (STP-12): a `Market` or
`MOC` buy at the collar (Rule 9.5), a sell at the opposite touch; a `Stop` or `MIT` from its
trigger the same way; a `StopLimit` at its limit; a `TrailingStop` at its trigger as parked,
which is always a trail away from the last print. A `Stop` or `MIT` whose trigger the last print
already reached is parked like any other, and the next order the book takes in continuous
trading elects it at whatever the market then is, so it is valued as a market order when that is
more.
With the collar off, or nothing on the opposite side, a market order is valued at the reference
price (the nearest quote before the first print), except that a buy with the collar off is
valued at what the resting asks charge for its quantity when that is more: each level it reaches
at its own price, hidden size and iceberg reserve included, its own and expired asks left out,
rounded up per unit; in a call period, and for an `MOC`, all of it at the deepest price it
needs, since a cross prints at one price. A sell with the collar off is valued at the best bid
when that is above the reference. The value is taken once, at admission: a `Stop` or `MIT`
elected later is not valued again, and can cost more than a cap by then. Replay runs a
participant's cap on journaled orders again, and there keeps the reference price and the trigger,
which are never above the live value, so a journal written before the book was counted replays as
it did. Orders past their expiry are cancelled before the order is valued, as they are ahead of
its record, so replay values it from the same book. The engine's fat-finger cap falls back to its own reference (`setReferencePrice` or the
last trade). An order with no price at all is refused by a notional cap rather than valued at 0,
which is what every cap used to read for it. The engine's fat-finger cap for these orders runs
on the book's thread, so on the async path the order is acknowledged and then rejected by the
worker.

> `OrderBook::notionalPrice`, `MatchingEngine::checkBookValuedNotional`; pinned by
> `tests/MarketNotionalTest.cpp`

**Status: Deliberate — commented and pinned.** The `__int128` widening carries its own
rationale comment and the tick-grid choice is load-bearing across the wire protocols.

### Rule 1.2 — The only doubles near a price are percentage configuration values

Four `double`s exist in the matching translation unit. None of them is a price, and none of
them is ever stored as one:

| Value | Where | What it is |
|---|---|---|
| `cbThreshold_` | `include/OrderBook.h:957` | Circuit-breaker threshold, default 0.05 (5%) |
| `priceBandPct_` | `include/OrderBook.h:958` | Price-band half-width, 0 = disabled |
| `marketProtectionPct_` | `include/OrderBook.h:959` | Market-order sweep collar, default 0.05 (5%), 0 = disabled |
| `vwap_` | `include/OrderBook.h:948` | Session VWAP — an analytics output, never an input to matching |

Each is used in exactly one shape: multiply an `int64_t` reference price by the percentage,
truncate the product back to `Price`, and compare integers from then on.

> `src/OrderBook.cpp:375-377` and `src/OrderBook.cpp:604-606` — price band. Both sites carry
> the comment *"Use integer math against an absolute deviation rather than floating-point
> ratio to keep the check exact at the tick grid and stable under hot-loop reordering."*
> `src/OrderBook.cpp:1137-1138` — market-order protection bound, same shape.

The one genuine floating-point **ratio** is the circuit-breaker deviation. Both its operands
are `int64_t`; the division to a ratio is the only floating-point step, and its result is
compared against a `double` threshold and then discarded:

> `src/OrderBook.cpp:342` —
> `double deviation = std::abs(static_cast<double>(price - referencePrice_)) / referencePrice_;`

**Status: Deliberate — commented.** The price-band sites explain why they avoid the ratio
form; the breaker site does not, and is the one remaining ratio comparison.

### Rule 1.3 — Pro-rata allocation weight is computed in double precision

The proportional share each resting order receives at a price level is computed as a
`double` and truncated toward zero. The DMM/LMM floor is likewise a `double` multiply,
rounded half-up.

> `src/OrderBook.cpp:1562-1564` —
> `share = static_cast<Quantity>(static_cast<double>(avail) / totalLevelQty * toFill)`
> `src/OrderBook.cpp:1579` — `floor = static_cast<Quantity>(avail * DMM_FLOOR_PCT + 0.5)`

This is a **quantity**, not a price, so it does not compromise Rule 1.1. It does mean
allocation is only exact while quantities stay below 2^53. At realistic venue sizes that is
not reachable; the engine does not check it.

**Status: Undocumented — no test pins this, may be incidental.** No comment explains why
the share is computed in floating point rather than as `avail * toFill / totalLevelQty` in
`__int128`, which would be exact and is the form used elsewhere in the file for notional.

### Rule 1.4 — Each book rests orders only inside one fixed price range

Each side of a book is a `FlatPriceMap`, an array of 200,001 one-tick slots, so a book can hold
prices in one fixed range of at most that width. The range is set once:

- **Configured.** `OrderBook::setPriceRange(min, max)` sets it before the first order rests
  (`std::logic_error` over resting orders, `std::invalid_argument` for a range the map cannot
  hold). `OrderEngine` sets every symbol's range from `instrument.<id>.min_price` / `max_price`
  before it replays the journal, and refuses to boot when a symbol has no range unless started
  with `--no-price-band`, or when a range is wider than the map holds (200,000 ticks of 0.0001,
  i.e. 20.0000; the tick is fixed, there is no per-instrument tick size).
- **Anchored.** A book with no configured range centres one on the first price that rests, and
  never moves it. This is what a book gets in `OrderEngine` only under `--no-price-band`
  (`OB_NO_PRICE_BAND=1`) for a symbol the config gives no range, and in the library unless the
  owner calls `setPriceRange`. The anchor outlives the orders that set it,
  and a checkpoint carries it (in the book's `Counters` record, written before the orders), so a
  restart restores it before putting any order back. It used to re-anchor on the first order
  restored — the best bid — and an order the live range held no longer fitted (JOURNAL-2). A
  range configured at the restart wins over a carried anchor.

With a configured range, an order priced outside it is rejected with `OutOfPriceRange` at
admission, before the ack: `Limit`, `IOC`, `FOK`, `PostOnly`, `Iceberg`, `Hidden` and `LOC` on
their `price`, `StopLimit` on its `stopLimitPrice`. A replace of a `Limit`, `PostOnly`,
`Iceberg`, `Hidden` or released `LOC` order to a price outside it is refused the same way, and
the order keeps resting. Everywhere else — a trailing stop's limit (it moves with its trigger), a
peg's computed price, and every order on an anchored book — the backstop is the insert
itself: a rest outside the range is reported `Rejected` (`OutOfPriceRange`) and then
`Cancelled`, after the ack and after any fills.

The anchored range used to be the only one. One participant's 1-tick bid picked the range for
the session, after which an order at a real price was `Accepted`, matched, `Rejected` and
`Cancelled`; an elected stop-limit outside it traded first; a replace outside it came off the
book and was cancelled; and a first order near `INT64_MAX` overflowed the range's upper end, so
the book refused that very order. The anchor now saturates instead (roadmap 1.6-F6, STP-8).

> `setPriceRange()`, `ensurePriceRange()`, `validateOrderRequest()` and `checkAdmission()` in
> `src/OrderBook.cpp`; the `instrument.<s>` loop in `src/main.cpp`

**Status: Deliberate — commented and pinned.** `tests/PriceRangeTest.cpp`;
`EngineRequiresPriceBandTest` (`tests/engine_requires_price_band.sh`) runs the real
`OrderEngine`. This range is not the percentage price band of Rule 7.5.

---

## 2. The two matching algorithms

### Rule 2.1 — Each symbol selects one algorithm; it is not per-order and not per-level

A book is either price-time FIFO or pro-rata for its whole life. The algorithm is chosen at
book construction or by `setMatchAlgorithm`, and the same branch selects it at every match
entry point.

> `include/Types.h:187-190` — `enum class MatchAlgorithm { PriceTime, ProRata }`
> `src/OrderBook.cpp:1023-1026` — the branch in `addOrder`
> `src/OrderBook.cpp:2093-2096` — the same branch in `cancelReplace`

### Rule 2.2 — Price priority is absolute in both algorithms

Both algorithms consume the opposite book strictly one price level at a time, best first,
and stop the moment the next best level is worse than the incoming order's limit. Neither
algorithm ever allocates across two price levels simultaneously.

> `src/OrderBook.cpp:1269-1275` (price-time) and `src/OrderBook.cpp:1469-1474` (pro-rata)

### Rule 2.3 — Within a price level, price-time is strict FIFO by book-entry time

A level is an intrusive doubly-linked list. Entry appends to the tail
(`include/FlatPriceMap.h:146,151` → `OrderList::push_back`). Matching takes the head. There
is no size priority, no top-of-book allocation, no matching-event pro-rata component.

### Rule 2.4 — Within a price level, pro-rata allocates by available quantity, with a market-maker floor

Pro-rata at one level runs in this exact order:

1. **STP pre-pass** (see [§4](#4-self-trade-prevention)). If it removed or reduced anything,
   abandon everything computed so far and restart at step 2 from the new book state.
2. Sum the **available** quantity of every order at the level. Available means the displayed
   slice for an iceberg and the full leaves for everything else (`src/OrderBook.cpp:1541-1544`).
3. `toFill = min(incoming leaves, level total)` (`src/OrderBook.cpp:1551`).
4. For **every** order at the level in list order, `share = floor(available / total × toFill)`.
   This used to stop at the first 1024 orders — see [defect B1](#b1--pro-rata-silently-allocates-only-the-first-1024-orders-at-a-level-fixed).
5. **DMM/LMM floor.** Any order whose owner is a Designated or Lead Market Maker is topped up
   to at least 40% of its available quantity (capped at `toFill`). The top-up is *taken from*
   Regular participants' allocations, first-come in list order, and does not create new
   volume (`src/OrderBook.cpp:1569-1596`).
6. **Rounding remainder.** `toFill − Σ shares` is distributed in two passes: DMM/LMM first, in
   list order, then Regular, in list order (`src/OrderBook.cpp:1598-1619`). This is the only
   point at which queue position affects a pro-rata outcome.
7. Execute every non-zero allocation. Zero allocations produce no trade and no message
   (`src/OrderBook.cpp:1625-1626`).

> The 40% floor is `src/OrderBook.cpp:1573` — `static constexpr double DMM_FLOOR_PCT = 0.40;`

**Status: Deliberate — pinned, partly uncommented.** The mechanics are pinned by
`tests/TestLmmDmmAllocation.cpp` (DMM floor, large and small incoming, Regular-only
regression) and `tests/ManualTest.cpp:866`. But the **40% figure itself** carries no comment
and no citation to any venue's published floor. It is a magic number with a test around it,
which pins the behaviour without justifying the value.

**How venues specify it.** A guaranteed market-maker allocation ahead of the pro-rata
distribution is standard — CME's matching algorithms include an LMM/"Top Order" allocation
step, and several venues publish DMM guarantees. I do not know of a venue that publishes
exactly 40%, and I am not going to assert one. Treat 40% as this engine's own parameter.

### Rule 2.5 — A fill's trade is delivered before either side's order update

For each fill, the listener receives the `Trade` before the buyer's or the seller's
`OrderUpdate`. So an `OrderUpdate`'s `filledQty` never exceeds the sum of the trades already
delivered for that order. This holds on every path that fills: both algorithms, iceberg
slices, elected stops and MITs, a replace that trades, the auction uncross, and a sweep cut
short by STP or the market-protection collar. Price-time batches its trades, so it flushes
them before a maker's `Filled`. Until GTDIFF-7 it did not, and a maker's owner heard `Filled`
before the trade.

**Status: Deliberate — commented and pinned.** Pinned by `tests/EventOrderTest.cpp` (every
path above) and by `tests/WideDifferentialFuzz.cpp`, which checks each report against the
trades delivered before it.

### Rule 2.6 — On the order port, the owner hears every fill and every status change, once durable

`OrderEngine`'s order port forwards what the book emits to the order's owner: a
`TradeNotification` per fill to the aggressor and to each maker (the execution, the order's
cumulative and leaves, the trade id; the contra side's order and participant are zeroed), and an
`OrderUpdateNotification` per status change (`Accepted`; `Cancelled` for an IOC, FOK or Market
remainder, an expiry, a kill switch or a session end; `CancelledBySTP`; `Rejected` for a new
order the book refused after its Ack). Rule 2.5's order holds on the wire. The owner is the
participant in the order's scoped id; every session whose credential covers it, or that has
claimed it with authentication off, receives the report. A participant with no live session
is counted (`gateway_reports_undelivered_total`) and, without a report store, never told.
With one (`--report-store`), each participant's reports are numbered from 1 with no gaps and
stored and synced before any socket sees them; a session that resumes after N is sent N+1
onward, in order, before any live report of that participant, and a drop-copy session hears
every participant its credential covers and may send no order (Runbook §8, "Report streams").

A request's reports, and the market data it produced, leave only after its journal entries
are durable; if the journal refused them, nothing about that request is ever shown. This holds
for what the engine does on its own too: in async mode every change to a book, the kill,
expiry and session-end DAY sweeps included, runs as a request on the book's worker (only the
owning worker mutates a book), so its cancels are released by that worker's step end, after
the sync that covers their records. The session-end sweep used to cancel on the caller's
thread, and under `GroupCommit` a worker's step end could release one of its cancels before
the record was synced (pinned by `tests/DaySweepWorkerTest.cpp`). A session
whose unread output reaches 1 MiB is disconnected, or, with a report store, one that takes nothing
it is owed for 60 s; matching never waits for it.

A cancel, modify or replace is answered Ack once the worker has run it, whatever it decided;
the outcome follows as an `OrderUpdateNotification`. A modify or replace that took effect
restates the order: its status, cumulative and new leaves, with no reject reason. A cancel that
took effect is its `Cancelled`. A refusal carries the order's unchanged status, cumulative and
leaves and the reason (`InvalidQuantity`, a risk or band reason, ...); a request naming no live
order of the requester's is `Rejected` with `OrderNotFound`. A resting order shrunk by
`DecreaseAndCancel` is restated the same way, in its own status with its new leaves. A
replace that took effect is restated by the book itself, before the sweep its new price may
cause, so a crossing replace's own fills count down from the new leaves. Refusals and "no such
order" are told by the engine and carry sequence id 0.

A stop, stop-limit, MIT or trailing stop that is elected is reported once, as `Triggered` with
its cumulative and leaves, when the election is latched and before any fill it makes; an
election deferred by the execution budget or by a non-Continuous state is reported then too
(Rule 5.6). `Triggered` is not terminal and is not an execution.

**Status: Deliberate — pinned** by `tests/GatewayExecutionReportTest.cpp` and the crossing
rounds of `tests/CrashRecoveryE2ETest.cpp`; report streams by
`tests/GatewayReportReplayTest.cpp` and `tests/OrderEngineDropCopyTest.cpp`. Sync-mode
`TcpGateway` sends no reports.

### Rule 2.7 — Once the journal halts, no book changes

A journal halts on a real write or sync error (a full disk, `EFBIG`, `EIO`) and writes nothing
more. From then on nothing changes any book, because nothing could be recorded and a restart
would undo it:

- new orders, cancels, modifies and replaces are refused with `JournalHalted`, at admission and
  again on the worker for anything queued before the halt;
- the kill switch is refused as well: it cancels nothing, and the order port answers it
  `JournalHalted` rather than Ack. Since nothing can trade while halted, it is not needed;
- expiry sweeps, the DAY sweep at session end, session transitions, uncrosses and the
  volatility-auction reopening cross are suspended;
- an engine-initiated cancel (kill, DAY, OCO sibling) is journaled before it is applied, so a
  sweep the halt interrupts stops with the book still matching the disk.

Every change to a book is recorded before it is applied, so the request whose own record fails
changes nothing either, and the book in memory is the book a restart builds from the journal:

- a new order, a cancel, a modify, a cancel-replace, a session transition (the open and the
  close with their crosses, the close's on-close releases and cancels, a halt and its resume,
  the volatility reopen, a session's PreOpen) and an uncross, on both engines: the book runs
  every refusal check (for a transition, the session table), then calls the engine's
  write-ahead hook (`OrderBook::RecordFn`) under its lock, and only a record that stands lets it
  change anything. A refused record leaves the book exactly as it was: no order, no fill, no
  flip, no cross, no election, no `onTradingState`, and a replace's reserved growth given
  back. A new order is answered `JournalHalted`; on the order port its `Accepted` is followed
  by `Rejected` with that reason, as a FOK refusal is;
- an operation that can trade (a new order, a replace, a transition, an uncross) first cancels
  every order due on its expiry clock, each cancel recorded before it is applied, then writes
  its own record, then applies without reading the clock again, exactly as replay applies it
  (Rule 8.3). A refused cancel record refuses the operation; the cancels before it stand,
  because the disk has them;
- an expiry sweep records each expiry before it applies it and stops at the first refused
  record, as the DAY and kill sweeps do;
- a breaker trip is recorded after the operation that tripped it, where replay, which
  re-trips it from that operation's own record, ignores it (Rule 7.4), so a refused trip record changes nothing a restart does not rebuild.

This is exact under `Immediate` sync (`OrderEngine --journal-sync immediate`): every record
is on disk before the operation behind it is applied. Under `GroupCommit` (the library's and
`OrderEngine`'s default) a record is accepted into a batch, the operation is applied, and the
batch is written later; a batch whose write or sync fails is cut from the file whole, so the
operations in it stay applied in memory until restart (nothing they produced is shown,
nothing can act on them, and the order port answers each Error, `JournalHalted`).

Reads while halted: the admin port's views of a book (`/book`, `/audit`, `/auction`) still
answer 503 `{"status":"journal_halted"}`. Under `Immediate` the book in memory is now the book
on disk, but under `GroupCommit` it can be ahead by the failed batch, and a halted engine is an
incident whose book no request can change: a view of it is easy to mistake for a live market.
`/health`, `/metrics` and `/journal/head` still answer. The library's
`MatchingEngine::getSnapshot` serves the book as it stands in memory; an in-process caller
asks `getJournal()->halted()` to know it is halted.

**Status: Deliberate — pinned** by `tests/JournalHaltTest.cpp`,
`tests/JournalHaltFreezeTest.cpp`, `tests/JournalRecordBeforeEventTest.cpp` and
`tests/JournalWriteAheadTest.cpp` (a new order that rests, trades, meets an expired maker or
trips the breaker; PreOpen to Continuous; Continuous to PostClose; the opening uncross; the
volatility reopen; an expiry sweep halted after its first cancel; each on both engines, the
live book compared with the replayed one). Recovery is a
restart.

### Rule 2.8 — Market data behind the order port: state changes, and a snapshot after a loss

A book announces each change of its trading state to its listener
(`EventListener::onTradingState`, a `TradingStateUpdate` with the state left and the state
entered): once per change that happens, on every path (a transition, a halt and its resume, a
breaker trip, the volatility reopen, a session's PreOpen, the session end), under the book's
lock, after the flip. A transition that ends an auction announces itself after the cross's
fills and before what the new state does (the on-close release, the PostClose cancels, the
elections, which may trip the breaker again and announce that change next). A transition
the table refuses (Rule 7.7), and one to the state the book is already in, announce nothing.
Replay announces nothing. On the order port the change is released with the request that
made it, after its record is durable (Rule 2.6), in order with the book's other events; a
sync engine's durability gate holds it the same way.

The order port's report queue is bounded and drops an event when full, so the matching
thread never waits. A dropped event of a book whose market data runs behind the port leaves
that feed with a hole. The port then marks the book, and at the next step end of the book's
worker that is durable it cuts the book's displayed orders (bids then asks, best price first,
time priority within a level, each at its displayed size) and queues them as a
`BookSnapshotEvent` while still holding the book's lock. Every event of the book queued before
the snapshot happened before the cut and every one after it after, so the feed replaces its
book with the snapshot and carries on. A snapshot is never taken at a step end that is not
durable, and that step end's sync covers everything the cut shows, since only the book's worker
changes it and the worker is between requests (Rule 2.6), so it shows only what the disk holds;
after a refused write nothing is shown, snapshot included. If the snapshot cannot be queued
either, the book stays marked and the next durable step end tries again. A book whose worker
runs no further request is resynced at that worker's next expiry sweep, which `OrderEngine`
runs every second. Execution reports lost to a full queue stay lost (Rule 2.6). The gateway
counts both (`snapshotsQueued()`, `booksAwaitingResync()`, next to `reportsDropped()`).

**Status: Deliberate — pinned** by `tests/TradingStateEventTest.cpp`,
`tests/DisplayedSnapshotTest.cpp` and `tests/GatewayFeedResyncTest.cpp`.

---

## 3. Iceberg orders

An iceberg carries a total quantity (`remainingQty`), a displayed slice (`visibleQty`), and
a refresh size (`displayQty`). Only the slice is public.

> `include/Order.h:47` (`visibleQty`), `include/Order.h:56` (`displayQty`)
> `include/Order.h:110-112` — `displayQuantity()`, the single definition of "what the market
> can see" for one order, shared by the L2 aggregation and the order-level feed.

### Rule 3.1 — An iceberg shows at least 1/100 of its size, or it is rejected

`RejectReason::InvalidDisplayQty` when `displayQty < ceil(qty / kMaxIcebergSlices)`
(`kMaxIcebergSlices = 100`), which includes a zero display. A replace that grows the total
past `displayQty * kMaxIcebergSlices` is refused the same way, since a replace does not change
the display. A display size larger than the order is clamped down rather than rejected.
The floor bounds the work one aggressor can cause against one iceberg to 100 slices; a
display of 1 on a total of 1,000,000 used to be a million trades under the book lock
(MATCH-19). Pinned by `tests/IcebergMinDisplayTest.cpp`.

> `src/OrderBook.cpp:533-537`

This is not cosmetic: a resting iceberg with `visibleQty == 0` makes `available == 0`, which
makes `fillQty == 0`, which makes `while (remainingQty > 0)` never terminate. The rejection
is the livelock guard, and it is what makes it safe to say that every resting iceberg has a
strictly positive slice.

**Status: Deliberate — commented and pinned.** `tests/CriticalFixesTest.cpp:360`.

### Rule 3.2 — Under BOTH algorithms, an iceberg trades on its displayed slice only

In continuous trading an incoming order can never consume more than the currently displayed
slice of an iceberg in a single fill, under either algorithm. In pro-rata the slice is also
the **allocation weight**: the hidden reserve contributes nothing to the level total and
nothing to the ratio.

> `src/OrderBook.cpp:1354-1355` (price-time: `available` is `visibleQty` for an iceberg)
> `src/OrderBook.cpp:1541-1544` (pro-rata: the level total sums `visibleQty` for an iceberg)
> `src/OrderBook.cpp:1560-1561` (pro-rata: so does each order's numerator)

This is the answer to "displayed or total?": **displayed, for both the fill cap and the
pro-rata weight.**

**Status: Deliberate — commented and pinned** by `tests/TestOrderBook.cpp:891`, whose
arithmetic (`iceberg = 100/150 × 11`) is only correct if the weight is the slice.

**How venues specify it.** Weighting a hidden reserve in pro-rata would defeat the purpose of
hiding it — the reserve would earn allocation it does not display — so displayed-quantity
weighting is the design that makes sense and is what I understand CME to do with native
iceberg display quantity. **I do not know Eurex's exact pro-rata iceberg weighting rule and
will not guess at it.** If this engine is ever pointed at a Eurex-style product, this is the
first rule to check against their rulebook.

### Rule 3.3 — When a slice refreshes, price-time sends it to the BACK of the queue

Under price-time FIFO, exhausting an iceberg's displayed slice causes the replenished slice
to be treated as a **new arrival**. It is unlinked from its position and appended to the tail
of its price level. Any order that arrived after the iceberg was originally placed, but
before the refresh, now fills ahead of it.

> `src/OrderBook.cpp:1410-1424` — `level->remove(bookOrder); level->push_back(bookOrder);`

**Status: Deliberate — commented and pinned.** The code cites the convention by name, and
`tests/TestOrderBook.cpp:853` (`IcebergPriority_PriceTime_LosesPriorityOnRefresh`) fails if
the two lines above are removed.

A checkpoint keeps what is left of the slice on show (a Snapshot record flagged
`SNAPSHOT_ICEBERG_SLICE` carries it in `stopLimitPrice`); re-adding the order used to show a
fresh slice, so the next aggressor took more from the iceberg before reaching the orders queued
behind it (`tests/CheckpointIcebergSliceTest.cpp`).

**How venues specify it.** Back-of-queue on refresh is the near-universal convention for
price-time books — NYSE, Nasdaq reserve orders, LSE and Eurex iceberg all treat a refreshed
slice as a new order for time priority. This engine matches that.

### Rule 3.4 — When a slice refreshes, pro-rata KEEPS its position

Under pro-rata, the slice is replenished **in place**. The order does not move in the level
list.

> `src/OrderBook.cpp:1665-1683`

The engine's stated reasoning: pro-rata allocates by volume weight, not by time, so list
position affects nothing except the rounding-remainder distribution (Rule 2.4 step 6). An
iceberg therefore participates continuously in proportional allocation for as long as hidden
quantity remains.

**Status: Deliberate — commented and pinned** by `tests/TestOrderBook.cpp:891`
(`IcebergPriority_ProRata_KeepsPriorityOnRefresh`), which is constructed specifically so that
the *rounding remainder* is the discriminator: the iceberg's extra +1 lot is only earned if it
is still in front.

**How venues specify it.** CME and Eurex do answer this differently, which is exactly why it
needed writing down. The code comment asserts this is "CME-style". I am confident the general
principle is sound — under a purely volume-weighted algorithm, queue position is nearly
meaningless, so re-queuing a refresh would be a distinction without a difference — but **I am
not certain this matches CME's published iceberg rule verbatim**, and the code cites no
rulebook. Treat the *principle* as well-founded and the *attribution* as unverified.

### Rule 3.5 — In an auction cross, an iceberg fills against its FULL remaining size

The uncross is the one place where the reserve is exposed. An auction fills against
`remainingQty`, not `visibleQty`, so a single cross can consume an iceberg's entire hidden
quantity at once. The slice is re-derived and re-announced after every fill so the public
feed can follow a fill that exceeded the slice it was displaying.

> `src/OrderBook.cpp:2497-2503` (`resliceIceberg`)
> `src/OrderBook.cpp:2594` — `fillQty = min({buyer->remainingQty, seller->remainingQty, remainingVolume})`
> `src/OrderBook.cpp:2810-2812` — price discovery likewise sums `remainingQty`, so hidden size
> counts toward the discovered volume and the published imbalance.

**Status: Deliberate — commented and pinned.** `tests/CriticalFixesTest.cpp:1100`.

**How venues specify it.** Full-size participation in an auction is the standard treatment —
an auction is a single-price event with no queue to protect, so hiding size from it serves no
purpose. This is consistent with how I understand Xetra/Eurex and the Nasdaq crosses to work.

---

## 4. Self-trade prevention

Detection is unconditional: two orders belong to the same participant, or they do not. The
configured mode selects the **action**, never whether prevention happens. There is no setting
that permits a self-cross, and the unconfigured default prevents.

> `src/OrderBook.cpp:401-405` — `checkSMP` is `incoming.participantId == resting.participantId`
> `include/SelfTradeProtection.h:32-43` — the five modes
> `include/SelfTradeProtection.h:102-111` — `isSelfTrade` ignores the mode entirely

| Mode | Action |
|---|---|
| `DefaultCancelIncoming` (0, unconfigured) | Cancel the incoming order |
| `CancelResting` (1) | Remove the resting order, incoming continues |
| `CancelIncoming` (2) | Cancel the incoming order, resting survives |
| `CancelBoth` (3) | Remove both |
| `DecreaseAndCancel` (4) | Reduce both orders by the smaller remaining quantity; cancel whichever reaches zero, and send a surviving resting order's owner an update with its new leaves in its own status (MR-7) (continuous trading; in an auction the older order is cancelled — see [B2](#b2--decreaseandcancel-never-decrements-the-incoming-order-fixed-in-continuous-trading)) |

### Rule 4.1 — An STP-cancelled order reports `CancelledBySTP`, never `Cancelled` and never `Filled`

A distinct terminal status exists precisely so an STP removal cannot be mistaken for either a
client cancel or an execution. Critically, `remainingQty` is **left intact** when the incoming
order is STP-cancelled: zeroing it made the order look fully filled, and it was reported as
executed in full. What an order executed is recorded in `cumQty` on every fill, never derived
from its size (see [rule 9.2](#rule-92--cancelreplace-loses-priority-on-a-price-change-or-a-same-size-re-add-keeps-it-on-a-shrink)).

> `include/Types.h:50-60` — why the status exists
> `include/Types.h:64-71` — `isExecution()`, the single predicate for "did this order trade?"
> `src/OrderBook.cpp` `stpCancelRestingOrder` — shared by all three matching paths
> `src/OrderBook.cpp` `finalizeIfStpCancelled`

An order that traded against *other* participants before hitting the self-cross also reports
`CancelledBySTP`, a terminal status, with `cumQty` carrying its genuine executed quantity: it
used to report `PartiallyFilled` with nothing left, a status that never closes (GTDIFF-4,
`finalizeIfStpCancelled`).

**Status: Deliberate — commented and pinned.** `tests/StpSemanticsTest.cpp` covers all five
modes on all three paths.

### Rule 4.2 — Under pro-rata, STP is resolved BEFORE allocation, and any removal re-runs the allocation

This is the answer to question 2. **The engine re-runs allocation over the surviving makers;
it does not proceed with the original ratios.**

The mechanism: before any arithmetic, pro-rata walks the entire best level applying STP to
every same-participant order it finds. If that pass removed or reduced anything, it sets
`levelChanged` and `continue`s the outer loop — which discards every computed total, ratio
and remainder and recomputes them from the post-STP book. If the level was emptied entirely,
the same `continue` picks up the next best price.

> `src/OrderBook.cpp:1478-1538` — the pre-pass
> `src/OrderBook.cpp:1533-1537` — *"Quantities at this level moved: restart the outer loop so
> the level totals and allocations are computed from the new state."*

Two properties fall out of doing it first rather than inline:

- **Nothing stale.** No maker can be allocated a share derived from a level total that
  included an order STP subsequently removed.
- **No use-after-free.** Removing a resting order mid-allocation-walk would free the node
  whose `->next` the loop is about to read. The pre-pass reads `o->next` before any teardown
  (`src/OrderBook.cpp:1493`).

**Status: Deliberate — commented and pinned.**
`tests/StpSemanticsTest.cpp:363` (`CancelRestingRemovesMakerAndLetsTakerContinue`) is the
one that pins the re-run: the taker removes its own 60 lots and still fills 40 against the
other participant. An implementation that proceeded with the original ratios, or that
abandoned the sweep, fails it.

**How venues specify it.** CME, Nasdaq and Cboe all publish STP with cancel-newest /
cancel-oldest / cancel-both / decrement variants. I do not know of a venue that publishes
whether a mid-allocation STP event re-derives its pro-rata ratios — it is the kind of detail
that lives in a matching-engine specification rather than a public rulebook. **That is exactly
why the question was worth asking, and this engine's answer (re-run) is the one that produces
allocations consistent with the book that actually existed at match time.**

### Rule 4.3 — Under price-time, STP is resolved per fill, as the sweep reaches each order

The price-time path has no pre-pass and needs none: it takes one resting order at a time, so
there is no batch of ratios to invalidate. `CancelResting` and `DecreaseResting` `continue`
to the next resting order; every other action stops the sweep.

> `src/OrderBook.cpp:1288-1351`

The `switch` has **no `default:` case**, deliberately. A missing case is a `-Wswitch -Werror`
compile error rather than a new silent phantom fill (`src/OrderBook.cpp:1296-1301`).

The whole block is skipped on the common path by an O(1) per-participant occupancy counter
that answers "does this participant have *any* resting order in this book?" without a scan.
The counter can overcount (harmless extra STP pass) but never undercount, so a self-trade
cannot slip past it.

> `src/OrderBook.cpp:1143-1167`; parity between the counter and a brute-force rescan is
> asserted in `tests/StpOccupancyTest.cpp`.

### Rule 4.4 — In an auction cross, "incoming" means the later-arriving order

An auction has no aggressor — both orders were resting before the uncross — so
`CancelIncoming` / `CancelResting` have no literal referent. The engine maps "incoming" to
the **later-arriving** order, on the grounds that price-time is the auction's own ordering
and the newer order is the one that created the self-cross. Arrival is `Order::arrivalSeq`, a
per-book counter drawn when an order is admitted and again whenever it goes to the back of its
queue (a reprice, a growth, a peg move), so two orders never tie. It is a sequence, not a
clock: a journal replay regenerates it, and a checkpoint carries each order's value and the
counter, so a restarted engine resolves the same pair the same way. An order the book refuses
(a FOK screen refuses after allocating) and a replace it refuses give their sequence back,
since neither is journaled and a replay would otherwise number every later order differently. It was a wall-clock
`timestamp` that a checkpoint restore re-stamped in bids-then-asks order, which made every
restored bid older than every ask and cancelled the other leg (MIDS-1).

The pairs are resolved **before** price discovery, not as they meet in the cross, and only
pairs that can meet: **both orders executable at the clearing price** (priceless, or a limit
at or through it), as continuous STP fires only on orders that would trade. Since the price
depends on what is cut, the plan is a fixed point: discover the price without the orders cut
so far; per participant, walk its executable buys and sells most aggressive first (parked
market orders in arrival order, then limits in price-time order) and resolve each pair by the
owner's mode with this mapping; repeat until a pass cuts nothing. `DecreaseAndCancel` cuts the
older order, which is where the cross's repeated decrements always ended. The published
indicative already excludes these orders, and `uncross()` cancels them (`CancelledBySTP`)
before it discovers the price, so a participant's own buy and sell can no longer move the
print or inflate the paired volume (roadmap 1.8-H5, AUCT-3; this closed defect B3).

A pair that merely crosses itself is left alone (MIDS-5). The plan used to cut every pair
with bid ≥ ask: P's buy 10@101 and sell 100@99 under Q's buy 100@105 lost P's sell, and the
100-lot cross at 105 — where P's buy@101 cannot trade — became no cross. Now it prints. Any
two orders that meet in the cross are both executable at its price, so after the plan the
cross never meets a same-owner pair; the in-loop STP branch that guarded it was never
executed and is gone (an `assert` stands in its place).

The plan is made again after each order the cross cancels for its minimum (Rule 9.5), because
the price moves without it. It was made once: a pair that could meet only at the later price
traded with itself, or, if nothing else crossed, was left on the open book with its bid above
its ask.

> `planAuctionSelfCrosses()`, `arrivedNoEarlierThan()` and `stpCancelAuctionOrder()` in
> `src/OrderBook.cpp`

**Status: Deliberate — commented and pinned** (`tests/StpSemanticsTest.cpp`, auction section;
`tests/AuctionSelfCrossTest.cpp`; `tests/AuctionUncrossRulesTest.cpp`; the reference in
`tests/UncrossOracleTest.cpp`).

---

## 5. Stop, stop-limit and market-if-touched

### Rule 5.1 — Stops are parked, not booked. They are invisible until elected.

A `Stop`, `StopLimit` or `MIT` order never enters `bids_`/`asks_` on arrival. It is appended
to a flat array of armed stops and `addOrder` returns immediately — no matching, no market
data, no depth contribution.

> `src/OrderBook.cpp:824-829` (`parkNonMatchingOrder`)
> `include/OrderBook.h:878` — `FixedVector<Order*, 16384> stopOrders_;`

The arming capacity is 16,384 per book. A 16,385th stop is rejected with `CapacityExhausted`
before it is acked, as is an order that would overflow any other parked list (auction market
orders, on-close orders, trailing stops). It used to be acked and then dropped by an unchecked
`FixedVector::push_back`, leaving an order in no list (roadmap 1.8-H6, AUCT-6). `push_back` is
now `[[nodiscard]]`. Pinned by `tests/AuctionCapacityTest.cpp`.

Admission checks the trigger fields, not `price`. A `Stop`, `StopLimit` or `MIT` with
`stopPrice <= 0`, and a `StopLimit` with `stopLimitPrice <= 0`, is rejected with
`InvalidPrice` before it is acked. `price` is not a limit for any of the three (Rule 5.2), so
it is not checked. A sell stop at 0 could never fire, a buy stop at 0 fired on the next print,
and a `StopLimit` at `stopLimitPrice` 0 rested at 0 once elected. `Stop` used to elect a
`Limit` at its `price`, so a stop-market sent with price 0 swept the book to zero and rested
its remainder as an ask at 0; roadmap 0.12 refused price 0 instead, and 1.6-F2 (OTM-4) made
`Stop` a stop-market. Pinned by `tests/StopMarketTest.cpp`.

> `validateOrderRequest()` in `src/OrderBook.cpp`

### Rule 5.2 — Election tests

Evaluated, at or through the level, against the lowest and highest price the triggering
order printed. A sweep prints monotonically in the aggressor's direction, so its first and
last prints bound every price it traded: `low = min(first, last)`, `high = max(first, last)`.
An order that printed nothing leaves both at the last trade price.

| Type | Buy elects when | Sell elects when |
|---|---|---|
| `Stop`, `StopLimit` | `high ≥ stopPrice` | `low ≤ stopPrice` |
| `MIT` | `low ≤ stopPrice` | `high ≥ stopPrice` |

`MIT` is the favourable-direction mirror of a stop and carries its trigger in the same field.
Only the last print used to be tested. That is harmless for a stop, whose trigger lies in the
sweep's direction, but an `MIT` triggers against it: a buy sweeping 100 then 110 never elected
the buy `MIT` at 105 that its 100 print touched (roadmap 1.6-F3, MATCH-17; pinned by
`tests/StopSweepOrderTest.cpp`).

> `runTriggerSweeps()` and `checkStopOrders()` in `src/OrderBook.cpp`; `match()` and
> `matchProRata()` return the sweep's first print

On election the order's type is rewritten in place:

| Armed as | Becomes | At price |
|---|---|---|
| `Stop` | `Market` | — unfilled remainder is cancelled, never rested |
| `StopLimit` | `Limit` | `stopLimitPrice` |
| `MIT` | `Market` | — unfilled remainder is cancelled, never rested |

`Stop` is a stop-market; `StopLimit` is the priced form.

> `checkStopOrders()` in `src/OrderBook.cpp`

### Rule 5.3 — A triggered stop's own fill CANNOT elect another stop in the same sweep

`checkStopOrders(low, high)` takes the triggering order's low and high print **by value**
(Rule 5.2) and is called once per sweep, from `runTriggerSweeps()`. A stop that fires inside
the sweep updates `lastTradePrice_`, but the sweep continues to evaluate every remaining stop
against the prices it was called with. A second-level election therefore defers to the next
arriving order (or repriced replace, Rule 5.8).

> `checkStopOrders()` in `src/OrderBook.cpp` — the signature
> `runTriggerSweeps()` — its only call site, reached from `addOrder` and `cancelReplace`

A laddered book in which each stop's own fill would trip the next advances **exactly one
rung per incoming order**, however deep the ladder.

**Status: Deliberate — commented and pinned.**
`tests/StopCascadeBoundTest.cpp:173` (`testLadderDoesNotCascade`) asserts exactly 1 election
per order at a ladder depth of 256.

**How venues specify it.** CME does the opposite: a triggered stop's execution can elect
further stops within the same match event, and CME bounds the resulting cascade with
protection points and with Velocity Logic / Stop Logic reserved states rather than by
structurally forbidding the second level. This engine's choice is a different, simpler
design: cascades are impossible rather than bounded, at the cost of spreading a genuine
multi-level stop run across multiple incoming messages.

### Rule 5.4 — Fan-out within one sweep is capped at 64 executions; the rest are latched, not dropped

One print can elect every stop resting at or through that price. Each election runs a full
match plus book mutation plus market-data publish. Before the bound, one order into a book
with 10,000 co-located stops took **2.13 ms** against a 237 ns median.

The engine executes at most `kMaxStopExecutionsPerSweep = 64` elected stops inline per sweep.
`checkStopOrders` and `updateTrailingStops` each get their own budget of 64, so one incoming
order, or one repriced replace, can execute up to 128 elections in total.

> `include/OrderBook.h:645` — the constant, with the full measurement table at
> `include/OrderBook.h:612-644`
> `src/OrderBook.cpp:2277-2283` and `src/OrderBook.cpp:2367-2371` — the two budget checks

### Rule 5.5 — The election is latched BEFORE the budget is consulted

Order of operations, and it matters:

```
if (triggered) {
    order->isStopTriggered = true;        // latch first
    if (executed >= 64) { ++i; continue; } // then check budget
    ++executed;
    ... execute ...
}
```

> `src/OrderBook.cpp:2273-2284` (stops), `src/OrderBook.cpp:2363-2371` (trailing stops)

Because the latch happens first, the set of stops that were *elected* by a print is exactly
the set the print's price justified — independent of how many the engine had budget to run.
On every subsequent sweep the latch is read before the trigger test is re-evaluated
(`src/OrderBook.cpp:2250`, `src/OrderBook.cpp:2344`), so:

**A deferred stop is never un-elected.** If the market moves back through the trigger level
before the deferred stop gets its turn, it still fires. Without the latch the bound would
silently *cancel* stops rather than *defer* them.

**Status: Deliberate — commented and pinned.**
`tests/StopCascadeBoundTest.cpp:146` (`testDeferredStopsSurvivePriceRecovery`) prints back
above every trigger level after the budget runs out and asserts all of them still fire.
`tests/StopCascadeBoundTest.cpp:120` (`testFanOutIsBoundedAndNothingIsDropped`) asserts
exactly 64 fire on the first sweep and that the remainder drain in `ceil(N/64)` sweeps with
none lost. `tests/StopCascadeBoundTest.cpp:187` pins the identical bound on trailing stops.

### Rule 5.6 — What the owner of a deferred stop observes: nothing

This is the part a participant needs to know and the part the engine does not tell them.

- **The election is reported, once.** `OrderBook::latchElection` emits an order update with
  status `Triggered` when the latch goes from clear to set, whether the stop executes in this
  sweep or is deferred; the gateway passes it to the owner as an `OrderUpdateNotification`.
  A latch restored from a checkpoint is not reported again.
- **The order object still looks armed.** `getOrder()` returns it with `status == Accepted`
  (not touched by election) and `type` still `Stop`/`StopLimit`/`MIT` — the type is only
  rewritten at execution. The `Triggered` report is what tells the owner.
- **It remains cancellable, and a cancel wins.** A cancel arriving before the deferred
  execution removes the order and discards the election, silently
  (`src/OrderBook.cpp:1899` → `src/OrderBook.cpp:1863-1866`). The owner is never told their
  stop had already been elected.
- **Deferral is measured in sweeps, not in time.** The sweep runs from `addOrder`, for an
  order that reaches matching, from a `cancelReplace` that changes price, both in
  `Continuous`, and at every transition into `Continuous` (Rule 5.8). A newly parked stop or
  peg, a FOK rejected for liquidity, an order the `minQty` screen finalized, cancels,
  modifies, same-price replaces and expiry sweeps do **not** drain a backlog left by the
  execution budget; the next order or the next reopen does.

**Status: Deliberate — pinned** by `GatewayExecutionReportTest` (`elections`: the
`Triggered` report arrives before the elected stop's first fill).

### Rule 5.7 — Elections execute in arrival order

Stops elected by one print execute, and are deferred past the execution budget, in the order
they arrived. `stopOrders_` and `trailingStopOrders_` are flat arrays scanned from index 0, and
every removal — an execution, a cancel, an expiry — leaves with `FixedVector::erase_ordered`,
which shifts the rest down rather than moving the last element into the gap. So the array is
always in arrival order, and the first 64 elected are the 64 oldest. The pegged list is kept
the same way, so pegs that move together reprice, and queue at the new price, in arrival order.

They used to be swap-erased: after a single removal the newest stop sat in the oldest's slot and
sold first, at the best price, and the order was a permutation fixed by the history of removals,
not derivable from the book's public state. Journal replay and a checkpoint reproduced the
permutation, so restarts agreed with it; it was still not time priority.

The cost is an O(n) shift per removal (n at most 16384 pointers), paid on the election and
cancel paths only.

**Status: Deliberate — pinned.** `tests/StopSweepOrderTest.cpp`
(`electionsKeepArrivalOrderAfterARemoval`: stops, trailing stops and pegs after a cancel),
and `OrderBook::validateIntegrity` checks both stop lists are in arrival order, which
`tests/CheckpointEquivalenceTest.cpp` now runs on the live book after every operation.

### Rule 5.8 — Elections run after the triggering order is final

The stop, trailing-stop and peg sweeps (`runTriggerSweeps()`) run only once the order that
printed is finished: rested, filled, cancelled, or ended by self-trade prevention. `addOrder`
runs them after its finalize step, and so does a `cancelReplace` that changes price — the
repriced order is an aggressor and its prints elect stops like any other. Neither runs them in
`PreOpen` or an auction state (Rule 7.1).

Every transition into `Continuous` runs them too, after the reopening cross if there is one
(`setTradingStateLocked`): the open, the end of a volatility auction, a halt resumed into
`Continuous`. So a stop latched while the book could not execute it, and a stop the reopening
cross printed through, are elected at the reopen rather than at the next incoming order, and
pegs reprice against the book the cross left. Their prints face the band like any; if they trip
the breaker again the engine journals that trip after the transition, as it does for an
order's. Replay runs the same sweep at the same record.

So the aggressor's own report comes first: its rest or `Filled` update precedes the executions
of any stop it elected. The sweeps used to run between `match()` and the finalize step. A stop
elected by the incoming order's own print then matched a book that did not yet hold that
order's remainder, missed it, and rested; the remainder then rested through it, and nothing
matches two resting orders, so the book stayed crossed in `Continuous`. `cancelReplace` ran no
sweep at all, so a replace that printed through a trigger never elected it (roadmap 1.6-F3,
MATCH-5).

`OrderBook::validateIntegrity()` now refuses a crossed or locked book (best bid ≥ best ask) in
`Continuous`; the accumulation states, where crossing orders legitimately wait for the
uncross, pass.

> `runTriggerSweeps()`, its call sites in `addOrder`, `cancelReplace` and
> `setTradingStateLocked`, and
> `validateIntegrity()` in `src/OrderBook.cpp`

**Status: Deliberate — commented and pinned.** `tests/StopSweepOrderTest.cpp` (incoming-print
and replace elections), `tests/IntegrityOracleTest.cpp` (crossed and locked books),
`tests/PrintBandTest.cpp` (`LatchedElectionsAreCheckedWhenTheyFire`,
`TheOpeningCrossElectsAtTheOpen`: elections at the reopen).

---

## 6. Trailing stops and pegged orders

### Rule 6.1 — Every trailing stop is rescanned on every order submission, unconditionally

**This is the answer to "does the engine rescan every trailing order when the reference price
moves?" — it rescans them whether or not the reference moved.**

`updateTrailingStops` is called from `runTriggerSweeps()` (Rule 5.8), after every order that
reaches matching and every repriced replace, whenever the book has ever traded
(`lastTradePrice_ > 0`) — not when a trade occurs, not when the price changes. An order that
rests without matching, or that is cancelled because it could not rest, still pays for a full
linear walk of `trailingStopOrders_`.

> `runTriggerSweeps()` in `src/OrderBook.cpp` — the guard is `if (lastTradePrice_ > 0)`, nothing more
> `updateTrailingStops()` — the sweep

**Complexity per submitted order: O(T)** where T is the number of armed trailing stops, up to
the 16,384 array cap. The same is true of `checkStopOrders`: **O(S)** per submitted order,
which the code flags in its own ponytail comment as a *second* latency term, independent of
the execution bound:

> `src/OrderBook.cpp:2227-2235` — *"the scan is O(all resting stops) on every sweep, ~1.8 ns
> each here, so a full 16384-entry `stopOrders_` costs ~30 us of pure scanning whether or not
> anything is elected."*

The named upgrade path is to index the stop arrays by trigger price so a sweep touches only
the stops a print actually reached. It has not been done.

**Status: Deliberate — commented, not pinned.** The cost is measured and written down for
`checkStopOrders`; the identical cost for `updateTrailingStops` is not, and no test would
notice either becoming quadratic.

### Rule 6.2 — The trailing ratchet is one-way and is skipped once latched

A trailing stop parks with a reference: the last trade price, or its own `price` if the book
has not traded. Its `trailAmount` must lie inside `(0, reference)`, or it is rejected with
`InvalidPrice` at admission: a trail at or beyond the reference put the trigger, which is also
the elected limit, at or below zero, and a negative trail elected a buy at once at a negative
limit (roadmap 1.6-F2, OTM-4; pinned by `tests/StopMarketTest.cpp`).

For a sell trailing stop: each time the price makes a new high, `trailRefPrice` advances and
`stopPrice` becomes `trailRefPrice − trailAmount` (floored at zero, which the admission bound
keeps out of reach). The stop elects when the price falls to or through `stopPrice`. A buy
trailing stop is the mirror, ratcheting down. On election it becomes a `Limit` at `stopPrice`.

Each sweep tests the triggering order's first print and then the last, in the order they
traded, ratcheting and testing at each. A sell sweep printing 106 then 90 used to ratchet a
buy trailing stop's reference straight down to 90 without testing the 106 print against its
105 trigger (MATCH-17; pinned by `tests/StopSweepOrderTest.cpp`).

> `validateOrderRequest()`, `parkNonMatchingOrder()` and `updateTrailingStops()` in `src/OrderBook.cpp`

Once an election is latched, **the ratchet is skipped along with the trigger test**. This is
deliberate: a deferred election whose trail kept following the price could stop qualifying,
which would cancel it rather than defer it.

### Rule 6.3 — Stop elections feed trailing-stop elections within one submission, but not the reverse

An asymmetry worth stating because it is not obvious from either function:

```cpp
if (lastTradePrice_ > 0) {
    const Price last = lastTradePrice_;
    const Price first = firstPrint > 0 ? firstPrint : last;
    checkStopOrders(std::min(first, last), std::max(first, last));
    updateTrailingStops(first, lastTradePrice_);  // read AGAIN, after the above ran
}
```

> `runTriggerSweeps()` in `src/OrderBook.cpp`

`lastTradePrice_` is a member. `checkStopOrders` runs `match()` on each election, which
updates it. So **a trailing stop's second test is against the price after the stop cascade,
while ordinary stops were evaluated against the triggering order's prints only.** Trailing
stops therefore see one extra level of price propagation that ordinary stops do not, and there
is no reverse path — a trailing stop's fill cannot elect an ordinary stop until the next
submission.

**Status: Undocumented — no test pins this, may be incidental.** Nothing comments on the
re-read, and it is equally consistent with a deliberate one-way propagation and with nobody
having noticed that the second argument is evaluated later.

### Rule 6.4 — Every pegged order is repriced on every order submission, and a repeg loses time priority

`updatePeggedOrders` runs from `runTriggerSweeps()` (Rule 5.8) whenever any pegged order
exists, recomputing every peg's target from the current book:

| Peg type | Target |
|---|---|
| `MidPeg` | `mid + pegOffset`, where `mid = bb + (ba − bb)/2`, rounded toward the peg's own side (down for a buy, up for a sell) |
| `PrimaryPeg` | same-side touch `+ pegOffset` |

`bb` and `ba` are the best bid and ask **among orders that are not pegged**, so no peg,
itself included, moves its own reference. A peg with no reference (a `MidPeg` needs both
sides, a `PrimaryPeg` its own) keeps its price; at entry that is the order's `price`. The mid
rounds toward the peg's side so that a sell `MidPeg` on a one-tick spread lands on the ask,
not on the bid.

**A peg never trades on placement or reprice, only as a resting order.** At entry, a peg whose
target is at or through the opposite touch, or not above zero, is rejected with
`InvalidPrice`, as is a `pegOffset` beyond ±(2^32 − 1), which keeps `reference + offset` clear
of overflow. A reprice that reaches the opposite touch is clamped one tick behind it instead
of matching; one that would land at or below zero is skipped. (The opposite touch here is the
real best price on that side, pegs included.)

These rules are roadmap 1.6-F4 (STP-13). Before them, a `PrimaryPeg` buy +30000 on a
990000/1010000 market rested at 1020000, above the ask; a `PrimaryPeg` that counted itself as
the touch climbed one offset per later order; a `MidPeg` that counted itself in the mid
drifted; all three were crossed books ([B4](#b4--pegged-orders-can-rest-at-a-crossing-price-fixed)).
Roadmap 0.12 refused `Pegged` at admission until then.

> `bestNonPegPrice()`, `pegPrice()`, `behindOppositeTouch()`, `admitPeg()`,
> `restPeggedOrder()` and `updatePeggedOrders()` in `src/OrderBook.cpp`

**Complexity per sweep: O(P)**, P = number of resting pegs, cap 16,384, plus, for each peg, a
walk past any pegs resting at the touch to find the first non-pegged order (the code's
ponytail note names a per-side best-non-peg tracker as the upgrade path).

When a peg's target differs from its current price, the order is **removed from the book,
repriced, given a fresh arrival sequence, and re-inserted** — and insertion appends to the tail of
the destination level.

> `updatePeggedOrders()` — `removeFromBook` → `order->price = newPrice` →
> `order->arrivalSeq = nextArrival_++` → `addToBook`
> `include/FlatPriceMap.h:146,151` — insertion is `push_back`

**So yes: a repegged order loses time priority, every time it repegs.** A peg that follows a
moving touch is perpetually at the back of its queue.

The depth change is published as a `Delete` at the old price and an `Add` at the new one, so
incremental subscribers can follow it.

The sweep moves the pegs in `peggedOrders_` order, so pegs that land on one price queue in
that order, and a clamp sees the pegs moved before it at their new price. Removal keeps the
rest in order, as for stops (Rule 5.7), so that order is the pegs' arrival order, not the
level order. A checkpoint keeps it: each peg comes back at the price
it rested at, not re-pegged against a book still being restored, and a Snapshot record flagged
`SNAPSHOT_PEG_QUEUE` per peg, in sweep order, rebuilds the list
(`tests/CheckpointPeggedOrderTest.cpp`).

**Status: the pricing is deliberate — commented and pinned** (`tests/PegOrderTest.cpp`:
through-the-touch reject, no ratchet, no mid drift, the clamp, the rounding;
`tests/OrderTypeAdmissionTest.cpp`). The offset bound is commented, not pinned. **The priority
loss is undocumented — no test pins it, may be incidental.** The comment in
`updatePeggedOrders()` explains why the *market-data events* are published; nothing explains
or pins the *priority* consequence.

**How venues specify it.** Losing priority on a reprice is the common treatment — a repeg is
a new price, and price-time priority is defined per price level, so there is nowhere for the
old priority to live. I do not know of a venue that publishes a "sticky priority across
repegs" rule, and this engine's behaviour is unsurprising. What is unusual is the *trigger*:
see Rule 6.5.

### Rule 6.5 — Pegs only follow the market when an order arrives or is repriced

`updatePeggedOrders` is called only from `runTriggerSweeps()`, which runs after an order that
reaches matching in `addOrder` and after a `cancelReplace` that changes price, in `Continuous`
(Rule 5.8). It is **not** called from `cancelOrder`, `modifyOrder`, a same-price
`cancelReplace`, `expireOrders`, `uncross` or the kill switch, nor when the arriving order is
itself a peg or a parked stop.

> `runTriggerSweeps()` in `src/OrderBook.cpp` — the sole call site

So a cancel that removes the best bid moves the touch, and every primary-pegged buy is now
pegged to a price that no longer exists — until some unrelated order is submitted or
repriced. In a quiet book that can be an arbitrarily long time. A cancel only widens the
spread, so the stale peg is left behind the market, not through it.

> `tests/MarketDataL2ReconstructionTest.cpp:219` acknowledges this in passing:
> *"updatePeggedOrders runs on the NEXT submission"*.

**Status: Undocumented — no test pins this, may be incidental.** One test comment notices the
behaviour while testing something else. Nothing asserts it, and nothing explains it. This is
the rule most likely to surprise a participant.

---

## 7. Auctions and the volatility uncross

### Rule 7.1 — Auction states accumulate; they do not match

`PreOpen`, `AuctionOpen`, `AuctionClose` and `VolatilityAuction` all admit orders into the
book without running continuous matching. All trades are produced by a single `uncross()` at
the session boundary, at one price.

Nothing else matches in these states. An arriving order does not run the stop / trailing-stop
sweep, so a stop is not elected on the stale last print and matched mid-auction; a
`cancelReplace` that crosses rests at its new price and waits for the uncross. Both used to
print continuous trades during the call period (roadmap 1.8-H4, MATCH-6).

Leaving an accumulation state for `Continuous` or `PostClose` runs `uncross()` first, under
the same book lock as the flip: the flip *is* the opening, reopening or closing cross. The open
used to be two calls — `uncross`, then a `setTradingState(Continuous)` that only assigned the
field — and orders arriving between them reached continuous trading crossed, or parked as
market orders until the close (AUCT-4, MATCH-12, TLA-3). `SessionScheduler` now issues the
flip alone. Entering `Halted` does not cross. Pinned by `tests/AuctionOpenAtomicTest.cpp`.

Every trading-state change and every explicit uncross is journaled (`TradingStateChange`,
`Uncross`, added in journal format v2; v1 and v2 files are still read, and marked v3 before
anything is appended; format v4 is Runbook §2), and
replay applies them in journal order, so recovery re-runs each auction exactly. Through
`MatchingEngine` they are applied and journaled by the book's owning worker, in order with that
book's orders; a checkpoint writes each book's session state (Rule 7.7) before its orders. Before
this, replay ran every order accumulated in an auction as a continuous one (roadmap 1.8-H1,
AUCT-1; pinned by `tests/AuctionJournalReplayTest.cpp`). Leaving `VolatilityAuction` for
`Continuous` re-anchors the breaker reference to the reopening print, however it is reached.

> `setTradingStateLocked()` and the `inAuction` gates in `addOrder` / `cancelReplace`
> `include/Types.h:166-185` — the trading-state enum and what each state admits

Market orders submitted during an auction cannot rest in a price-indexed book, so they are
parked separately and folded into discovery.

> `src/OrderBook.cpp:809-822`

### Rule 7.2 — The clearing price is discovered by a four-step tie-break cascade

Candidate prices are every populated limit level on either side, merged from the two level
maps into one ascending list with no cap. For each candidate `p`:

- `cumBuy` = all buy quantity at limits `≥ p`, plus every parked market buy
- `cumSell` = all sell quantity at limits `≤ p`, plus every parked market sell
- `vol = min(cumBuy, cumSell)`, `imb = |cumBuy − cumSell|`

The winner is selected by this cascade, applied as a strict ordering:

1. **Maximum executable volume.** Higher `vol` wins.
2. **Minimum imbalance.** On equal volume, lower `imb` wins.
3. **Nearest the reference price.** On equal volume and equal imbalance, and *only if a
   reference price is set*, the candidate with the smaller `|p − referencePrice_|` wins.
4. **Market pressure.** On a remaining tie — or when no reference price exists — a buy surplus
   clears **higher** and a sell surplus clears **lower**.

**Zero imbalance with no reference clears at the highest tied price.** A candidate with zero
imbalance counts as a buy surplus (`cumBuy >= cumSell`), so when every tied candidate pairs its
whole volume and no reference price is set, step 4 keeps moving up and the highest of them wins.
This is the rule, kept deliberately; it is the same code path as [B7](#b7--the-auctions-final-tie-break-reads-the-incumbents-surplus-side-not-the-candidates),
which reads the surplus side of the incumbent rather than the candidate. Pinned with the
step-3 cases by `tests/AuctionReferencePriceTest.cpp`.

> `discoverUncrossPrice()` in `src/OrderBook.cpp`, with the four cascade steps named in a
> comment

The candidates used to be a `FixedVector<Price, 4096>` filled bids first, so past 4096
levels the ask levels were dropped and the true clearing price was never evaluated (roadmap
1.8-H6, AUCT-6; pinned by `tests/AuctionCapacityTest.cpp`).

Parked market orders participate at **every** candidate price, since they have no limit to
anchor on, and so add uniformly to both cumulants (`src/OrderBook.cpp:2779-2785`).

**Market orders alone cross at the last trade price.** With no limit level on either side
there is no candidate price, but parked market orders on both sides still pair: they cross for
`min(buy, sell)` at the last trade price (the book keeps no separate prior close), and the
surplus side's remainder is cancelled. Before any trade there is no reference and nothing
crosses. They used to be cancelled unfilled whatever the reference (roadmap 1.8-H7, AUCT-14).

If no candidate produces crossing volume — one-sided book, or a spread that never closes —
there is no cross. Parked market orders and unfilled LOC orders are cancelled, and a book-wide
imbalance figure is still published so the indicative feed carries something meaningful for a
one-sided book.

> `src/OrderBook.cpp:2476-2484`, `src/OrderBook.cpp:2797-2801`, `src/OrderBook.cpp:2869-2873`

**The indicative price the market sees before the cross and the price the cross executes at
are the same function.** `computeAuctionState()` (published pre-cross) and `uncross()` both
call `discoverUncrossPrice()`, which is a pure read and never mutates the book. They cannot
disagree.

> `src/OrderBook.cpp:2884-2887`, `src/OrderBook.cpp:2473-2476`

**Complexity.** Each level's quantity is summed once and the cumulative curves come from one
ascending sweep: O(orders + L), with a heap-allocated list of `L` levels per call.

**Status: Deliberate — commented, thinly pinned.** The cascade is named in a comment at both
the declaration (`include/OrderBook.h:692-697`) and the implementation.
`tests/TestAuctionSession.cpp` covers the lifecycle; `tests/AuctionReferencePriceTest.cpp`
discriminates step 3 from step 4 on a zero-imbalance tie.

**How venues specify it.** The shape — volume, then imbalance, then a reference — is the
standard auction cascade. The engine's ordering resembles the **Nasdaq** opening/closing
cross: maximize executable volume, then minimize imbalance, then minimize distance to a
reference price. **Xetra/Eurex order it differently**: after volume and surplus they apply
*market pressure* (surplus side determines direction) and only then fall back to the
reference price. This engine places reference price **ahead of** market pressure, so on a
volume-and-imbalance tie it will pick a different price than Xetra would. That is a real,
stateable difference and it is not written down anywhere in the code.

### Rule 7.3 — The cross executes strict price-time at one price, with no pro-rata

Regardless of the book's configured algorithm, the uncross pairs the front of the best bid
level against the front of the best ask level, repeatedly, until the discovered paired volume
is exhausted. Every trade prints at `bestUncrossPrice`.

> `src/OrderBook.cpp:2515-2671`

Parked market orders (and released `MOC`) outrank every limit on their side, whatever the
limit's price: each side's next order is its oldest unfilled parked market order, and only
when none is left the front of the best limit level. They never enter the book. They used to
be inserted at the discovered price, at the back of that level, so a later limit there — or
any limit priced through the cross — filled first and the market order was cancelled
unfilled (roadmap 1.8-H2, AUCT-2; pinned by `tests/AuctionMarketPriorityTest.cpp`). "Oldest"
is arrival order: an order that leaves the parked list (cancel, STP) no longer lets the
latest arrival take its slot, which put it ahead of everything parked after the leaver
(MIDS-4); the on-close list keeps arrival order the same way, so released `MOC` and `LOC`
queue as they arrived. Any
market-order remainder is cancelled after the cross rather than left resting — a market order
is auction-only and does not get to become a limit at the clearing price. Unfilled `LOC`
orders are cancelled likewise (`cancelLocOrders()`), last released first: the list is drained
from its tail, and a `LOC` that left it early had its slot taken by the then last. That order
reaches no match, but it numbers the cancels, and it is part of what replay reproduces: a journal
holds the cross, not the cancels it causes, so changing the order would renumber the execution
reports a restart or a standby on another build makes again from the same journal.

An `MOC` / `LOC` sent before the close waits in `onCloseOrders_` until the book enters
`AuctionClose`. On an engine with no session end scheduled (`setSessionEndScheduled`, Rule 8.5:
`OrderEngine` without `--session-schedule`) no close comes, so `submitOrder` refuses both with
`OrderTypeNotAllowedInState`; they used to be acked and wait for good (pinned by
`tests/AdmissionTifTest.cpp`). A standby or a restart replays the ones already in a journal. Any still waiting when the book enters `PostClose` — the close never ran: a
halt over it, or a volatility auction run into it — is cancelled. It used to wait for the next
day's close and execute there (roadmap 1.8-H3, AUCT-8 / OTM-9; pinned by
`tests/OnCloseSessionEndTest.cpp`). A close reached through a halt (`AuctionClose` or
`VolatilityAuction` → `Halted` → `PostClose`) runs no cross, so it cancels what an empty cross
would: released `MOC`, `LOC` in the book and parked market orders. They used to survive into
the next session (pinned by `StaleOnClose.*` in `tests/AuctionUncrossRulesTest.cpp`).

> `uncross()` in `src/OrderBook.cpp` — `nextParked` and the step-3 cancel pass

Price, volume, per-order fills and the self-cross set are checked against an independent
reference written from Rules 4.4, 7.2 and 7.3 on 40,000 random books (limits and parked market
orders over 7 prices, random STP modes, cancels before the cross, a reference price in half the
runs): `tests/UncrossOracleTest.cpp`.

**Status: Undocumented — no test pins this, may be incidental.** That the cross ignores
`matchAlgorithm_` and is always FIFO is a real semantic choice — a pro-rata product would
plausibly want pro-rata allocation at the cross — and nothing states it or tests it.

### Rule 7.4 — The breaker tests every continuous print and starts a timed volatility auction

In `Continuous`, every print is tested before it happens, whatever caused it: an arriving
order, a cancel/replace, an elected stop, stop-limit, MIT or trailing stop, and an election
latched earlier that fires now. The price of each fill — after self-trade prevention has
decided the fill will happen — is compared with `referencePrice_`; a print more than
`cbThreshold_` away does not happen. The book enters `VolatilityAuction`, a `breaker_trip` event
is logged, and the order that would have printed keeps the fills it made inside the band and is
treated as an auction arrival with the rest: a limit (an elected stop-limit or trailing stop
included) rests, a market order (an elected stop or MIT included) is parked for the reopening
cross, an IOC or FOK is cancelled. A FOK or `minQty` screen counts only the liquidity inside the
band, so a FOK never fills in part; one whose size the band cannot hold is refused with
`FOKInsufficientLiquidity` and trips nothing, since it never prints. A passive order trips
nothing however far it is from the market, and nothing trips in an auction state.

**Elections in a tripped sweep are latched, not executed.** Once the book has left
`Continuous`, the stop and trailing-stop sweeps still latch what the in-band prints elected,
but execute nothing; the latched elections fire at the reopen itself (Rule 5.8), and their
prints face the band measured from the reopening print. A stop cascade therefore stops at the
band (MR-2: one in-band 1-lot trigger used to elect 66 stops and print 33% below the reference
with the book still `Continuous`; the default 5% market collar, measured from each elected
order's own touch, did not bound it).

**The reference is a price that traded.** `referencePrice_` comes only from the first print
(which also bounds the rest of its own sweep), an auction cross, `setReferencePrice`, the
reopening print of a volatility auction, or a checkpoint. It used to be seeded by the first
priced order *seen*, ahead of the FOK and PostOnly refusals, so a rejected 1-lot FOK at 0.0001
fixed it and the first honest trade put the symbol into a five-minute auction (MR-1). Until there
is a reference neither the breaker nor the price band applies.

The breaker used to test each order's **limit** price, then (H3) only an arriving order's first
fill: a sweep that started in band ran on through it, a replace was refused on its limit while
its print was never tested (so replacing a 4.00 bid to 9.60 traded at 5.00 against a 10.00
reference, FORMAL-1), and elected stops were not tested at all. A replace is now admitted on
the same terms as a new order at its price — `VolatilityCircuitBreaker` is no longer emitted —
and its print is tested. Pinned by `tests/PrintBandTest.cpp` and
`tests/VolatilityBreakerTest.cpp`.

> `printBand` / `tripBreaker`, asked in `match()`, `matchProRata()` and `sweepFillQty()`, in
> `src/OrderBook.cpp`

**The auction reopens on a timer.** A book in `VolatilityAuction` — tripped or entered with
`setTradingState` — reopens after the dwell, 5 minutes by default (`volatility_auction_dwell_ms`).
The dwell runs on the engine's expiry clock and starts at the first expiry tick after the book
entered the state, so it can run up to one tick (1 s) long. The engine's periodic expiry hook
drives it on the book's owning thread: the `ExpireCheck` sweep in async mode, `expireOrders()`
in sync mode. The reopen is an ordinary journaled
`TradingStateChange` to `Continuous`, which runs the uncross and re-anchors `referencePrice_`
to the reopening print. `resumeVolatilityAuction()` reopens at once.

**A trip is journaled, and replay evaluates the breaker.** Replay stops a sweep at the same fill
as live did, because the reference is reproduced (prints, crosses and checkpoints) and the
threshold is configuration; a replaying engine must run with the live threshold, as it must with
the live market collar. The engine writes a `TradingStateChange(VolatilityAuction)` record
**after** the add or replace that tripped, where replay finds the book already in the auction.
It used to go ahead of the order, so replay made the order an auction arrival; with a trip
mid-sweep that would drop its in-band fills. Journals written that way still replay as before.
A checkpoint carries when the dwell started (in the book's `Counters` record), and the first
expiry tick, which starts it, writes a `Counters` record of its own. So a restart, from a
checkpoint or from the plain journal, keeps the dwell's clock and reopens when the live book
would have (JOURNAL-7), and so does a standby that is promoted. A journal from before that
record starts the dwell again, at the first tick after the restart.
`tests/CheckpointEquivalenceTest.cpp` holds restarted books to both.

**A checkpoint carries the reference and the last trade price** (the per-book `Counters`
record: `price` is the last trade, `newPrice` the reference, `newQty` the last trade's
quantity, 0 for none). A book restarted
from one used to have neither, so the breaker re-seeded its reference from the next order (a
20% print traded instead of tripping) and an auction holding only market orders cancelled them
instead of crossing at the last trade price (Rule 7.2). Pinned by
`tests/CheckpointPriceStateTest.cpp`.

### Rule 7.5 — What this engine calls LULD is a single fixed percentage band, not US-equities LULD

The name appears throughout (`OutsidePriceBand`, `priceBandPct_`), so the
distance from the real thing needs stating:

| US-equities LULD (Reg NMS Plan) | This engine |
|---|---|
| Reference price is a rolling 5-minute average | `referencePrice_` is set by the first print (or an auction cross, or `setReferencePrice`) and re-anchored only on a volatility-auction reopen (Rule 7.4) |
| Band percentage is tiered by price and by time of day, and doubles near the open/close | One flat `priceBandPct_` for the whole session |
| A quote at the band creates a *Limit State*; 15 seconds in Limit State becomes a 5-minute pause | No Limit State; a would-be print outside the breaker threshold starts a volatility auction at once |
| A pause reopens via an auction on a published schedule | The volatility auction reopens with a cross after a fixed dwell (5 minutes by default) |
| Trades outside the band are prohibited | The band is an **admission** filter on limit-style orders only; what bounds every print is the breaker (Rule 7.4) — see [B5](#b5--triggered-stops-and-pegs-bypassed-the-circuit-breaker-fixed-for-the-breaker) |

The band is checked only for `Limit`, `IOC`, `FOK`, `PostOnly`, `Iceberg` and `Hidden`.
`Market`, `Stop`, `StopLimit`, `TrailingStop`, `MIT` and `Pegged` are all excluded.

> `src/OrderBook.cpp:597-611`

**Status: Undocumented — no test pins the exclusion list, and it may be incidental.** Some of
the exclusions are necessary (a `Market` order has no price to band-check; a `Stop` carries a
trigger, not a tradeable limit). Whether the *triggered* form should be re-checked is a
separate question the code never asks.

### Rule 7.6 — There is no LULD pause state machine

Rules 7.4 and 7.5 are the engine's whole volatility control, done by `referencePrice_` /
`cbThreshold_` / `priceBandPct_` on `OrderBook` directly. There is no Limit State, no pause
and no separate resume logic.

**Status: Known defect, fixed ([B8](#b8--luldmanager-was-dead-code-fixed)).** `OrderBook` used
to hold an `LULDManager`, a pause state machine nothing called; it was deleted.

### Rule 7.7 — The session transition table is enforced

`OrderBook::setTradingState` refuses a transition that is not on this table: the book stays
where it was, a `trading_state_refused` event is logged, and the engine journals nothing.
`setTradingStateBatch` and `beginTradingSession` return how many books are now in the
requested state.

| From | To |
|---|---|
| any state | `Halted` |
| `PreOpen` | `Continuous` (opening cross), `AuctionOpen` |
| `AuctionOpen` | `Continuous` (cross), `AuctionClose` |
| `Continuous` | `AuctionOpen` (intraday call auction), `AuctionClose`, `VolatilityAuction`, `PostClose` (no closing auction), `PreOpen` only before the book's first session |
| `AuctionClose` | `PostClose` (closing cross) |
| `VolatilityAuction` | `Continuous` (reopening cross), `AuctionClose`, `PostClose` |
| `Halted` | the state it was halted from (resume), `PostClose` (the session ends while halted) |
| `PostClose` | `PreOpen` only for a later trading date |

`PreOpen` begins a session. Books boot in `Continuous`, so the first `PreOpen` may come from
there. After that, a book reaches `PreOpen` only from `PostClose`, through `beginSession` /
`MatchingEngine::beginTradingSession` with a trading date (days since 1970-01-01) later than
the date of the session it closed. An undated `PreOpen` (`setTradingState(PreOpen)`) never
reopens a closed book. `SessionScheduler`'s pre-open passes its trading date, so a same-date
`resetSession()` re-runs the scheduler's phases while the books stay in `PostClose`. The date is
journaled with the `PreOpen` record and kept by a checkpoint, which records every begun
session as a `PreOpen` with its date (0 when undated), so a restarted engine still refuses a
second session on that date, or a second undated `PreOpen` from `Continuous`. A checkpoint used
to record only a dated session, and the restored book took an undated one for a fresh boot. Replay applies the journal without checking the table,
because only applied transitions are journaled.

A halt is a pause, not a route. `Halted` resumes only to the state the book was halted from,
so a halted `AuctionClose` resumes as `AuctionClose`, a halted `PostClose` stays closed, and a
halted opening or volatility auction resumes that auction and still ends in its uncross.
`Halted -> Continuous` is legal only for a book halted from `Continuous`. The session may also
end while halted (`Halted -> PostClose`, with no closing cross). Without this rule a halt was a
detour around the table: `Continuous -> AuctionClose -> Halted -> Continuous` abandoned the
closing auction and `PostClose -> Halted -> Continuous` reopened a closed market. The pre-halt
state is rebuilt by journal replay, and a checkpoint writes it just before the `Halted` record.

Off the table: `PostClose -> Continuous` reopened a closed market, `AuctionClose -> Continuous`
abandoned a closing auction, and `PreOpen` / `AuctionOpen -> PostClose` would print a cross at
the close of a session that never opened. `spec/Auction.tla`'s `LegalEdges` is this table,
edge for edge, with its side conditions, and `NoReopenAfterClose` (in `Auction.cfg`) checks that
once a session reaches its closing auction or close nothing trades or auctions until the next
`PreOpen`; `AuctionBrokenHalt.cfg`, which lets a halt resume to `Continuous` from anywhere, must
fail it.

> `OrderBook::transitionAllowed` in `src/OrderBook.cpp`

**Status: Deliberate — commented and pinned** (`tests/SessionTransitionTest.cpp`; decision 7,
roadmap 1.8-H4).

---

## 8. Time in force and expiry

### Rule 8.1 — GTD and DAY expiry is a full linear scan on a 1 Hz background thread

**This is the answer to question 6: it is neither a timer wheel nor a priority queue. It is a
scan.**

The mechanism end to end:

1. `startExpiryTimer(intervalMs)` spawns a thread that sleeps, wakes, and calls
   `expireOrdersFromClock()`. **Default interval: 1000 ms.** `OrderEngine` starts it after
   `startAsync()`. A synchronous engine must not use it (the sweep would race the thread that
   runs orders); its owner calls `expireOrdersFromClock()` from that thread instead. `expiryTime` is **Unix-epoch nanoseconds, wall clock** (`system_clock`).
   > `include/MatchingEngine.h:194`, `src/MatchingEngine.cpp:462-485`
2. In async mode the sweep is posted as an `ExpireCheck` control message to every worker; in
   sync mode it runs inline. The timer skips a worker that has not finished its last sweep, so
   they do not pile up behind a slow one (pinned by `tests/EngineLifecycleTest.cpp`). The public `expireOrders(t)` does the same: on an async engine it
   used to sweep every book on the caller's thread, under the workers (pinned by
   `tests/DaySweepWorkerTest.cpp`).
   > `src/MatchingEngine.cpp:500-519`, `src/MatchingEngine.cpp:947-968`, `src/MatchingEngine.cpp:2023-2046`
3. Each book takes its **exclusive** `bookLock_`. If its earliest expiry (Rule 8.2) has not come,
   the sweep ends there. Otherwise it calls `orderLookup_.forEach` — which walks
   **every slot of the hash table's capacity**, live or empty, testing each live order's
   `timeInForce` and `expiryTime`.
   > `src/OrderBook.cpp:2201-2221`, `include/FlatHashMap.h:222-237`
4. Expired ids are collected into a **4096-entry stack buffer** and then cancelled one at a
   time, still under the lock, with the journal callback fired *before* each cancel so replay
   reproduces expirations deterministically without a virtual clock. A record the journal
   refuses stops the sweep there: that order and the rest stay, as the disk has them (Rule 2.7).
   > `src/OrderBook.cpp:2206-2220`

### Rule 8.2 — What it costs, and who pays

**It costs the hot path one branch per maker met.** `match()` tests each maker's `expiryTime`
against 0 before it trades it (Rule 8.3); the field shares the cache line the fill reads the
maker's participant from, and the clock is read only for a maker that has an expiry, once per
operation. `matchProRata()` makes the same test over each level it allocates. Measured A/B on
`DeterministicBenchmark` and `HonestBenchmark --only a`, the difference was inside the noise
(commit message of the change that added it).

**With a journal, it costs each operation that can trade one comparison, and a clock read
while a `GTD` or `DAY` order with an expiry rests.** Before its record (Rule 2.7) the operation
compares the clock with the book's earliest expiry, a lower bound kept as orders arrive and
made exact by any walk that sees every order; only when an order may be due does it walk the
table as the sweep does. Without a journal nothing of this runs. A pegged order does it before
it is priced, so it is admitted against the best orders its record finds, as in replay.

**It costs the hot path per sweep that finds an order due.** One that finds none compares two
numbers under the lock. Otherwise the sweep takes the same exclusive `bookLock_` that
`addOrder` takes, so then matching stalls for the duration of a full hash-table
walk plus the cancels. With the example configuration's `order_pool_capacity = 10000`
(`config/engine.conf.example`) the table capacity is the next power of two above that at
the configured load factor, so the walk is on the order of 16k–32k slot reads — cheap in
absolute terms, but it is a **lock-held stall on the matching thread**, not background work,
and its duration scales with pool capacity rather than with how many orders are actually
expiring.

### Rule 8.3 — An expired maker never trades; it is cancelled when the match meets it

A `GTD` or `DAY` order whose `expiryTime` has passed (at or after it, as the sweep counts it)
does not trade as a maker, whether or not the sweep has reached it. With a journal, an
operation that can trade (a new order, a replace, a session transition, an uncross) cancels
every order due on its clock, each cancel journaled before it is applied, and only then writes
its own record and applies it, reading no clock after that record (Rule 2.7): its match never
meets an expired maker, and replay, which applies those cancels and then the operation, builds
the same book. Without a journal, the match that meets it — `match()`, `matchProRata()`'s pass
over a level before it allocates, or the auction uncross, which first expires every order
due — cancels it with the same `Cancelled` update the sweep sends, after the fills it has
already made go out. Replay never reads the clock: it applies the journaled cancel. The
screens that count liquidity before a sweep, the FOK and `minQty` dry run and the breaker's
band, look past an expired maker the same way, so a FOK cannot be filled in part
by liquidity that leaves under it. One operation reads the clock once, so its screens and its
sweep agree on what has expired (THR-10).

Until then an expired order still rests and displays: the public feed shows it until the next
operation on its book that can trade (with a journal), a match that meets it (without one),
or the sweep, up to one interval later, removes it. A `PostOnly` priced through an expired
maker is still refused as crossing (the refusal checks run before the expiries). An expired
order that is not a maker can still trade in that window: an expired parked stop that is
elected without a journal, or a `GTD` sent with an `expiryTime` already past, trades as the
aggressor; with a journal, such an order that rests can also be met as a maker within the
same operation (an elected stop), because nothing past the operation's record reads the clock.

**Status: Deliberate — pinned.** `tests/LazyExpiryTest.cpp` (both algorithms, sync and async,
FOK, breaker, uncross, replay with a clock that disagrees); `tests/JournalWriteAheadTest.cpp`
(a new order and a replace that meet an expired maker, replayed).

### Rule 8.4 — A sweep expires every order due, 4096 at a time

The stack buffer is fixed at 4096. Once full, the scan keeps running but collects nothing
more; the sweep then walks the table again for the rest, until none is due or the journal
refuses a record. It lets the book's lock go between two passes, so an admin read waits for at
most one. The overflow used to wait for the next interval, still displayed.

**Status: Deliberate — pinned.** `tests/ExpiryAdmissionTest.cpp` (9,000 orders due at once).

### Rule 8.5 — DAY is treated exactly as GTD, plus a separate session-end sweep

`expireOrders` makes no distinction between `GTD` and `DAY`: both require a non-zero
client-supplied `expiryTime`, and an order without one **never expires by timer**
(`expiryTime == 0` means no timed expiry).

> `expireOrders()` in `src/OrderBook.cpp`

So admission refuses the two cases where nothing else would end the order (roadmap 1.6-F6,
PRIOR-7): `MatchingEngine::submitOrder` rejects, with `MissingRequiredField`, a `GTD` order
with `expiryTime == 0`, and a `DAY` order with `expiryTime == 0` while no session end is
scheduled. Both used to be accepted and rest as `GTC` while the client believed them
time-bounded. `MatchingEngine::setSessionEndScheduled` says whether a session end is
scheduled: `OrderEngine` sets it false at startup, a `SessionScheduler`
sets it true, and the library default is true, for an in-process owner that ends its sessions
itself. The check is in `submitOrder`, so it covers every ingress; journal replay
calls the book directly and does not apply it. Pinned by
`tests/ExpiryAdmissionTest.cpp`.

An order that never rests — `IOC`, `FOK`, or `Market` (a market order parked in an auction
leaves at the cross) — needs no session end, so its `DAY` with `expiryTime == 0` is admitted;
it used to be refused `MissingRequiredField` on an engine with no scheduled session end, which
is both binaries (MR-8). An order whose `expiryTime` has already passed on the engine's expiry
clock (`expiryNow()`) is refused with `InvalidFieldValue`; it used to be acked and live until
the next sweep (MR-6). Pinned by `tests/AdmissionTifTest.cpp`.

There is a separate session-end sweep, `cancelDayOrders()`, which cancels every `DAY` order
regardless of `expiryTime`. It runs from `endTradingSession` (below) and from
`gracefulShutdown(/*cancelDayOrders=*/true)` — an explicit end-of-day stop, which **no shipped
binary makes**. Each cancel is journaled before it is applied and logged
(`day_order_cancelled_at_shutdown`); a halted journal suspends the sweep (Rule 2.7). On an
async engine each book's worker runs it, as a `DaySweep` request per symbol, after any
transition queued before it; the caller waits for the workers, then recounts the `DAY` orders
left and sweeps again (three passes at most, `day_sweep_incomplete` logged if any survive), as
the kill sweep does. A synchronous engine runs it on the caller's thread, which is the thread
that matches.

> `src/MatchingEngine.cpp` — `cancelDayOrders()`, `sweepDayOrdersOnWorkers()`, and the
> `cancelDayOrdersNow` branch of `gracefulShutdown`

**Status: Decided — a process stop is not a session end.** `gracefulShutdown()` used to run
the sweep unconditionally, and it is what `OrderEngine` calls on SIGTERM, so every deploy,
config reload or crash-restart cancelled every client's `DAY` orders mid-session. It now
defaults to keeping them, and a restart restores them (`GracefulShutdownTest`, "A routine
stop keeps DAY orders").

The session end is a separate, explicit command: `MatchingEngine::endTradingSession(symbols)`
moves those symbols to `PostClose` (running the closing cross) and then cancels and journals
every `DAY` order on them, and only them. `SessionScheduler`'s close calls it (roadmap 1.8-H8,
1.4-D9; pinned by `tests/SessionEndTest.cpp`). `OrderEngine` runs the scheduler only when
started with `--session-schedule PRE,OPEN,CLOSE_AUCTION,CLOSE` (HH:MM UTC, or
`OB_SESSION_SCHEDULE`, or `session_schedule` in the `--config` file), and runs it Monday to
Friday by UTC date; without it, which is the default, nothing ends a session, so a `DAY`
order must carry an `expiryTime` or it is refused (above). `OrderEngine` runs the expiry sweep
(Rule 8.1), so a `DAY` order that carries an `expiryTime` expires like `GTD` either way.

**How venues specify it.** Every venue publishes DAY as "cancelled at the end of the trading
session", and deriving the session-end timestamp from the session calendar is how I would
expect it to be implemented. Venues do **not** publish their expiry *mechanism* — timer wheel
versus scan is an implementation detail, not a rule — so there is nothing to compare Rules
8.1–8.4 against. The part that *is* rulebook material is Rule 8.3: an expired order does not
trade as a maker, and the sweep's interval only bounds how long it stays displayed.

### Rule 8.6 — Absolute expiry timestamps are in an unspecified epoch

`expiryTime` is nanoseconds since the Unix epoch: `expiryNow()` reads `system_clock` on every
platform, unless a test injects a clock with `setExpiryClock()`.

> `src/MatchingEngine.cpp` `expiryNow`; pinned against the real binary by `GatewayExpiresGtdTest`

See [defect B6](#b6--gtd-expiry-timestamps-are-compared-against-a-platform-dependent-epoch) for
what it used to be.

---

## 9. Amendment and priority

Collected here because they are the rules most often assumed rather than read.

### Rule 9.1 — `modifyOrder` only shrinks, and shrinking keeps priority

A quantity reduction is applied in place; the order keeps its queue position. A quantity
*increase* is refused with `InvalidQuantity` — growing in place would forfeit priority anyway,
so it is a cancel-replace, not a modify.

`modifyOrder`'s `newQty` is the new **leaves**, unlike `cancelReplace` (rule 9.2). The order's
total drops by the same cut, so `cumQty + remainingQty == initialQty` still holds and the cut
is never reported as a fill. Before 1.5-E1 the total stayed put, and a 50 cut to 30 reported
`filledQty` 20 on its cancel with nothing traded (GTDIFF-1).

> `OrderBook::modifyOrder` in `src/OrderBook.cpp`

An iceberg's slice is clamped to the new leaves, and only the *displayed* shrink is published.
A modify-down that consumes hidden reserve without touching the slice emits nothing the market
can see (`src/OrderBook.cpp:1956-1972`).

### Rule 9.2 — `cancelReplace` loses priority on a price change or a same-size re-add, keeps it on a shrink

First, what `newQty` means. It is the order's new **total** (as FIX `OrderQty` is), shares already
executed included, not its new leaves (roadmap 1.5-E1, MATCH-4). Every order records what it
executed in `cumQty`, and `cumQty + remainingQty == initialQty` holds on every live order.

| `newQty` against `cumQty` | Result |
|---|---|
| `newQty <= cumQty` | Refused with `InvalidQuantity`. Nothing is left to work; the order is untouched |
| `newQty > cumQty` | Accepted. `initialQty = newQty`, `remainingQty = newQty - cumQty`. Growth and shrink both work on a partially filled order |

So an order for 100 with 60 filled, replaced "to 100", has 40 left and executes 100 in all.
Before 1.5-E1, `newQty` became the leaves while the size stayed put: the same replace
executed 160, and growing an unfilled 100 to 120 reported `filledQty` 18446744073709551596 on
its cancel. Roadmap 0.11 had stopped that by refusing any quantity change on a partially
filled order and any growth; that restriction is gone. Risk limits judge the new total, as
they would a new order of that size (rule 9.3).

The order port passes the client's `newQty` through unchanged. Journal replay passes the
recorded `newQty` back through the same contract. A `CancelReplace` record says which meaning
it carries: those written since journal format v3 are flagged as totals, and an older unflagged
one meant the new leaves, so replay restates it as `cumQty + newQty` at that point
(`tests/LegacyReplaceReplayTest.cpp`). An older build refuses a v3 file rather than read totals
as leaves. And a checkpoint's Snapshot records carry
each order's `cumQty`, so a replace after a restore is applied against the fills the order
really had (`tests/ReplaceAfterCheckpointTest.cpp`).
Pinned by `tests/ReplaceQuantityTest.cpp`.

| Change | Priority |
|---|---|
| Price changed | Lost. Removed, repriced, given a fresh arrival sequence, matched if it now crosses, then re-rested at the tail. |
| Same price, leaves down | **Kept.** In-place reduction. |
| Same price, leaves the same or up | Lost. Removed and re-added at the tail with a fresh arrival sequence. |

A repriced order is **off the book while it matches** and acts as an aggressor. Its display
entry is removed before the match so its fills surface through the resting maker's execution
only, as any aggressor's do.

> `src/OrderBook.cpp:2070-2079`

A repriced iceberg that rests afterwards is re-sliced to `min(remainingQty, displayQty)`,
the same way as on every other rest path. Before this, it kept its old slice. When the match
left less than that slice, the book advertised more than the order held, and the next
aggressor's fill wrapped `remainingQty` to ~2^64 (roadmap 0.11, MATCH-3). Pinned by
`tests/ReplaceIcebergSliceTest.cpp`.

### Rule 9.3 — A replace is a fresh admission decision

`cancelReplace` re-runs the full admission chain — trading-state gate, risk limits, price
band, the configured price range (Rule 1.4), circuit breaker, and the `PostOnly` would-cross
test. A rejected replace leaves the
original order untouched and resting, and returns the *specific* reason rather than
"not found".

> `src/OrderBook.cpp:2045-2061`

Pool pressure is excluded, and correctly so: a replace reuses the existing `Order` and never
allocates, so there is nothing to shed.

### Rule 9.4 — Ownership failures are reported as `OrderNotFound` on the wire

`NotOrderOwner` exists internally for logs and metrics, but `clientVisibleReason()` maps it to
`OrderNotFound` before it reaches a client. Answering "that order exists, it is just not
yours" would turn a cancel into an order-id oracle: walk the id space, keep the ids that come
back "not yours", and you have mapped a competitor's resting book.

> `include/Types.h:141-146`, `include/Types.h:156-164`

### Rule 9.5 — `minQty` is a minimum on the FIRST execution only

`minQty` is a minimum on the order's first execution, and it is met on arrival or not at all:
in `Continuous`, an order whose arrival sweep cannot fill its minimum is cancelled untraded,
whatever its type, and never rests with the minimum unmet. Matching therefore needs no per-fill
minimum and never reads the field. An order that meets it trades, and its remainder rests with no
minimum left. **A non-crossing limit used to rest and wait**, and since matching never reads
`minQty` its first execution, as a maker, was whatever the next aggressor brought: 1 lot of a
minimum of 50 (MR-5). The one way an order still reaches `Continuous` with its minimum unmet is
through an auction. **The uncross applies the rule too:** before it executes, an unexecuted
`minQty` order that the cross would fill above zero but below its minimum (its allocation in
the cross's own order: parked market orders, then levels at or through the price, best first,
queue order) is cancelled untraded, and the price is discovered again without it, until no such
order remains (`OrderBook::minQtyShortInCross`). Each time, the owner's pairs that can meet at the
new price are resolved too, as before the first discovery (Rule 4.4). It used to fill whatever the cross allocated.
An order the cross does not reach at all rests into `Continuous` with its minimum unmet; a
cancel/replace of such an order that would cross for less than its minimum is refused with
`FOKInsufficientLiquidity`, the liquidity screen's reason, and leaves the order as it was. As a
maker it is not protected (decision for the author: cancel such orders at the reopen, or accept
the gap). Pinned by `tests/RestingOrderRulesTest.cpp` (`TheCrossDoesNotFillBelowAnUnmetMinimum`,
`TheCrossFillsAMinimumItCanMeet`).

It is checked against what the sweep would actually **fill**, not against everything at a
crossing price. `sweepFillQty()` dry-runs the sweep over the opposite book, at crossing prices
only, and at each of the participant's own resting orders makes the sweep's own self-trade
decision, through the same `checkSMP` and `SelfTradeProtection::check` calls `match()` makes:
the default mode, `CancelIncoming` and `CancelBoth` end the count there; `CancelResting` steps
past the order; `DecreaseAndCancel` shrinks the incoming order by it with no fill. It follows
the sweep's order: price-time takes an iceberg's slice in queue order and its reserve only
after the rest of the level, so an own order that ends the sweep stops the reserve too;
pro-rata settles a level's own orders before allocating, so one that ends the sweep ends it
before that level fills. An iceberg's whole reserve counts. The screen used to add up every
crossing order, the participant's own included, so an IOC with `minQty` 20 behind 5 of other
liquidity and its own order filled 5 (roadmap 1.6-F5, GTDIFF-2); and it counted only an
iceberg's displayed slice, so an IOC 50 `minQty` 10 against an iceberg of 100 showing 5 was
cancelled unfilled (OTM-11).

If the dry run fills less than `minQty`, the order is cancelled untraded: an `IOC` or `Market`
order, a **crossing** limit (resting it would leave bid ≥ ask, a locked book), and a
**non-crossing** limit (see above). Pinned by `tests/RestingOrderRulesTest.cpp`.

**A `Market` order with `minQty` is an IOC with `minQty`.** It is counted at every level it can
reach — the levels inside the collar, below, where the sweep stops; one that misses its minimum
is cancelled untraded, and one that meets it trades and has its remainder cancelled. The screen used to read its price (0) as a limit, so a buy saw no
liquidity and was **rested in the book as a bid at 0**, where it later printed at 0; roadmap
0.12 rejected `Market` + `minQty` outright until 1.6-F2 (OTM-2).

**The market-order collar.** A `Market` order, and a `Stop` or `MIT` once elected, trades at most
5% from the opposite touch it arrives at, under both algorithms, inclusive of the bound
(`OrderBook::marketCollar`). The remainder is cancelled, so one order cannot walk the book. The
value is fixed like the circuit breaker's, and for a reason: it is on by default and replay re-runs
matching, so a value that changed across a restart would replay different fills than clients were
told. `setMarketProtectionPct` changes it for a library owner, 0 turning it off. At very low prices
the band truncates to nothing (5% of a touch under 20 ticks is 0), so such an order trades only at
the touch. A journal written before the default changed replays under the collar: a market order
that walked further than 5% then fills less on replay than it did live (MATCH-16).

**Not in an auction state.** In `PreOpen` and the auction states the screen does not run: the
order rests and takes part in the uncross, **which does not apply `minQty`**. A crossing
`minQty` limit used to be cancelled there, as if it would lock a book that is allowed to cross
(OTM-11).

**FOK uses the same dry run.** A FOK is rejected with `FOKInsufficientLiquidity` unless
`sweepFillQty()` fills its whole size, so a FOK whose own resting order would end the sweep,
or that would lose quantity to a `DecreaseAndCancel` decrement, is rejected rather than filling
part of its size (GTDIFF-2).

> `sweepFillQty()`, `screenFOK()` and `screenMinQty()` in `src/OrderBook.cpp`, with the
> locked-book reasoning in `screenMinQty()`

**Status: Deliberate — commented and pinned.** `tests/FokStpLiquidityTest.cpp` (each STP mode,
the iceberg cases, pro-rata, the auction case), `tests/MarketMinQtyTest.cpp`,
`tests/MarketCollarTest.cpp`.

---

## 10. Suspected defects

Behaviour that looks like a defect rather than a choice. **Nothing in this section is a rule.**
Flagged, not fixed.

### B1 — Pro-rata silently allocates only the first 1024 orders at a level (fixed)

Fixed in round 8 (MR-4). `matchProRata` built its allocations in a 1024-slot array while the
level total was summed over every order, so at a deeper level the front 1024 orders took their
shares *and* the shortfall FIFO (about twice their share), order 1025 on got nothing, and a
DMM/LMM order past index 1023 lost its 40% floor. Allocation now runs over the whole level, in a
scratch vector reserved at 1024 entries per book (a deeper level grows it once). Elected stops
and trailing stops used to match price-time in a pro-rata book; every aggressor (arrival,
replace, elected stop) now goes through the book's algorithm. Pinned by
`tests/ProRataLevelTest.cpp`.

### B2 — `DecreaseAndCancel` never decrements the incoming order (fixed in continuous trading)

Fixed by roadmap 1.5-E5 (MATCH-10) on the price-time and pro-rata paths: both orders shrink
by the smaller remaining quantity and whichever reaches zero is cancelled, the CME / Nasdaq
decrement-and-cancel. A decrease is not a fill, so each order's total shrinks with its leaves.
It used to reduce only the resting order, so the sweep met it again and again until it was
gone: a resting 100 met by an incoming 30 ended at 0, not 70, and the incoming order traded on
at full size. Pinned by `DecreaseAndCancelDecrementsBothOrders` in `tests/StpSemanticsTest.cpp`
on both paths.

The auction still cancels the older order outright: its self-cross plan treats
`DecreaseResting` like `CancelResting` ([Rule 4.4](#rule-44--in-an-auction-cross-incoming-means-the-later-arriving-order)).

### B3 — Auction price discovery runs before auction STP (fixed)

Fixed by roadmap 1.8-H5: self-crossing pairs are resolved before discovery
([Rule 4.4](#rule-44--in-an-auction-cross-incoming-means-the-later-arriving-order)).
Discovery used to count them and STP removed them only in the execution loop, so a
participant's buy and sell of 1000 at 99 moved an honest 105 cross to 99 and published 1100
paired instead of 100.

### B4 — Pegged orders can rest at a crossing price (fixed)

Fixed by roadmap 1.6-F4 (STP-13); the rules are now [Rule 6.4](#rule-64--every-pegged-order-is-repriced-on-every-order-submission-and-a-repeg-loses-time-priority).
Neither `restPeggedOrder` (placement) nor `updatePeggedOrders` (repeg) checked whether the
computed price crossed the opposite side, and neither calls `match()`, and `pegOffset` was
unvalidated. A buy `MidPeg` with an offset larger than half the spread, or a buy `PrimaryPeg`
with one larger than the spread, rested above the best ask without matching: a locked or
crossed book with no trade. A `PrimaryPeg` that counted its own price as the touch ratcheted
one offset per later submission and walked through the ask, and a `MidPeg` that counted itself
in the mid drifted. Roadmap 0.12 refused `Pegged` at admission in the meantime.

Now the reference ignores pegged orders, a peg at or through the opposite touch at entry (or
with an offset beyond ±(2^32 − 1)) is rejected with `InvalidPrice`, and a reprice that reaches
the opposite touch is clamped one tick behind it. `Pegged` is admitted again. Pinned by
`tests/PegOrderTest.cpp`; `validateIntegrity()` now refuses a crossed book in `Continuous`
(Rule 5.8).

### B5 — Triggered stops and pegs bypassed the circuit breaker (fixed for the breaker)

The circuit breaker tested only the first fill of an order arriving through `addOrder`, and
`checkStopOrders` / `updateTrailingStops` call `match()` directly, so a triggered stop executed
with no breaker check: a stop cascade printed straight through it (MR-2). **Fixed:** the breaker
is asked at every fill inside `match()` and `matchProRata()`, so every print faces it, whatever
caused it (Rule 7.4). A peg never prints as an aggressor (it is clamped behind the opposite
touch, Rule 6.4); as a maker its prints are tested like any other.

**Still open: the admission band is not re-applied at election.** The band of Rule 7.5 is
checked only on `Limit`, `IOC`, `FOK`, `PostOnly`, `Iceberg` and `Hidden` at admission. An
elected stop-limit or trailing stop whose limit lies outside the band is not refused when it
elects; its prints are bounded by the breaker, and if its sweep empties the book inside the band
its remainder can rest as a quote outside the band. Decision for the author: refuse it at
election (`OutsidePriceBand`), or leave it as a quote.

### B6 — GTD expiry timestamps are compared against a platform-dependent epoch (fixed)

**Fixed** (`7a651ed`): `expiryNow()` reads `system_clock`, so `expiryTime` is Unix-epoch
nanoseconds on every platform (Rule 8.6). The rest of this entry describes the defect as it
was. `expiryNow()` and `nowNs()` both returned
`std::chrono::high_resolution_clock::now().time_since_epoch().count()`.

`high_resolution_clock` is an alias whose target is implementation-defined:

- **libstdc++** (Linux / GCC — the CI target) aliases it to `system_clock`: nanoseconds since
  the **Unix epoch**.
- **libc++** (macOS / Clang — the development box) aliases it to `steady_clock`: nanoseconds
  since an **unspecified point**, in practice system boot.

A client-supplied absolute `expiryTime` therefore means two entirely different instants
depending on which standard library the engine was built against. The same GTD order that
expires correctly on Linux expires immediately, or never, on macOS.

Time priority and the auction's newer/older STP mapping do not read a clock (queue position
and `Order::arrivalSeq`), so this only bites the one field
that crosses the API boundary as an absolute value. `setExpiryClock()`
(`include/MatchingEngine.h:196`) lets a test inject a clock, which is why every expiry test
passes on both platforms and none of them would catch this.

**Fix shape:** pin the clock to `system_clock` explicitly, or document `expiryTime` as
relative. Both are behaviour changes.

### B7 — The auction's final tie-break reads the incumbent's surplus side, not the candidate's

Step 4 of the cascade (Rule 7.2) is:

> `src/OrderBook.cpp:2858-2861` — `better = bestBuySurplus ? (p > bestPrice) : (p < bestPrice);`

`bestBuySurplus` is the surplus direction of the **current incumbent**, not of the candidate
`p` being evaluated. On a tie in volume *and* imbalance where the two candidates have surplus
on **opposite sides** — equal magnitude, opposite sign — the direction of the tie-break is
decided by whichever candidate happened to be scanned first.

Candidates are scanned in ascending price order, so the outcome is fully deterministic and
reproducible. It is not a race. But the rule it implements is asymmetric in a way the comment
above it does not describe: "buy surplus clears higher, sell surplus lower" reads as a property
of the candidate, and it is implemented as a property of the incumbent.

**Severity: low** — it requires an exact double tie with opposed surplus — but it means the
cascade as *documented* and the cascade as *implemented* are not the same function. Either the
comment or the code is wrong, and a rulebook cannot state which without a decision.

The same read decides the zero-imbalance case: a candidate that pairs its whole volume counts as
a buy surplus, so with no reference price a zero-imbalance tie clears at the highest tied price.
That consequence is kept as the rule (Rule 7.2).

### B8 — `LULDManager` was dead code (fixed)

Fixed by roadmap 2.5 (STP-18): deleted, together with `WashTradeDetector`, the other
`OrderBook` member nothing called. `LULDManager` was constructed as an `OrderBook` member,
exposed through `getLULDManager()`, and never driven, so its `Normal`/`Paused`/`Resuming`
state machine and dwell timer described a volatility pause the engine did not have. The real
behaviour is Rules 7.4 and 7.5.

### B9 — The expiry sweep's 4096 cap does not trigger an immediate second pass (fixed)

When more than 4096 orders expired in one interval, the sweep took 4096 and the overflow
waited a **full interval**, still displayed. The sweep now goes on until none is due (Rule 8.4;
`tests/ExpiryAdmissionTest.cpp`).

**Severity: low.** It only showed up with large cohorts, and the consequence was a bounded
delay, never an incorrect fill.

---

## 11. What this document does not cover

Deliberately out of scope, so their absence is not mistaken for "the engine has no rule":

- **Fees, rebates and clearing.** See `include/FeeEngine.h`.
- **Risk limits, position limits, kill switch and rate limiting.** Admission-side controls;
  see `docs/Compliance.md` and `include/HierarchicalRiskManager.h`.
- **Market-data encoding.** ITCH/MoldUDP64 byte layouts; see `Architecture.md`. What the
  feed publishes, when, and how it recovers is §13.
- **Journalling and replay determinism.** See `docs/Verification.md`.
- **Session scheduling.** `SessionScheduler` drives the trading-state transitions that §7
  assumes; it does not participate in matching. Its default clock reads the wall clock once
  and then advances on `steady_clock`, and within a trading date it never runs backwards: a
  new session starts only when the trading date changes (`setTradingDateFn`; default the UTC
  day). It used to treat any backward clock reading as midnight, so a 1 ms NTP step in the
  closing auction replayed the day, opening uncross included (roadmap 1.8-H7, AUCT-7; pinned
  by `tests/SessionClockStepTest.cpp`).

## 12. Maintaining this document

If you change a matching rule, change the rule here in the same commit. Two specific traps:

1. **Line numbers rot silently.** Every `file:line` above was verified at `05ea604`. A stale
   reference is worse than no reference, because it teaches the next reader to distrust all of
   them.
2. **Do not promote a defect to a rule.** §10 exists so that fixing a defect is a *correction*
   rather than a *breaking change*. Moving an entry from §10 into the rules because it has
   been there a long time is how a bug becomes a compatibility obligation.

## 13. Market data (ITCH 5.0 over MoldUDP64)

The order-level feed is `ItchVenueFeed` (`include/ItchVenueFeed.h`): one `ItchPublisher` per
book (`include/ItchPublisher.h`), all of them on one MoldUDP64 session. These rules are pinned
by `tests/ItchVenueFeedTest.cpp` and `tests/ItchPublisherTest.cpp`; Rules 13.8 to 13.10 by
`tests/MoldRequestServerTest.cpp` and `tests/ItchVenueFeedBatchTest.cpp`; Rule 13.11 by `tests/ItchSnapshotTest.cpp`; Rule 13.12 by
`tests/FailoverClientsTest.cpp` and `tests/OrderEngineItchFlagsTest.cpp`; Rule 13.13 by
`tests/OrderEngineItchFeedTest.cpp` and `tests/ItchUdpTransportTest.cpp`.

### Rule 13.1 — The feed hears a book's events only once they are durable

In `OrderEngine` the feed's per-book listener is that book's downstream listener on the
gateway's event thread, never a listener on the book itself: the gateway releases a request's
events only once the journal entry behind them is synced, so the feed never publishes a trade
the journal may still refuse. Every feed method runs on that one thread (a setup thread may
publish the start of day first and hand over with `releasePublishThread()`). The gateway's
queue drops an event when it is full, so the live book can be ahead of what the feed has
heard; the feed therefore never reads a book (Rule 13.5).

### Rule 13.2 — One session and one sequence for the whole venue

Every book's messages share one MoldUDP64 session, one sequence space and one packet journal,
so a subscriber tracks one next-expected sequence for the venue. A book's stock locate is its
symbol id + 1 (symbol 0 is locate 1): locate 0 is ITCH's system-wide locate, which the venue's
own system events (`S` `O` and the like) carry and no security does. A symbol id of 65535 or
more, or one added twice, is refused when the book is added. Messages share datagrams
(Rule 13.9).

### Rule 13.3 — The start of day is the books as they stand, or nothing

`publishStartOfDay` sends `S` `O` (start of messages), then for each book in the order given:
`R` (stock directory), `H` with the snapshot's trading state, and an `A` for every displayed
order in priority order. After a restart that continued an existing sequence (Rule 13.6), each
book's `R` is followed instead by that book's resync (Rule 13.5: the resync marker, no `D`s
since the feed has announced nothing yet, `H`, the `A`s), so a subscriber still holding the
book from before the restart clears it rather than adding its orders twice. A first boot, or a
feed without a sequence file, publishes no resync markers. It takes exactly one snapshot per
book. If any order's price is
negative or does not fit 32 bits, or its displayed shares do not fit 32 bits (MD-8), it
publishes nothing and fails with an error naming the symbol and the order: the book refuses
such orders at admission, but replay does not re-judge them, and the encoder would cut them
short on the wire. The binary is expected to refuse to boot on that error.

### Rule 13.4 — `H` says the state the book changed to

Each trading-state change (`TradingStateUpdate`) is published as one `H` carrying the new
state, mapped as follows; the feed does not read the book's state at publish time, which
behind the gateway may already be a later one.

| Engine state | ITCH trading state |
|---|---|
| `Continuous` | `T` (trading) |
| `Halted`, `PostClose` | `H` (halted) |
| `PreOpen`, `AuctionOpen`, `AuctionClose`, `VolatilityAuction` | `Q` (quotation only) |

### Rule 13.5 — A feed that lost events resyncs from a delivered snapshot, never from the book

A resync is published from a `BookSnapshotEvent` delivered in order with the book's other
events: an `S` with the venue's resync code `R` (`ITCH_SE_RESYNC`, not in ITCH 5.0), a `D` for
every order the feed had announced, an `H` with the snapshot's state, then an `A` for every
snapshot entry in the snapshot's order. A subscriber that ignores the resync code still ends up
with the snapshot's book and state.

A publisher a library user attaches to a book directly, in its asynchronous mode, still
resyncs itself after its ring overflows, by reading the book under the book's lock; a snapshot
delivered in that mode only requests that resync. That is correct only for a publisher on the
book itself, which is why a feed behind the gateway stays synchronous.

### Rule 13.6 — The sequence never goes back, and a crash skips less than a block

With a sequence file configured, the file holds a reservation: no number at or above it has
been sent. Before sending the number the reservation reaches, the feed makes the next block
(`seqReserveBlock` numbers, default 65536) durable — new file, sync, rename, directory sync —
so it writes the file once per block, not once per message: the feed runs on the gateway's
event thread, which also acknowledges orders. A restart continues from the file. An orderly
stop records the exact next number, so an orderly restart leaves no gap; a crash skips fewer
than a block of numbers (Rule 13.7 says what a subscriber asking for them gets). A number is
never reused for a different message, which subscribers would drop as a duplicate without
noticing. A missing file is a first boot, starting at 1. A file that cannot be read, is not in
the feed's format, or names another session stops `start()` with an error naming the file; to
begin a new session at 1, remove the file. If a reservation cannot be made durable, the feed
halts before the packet that needed it and sends nothing more until a restart.

### Rule 13.7 — A missed range is re-requested over SoupBinTCP, and an unavailable one is said to be

With retransmission on, the feed serves re-requests from its own journal, on a SoupBinTCP port
bound to loopback unless configured otherwise. What the journal holds:

- **In memory** (the default): the last `retransmitCapacity` messages of this engine life.
- **With a retransmission store** (`retransmitStoreFile`, which needs the sequence file): every
  message of the session since the store was created, across restarts, until the store is
  removed. A datagram's messages are written to it in one `write(2)` immediately before the
  datagram leaves, whatever sends it (a full datagram, `tick()`, a system event, the end of the
  start of day, stop, the flush before a halt), so every number on the wire is in the store
  first. It does not hold the numbers a crash skipped (Rule 13.6), numbers sent before the
  store existed, the unflushed tail an operating-system crash can lose (the store never syncs:
  a process crash loses nothing that was sent, and syncing on the thread that acknowledges
  orders is what Rule 13.6 avoids), or numbers sent after the store failed to write.

The port serves 64 connections at a time and closes one past that. A connection has 5 seconds
to log in, and 10 seconds to take the whole answer to each request; one that does not is closed,
so that clients which connect and do nothing cannot keep subscribers out. The limits are per
connection: one host may still hold every slot by logging in and staying.

A re-request names a start and a count (at most 1024 are served per request). A SoupBinTCP
Sequenced Data packet carries no sequence number, so the subscriber places each message by its
position, and every answer is one run of consecutive numbers:

- **The start is held:** one Sequenced Data packet per message, in sequence order, each carrying
  the ITCH message byte for byte, from the start to the end of the range or to the first number
  not held, whichever comes first; the connection stays open for further requests. An answer
  shorter than the count stopped at a number not held (or not yet published): ask again from
  the first number not received.
- **The start is not held but is below the newest number sent** (evicted; from before a
  restart without a store; skipped after a crash; lost from the store), **or the journal is
  empty:** the held run
  that ends the range, if the end of the range is held, then End of Session (`Z`), and the
  server closes the connection. Every number in the range below the first message received is
  gone for good; asking again will not bring it back. A range wholly inside a hole gets `Z`
  alone, at once: a hole is never "not yet published", so a subscriber is never left waiting
  for numbers that were never sent.
- **The range is wholly above the newest number sent:** nothing; the live feed will carry it.
  With a store, a number still waiting in the open datagram (Rule 13.9) is above the newest
  number sent and is answered the same way until its datagram leaves; a subscriber only learns
  of a number from a datagram or heartbeat that has left, so it never needs one.

The store refuses to open, and the feed's `start()` fails naming the file, when the file belongs
to another session, when a damaged record has whole records after it, when its numbers are out
of order, when it holds a number the feed would send next or later (the sequence file was
removed and the store was not), or when no sequence file is configured. Damaged or partial bytes
after the last good record are a torn tail from a crash mid-write: cut back to the last whole
record, logged (`mold_store_torn_tail`), and not an error. If a write fails later (a full
disk), the part written is cut, the store appends nothing more until a restart (logged once as
`mold_store_failed`), and the feed keeps publishing, that datagram included: the numbers it
could not store are answered as unavailable. The feed halts on the sequence file (Rule 13.6) because a reused number would
corrupt every subscriber silently; a store that cannot write only makes some numbers
unavailable, which this rule already answers, so stopping the live feed for everyone would
trade a recovery aid for the feed itself.

A subscriber treats an unavailable range as superseded by each symbol's next resync marker
(Rule 13.5): that symbol's book is unreliable from the hole until that marker, and exact again
after it. After a restart the start of day carries one for every symbol (Rule 13.3). A
subscriber that falls further behind than the journal while the feed keeps running gets no
resync of its own: it waits for the next one or, where the venue runs the snapshot service,
takes a snapshot (Rule 13.11).

The MoldUDP64 re-request server (Rule 13.8) answers from the same journal but, like every
MoldUDP64 request server, has no negative acknowledgement: it sends what it holds of the range
and nothing for the rest. A subscriber that gets nothing back for a number below the feed's
next sequence (or gets the range's later numbers and not its first) cannot tell a lost answer
from an unavailable range; it asks the SoupBinTCP service, which says unavailable with `Z`, or
treats the range as unavailable and waits for each symbol's next resync marker, as above.

### Rule 13.8 — A missed range can also be re-requested with the standard MoldUDP64 request, over UDP

With `moldRequest` on, the feed runs a MoldUDP64 request server (`include/MoldRequestServer.h`)
on its journal, bound to loopback and an ephemeral port unless configured otherwise. A request
is one UDP datagram of exactly 20 bytes, the downstream header's shape: the session (10 ASCII,
space-padded), the first sequence number wanted (8 bytes, big-endian) and a message count
(2 bytes, big-endian). The answer goes to the request's source address and port as ordinary
MoldUDP64 downstream packets of the feed's session, each no larger than the MTU (1472 bytes),
whose header number is its first message's: what the journal holds of the range, in sequence
order, a new packet wherever the journal skips a number. Per request, at most 256 messages are
answered; a subscriber that needs more asks again from the first number it still lacks.

- A datagram that is not 20 bytes, names another session, or asks for 0 messages is ignored
  and counted (`requestsIgnored`), never answered.
- The server is a UDP amplifier: a 20-byte request with a forged source sends up to 256
  messages (at most 10 datagrams) at whoever the source names. What it sends is therefore
  budgeted, in datagrams of at most 1472 bytes: 512 per second with bursts of 512 to any one
  source address (0.75 MB/s), and 2048 per second with bursts of 2048 in all (3 MB/s). A
  request is charged, before the journal is read, what its count would need if every message
  were the longest the journal takes, held or not. One that does not fit both budgets is
  dropped without an answer, spends nothing, and is counted in `requestsThrottled`; the
  subscriber asks again. A subscriber that lost all of the in-memory journal's 65536 messages
  has them back in about 4 seconds (256 requests, 2560 datagrams charged), a gap of up to
  13000 messages without waiting. At most 4096 sources are remembered, and one that has spent
  something is never forgotten to make room, so a flood of forged sources does not hand any
  address a second budget.
- The budgets limit how much a forger can have sent; they do not stop the forging. A request
  that names a subscriber's address spends that subscriber's budget, and enough of them, from
  any addresses, spend the whole server's: honest requests then go unanswered while the flood
  lasts. Before binding it to a routable address an operator must still make sure forged
  sources cannot reach it: only subscriber networks routed to it, ingress filtering of
  spoofed addresses (BCP 38) on those networks, and a firewall rule admitting only the
  subscribers' addresses to the port. Otherwise leave it on loopback and serve remote
  subscribers through the SoupBinTCP service, whose TCP handshake proves the address.
- The server answers on its own thread and socket, never on the publishing thread; a send that
  would block is dropped and counted (`sendFailures`), and the subscriber asks again.

### Rule 13.9 — Messages share a datagram, and none waits longer than one tick

A message is numbered and journaled when it is published and joins the open datagram (with a
retransmission store, it is written to the store immediately before that datagram leaves, Rule
13.7). The
datagram goes out when the next message would not fit within the MTU (1472 bytes of UDP
payload, so one 1500-byte Ethernet frame), at the feed's next `tick()` (the binary calls it at
the end of every pass of the gateway's event loop, at least every 10 ms), with every venue-wide
system event (which therefore goes out at once, after whatever was pending), at the end of the
start of day, and at stop. A subscriber therefore sees a message at most one event-loop pass
after the gateway released it. `nextSequence()` is the number the next message will carry,
pending messages included, and `messagesSent()` counts messages numbered, pending included.
Every number is covered by the durable reservation before it is assigned (Rule 13.6); when a
reservation cannot be made durable, the open datagram, all of it covered, is sent and the feed
halts before the number it could not cover. A number is never sent twice or under another
message.

### Rule 13.10 — An idle feed heartbeats, and an orderly stop ends the session

When nothing has gone out for `heartbeatIntervalNs` (1 s by default; 0 disables it), the next
`tick()` sends a MoldUDP64 heartbeat (message count 0) carrying the next sequence number, and
again after each further interval of silence. A heartbeat consumes no number. A subscriber
whose next expected number is below a heartbeat's has lost the messages in between, even if no
later data arrived, and recovers them as from any gap. An orderly stop sends what is pending
(so `S` `C`, when the binary sends it, is the last message) and then MoldUDP64 End of Session
(message count 0xFFFF) carrying the next number. A halted feed sends neither. A restart with
the sequence file continues the same session after its End of Session (Rule 13.6), so a
subscriber that stops listening at End of Session must rejoin when the venue restarts.

### Rule 13.11 — A late joiner gets the book from a snapshot, consistent with one sequence number

With the snapshot service on (`ItchVenueFeedConfig::snapshot`; `include/ItchSnapshotService.h`),
the feed applies every message it sends, with its sequence number, to a mirror of the books
(`include/ItchBookMirror.h`): per stock locate the last `R`, the last `H` and the resting orders
a subscriber that saw every message holds, in time priority within each price level. The
mirror is built from the feed's own messages only, never from a book (Rule 13.5): an `A` joins
the back of its level, `E`/`C`/`X` reduce an order in place, `D` removes it, an ITCH `U`
replacement is a new order at the back, a symbol's resync marker clears that symbol's orders
and `S` `O` clears every book. An order executed or cancelled to zero shares leaves at once.
Pinned by `tests/ItchSnapshotTest.cpp`.

A subscriber connects over TCP (loopback and an ephemeral port unless configured otherwise) and
logs in with SoupBinTCP, naming the feed's session or none; another session is refused (`J`
`S`). It is sent, each message as SoupBinTCP Sequenced Data:

1. `S` `O` (start of messages, stock locate 0): clear every book; then the last venue-wide `S`
   after it, if any, which says where the day stands (Rule 13.14);
2. for each stock locate in ascending order: its last `R`, its last `H`, then an `A` per
   resting order in time priority, with the order's current shares (and the tracking number
   and timestamp of the `A` or `U` that put it there);
3. End of Snapshot, GLIMPSE-style: `G` followed by 20 ASCII digits, zero-padded — the
   sequence number of the first live message the snapshot does **not** contain;

then End of Session (`Z`), and the service closes the connection.

**Consistency.** The snapshot is the mirror at one message boundary: every message numbered
below the End of Snapshot number is in it, none at or above it is. A subscriber that applies
the snapshot, then every live message numbered at or above that number (and none below it),
holds exactly the books of a subscriber that saw every message. A `D` for an order the
subscriber does not hold is ignored: an order executed to zero is not in the snapshot, and its
`D` may follow on the live feed. The live messages at or above the number come from the
multicast feed (buffered while the snapshot loads) or, if missed, from re-requests (Rule 13.7).

**The cut costs the publisher one copy.** The mirror's lock is taken by the publishing thread
per message and by the service for one copy of the books; it is never held across a send.
Measured (Release, Apple M-series): 25 ns per message; a copy of 10,000 resting orders,
45-60 µs median and under 130 µs worst, once per snapshot.

**Limits.** At most 8 connections at once; a peer address may connect 4 times in a burst and
once a second after that; a connection must log in within 5 s and receive everything within
10 s of logging in. A connection over a limit is closed at once, and one that misses a time
limit is dropped: a subscriber that stops reading never holds up the publisher or another
subscriber. The kernel's send buffer is capped at 256 KiB per connection. There is no login
authentication beyond the session name; bind the service to the venue's recovery interface.

### Rule 13.12 — On a node that replicates, each term is a session of its own

A new primary cannot know the last number the old one sent, and a number used twice in one
session is dropped by every subscriber as a duplicate. So with `--replicate-listen`,
`--standby-of` or `--peers` the session is a name of at most four characters (`--itch-session`,
`OB` unless set) and the primary's term in six digits: `OB000007`. No two primaries share a
term, so none shares a session. Each session starts at 1 with a start of day (Rule 13.3)
without resync markers, and has a sequence file and a store of its own (`PATH.OB000007`): a
primary that restarts in its own term continues its session (Rule 13.6), and a node that leads
again later starts a new one. A term past 999999 is refused at the promotion. Every node of a
venue has the same `--itch-session`.

A subscriber:

1. takes the session with the **highest** term it has seen: a datagram of a later one means a
   new primary. It clears every book, expects number 1, and recovers what it missed since then
   from the new primary's re-request or snapshot service;
2. **ignores a session with a lower term**, whatever arrives on it. A primary that was replaced
   and has not heard of it still sends heartbeats;
3. does not take End of Session for the end of the day: an orderly stop sends it, and the next
   primary's session follows.

Everything a subscriber is told is committed (`docs/HighAvailability.md` §5.2), so the new
session never takes back a trade. It can lack some: messages of trades that were committed and
that the old primary had not sent when it died are not sent again. The books of the new session
include their effect, and the participants' report streams carry the trades.

### Rule 13.13 — A second line carries the same datagrams

With `--itch-dest-b` each datagram is sent to both destinations, line A then line B, with the
same bytes: data, heartbeats and End of Session. There is one sequence, so a subscriber feeds
both lines into one, applies the first copy of each number and drops the second as a duplicate;
it has a gap only where both lines lost the same number. A line that refuses a datagram, as one does
whose send buffer is full, counts it (`itchSendFailures`, `itchSendFailuresB`) and neither keeps
it from the other line nor makes the engine wait.

### Rule 13.14 — The venue's day is said by its own `S` events

Each symbol's `H` says its own state. For the venue as a whole the feed sends an `S` at stock
locate 0, worked out from the state changes it publishes, never from a clock:

| Code | Sent after | Means |
|---|---|---|
| `S` | the first book's `H` for its pre-open | the day has begun, orders are taken |
| `Q` | the first book's `H` for continuous trading after that | the market is open |
| `M`, then `E` | the last book's `H` for the close | the market is closed, no new orders today |

First and last, so a symbol halted over the open delays nothing. `M` follows every trade and
closing cross of the day; the `D`s of the orders the close cancels may follow `E`. A halt or a
volatility auction moves none of them, and neither does a book that trades before the venue's
first pre-open, so a venue that runs no sessions sends none. If one book never closes, `M` and
`E` are not sent that day, and the next day still begins with `S`.

A start of day (Rule 13.3) ends with the one code that says where the day stands: `S` before the
open, `Q` in the market's hours (a halted book counts as the state it was halted from), `E` once
every book has closed, none if no session has begun. A code is therefore a statement, not an
edge: a subscriber may hear the same one again after a restart.

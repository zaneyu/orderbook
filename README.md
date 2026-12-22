# orderbook

A limit order book and matching engine in C++20 (header-only, no dependencies), checked
against real NASDAQ data, and three trading studies built on it.

| Question | Answer |
|---|---|
| Is the engine correct? | On a full NASDAQ day, it rebuilt the books of ten stocks and agreed with the exchange on which order was first in the queue for **286,725 of 286,725** executions. That leaves out the first five minutes and price levels whose true order the public feed hides; with those levels, 99.32%. |
| Is it fast? | 48 ns to rest an order and 61 ns per fill (synthetic, one core, warm cache). The replay reads a 268.7M-message day in 21 s while building ten books; about 8 s of that is its own CPU time, the rest is waiting for `gunzip`. |
| Can order flow predict the next price move? | **Yes**, weakly: 4.4% out-of-sample R² at one second. |
| Can you trade on that by crossing the spread? | **No.** 0 of 112 rules make money after fees, even at zero latency. |
| Can you trade on it by quoting? | **No** at 50 µs: −$971/day on two held-out days. |
| Does adding two more exchanges (BX, PSX) help? | It predicts slightly better (+0.1 to +0.6 points of R²) but **does not trade**: 0 of 60 strategies are profitable at 50 µs with base-tier fees. |

Each study froze its final strategies, then ran them once on two days kept out of development.
[What those runs showed](#held-out-results).

**▶ Live demo: https://orderbook.pages.dev** — the same engine compiled to WebAssembly,
matching a simulated market in your browser, with two applications built on top of it:

- **Trade** — click a level to trade (your fills move the price via market impact) and
  track your working orders' fills, average price, and live P&L.
- **Execution & TCA** — work a parent order via Market / TWAP / Passive and measure
  **implementation shortfall** vs the arrival mid (bps, unfilled remainder marked at the
  end mid — no fill-selection bias), fill rate, and the side-adjusted mid move.
- **Strategies** — three autonomous bots (an Avellaneda–Stoikov market maker quoting on
  observable state only, momentum, mean-reversion) trading the same book, with scenario
  presets (calm / trending / choppy / volatile / flash crash) to watch which style wins
  by regime.

The price process is a real one (stochastic volatility, trends, fat-tailed news jumps).
Source in [`web/`](web/).

## Latency

Single-threaded, one core, warm cache (Apple M-series, `-O3 -march=native`, 1M orders
over a 65,536-tick book). `make bench`:

| op       | latency         | throughput      |
|----------|-----------------|-----------------|
| `rest`   | **48 ns**       | 21 M ops/s      |
| `cancel` | **79 ns**       | 13 M ops/s      |
| `match`  | **61 ns/fill**  | 16 M fills/s    |
| `sweep`  | **32 ns/fill**  | 32 M fills/s    |
| `mixed`  | **105 ns/op**   | 10 M ops/s      |

`mixed` is a realistic interleave of adds, cancels, and marketable orders — the number
that reflects normal use. `sweep` is one marketable order walking ~33k one-maker levels
back to back: the deep multi-level case, including the occupancy refresh per emptied
level. The `rest` loop is measured after a warmup pass so it's steady state, not
first-touch page faults, and every loop carries a compiler barrier (`do_not_optimize`).

**Tail latency** matters more than the mean in trading. Per-op percentiles (steady_clock,
unpinned thread). The benchmark subtracts the median cost of an empty timed region, which
reads 0 ns at this clock's ~42 ns tick (its mean is about 20 ns), so in practice nothing
is subtracted:

| op            | p50    | p99    | p99.9  | note |
|---------------|--------|--------|--------|------|
| `rest`        | 42 ns  | 167 ns | 291 ns | pure insert, warm |
| `cancel`      | 125 ns | 333 ns | 458 ns | dense book, random order — cache-miss variance |
| `cancel-best` | ~42 ns | ≤84 ns | ≤84 ns | sparse book, every cancel empties the best level |

(`cancel-best` values are quantized to the ~42 ns macOS timer tick — everything up to
p99.9 lands within 1–2 ticks, so read them as "one to two clock ticks", not exact.)
`cancel-best` is the workload the dense benchmark structurally avoids — every cancel
forces the bitmap best-refresh — and it's *faster* than the dense case, which is the
"near-O(1) refresh" claim actually being measured instead of assumed. The p99.9+ far
tail (µs) is OS scheduling, not the algorithm — the hot path allocates nothing, so there
are no malloc/rehash spikes. Characterising the true far tail needs core isolation + a
cycle counter; the benchmark is honest that it doesn't do that.

The `cancel` mean in the first table (79 ns) is below the median here (125 ns) because the
bulk loop lets the CPU overlap consecutive, independent cancels, and timing each one
restricts that. In a separate run on identical books, a pipeline barrier between cancels,
with no clock calls, raised the bulk figure from about 89 ns to about 300 ns.

### Per-message latency on real flow

`./itch_replay --latency` times each book message of a real day as it is applied:

```bash
make tools
gunzip -c 12302019.NASDAQ_ITCH50.gz | ./itch_replay --latency -
```

These are **not clean numbers**. The machine (Apple M1 Pro, 10 cores, macOS, Apple clang 17,
`make tools` flags) was running other work, with a 1-minute load average of 4.6 to 6.9 and a
15-minute one near 12. Each cell is the range over three runs on
`12302019.NASDAQ_ITCH50.gz`, in ns:

| message          | count     | mean    | p50     | p99         | p99.9       |
|------------------|----------:|--------:|--------:|------------:|------------:|
| add              | 5,347,244 | 240–264 | 208     | 667–2,916   | 4,208–4,416 |
| execute          |   311,513 | 305–348 | 167–208 | 1,417–3,250 | 4,583–4,834 |
| cancel (partial) |   140,497 | 114–135 | 42      | 708–834     | 3,875–4,375 |
| delete           | 5,117,624 | 230–267 | 84      | 1,166–3,208 | 4,500–4,791 |
| replace          |   638,743 | 406–446 | 292–333 | 1,333–3,250 | 4,750–5,083 |

The p99 moves by up to 4x between runs, so read the tails as an upper bound for this setup,
not as a property of the engine.

Each sample covers `BookBuilder::apply` for one message on one of the ten tracked books:
decoding, the builder's order lookup (a `std::unordered_map`, which allocates on an add and
frees on a delete) and the engine operation. It is not the engine alone, and it is not
comparable with the synthetic figures above: the day's other messages are parsed between
samples, so the book is often out of cache. The timer is included. Two back-to-back clock
reads cost about 20 ns on average (p50 0, p99 42, at a ~42 ns tick), so small percentiles
move in steps of one tick. A `replace` is a delete plus an add, counted only in its own
row. The default replay path takes no timestamps per message.

## Operations

Limit, market, **IOC** (immediate-or-cancel), **FOK** (fill-or-kill), **modify**
(cancel/replace), and cancel — all price-time priority. `modify` keeps time priority on a
same-price size *decrease* and re-queues (loses priority, may cross) on any price change or
size increase, the standard exchange rule. Every one is checked against the reference in the
differential fuzz.

## Allocation contract — measured as an envelope, not a slogan

After a sized construction (`reserve_orders` ≥ peak live orders), the **engine performs
zero heap allocations of its own** on `add_limit` / `cancel` / `add_market`. Order nodes
come from a reused free list; the id→slot index is a custom open-addressing flat map
(`flat_id_map.hpp`) with backward-shift deletion — not a node-based
`std::unordered_map` that would `malloc` on every insert and `free` on every erase.

The honest boundaries, each pinned by its own audit case (`tests/test_alloc_audit.cpp`,
which instruments global `new`/`new[]`/aligned-`new` and starts with a positive control
proving the interception works):

- **Sized book, any op mix** — zero allocations across 200k rests + 100k matches +
  100k cancels, *and* across one market order sweeping 50k makers.
- **Fills go into your vector.** `match` appends a `Trade` per fill to the
  caller-provided `out`; if you don't reserve it for the deepest sweep you can see, the
  *vector* reallocates (amortized). The audit pins this as the only allocation source.
- **The default (unsized) constructor is not malloc-free** — pool growth and index
  rehash allocate, amortized-doubling. Size the book if you care about latency.

## Is it correct? (the part that matters)

A matching engine is only as good as its correctness proof. The core is validated by a
**differential fuzz test**: the same stream of random operations is applied to the fast
engine *and* to a deliberately naive `ReferenceBook` (std::map + std::deque), and their
**fills are compared after every operation**, with a genuinely deep state comparison
(best prices, live-order count, per-level aggregates, the **per-order FIFO queue at
every populated level**, and the L2 snapshot walk) every 16 ops and at the end — across
limit, market, IOC, FOK, modify, and cancel.

The fuzz is adversarial on purpose: ~6% of ops draw inputs the happy path never
produces — out-of-range and ladder-edge prices, zero and near-2^32 quantities, duplicate
and reused ids, taker tags colliding with resting ids — and half the modifies target the
order's own price to exercise the in-place-decrease branch that uniform draws hit with
p≈1/4096. 180,000 ops across three fixed seeds locally; CI adds a **run-varying seed**
(printed on divergence for reproduction) so it explores a new trajectory every push.
117 test cases across eight suites, plus the same differential treatment for the
supporting data structures (including a hash-flood test that inverts the finalizer
exactly the way an attacker would, and fails if the hash seed is ever dropped):

- `test_orderbook`  — engine vs naive reference book (differential fuzz + units)
- `test_occupancy`  — the best-pointer bitmap vs a brute-force `std::set`
- `test_flat_id_map`— the flat hash map vs `std::unordered_map`
- `test_alloc_audit`— the engine's allocation envelope (see above)
- `test_itch`       — the ITCH parser / book builder / queue simulator (below), and a
  fixed-seed fuzz that feeds the parser and builder damaged messages, lengths and stream ends
- `test_features`, `test_mm_sim`, `test_multi_venue` — the simulators behind the studies

```bash
make test    # all eight suites, incl. the differential fuzz  -> SUCCESS
```

CI runs the full 180k-op fuzz in the Release job, every suite under **ASan + UBSan**
(20k ops/seed there — sanitizers are slow, memory-safety coverage doesn't need the full
sweep), the benchmark, and a job that compiles the engine + bindings to **WebAssembly**
and builds the web app, so the demo target is inside the "CI green" evidence too.

## Validated by NASDAQ itself: full-day ITCH replay

The strongest oracle isn't a reference implementation — it's the venue. `itch/` parses
raw **NASDAQ TotalView-ITCH 5.0** (the real L3 feed) and drives one engine book per
symbol through an entire trading day: adds rest via `rest_only` (the venue already
matched — executions arrive as their own events, and pre-open books are legitimately
crossed), executions and partial cancels become in-place decreases, replaces lose
priority, exactly per the spec.

```bash
make tools
gunzip -c 12302019.NASDAQ_ITCH50.gz | ./itch_replay -      # sample days: emi.nasdaq.com
```

Full day of 2019-12-30, ten liquid symbols (AAPL MSFT INTC AMD NVDA TSLA CSCO QQQ SPY FB):

- **268,744,780 messages in 21.2 s, or 12.7M msgs/s**, through `gunzip`, parsing and book
  building. `gunzip` is the bottleneck: in a 22.6 s rerun the replay used 7.8 s of CPU.
- **Front-of-queue fidelity: 286,725 / 286,725 = 100.0000%.** Before applying each
  regular-hours execution, the replay asserts the executed order is *exactly* the order
  our book holds at the head of the best-price FIFO — price-time priority validated
  order-for-order by the exchange's own matching, 287k times in one day.
- **Zero** unknown refs, rejected rests, quantity underflows, or regular-hours crossing
  adds — and at the close, every book drains to **exactly 0 resting orders**: no state
  drift across 6.0M adds / 311k executions / 5.9M cancels+deletes / 639k replaces.

The fidelity metric is defined honestly, and each exclusion is evidenced from the feed
(see `itch/book_builder.hpp`): `C` executions trade at *non-display* prices (crosses,
price improvement — a different matching path); opening-process releases and price-slid
re-displays appear mid-session carrying their original *entry-time* priority (their
old-vintage order refs prove it), which public ITCH does not expose — levels holding
one are excluded ("clean levels") via a per-book ref watermark. Including even those
unreconstructible levels, fidelity is still 99.32% steady-state.

**Matching path** (`./itch_replay --match-mode -`). The checks above apply executions as
decreases, so they never run `match()`. Match mode does: ITCH prints one `E` per maker an
aggressive order hits, back-to-back with one timestamp and consecutive match numbers
(on this day every same-timestamp, same-side `E` continuation has match number +1 and no
message in between). Each such run is replayed into the engine as
`add_ioc(opposite side, worst price in the run, total visible qty)`, and the emitted
`Trade`s must equal the venue's fills exactly: maker ref, quantity, price, order. Any
other message (incl. `C`, `P`, `D`) ends a run. After each run, every touched level's FIFO
is compared with the decrease-path result; on a mismatch, those levels are rebuilt from
the venue's state so the error does not carry into later runs. Same day:

- **181,353 aggressor runs, 301,420 fills compared** (56,442 multi-fill runs, longest 265).
- **Clean levels: 173,618 / 173,618 runs exact (100%).** Unfiltered: 180,872 / 181,353
  (99.73%). All 481 misses are `wrong maker` on levels holding a released order, where the
  venue filled an older-ref (earlier-entry) order ahead of our head. No wrong-qty,
  wrong-price, extra or missing fills. Book state after each exact run matched the
  decrease path every time. Full replay in match mode: ~22 s, also limited by `gunzip`.

## Queue-position simulator: P(fill) from real L3 flow

`./queue_sim` rides the same replay: at a fixed market-time cadence it inserts a
**phantom passive order** joining the back of the best-bid queue and tracks it
*exactly* — it snapshots the set of real order refs ahead at insertion; their
executions/cancels drain `ahead`; once `ahead == 0`, display-price volume trading at
that price fills the phantom; a same-side execution strictly through the price fills
the remainder (the level was consumed). The phantom never touches the real book, and
the stated one-sided assumption (our order changes nobody's behaviour) is the standard
one for this kind of study.

```bash
make tools
gunzip -c 12302019.NASDAQ_ITCH50.gz | ./queue_sim --every 15 --horizon 120 --qty 100 --csv trials.csv -
```

That command prints this table: 15,590 trials, 100-share phantoms, 120 s horizon, one row
per decile of queue ahead at insertion. Time to first fill is the median over trials that
got any fill.

| decile | queue ahead (sh) | P(any fill) | P(full fill) | P(traded through) | median time to first fill |
|-------:|------------------|------------:|-------------:|------------------:|--------------------------:|
| 1      | 1–30             | 84.7%       | 83.4%        | 58.8%             | 9.3 s                     |
| 2      | 30–100           | 83.5%       | 82.0%        | 52.7%             | 8.0 s                     |
| 3      | 100–200          | 86.1%       | 84.4%        | 49.4%             | 7.7 s                     |
| 4      | 200–300          | 85.8%       | 84.4%        | 43.0%             | 7.9 s                     |
| 5      | 300–500          | 85.5%       | 84.3%        | 37.7%             | 7.1 s                     |
| 6      | 500–800          | 85.3%       | 84.0%        | 26.4%             | 8.4 s                     |
| 7      | 800–1,266        | 81.6%       | 80.8%        | 18.9%             | 10.2 s                    |
| 8      | 1,266–1,904      | 76.7%       | 75.7%        | 12.6%             | 14.5 s                    |
| 9      | 1,904–3,177      | 68.9%       | 67.9%        | 11.4%             | 20.1 s                    |
| 10     | 3,179–25,670     | 64.7%       | 63.9%        | 16.2%             | 22.6 s                    |

The chance of a fill is about flat, 83.5% to 86.1%, up to roughly 800 shares ahead, then
falls to 64.7% in the deepest decile. Time to first fill is not monotone: 7 to 9 s up to
800 shares, rising to 23 s in the deepest. Thin levels are swept far more often:
trade-through falls from 59% in the first decile to 11% in the ninth, then is 16% in the
tenth. Event-order anomalies across all trials: 0. The command also writes a per-trial
CSV.

## Research: does order-flow imbalance predict the next move?

[`research/`](research/README.md) turns the replay into a predictability study.
`./features` samples every book on a 100 ms grid (top-5 depth, queue imbalance,
Cont–Kukanov–Stoikov OFI, signed aggressive volume; no look-ahead, unit-tested) and
`research/run.sh` fits time-split, purged, HAC-inferenced regressions on the same day.
The CKS contemporaneous relation replicates (10 s R² 0.47–0.74 across the ten names).
Queue imbalance predicts the next mid move out of sample (pooled OOS R² 0.6% at 1 s;
2.6–8.1% at the best horizon and 67–87% hit rates at 1 s in the six one-tick names), while lagged OFI adds little beyond it.
The predicted move sits inside the half-spread: a cost-aware taker rule loses money in the
test period at every horizon and every fee down to zero, and passive fills are adversely
selected.

A five-day follow-up (walk-forward by day) widens the feature set:
multi-level OFI, touch add/cancel/execute flows, hidden executions, trade-sign
persistence and cross-asset ETF/component terms. It adds LightGBM and backtests the
taker against the real event stream at 0 / 50 µs / 1 ms / 100 ms latency. Prediction
improves (pooled 1 s OOS R² 2.2% → 4.4%; SPY/QQQ lead the components by about a second).
Trading on it does not pay: 0 of 112 taker rules make money after fees on the walk-forward
test days, even at zero latency, because the strongest forecasts cover at most about a third
of a round trip. See [`research/README.md`](research/README.md) and
`research/HYPOTHESES.md`.

## Research: can a passive market maker make money on this flow?

[`research/MM_README.md`](research/MM_README.md) tests the maker side.
`itch/mm_sim.hpp` / `./mm_backtest` run many quoting strategies in one replay. Phantom
bids and asks are tracked with the queue simulator's exact rules (a differential test
holds them equal). Every action pays a configurable latency (cancels in flight don't
save you; re-posts lose priority), the backtest charges a rebate/take-fee schedule,
caps inventory, flattens at the close, and decomposes P&L into spread, rebate, adverse
selection at 100 ms–60 s, and inventory drift. Over five dev days, 47 specs x 4
latencies, with leave-one-day-out and walk-forward selection:
- Naive quoting loses 0.76 ticks/share to adverse selection against 0.70 of spread +
  rebate.
- Queue-imbalance and microprice filters reach a small positive edge only at ≤ 5 µs.
- At 50 µs one out-of-sample result is positive: choosing the spec by best net P&L gives
  +$613/day leave-one-day-out (t = 1.08) and +$134/day walk-forward. That spec has a
  negative edge (spread + rebate − adverse selection, −$378/day); the profit is inventory
  drift, mostly in TSLA, not market making. Choosing by edge is negative in both tests.

The frozen config then lost on both held-out days ([below](#held-out-results)).

## Research: does adding BX and PSX help?

[`research/MV_README.md`](research/MV_README.md) replays Nasdaq, BX and PSX together.
`itch/multi_venue.hpp` merges the three feeds by timestamp and builds a combined book with
per-venue attribution. `./mv_study` measures stale quotes and inverted-venue fills on the
merged stream at 0 / 50 µs / 1 ms. Over the five dev days:
- The combined book predicts the Nasdaq mid slightly better than Nasdaq's own book
  (+0.1-0.6 pp R²).
- Taking BX on a QI signal loses money.
- Small-venue quotes left at Nasdaq's old price pay only at zero latency. By 50 µs others
  have taken the profitable ones.
- 0 of 60 strategy configs are net-positive at 50 µs with base-tier fees.

## Held-out results

Two days (2019-10-30 and 2020-01-30) were kept out of development. Each frozen strategy
was then run on them once, with no refitting. The three-venue study came last and reused
the same two days, so its test is less independent than the other two.

| Study | Frozen strategy | Held-out result |
|---|---|---|
| Crossing the spread | LightGBM forecast, 10 s horizon, 1 ms latency | 5 trades, −$48.60 in total |
| Quoting | Microprice filter, 50 µs | −$971/day, down on both days |
| Three venues | Trade on BX in the direction Nasdaq's queue leans, 50 µs | −$248/day |
| Three venues | Take stale BX quotes, 50 µs | −$57/day |
| Three venues | Take Nasdaq quotes after BX moves, 50 µs | −$1,736/day |

The three-venue rows use base-tier fees. Two days are too few to measure how much each
strategy loses, and five trades say almost nothing. No frozen strategy made money beyond
noise. The stale-BX rule was slightly positive in two reported variants: +$31/day at zero
latency (t = 0.1), and +$11/day at 50 µs with BX's top-tier credit (t = 1.0), which needs
about 15M shares a day. The prediction results (R²) were not re-tested on these days. Full tables: [taker](research/README.md),
[quoting](research/MM_README.md), [three venues](research/MV_README.md).

## Design

An **array-indexed price ladder**. Prices are integer ticks in `[0, num_ticks)`. Each
side holds a `vector<Level>` indexed by tick; each `Level` is an **intrusive FIFO** of
order nodes drawn from a **reused pool**. Two structures keep every operation fast:

- **A two-level occupancy bitmap per side** (`occupancy.hpp`) marks which levels are
  non-empty, so moving the cached best-bid/ask to the next populated level is a
  bit-scan — no linear tick walk when a far level empties.
- **A flat open-addressing id map** (`flat_id_map.hpp`) gives expected-O(1),
  allocation-free id→slot lookup for cancels and maker removal. Its hash is **seeded per
  instance**: an unseeded splitmix64 finalizer is a fixed, publicly invertible bijection,
  so a client who controls order ids could precompute a colliding set and collapse
  probing to O(n) per op (~900× measured). The seed kills the offline attack.

| operation  | cost                                                        |
|------------|-------------------------------------------------------------|
| `add_limit`| O(1) to rest; O(fills) when it crosses                      |
| `cancel`   | O(1) unlink + O(1) id-map erase + a bit-scan best refresh   |
| `match`    | O(1) per fill + a bit-scan best refresh per emptied level   |

The bit-scan touches at most ~`ticks/4096` summary words — O(ticks/4096) worst case, not
literally O(1); a handful of words for any realistic tick count (16 words at 2^16 ticks),
with no per-tick linear-scan blowup (the flaw a plain ladder has when the best level
empties far from the next one). Measured, not assumed: the sparse `cancel-best`
benchmark drives exactly this path at a p99 of one to two ~42 ns clock ticks.

## Usage

```cpp
#include "orderbook/order_book.hpp"
using namespace ob;

OrderBook book(/*num_ticks=*/1 << 16, /*reserve_orders=*/1'000'000);
std::vector<Trade> fills;

book.add_limit(1, Side::Sell, /*price=*/101, /*qty=*/10, fills);  // rests
book.add_limit(2, Side::Buy,  /*price=*/101, /*qty=*/6,  fills);  // crosses -> 1 fill of 6
// fills == { Trade{taker=2, maker=1, price=101, qty=6} }

book.best_ask();                 // 101  (4 left resting; valid only when has_ask())
book.modify(1, 101, 3, fills);   // shrink at same price -> keeps time priority
book.add_ioc(4, Side::Buy, 101, 100, fills);   // fills what crosses, discards the rest
book.add_fok(5, Side::Buy, 101, 100, fills);   // all-or-nothing (0 if filled, else qty)
book.cancel(1);                  // true
book.add_market(6, Side::Buy, 100, fills);  // sweeps the opposite side; never rests
```

Header-only: `#include "orderbook/order_book.hpp"` and add `include/` to your path.

## Build

```bash
make test && make bench          # or:
cmake -B build && cmake --build build && ctest --test-dir build
```

Requires a C++20 compiler. No dependencies.

## Layout

```
include/orderbook/  order_book.hpp    the engine (array ladder + intrusive FIFO pool)
                    occupancy.hpp     two-level bitmap for near-O(1) best-level finding
                    flat_id_map.hpp   open-addressing id->slot map (seeded, allocation-free)
                    types.hpp         OrderId / Price / Qty / Side / Trade
itch/               itch.hpp          NASDAQ TotalView-ITCH 5.0 stream parser
                    book_builder.hpp  feed -> engine books + venue-validation counters
                    queue_sim.hpp     phantom-order queue-position simulator
                    features.hpp      fixed-clock OFI / queue-imbalance feature sampler
                    mm_sim.hpp        passive market-making backtester (phantom quotes, latency)
                    multi_venue.hpp   k-way merged replay of several venues + combined book
                    mv_study.hpp      stale-quote / inverted-venue / clock measurements on it
tools/              itch_replay.cpp   full-day replay: throughput + validation report
                                      (--latency: per-message timing)
                    queue_sim.cpp     fill-probability study -> table + per-trial CSV
                    features.cpp      100 ms feature grid -> CSV for research/
                    mm_backtest.cpp   strategy grid over a day -> per-symbol P&L decomposition
                    mv_study.cpp      Nasdaq+BX+PSX merged replay -> CSV for research/mv
                    alloc_check.cpp   which allocation rule (FIFO / pro rata) a venue's fills follow
tests/              test_orderbook.cpp   differential fuzz + unit scenarios
                    test_occupancy.cpp   bitmap vs brute force
                    test_flat_id_map.cpp map vs unordered_map
                    test_alloc_audit.cpp the engine's allocation envelope
                    test_itch.cpp        parser / builder / match-mode / queue-sim scenarios,
                                         malformed-input fuzz
                    test_features.cpp    hand-computed OFI/MLOFI, touch flows, hidden fills,
                                         probes, QI triggers, grid no-look-ahead
                    test_mm_sim.cpp      queue fills, latency, priority, accounting, vs QueueSim
                    test_multi_venue.cpp merge order/ties, combined BBO, stale windows, QI triggers
                    reference_book.hpp   naive oracle (std::map/deque)
                    framework.hpp        tiny zero-dep test harness
bench/              bench.cpp         rest / cancel / match / sweep / mixed + percentiles
research/           ofi_study.py      OFI / QI predictability + tradability study (README.md)
                    mm_study.py       market-making grid: LODO / walk-forward (MM_README.md)
                    taker/            five-day walk-forward taker study (run.sh, per stage)
                    eval_lockbox.sh   frozen taker config on held-out days, no refitting
                    mv/               three-venue study (MV_README.md, MV_HYPOTHESES.md)
                    eval_mv_lockbox.sh frozen multi-venue configs on held-out days
```

## Scope & non-goals

Deliberately focused: single-threaded (not safe for a concurrent snapshot reader),
single-symbol, integer tick prices, limit + market orders with price-time priority.
Accessors expose sentinels on an empty book (`best_bid() == -1`,
`best_ask() == num_ticks()`), valid only when `has_bid()/has_ask()`. Per-order `Qty` is
32-bit; per-level totals are 64-bit, so depth stays exact no matter how many orders
stack at one price.
Natural extensions (not included): stop/pegged orders, self-trade prevention, price
bands / limit-up-limit-down, per-symbol sharding, a lock-free SPSC ingress, and L2/L3
snapshot streaming. The engine is the core; those are layers on top of it.

## License

MIT.

# Hypothesis log: multi-venue study (branch feat/multivenue)

Every hypothesis and strategy config evaluated on the development days, including the
failures. Dev days: 2019-01-30, 03-27, 07-30, 08-30, 12-30. Lockbox days (2019-10-30,
2020-01-30) were not read, replayed or extracted for any venue; every stage refuses them
unless `LOCKBOX_EVAL=1`, which only `research/eval_mv_lockbox.sh` sets.

## Declared before any strategy P&L was computed

- **Validation.** Walk-forward by day (select on all earlier dev days, score the next: four
  test days) and leave-one-day-out (five folds). For H1 the models, scaling and
  hyperparameters are the taker study's, unchanged (`research/taker/models.py`).
- **Primary latency 50 µs** for H2-H4 (a co-located taker). 0 and 1 ms are reported as
  sensitivity, not as separate chances to win. 0 µs is an upper bound: it means reacting
  before the next distinct timestamp in the merged feed.
- **Primary fees: base tier** (no volume tier), per venue and date (`research/mv/fees.json`).
  Best published tier and a fee sweep are sensitivity.
- **Primary P&L: mark-out** to the combined (Nasdaq + BX + PSX) mid at the config's horizon,
  net of the entry venue's taker fee, 100-share IOC clips, entries non-overlapping per
  symbol. Round trip (exit by crossing the combined touch at the horizon on the cheapest
  venue there) is reported next to it.
- **Selection rule for the frozen configs** (`research/mv/freeze.py`, `mvstrat.select`): at
  50 µs, base fees, mark-out, the config with the highest mean daily net P&L, among configs
  averaging >= 20 trades a day. Walk-forward and LODO apply the same rule to the training
  days. The frozen config is chosen on all five dev days (the rules have no fitted
  parameters).
- **Claim threshold.** A strategy counts as working only if its mean net P&L per share is
  positive with a Bonferroni-adjusted p < 0.05 over the configs compared at the primary
  latency (t-stat clustered by day x hour), and walk-forward and LODO selection are both
  positive. Then the lockbox decides.

## Disclosed: what was seen before the grids were fixed

1. A first run of `mv_study` on 2019-12-30 (to check the tool) printed descriptive H3
   numbers: stale-record counts per venue, median window, mean fill at each latency. No
   P&L was computed. The H3 grid (venue x trigger x universe x horizon) was written after.
2. The "exec" trigger split in H3 (Nasdaq's old level lost shares to an execution vs only
   cancels) was in the design before the grid ran; it is a config dimension, not a filter
   added after.
3. **H4 was added after** the H3 and clock results (both clock directions show mass near
   zero lag; the inverted venue looked like the place takers go first). It is a separate
   hypothesis with its own 12 configs, counted below.
4. `freeze.py` first failed to select anything because day labels read back from CSV lost
   their leading zero; fixed in `mvstrat.select`. No result changed.

## PSX allocation (a data question, not a test)

`itch_replay` front-of-queue fidelity on PSX: 84.6 / 81.7 / 86.0 / 87.9% on 01-30, 03-27,
07-30, 08-30, and 100.0000% on 12-30 (BX: 100% on all five). `tools/alloc_check.cpp`
compares each aggressor run at a multi-order level with three allocation rules. On the
runs where FIFO and size pro rata predict different fills (1.1-2.9k per day), pro rata
by displayed size matches 65-76% exactly and FIFO 3-4% (Jan-Aug); on 12-30 FIFO matches
100% and pro rata 0%. This fits Nasdaq's notice that PSX moved from "Price Setter Pro
Rata" to price/time on 2019-11-01 (ETA 2019-77; SR-Phlx-2020-15). The 40%
price-setter variant as implemented matches worse (52-55%), so which order PSX treated as
the price setter is not pinned down. Decision: PSX books are exact regardless (ITCH
reports every fill against its order; 0 unknown refs, 0 underflows, every book drains to
zero), and PSX is only used as a venue to take from. No passive queue simulation is run on
PSX, so its allocation rule enters no result.

## H1: combined book vs Nasdaq book (prediction)

Labels: Nasdaq mid change (primary) and combined mid change (secondary), 1/5/10/30 s.

| id | comparison | result (walk-forward, primary label) |
|---|---|---|
| H1a | ridge combined QI vs ridge Nasdaq QI | +0.07 to +0.17 pp R²; 4/4 days better at 5-30 s; LODO 5/5 |
| H1a' | ridge Nasdaq QI + combined QI vs Nasdaq QI | about 0 at 1-5 s, +0.04-0.07 pp at 10-30 s |
| H1b | ridge BOOK + combined block vs BOOK | +0.41 to +0.62 pp at 5-10 s; none at 1 s WF (+0.60 LODO) |
| H1c | LightGBM STATE + combined block vs STATE | +0.16 to +0.44 pp at every horizon, 4/4 days |

4 comparisons x 4 horizons x 2 labels = **32 prediction tests**, each under walk-forward and
LODO. Paired t across test days (n = 4 WF, 5 LODO) with a Bonferroni factor of 32: none
survives under walk-forward (best adjusted p 0.26, H1b 5 s); under LODO one does (H1b
10 s, adjusted p 0.018), H1a 10 s is at 0.07. Read: the combined book adds a small,
consistent amount of predictability; with four or five days it is borderline under a
multiple-testing haircut.

## H2: QI signal, take on BX (inverted venue)

| id | rule | grid | configs |
|---|---|---|---|
| H2 | QI (Nasdaq-only or combined, one-tick spread) crosses theta; take on BX only if BX shows >= 100 sh at the combined best; IOC at that price, BX displayed size only; hold h | src {nasdaq, combined} x theta {0.6, 0.7, 0.8, 0.9} x h {100 ms, 1 s, 10 s} | 24 |

Result: 0 of 24 positive at 50 µs with base fees (0 of 24 at 0 µs and 1 ms too). Gross
mark-out is -0.15 to -0.38 ¢/share at 50 µs: the signal recovers a fraction of the half
cent crossed. With BX's best published credit, one config is +$1.6/day in sample (2/5 days
positive); walk-forward selection -$1.5/day, LODO -$91.8/day. Frozen: `nasdaq_qi9_10s`.

## H3: stale small-venue quotes after Nasdaq moves

| id | rule | grid | configs |
|---|---|---|---|
| H3 | Nasdaq best ask rose (bid fell); IOC at the old price to a small venue still showing it, fills only from what is left at t0 + L | venue {BX, PSX} x trigger {all, Nasdaq level executed} x universe {all ten, one-tick six} x h {100 ms, 1 s, 10 s} | 24 |

Result: 0 of 24 positive at 50 µs with base fees. 1 ms: 0 of 24. 0 µs: 9 of 24 positive
(upper bound; WF selection +$114/day, LODO +$41/day). Best at 50 µs: `BX_exec_onetick_100ms`
-$9.5/day (t = -1.1), frozen. With BX's best-tier credit five BX one-tick configs are
positive in sample at 50 µs (best +$40/day, t = 1.8; frozen config +$25/day, t = 2.0,
Bonferroni p = 1), but walk-forward selection is -$18.9/day and LODO -$7.1/day.
Round trip: all 72 configs x latencies negative.

## H4 (added after H3): stale Nasdaq quotes after BX moves

| id | rule | grid | configs |
|---|---|---|---|
| H4 | BX best ask rose (bid fell); IOC at the old price to Nasdaq | trigger {all, BX level executed} x universe x h | 12 |

Result: 0 of 12 positive at any latency; gross mark-out -0.17 to -1.0 ¢/share before the
$0.0030 fee. Nasdaq quotes at BX's old price are mostly not stale: Nasdaq comes back or
holds (median window 71-84 ms; BX returns to the old price in 49% of execution-triggered
windows and 79% overall). Frozen: the least-bad config,
`NASDAQ-after-BX_exec_onetick_10s` (-$2,135/day).

## Count and haircut

- Prediction: 32 tests (H1).
- Strategies at the primary latency: 24 (H2) + 24 (H3) + 12 (H4) = **60 configs**; 180
  with the three latencies; each also under best-tier fees and round-trip P&L (720 cells).
- Haircut: Bonferroni over 60 for strategies, 32 for H1. No strategy config has a positive
  mean at the primary latency and base fees, so every Bonferroni p is 1. No strategy claim
  is made; the frozen configs are there for the lockbox to confirm or refute.

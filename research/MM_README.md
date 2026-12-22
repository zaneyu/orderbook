# Passive market making on real L3 flow: net-positive after fees, adverse selection and latency?

Five NASDAQ TotalView-ITCH days, ten names, an exact queue-position backtest, 47
strategy specs at four latencies. **No, not on this evidence.** Every passive strategy
loses to adverse selection once fills are modelled from the real queue. The best filters
(quote only where queue imbalance or the microprice favours the quote) bring the edge
(spread + rebate − 60 s adverse selection) to about +0.08–0.12 ticks per share at 0–5 µs.
That is below the noise of inventory drift. At 50 µs the edge is gone, and at 500 µs it
is clearly negative. Out of sample, no selection procedure produces a positive mean
that survives a multiple-testing haircut. The prior study found that queue imbalance
predicts the next move but does not pay as a taker signal. On the maker side it reduces
adverse selection, but not enough to pay for it.

## Data and protocol

- **Days.** Development: 01302019, 03272019, 07302019, 08302019, 12302019 (268–422M
  messages each). Lockbox, never read: 10302019, 01302020.
- **Symbols.** AAPL MSFT INTC AMD NVDA TSLA CSCO QQQ SPY FB. The six "one-tick" names
  (MSFT INTC AMD CSCO QQQ SPY) have a 1-tick NASDAQ spread almost all day. The other four
  have a NASDAQ spread wider than the NBBO, so results there are worse than they would be
  with a consolidated book.
- **Candidates.** 47 specs (`research/mm_grid.txt`) x 2 symbol universes (all ten,
  one-tick six) = 94 per latency. Latencies 0, 5, 50 and 500 µs are environments, not
  choices: selection happens separately at each one. The primary latency is 50 µs.
- **Out of sample.** Leave-one-day-out (choose on four days, score the fifth) and
  walk-forward (choose on all earlier days, score the next). Two selection rules:
  - `net`: best mean daily net P&L (the rule as first written).
  - `edge`: best mean daily spread + rebate + adverse selection at 60 s. This drops the
    inventory drift beyond 60 s, which is zero-mean for a market maker but dominates the
    variance of low-turnover specs.
  Held-out days are always scored on net P&L.
- **Units.** Dollars per day for 100-share clips, inventory cap 500 shares per symbol.
  "Ticks" are cents.

## Backtester

`itch/mm_sim.hpp` (driver: `tools/mm_backtest.cpp`) rides the `BookBuilder` replay as a
sink. All runners (strategy x latency) and all ten books run in one pass; a day with 188
runners takes 90–170 s.

**Queue model.** Phantom orders follow `QueueSim`'s exact rules. On landing at price P,
every real order resting at P is ahead of us. Executions, partial cancels and deletes of
those orders drain `ahead`. Once `ahead == 0`, display-price executions of orders behind
us fill us instead. A display-price execution strictly through P fills the remainder.
"Ahead" is decided by arrival sequence, which is equivalent to `QueueSim`'s ref set but
O(1) per post. A randomized differential test (300 synthetic streams) requires
identical fill quantity, first-fill time and anomaly count to `QueueSim`. One extra
rule: an opposite-side order *resting* at or through our price can only exist if the
real level is empty, so it would have hit us, and it fills us. This is pessimistic.
Switching it off (`--no-cross-fill`) is reported below.

**One-sided assumption.** Our orders never enter the real book. Nobody reacts to them,
our fills do not take liquidity from orders behind us, and our flattening orders walk
the real book without consuming it. For the naive strategy our passive volume is 5–22%
of NASDAQ's executed volume in the one-tick names, so the assumption is strained there.
For the filtered strategies it is 0.3–1.7%.

**Time and latency.** Strategies decide at the end of each timestamp batch: all messages
with one timestamp, such as an aggressor's sweep or both halves of a `U`. They are
re-evaluated only when L1 or their own order state changed. An action decided at t lands
at t + L, before any message stamped after t + L; L = 0 means "before the next distinct
timestamp". Until a cancel lands, the order can still fill. A re-post joins the back of
the queue. New orders are post-only: one that would cross on landing is rejected.
Strategies see their own fills at once. Market-data and order-entry delay are folded
into the single L.

**Fees and inventory.** Rebate $0.0020/sh on passive fills (rebate sensitivity is
$0.0010–0.0030, accounting only). Take fee $0.0030/sh on aggressive fills. Inventory cap:
|inventory + same-side working orders| ≤ 500. Quoting runs 09:35–15:55. At 15:55 every
agent cancels, waits for the cancels to land (late fills count), then crosses the real
book for its residual.

**Accounting** (per agent; mid = mid just before the fill event):
`net = spread + rebate − take_fee + take_cost + inv_pnl`, where
`spread = Σ s·q·(mid − price)` over passive fills,
`as_h = Σ s·q·(mid(t+h) − mid)` (adverse selection at h = 100 ms, 1 s, 10 s, 60 s), and
`inv_pnl` is all inventory P&L (it contains `as_60s` plus the drift beyond 60 s).

**Tests** (`tests/test_mm_sim.cpp`, 19 cases, in `make test`, CMake and CI including the
ASan/UBSan job):
- the exact fill once the queue ahead drains
- no fill while orders remain ahead
- trade-through and crossing-add fills
- post-only rejects
- a cancel in flight does not prevent a fill, but a landed cancel does
- L = 0 semantics
- orders arriving while our post is in flight are ahead of us
- a re-post loses priority
- a `U` inside one timestamp causes no cancel churn
- inventory cap
- the flatten waits for in-flight cancels and covers late fills
- hand-computed spread, rebate, fee, take cost, mark-outs and net
- strategy filters
- the `QueueSim` differential test

A mutation that makes the ahead test off by one fails both the unit tests and the
differential test.

## Results

### 1. Where the money goes (naive, one-tick names, mean per day)

| latency | shares | spread | rebate | AS 100 ms | AS 1 s | AS 60 s | drift > 60 s | net |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 0 µs | 3.52M | 17,784 | 7,049 | −27,224 | −27,200 | −26,948 | −172 | **−2,301** |
| 5 µs | 3.55M | 17,363 | 7,098 | −27,257 | −27,147 | −26,885 | −189 | **−2,628** |
| 50 µs | 4.54M | 14,291 | 9,073 | −28,846 | −28,167 | −27,877 | +29 | **−4,499** |
| 500 µs | 5.28M | 11,620 | 10,557 | −29,803 | −28,705 | −28,228 | +149 | **−5,917** |

Per share at 0 µs: +0.50 ticks of spread and +0.20 of rebate against −0.76 of adverse
selection. It is all there by 100 ms: fills happen when the queue in front of us
empties, which is when the level is about to break. Latency adds fills (4.5M vs 3.5M
shares) and they are worse. On 01302019, fills from the crossing-add rule (a stale bid
alone at a vacated level, hit by an incoming seller) go from 1.6% of naive fills at 0 µs
to 27% at 50 µs. The four wide-spread names lose a further $5.2k/day at 0 µs and $9.4k/day at 50 µs.

![mark-outs](figures/mm_markouts.png)

Mark-outs per passive share in the one-tick names at 50 µs (spread included). The dashed
line is the rebate: a curve has to stay above it to make money. The filtered strategies
start higher (0.38–0.55 ticks of spread at the fill, because they are filled when the
queue favours them), but all of them end below −0.2 ticks by 60 s.

### 2. Out-of-sample selection (held-out days scored on net $/day)

| latency | rule `net`: LODO mean (t) | WF mean | rule `edge`: LODO mean (t) | WF mean |
|---|---:|---:|---:|---:|
| 0 µs | −383 (−7.4) | −674 | +15 (0.04) | −483 |
| 5 µs | −522 (−4.4) | −709 | −153 (−0.38) | −473 |
| 50 µs | +613 (1.08) | +134 | −447 (−0.95) | −155 |
| 500 µs | −1,460 (−3.3) | −1,017 | −794 (−1.37) | −795 |

LODO has 5 held-out days and walk-forward 4, so t has 4 degrees of freedom. The one
positive cell (`net` rule, 50 µs) picks `x_minq2000 [all]` in every fold. That spec
quotes only when its own L1 queue holds ≥ 2,000 shares. Its edge is −$378/day; its net
comes from inventory drift in TSLA (+$4.1k over five days), NVDA (+$1.3k) and AAPL
(+$0.7k), where 10–30 fills a day leave a 500-share position open for hours. It is not
significant before any haircut (p = 0.34) and is a directional position, not a market
making result.

Per family at 50 µs (`edge` rule; each family's best re-chosen on the four training
days; Holm across the six families):

| family | OOS mean $/day | days > 0 | t | p (Holm) |
|---|---:|---:|---:|---:|
| F1 naive | −765 | 2/5 | −1.35 | 0.75 |
| F2 QI filter | −370 | 1/5 | −0.71 | 0.95 |
| F3 microprice + skew | −316 | 1/5 | −0.78 | 0.95 |
| F4 queue-aware | −1,223 | 0/5 | −2.83 | 0.24 |
| F5 toxicity | −1,253 | 0/5 | −2.80 | 0.24 |
| F6/F7 extra | −720 | 0/5 | −3.07 | 0.22 |

**Multiple testing.** At 50 µs, 1 of 94 candidates has a positive in-sample mean and
none has positive mean edge. The best in-sample daily Sharpe (0.48) is far below the
2.22 expected from the maximum of 94 zero-edge candidates with the observed dispersion
(Bailey–López de Prado). Bonferroni on its p-value gives 1.0. The one positive mean is
well inside what chance gives, so there is no result here to haircut.

### 3. Frozen candidate: `mp_e0.5`, one-tick names

`edge=0.5`: post a bid only if microprice − bid ≥ 0.5 ticks (an ask: ask − microprice
≥ 0.5). In a one-tick book this means quoting only the side with the larger queue (QI ≥
0 for the bid). It is the `edge` rule's choice on all five dev days at 50 µs.

| day | shares | spread | rebate | AS 60 s | inv P&L | net |
|---|---:|---:|---:|---:|---:|---:|
| 01302019 | 559,166 | 3,368 | 1,118 | −4,008 | −5,434 | −963 |
| 03272019 | 252,858 | 1,273 | 506 | −2,154 | −630 | +1,134 |
| 07302019 | 115,189 | 581 | 230 | −756 | −1,007 | −212 |
| 08302019 | 252,401 | 1,298 | 505 | −2,212 | −2,955 | −1,161 |
| 12302019 | 178,477 | 891 | 357 | −1,212 | −1,608 | −379 |
| **mean** | 271,618 | 1,482 | 543 | −2,068 | −2,327 | **−316** |

Daily SD $901, daily Sharpe −0.35, t = −0.78. By symbol over the five days: SPY +$834,
QQQ +$77, and losses in MSFT (−$1,334), INTC, AMD and CSCO.

| latency | 0 µs | 5 µs | 50 µs | 500 µs |
|---|---:|---:|---:|---:|
| net $/day | +101 | −15 | −316 | −991 |
| edge $/day | +223 | +211 | −43 | −600 |
| net, crossing-add rule off | +142 | −31 | −319 | −494 |

| rebate $/sh (50 µs) | 0.0010 | 0.0015 | 0.0020 | 0.0025 | 0.0030 |
|---|---:|---:|---:|---:|---:|
| net $/day | −588 | −452 | −316 | −180 | −45 |

The break-even rebate is $0.00316/sh. That is above the top NASDAQ displayed-add tiers
(about $0.0030; not checked against the 2019 schedule). Charging
the SEC Section 31 fee on sells (about $20.70 per $1M; the 2019 rate, not checked
against the fee schedule) takes the mean to −$831/day.

![latency](figures/mm_latency.png)

### 4. Robustness of the conclusion

- **Crossing-add rule off.** Naive improves a lot at high latency (−$3,032 vs −$4,499 at
  50 µs) because the stale-quote fills disappear. The filtered strategies barely move at
  ≤ 50 µs. None of the three re-run specs (`naive_c500`, `qi_0.0`,
  `mp_e0.5`) turns positive at ≥ 5 µs.
- **Each day.** For the frozen candidate only 03272019 is positive at 50 µs. The best
  families are positive on at most 2 of 5 held-out days.
- **Edge vs net.** At 0–5 µs the QI/microprice filters do have a small positive edge,
  about +0.08–0.12 ticks/share. One-sided quoting leaves inventory that drifts, and the
  drift beyond 60 s is a −$100 to −$300/day cost with a $900/day SD. Making the
  inventory-reducing side easier to fill (F7) makes it worse, because that side is the
  one QI says will be run over.

## Conclusion

On these five days a NASDAQ-only passive market maker with 100-share clips does not
make money in these names at 50 µs or slower, with or without order-book signals.
Queue imbalance and the microprice do select better fills: at 0 µs, 60 s mark-outs are
about 0.14 ticks/share better than naive. That turns naive's −0.06 tick/share edge into
+0.08, only at ≤ 5 µs, and inventory drift then swamps it. Queue-position and toxicity rules need
their cancels to land before the fill they are avoiding; at 50 µs they don't.

## Frozen config and lockbox

`research/frozen_mm.cfg` holds the spec, symbol set, primary latency (50 µs), latency
sweep and fee/window flags. To evaluate:

```bash
research/eval_mm_lockbox.sh 10302019 01302020
```

It builds the tools, streams each day with `gunzip -c`, and runs the frozen spec plus
the fixed naive baseline at 0, 5, 50 and 500 µs with no parameter changes. It writes
`research/results/mm_lockbox/<day>.csv` and prints per-day decompositions and the mean
per latency; the 50 µs row is the claim. Expectation from the dev days: net about
−$300/day, edge near zero, with a day-to-day SD of about $900.

## Caveats

- Five days. Per-day SDs are large relative to the means. The negative conclusion rests
  mostly on adverse selection, which is consistent on every day (naive edge is negative
  on all 5 days at every latency), not on net P&L.
- A strategy is re-evaluated only when its book's L1 or its own order state changes.
  `tox_ms` expiry and the `from` / `to` window depend on time alone, so nothing happens at
  the moment they pass: a quote withdrawn by `tox_ms` stays withdrawn until the next such
  change, an order can stay working after `to`, and quoting can start after `from`. This
  affects the specs in `mm_grid.txt` that use those options, including the F5 toxicity
  family; the size of the effect has not been measured. The frozen `mp_e0.5` and the naive
  baseline use none of them, so the lockbox numbers are unaffected. The simulator is left
  as is so the published results stay reproducible.
- NASDAQ book only. Fills on other venues are invisible, and wide-name spreads are not
  NBBO spreads.
- The one-sided model strains at naive participation rates (5–22% of NASDAQ executed
  volume). It gives our phantom the volume of real orders behind it.
- Opening-release priority is not public. A re-displayed order with old priority that
  executes behind us while we have shares ahead is counted as an anomaly. With nobody
  ahead of us, it fills us, which is optimistic. These are rare after 09:35.
- Hidden and midpoint liquidity is ignored, as is any queue jumping it causes.
- Rebate tiers, SEC/FINRA fees and clearing costs are not in the net (sensitivities
  above). Real costs are higher.
- The F6/F7 hypotheses were added after looking at results on three to four of the
  dev days. Selection inside the folds does not undo that, so the lockbox is the real
  test.

## Reproduce

```bash
make test                      # includes tests/test_mm_sim.cpp
research/mm_run.sh             # grid on the 5 dev days -> research/results/mm/ (about 3 min, parallel)
research/.venv/bin/python research/mm_study.py --frozen mp_e0.5 --frozen-universe onetick
```

`mm_study.py` writes `research/results/mm/report.md` (all tables above) and
`research/figures/mm_*.png`. Single runs:

```bash
gunzip -c day.gz | ./mm_backtest --spec "qi_0.0 cap=500 qi=0.0" --lat 0,50 --day D \
    --out sum.csv --fills-out fills.csv --fills-for qi_0.0 [--no-cross-fill] -
```

## Lockbox result (10302019, 01302020 — never read during development)

Frozen `mp_e0.5 cap=500 edge=0.5` on MSFT INTC AMD CSCO QQQ SPY, run once with
`research/eval_mm_lockbox.sh 10302019 01302020`, no parameter changes:

| latency | naive $/day (mean ± sd) | frozen $/day (mean ± sd) | days > 0 |
|---|---:|---:|---:|
| 0 µs   | −5,120 ± 5,201  | −624 ± 168     | 0/2 |
| 5 µs   | −5,513 ± 5,281  | −305 ± 120     | 0/2 |
| 50 µs  | −8,484 ± 7,104  | **−971 ± 1,046** | 0/2 |
| 500 µs | −12,166 ± 8,401 | −3,371 ± 1,189 | 0/2 |

Per day at 50 µs: −$231 (10302019), −$1,710 (01302020). The dev-day expectation was about
−$316/day. The microprice filter cuts the naive loss roughly 9×, but nothing is profitable.

# Short-horizon taker signals on NASDAQ ITCH: five days, walk-forward

Five development days of TotalView-ITCH (2019-01-30, 03-27, 07-30, 08-30, 12-30), the same
ten names (AAPL MSFT INTC AMD NVDA TSLA CSCO QQQ SPY FB), a much richer feature set, ridge
and LightGBM, and a taker backtest that prices latency against the real event stream.
Two further days (2019-10-30, 2020-01-30) are a lockbox: never read during development,
scored once with the frozen config below ([result](#lockbox-result-10302019-01302020--never-read-during-development)).

**Result.** The richer features and gradient boosting do predict better out of sample:
pooled 1 s R^2 goes from 2.2% with queue imbalance alone to 4.4% with LightGBM on
everything, and every walk-forward test day agrees. None of it is tradable as a taker.
On every one of 448 strategy configs (112 rules × 4 latencies), the four walk-forward
test days lose money net of fees, including at zero latency. The most extreme 0.1% of
forecasts realise 0.3–0.9 bps in the forecast direction. A taker round trip at the
spread at that moment costs 2.2–3.4 bps, so the forecasts cover 15–30% of the cost.

## What was built

- **Extractor** (`itch/features.hpp`, `tools/features.cpp`, unit-tested by hand in
  `tests/test_features.cpp`). On top of the original fields it adds: multi-level OFI
  (Xu–Gould–Howison, levels 1–5; level 1 equals CKS); prices of the top five levels; add,
  cancel and execute volume at the touch per side; hidden (`P`) executions; aggressor-run
  counts for trade-sign persistence; probe snapshots of the book at T + 50 µs and
  T + 1 ms; and an event-time trigger stream. A trigger fires on every upward crossing of
  a one-tick-spread QI level ≥ 0.6, and each carries book snapshots at +0, 50 µs, 1 ms,
  100 ms, 1 s, 5 s, 10 s and 30 s. The `P` side field is `B` on every message, so hidden
  fills are signed by price against the mid. The original 22 CSV columns are unchanged.
- **Features** (`taker/build_features.py`, ~90 columns, all causal). Book shape: QI,
  cumulative and depth-weighted imbalance over 2/3/5 levels, weighted-mid (first-order
  microprice) deviation, spread, level gaps, and depth relative to its trailing 5-min mean.
  OFI over 0.1–30 s and MLOFI over 1/10 s. Touch flows, cancel/add ratios and queue
  time-to-empty. Signed volume, hidden signed volume, trade intensity and sign
  persistence. Trailing returns, realised volatility, time of day. Cross-asset: SPY, QQQ
  and the equal-weight component basket (returns, OFI, QI), plus the residual return
  against QQQ and against the basket. Flows are scaled by trailing L1 depth.
- **Models** (`taker/models.py`). Ridge per symbol on nested feature sets (QI ⊂ BOOK ⊂
  +OFI ⊂ +FLOW ⊂ +TRADE ⊂ +STATE ⊂ +CROSS = ALL). Penalty per symbol is picked on the last
  train day; there is no intercept and features are winsorised and standardised on train
  only. LightGBM is pooled with symbol as a categorical, and its round count comes from
  early stopping on the last train day. Horizons are 1, 5, 10 and 30 s. Walk-forward
  trains on all earlier days (four test days); leave-one-day-out has five folds. Labels
  end inside their own day, so day splits need no purge.
- **Backtest** (`taker/strategy.py`). Each entry is an IOC for 100 shares, limited at the
  price needed to fill against the book at decision time and executed against the book
  after the latency, walking levels up to that limit. Partial and missed fills are kept.
  The exit is a market order walking the book. Fees are $0.003/share per side with no
  rebate, there are no fills at mid, and each symbol holds one position at a time. The
  grid rules use 50 µs and 1 ms probes, and the next grid row for 100 ms. The event-time
  QI rule uses the trigger probes.
- **Hypothesis log**: `HYPOTHESES.md` covers 40 prediction tests and 112 strategy configs
  at the primary latency (448 with latency sensitivity), and discloses the design changes
  made after seeing dev data.

## Prediction (walk-forward, 4 test days, mean ± se across days)

Pooled OOS R² (%) against the zero forecast:

| model | features | 1 s | 5 s | 10 s | 30 s |
|---|---|---|---|---|---|
| ridge | QI only | 2.24 ± 0.71 | 1.90 ± 0.26 | 1.28 ± 0.20 | 0.55 ± 0.14 |
| ridge | book shape | 1.61 ± 1.44 | 1.63 ± 0.44 | 1.09 ± 0.25 | 0.09 ± 0.24 |
| ridge | + OFI/MLOFI | 1.76 ± 1.32 | 1.74 ± 0.41 | 0.97 ± 0.48 | 0.21 ± 0.36 |
| ridge | + touch flows | 1.52 ± 1.40 | 1.43 ± 0.67 | 0.48 ± 1.00 | −1.14 ± 1.81 |
| ridge | + trades/hidden | 1.93 ± 0.93 | 1.28 ± 0.77 | 0.20 ± 1.21 | −1.73 ± 2.30 |
| ridge | + returns/vol | 1.95 ± 0.90 | 1.23 ± 0.85 | 0.17 ± 1.29 | −1.88 ± 2.39 |
| ridge | + cross-asset (ALL) | 2.96 ± 0.69 | 1.46 ± 1.17 | 0.04 ± 1.77 | −2.45 ± 3.07 |
| LightGBM | book shape | 2.68 ± 0.73 | 1.85 ± 0.25 | 0.78 ± 0.51 | −1.36 ± 1.54 |
| LightGBM | own-symbol (STATE) | 3.73 ± 0.55 | 2.21 ± 0.32 | 0.93 ± 0.64 | −1.85 ± 2.03 |
| LightGBM | ALL | **4.37 ± 0.52** | **2.62 ± 0.48** | 1.08 ± 0.70 | −1.60 ± 1.92 |

Pooled IC at 1 s rises from 0.17 (QI) to 0.21 (LightGBM ALL). The 1 s hit rate on non-zero
moves rises from 61.2% to 62.6%. Leave-one-day-out gives the same ranking with less
day-to-day noise (1 s: QI 2.31 ± 0.36, ridge ALL 3.32 ± 0.49, LightGBM ALL 4.66 ± 0.55;
30 s: all models at 0.3–0.6%).

- **Queue imbalance is still most of the signal.** Linear additions beyond QI (deeper
  imbalance, MLOFI, touch flows, trade signs, hidden flow, returns, volatility) do not
  improve walk-forward R^2 at any horizon. At 10–30 s they make it worse: those
  coefficients do not carry over from one day to the next. Leave-one-day-out, with four
  train days per fold, recovers a small gain (+0.2–0.4 pp at 1 s).
- **Nonlinearity helps at short horizons.** LightGBM ALL beats ridge ALL by
  1.42 ± 0.36 pp at 1 s on every test day, and by 1.16 ± 0.70 pp at 5 s. At 30 s the
  difference is not distinguishable from zero, and every model except QI is at or below
  zero walk-forward.
- **Cross-asset lead-lag runs from ETFs to components, at about 1 s.** Adding SPY/QQQ/basket
  features raises component R² by 0.7–1.0 pp at 1 s (LightGBM / ridge), the largest
  single block after QI, and by under 0.5 pp at 5 s or more. The reverse direction
  (basket → ETFs) adds nothing: −0.5 to +0.3 pp at 1 s.
- **One-tick names carry the predictability.** At 1 s, LightGBM ALL reaches 6.7–7.4% R²
  on AMD, CSCO and INTC, 4.5–4.8% on MSFT and QQQ, and 1–3.6% on the wide NASDAQ-spread
  names (AAPL, FB, NVDA, TSLA). SPY is the exception: it is the only name where
  LightGBM (1.3%) loses to ridge QI (3.0%).

![oos r2](figures/taker_fig1_oos_r2.png)

## Tradability

**Edge vs cost.** On each day and symbol, take the top 1% or 0.1% of |forecast|. Measure
the realised mid move in the forecast direction against the cost of crossing in and out
at the spread at that moment (spread + 2 × $0.003):

| forecast | h | realised (bps) | round-trip cost (bps) | ratio |
|---|---|---:|---:|---:|
| LightGBM ALL, top 0.1% | 1 s | 0.58 | 3.37 | 0.17 |
| LightGBM ALL, top 0.1% | 10 s | 0.88 | 3.37 | 0.26 |
| ridge QI, top 0.1% | 30 s | 0.66 | 2.15 | 0.31 |
| LightGBM STATE, top 1% | 30 s | 0.92 | 2.93 | 0.31 |

The most confident forecasts pay at most about a third of a taker round trip. Selecting
harder concentrates the trades in wide-spread moments, so the cost rises along with the
edge.

**Strategy grid** (`taker/strategy.py`, walk-forward predictions, 100-share clips):

- MODEL: cross when |forecast| > (1+m)(half-spread + fee), with m ∈ {0, 1, 2}. Models are
  ridge QI, ridge ALL, LightGBM STATE and LightGBM ALL, horizons 1–30 s. Exit after h, or
  on a forecast sign flip capped at 4h. That makes 96 configs.
- QI (event time): spread is one tick and QI crosses θ ∈ {0.6, 0.7, 0.8, 0.9}. Buy the ask
  or sell the bid, and exit after h. That makes 16 configs.
- Each is run at latencies of 0, 50 µs, 1 ms and 100 ms.

| | result |
|---|---|
| configs with positive mean daily P&L | **0 of 112 at 1 ms; 0 of 112 at 0 µs** |
| best MODEL config, by net bps/trade | ridge ALL, 5 s, m = 2, flip exit: −0.10 bps over 53 trades (4 days) |
| QI rule, trade-weighted net bps (0 / 50 µs / 1 ms / 100 ms) | −1.47 / −1.50 / −1.57 / −1.65; gross mid-to-mid +0.3 to +0.5 |
| LightGBM ALL, all configs, net bps (same latencies) | −1.12 / −1.12 / −1.13 / −1.21 |

- **Latency is not the binding constraint.** Going from 0 to 1 ms costs 0.01–0.1 bps per
  trade. The QI event-time rule is hit hardest, because it trades right after queue
  depletions, when others are racing for the same price. Even at 0 latency, every rule is
  more than 1 bps per trade short.
- The QI trigger rule trades 4.6k–33k times a day. It earns +0.3 to +0.5 bps gross
  mid-to-mid and loses about 1.5 bps net, which is the shape of the one-day result
  repeated on five days.
- Raising the margin m cuts trades faster than it raises the edge per trade. The best
  configs at m = 2 trade a few times to a few dozen times a day and still lose.

![pnl vs latency](figures/taker_fig2_pnl_vs_latency.png)

## Frozen candidate (`frozen_taker.json`)

The selection rule was declared in `HYPOTHESES.md` before the strategy runs: the highest
mean daily net P&L at 1 ms latency, with at least 20 trades per day on average. It picks:

```json
{"rule": "MODEL", "model": "lgbm_STATE", "h": "10s", "m": 2.0, "exit": "flip"}
```

The rule is LightGBM on own-symbol features plus time of day, with a 10 s horizon. It
crosses when |forecast| > 3 × (half-spread + fee) and exits on a forecast sign flip,
capped at 40 s. It trades 100 shares with $0.003/share per side, at a primary latency of
1 ms. The model is refit on all five dev days, with its round count set by early
stopping on 12-30, and saved in `taker/frozen/lgbm_STATE_10s.txt`.

Walk-forward record:

- 222 trades, −0.37 bps per trade, −$54 per day.
- Trades are concentrated: 209 on 03-27, 13 on 12-30, none on 07-30 or 08-30.
- Cluster-robust t = −1.23 (9 day-hour clusters). Bonferroni p = 1 over 112 configs.
  Deflated Sharpe 0.00.

**This is not a working strategy.** It is the least-bad config under the declared rule and
is frozen so the lockbox can confirm or refute it. The expected lockbox result is a
small loss on few trades. Its trade count is fragile because the threshold is a fixed
multiple of cost and the refit model's forecast scale differs from the walk-forward
models. On 12-30 the refit model fires once.

Run the lockbox evaluation (extraction, features, prediction and backtest, no refitting):

```bash
research/eval_lockbox.sh 10302019 01302020
```

It prints per-day and pooled results at all four latencies, plus 500- and 2000-share clips
at 1 ms, and writes `results/taker/frozen_eval_*.csv`.

## Reproduce (dev days)

```bash
research/taker/run.sh extract      # ~1 min/day, streamed from the .gz; parquet in $ORDERBOOK_DATA/taker
research/taker/run.sh features
research/taker/run.sh models       # walk-forward + leave-one-day-out, ~35 min
research/taker/run.sh strategies   # 448 configs x 4 days, ~12 min
research/taker/run.sh freeze
research/taker/run.sh report       # results/taker/report.md (all tables), figures/taker_*.png
```

`ORDERBOOK_DATA` defaults to `~/orderbook-data`. Lockbox days are refused by
every stage unless `LOCKBOX_EVAL=1`, which only `eval_lockbox.sh` sets.

## Caveats

- **Five days is still few.** Errors clustered by day have n = 4 or 5. Daily Sharpe ratios
  over 4 days are reported because they were asked for, but carry little information.
  The per-trade cluster t-stats use day×hour clusters.
- **NASDAQ book only, not the NBBO.** For AAPL, FB, NVDA and TSLA, the NASDAQ spread is
  wider than the consolidated one, so taker costs there are overstated. A router hitting
  the NBBO would pay less, but the one-tick names lose too, and they are unaffected.
- **Fees.** $0.003/share is NASDAQ's base taker fee (no volume tier); its best published
  taker tier was $0.0029 ([`mv/fees.json`](mv/fees.json)). A cheaper venue would help at
  the margin. The prior one-day study already showed the taker loses at zero fees.
- **Execution.** The exit for the latency cases is taken from the book at exit time + L.
  Trigger exits are measured from the trigger time, so the hold is h − L. There is no
  impact of our own orders on later book states. The capacity sweep (500 / 2000 shares) is
  run only for the frozen config, inside `eval_lockbox.sh`.
- **Grid strategies decide on the 100 ms clock.** Only the QI rule is event-driven. A
  model evaluated on every event might trade better at 0 latency, but the QI rule is the
  event-time version of the dominant feature, and it loses at every latency.
- **The microprice here is the weighted mid** (level 1 and levels 1–2), not Stoikov's
  estimated fixed point. LightGBM on imbalance and spread is a nonparametric version of
  the same idea.

---

# Earlier one-day study (2019-12-30): OFI and queue imbalance


One day of NASDAQ TotalView-ITCH (2019-12-30), ten liquid names, replayed through this
repo's engine. Short answer: **yes, it predicts, and no, it does not pay.** Queue
imbalance at the touch predicts the direction of the next mid move out of sample (69%
median hit rate at 1 s, up to 87% for one-tick names), and the Cont–Kukanov–Stoikov
contemporaneous OFI relation replicates cleanly (10 s R² 0.47–0.74). But the predicted
moves are a fraction of the half-spread, and a rule that crosses only when the forecast
beats half-spread plus fees loses money in the test period at every horizon, every fee
level down to zero, and with or without 100 ms of latency.

## Question

1. Does OFI over an interval explain the mid change over the *same* interval (CKS 2014)?
   This is a sanity check of the feature pipeline, not a forecast.
2. Do OFI, queue imbalance (QI) and signed aggressive volume known at time *t* predict
   the mid change over (t, t+h], h ∈ {1 s, 10 s, 60 s}, out of sample?
3. If so, is the predictable part larger than the cost of trading on it?

## Data

- `12302019.NASDAQ_ITCH50.gz`: 268.7M messages, one full day. Symbols AAPL MSFT INTC AMD
  NVDA TSLA CSCO QQQ SPY FB. Books rebuilt by `itch/book_builder.hpp` (99.3%+ front-of-queue
  fidelity against the venue's own executions, see the top-level README).
- **NASDAQ's own book, not the NBBO.** Spreads and mids are NASDAQ-only. For AAPL, FB,
  NVDA and TSLA the NASDAQ BBO is visibly wider than the consolidated quote would be
  (median 3, 3, 5 and 14 ticks); for the other six it is one tick almost all day.
- **One day is the main limitation.** Everything below is one realisation of intraday
  dynamics on a quiet holiday-week Monday. A multi-day study would need the extractor run
  per day (25 s each), day-level train/validation/test blocks (e.g. walk-forward by week),
  standard errors clustered by day, and a check that coefficients are stable across days.
  The code takes any day; only the data is missing.

| symbol | price | median spread (ticks) | mean L1 depth (sh, train) | book msgs/s | fills/s |
|--------|------:|------:|------:|-----:|-----:|
| AAPL | 291.3 | 3 | 221 | 61.5 | 2.52 |
| AMD | 45.5 | 1 | 1,328 | 63.3 | 1.57 |
| CSCO | 47.5 | 1 | 2,088 | 21.9 | 0.50 |
| FB | 205.1 | 3 | 146 | 21.5 | 1.04 |
| INTC | 59.7 | 1 | 1,435 | 31.2 | 0.80 |
| MSFT | 157.8 | 1 | 454 | 49.9 | 1.45 |
| NVDA | 232.7 | 5 | 118 | 18.0 | 0.79 |
| QQQ | 212.3 | 1 | 2,209 | 92.2 | 0.89 |
| SPY | 321.4 | 1 | 939 | 86.8 | 1.73 |
| TSLA | 415.1 | 14 | 143 | 20.3 | 1.51 |

## Method

**Features (C++, `itch/features.hpp`, `tools/features.cpp`).** A `FeatureSampler` rides
the replay as a `BookBuilder::Sink` and writes one row per symbol per 100 ms grid point
from 09:35:00.1 to 16:00:00 ET (2.31M rows; the first five minutes are skipped as the
opening-cross unwind). Per row: best bid/ask, size at the top five populated levels per
side, spread, QI = (q_bid − q_ask)/(q_bid + q_ask), and over the interval (T−100 ms, T]:
CKS OFI, signed aggressive volume (an execution against a resting sell is buyer-initiated),
buy/sell volume, fill count, message count.

- OFI is computed event by event from consecutive best-quote states, where a state is
  the book after one whole ITCH message. A `U` replace is a delete plus an add inside the
  builder; treating it as one transition avoids a spurious −q/+q pair.
- 100 ms grid: about 2–9 book messages per interval per symbol on average, so most rows
  carry fresh information, the grid is far coarser than feed timestamp resolution, and
  1 s / 10 s / 60 s horizons are exact multiples (10 / 100 / 600 steps).
- Hidden-order (`P`) executions are not in the book event stream and are excluded from
  signed volume.

**Labels.** Δmid(t → t+h) in ticks (per-symbol models) and in bps (pooled model).

**Models.** OLS with an intercept, four feature sets: QI; OFI over the last 0.1 / 1 / 10 s;
signed volume over the last 1 / 10 s; and all six together. OFI and signed volume are
divided by the symbol's mean L1 depth (train period only), which makes them comparable
across symbols for the pooled fit and is the CKS scaling.

**Evaluation.** Train 09:35–12:30, test 12:30–15:55 (label origins). OOS R² is against the
zero forecast: 1 − Σ(y − ŷ)² / Σy². Hit rate counts only test rows where both the forecast
and the realised move are non-zero (at 1 s, 43–98% of realised moves are zero depending on
the symbol).

**Leakage guards.**

- Row T contains only events stamped ≤ T: the sampler emits grid point T before applying
  the first message stamped after T. Unit-tested, including an event 1 ns after T.
- Trailing windows only (`rolling` over rows ≤ t). Labels use `shift(−k)` and are never
  features.
- **Purge:** train rows whose label window (t, t+h] reaches past 12:30 are dropped, so no
  train label overlaps the test period. Test features may look back into the morning;
  that is information available at t.
- Depth normalisers, regression coefficients and the trading threshold multiplier are
  fit on the train period and frozen.
- Overlapping labels (a 60 s label on a 100 ms grid overlaps 599 neighbours) make iid OLS
  standard errors far too small. t-stats use Newey–West with h/grid lags per symbol and
  Driscoll–Kraay (same lags, moments summed across symbols per timestamp, so correlation
  between SPY and QQQ is accounted for) for the pooled fit. The NW implementation matches
  `statsmodels` HAC to the printed precision on a synthetic check.
- The close is excluded everywhere: at 16:00:00 FB shows a 130k-share bid from closing
  interest, which on its own cut FB's contemporaneous R² from 0.52 to 0.18.

## Results

### 1. Contemporaneous OFI → Δmid (CKS replication)

Non-overlapping 10 s buckets, 09:35–15:55, 2,279 per symbol.

| | AAPL | AMD | CSCO | FB | INTC | MSFT | NVDA | QQQ | SPY | TSLA |
|---|---|---|---|---|---|---|---|---|---|---|
| R² | 0.71 | 0.73 | 0.62 | 0.52 | 0.52 | 0.74 | 0.47 | 0.72 | 0.55 | 0.54 |
| β (ticks / 1k sh) | 1.46 | 0.19 | 0.077 | 1.74 | 0.11 | 0.50 | 4.11 | 0.105 | 0.17 | 8.18 |

CKS report an average R² around 65% on 2010 data; the 0.47–0.74 range here is in line, and
the slope falls with depth as their model predicts (figure 1). This is the check that the
book reconstruction and the OFI definition are right.

![contemporaneous](figures/fig1_contemporaneous_ofi.png)

### 2. Prediction out of sample

Pooled across symbols (bps labels; 1.05M train rows, 1.23M test rows):

| h | model | OOS R² | hit rate | Driscoll–Kraay t (train) |
|---|---|---:|---:|---|
| 1 s | QI | 0.64% | 62.8% | QI 42.4 |
| 1 s | OFI | 0.06% | 55.1% | OFI₀.₁ 5.8, OFI₁ 8.5, OFI₁₀ 4.0 |
| 1 s | ALL | 0.61% | 63.0% | QI 40.2, OFI₁ 6.2 |
| 10 s | QI | 0.54% | 56.0% | QI 11.2 |
| 10 s | ALL | 0.51% | 55.9% | QI 10.5, OFI₀.₁ 5.0 |
| 60 s | QI | 0.23% | 53.1% | QI 2.9 |
| 60 s | ALL | −0.01% | 53.2% | |

Per symbol (ticks; OOS R² in %; QI-only model, which matches or beats ALL in most cells):

| | AAPL | AMD | CSCO | FB | INTC | MSFT | NVDA | QQQ | SPY | TSLA |
|---|---|---|---|---|---|---|---|---|---|---|
| 1 s | 0.81 | 3.59 | −3.71 | 0.11 | −0.53 | 5.72 | −0.34 | 8.05 | 4.13 | 0.21 |
| 10 s | −0.35 | 3.71 | 2.62 | 0.15 | 5.98 | 2.68 | −0.22 | 2.98 | 1.79 | 0.04 |
| 60 s | −1.55 | 0.54 | 3.71 | 0.62 | 0.36 | 0.77 | −0.26 | 1.32 | 0.75 | 0.20 |
| hit 1 s (ALL) | 59% | 79% | 87% | 56% | 86% | 71% | 56% | 73% | 67% | 59% |

- **Queue imbalance carries the signal; lagged OFI adds almost nothing out of sample.**
  Lagged OFI is statistically significant in the pooled train fit (t ≈ 4–8) but its OOS R²
  is under 0.1%. Most of what OFI says about the future is already in the queue sizes it
  produced.
- **Predictability lives in the one-tick names.** AMD, CSCO, INTC, MSFT, QQQ and SPY reach
  2.6–8.1% OOS R² at their best horizon (1 s or 10 s) and 67–87% hit rates at 1 s. In the wide-spread names (AAPL, FB, NVDA, TSLA on
  NASDAQ's book) the L1 queue is small and easily replenished inside the spread, and R² is
  near zero.
- **It decays fast.** By 60 s the pooled ALL model is at zero and several symbols are
  negative. CSCO at 1 s (97.5% zero moves) is negative because a small intercept/scale
  mismatch on near-constant labels costs more than the rare correct calls earn.
- The single-feature t-stats overstate usefulness: QI t = 42 corresponds to 0.6% R².

![oos r2](figures/fig2_oos_r2.png)

### 3. Tradability

**Taker rule.** At each test grid point, cross the spread in the forecast direction when
|ŷ| > k × cost, then hold for h. Trades are non-overlapping (no new entry until the
previous one exits). Fee: $0.003/sh per side (0.3 ticks). Two exit conventions:

- *exit at mid*: cost = half-spread + fee. Generous, because it treats the exit as free.
- *exit by crossing*: cost = spread + 2 × fee. A full taker round trip.

k = 1 fixed (no tuning), all symbols, test period:

| h | exit | trades | gross (mid-to-mid, ticks) | net ticks / trade | net bps / trade | win rate | net $ per 100 sh, total |
|---|---|---:|---:|---:|---:|---:|---:|
| 1 s | mid | 76 | +0.44 | −1.44 | −0.54 | 29% | −109 |
| 10 s | mid | 540 | +0.64 | −0.64 | −0.45 | 43% | −344 |
| 60 s | mid | 756 | +0.65 | −0.99 | −0.32 | 49% | −745 |
| 1 s | cross | 16 | +1.06 | −2.16 | −0.91 | 19% | −35 |
| 10 s | cross | 54 | +2.90 | −2.49 | −0.95 | 35% | −134 |
| 60 s | cross | 304 | −0.42 | −3.94 | −1.34 | 38% | −1,196 |

- The selected trades do move in the forecast direction (positive gross at 1 s and 10 s),
  but by less than the cost the rule was meant to clear. Conditional on the forecast
  exceeding the half-spread, the realised move does not (figure 3), the usual
  winner's-curse effect of thresholding a noisy forecast.
- **Fee sensitivity (figure 4):** net bps per trade stays negative at every fee from $0 to
  $0.005/sh, for all horizons and both exit conventions. At zero fee the best case is
  −0.15 bps/trade (10 s, exit at mid).
- **100 ms latency** (enter at the quote one grid step later) makes every cell worse.
- **Threshold chosen on train:** picking k ∈ {1, 1.5, 2, 3, 5} by train P&L selects
  k = 2–5. The three test cells that end positive at zero latency are tiny: 10 s
  mid-exit k = 3 (25 trades, +0.18 bps), 10 s cross k = 5 (4 trades, +0.06 bps), 1 s
  mid-exit k = 5 (2 trades). All three turn flat or negative with 100 ms latency, and none
  is distinguishable from zero. The one train-selected cell with a real sample (60 s
  mid-exit k = 2, 304 trades) loses 0.62 bps per trade.

![calibration](figures/fig3_calibration_vs_spread.png)
![cost sensitivity](figures/fig4_taker_cost_sensitivity.png)

**Maker variant.** The same signals (k = 1, exit at mid), executed passively at the near
touch (buy at the bid when the forecast is up) with a $0.002/sh rebate (0.2 ticks). Fill
modelling needs queue position, so the outcome is bracketed:

| h | signals | always filled at t: net ticks | traded-through rate | net ticks when traded through | net ticks of the rest (unfilled under this model) |
|---|---:|---:|---:|---:|---:|
| 1 s | 76 | +2.22 | 36% | +0.37 | +3.24 |
| 10 s | 540 | +1.82 | 53% | −0.07 | +3.97 |
| 60 s | 756 | +2.20 | 77% | +0.15 | +9.13 |

- "Always filled" earns the half-spread on every signal and is not achievable: it ignores
  the queue ahead. TSLA's 14-tick NASDAQ spread inflates it.
- "Traded through" (the price moved through our level within the horizon, so the order
  certainly executed) is the adversely selected subset. There the edge is roughly zero
  after the rebate.
- The signals that do *not* trade through are exactly the ones where the price moved our
  way (+3 to +9 ticks). A resting order in a deep queue rarely fills in those cases. This
  is adverse selection made visible: fills arrive when the forecast was wrong.
- The repo's `queue_sim` on the same day measures the missing piece: P(any fill) within
  120 s for a 100-share order joining the best bid is about 84–86% up to roughly 800 shares
  ahead and falls to 65% in the deepest decile. Median waits are 7–23 s, longer than the
  1 s horizon here and, for deeper queues, the 10 s one. Even a perfect fill
  model would place maker P&L between the two brackets and, given those waits, nearer the
  traded-through column for short horizons.

## Conclusion

On this day, queue imbalance is a real short-horizon predictor of NASDAQ mid moves,
strongest in one-tick names at 1–10 s (hit rates up to 87%, OOS R² up to 8% per symbol),
and lagged OFI adds little once QI is known. The predictable move is a fraction of a tick,
well inside the half-spread. A taker strategy built on it loses after costs at every fee
level, including zero. A passive strategy collects the spread only on fills that are
adversely selected. Within this setup the signal is useful for *execution* (when to cross,
when to wait, which side of a queue to join) rather than as a standalone alpha.

## Caveats

- One day, ten symbols, one train/test split. No claim about stability across days or
  regimes; a reversed split (train afternoon, test morning) has not been run.
- NASDAQ-only book. Mid and spread are not NBBO. A consolidated feed would narrow AAPL,
  FB, NVDA and TSLA spreads and change their results; the one-tick names are less affected.
- Linear models, a small hand-picked feature set, no regularisation or nonlinear model.
  A richer model might raise R², but at 1 s the top decile of forecasts averages about
  0.45 half-spreads (figure 3), so it would need to more than double forecast magnitude,
  while staying calibrated, before a mid-exit taker trade clears its cost.
- Execution model: fills at the touch at the grid point (or one step later), unlimited
  size at that price, no market impact of our own orders, fees as stated. Real exchange
  fees are tiered; the sweep covers $0–$0.005.
- The maker bracket uses a trade-through proxy, not a queue-position simulation of these
  specific signals. Wiring `QueueSim` to the signal times is the obvious next step.
- Hidden executions are absent from signed volume.

## Reproduce

```bash
research/run.sh /path/to/12302019.NASDAQ_ITCH50.gz
```

Builds `features`, writes `features_12302019_100ms.csv` (228 MB) next to the input
(skipped if present; 26 s), creates `research/.venv` with `uv` from `requirements.txt`, and
runs `ofi_study.py` (15 s). Tables go to `research/results/` (gitignored, plus
`report.txt`), figures to `research/figures/`.

## Lockbox result (10302019, 01302020 — never read during development)

Frozen taker config `{"rule":"MODEL","model":"lgbm_STATE","h":"10s","m":2.0,"exit":"flip"}`,
run once with `research/eval_lockbox.sh 10302019 01302020`, no refitting:

| day | trades | net bps/trade (1 ms) | P&L (100 sh) |
|---|---:|---:|---:|
| 10302019 | 0 | — | $0 |
| 01302020 | 5 | −2.35 | −$48.60 |

Five trades in two days, all at a loss on net. The sample is far too small to say more than
that the walk-forward conclusion (no taker rule pays after fees) is not contradicted.

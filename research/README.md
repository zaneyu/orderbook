# Does order-flow imbalance predict the next mid move, and does it survive the spread?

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
- The repo's `queue_sim` on the same day measures the missing piece: 65–86% P(any fill)
  within 120 s for a 100-share order joining the best bid, falling with queue depth, with
  median waits of 7–22 s, longer than the 1 s and 10 s horizons here. Even a perfect fill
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

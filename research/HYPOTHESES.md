# Hypothesis log: taker signals (branch feat/taker-signals)

Every hypothesis evaluated on the development days is listed here, including the ones
that failed, so the number of trials behind any claimed result is on record. Dev days:
2019-01-30, 03-27, 07-30, 08-30, 12-30. Lockbox days (2019-10-30, 2020-01-30) were never
read, replayed or extracted during this work.

## Declared before any multi-day result was seen

- **Validation.** Walk-forward by day (train on all earlier dev days, test on the next:
  four test days) is the primary scheme; leave-one-day-out (five folds) is a robustness
  check. Labels end inside their own day, so day-level splits need no extra purge.
  Standardisation, winsorisation, ridge penalties and LightGBM round counts use train
  days only.
- **Model metrics.** OOS R^2 against the zero forecast, hit rate on rows where forecast
  and move are both non-zero, Pearson IC. Uncertainty: mean and standard error across
  test days (day-clustered; n = 4 or 5, so the errors are rough).
- **Execution.** IOC for 100 shares limited at the decision-time price needed to fill,
  executed against the book after the latency; exit by market order walking the book;
  $0.003/share per side, no rebate; one position per symbol.
- **Primary latency** for selection: 1 ms. 0 / 50 us / 100 ms are reported as
  sensitivity, not as separate chances to win.
- **Selection rule for the frozen candidate:** among all configs at 1 ms, the highest
  mean daily net P&L over the walk-forward test days with at least 20 filled trades per
  day on average; ties by net bps per trade. Fixed in `taker/freeze.py`.
- **Claim threshold.** A strategy counts as working only if its walk-forward mean net
  bps per trade is positive with a Bonferroni-adjusted p < 0.05 over the number of
  configs compared at the primary latency, and its deflated Sharpe ratio (Bailey and
  Lopez de Prado 2014, trials = that count) exceeds 0.95. Then the lockbox decides.

## Design changes made after looking at dev data (disclosed)

1. Single-day smoke test (train 2019-12-30 morning, test afternoon) and a two-day test
   (train 01-30, test 12-30): ridge with price-level features (1/price, absolute depth),
   a linear time-of-day term and an intercept lost up to 100% R^2 at 30 s because those
   terms fit the train day's trend (01-30 was a strong up day, AAPL earnings). Removed
   1/price and absolute depth (depth is now relative to its trailing 5-min mean), moved
   time of day to LightGBM only, dropped the ridge intercept.
2. Same two-day test: near-collinear OFI and touch-net-flow terms got large opposing
   ridge coefficients. The ridge penalty is now chosen per symbol on the last train day;
   with a single train day (first walk-forward fold) it defaults to 0.1 x n.
3. `P` (hidden) executions: the side field is 'B' on every message on 2019-12-30, so
   hidden trades are signed by price against the NASDAQ mid instead.

## Hypotheses tested

Results from `results/taker/report.md` (walk-forward unless stated).

### Prediction (per horizon 1 s, 5 s, 10 s, 30 s)

| id | hypothesis | model | result |
|---|---|---|---|
| P1 | L1 queue imbalance predicts the mid (replication) | ridge QI | supported: WF R² 2.24/1.90/1.28/0.55% (1/5/10/30 s), positive every day |
| P2 | depth-weighted imbalance, microprice deviation, spread state add to QI | ridge BOOK | rejected (linear): below QI at every horizon WF |
| P3 | multi-level OFI (XGH, levels 1-5) adds to the book | ridge OFI | rejected: no gain over BOOK WF; +0.15 pp LODO at 1 s |
| P4 | touch flow decomposition, cancel/add ratios, queue time-to-empty add | ridge FLOW | rejected: hurts at 10–30 s WF |
| P5 | trade-sign features (signed volume, hidden flow, intensity, sign persistence) add | ridge TRADE | rejected: no OOS gain |
| P6 | past returns and realised volatility add | ridge STATE | rejected: no OOS gain |
| P7 | SPY/QQQ lead components and the basket leads the ETFs (cross-asset) | ridge ALL vs STATE | partly: ETF→component +1.0 pp (ridge) / +0.7 pp (lgbm) at 1 s, ≤0.5 pp beyond; basket→ETF none |
| P8 | nonlinearity helps (book only) | LightGBM BOOK vs ridge BOOK | supported at 1 s (+1.1 pp), not at 10–30 s |
| P9 | nonlinearity helps (all own-symbol features + time of day) | LightGBM STATE | supported at 1–5 s (+1.8/+1.0 pp over ridge STATE) |
| P10 | nonlinearity helps with cross-asset features | LightGBM ALL | supported at 1–5 s: best model, 4.37% 1 s; ≤0 at 30 s |

10 feature/model hypotheses x 4 horizons = 40 prediction tests, each under walk-forward
and leave-one-day-out.

### Strategies (taker only)

| id | rule | grid | configs | result |
|---|---|---|---|---|
| S1 | cross when \|forecast\| > (1+m)(half-spread + fee), exit after h | 4 models x 4 h x 3 m | 48 | all lose at every latency |
| S2 | same entry, exit on forecast sign flip (cap 4h) | 4 x 4 x 3 | 48 | all lose; frozen candidate is from here |
| S3 | event-time: spread 1 tick and QI crosses theta, exit after h | 4 theta x 4 h | 16 | all lose, -1.4 to -1.7 bps/trade |

Models for S1/S2: ridge QI, ridge ALL, LightGBM STATE, LightGBM ALL. m in {0, 1, 2}.
112 configs at the primary latency (448 including the latency sensitivity), plus the
capacity sweep (100 / 500 / 2000 shares) on the frozen candidate only.

### Outcome

0 of 112 configs at 1 ms (and 0 of 112 at zero latency) have positive mean daily net
P&L over the walk-forward days. Frozen candidate (by the declared rule): LightGBM STATE,
10 s, m = 2, flip exit: -0.37 bps/trade over 222 trades, cluster t = -1.23, Bonferroni
p = 1, deflated Sharpe 0.00. No claim of a working strategy is made; the lockbox run
tests the frozen candidate as is.

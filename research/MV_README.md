# Three Nasdaq venues: combined book, inverted-venue execution, stale quotes

Nasdaq, Nasdaq BX and Nasdaq PSX TotalView-ITCH 5.0 for the same five development days,
replayed as one merged event stream, ten names (AAPL MSFT INTC AMD NVDA TSLA CSCO QQQ SPY
FB). Lockbox days 2019-10-30 and 2020-01-30 were not read for any venue.

**Result.** The combined three-venue book predicts the Nasdaq mid slightly better than
Nasdaq's own book (+0.1 to +0.6 pp of out-of-sample R², consistent across days, borderline
after a 32-test haircut). No execution rule built on the extra venues makes money at a
realistic latency and fee tier. Taking BX at the combined best on a QI signal loses
0.2-0.4 ¢/share at 50 µs. Picking off small-venue quotes left at Nasdaq's old price pays
only in the zero-latency upper bound. At 50 µs most of the stale size that is worth taking
is gone (53% on BX, 38% on PSX, executed by someone else). What is left has an edge before fees of -0.05 ¢/share on
BX and +0.17 to +0.24 ¢/share on PSX. PSX charges 0.30 ¢ to take, and BX's credit only
covers the gap at volume tiers this strategy cannot reach. The reverse (Nasdaq quotes after BX moves)
loses at every latency. Of 60 strategy configs at the primary latency, none has a positive
mean net P&L at base-tier fees.

## Data and venues

| venue | model | msgs/day (dev) | book check (`itch_replay`) |
|---|---|---|---|
| Nasdaq | maker-taker | 268-422M | 100% front-of-queue fidelity (earlier work) |
| BX | inverted: takers get a credit, makers pay | 29-89M | 100.0000% fidelity all five days; 0 unknown refs; books drain to 0 |
| PSX | maker-taker | 30-62M | 82-88% fidelity Jan-Aug, 100.0000% on 12-30; 0 unknown refs; books drain to 0 |

**PSX allocation.** PSX did not use price/time until 2019-11-01. Before that it allocated
pro rata by displayed size ("Price Setter Pro Rata", Rule 3307; Nasdaq Equity Trader Alert
2019-77 announced the switch; SR-Phlx-2020-15 confirms the date). `tools/alloc_check.cpp`
replays each aggressor run at a level holding two or more orders. Where FIFO and size pro
rata predict different fills, pro rata matches 65-76% of runs exactly on the Jan-Aug days
and FIFO 3-4%. On 12-30 FIFO matches 100%. The rounding rules are not fully reproduced, and
the 40% price-setter variant fits worse than plain pro rata, so the setter rule is not pinned
down. **Decision: PSX is included as a venue to take from and excluded from any queue
modelling.** ITCH reports every fill against its order, so PSX books are exact either way:
0 unknown refs, 0 underflows, and every book drains to zero. No result here simulates a
passive PSX order. The lockbox day 2019-10-30 is in the pro-rata period, 2020-01-30 is not.
Neither matters for the taker rules.

## Build

- **`itch/multi_venue.hpp`.** `MergedReader` does a k-way merge of the venues' readers by
  ITCH timestamp. Equal timestamps go to the lower venue index (Nasdaq first), and file
  order within a venue is always kept. Within-venue timestamp regressions are counted:
  there were 0 in all 15 venue-days. `CombinedView` reads one `BookBuilder` per venue. It
  gives per-venue L1, the combined BBO with total size and per-venue attribution, the top-k
  combined levels with per-venue sizes, and what an IOC reaches on one venue up to a limit,
  never beyond displayed size. A combined book can be locked or crossed across venues; the
  view reports that and does not fix it.
- **`itch/mv_study.hpp`.** Event-time measurements on the merged replay. A probe at time T
  sees exactly the messages stamped ≤ T, the same contract as the existing feature sampler.
  It covers stale-quote records (H3, H4), QI triggers with BX and Nasdaq fills at each
  latency (H2), a 100 ms grid of per-venue L1 and combined depth (H1), and the clock checks.
  `tools/mv_study.cpp` drives it, reading the three `.gz` files through `gunzip -c`
  (~50-80 s per day for 340-570M messages).
- **Tests.** `tests/test_multi_venue.cpp` has 15 cases on synthesized multi-venue streams
  fed through the real reader and builder: merge order, ties, regressions, an empty venue,
  combined BBO attribution, merged levels, cross-venue locks, IOC reach within displayed
  size, stale windows and the race at each latency, window end by revert and by cap, a
  same-nanosecond sweep, QI triggers, clock-check samples, and grid no-look-ahead.
  Existing headers are unchanged.

## Clock synchronisation

Merging by timestamp treats the three venues' ns-since-midnight clocks as one clock. The
three exchanges run on the same platform in the same data centre, which makes that
plausible. Two checks on the data, 09:35-15:55 over five days (`research/mv/clock.py`):

- **Same-symbol, same-side fills across venues.** For the first fill of each aggressor run,
  take the gap to the most recent same-side fill in the same symbol on the other venue
  class, within 1 ms. Both directions have mass right at zero. Nasdaq-then-small: 3.9% of
  64k pairs under 1 µs, p5 1.3 µs. Small-then-Nasdaq: 3.1% of 70k under 1 µs, p5 1.7 µs. A
  clock offset of δ would empty one direction's first δ microseconds, and neither is empty.
  Offsets above about 1 µs are ruled out. Smaller ones are not.
- **Cross-venue locks between round-lot quotes.** Reg NMS forbids these, so they should
  last one reaction time. There were 6,157 such episodes: p10 1.7 µs, median 43 µs, p90
  0.5 ms, with similar values for every venue pair. Locks involving odd lots (unprotected
  quotes) last much longer, median 124 µs and p99 0.37 s, which is legal.

A sub-microsecond offset can only matter at the 0 µs latency, which is reported as an upper
bound anyway.

## Fees (`research/mv/fees.json`, all config parameters)

Taker fee in $/share for securities priced at $1 or more. A negative number is a credit
paid to the taker. Tape C covers the nine Nasdaq-listed names; SPY is Tape B.

| venue | period | base tier | best tier | source |
|---|---|---|---|---|
| Nasdaq | 2019 | 0.0030 | 0.0029 | Nasdaq price list, Wayback 20190108211435, 20190712021526, 20191203100555 |
| BX | 2019-01-02 to 07-10 | -0.0001 | -0.0018 (B: -0.0019) | SR-BX-2018-069 (FR 2019-01420); bx_pricing Wayback 20190502115601 |
| BX | 2019-07-11 to 09-11 | +0.0003 | -0.0027 | SR-BX-2019-026 (FR 2019-16093); Wayback 20190722020700 |
| BX | 2019-09-12 to 12-10 | +0.0005 | -0.0031 A/B, -0.0017 C | SR-BX-2019-031 (FR 2019-23277); Wayback 20190922192924, 20191122201249 |
| BX | from 2019-12-11 | +0.0007 | -0.0029 A/B, -0.0028 C | SR-BX-2019-045 (FR 2019-27456) |
| PSX | 2019-01 to 04 | 0.0030 | 0.0028 A/B, 0.0029 C | psx_pricing Wayback 20190502115602 |
| PSX | 2019-05-01 to 09-11 | 0.0030 | 0.0029 | SR-Phlx-2019-19 (FR 2019-10512); Wayback 20190722020550 |
| PSX | from 2019-09-12 | 0.0030 | 0.0024 | SR-Phlx-2019-35/-36; Wayback 20190922192709 |

BX's best remove credit needs about 0.225% of consolidated volume, which is on the order
of 15M shares a day, plus 50k shares a day added. The H3 configs trade 17k-60k shares a
day. The primary fee is therefore the base tier, and the best tier is sensitivity. Some of
these numbers are unverified: the exact BX schedule on 01-30 was rebuilt from filings
around it, and PSX between 2019-09 and 2019-12 and both venues in January 2020 are assumed
unchanged.

## Method

- **Protocol.** The same as the taker and market-making studies. Walk-forward selects on
  all earlier dev days and scores the next, giving four test days. Leave-one-day-out has
  five folds. Costs and latency enter every P&L.
  - Latencies 0, 50 µs and 1 ms are environments, not choices. 50 µs is primary.
  - An action decided at t is evaluated on the book at t + L. L = 0 means "before the next
    distinct timestamp".
  - Clips are 100 shares, with entries non-overlapping per symbol.
  - The primary P&L is mark-out to the combined mid at horizon h, net of the entry venue's
    taker fee. The combined mid includes the venue we just took from, which is
    conservative when its quote is still stale.
  - The round trip, which exits by crossing the combined touch on the cheapest venue
    there, is reported alongside.
- **Selection and freezing.** Declared before any P&L was computed (`MV_HYPOTHESES.md`):
  the best mean daily net P&L at 50 µs with base fees, among configs averaging at least 20
  trades a day.
- **H1.** Combined-book features at each 100 ms grid point:
  - combined QI over levels 1, 2, 3 and 5, combined spread, combined mid minus Nasdaq mid,
    and combined microprice deviation;
  - BX and PSX share of the combined best size, BX and PSX own QI, and at-best flags.

  They are joined to the taker study's Nasdaq feature rows and run through its models,
  folds and hyperparameters unchanged (`research/taker/models.py`). Labels are the Nasdaq
  mid change (primary) and the combined mid change.
- **H2.** QI on a one-tick book, either Nasdaq-only or combined, crosses θ. Take on BX only
  if BX shows at least 100 shares at the combined best at decision time. The IOC is limited
  at that price and fills against BX's displayed book at t + L.
- **H3.** At the end of a timestamp batch, Nasdaq's best ask has risen from A0 (or its best
  bid has fallen from B0). Every BX or PSX order at or better than the old price is tracked
  by reference: who removes it (execution or cancel), and when. The window ends when all of
  them are gone, when Nasdaq comes back to the old price, or at a 10 s cap. The IOC at the
  old price lands at t0 + L and fills only against what the venue displays then. Stale
  shares that someone else executed before t0 + L are gone, which is the "taken by others"
  fraction.
- **H4.** H3 with BX as the reference book, taking stale Nasdaq quotes.

## Results

### H1: the combined book adds a little

Walk-forward pooled OOS R² (%), Nasdaq mid label (mean over 4 test days):

| model | features | 1 s | 5 s | 10 s | 30 s |
|---|---|---|---|---|---|
| ridge | Nasdaq QI | 2.24 | 1.90 | 1.28 | 0.55 |
| ridge | combined QI | 2.36 | 2.07 | 1.40 | 0.62 |
| ridge | BOOK | 1.61 | 1.63 | 1.09 | 0.09 |
| ridge | BOOK + combined | 1.57 | 2.25 | 1.50 | 0.43 |
| LightGBM | STATE | 3.73 | 2.21 | 0.93 | -1.85 |
| LightGBM | STATE + combined | **4.13** | **2.58** | **1.37** | -1.69 |

- **Combined QI beats Nasdaq QI** on 4 of 4 walk-forward days at 5-30 s and 5 of 5 LODO
  days. The gain is +0.07-0.17 pp, largest in CSCO, INTC and MSFT, where BX/PSX size at the
  touch is a large share of the total.
- **The baselines reproduce the taker study exactly:** ridge QI 2.24 and LightGBM STATE 3.73
  at 1 s.
- **After a 32-test Bonferroni haircut**, the walk-forward paired tests (n = 4 days) do not
  survive. The best adjusted p is 0.26. Under LODO (n = 5), BOOK + combined at 10 s survives
  (adjusted p 0.018), and combined QI at 10 s is close (0.07).
- **The combined mid label gives the same picture.** A gain of +0.4 pp R² does not change the
  taker study's conclusion: the strongest forecasts still cover a fraction of a round trip.

### H2: BX execution of a QI signal does not pay

- **BX is rarely at the touch when the signal fires.** BX shows at least 100 shares at the
  combined best on the side to take on 1.3-1.7% of QI triggers. When it does, the order fills
  in full 89-92% of the time at 50 µs and 63-66% at 1 ms.
- **The edge before fees is negative at 50 µs** in all 24 configs, from -0.15 to -0.38
  ¢/share. Crossing costs half a cent, and the signal returns 0.1-0.35 ¢ of it. BX fills are
  worse than Nasdaq fills on the same kind of signal: the BX quotes still there at the
  touch are the ones nobody else wanted.
- **Net results:**

| fees | best config at 50 µs (in sample) | walk-forward | LODO |
|---|---|---|---|
| base tier | `nasdaq_qi9_10s` -$90/day, -0.22 ¢/sh, 0/5 days positive | -$111.5/day | -$119.9/day |
| BX best credit | `nasdaq_qi9_10s` +$1.6/day, 2/5 days | -$1.5/day | -$91.8/day |

- **Round trip:** every config loses, -$190 to -$2,000/day.
- **Sending the same signals to Nasdaq** at $0.0030 loses more per day, because it trades
  25 times as often: -$2,380/day for the same config.

### H3: stale small-venue quotes exist, but are gone by 50 µs

Per day, mean over the dev days. "exec" means Nasdaq's old level lost shares to an
execution in the batch, and "cancel" means it was only cancelled away.

| | BX exec | BX cancel | PSX exec | PSX cancel |
|---|---:|---:|---:|---:|
| stale records / day | 1,517 | 9,697 | 9,863 | 22,057 |
| at exactly the old price | 99% | 85% | 99% | 93% |
| median stale size (sh) | 60 | 85 | 91 | 120 |
| window p10 / p50 / p90 | 4.6 µs / 31 µs / 222 µs | 19 µs / 1.5 ms / 0.6 s | 3.3 µs / 37 µs / 0.7 ms | 3.1 µs / 46 µs / 92 ms |
| stale shares executed by others (whole window) | 65% | 16% | 49% | 3% |
| ... of which before 50 µs / 1 ms | 53% / 63% | 2% / 7% | 38% / 47% | 0.3% / 1% |
| triggers still fillable at 50 µs / 1 ms | 28% / 12% | 85% / 66% | 41% / 18% | 54% / 44% |

![stale windows](figures/mv_fig1_stale_windows.png)

- **Execution-driven moves leave quotes that are worth taking, and others take them in
  tens of microseconds.** Cancel-driven moves leave quotes that sit there, because they are
  not worth taking.
- **Gross mark-out falls fast with latency.** For exec-triggered, one-tick names, before
  fees:

| | 0 µs | 50 µs | 1 ms |
|---|---:|---:|---:|
| BX, 100 ms horizon | +0.19 ¢ | -0.05 ¢ | -0.71 ¢ |
| PSX, 100 ms horizon | +0.31 ¢ | +0.17 ¢ | -0.22 ¢ |
| PSX, 10 s horizon | +0.37 ¢ | +0.24 ¢ | -0.22 ¢ |

![edge vs latency](figures/mv_fig2_stale_markout_vs_latency.png)

- **PSX:** the edge left at 50 µs (+0.17-0.24 ¢) is below PSX's 0.30 ¢ take fee, and at
  most equal to its best tier (0.24 ¢).
- **BX:** what is left at 50 µs has a negative edge, -0.05 to -0.26 ¢. BX stale quotes are
  taken first because takers are paid there, and the survivors are adversely selected.
  With BX's best-tier credit (0.18-0.28 ¢), five one-tick BX configs are positive in
  sample. The best is +$40/day with t = 1.8, and the frozen config is +$25/day with
  t = 2.0. Bonferroni p = 1 for both. Walk-forward selection gives -$18.9/day and LODO
  -$7.1/day. The tier itself needs about 15M shares a day.
- **Net, base fees, mean daily $:** 0 of 24 configs are positive at 50 µs or 1 ms. 9 of 24
  are positive at 0 µs, with walk-forward +$114/day and LODO +$41/day. That 0 µs result is
  an upper bound. Dropping the fills where someone else executed the same stale orders
  within 50 µs after our arrival turns the frozen config's 0 µs result from +0.18 to
  -0.01 ¢/share. That edge is a race, and the replay assumes we always win it.
- **Round trip:** all 72 config × latency cells lose.

### H4: Nasdaq quotes after BX moves are not stale

There are 17k BX-execution triggers a day with Nasdaq size at the old price (365k counting
cancel-driven moves). The median window is 71 ms, and half the windows end with BX coming
back to the old price (79% for cancel-driven moves). Only 4.6% of the size is taken by
others within 50 µs. Gross mark-out before Nasdaq's 0.30 ¢ fee is -0.17 to
-1.0 ¢/share. All 36 config × latency cells lose (frozen: -$2,135/day).

## Frozen configs (`frozen_mv.json`)

All three were chosen by the declared rule. None meets the claim threshold. They are
frozen so that the lockbox can confirm or refute them.

| hyp | config | dev record at 50 µs, base fees (5 days) |
|---|---|---|
| H2 | `nasdaq_qi9_10s`: Nasdaq-only QI crosses 0.9, take BX at the combined best if it shows ≥ 100 sh, 10 s mark-out | 406 trades/day, -0.22 ¢/sh, -$90/day |
| H3 | `BX_exec_onetick_100ms`: Nasdaq level executed away, one-tick names, take BX's stale quote, 100 ms mark-out | 171 trades/day, -0.06 ¢/sh, -$9.5/day, t = -1.1 |
| H4 | `NASDAQ-after-BX_exec_onetick_10s` | 4,600 trades/day, -0.47 ¢/sh, -$2,135/day |

Lockbox, with no refitting or re-selection: the script maps each MMDDYYYY to all three
venue files, extracts, and scores every latency × fee tier × P&L definition.

```bash
research/eval_mv_lockbox.sh 10302019 01302020
```

It was tested end to end on dev day 12302019, extracting fresh into an empty data
directory. It reproduced the dev grid exactly (H2 -$125.73, H3 -$41.37 on that day).
Output goes to `research/results/mv/frozen_eval_<days>.csv`.

## Reproduce

```bash
make tools
research/mv/run.sh all       # extract (~8 min) -> h1 (~30 min) -> h2h3h4 -> clock -> freeze -> report
gunzip -c $DATA/psx/20190130.PSX_ITCH_50.gz | ./alloc_check -   # PSX allocation check
```

Intermediate parquet files go to `$ORDERBOOK_DATA/mv` (about 1.2 GB for five days). Tables
go to `research/results/mv/report.md`, which is gitignored.

## Caveats

- **Five days.** Day-level paired tests have n = 4 or 5. Trade-level t-stats are clustered
  by day × hour.
- **Three venues are not the NBBO.** NYSE, Arca, Cboe and IEX quotes are missing. The
  "combined mid" is a Nasdaq-family mid, and a quote that looks stale here may already be
  matched or beaten elsewhere.
- **One-sided replay.** Our orders take nothing from the book and change no one's
  behaviour. At 0 µs we also win every race. A real IOC adds order-entry and exchange
  gateway time on top of the single L.
- **Mark-out is not a round trip.** Every config loses on a round trip. A positive
  mark-out would still need an exit plan, such as a passive exit or netting against flow.
- **Fees.** The schedules come from archived price lists and SEC filings. Unverified
  details are listed above. All fees are parameters, and P&L before fees is reported
  alongside so any schedule can be applied.

## Lockbox result (2019-10-30, 2020-01-30; no venue's file read during development)

Run once with `research/eval_mv_lockbox.sh 10302019 01302020`, frozen configs, no refitting.
Pooled over both days, mark-out P&L:

| hyp | config | latency | fees | $/day | ¢/share | t |
|---|---|---|---|---:|---:|---:|
| H2 | `nasdaq_qi9_10s` | 50 µs | base | −248 | −0.40 | −3.7 |
| H3 | `BX_exec_onetick_100ms` | 0 µs | base | +31 | +0.05 | 0.1 |
| H3 | `BX_exec_onetick_100ms` | 50 µs | base | −57 | −0.28 | −2.0 |
| H3 | `BX_exec_onetick_100ms` | 50 µs | best | +11 | +0.06 | 1.0 |
| H4 | `NASDAQ-after-BX_exec_onetick_10s` | 50 µs | base | −1,736 | −0.39 | −8.7 |

Round-trip P&L is negative for every config, latency, and fee tier. The dev-day conclusion
holds: stale small-venue quotes carry a real edge at zero latency, but at 50 µs others have
taken most of it and the base-tier fee takes the rest. Only BX's top-tier credit (≈15M sh/day
of volume, far beyond these strategies) makes the mark-out barely positive, and not significantly.

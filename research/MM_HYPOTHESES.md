# Market-making hypotheses log

Every strategy spec that was run, including the ones that failed. Specs live in
`research/mm_grid.txt`; each runs at 0, 5, 50 and 500 µs latency on the five dev days
(01302019, 03272019, 07302019, 08302019, 12302019). Lockbox days were never read.

**Count:** 47 specs x 2 symbol universes (all 10 / the six one-tick names) = 94 candidates
per latency, 376 in all. Everything below uses 100-share clips and the base fee schedule
($0.0020 rebate, $0.0030 take fee).

**Edge** = spread captured + rebate + adverse selection at 60 s, i.e. net P&L without
the inventory drift beyond 60 s. **Net** includes that drift and the end-of-day flatten.

## Hypotheses, in the order they were formed

| # | Family | Hypothesis | Specs | Outcome |
|---|---|---|---|---|
| H1 | F1 naive | Joining both touches earns half-spread + rebate (0.7 ticks) and loses less than that to adverse selection. | `naive_*` | Rejected. Adverse selection is −0.76 ticks/share at 60 s against 0.50 spread + 0.20 rebate. One-tick names lose $2.3k/day at 0 µs and $4.5k/day at 50 µs. Wide-spread names (on NASDAQ's own book) lose more. Larger caps change nothing. |
| H2 | F1 | One tick behind the touch (`offset=1`) fills only on sweeps that overshoot and revert. | `naive_off1` | Rejected. It gets few fills (24k sh/day), and their mark-outs are −1.5 ticks at 60 s. Sweeps continue more than they revert. |
| H3 | F1 | Keeping priority when the price moves away (`keep=1`) pays. | `naive_keep1`, `qi_0.4_keep1`, `mp_e0.4_s0.2_keep1` | Helps naive (−$3.3k vs −$4.5k/day at 50 µs) because it cancels less; adds nothing on top of the QI filter. Still negative. |
| H4 | F2 QI filter | Queue imbalance predicts the next move (prior study), so don't quote the side about to be run over. | `qi_*` | Partly true. Tighter filters raise mark-outs. `qi_0.0` (quote only the heavier side) has positive edge at 0–5 µs (+$216–281/day, +0.1 tick/sh). The edge is ≈0 at 50 µs (−$58/day) and clearly negative at 500 µs. Net is negative at every latency except 0 µs (+$20). |
| H5 | F3 microprice | Post only where fair value (microprice) beats the quote by `edge` ticks; skew fair value against inventory (Avellaneda–Stoikov flavour). | `mp_*` | Same as H4 (in one-tick names the microprice edge is a monotone function of QI). `mp_e0.5` has the best edge of all candidates at 50 µs (−$43/day) and is the frozen candidate. Inventory skew always hurt: it quotes the inventory-reducing side into adverse flow. |
| H6 | F4 queue-aware | Fills when few shares are behind us are toxic (the level is about to break). Cancel near the front when behind/(behind + opposite) is small; don't join long queues. | `q_*` | Rejected at realistic latency. Protection helps at 0 µs (−$463 vs −$2,301 naive) but is worthless by 50 µs: the cancel arrives after the fill. A join-length limit alone does nothing. |
| H7 | F5 toxicity | After a level on our side breaks by execution, more aggression follows: stand aside for 10–1000 ms. | `tox_*` | Rejected. It improves naive by ~10% at 50 µs. The level-break signal arrives with the fill it should have prevented. |
| H8 | F6 extra | QI filter with hysteresis (pull at `qi`, re-join only at `qi_join`) to avoid losing priority on flicker. | `x_qi*_j*` | Rejected. Worse than the plain filter at every latency: the rejoins it suppresses are the good ones. |
| H9 | F6 | Quote only when our own L1 queue is deep (`min_q`): deep queues rarely break, so fills are benign. | `x_minq*` | Rejected on edge. `x_minq2000 [all]` has the best in-sample net at 50 µs (+$613/day), but its edge is −$378/day. The P&L is inventory drift in TSLA, NVDA and AAPL, where 10–30 fills a day leave a position open for hours. This is the net-rule pick; see MM_README.md. |
| H10 | F6 | Avoid the first and last 30 minutes (`from=10:00 to=15:30`). | `x_qi0.6_mid` | Raises net vs `qi_0.6` (−$339 vs −$1,098 at 50 µs) but not edge (−$632 vs −$1,057). Positive at 0 µs only (+$56). |
| H11 | F6 | Combinations of H4 with skew, protection, toxicity. | `x_qi0.6_j0.2_*` | No combination beats its best component. |
| H12 | F7 inventory-aware | Added after H4: the QI filter's 60 s mark-outs are positive at 0–50 µs, but one-sided quoting builds inventory that drifts against us beyond 60 s. A looser threshold on the inventory-reducing side (`qi_reduce`) should turn inventory over faster. | `x_qi0.0_r*`, `x_qi0.2_r0.8`, `x_qi0.0_c200` | Rejected. The relaxed side is the one QI says is about to be run over, so its fills are adverse (`x_qi0.0_r0.6`: −$928 vs −$370 at 50 µs). A smaller cap (`x_qi0.0_c200`) cuts drift but also edge. |

## Results per spec (one-tick names, mean $/day over 5 dev days)

| spec | net 0us | net 5us | net 50us | net 500us | edge 50us | sh/day 50us | net 50us, all 10 |
|---|---:|---:|---:|---:|---:|---:|---:|
| `naive_c200` | -1,825 | -2,190 | -3,865 | -5,148 | -3,873 | 3,778,342 | -11,156 |
| `naive_c500` | -2,301 | -2,628 | -4,499 | -5,917 | -4,514 | 4,536,561 | -13,863 |
| `naive_c1000` | -2,077 | -2,488 | -4,019 | -5,713 | -4,493 | 4,788,979 | -14,719 |
| `naive_off1` | -851 | -806 | -765 | -731 | -305 | 23,727 | -1,602 |
| `naive_keep1` | -2,130 | -2,299 | -3,295 | -4,158 | -3,381 | 2,323,864 | -11,756 |
| `naive_ms1` | -2,115 | -2,499 | -4,178 | -5,843 | -4,260 | 4,302,134 | -8,741 |
| `qi_0.0` | 20 | -105 | -370 | -1,086 | -58 | 230,447 | -5,181 |
| `qi_0.2` | -79 | -168 | -705 | -1,009 | -388 | 401,029 | -6,113 |
| `qi_0.4` | 9 | -158 | -891 | -1,479 | -896 | 692,425 | -7,254 |
| `qi_0.6` | -323 | -448 | -1,098 | -1,775 | -1,057 | 1,237,468 | -8,996 |
| `qi_0.8` | -761 | -909 | -2,100 | -3,178 | -1,946 | 2,301,275 | -10,377 |
| `qi_0.4_keep1` | 38 | -63 | -913 | -1,310 | -765 | 632,166 | -6,972 |
| `qi_0.6_ms1` | -293 | -473 | -934 | -1,941 | -911 | 1,108,166 | -3,978 |
| `mp_e0.3` | 50 | -37 | -889 | -1,322 | -1,069 | 718,464 | -8,114 |
| `mp_e0.5` | 101 | -15 | -316 | -991 | -43 | 271,618 | -6,625 |
| `mp_e0.3_s0.2` | -425 | -542 | -1,334 | -2,599 | -1,317 | 1,098,769 | -9,561 |
| `mp_e0.3_s0.5` | -579 | -770 | -1,654 | -2,807 | -1,649 | 1,406,789 | -9,343 |
| `mp_e0.5_s0.2` | -97 | -160 | -553 | -1,195 | -571 | 388,803 | -7,621 |
| `mp_e0.0_s0.3` | -1,550 | -1,786 | -3,328 | -4,806 | -3,326 | 3,369,144 | -12,311 |
| `mp_e0.4_s0.2_keep1` | -439 | -413 | -679 | -1,307 | -828 | 487,320 | -7,352 |
| `q_join300` | -1,345 | -1,476 | -3,106 | -4,254 | -2,969 | 3,707,878 | -11,148 |
| `q_join1000` | -1,874 | -2,118 | -3,879 | -5,387 | -3,736 | 4,305,516 | -13,254 |
| `q_prot0.3_n200` | -463 | -942 | -3,156 | -5,707 | -3,406 | 2,769,741 | -10,633 |
| `q_prot0.5_n200` | -614 | -970 | -3,309 | -5,818 | -3,511 | 2,675,188 | -10,229 |
| `q_prot0.3_n500` | -493 | -1,037 | -3,143 | -5,345 | -3,391 | 2,303,497 | -10,011 |
| `q_prot0.5_n1000` | -844 | -1,203 | -2,982 | -5,229 | -3,280 | 1,946,729 | -8,588 |
| `q_prot0.5_n200_qi0.6` | -173 | -203 | -1,223 | -2,008 | -1,124 | 906,206 | -8,284 |
| `tox_10` | -2,371 | -2,579 | -4,030 | -5,693 | -4,284 | 4,123,377 | -12,098 |
| `tox_100` | -2,380 | -2,618 | -4,030 | -5,564 | -4,203 | 3,853,939 | -11,735 |
| `tox_1000` | -2,057 | -2,273 | -3,674 | -5,066 | -3,847 | 2,895,620 | -9,404 |
| `tox_100_qi0.6` | -295 | -422 | -1,253 | -2,040 | -1,324 | 1,012,718 | -8,471 |
| `tox_100_prot0.5` | -484 | -856 | -3,059 | -5,437 | -3,347 | 2,271,062 | -9,574 |
| `x_qi0.6_j0.2` | -537 | -654 | -1,109 | -1,675 | -1,220 | 971,563 | -7,816 |
| `x_qi0.8_j0.3` | -1,345 | -1,529 | -1,932 | -3,013 | -2,116 | 1,725,539 | -9,137 |
| `x_qi0.6_j0.0` | -641 | -769 | -1,220 | -1,643 | -1,273 | 860,225 | -7,970 |
| `x_minq500` | -620 | -793 | -1,617 | -1,889 | -1,414 | 949,850 | -2,509 |
| `x_minq2000` | -883 | -949 | -720 | -660 | -173 | 117,818 | 613 |
| `x_qi0.6_minq500` | -234 | -481 | -1,096 | -1,198 | -999 | 628,667 | -2,001 |
| `x_qi0.6_mid` | 56 | -27 | -339 | -771 | -632 | 962,870 | -6,010 |
| `x_qi0.6_j0.2_e0_s0.2` | -412 | -585 | -1,075 | -1,994 | -1,261 | 895,884 | -7,771 |
| `x_qi0.6_j0.2_prot0.5` | -270 | -207 | -853 | -1,631 | -1,069 | 670,231 | -6,216 |
| `x_qi0.6_j0.2_tox100` | -613 | -689 | -1,117 | -1,950 | -1,562 | 791,668 | -7,006 |
| `x_qi0.0_r0.6` | -124 | -311 | -928 | -2,029 | -981 | 825,949 | -7,379 |
| `x_qi0.0_r2` | -877 | -1,071 | -2,231 | -3,432 | -2,162 | 2,371,535 | -9,383 |
| `x_qi0.0_r0.6_c200` | -189 | -390 | -982 | -1,953 | -1,002 | 778,969 | -6,186 |
| `x_qi0.2_r0.8` | -634 | -786 | -1,639 | -3,001 | -1,683 | 1,512,437 | -8,985 |
| `x_qi0.0_c200` | 79 | -24 | -276 | -710 | -262 | 184,053 | -3,537 |

Regenerate with `research/mm_run.sh` then `research/.venv/bin/python research/mm_study.py`.

## Things not tried (and why)

- **Quoting inside the spread in wide names.** NASDAQ's own book is not the NBBO for
  AAPL, FB, NVDA and TSLA, so "inside the NASDAQ spread" can be at or through the real
  market. Without a consolidated feed the fills would not be credible.
- **Sizes other than 100 shares.** Mark-outs per share do not depend on our size under
  the one-sided model, so size scales P&L without changing its sign.
- **A fitted fill-probability / adverse-selection model for H6.** The threshold version
  already shows that the binding constraint is latency, not the shape of the rule:
  queue-position rules only work when the cancel lands before the fill.

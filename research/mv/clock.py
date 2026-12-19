"""Clock-sync check across the three venues' ITCH timestamps.

    python clock.py

(a) Cross-venue locked/crossed combined books (one venue's bid >= another's ask)
during 09:35-15:55: how long they last. Protected (round-lot) quotes may not lock
across venues under Reg NMS, so a lock between two round-lot quotes should last about
one inter-venue reaction time; a clock offset would add a constant to one side.
(b) First fill of an aggressor run on one venue class (Nasdaq vs BX/PSX) and the most
recent same-side fill in the same symbol on the other class, within 1 ms, in both
directions. Routers sweep several venues with one decision, so with synchronised clocks
both directions have mass near zero and neither is shifted.
"""

from __future__ import annotations

import sys
from pathlib import Path

import numpy as np
import pandas as pd

sys.path.insert(0, str(Path(__file__).resolve().parent))
from mvcommon import DEV_DAYS, RESULTS, VENUES, path  # noqa: E402


def main() -> None:
    RESULTS.mkdir(parents=True, exist_ok=True)
    lines = []
    lk = pd.concat([pd.read_parquet(path("locks", d)).assign(day=d) for d in DEV_DAYS])
    lg = pd.concat([pd.read_parquet(path("lags", d)).assign(day=d) for d in DEV_DAYS])
    rl = lk[(lk.bsz >= 100) & (lk.asz >= 100)]
    q = lambda x: " / ".join(f"{np.percentile(x, p):.1f}" for p in (10, 50, 90, 99))  # noqa: E731
    lines.append(f"locked/crossed episodes, 5 days: {len(lk)} ({(lk.crossed == 1).sum()} crossed); "
                 f"duration us p10/p50/p90/p99 {q(lk.dur_ns / 1e3)}")
    lines.append(f"  both sides >= 100 sh: {len(rl)}; duration us {q(rl.dur_ns / 1e3)}")
    for (b, a), g in rl.groupby(["bid_venue", "ask_venue"]):
        lines.append(f"  bid {VENUES[b]:6s} vs ask {VENUES[a]:6s}: n {len(g):5d}  duration us {q(g.dur_ns / 1e3)}")
    for k, g in lg.groupby("kind"):
        x = g.lag_ns.to_numpy() / 1e3
        lines.append(f"{k}: n {len(x)}; lag us p1/p5/p10/p25/p50 "
                     + " / ".join(f"{np.percentile(x, p):.2f}" for p in (1, 5, 10, 25, 50))
                     + f"; share < 1 us {np.mean(x < 1):.3f}, < 5 us {np.mean(x < 5):.3f}")
    hist = []
    for k, g in lg.groupby("kind"):
        h, e = np.histogram(g.lag_ns / 1e3, bins=np.arange(0, 21, 1))
        hist.append(pd.DataFrame({"kind": k, "lo_us": e[:-1], "n": h}))
    pd.concat(hist).to_csv(RESULTS / "clock_lag_hist.csv", index=False)
    txt = "\n".join(lines)
    (RESULTS / "clock.txt").write_text(txt + "\n")
    print(txt)


if __name__ == "__main__":
    main()

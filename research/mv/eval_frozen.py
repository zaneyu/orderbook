"""Score the frozen H2 / H3 / H4 configs (research/frozen_mv.json) on the given days, as
frozen: no refitting, no re-selection. Every latency, base and best fee tiers, mark-out
and round trip.

    python eval_frozen.py MMDDYYYY [MMDDYYYY ...]   (lockbox days need LOCKBOX_EVAL=1)
"""

from __future__ import annotations

import json
import sys
from pathlib import Path

import pandas as pd

sys.path.insert(0, str(Path(__file__).resolve().parent))
import h2  # noqa: E402
import h3  # noqa: E402
import h4  # noqa: E402
from mvcommon import RESULTS, guard  # noqa: E402
from mvstrat import LAT_LABEL, summarize  # noqa: E402

FROZEN = Path(__file__).resolve().parents[1] / "frozen_mv.json"


def main() -> None:
    days = sys.argv[1:]
    for d in days:
        guard(d)
    fz = json.loads(FROZEN.read_text())
    rows, pooled = [], []
    for hyp in ("H2", "H3", "H4"):
        c = fz[hyp]["config"]
        for d in days:
            if hyp == "H2":
                df = h2.load(d)
                run = lambda lat, tier, rt: h2.trades(df, d, c, lat, tier, roundtrip=rt)  # noqa: E731
            elif hyp == "H3":
                df = h3.load(d)
                run = lambda lat, tier, rt: h3.trades(df, d, c, lat, tier, roundtrip=rt)  # noqa: E731
            else:
                df = h3.load(d, "stalebx")
                run = lambda lat, tier, rt: h3.trades(df, d, c, lat, tier, roundtrip=rt, names=h4.NAMES)  # noqa: E731
            for lat in range(3):
                for tier in ("base", "best"):
                    for rt in (False, True):
                        t = run(lat, tier, rt)
                        key = dict(hyp=hyp, cfg=fz[hyp]["name"], lat=LAT_LABEL[lat], tier=tier,
                                   pnl_kind="roundtrip" if rt else "markout")
                        rows.append(dict(**key, day=d, **summarize(t, [d])))
                        pooled.append((key, t))
    res = pd.DataFrame(rows)
    agg = {}
    for key, t in pooled:
        k = tuple(key.values())
        agg.setdefault(k, []).append(t)
    prow = [dict(zip(("hyp", "cfg", "lat", "tier", "pnl_kind"), k), day="pooled",
                 **summarize(pd.concat(v, ignore_index=True), days)) for k, v in agg.items()]
    res = pd.concat([res, pd.DataFrame(prow)], ignore_index=True)
    RESULTS.mkdir(parents=True, exist_ok=True)
    out = RESULTS / f"frozen_eval_{'_'.join(days)}.csv"
    res.to_csv(out, index=False)
    cols = ["hyp", "cfg", "lat", "tier", "pnl_kind", "day", "trades", "mean_daily", "per_share", "bps", "t"]
    show = res[(res.tier == "base") | ((res.tier == "best") & (res.pnl_kind == "markout"))]
    with pd.option_context("display.width", 200, "display.max_rows", 500):
        print(show[[c for c in cols if c in show]].round(5).to_string(index=False))
    print(f"\nwritten {out}")


if __name__ == "__main__":
    main()

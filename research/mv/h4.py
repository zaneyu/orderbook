"""H4 (added after seeing the H3 and clock results): the reverse direction. BX is the
inverted venue, so takers pay least there and should hit BX's quote first. When BX's
best price moves away, is Nasdaq's quote at the old price stale, and is taking it
profitable at Nasdaq's taker fee?

    python h4.py

Same machinery as H3 on a second extract in which BX is the reference book (venue
order BX, NASDAQ, PSX; research/mv/extract.sh writes stalebx_<day>.parquet). Configs:
trigger {all, exec} x universe {all, one-tick} x horizon {100 ms, 1 s, 10 s} = 12 per
latency, taking on Nasdaq; primary 50 us, base fees.
"""

from __future__ import annotations

import itertools
import sys
from pathlib import Path

import numpy as np
import pandas as pd

sys.path.insert(0, str(Path(__file__).resolve().parent))
import h3  # noqa: E402
from mvcommon import DEV_DAYS, RESULTS  # noqa: E402
from mvstrat import LAT_LABEL, MARK_LABEL, PRIMARY_LAT, summarize, walk_forward  # noqa: E402

NAMES = ["BX", "NASDAQ", "PSX"]
CONFIGS = [dict(venue=1, trig=t, univ=u, h=h) for t, u, h in
           itertools.product(["all", "exec"], ["all", "onetick"], [0, 1, 2])]


def cfg_name(c: dict) -> str:
    return f"NASDAQ-after-BX_{c['trig']}_{c['univ']}_{MARK_LABEL[c['h']]}"


def main() -> None:
    data = {d: h3.load(d, "stalebx") for d in DEV_DAYS}
    nas = {d: df[df.venue == 1] for d, df in data.items()}
    h3.describe(nas).assign(venue="NASDAQ after BX moves").to_csv(RESULTS / "h4_describe.csv", index=False)
    for tier in ("base",):
        for rt in (False, True):
            tag = f"{tier}_{'roundtrip' if rt else 'markout'}"
            rows = []
            for c in CONFIGS:
                for lat in range(3):
                    for d in DEV_DAYS:
                        t = h3.trades(nas[d], d, c, lat, tier, roundtrip=rt, names=NAMES)
                        rows.append(dict(cfg=cfg_name(c), lat=LAT_LABEL[lat], day=d, trades=len(t),
                                         pnl=float(t.pnl.sum()),
                                         gross=float((t.gross * t.qty).sum()) if len(t) else 0.0,
                                         shares=float(t.qty.sum()) if len(t) else 0.0))
            g = pd.DataFrame(rows)
            g.to_csv(RESULTS / f"h4_grid_{tag}.csv", index=False)
            for lat in LAT_LABEL:
                walk_forward(g[g.lat == lat]).to_csv(RESULTS / f"h4_select_{tag}_{lat}.csv", index=False)
    rows = []
    for c in CONFIGS:
        t = pd.concat([h3.trades(nas[d], d, c, PRIMARY_LAT, names=NAMES) for d in DEV_DAYS], ignore_index=True)
        rows.append(dict(cfg=cfg_name(c), **summarize(t, DEV_DAYS),
                         gross_per_share=float((t.gross * t.qty).sum() / t.qty.sum()) if len(t) else np.nan))
    pd.DataFrame(rows).to_csv(RESULTS / "h4_configs_primary.csv", index=False)
    print(pd.DataFrame(rows).round(5).to_string())


if __name__ == "__main__":
    main()

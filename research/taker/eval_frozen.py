"""Evaluate the frozen taker config on given days with NO refitting.

    python eval_frozen.py DAY [DAY ...]

Reads research/frozen_taker.json and the model file it names (fit on the dev days
only), predicts on each day's features, and runs the same execution model as the
walk-forward study at every latency and at three clip sizes. Prints per-day and pooled
results and writes results/taker/frozen_eval_<days>.csv.
"""

from __future__ import annotations

import json
import sys
from pathlib import Path

import numpy as np
import pandas as pd

sys.path.insert(0, str(Path(__file__).resolve().parent))
import models as M  # noqa: E402
import strategy as S  # noqa: E402
from common import LATENCIES_US, RESULTS  # noqa: E402
from freeze import load_model  # noqa: E402

FROZEN = Path(__file__).resolve().parent.parent / "frozen_taker.json"
SIZES = [100, 500, 2000]


def main() -> None:
    days = sys.argv[1:]
    fz = json.loads(FROZEN.read_text())
    cfg = fz["config"]
    predict = load_model(fz["model"]) if cfg["rule"] == "MODEL" else None
    rows = []
    for day in days:
        gb = S.GridBooks(day) if cfg["rule"] == "MODEL" else None
        pred = feat = trig = None
        if cfg["rule"] == "MODEL":
            df = M.load(day)
            col = f"p_{cfg['model']}_{cfg['h']}"
            pred = pd.DataFrame({"ts_ns": df.ts_ns, "symbol": df.symbol, col: predict(df)})
            feat = S.feat_cols(day)
        else:
            trig = S.load_triggers(day)
        runs = [(lat, 100) for lat in LATENCIES_US] + \
               [(fz["primary_latency_us"], s) for s in SIZES if s != 100]
        for lat, size in runs:
            c = {**cfg, "lat_us": lat}
            tr = S.run_config(c, gb, pred, feat, trig, size=size)
            rows.append({**S.summarize(tr, day, c), "size": size})
    out = pd.DataFrame(rows)
    RESULTS.mkdir(parents=True, exist_ok=True)
    out.to_csv(RESULTS / f"frozen_eval_{'_'.join(days)}.csv", index=False)
    pd.set_option("display.width", 200)
    cols = ["day", "lat_us", "size", "n", "missed", "bps", "gross_mid_bps", "pnl", "shares", "win"]
    print(f"frozen config: {json.dumps(cfg)}  (primary latency {fz['primary_latency_us']} us)")
    print(out[cols].to_string(index=False, float_format=lambda v: f"{v:.3f}"))
    g = out.groupby(["lat_us", "size"])
    pooled = pd.DataFrame({
        "days": g.day.nunique(), "trades": g.n.sum(),
        "bps_per_trade": g.apply(lambda d: np.average(d.bps.fillna(0), weights=np.maximum(d.n, 1e-9))),
        "mean_daily_pnl": g.pnl.mean(), "sd_daily_pnl": g.pnl.std()})
    print("\npooled over days:")
    print(pooled.to_string(float_format=lambda v: f"{v:.3f}"))


if __name__ == "__main__":
    main()

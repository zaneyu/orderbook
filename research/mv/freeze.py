"""Freeze one config per strategy hypothesis (H2, H3, H4) by the rule declared in
MV_HYPOTHESES.md, and write research/frozen_mv.json.

Rule: at the primary latency (50 us), base-tier fees, mark-out P&L, the config with the
highest mean daily net P&L over the five dev days, among configs averaging >= 20 trades a
day. The rules have no fitted parameters, so nothing is refit; the lockbox evaluation
(eval_frozen.py) applies the frozen config as is.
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
from mvcommon import DEV_DAYS, RESULTS  # noqa: E402
from mvstrat import LAT_LABEL, MIN_TRADES_PER_DAY, PRIMARY_LAT, select  # noqa: E402

OUT = Path(__file__).resolve().parents[1] / "frozen_mv.json"


def one(hyp: str, mod, prefix: str) -> dict:
    lat = LAT_LABEL[PRIMARY_LAT]
    g = pd.read_csv(RESULTS / f"{prefix}_grid_base_markout.csv")
    g = g[g.lat == lat]
    name = select(g, DEV_DAYS)
    cfg = next(c for c in mod.CONFIGS if mod.cfg_name(c) == name)
    stats = pd.read_csv(RESULTS / f"{prefix}_configs_primary.csv").set_index("cfg").loc[name].to_dict()
    sel = {}
    for tag in ("base_markout", "best_markout", "base_roundtrip"):
        f = RESULTS / f"{prefix}_select_{tag}_{lat}.csv"
        if f.exists():
            s = pd.read_csv(f)
            sel[tag] = {k: dict(mean_daily_pnl=float(v.pnl.mean()), trades_day=float(v.trades.mean()),
                                cfgs=sorted(v.cfg.dropna().unique().tolist()))
                        for k, v in s.groupby("scheme")}
    n_cfg = len(mod.CONFIGS)
    return dict(hypothesis=hyp, name=name, config=cfg, primary_latency_us=50, fee_tier="base",
                metric="mark-out to the combined mid, net of the entry venue's taker fee",
                clip_shares=100,
                dev_record={k: (None if pd.isna(v) else v) for k, v in stats.items()},
                bonferroni_p=min(1.0, float(stats.get("p", 1.0)) * n_cfg) if stats.get("per_share", -1) > 0 else 1.0,
                configs_compared_at_primary=n_cfg, out_of_sample_selection=sel)


def main() -> None:
    frozen = dict(
        rule=(f"max mean daily net P&L over the 5 dev days at 50 us, base fees, mark-out, "
              f">= {MIN_TRADES_PER_DAY} trades/day"),
        dev_days=DEV_DAYS,
        H2=one("H2", h2, "h2"), H3=one("H3", h3, "h3"), H4=one("H4", h4, "h4"),
    )
    OUT.write_text(json.dumps(frozen, indent=2) + "\n")
    print(json.dumps({k: frozen[k]["name"] for k in ("H2", "H3", "H4")}))


if __name__ == "__main__":
    main()

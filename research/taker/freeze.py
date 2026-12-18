"""Stage 6: pick the single best taker config by the pre-declared rule, refit its model on
all five dev days, and write research/taker/frozen/ (config + model). No test data is
used: the selection reads the walk-forward results of the dev days only.

    python freeze.py

Selection rule (declared in HYPOTHESES.md before the strategy results were seen):
among all configs evaluated at the primary latency (1 ms), the highest mean daily net
P&L over the walk-forward test days, requiring at least 20 filled trades per day on
average. Ties: higher mean net bps per trade.
"""

from __future__ import annotations

import json
import sys
from pathlib import Path

import lightgbm as lgb
import numpy as np
import pandas as pd

sys.path.insert(0, str(Path(__file__).resolve().parent))
import models as M  # noqa: E402
from common import DEV_DAYS, MODELS, RESULTS  # noqa: E402

PRIMARY_LAT_US = 1000
MIN_TRADES_PER_DAY = 20
KEYS = ["rule", "model", "h", "m", "exit", "theta"]


def config_table(sd: pd.DataFrame) -> pd.DataFrame:
    sd = sd.copy()
    for k in KEYS:
        if k not in sd:
            sd[k] = np.nan
    sd[KEYS] = sd[KEYS].astype(object).where(sd[KEYS].notna(), "").astype(str)
    g = sd.groupby(KEYS + ["lat_us"], dropna=False)
    t = g.agg(days=("day", "nunique"), trades=("n", "sum"), mean_daily_pnl=("pnl", "mean"),
              sd_daily_pnl=("pnl", "std"), mean_trades=("n", "mean")).reset_index()
    # trade-weighted mean net bps
    w = sd.assign(wb=sd.bps.fillna(0) * sd.n).groupby(KEYS + ["lat_us"], dropna=False).wb.sum().to_numpy()
    t["bps"] = w / np.maximum(t.trades.to_numpy(), 1)
    t["sharpe_ann"] = t.mean_daily_pnl / t.sd_daily_pnl * np.sqrt(252)
    return t


def select(t: pd.DataFrame) -> pd.Series:
    c = t[(t.lat_us == PRIMARY_LAT_US) & (t.mean_trades >= MIN_TRADES_PER_DAY)]
    return c.sort_values(["mean_daily_pnl", "bps"], ascending=False).iloc[0]


def save_ridge(m: M.RidgeSym, path: Path) -> None:
    out = {"cols": m.cols, "symbols": {}}
    for s, (lo, hi, mu, sd, coef, b) in m.m.items():
        out["symbols"][s] = {k: np.asarray(v, float).tolist() for k, v in
                             dict(lo=lo, hi=hi, mu=mu, sd=sd, coef=coef, b=b).items()}
    path.write_text(json.dumps(out))


def load_model(spec: dict):
    """Returns predict(df) -> np.ndarray for the frozen model (no refitting)."""
    path = MODELS / spec["file"]
    if spec["kind"] == "ridge":
        d = json.loads(path.read_text())
        m = M.RidgeSym(d["cols"])
        for s, v in d["symbols"].items():
            m.m[s] = tuple(np.asarray(v[k]) for k in ("lo", "hi", "mu", "sd", "coef")) + \
                (float(v["b"]),)
        return m.predict
    booster = lgb.Booster(model_file=str(path))
    cols = spec["cols"]
    return lambda df: booster.predict(M.lgb_matrix(df, cols), num_threads=10)


def main() -> None:
    from common import feat_path
    days = [d for d in DEV_DAYS if feat_path(d).exists()]
    if len(days) < len(DEV_DAYS) and "--allow-partial" not in sys.argv:
        raise SystemExit(f"features missing for some dev days (have {days})")
    sd = pd.read_csv(RESULTS / "strategy_days.csv")
    t = config_table(sd)
    t.to_csv(RESULTS / "strategy_configs.csv", index=False)
    best = select(t)
    cfg = {"rule": best.rule, "h": best.h}
    if best.rule == "MODEL":
        cfg.update(model=best.model, m=float(best.m), exit=best.exit)
    else:
        cfg.update(theta=int(float(best.theta)))
    MODELS.mkdir(parents=True, exist_ok=True)
    frozen = {
        "config": cfg,
        "primary_latency_us": PRIMARY_LAT_US,
        "size_shares": 100,
        "fee_per_share": 0.003,
        "selection": {
            "rule": f"max mean daily net P&L at {PRIMARY_LAT_US} us latency over walk-forward "
                    f"test days, >= {MIN_TRADES_PER_DAY} trades/day",
            "wf_test_days": sorted(sd.day.astype(str).str.zfill(8).unique().tolist(),
                                   key=DEV_DAYS.index),
            "wf_mean_daily_pnl": float(best.mean_daily_pnl),
            "wf_bps_per_trade": float(best.bps),
            "wf_trades": int(best.trades),
            "wf_sharpe_ann": float(best.sharpe_ann),
            "configs_compared_at_primary_latency": int((t.lat_us == PRIMARY_LAT_US).sum()),
        },
    }
    if best.rule == "MODEL":
        kind, fs = best.model.split("_", 1)
        y = f"y_{best.h}"
        tr = pd.concat([M.load(d, M.STRIDE) for d in days], ignore_index=True)
        if kind == "ridge":
            m = M.RidgeSym(M.SETS[fs]).fit(tr, y)
            fname = f"{best.model}_{best.h}.json"
            save_ridge(m, MODELS / fname)
            frozen["model"] = {"kind": "ridge", "fset": fs, "file": fname}
        else:
            m = M.LgbPooled(M.SETS[fs]).fit(tr, y)
            fname = f"{best.model}_{best.h}.txt"
            m.booster.save_model(str(MODELS / fname))
            frozen["model"] = {"kind": "lgbm", "fset": fs, "file": fname, "cols": m.cols,
                               "rounds": int(m.rounds)}
        frozen["model"]["trained_on"] = days
    (MODELS.parent.parent / "frozen_taker.json").write_text(json.dumps(frozen, indent=2) + "\n")
    print(json.dumps(frozen, indent=2))


if __name__ == "__main__":
    main()

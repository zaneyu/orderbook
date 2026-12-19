"""H1: does the combined Nasdaq + BX + PSX book predict better than Nasdaq's book alone?

    python h1.py features DAY [DAY ...]   # combined-book features + labels -> cfeat_<day>.parquet
    python h1.py models [--scheme wf|lodo]

Combined features at grid point t come from the merged replay's grid (every venue's L1
and the top five combined levels, all stamped <= t), joined to the taker study's
Nasdaq feature rows (research/taker, same 100 ms grid). The models, folds, scaling and
hyperparameters are the taker study's (research/taker/models.py), unchanged; only the
feature lists differ. Primary label: the Nasdaq mid change y_<h> (as in the taker
study). Secondary label: the combined-book mid change yc_<h>.

Tests (each at 1/5/10/30 s, walk-forward; LODO as robustness):
  H1a  ridge, combined QI alone       vs ridge, Nasdaq QI alone
  H1b  ridge, BOOK + combined block   vs ridge, BOOK
  H1c  LightGBM, STATE + combined     vs LightGBM, STATE
"""

from __future__ import annotations

import argparse
import sys
import time
from pathlib import Path

import numpy as np
import pandas as pd

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent / "taker"))
from mvcommon import DEV_DAYS, OUT, RESULTS, path  # noqa: E402
import models as tm  # noqa: E402  (research/taker/models.py)
from mvcommon import guard  # noqa: E402

HSTEPS = {"1s": 10, "5s": 50, "10s": 100, "30s": 300}
T_LAST_ORIGIN = (15 * 3600 + 55 * 60) * 1_000_000_000
COMB = ["cqi1", "cqic2", "cqic3", "cqic5", "cspread_ticks", "cmid_dev_bps", "cmicro_dev_bps",
        "sm_share_b", "sm_share_a", "bx_qi", "psx_qi", "bx_at_b", "bx_at_a", "psx_at_b", "psx_at_a"]
SETS = {
    "ridge": {"QI": ["qi1"], "CQI": ["cqi1"], "QI+CQI": ["qi1", "cqi1"],
              "BOOK": tm.BOOK, "BOOK+C": tm.BOOK + COMB},
    "lgbm": {"STATE": tm.SETS["STATE"], "STATE+C": tm.SETS["STATE"] + COMB},
}
TESTS = [("H1a", "ridge", "QI", "CQI"), ("H1b", "ridge", "BOOK", "BOOK+C"),
         ("H1c", "lgbm", "STATE", "STATE+C")]


def comb_features(day: str) -> pd.DataFrame:
    g = pd.read_parquet(path("grid", day))
    f = lambda c: g[c].to_numpy(np.float64)  # noqa: E731
    out = pd.DataFrame({"ts_ns": g.ts_ns.to_numpy(), "symbol": g.symbol.astype(str).to_numpy()})
    cb, ca = f("cbpx1"), f("capx1")
    b = np.stack([f(f"cbsz{k}") for k in range(1, 6)], 1)
    a = np.stack([f(f"casz{k}") for k in range(1, 6)], 1)
    two = (cb >= 0) & (ca >= 0) & (ca > cb)  # drop cross-venue locked/crossed rows
    tot1 = b[:, 0] + a[:, 0]
    out["cvalid"] = two
    out["cqi1"] = np.where(two & (tot1 > 0), (b[:, 0] - a[:, 0]) / np.maximum(tot1, 1), 0.0)
    for k in (2, 3, 5):
        sb, sa = b[:, :k].sum(1), a[:, :k].sum(1)
        out[f"cqic{k}"] = np.where(two & (sb + sa > 0), (sb - sa) / np.maximum(sb + sa, 1), 0.0)
    cmid = np.where(two, (cb + ca) / 2.0, np.nan)
    nb, na = f("v0_bid"), f("v0_ask")
    nmid = np.where((nb >= 0) & (na >= 0), (nb + na) / 2.0, np.nan)
    out["cspread_ticks"] = np.where(two, ca - cb, np.nan)
    out["cmid_dev_bps"] = (cmid - nmid) / nmid * 1e4
    out["cmicro_dev_bps"] = np.where(two, (ca - cb) * out["cqi1"] / 2.0 / cmid * 1e4, np.nan)
    sm_b = np.where(cb >= 0, np.where(f("v1_bid") == cb, f("v1_bsz"), 0) + np.where(f("v2_bid") == cb, f("v2_bsz"), 0), 0)
    sm_a = np.where(ca >= 0, np.where(f("v1_ask") == ca, f("v1_asz"), 0) + np.where(f("v2_ask") == ca, f("v2_asz"), 0), 0)
    out["sm_share_b"] = np.where(b[:, 0] > 0, sm_b / np.maximum(b[:, 0], 1), 0.0)
    out["sm_share_a"] = np.where(a[:, 0] > 0, sm_a / np.maximum(a[:, 0], 1), 0.0)
    for v, name in ((1, "bx"), (2, "psx")):
        qb, qa = f(f"v{v}_bsz"), f(f"v{v}_asz")
        out[f"{name}_qi"] = np.where(qb + qa > 0, (qb - qa) / np.maximum(qb + qa, 1), 0.0)
        out[f"{name}_at_b"] = ((f(f"v{v}_bid") == cb) & (cb >= 0)).astype(np.float64)
        out[f"{name}_at_a"] = ((f(f"v{v}_ask") == ca) & (ca >= 0)).astype(np.float64)
    # secondary label: combined mid change over (t, t+h] in bps, within the day, origin <= 15:55
    out["cmid"] = cmid
    parts = []
    for _, gs in out.groupby("symbol", sort=False):
        gs = gs.sort_values("ts_ns")
        cm = pd.Series(gs.cmid.to_numpy()).ffill().to_numpy()
        for h, k in HSTEPS.items():
            fut = np.full(len(cm), np.nan)
            fut[:-k] = cm[k:]
            y = (fut - cm) / cm * 1e4
            y[gs.ts_ns.to_numpy() > T_LAST_ORIGIN] = np.nan
            gs = gs.assign(**{f"yc_{h}": y})
        parts.append(gs)
    out = pd.concat(parts, ignore_index=True)
    return out.drop(columns=["cmid"])


def build(day: str) -> None:
    guard(day)
    c = comb_features(day)
    c.to_parquet(path("cfeat", day), index=False)
    print(f"{day}: {len(c)} rows, combined book valid {c.cvalid.mean():.4f}", flush=True)


def load(day: str, stride: int = 1) -> pd.DataFrame:
    df = tm.load(day, stride)
    c = pd.read_parquet(path("cfeat", day))
    c["symbol"] = c["symbol"].astype(str)
    df = df.merge(c, on=["ts_ns", "symbol"], how="left", validate="one_to_one")
    for col in COMB:
        df[col] = df[col].fillna(0.0)
    return df


def run_models(scheme: str) -> None:
    days = DEV_DAYS
    RESULTS.mkdir(parents=True, exist_ok=True)
    cache = {d: load(d, tm.STRIDE) for d in days}
    rows = []
    for tr_days, te_day in tm.folds(scheme, days):
        t0 = time.time()
        tr = pd.concat([cache[d] for d in tr_days], ignore_index=True)
        te = load(te_day)
        for label in ("y", "yc"):
            for h in HSTEPS:
                y = f"{label}_{h}"
                yt = te[y].to_numpy(np.float64)
                for model, sets in SETS.items():
                    for fs, cols in sets.items():
                        if model == "lgbm" and label == "yc" and scheme == "lodo":
                            continue
                        m = (tm.RidgeSym if model == "ridge" else tm.LgbPooled)(cols).fit(tr, y)
                        p = m.predict(te)
                        base = dict(scheme=scheme, test_day=te_day, label=label, model=model, fset=fs, h=h)
                        rows.append({**base, "symbol": "POOLED", **tm.metrics(yt, p)})
                        for sym, idx in te.groupby("symbol").indices.items():
                            rows.append({**base, "symbol": sym, **tm.metrics(yt[idx], p[idx])})
            pd.DataFrame(rows).to_csv(RESULTS / f"h1_{scheme}.csv", index=False)
        print(f"h1 {scheme} test {te_day}: {time.time() - t0:.0f}s", flush=True)


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("stage", choices=["features", "models"])
    ap.add_argument("days", nargs="*", default=DEV_DAYS)
    ap.add_argument("--scheme", choices=["wf", "lodo"], default="wf")
    a = ap.parse_args()
    if a.stage == "features":
        for d in a.days:
            build(d)
    else:
        run_models(a.scheme)


if __name__ == "__main__":
    main()

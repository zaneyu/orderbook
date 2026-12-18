"""Stage 3: walk-forward / leave-one-day-out prediction study.

    python models.py --scheme wf     # train on all earlier dev days, test on the next
    python models.py --scheme lodo   # train on the other dev days, test on the held-out one

Models (all hyperparameters fixed before looking at any test day):
  * ridge, one model per symbol, on nested feature sets QI c BOOK c +OFI c +FLOW c
    +TRADE c +STATE c +CROSS (= ALL). Features winsorised at the train 0.1/99.9%
    quantiles and standardised with train mean/std, per symbol, no intercept (a
    fitted intercept is the train days' drift). Penalty per symbol
    from {1e-3, 1e-2, 0.1, 1} x n by validation on the last train day (fit on the
    earlier ones); one train day -> 0.1 x n.
  * LightGBM, pooled across symbols (symbol as a categorical), on BOOK, STATE-level
    (no cross-asset) and ALL. Rounds chosen by early stopping on the LAST train day
    (fit on the earlier ones), then refit on all train days; one train day -> 200.

Labels are winsorised at the train 0.05/99.95% quantiles for fitting only; every
metric uses raw labels. Days never share a label window (labels end inside their own
day), so day-level splits need no extra purge. Rows 09:40-15:55 only (the first five
minutes of the grid feed the trailing windows).

Outputs: results/taker/models_<scheme>.csv (per test day x symbol x model x set x h:
OOS R^2 vs the zero forecast, hit rate on rows where both forecast and move are
non-zero, Pearson IC, n), and for wf, full-grid predictions per test day in
$ORDERBOOK_DATA/taker/preds_wf_<day>.parquet for the strategy stage.
"""

from __future__ import annotations

import argparse
import sys
import time
from pathlib import Path

import lightgbm as lgb
import numpy as np
import pandas as pd
from sklearn.linear_model import Ridge

sys.path.insert(0, str(Path(__file__).resolve().parent))
from common import DEV_DAYS, HORIZONS, NS, OUT, RESULTS, feat_path  # noqa: E402

T_MODEL_START = (9 * 3600 + 40 * 60) * NS

BOOK = ["qi1", "qic2", "qic3", "qic5", "dwi5", "micro_dev_bps", "micro2_dev_bps",
        "spread_ticks", "spread_bps", "l1_rel_b", "l1_rel_a", "depth5_rel",
        "gap_b", "gap_a"]
OFI = ["ofi_01", "ofi_1", "ofi_5", "ofi_10", "ofi_30"] + \
      [f"mlofi{k}_{w}" for w in ("1", "10") for k in (2, 3, 4, 5)] + \
      ["mlofi_sum_1", "mlofi_sum_10"]
FLOW = [f"{c}_{w}" for w in ("1", "10") for c in
        ("add_b", "add_a", "can_b", "can_a", "exe_b", "exe_a", "touch_net")] + \
       ["c2a_b", "c2a_a", "ltte_b", "ltte_a", "ltte_diff"]
TRADE = ["sv_1", "sv_5", "sv_10", "sv_30", "hsv_10", "hsv_30", "hmid_30", "ntr_1",
         "ntr_10", "nev_10", "sign_ac_30"]
STATE = ["ret_1", "ret_10", "ret_30", "ret_60", "rv_60", "rv_300"]
CROSS = [f"x_{s}_{c}" for s in ("spy", "qqq", "bsk")
         for c in ("ret_1", "ret_10", "ret_30", "ofi_1", "ofi_10", "qi1")] + \
        ["resid_qqq_10", "resid_bsk_10"]
SETS = {
    "QI": ["qi1"],
    "BOOK": BOOK,
    "OFI": BOOK + OFI,
    "FLOW": BOOK + OFI + FLOW,
    "TRADE": BOOK + OFI + FLOW + TRADE,
    "STATE": BOOK + OFI + FLOW + TRADE + STATE,
    "ALL": BOOK + OFI + FLOW + TRADE + STATE + CROSS,
}
# Time of day enters LightGBM only: in a linear model it is a trend term that fits the
# train days' intraday drift (seen on dev data: with one train day it cost up to 100%
# of R^2 at 30 s). Price-level features (1/price, absolute depth) were dropped for the
# same reason; flows and depth are scaled by the trailing 5-min L1 depth instead.
LGBM_EXTRA = ["tod"]
RIDGE_SETS = list(SETS)
LGBM_SETS = ["BOOK", "STATE", "ALL"]
SAVE_PREDS = {("ridge", "QI"), ("ridge", "ALL"), ("lgbm", "ALL"), ("lgbm", "STATE")}
STRIDE = 10  # training rows every 1 s (labels overlap heavily anyway)
LGB_PARAMS = dict(objective="regression", learning_rate=0.05, num_leaves=31,
                  min_data_in_leaf=2000, feature_fraction=0.7, bagging_fraction=0.7,
                  bagging_freq=1, lambda_l2=10.0, verbose=-1, num_threads=10, seed=7)
ALL_COLS = SETS["ALL"] + LGBM_EXTRA
YCOLS = [f"y_{h}" for h in HORIZONS]


def load(day: str, stride: int = 1) -> pd.DataFrame:
    df = pd.read_parquet(feat_path(day), columns=["day", "ts_ns", "symbol", "valid", "mid",
                                                  *ALL_COLS, *YCOLS])
    df = df[(df.ts_ns >= T_MODEL_START) & df.valid].reset_index(drop=True)
    if stride > 1:
        df = df[(df.ts_ns // 100_000_000) % stride == 0].reset_index(drop=True)
    df["symbol"] = df["symbol"].astype(str)
    return df


# ---------------------------------------------------------------- ridge (per symbol)

class RidgeSym:
    """Per-symbol ridge with train-only winsorisation and standardisation."""

    def __init__(self, cols: list[str], alpha_per_row: float = 1e-1):
        self.cols, self.apr, self.m = cols, alpha_per_row, {}

    ALPHAS = (1e-3, 1e-2, 1e-1, 1.0)  # ridge penalty per training row

    @staticmethod
    def _prep(X, lo, hi, mu, sd):
        return np.nan_to_num((np.clip(X, lo, hi) - mu) / sd)

    def fit(self, tr: pd.DataFrame, y: str) -> "RidgeSym":
        days = sorted(tr.day.unique(), key=DEV_DAYS.index)
        for sym, g in tr.groupby("symbol"):
            g = g[g[y].notna()]
            X = g[self.cols].to_numpy(np.float64)
            lo, hi = np.nanquantile(X, 0.001, axis=0), np.nanquantile(X, 0.999, axis=0)
            Xc = np.clip(X, lo, hi)
            mu, sd = np.nanmean(Xc, 0), np.nanstd(Xc, 0)
            sd[~(sd > 0)] = 1.0
            Z = self._prep(X, lo, hi, mu, sd)
            yy = g[y].to_numpy(np.float64)
            ylo, yhi = np.quantile(yy, [0.0005, 0.9995])
            yc = np.clip(yy, ylo, yhi)
            apr = self.apr
            if len(days) >= 2 and len(self.cols) > 1:
                # penalty chosen on the last train day, fit on the earlier ones
                val = (g.day == days[-1]).to_numpy()
                errs = [np.mean((Ridge(alpha=a * (~val).sum(), fit_intercept=False)
                                 .fit(Z[~val], yc[~val])
                                 .predict(Z[val]) - yy[val]) ** 2) for a in self.ALPHAS]
                apr = self.ALPHAS[int(np.argmin(errs))]
            r = Ridge(alpha=apr * len(yy), fit_intercept=False).fit(Z, yc)
            self.m[sym] = (lo, hi, mu, sd, r.coef_, r.intercept_)
        return self

    def predict(self, te: pd.DataFrame) -> np.ndarray:
        out = np.zeros(len(te))
        for sym, idx in te.groupby("symbol").indices.items():
            lo, hi, mu, sd, coef, b = self.m[sym]
            out[idx] = self._prep(te[self.cols].to_numpy(np.float64)[idx], lo, hi, mu, sd) @ coef + b
        return out


# ---------------------------------------------------------------- LightGBM (pooled)

SYM_CODES = {s: i for i, s in enumerate(["AAPL", "MSFT", "INTC", "AMD", "NVDA", "TSLA",
                                         "CSCO", "QQQ", "SPY", "FB"])}


def lgb_matrix(df: pd.DataFrame, cols: list[str]) -> np.ndarray:
    X = df[cols].to_numpy(np.float32)
    s = df["symbol"].map(SYM_CODES).to_numpy(np.float32)[:, None]
    return np.hstack([X, s])


class LgbPooled:
    def __init__(self, cols: list[str]):
        self.cols, self.booster, self.rounds = cols + LGBM_EXTRA, None, 200

    def _ds(self, df, y, ylo, yhi):
        return lgb.Dataset(lgb_matrix(df, self.cols), np.clip(df[y].to_numpy(), ylo, yhi),
                           categorical_feature=[len(self.cols)], free_raw_data=True)

    def fit(self, tr: pd.DataFrame, y: str) -> "LgbPooled":
        tr = tr[tr[y].notna()]
        ylo, yhi = np.quantile(tr[y], [0.0005, 0.9995])
        days = sorted(tr.day.unique(), key=DEV_DAYS.index)
        if len(days) >= 2:
            inner, val = tr[tr.day != days[-1]], tr[tr.day == days[-1]]
            b = lgb.train(LGB_PARAMS, self._ds(inner, y, ylo, yhi), num_boost_round=1000,
                          valid_sets=[self._ds(val, y, ylo, yhi)],
                          callbacks=[lgb.early_stopping(50, verbose=False)])
            self.rounds = max(b.best_iteration, 10)
        self.booster = lgb.train(LGB_PARAMS, self._ds(tr, y, ylo, yhi),
                                 num_boost_round=self.rounds)
        return self

    def predict(self, te: pd.DataFrame) -> np.ndarray:
        return self.booster.predict(lgb_matrix(te, self.cols), num_threads=10)


# ---------------------------------------------------------------- metrics

def metrics(y: np.ndarray, p: np.ndarray) -> dict:
    ok = np.isfinite(y)
    y, p = y[ok], p[ok]
    nz = (y != 0) & (p != 0)
    ss = float(np.sum(y * y))
    return dict(n=len(y), r2=1 - float(np.sum((y - p) ** 2)) / ss if ss > 0 else np.nan,
                hit=float(np.mean(np.sign(y[nz]) == np.sign(p[nz]))) if nz.any() else np.nan,
                ic=float(np.corrcoef(y, p)[0, 1]) if len(y) > 2 and p.std() > 0 else np.nan)


def folds(scheme: str, days: list[str]) -> list[tuple[list[str], str]]:
    if scheme == "wf":
        return [(days[:i], days[i]) for i in range(1, len(days))]
    return [([d for d in days if d != t], t) for t in days]


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--scheme", choices=["wf", "lodo"], default="wf")
    ap.add_argument("--days", nargs="*", default=DEV_DAYS)
    ap.add_argument("--lgbm-sets", nargs="*", default=LGBM_SETS)
    a = ap.parse_args()
    days = [d for d in DEV_DAYS if d in a.days and feat_path(d).exists()]
    RESULTS.mkdir(parents=True, exist_ok=True)
    train_cache = {d: load(d, STRIDE) for d in days}
    rows = []
    for tr_days, te_day in folds(a.scheme, days):
        t0 = time.time()
        tr = pd.concat([train_cache[d] for d in tr_days], ignore_index=True)
        te = load(te_day)
        preds = pd.DataFrame({"ts_ns": te.ts_ns, "symbol": te.symbol})
        specs = [("ridge", s) for s in RIDGE_SETS]
        specs += [("lgbm", s) for s in a.lgbm_sets]
        for h in HORIZONS:
            y = f"y_{h}"
            yt = te[y].to_numpy(np.float64)
            for model, fs in specs:
                m = (RidgeSym if model == "ridge" else LgbPooled)(SETS[fs]).fit(tr, y)
                p = m.predict(te)
                base = dict(scheme=a.scheme, test_day=te_day, train_days="+".join(tr_days),
                            model=model, fset=fs, h=h)
                if model == "lgbm":
                    base["rounds"] = m.rounds
                rows.append({**base, "symbol": "POOLED", **metrics(yt, p)})
                for sym, idx in te.groupby("symbol").indices.items():
                    rows.append({**base, "symbol": sym, **metrics(yt[idx], p[idx])})
                if (model, fs) in SAVE_PREDS:
                    preds[f"p_{model}_{fs}_{h}"] = p.astype(np.float32)
        if a.scheme == "wf":
            preds.to_parquet(OUT / f"preds_wf_{te_day}.parquet", index=False)
        pd.DataFrame(rows).to_csv(RESULTS / f"models_{a.scheme}.csv", index=False)
        print(f"{a.scheme} test {te_day} (train {'+'.join(tr_days)}): {time.time() - t0:.0f}s",
              flush=True)


if __name__ == "__main__":
    main()

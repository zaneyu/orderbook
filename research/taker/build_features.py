"""Stage 2: model features and labels on the 100 ms grid, one parquet per day.

    python build_features.py DAY [DAY ...]

Every feature at grid point t is a function of grid rows <= t of the same day
(trailing windows only; the extractor guarantees row t holds events stamped <= t).
Normalisers are causal too (trailing mean L1 depth within the day), so nothing is
fitted here and the same code runs unchanged on held-out days.

Labels y_<h> = mid change over (t, t+h] in bps of mid_t, NaN when t+h is past the
day's last grid row or t is after 15:55 (the close is excluded).
"""

from __future__ import annotations

import sys
from pathlib import Path

import numpy as np
import pandas as pd

sys.path.insert(0, str(Path(__file__).resolve().parent))
from common import (COMPONENTS, GRID_NS, HORIZONS, NS, T_LAST_ORIGIN,  # noqa: E402
                    feat_path, grid_path)

W = {"01": 1, "1": 10, "5": 50, "10": 100, "30": 300}  # window label (s) -> rows
CROSS_SRC = ["ret_1", "ret_10", "ret_30", "ofi_1", "ofi_10", "qi1"]


def rsum(x: np.ndarray, w: int) -> np.ndarray:
    """Trailing sum over the last w rows (including the current); partial at the start."""
    c = np.cumsum(np.nan_to_num(x, nan=0.0), dtype=np.float64)
    out = c.copy()
    out[w:] = c[w:] - c[:-w]
    return out


def lag(x: np.ndarray, w: int) -> np.ndarray:
    out = np.full_like(x, np.nan, dtype=np.float64)
    out[w:] = x[:-w]
    return out


def lead(x: np.ndarray, w: int) -> np.ndarray:
    out = np.full_like(x, np.nan, dtype=np.float64)
    out[:-w] = x[w:]
    return out


def per_symbol(g: pd.DataFrame) -> pd.DataFrame:
    g = g.sort_values("ts_ns").reset_index(drop=True)
    assert (np.diff(g.ts_ns.to_numpy()) == GRID_NS).all(), "grid must be gap-free"
    f = lambda c: g[c].to_numpy(np.float64)  # noqa: E731
    two = (g.bid.to_numpy() >= 0) & (g.ask.to_numpy() >= 0)
    bid, ask = f("bid"), f("ask")
    mid = np.where(two, (bid + ask) / 2.0, np.nan)
    mid = pd.Series(mid).ffill().to_numpy()
    out = {"ts_ns": g.ts_ns.to_numpy(), "valid": two}
    out["mid"] = mid
    b = np.stack([f(f"bsz{k}") for k in range(1, 6)], 1)
    a = np.stack([f(f"asz{k}") for k in range(1, 6)], 1)
    spread = np.where(two, ask - bid, np.nan)
    out["spread_ticks"] = spread
    out["spread_bps"] = spread / mid * 1e4
    out["tick_bps"] = 1e4 / mid  # one cent in bps of mid
    # ---- static book shape
    tot1 = b[:, 0] + a[:, 0]
    out["qi1"] = np.where(tot1 > 0, (b[:, 0] - a[:, 0]) / np.maximum(tot1, 1), 0.0)
    for k in (2, 3, 5):
        sb, sa = b[:, :k].sum(1), a[:, :k].sum(1)
        out[f"qic{k}"] = np.where(sb + sa > 0, (sb - sa) / np.maximum(sb + sa, 1), 0.0)
    wts = 1.0 / np.arange(1, 6)
    sb, sa = (b * wts).sum(1), (a * wts).sum(1)
    out["dwi5"] = np.where(sb + sa > 0, (sb - sa) / np.maximum(sb + sa, 1e-9), 0.0)
    # weighted mid (Stoikov's first-order microprice) minus mid
    out["micro_dev_bps"] = spread * out["qi1"] / 2.0 / mid * 1e4
    # level-2 weighted mid using L1+L2 queue totals
    out["micro2_dev_bps"] = spread * out["qic2"] / 2.0 / mid * 1e4
    depth = pd.Series((b[:, 0] + a[:, 0]) / 2.0).rolling(3000, min_periods=1).mean().to_numpy()
    depth = np.maximum(depth, 1.0)  # trailing 5-min mean L1 depth (shares): flow normaliser
    out["l1_rel_b"] = np.log1p(b[:, 0] / depth)
    out["l1_rel_a"] = np.log1p(a[:, 0] / depth)
    out["depth5_rel"] = np.log1p((b.sum(1) + a.sum(1)) / 2.0 / depth)
    bpx2, apx2 = f("bpx2"), f("apx2")
    out["gap_b"] = np.where((bpx2 >= 0) & two, bid - bpx2, np.nan)
    out["gap_a"] = np.where((apx2 >= 0) & two, apx2 - ask, np.nan)
    # ---- order flow
    for lab, w in W.items():
        out[f"ofi_{lab}"] = rsum(f("ofi"), w) / depth
    for lab in ("1", "10"):
        w = W[lab]
        tot = np.zeros(len(g))
        for k in range(2, 6):
            v = rsum(f(f"mlofi{k}"), w) / depth
            out[f"mlofi{k}_{lab}"] = v
            tot += v
        out[f"mlofi_sum_{lab}"] = tot + out[f"ofi_{lab}"]
    for lab in ("1", "5", "10", "30"):
        out[f"sv_{lab}"] = rsum(f("signed_vol"), W[lab]) / depth
    hsv = f("hid_buy") - f("hid_sell")
    out["hsv_10"] = rsum(hsv, 100) / depth
    out["hsv_30"] = rsum(hsv, 300) / depth
    out["hmid_30"] = np.log1p(rsum(f("hid_mid"), 300) / depth)
    out["ntr_1"] = np.log1p(rsum(f("n_trades"), 10))
    out["ntr_10"] = np.log1p(rsum(f("n_trades"), 100))
    out["nev_10"] = np.log1p(rsum(f("n_events"), 100))
    na, ns = rsum(f("n_aggr"), 300), rsum(f("n_aggr_same"), 300)
    out["sign_ac_30"] = np.where(na >= 5, 2.0 * ns / np.maximum(na, 1) - 1.0, 0.0)
    for lab in ("1", "10"):
        w = W[lab]
        fl = {c: rsum(f(c), w) for c in ("add_b", "add_a", "can_b", "can_a", "exe_b", "exe_a")}
        for c, v in fl.items():
            out[f"{c}_{lab}"] = v / depth
        net_b = fl["add_b"] - fl["can_b"] - fl["exe_b"]
        net_a = fl["add_a"] - fl["can_a"] - fl["exe_a"]
        out[f"touch_net_{lab}"] = (net_b - net_a) / depth
        if lab == "10":
            out["c2a_b"] = np.log((fl["can_b"] + 1) / (fl["add_b"] + 1))
            out["c2a_a"] = np.log((fl["can_a"] + 1) / (fl["add_a"] + 1))
            # queue depletion: time for the touch queue to empty at the trailing 10 s
            # net depletion rate (cancels + executions - adds, shares/s), capped
            rb = (fl["can_b"] + fl["exe_b"] - fl["add_b"]) / 10.0
            ra = (fl["can_a"] + fl["exe_a"] - fl["add_a"]) / 10.0
            tte_b = np.where(rb > 0, b[:, 0] / np.maximum(rb, 1e-9), 1e4)
            tte_a = np.where(ra > 0, a[:, 0] / np.maximum(ra, 1e-9), 1e4)
            out["ltte_b"] = np.log(np.clip(tte_b, 0.1, 1e4))
            out["ltte_a"] = np.log(np.clip(tte_a, 0.1, 1e4))
            out["ltte_diff"] = out["ltte_a"] - out["ltte_b"]  # >0: bid empties first
    # ---- returns, volatility, time
    for lab, w in (("1", 10), ("10", 100), ("30", 300), ("60", 600)):
        out[f"ret_{lab}"] = (mid - lag(mid, w)) / lag(mid, w) * 1e4
    dm = np.diff(mid, prepend=mid[0]) / mid * 1e4
    out["rv_60"] = np.sqrt(rsum(dm * dm, 600))
    out["rv_300"] = np.sqrt(rsum(dm * dm, 3000) / 5.0)  # per-minute scale
    out["tod"] = (g.ts_ns.to_numpy() / NS - 9.5 * 3600) / 60.0
    # ---- labels
    ts = g.ts_ns.to_numpy()
    for h, k in HORIZONS.items():
        y = (lead(mid, k) - mid) / mid * 1e4
        y[(ts > T_LAST_ORIGIN) | ~two] = np.nan
        out[f"y_{h}"] = y
    df = pd.DataFrame(out)
    num = df.columns.difference(["ts_ns", "valid"])
    df[num] = df[num].astype(np.float32)
    return df


def build_day(day: str) -> pd.DataFrame:
    g = pd.read_parquet(grid_path(day))
    parts = []
    for sym, gs in g.groupby("symbol", observed=True):
        d = per_symbol(gs)
        d.insert(1, "symbol", sym)
        parts.append(d)
    df = pd.concat(parts, ignore_index=True)
    # ---- cross-asset: SPY, QQQ and the equal-weight component basket at the same ts
    wide = df.pivot(index="ts_ns", columns="symbol", values=CROSS_SRC)
    cross = pd.DataFrame(index=wide.index)
    for c in CROSS_SRC:
        cross[f"x_spy_{c}"] = wide[(c, "SPY")]
        cross[f"x_qqq_{c}"] = wide[(c, "QQQ")]
        cross[f"x_bsk_{c}"] = wide[c][COMPONENTS].mean(axis=1)
    df = df.merge(cross.astype(np.float32), left_on="ts_ns", right_index=True, how="left")
    # residual of own 10 s return against QQQ (a catch-up / lead-lag gap)
    df["resid_qqq_10"] = df["ret_10"] - df["x_qqq_ret_10"]
    df["resid_bsk_10"] = df["ret_10"] - df["x_bsk_ret_10"]
    df["symbol"] = df["symbol"].astype("category")
    df.insert(0, "day", day)
    return df


def main() -> None:
    for day in sys.argv[1:]:
        df = build_day(day)
        df.to_parquet(feat_path(day), compression="zstd", index=False)
        print(f"{day}: {df.shape[0]} rows, {df.shape[1]} columns")


if __name__ == "__main__":
    main()

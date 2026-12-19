"""H2: signal from the Nasdaq / combined book, take liquidity on BX (inverted venue).

    python h2.py

QI triggers (tools/mv_study.cpp): after each timestamp batch, queue imbalance on a
one-tick book, computed on Nasdaq's book alone (src nasdaq) or on the combined book
(src combined). A config with threshold theta trades the upward crossings of theta:
|s| >= theta with the previous bucket 0, of the other sign, or below theta. Buy when
QI > 0 (sell when < 0).

Execution: only if BX displays at the combined best price on the side we take, with at
least `clip` (100) shares, at t0. One IOC to BX limited at that price, landing at
t0 + L, filled against BX's displayed book at t0 + L (never beyond it). Cost: the
half-spread we cross minus BX's taker credit (plus its fee when the base tier charges
one). Mark-out at the combined mid at t0 + h; round trip (reported alongside) exits at
t0 + h by crossing the combined touch on the cheapest venue there. Entries do not
overlap per symbol. Baseline: the same signals sent to Nasdaq at its $0.0030 fee
without the BX condition (not a candidate, for comparison).

Configs: src {nasdaq, combined} x theta {6, 7, 8, 9} x h {100 ms, 1 s, 10 s} = 24 per
latency (0 / 50 us / 1 ms; primary 50 us). Fees: base tier (sensitivity: best tier).
"""

from __future__ import annotations

import itertools
import sys
from pathlib import Path

import numpy as np
import pandas as pd

sys.path.insert(0, str(Path(__file__).resolve().parent))
from mvcommon import DEV_DAYS, RESULTS, path  # noqa: E402
from mvstrat import (LAT_LABEL, MARK_LABEL, MARK_NS, PRIMARY_LAT, combined_touch,  # noqa: E402
                     exit_fee, fee_vec, nonoverlap, summarize, walk_forward)

CLIP = 100
CONFIGS = [dict(src=s, theta=t, h=h) for s, t, h in itertools.product([0, 1], [6, 7, 8, 9], [0, 1, 2])]
SRC = ["nasdaq", "combined"]


def cfg_name(c: dict) -> str:
    return f"{SRC[c['src']]}_qi{c['theta']}_{MARK_LABEL[c['h']]}"


def load(day: str) -> pd.DataFrame:
    df = pd.read_parquet(path("qi", day))
    df["symbol"] = df["symbol"].astype(str)
    df["day"] = day
    return df.sort_values("t0", kind="stable").reset_index(drop=True)


def signals(df: pd.DataFrame, c: dict) -> np.ndarray:
    s, p = df.s.to_numpy(), df.prev_s.to_numpy()
    th = c["theta"]
    cross = (np.abs(s) >= th) & ((p == 0) | (np.sign(p) != np.sign(s)) | (np.abs(p) < th))
    return (df.src.to_numpy() == c["src"]) & cross


def bx_eligible(df: pd.DataFrame) -> np.ndarray:
    buy = df.dir.to_numpy() > 0
    at = np.where(buy, df.xa.to_numpy() == df.cask.to_numpy(), df.xb.to_numpy() == df.cbid.to_numpy())
    sz = np.where(buy, df.xasz.to_numpy(), df.xbsz.to_numpy())
    return at & (sz >= CLIP)


def trades(df: pd.DataFrame, day: str, c: dict, lat: int, tier: str = "base", venue: str = "BX",
           roundtrip: bool = False, fee_override: float | None = None) -> pd.DataFrame:
    m = signals(df, c)
    pre = "x" if venue == "BX" else "m"
    if venue == "BX":
        m &= bx_eligible(df)
    m &= df[f"{pre}fill{lat}"].to_numpy() > 0
    d = df[m]
    if d.empty:
        return pd.DataFrame(columns=["day", "t0", "qty", "pnl", "bps", "symbol", "gross"])
    d = d[nonoverlap(d.t0.to_numpy(), d.symbol.to_numpy(), MARK_NS[c["h"]])]
    j = c["h"]
    qty = d[f"{pre}fill{lat}"].to_numpy(np.float64)
    px = d[f"{pre}not{lat}"].to_numpy(np.float64) / qty
    dir_ = d.dir.to_numpy(np.float64)
    fee = (np.full(len(d), fee_override) if fee_override is not None
           else fee_vec(venue, day, d.symbol, tier))
    cb, ca = combined_touch(d, j)
    gross = dir_ * ((cb + ca) / 2.0 - px) / 100.0
    if roundtrip:
        per_sh = dir_ * (np.where(dir_ > 0, cb, ca) - px) / 100.0 - fee - exit_fee(d, j, dir_, day, tier)
    else:
        per_sh = gross - fee
    per_sh = np.nan_to_num(per_sh)
    return pd.DataFrame(dict(day=day, t0=d.t0.to_numpy(), qty=qty, pnl=per_sh * qty,
                             bps=per_sh / (px / 100.0) * 1e4, symbol=d.symbol.to_numpy(),
                             gross=np.nan_to_num(gross)))


def grid(data: dict, tier: str, roundtrip: bool, venue: str = "BX") -> pd.DataFrame:
    rows = []
    for c in CONFIGS:
        for lat in range(3):
            for day, df in data.items():
                t = trades(df, day, c, lat, tier, venue, roundtrip)
                rows.append(dict(cfg=cfg_name(c), lat=LAT_LABEL[lat], day=day, trades=len(t),
                                 pnl=float(t.pnl.sum()), shares=float(t.qty.sum()) if len(t) else 0.0,
                                 gross=float((t.gross * t.qty).sum()) if len(t) else 0.0))
    return pd.DataFrame(rows)


def describe(data: dict) -> pd.DataFrame:
    rows = []
    for day, df in data.items():
        for src in (0, 1):
            d = df[df.src == src]
            el = bx_eligible(d)
            r = dict(day=day, src=SRC[src], triggers=len(d), bx_at_best_100=float(el.mean()))
            for i, lab in enumerate(LAT_LABEL):
                r[f"bx_fill_rate_{lab}"] = float((d[f"xfill{i}"].to_numpy()[el] >= CLIP).mean()) if el.any() else np.nan
                r[f"bx_any_fill_{lab}"] = float((d[f"xfill{i}"].to_numpy()[el] > 0).mean()) if el.any() else np.nan
            rows.append(r)
    return pd.DataFrame(rows)


def main() -> None:
    RESULTS.mkdir(parents=True, exist_ok=True)
    data = {d: load(d) for d in DEV_DAYS}
    describe(data).to_csv(RESULTS / "h2_describe.csv", index=False)
    for tier in ("base", "best"):
        for rt in (False, True):
            tag = f"{tier}_{'roundtrip' if rt else 'markout'}"
            g = grid(data, tier, rt)
            g.to_csv(RESULTS / f"h2_grid_{tag}.csv", index=False)
            for lat in LAT_LABEL:
                walk_forward(g[g.lat == lat]).to_csv(RESULTS / f"h2_select_{tag}_{lat}.csv", index=False)
    # Nasdaq-execution baseline (same signals, no BX condition, Nasdaq fee)
    grid(data, "base", False, venue="NASDAQ").to_csv(RESULTS / "h2_grid_nasdaq_markout.csv", index=False)
    rows = []
    for c in CONFIGS:
        t = pd.concat([trades(data[d], d, c, PRIMARY_LAT) for d in DEV_DAYS], ignore_index=True)
        rows.append(dict(cfg=cfg_name(c), **summarize(t, DEV_DAYS),
                         gross_per_share=float((t.gross * t.qty).sum() / t.qty.sum()) if len(t) else np.nan))
    pd.DataFrame(rows).to_csv(RESULTS / "h2_configs_primary.csv", index=False)


if __name__ == "__main__":
    main()

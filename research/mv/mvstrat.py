"""Shared pieces of the H2/H3 event-time backtests: mids from mark snapshots, fees,
non-overlapping entries, cluster-robust statistics, walk-forward / LODO selection.

Prices in the extracts are ticks (cents); P&L is in $/share or $ per day for the
`clip`-share IOC each trigger sends.
"""

from __future__ import annotations

import math

import numpy as np
import pandas as pd

from mvcommon import DEV_DAYS, VENUES, take_fee

NS = 1_000_000_000
MARK_NS = [100_000_000, 1_000_000_000, 10_000_000_000]
MARK_LABEL = ["100ms", "1s", "10s"]
LAT_LABEL = ["0us", "50us", "1ms"]
PRIMARY_LAT = 1  # 50 us
MIN_TRADES_PER_DAY = 20


def combined_touch(df: pd.DataFrame, j: int) -> tuple[np.ndarray, np.ndarray]:
    """Combined best bid / ask (ticks) across the venues' L1 in mark snapshot j."""
    bids = np.stack([df[f"m{j}_v{v}_bid"].to_numpy(np.float64) for v in range(3)], 1)
    asks = np.stack([df[f"m{j}_v{v}_ask"].to_numpy(np.float64) for v in range(3)], 1)
    bids[bids < 0] = np.nan
    asks[asks < 0] = np.nan
    with np.errstate(all="ignore"):
        return np.nanmax(bids, 1), np.nanmin(asks, 1)


def fee_vec(venue: str, day: str, symbols, tier: str) -> np.ndarray:
    sy = pd.Series(np.asarray(symbols).astype(str))
    return sy.map({s: take_fee(venue, day, s, tier) for s in sy.unique()}).to_numpy(np.float64)


def exit_fee(df: pd.DataFrame, j: int, dir_: np.ndarray, day: str, tier: str,
             names: list[str] = VENUES) -> np.ndarray:
    """Cheapest taker fee among venues displaying at the combined touch we exit into
    (selling into the bid after a buy, buying the ask after a sell)."""
    cb, ca = combined_touch(df, j)
    out = np.full(len(df), np.inf)
    for v, name in enumerate(names):
        fee = fee_vec(name, day, df.symbol, tier)
        at = np.where(dir_ > 0, df[f"m{j}_v{v}_bid"].to_numpy() == cb, df[f"m{j}_v{v}_ask"].to_numpy() == ca)
        out = np.where(at, np.minimum(out, fee), out)
    return np.where(np.isfinite(out), out, take_fee("NASDAQ", day, "AAPL", tier))


def nonoverlap(t0: np.ndarray, sym: np.ndarray, hold_ns: int) -> np.ndarray:
    """Greedy: per symbol, take an entry only once the previous one's hold has ended.
    Input sorted by t0. Returns a boolean mask."""
    keep = np.zeros(len(t0), dtype=bool)
    busy: dict = {}
    for i in range(len(t0)):
        s = sym[i]
        if t0[i] >= busy.get(s, -1):
            keep[i] = True
            busy[s] = t0[i] + hold_ns
    return keep


def cluster_t(x: np.ndarray, clusters: np.ndarray) -> float:
    """t-stat of the mean of x with errors clustered on `clusters` (day x hour)."""
    n = len(x)
    if n < 2:
        return float("nan")
    m = x.mean()
    s = pd.Series(x - m).groupby(clusters).sum().to_numpy()
    if len(s) < 2:
        return float("nan")
    var = (s ** 2).sum() / n ** 2 * len(s) / (len(s) - 1)
    return float(m / math.sqrt(var)) if var > 0 else float("nan")


def p_two_sided(t: float) -> float:
    if not np.isfinite(t):
        return float("nan")
    return float(math.erfc(abs(t) / math.sqrt(2)))


def summarize(tr: pd.DataFrame, days: list[str]) -> dict:
    """tr: one row per trade with day, t0, qty, pnl ($ for the trade), bps."""
    n = len(tr)
    daily = tr.groupby("day").pnl.sum().reindex(days, fill_value=0.0)
    out = dict(trades=n, trades_day=n / len(days), mean_daily=float(daily.mean()),
               sd_daily=float(daily.std(ddof=1)) if len(days) > 1 else float("nan"),
               pos_days=int((daily > 0).sum()))
    if n:
        per_sh = tr.pnl.to_numpy() / tr.qty.to_numpy()
        cl = tr.day.astype(str) + "_" + (tr.t0 // (3600 * NS)).astype(str)
        out.update(per_share=float(tr.pnl.sum() / tr.qty.sum()), bps=float(tr.bps.mean()),
                   win=float((tr.pnl > 0).mean()), t=cluster_t(per_sh, cl.to_numpy()))
        out["p"] = p_two_sided(out["t"])
    return out


def select(per_day: pd.DataFrame, days: list[str], key: str = "pnl") -> str | None:
    """Declared rule: highest mean daily net P&L over `days`, >= MIN_TRADES_PER_DAY
    trades/day on average. per_day: rows (cfg, day, pnl, trades)."""
    day = per_day.day.astype(str).str.zfill(8)  # MMDDYYYY read back from CSV as an int
    g = per_day[day.isin(days)].groupby("cfg").agg(pnl=(key, "sum"), n=("trades", "sum"))
    g["pnl"] /= len(days)
    g = g[g.n / len(days) >= MIN_TRADES_PER_DAY]
    return None if g.empty else str(g.pnl.idxmax())


def walk_forward(per_day: pd.DataFrame, days: list[str] = DEV_DAYS) -> pd.DataFrame:
    rows = []
    for i in range(1, len(days)):
        c = select(per_day, days[:i])
        r = per_day[(per_day.cfg == c) & (per_day.day == days[i])]
        rows.append(dict(scheme="wf", test_day=days[i], cfg=c,
                         pnl=float(r.pnl.sum()) if c else 0.0, trades=int(r.trades.sum()) if c else 0))
    for d in days:
        c = select(per_day, [x for x in days if x != d])
        r = per_day[(per_day.cfg == c) & (per_day.day == d)]
        rows.append(dict(scheme="lodo", test_day=d, cfg=c,
                         pnl=float(r.pnl.sum()) if c else 0.0, trades=int(r.trades.sum()) if c else 0))
    return pd.DataFrame(rows)

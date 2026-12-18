"""Stage 4: taker backtests on walk-forward predictions and event-time QI triggers.

    python strategy.py            # all configs on every wf test day -> results/taker/

Execution model (shared by every rule, and by eval_frozen.py):
  * Entry: marketable IOC for S shares. Its limit is the worst price needed to fill S
    against the book AT THE DECISION (the touch for S <= touch size). It executes
    against the book after the latency (L = 0: the decision book; 50 us / 1 ms: the
    extractor's probe snapshots; 100 ms: the next grid row), walking levels up to the
    limit. Shares not available at or inside the limit are not filled (partial or
    missed trades are reported).
  * Exit: market order for the filled quantity against the book at exit time + L,
    walking up to 5 (grid) / 3 (trigger) levels; anything deeper is charged one tick
    past the last visible level.
  * Fee $0.0030/share on both legs, no rebate. No fills at mid. One position per
    symbol at a time; a new entry needs the previous position closed.
  * Net bps per trade = signed P&L after fees / entry notional.

Rules:
  * MODEL: at each 100 ms grid row (09:40-15:55), cross when |forecast_h| >
    (1 + m) * (half-spread + fee) in bps, m in {0, 1, 2} (m = 1: forecast covers a full
    taker round trip at the current spread). Exit after h ("time") or at the first row
    whose forecast has the opposite sign, capped at 4h ("flip").
  * QI: event-time, spread = 1 tick and QI crosses +-theta upward (theta 0.6..0.9):
    buy the ask when the bid queue dominates, sell the bid when the ask queue does.
    Exit after h.
"""

from __future__ import annotations

import json
import sys
from pathlib import Path

import numpy as np
import pandas as pd

sys.path.insert(0, str(Path(__file__).resolve().parent))
from common import (DEV_DAYS, FEE, GRID_NS, HORIZONS, LATENCIES_US, NS, OUT,  # noqa: E402
                    RESULTS, T_LAST_ORIGIN, grid_path, trig_path)

LV = 5
TRIG_LV = 3
SECS = {"1s": 1, "5s": 5, "10s": 10, "30s": 30}


# ------------------------------------------------------------------ fills

def walk(px: np.ndarray, sz: np.ndarray, qty: int, buy: bool, limit: float | None):
    """Fill up to qty against one side (px ascending for asks, descending for bids).
    Returns (filled, notional in ticks*shares)."""
    left, notional = qty, 0.0
    last = None
    for p, s in zip(px, sz):
        if p < 0 or s <= 0:
            break
        if limit is not None and ((buy and p > limit) or (not buy and p < limit)):
            break
        take = min(left, int(s))
        notional += take * p
        left -= take
        last = p
        if left == 0:
            break
    if left and limit is None:  # deeper than the visible book: one tick past the last level
        ref = last if last is not None else (px[0] if px[0] >= 0 else np.nan)
        notional += left * (ref + (1 if buy else -1))
        left = 0
    return qty - left, notional


def limit_for(px: np.ndarray, sz: np.ndarray, qty: int):
    """Worst price needed to fill qty against the decision book. If the visible depth is
    short, the deepest visible level (the IOC then fills partially). None if empty."""
    left, last = qty, None
    for p, s in zip(px, sz):
        if p < 0 or s <= 0:
            break
        left -= int(s)
        last = p
        if left <= 0:
            break
    return last


def trade_pnl(d: int, q: int, entry_notional: float, exit_notional: float):
    """$ P&L after fees and entry notional in $, prices in cents."""
    pnl = d * (exit_notional - entry_notional) / 100.0 - 2 * FEE * q
    return pnl, entry_notional / 100.0


# ------------------------------------------------------------------ grid books

class GridBooks:
    """Per-symbol book arrays on the full 100 ms grid, by latency."""

    def __init__(self, day: str):
        g = pd.read_parquet(grid_path(day))
        self.sym = {}
        for s, gs in g.groupby("symbol", observed=True):
            gs = gs.sort_values("ts_ns")
            arr = lambda pre: {k: gs[[f"{pre}{k}{i}" for i in range(1, LV + 1)]]  # noqa: E731
                               .to_numpy(np.float64) for k in ("bpx", "bsz", "apx", "asz")}
            books = {0: arr("")}
            for us in (50, 1000):
                books[us] = arr(f"p{us}_")
            nxt = {k: np.vstack([v[1:], v[-1:]]) for k, v in books[0].items()}
            books[100000] = nxt
            ts = gs.ts_ns.to_numpy()
            self.sym[str(s)] = dict(ts=ts, books=books)


def side_arrays(book: dict, i: int, buy: bool):
    return (book["apx"][i], book["asz"][i]) if buy else (book["bpx"][i], book["bsz"][i])


def run_model_rule(gb: GridBooks, pred: pd.DataFrame, feat: pd.DataFrame, col: str, h: str,
                   m: float, exit_rule: str, lat: int, size: int = 100) -> list[dict]:
    """Model-threshold taker on the grid. pred/feat: rows with ts_ns, symbol, col /
    spread_bps, tick_bps. Returns one dict per attempted trade."""
    k = HORIZONS[h]
    trades = []
    df = pred[["ts_ns", "symbol", col]].merge(feat, on=["ts_ns", "symbol"], how="inner")
    for s, d in df.groupby("symbol", observed=True):
        G = gb.sym[str(s)]
        ts0 = G["ts"][0]
        n = len(G["ts"])
        p_full = np.zeros(n)
        idx = ((d.ts_ns.to_numpy() - ts0) // GRID_NS).astype(int)
        p_full[idx] = d[col].to_numpy()
        thr = np.full(n, np.inf)
        cost = d.spread_bps.to_numpy() / 2 + FEE * 100 * d.tick_bps.to_numpy()
        thr[idx] = (1 + m) * cost
        ok = np.zeros(n, bool)
        ok[idx] = d.ts_ns.to_numpy() <= T_LAST_ORIGIN
        cand = np.flatnonzero(ok & (np.abs(p_full) > thr))
        free_from = 0
        dec, lat_b = G["books"][0], G["books"][lat]
        for i in cand:
            if i < free_from:
                continue
            dirn = 1 if p_full[i] > 0 else -1
            buy = dirn > 0
            px, sz = side_arrays(dec, i, buy)
            lim = limit_for(px, sz, size)
            if lim is None:
                continue
            epx, esz = side_arrays(lat_b, i, buy)
            q, en = walk(epx, esz, size, buy, lim)
            if q == 0:
                trades.append(dict(symbol=str(s), ts=int(G["ts"][i]), dir=dirn, q=0))
                free_from = i + 1
                continue
            if exit_rule == "time":
                j = min(i + k, n - 1)
            else:
                cap = min(i + 4 * k, n - 1)
                seg = p_full[i + 1:cap + 1] * dirn
                flip = np.flatnonzero(seg < 0)
                j = i + 1 + flip[0] if len(flip) else cap
            xpx, xsz = side_arrays(lat_b, j, not buy)
            _, ex = walk(xpx, xsz, q, not buy, None)
            pnl, notional = trade_pnl(dirn, q, en, ex)
            mid_i = (dec["bpx"][i, 0] + dec["apx"][i, 0]) / 2
            mid_j = (dec["bpx"][j, 0] + dec["apx"][j, 0]) / 2
            trades.append(dict(symbol=str(s), ts=int(G["ts"][i]), dir=dirn, q=q, pnl=pnl,
                               notional=notional, bps=pnl / notional * 1e4,
                               gross_mid_bps=dirn * (mid_j - mid_i) / mid_i * 1e4,
                               hold_s=(j - i) * GRID_NS / NS))
            free_from = j + 1
    return trades


# ------------------------------------------------------------------ event-time QI rule

def load_triggers(day: str) -> pd.DataFrame:
    t = pd.read_parquet(trig_path(day))
    t["symbol"] = t["symbol"].astype(str)
    return t.sort_values(["symbol", "ts_ns"]).reset_index(drop=True)


def trig_side(t: pd.DataFrame, pre: str, buy: bool):
    pxk, szk = ("apx", "asz") if buy else ("bpx", "bsz")
    return (t[[f"{pre}{pxk}{i}" for i in range(1, TRIG_LV + 1)]].to_numpy(np.float64),
            t[[f"{pre}{szk}{i}" for i in range(1, TRIG_LV + 1)]].to_numpy(np.float64))


def run_qi_rule(trig: pd.DataFrame, theta: int, h: str, lat: int, size: int = 100,
                last_origin: int = T_LAST_ORIGIN) -> list[dict]:
    s, ps = trig.s.to_numpy(), trig.prev_s.to_numpy()
    fresh = (np.abs(s) >= theta) & ((np.sign(s) != np.sign(ps)) | (np.abs(ps) < theta))
    t = trig[fresh & (trig.ts_ns.to_numpy() <= last_origin)].reset_index(drop=True)
    trades = []
    hold_ns = SECS[h] * NS
    for sym, d in t.groupby("symbol"):
        d = d.reset_index(drop=True)
        sgn = np.sign(d.s.to_numpy())
        books = {}
        for buy in (True, False):
            books[("dec", buy)] = trig_side(d, "now_", buy)
            books[("ent", buy)] = trig_side(d, f"t{lat}_", buy)
            books[("ext", buy)] = trig_side(d, f"t{SECS[h] * 1_000_000}_", buy)
        ts = d.ts_ns.to_numpy()
        free_from = -1
        for i in range(len(d)):
            if ts[i] <= free_from:
                continue
            dirn = int(sgn[i])
            buy = dirn > 0
            px, sz = books[("dec", buy)][0][i], books[("dec", buy)][1][i]
            lim = limit_for(px, sz, size)
            if lim is None:
                continue
            q, en = walk(books[("ent", buy)][0][i], books[("ent", buy)][1][i], size, buy, lim)
            if q == 0:
                trades.append(dict(symbol=sym, ts=int(ts[i]), dir=dirn, q=0))
                continue
            _, ex = walk(books[("ext", not buy)][0][i], books[("ext", not buy)][1][i], q,
                         not buy, None)
            pnl, notional = trade_pnl(dirn, q, en, ex)
            bp, ap = d.now_bpx1.iloc[i], d.now_apx1.iloc[i]
            mid0 = (bp + ap) / 2
            xb, xa = d[f"t{SECS[h] * 1_000_000}_bpx1"].iloc[i], d[f"t{SECS[h] * 1_000_000}_apx1"].iloc[i]
            trades.append(dict(symbol=sym, ts=int(ts[i]), dir=dirn, q=q, pnl=pnl,
                               notional=notional, bps=pnl / notional * 1e4,
                               gross_mid_bps=dirn * ((xb + xa) / 2 - mid0) / mid0 * 1e4,
                               hold_s=SECS[h]))
            free_from = ts[i] + hold_ns
    return trades


# ------------------------------------------------------------------ summaries

def summarize(trades: list[dict], day: str, cfg: dict) -> dict:
    tr = pd.DataFrame(trades)
    if tr.empty:
        return {**cfg, "day": day, "n": 0, "missed": 0, "pnl": 0.0, "bps": np.nan,
                "gross_mid_bps": np.nan, "shares": 0, "win": np.nan}
    f = tr[tr.q > 0]
    return {**cfg, "day": day, "n": len(f), "missed": int((tr.q == 0).sum()),
            "pnl": float(f.pnl.sum()) if len(f) else 0.0,
            "bps": float(f.bps.mean()) if len(f) else np.nan,
            "bps_sd": float(f.bps.std()) if len(f) > 1 else np.nan,
            "gross_mid_bps": float(f.gross_mid_bps.mean()) if len(f) else np.nan,
            "shares": int(2 * f.q.sum()) if len(f) else 0,
            "win": float((f.pnl > 0).mean()) if len(f) else np.nan}


def model_configs():
    for col in ("ridge_QI", "ridge_ALL", "lgbm_STATE", "lgbm_ALL"):
        for h in HORIZONS:
            for m in (0.0, 1.0, 2.0):
                for ex in ("time", "flip"):
                    for lat in LATENCIES_US:
                        yield dict(rule="MODEL", model=col, h=h, m=m, exit=ex, lat_us=lat)


def qi_configs():
    for theta in (6, 7, 8, 9):
        for h in HORIZONS:
            for lat in LATENCIES_US:
                yield dict(rule="QI", theta=theta, h=h, lat_us=lat)


def run_config(cfg: dict, gb: GridBooks | None, pred, feat, trig, size: int = 100):
    if cfg["rule"] == "MODEL":
        return run_model_rule(gb, pred, feat, f"p_{cfg['model']}_{cfg['h']}", cfg["h"],
                              cfg["m"], cfg["exit"], cfg["lat_us"], size)
    return run_qi_rule(trig, cfg["theta"], cfg["h"], cfg["lat_us"], size)


def feat_cols(day: str) -> pd.DataFrame:
    from common import feat_path
    f = pd.read_parquet(feat_path(day), columns=["ts_ns", "symbol", "spread_bps", "tick_bps"])
    f["symbol"] = f["symbol"].astype(str)
    return f


def main() -> None:
    RESULTS.mkdir(parents=True, exist_ok=True)
    days = [d for d in DEV_DAYS if (OUT / f"preds_wf_{d}.parquet").exists()]
    rows, all_trades = [], []
    for day in days:
        gb = GridBooks(day)
        pred = pd.read_parquet(OUT / f"preds_wf_{day}.parquet")
        pred["symbol"] = pred["symbol"].astype(str)
        feat = feat_cols(day)
        trig = load_triggers(day)
        for cfg in list(model_configs()) + list(qi_configs()):
            if cfg["rule"] == "MODEL" and f"p_{cfg['model']}_{cfg['h']}" not in pred:
                continue
            tr = run_config(cfg, gb, pred, feat, trig)
            rows.append(summarize(tr, day, cfg))
            key = json.dumps(cfg, sort_keys=True)
            all_trades += [{**t, "cfg": key, "day": day} for t in tr if t["q"] > 0]
        print(f"{day}: {len(rows)} config-days so far", flush=True)
    pd.DataFrame(rows).to_csv(RESULTS / "strategy_days.csv", index=False)
    pd.DataFrame(all_trades).to_parquet(OUT / "strategy_trades.parquet", index=False)


if __name__ == "__main__":
    main()

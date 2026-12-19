"""H3: stale small-venue quotes after the Nasdaq book moves.

    python h3.py            # descriptive tables + strategy grid + walk-forward / LODO

Each stale record (tools/mv_study.cpp, itch/mv_study.hpp): Nasdaq's best ask rose from
A0 (or best bid fell from B0) at t0, and a small venue (BX or PSX) still displayed orders
at or better than the old price. The strategy sends one IOC for `clip` shares at t0,
limit = the old price, to that venue; it lands at t0 + L and fills only against what the
venue displays then (stale shares already executed by someone else or cancelled are
gone). Mark-out: combined (Nasdaq + BX + PSX) mid at t0 + h, net of the venue's taker
fee. Round trip (reported alongside): exit at t0 + h by crossing the combined touch on
the cheapest venue displaying there. Entries do not overlap per symbol within a config.

Configs: venue {BX, PSX} x trigger {all, exec: Nasdaq's old level lost shares to an
execution in the batch} x universe {all ten, one-tick six} x horizon {100 ms, 1 s, 10 s}
= 24 at each latency (0 / 50 us / 1 ms; primary 50 us), fees at the base tier
(sensitivity: best tier, and a BX/PSX fee sweep).
"""

from __future__ import annotations

import itertools
import json
import sys
from pathlib import Path

import numpy as np
import pandas as pd

sys.path.insert(0, str(Path(__file__).resolve().parent))
from mvcommon import DEV_DAYS, ONE_TICK, RESULTS, VENUES, fees, path  # noqa: E402
from mvstrat import (LAT_LABEL, MARK_LABEL, MARK_NS, PRIMARY_LAT, combined_touch,  # noqa: E402
                     exit_fee, fee_vec, nonoverlap, summarize, walk_forward)

CONFIGS = [dict(venue=v, trig=t, univ=u, h=h) for v, t, u, h in
           itertools.product([1, 2], ["all", "exec"], ["all", "onetick"], [0, 1, 2])]


def cfg_name(c: dict) -> str:
    return f"{VENUES[c['venue']]}_{c['trig']}_{c['univ']}_{MARK_LABEL[c['h']]}"


def load(day: str, kind: str = "stale") -> pd.DataFrame:
    df = pd.read_parquet(path(kind, day))
    df["symbol"] = df["symbol"].astype(str)
    df["day"] = day
    return df.sort_values("t0", kind="stable").reset_index(drop=True)


def trades(df: pd.DataFrame, day: str, c: dict, lat: int, tier: str = "base",
           fee_override: float | None = None, roundtrip: bool = False,
           drop_contested_ns: int | None = None, names: list[str] = VENUES) -> pd.DataFrame:
    """Trades of config c at latency index lat. `names`: venue name per extract index
    (the H4 extract has BX at index 0 and Nasdaq at index 1)."""
    m = df.venue.to_numpy() == c["venue"]
    if c["trig"] == "exec":
        m &= df.by_exec.to_numpy() == 1
    if c["univ"] == "onetick":
        m &= df.symbol.isin(ONE_TICK).to_numpy()
    m &= df[f"fill{lat}"].to_numpy() > 0
    if drop_contested_ns is not None:  # others executed stale shares just after we landed
        fe = df.first_exec_ns.to_numpy()
        L = [0, 50_000, 1_000_000][lat]
        m &= ~((fe > L) & (fe <= L + drop_contested_ns))
    d = df[m]
    if d.empty:
        return pd.DataFrame(columns=["day", "t0", "qty", "pnl", "bps", "symbol"])
    keep = nonoverlap(d.t0.to_numpy(), d.symbol.to_numpy(), MARK_NS[c["h"]])
    d = d[keep]
    j = c["h"]
    qty = d[f"fill{lat}"].to_numpy(np.float64)
    px = d[f"notional{lat}"].to_numpy(np.float64) / qty  # ticks
    dir_ = d.dir.to_numpy(np.float64)
    fee = (np.full(len(d), fee_override) if fee_override is not None
           else fee_vec(names[c["venue"]], day, d.symbol, tier))
    cb, ca = combined_touch(d, j)
    if roundtrip:
        exit_px = np.where(dir_ > 0, cb, ca)
        per_sh = dir_ * (exit_px - px) / 100.0 - fee - exit_fee(d, j, dir_, day, tier, names)
    else:
        mid = (cb + ca) / 2.0
        per_sh = dir_ * (mid - px) / 100.0 - fee
    per_sh = np.nan_to_num(per_sh)  # a side empty at the mark: flat (rare)
    return pd.DataFrame(dict(day=day, t0=d.t0.to_numpy(), qty=qty, pnl=per_sh * qty,
                             bps=per_sh / (px / 100.0) * 1e4, symbol=d.symbol.to_numpy(),
                             gross=dir_ * ((cb + ca) / 2.0 - px) / 100.0))


def describe(data: dict[str, pd.DataFrame]) -> pd.DataFrame:
    rows = []
    for day, df in data.items():
        for v in (1, 2):
            for by in ("all", "exec", "cancel"):
                d = df[df.venue == v]
                if by == "exec":
                    d = d[d.by_exec == 1]
                elif by == "cancel":
                    d = d[d.by_exec == 0]
                if d.empty:
                    continue
                w = d.window_ns.to_numpy() / 1e3
                s0 = d.stale0.sum()
                r = dict(day=day, venue=VENUES[v], trigger=by, n=len(d),
                         at_old_px=float((d.v_best == d.old_px).mean()),
                         stale0_med=float(d.stale0.median()), stale0_mean=float(d.stale0.mean()),
                         **{f"win_p{q}_us": float(np.percentile(w, q)) for q in (10, 25, 50, 75, 90)},
                         end_gone=float((d.end_reason == 1).mean()), end_revert=float((d.end_reason == 2).mean()),
                         end_cap=float((d.end_reason == 3).mean()),
                         frac_exec_others=float(d.exec_others.sum() / s0), frac_cancelled=float(d.cancelled.sum() / s0),
                         first_exec_any=float((d.first_exec_ns >= 0).mean()))
                for i, lab in enumerate(LAT_LABEL):
                    r[f"taken_by_others_{lab}"] = float(d[f"taken{i}"].sum() / s0)
                    r[f"cancelled_{lab}"] = float(d[f"canc{i}"].sum() / s0)
                    r[f"any_taken_{lab}"] = float((d[f"taken{i}"] > 0).mean())
                    r[f"fillable_{lab}"] = float((d[f"fill{i}"] > 0).mean())
                    r[f"fill_mean_{lab}"] = float(d[f"fill{i}"].mean())
                rows.append(r)
    return pd.DataFrame(rows)


def grid(data: dict[str, pd.DataFrame], tier: str = "base", roundtrip: bool = False) -> pd.DataFrame:
    rows = []
    for c in CONFIGS:
        for lat in range(3):
            for day, df in data.items():
                t = trades(df, day, c, lat, tier, roundtrip=roundtrip)
                rows.append(dict(cfg=cfg_name(c), lat=LAT_LABEL[lat], day=day, trades=len(t),
                                 pnl=float(t.pnl.sum()), shares=float(t.qty.sum()) if len(t) else 0.0,
                                 gross=float((t.gross * t.qty).sum()) if len(t) else 0.0))
    return pd.DataFrame(rows)


def main() -> None:
    RESULTS.mkdir(parents=True, exist_ok=True)
    data = {d: load(d) for d in DEV_DAYS}
    describe(data).to_csv(RESULTS / "h3_describe.csv", index=False)
    out = {}
    for tier in ("base", "best"):
        for rt in (False, True):
            g = grid(data, tier, rt)
            tag = f"{tier}_{'roundtrip' if rt else 'markout'}"
            g.to_csv(RESULTS / f"h3_grid_{tag}.csv", index=False)
            for lat in LAT_LABEL:
                wf = walk_forward(g[g.lat == lat])
                wf.to_csv(RESULTS / f"h3_select_{tag}_{lat}.csv", index=False)
                out[f"{tag}_{lat}"] = wf
    # per-config pooled stats at the primary latency, base fees, mark-out (for the haircut)
    lat = PRIMARY_LAT
    rows = []
    for c in CONFIGS:
        t = pd.concat([trades(data[d], d, c, lat) for d in DEV_DAYS], ignore_index=True)
        rows.append(dict(cfg=cfg_name(c), **summarize(t, DEV_DAYS),
                         gross_per_share=float((t.gross * t.qty).sum() / t.qty.sum()) if len(t) else np.nan))
    pd.DataFrame(rows).to_csv(RESULTS / "h3_configs_primary.csv", index=False)
    print(json.dumps({k: v.to_dict("records") for k, v in out.items() if "markout" in k}, indent=1)[:4000])


if __name__ == "__main__":
    main()

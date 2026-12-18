"""Stage 5: tables and figures from the model and strategy runs.

    python report.py     # -> results/taker/report.md, research/figures/taker_*.png
"""

from __future__ import annotations

import json
import sys
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402
import pandas as pd  # noqa: E402
from scipy import stats  # noqa: E402

sys.path.insert(0, str(Path(__file__).resolve().parent))
from common import ETFS, OUT, RESULTS  # noqa: E402
from freeze import PRIMARY_LAT_US, config_table  # noqa: E402

FIG = Path(__file__).resolve().parent.parent / "figures"
HS = ["1s", "5s", "10s", "30s"]
ORDER = [("ridge", "QI"), ("ridge", "BOOK"), ("ridge", "OFI"), ("ridge", "FLOW"),
         ("ridge", "TRADE"), ("ridge", "STATE"), ("ridge", "ALL"), ("lgbm", "BOOK"),
         ("lgbm", "STATE"), ("lgbm", "ALL")]


def mean_se(x: pd.Series) -> str:
    x = x.dropna()
    if len(x) < 2:
        return f"{x.mean():.2f}" if len(x) else ""
    return f"{x.mean():.2f} ± {x.std(ddof=1) / np.sqrt(len(x)):.2f}"


def model_tables(r: pd.DataFrame, scheme: str) -> list[str]:
    out = [f"\n## Prediction, {scheme} ({r.test_day.nunique()} test days)\n"]
    p = r[r.symbol == "POOLED"]
    for metric, scale, name in (("r2", 100, "pooled OOS R² (%)"), ("ic", 1, "pooled IC"),
                                ("hit", 100, "pooled hit rate (%)")):
        out.append(f"\n### {name}, mean ± se across test days\n")
        out.append("| model | set | " + " | ".join(HS) + " |")
        out.append("|---|---|" + "---|" * len(HS))
        for mdl, fs in ORDER:
            q = p[(p.model == mdl) & (p.fset == fs)]
            if q.empty:
                continue
            cells = [mean_se(q[q.h == h][metric] * scale) for h in HS]
            out.append(f"| {mdl} | {fs} | " + " | ".join(cells) + " |")
    s = r[r.symbol != "POOLED"]
    out.append("\n### per-symbol OOS R² (%), mean across test days\n")
    for h in ("1s", "10s"):
        t = (s[s.h == h].pivot_table(index="symbol", columns=["model", "fset"], values="r2")
             * 100)
        cols = [c for c in [("ridge", "QI"), ("ridge", "STATE"), ("ridge", "ALL"),
                            ("lgbm", "STATE"), ("lgbm", "ALL")] if c in t.columns]
        t = t[cols]
        out.append(f"\nh = {h}\n")
        out.append("| symbol | " + " | ".join(f"{m} {f}" for m, f in cols) + " |")
        out.append("|---|" + "---|" * len(cols))
        for sym, row in t.iterrows():
            out.append(f"| {sym} | " + " | ".join(f"{v:.2f}" for v in row) + " |")
    # nonlinearity and cross-asset increments, day by day (pooled)
    out.append("\n### increments (pooled R², percentage points, per test day)\n")
    piv = p.pivot_table(index=["test_day", "h"], columns=["model", "fset"], values="r2") * 100
    pairs = {"lgbm ALL − ridge ALL": (("lgbm", "ALL"), ("ridge", "ALL")),
             "lgbm STATE − ridge STATE": (("lgbm", "STATE"), ("ridge", "STATE")),
             "lgbm BOOK − ridge BOOK": (("lgbm", "BOOK"), ("ridge", "BOOK")),
             "ridge ALL − ridge STATE (cross)": (("ridge", "ALL"), ("ridge", "STATE")),
             "lgbm ALL − lgbm STATE (cross)": (("lgbm", "ALL"), ("lgbm", "STATE"))}
    inc = pd.DataFrame({k: piv[a] - piv[b] for k, (a, b) in pairs.items()
                        if a in piv.columns and b in piv.columns})
    out.append("| h | " + " | ".join(inc.columns) + " |")
    out.append("|---|" + "---|" * len(inc.columns))
    for h in HS:
        q = inc.xs(h, level="h")
        out.append(f"| {h} | " + " | ".join(mean_se(q[c]) for c in inc.columns) + " |")
    # cross-asset by symbol class
    cl = s.assign(cls=np.where(s.symbol.isin(ETFS), "ETF", "component"))
    pv = cl.pivot_table(index=["test_day", "h", "cls", "symbol"], columns=["model", "fset"],
                        values="r2") * 100
    if ("lgbm", "STATE") not in pv.columns:
        return out
    d = (pv[("lgbm", "ALL")] - pv[("lgbm", "STATE")]).groupby(level=["h", "cls"]).mean()
    d2 = (pv[("ridge", "ALL")] - pv[("ridge", "STATE")]).groupby(level=["h", "cls"]).mean()
    out.append("\ncross-asset increment by class (mean over days and symbols, pp of R²):\n")
    out.append("| h | class | ridge | lgbm |")
    out.append("|---|---|---|---|")
    for (h, c), v in d.items():
        out.append(f"| {h} | {c} | {d2[(h, c)]:.2f} | {v:.2f} |")
    return out


def edge_vs_cost() -> list[str]:
    """Realised move in the forecast direction for the most extreme forecasts, against
    the cost of a taker round trip at the decision-time spread (spread + 2 fees)."""
    from common import DEV_DAYS, FEE, feat_path
    out = ["\n### edge vs cost: walk-forward forecasts, pooled over test days\n",
           "Rows with the largest |forecast| per (day, symbol); realised = sign(forecast) x "
           "mid move over h (bps); cost = spread + 2 x fee (bps), both averaged over the "
           "selected rows.\n",
           "| model | h | top | realised bps | cost bps | realised / cost |",
           "|---|---|---|---|---|---|"]
    parts = []
    for d in DEV_DAYS:
        f = OUT / f"preds_wf_{d}.parquet"
        if not f.exists():
            continue
        p = pd.read_parquet(f)
        p["symbol"] = p.symbol.astype(str)
        ft = pd.read_parquet(feat_path(d), columns=["ts_ns", "symbol", "spread_bps", "tick_bps",
                                                    *[f"y_{h}" for h in HS]])
        ft["symbol"] = ft.symbol.astype(str)
        parts.append(p.merge(ft, on=["ts_ns", "symbol"]).assign(day=d))
    if not parts:
        return []
    df = pd.concat(parts, ignore_index=True)
    df["cost"] = df.spread_bps + 2 * FEE * 100 * df.tick_bps
    for col in [c for c in df.columns if c.startswith("p_")]:
        model, h = col[2:].rsplit("_", 1)
        q = df[np.isfinite(df[f"y_{h}"])]
        for top in (0.01, 0.001):
            sel = q[q.groupby(["day", "symbol"])[col].transform(
                lambda v: v.abs() >= v.abs().quantile(1 - top))]
            real = (np.sign(sel[col]) * sel[f"y_{h}"]).mean()
            cost = sel.cost.mean()
            out.append(f"| {model} | {h} | {top:.1%} | {real:.2f} | {cost:.2f} | {real / cost:.2f} |")
    return out


def dsr(sr: float, sr_trials: np.ndarray, n_obs: int, skew: float, kurt: float) -> float:
    """Deflated Sharpe ratio (Bailey & Lopez de Prado 2014), per-observation SRs."""
    n = len(sr_trials)
    v = np.nanvar(sr_trials, ddof=1)
    g = 0.5772156649
    sr0 = np.sqrt(v) * ((1 - g) * stats.norm.ppf(1 - 1 / n) + g * stats.norm.ppf(1 - 1 / (n * np.e)))
    den = np.sqrt(max(1 - skew * sr + (kurt - 1) / 4 * sr * sr, 1e-12))
    return float(stats.norm.cdf((sr - sr0) * np.sqrt(n_obs - 1) / den))


def strategy_tables() -> list[str]:
    sd = pd.read_csv(RESULTS / "strategy_days.csv")
    t = config_table(sd)
    trades = pd.read_parquet(OUT / "strategy_trades.parquet")
    out = [f"\n## Strategies (walk-forward test days: {sd.day.nunique()})\n"]
    prim = t[t.lat_us == PRIMARY_LAT_US].copy()
    n_trials = len(prim)
    out.append(f"configs at the primary latency ({PRIMARY_LAT_US} us): {n_trials}; "
               f"with latency sensitivity: {len(t)}\n")
    out.append(f"configs with positive mean daily P&L at {PRIMARY_LAT_US} us: "
               f"{int((prim.mean_daily_pnl > 0).sum())}; at 0 us: "
               f"{int((t[t.lat_us == 0].mean_daily_pnl > 0).sum())}\n")
    show = ["rule", "model", "h", "m", "exit", "theta", "trades", "mean_trades", "bps",
            "mean_daily_pnl", "sharpe_ann"]
    out.append("\n### top 12 configs at the primary latency by mean daily P&L (100 sh)\n")
    top = prim[prim.mean_trades >= 1].sort_values("mean_daily_pnl", ascending=False).head(12)
    out.append(top[show].to_markdown(index=False, floatfmt=".2f"))
    out.append("\n### best config per rule family and horizon at the primary latency\n")
    fam = prim[prim.mean_trades >= 1].copy()
    fam["family"] = np.where(fam.rule == "QI", "QI", fam.model + "/" + fam.exit)
    b = fam.sort_values("mean_daily_pnl", ascending=False).groupby(["family", "h"]).head(1)
    out.append(b.sort_values(["family", "h"])[show].to_markdown(index=False, floatfmt=".2f"))
    # latency sensitivity: per family, trade-weighted bps at each latency (best m)
    out.append("\n### latency sensitivity (net bps/trade, trade-weighted, all configs of a rule)\n")
    t2 = t.copy()
    t2["family"] = np.where(t2.rule == "QI", "QI", t2.model)
    lat = t2.groupby(["family", "lat_us"]).apply(
        lambda d: pd.Series({"trades": d.trades.sum(),
                             "bps": np.average(d.bps, weights=np.maximum(d.trades, 1e-9)),
                             "gross_mid": np.nan})).reset_index()
    out.append(lat.pivot(index="family", columns="lat_us", values="bps").to_markdown(floatfmt=".2f"))
    # significance for the selected (frozen) config
    fz_path = Path(__file__).resolve().parent.parent / "frozen_taker.json"
    if fz_path.exists():
        cfg = json.loads(fz_path.read_text())["config"]
        key = json.dumps({**cfg, "lat_us": PRIMARY_LAT_US}, sort_keys=True)
        tr = trades[trades.cfg == key]
        if len(tr) > 2:
            x = tr.bps.to_numpy()
            cl = tr.day.astype(str) + "_" + (tr.ts // (3600 * 10**9)).astype(str)
            cm = tr.assign(cl=cl).groupby("cl").bps.agg(["sum", "count"])
            # cluster-robust se of the mean (clusters: day x clock hour)
            resid = tr.assign(cl=cl, e=x - x.mean()).groupby("cl").e.sum().to_numpy()
            se = np.sqrt(np.sum(resid ** 2)) / len(x)
            tstat = x.mean() / se
            p_one = 1 - stats.norm.cdf(tstat)
            # per-trade SR of every config at the primary latency
            srs = []
            for k, g in trades.groupby("cfg"):
                if json.loads(k)["lat_us"] == PRIMARY_LAT_US and len(g) > 2:
                    srs.append(g.bps.mean() / g.bps.std())
            sr = x.mean() / x.std()
            d = dsr(sr, np.array(srs), len(x), stats.skew(x), stats.kurtosis(x, fisher=False))
            out.append("\n### frozen candidate: significance\n")
            out.append(f"config {key}: {len(x)} trades in {len(cm)} day-hour clusters, "
                       f"mean {x.mean():.3f} bps (cluster se {se:.3f}, t {tstat:.2f}), "
                       f"one-sided p {p_one:.3g}, Bonferroni x{n_trials}: "
                       f"{min(1.0, p_one * n_trials):.3g}; per-trade SR {sr:.4f}, "
                       f"deflated Sharpe {d:.3f} over {len(srs)} trials.\n")
    return out


def figures(r: pd.DataFrame) -> None:
    FIG.mkdir(exist_ok=True)
    p = r[r.symbol == "POOLED"]
    fig, ax = plt.subplots(figsize=(9, 4.2))
    labels = [f"{m} {f}" for m, f in ORDER]
    x = np.arange(len(ORDER))
    for i, h in enumerate(HS):
        mu, se = [], []
        for m, f in ORDER:
            q = p[(p.model == m) & (p.fset == f) & (p.h == h)].r2 * 100
            mu.append(q.mean())
            se.append(q.std(ddof=1) / np.sqrt(len(q)) if len(q) > 1 else 0)
        ax.errorbar(x + (i - 1.5) * 0.18, mu, yerr=se, fmt="o", ms=4, capsize=2, label=h)
    ax.axhline(0, color="k", lw=0.6)
    ax.set_xticks(x, labels, rotation=35, ha="right", fontsize=8)
    ax.set_ylabel("pooled OOS R² (%), walk-forward")
    ax.set_ylim(max(ax.get_ylim()[0], -15), None)
    ax.legend(title="horizon", fontsize=8)
    ax.set_title("Walk-forward OOS R² by feature set (mean ± se over test days)")
    fig.tight_layout()
    fig.savefig(FIG / "taker_fig1_oos_r2.png", dpi=130)
    plt.close(fig)

    sd = pd.read_csv(RESULTS / "strategy_days.csv")
    sd["family"] = np.where(sd.rule == "QI", "QI event-time", sd.model)
    sd = sd[sd.n > 0]
    fig, ax = plt.subplots(figsize=(7, 4))
    for i, (fam, g) in enumerate(sd.groupby("family")):
        agg = g.groupby("lat_us").apply(lambda d: pd.Series({
            "net": np.average(d.bps, weights=d.n), "gross": np.average(d.gross_mid_bps, weights=d.n)}))
        x = [str(v) for v in agg.index]
        ax.plot(x, agg.net, "o-", color=f"C{i}", label=f"{fam} net")
        ax.plot(x, agg.gross, "o--", color=f"C{i}", alpha=0.5)
    ax.axhline(0, color="k", lw=0.6)
    ax.set_xlabel("latency (us)")
    ax.set_ylabel("bps per trade (trade-weighted, all configs)")
    ax.set_title("Taker rules: net (solid) vs gross mid-to-mid (dashed), walk-forward days")
    ax.legend(fontsize=7)
    fig.tight_layout()
    fig.savefig(FIG / "taker_fig2_pnl_vs_latency.png", dpi=130)
    plt.close(fig)


def main() -> None:
    lines = ["# Taker-signal study: generated tables\n"]
    for scheme in ("wf", "lodo"):
        f = RESULTS / f"models_{scheme}.csv"
        if f.exists():
            r = pd.read_csv(f, dtype={"test_day": str})
            lines += model_tables(r, scheme)
            if scheme == "wf":
                figures(r)
    lines += edge_vs_cost()
    if (RESULTS / "strategy_days.csv").exists():
        lines += strategy_tables()
    (RESULTS / "report.md").write_text("\n".join(lines) + "\n")
    print("\n".join(lines))


if __name__ == "__main__":
    main()

"""Tables (results/mv/report.md) and figures (figures/mv_*.png) for MV_README.md.

    python report.py
"""

from __future__ import annotations

import sys
from pathlib import Path

import matplotlib
import numpy as np
import pandas as pd

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402

sys.path.insert(0, str(Path(__file__).resolve().parent))
import h3  # noqa: E402
from mvcommon import DEV_DAYS, RESULTS  # noqa: E402
from mvstrat import LAT_LABEL  # noqa: E402

FIG = Path(__file__).resolve().parents[1] / "figures"


def md(df: pd.DataFrame, floatfmt: str = ".4g") -> str:
    return df.to_markdown(index=False, floatfmt=floatfmt)


def h1_tables(out: list[str]) -> None:
    for scheme in ("wf", "lodo"):
        f = RESULTS / f"h1_{scheme}.csv"
        if not f.exists():
            continue
        d = pd.read_csv(f)
        d = d[d.symbol == "POOLED"]
        t = d.groupby(["label", "model", "fset", "h"]).r2.agg(["mean", "std", "count"]).reset_index()
        t["r2"] = (100 * t["mean"]).round(2).astype(str) + " ± " + \
                  (100 * t["std"] / np.sqrt(t["count"])).round(2).astype(str)
        p = t.pivot(index=["label", "model", "fset"], columns="h", values="r2")[["1s", "5s", "10s", "30s"]]
        out += [f"### H1 pooled OOS R² (%), {scheme}, mean ± se over test days", "", p.reset_index().to_markdown(index=False), ""]
        # paired differences per test day for the declared tests
        rows = []
        for tid, model, a, b in (("H1a", "ridge", "QI", "CQI"), ("H1a'", "ridge", "QI", "QI+CQI"),
                                 ("H1b", "ridge", "BOOK", "BOOK+C"), ("H1c", "lgbm", "STATE", "STATE+C")):
            for label in ("y", "yc"):
                for h in ("1s", "5s", "10s", "30s"):
                    x = d[(d.label == label) & (d.model == model) & (d.h == h)]
                    xa = x[x.fset == a].set_index("test_day").r2
                    xb = x[x.fset == b].set_index("test_day").r2
                    diff = (xb - xa).dropna() * 100
                    if diff.empty:
                        continue
                    se = diff.std(ddof=1) / np.sqrt(len(diff)) if len(diff) > 1 else np.nan
                    rows.append(dict(test=tid, label=label, h=h, base=f"{model} {a}", alt=f"{model} {b}",
                                     diff_pp=diff.mean(), se=se, t=diff.mean() / se if se else np.nan,
                                     days_better=int((diff > 0).sum()), days=len(diff)))
        out += [f"### H1 paired R² difference (pp), {scheme}", "", md(pd.DataFrame(rows), ".3f"), ""]


def strat_tables(out: list[str], pre: str) -> None:
    for tag in ("base_markout", "best_markout", "base_roundtrip"):
        f = RESULTS / f"{pre}_grid_{tag}.csv"
        if not f.exists():
            continue
        g = pd.read_csv(f)
        s = g.groupby(["cfg", "lat"]).agg(pnl=("pnl", "mean"), trades=("trades", "mean"),
                                          pos=("pnl", lambda x: int((x > 0).sum())),
                                          gross=("gross", "sum"), sh=("shares", "sum")).reset_index()
        s["gross_c_sh"] = 100 * s.gross / s.sh.replace(0, np.nan)
        p = s.pivot(index="cfg", columns="lat", values=["pnl", "pos"])
        p.columns = [f"{a}_{b}" for a, b in p.columns]
        p = p[[f"{m}_{l}" for l in LAT_LABEL for m in ("pnl", "pos")]].reset_index()
        p = p.sort_values("pnl_50us", ascending=False)
        out += [f"### {pre.upper()} {tag}: mean daily net $ (100-share clips) and positive days of 5", "",
                md(p, ".1f"), ""]
        if tag == "base_markout":
            gg = s.pivot(index="cfg", columns="lat", values="gross_c_sh")[LAT_LABEL].reset_index()
            out += [f"### {pre.upper()} gross mark-out, cents/share (before fees)", "", md(gg, ".3f"), ""]
        for lat in LAT_LABEL:
            w = pd.read_csv(RESULTS / f"{pre}_select_{tag}_{lat}.csv", dtype={"test_day": str})
            out.append(f"- {tag} {lat}: WF mean daily ${w[w.scheme == 'wf'].pnl.mean():.1f} "
                       f"({w[w.scheme == 'wf'].trades.mean():.0f} trades/day), LODO "
                       f"${w[w.scheme == 'lodo'].pnl.mean():.1f}; picks: {', '.join(sorted(w.cfg.dropna().unique()))}")
        out.append("")


def figures() -> None:
    FIG.mkdir(exist_ok=True)
    data = pd.concat([h3.load(d) for d in DEV_DAYS], ignore_index=True)
    fig, ax = plt.subplots(figsize=(7, 4))
    for (v, name) in ((1, "BX"), (2, "PSX")):
        for trig, ls in (("exec", "-"), ("cancel", "--")):
            d = data[(data.venue == v) & (data.by_exec == (1 if trig == "exec" else 0))]
            w = np.sort(d.window_ns.to_numpy() / 1e3)
            ax.plot(w, np.arange(1, len(w) + 1) / len(w), ls, label=f"{name}, Nasdaq level {'executed' if trig == 'exec' else 'cancelled'}")
    for x in (50, 1000):
        ax.axvline(x, color="grey", lw=0.6)
    ax.set_xscale("log")
    ax.set_xlim(0.5, 1e7)
    ax.set_xlabel("stale window (µs): until the stale orders are gone or Nasdaq returns")
    ax.set_ylabel("CDF")
    ax.legend(fontsize=8)
    ax.set_title("Small-venue quotes left at Nasdaq's old price (5 dev days)", fontsize=10)
    fig.tight_layout()
    fig.savefig(FIG / "mv_fig1_stale_windows.png", dpi=130)
    plt.close(fig)

    g = pd.read_csv(RESULTS / "h3_grid_base_markout.csv")
    s = g.groupby(["cfg", "lat"]).agg(gross=("gross", "sum"), sh=("shares", "sum")).reset_index()
    s["c"] = 100 * s.gross / s.sh
    fig, ax = plt.subplots(figsize=(7, 4))
    for cfg in ("BX_exec_onetick_100ms", "BX_exec_onetick_1s", "PSX_exec_onetick_100ms", "PSX_exec_onetick_10s"):
        y = s[s.cfg == cfg].set_index("lat").c.reindex(LAT_LABEL)
        ax.plot(range(3), y.to_numpy(), "o-", label=cfg)
    ax.axhline(0, color="k", lw=0.6)
    ax.axhline(-0.28, color="tab:blue", ls=":", lw=0.8)
    ax.axhline(0.30, color="tab:red", ls=":", lw=0.8)
    ax.text(2.02, 0.30, "PSX fee 0.30¢", fontsize=7, va="bottom")
    ax.text(2.02, -0.28, "BX best credit −0.28¢", fontsize=7, va="top")
    ax.set_xticks(range(3), LAT_LABEL)
    ax.set_xlabel("latency")
    ax.set_ylabel("gross mark-out, ¢/share (before fees)")
    ax.set_title("H3 edge before fees vs latency (exec trigger, one-tick names)", fontsize=10)
    ax.legend(fontsize=7)
    fig.tight_layout()
    fig.savefig(FIG / "mv_fig2_stale_markout_vs_latency.png", dpi=130)
    plt.close(fig)


def main() -> None:
    out = ["# Multi-venue study: generated tables", ""]
    if (RESULTS / "clock.txt").exists():
        out += ["## Clock check", "", "```", (RESULTS / "clock.txt").read_text().strip(), "```", ""]
    out += ["## H1", ""]
    h1_tables(out)
    for pre, title in (("h3", "H3 stale small-venue quotes"), ("h2", "H2 BX execution"),
                       ("h4", "H4 stale Nasdaq quotes after BX moves")):
        out += [f"## {title}", ""]
        f = RESULTS / f"{pre}_describe.csv"
        if f.exists():
            d = pd.read_csv(f)
            keys = [k for k in ("venue", "trigger", "src") if k in d]
            out += ["### descriptive (mean over days)", "",
                    md(d.groupby(keys).mean(numeric_only=True).reset_index(), ".3g"), ""]
        strat_tables(out, pre)
        f = RESULTS / f"{pre}_configs_primary.csv"
        if f.exists():
            out += ["### pooled per config at 50 µs, base fees, mark-out (5 days)", "",
                    md(pd.read_csv(f), ".4g"), ""]
    (RESULTS / "report.md").write_text("\n".join(out) + "\n")
    figures()
    print(f"written {RESULTS / 'report.md'}")


if __name__ == "__main__":
    main()

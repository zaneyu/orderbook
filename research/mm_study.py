"""Walk-forward / leave-one-day-out evaluation of the market-making grid.

Reads research/results/mm/grid_<day>.csv (tools/mm_backtest summaries, one row per
runner x symbol x day) and writes a markdown report plus figures.

A *candidate* is (spec name, symbol universe). Latency is an environment, not a choice:
selection is done separately at each latency. Two selection rules, both evaluated on
held-out NET P&L:
  net  - highest mean daily net P&L on the training days (the rule first written here)
  edge - highest mean daily edge = spread + rebate + adverse selection at 60 s, i.e. net
         P&L without the inventory drift beyond 60 s. Drift is zero-mean for a market
         maker without directional skill but dominates the variance of low-turnover
         candidates, so the net rule mostly selects on luck (see MM_README.md).

    research/.venv/bin/python research/mm_study.py [--primary-lat 50]
"""
import argparse
import glob
import math
import os
from statistics import NormalDist

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402
import pandas as pd  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
RES = os.environ.get("MM_RES", os.path.join(HERE, "results", "mm"))
FIG = os.path.join(HERE, "figures")
ONETICK = ["MSFT", "INTC", "AMD", "CSCO", "QQQ", "SPY"]
ALL = ["AAPL", "MSFT", "INTC", "AMD", "NVDA", "TSLA", "CSCO", "QQQ", "SPY", "FB"]
UNIVERSES = {"all": ALL, "onetick": ONETICK}
LOCKBOX = {"10302019", "01302020"}
FAMILY = {"naive": "F1 naive", "qi": "F2 QI filter", "mp": "F3 microprice+skew",
          "q": "F4 queue-aware", "tox": "F5 toxicity", "x": "F6/F7 extra"}


def family(name):
    return FAMILY.get(name.split("_")[0], "other")


def day_key(d):  # MMDDYYYY -> sortable
    return d[4:] + d[:4]


def load():
    files = sorted(glob.glob(os.path.join(RES, "grid_*.csv")))
    df = pd.concat([pd.read_csv(f, dtype={"day": str}) for f in files], ignore_index=True)
    assert not (set(df.day) & LOCKBOX), "lockbox day in the development results"
    df["sh"] = df.buy_sh + df.sell_sh
    df["edge"] = df.spread + df.rebate + df.as_60s
    return df


def daily(df, lat, col="net"):
    """Daily P&L per candidate (name, universe) at one latency -> DataFrame[cand x day]."""
    sub = df[df.lat_us == lat]
    out = {}
    for u, syms in UNIVERSES.items():
        p = sub[sub.symbol.isin(syms)].pivot_table(index="name", columns="day", values=col, aggfunc="sum")
        p.index = pd.MultiIndex.from_product([p.index, [u]], names=["name", "universe"])
        out[u] = p
    res = pd.concat(out.values())
    return res[sorted(res.columns, key=day_key)]


def stats(x):
    x = np.asarray(x, float)
    n = len(x)
    m = x.mean()
    sd = x.std(ddof=1) if n > 1 else float("nan")
    t = m / (sd / math.sqrt(n)) if n > 1 and sd > 0 else float("nan")
    return m, sd, (m / sd if sd > 0 else float("nan")), t


def t_pvalue(t, dof):
    """Two-sided p-value of a Student t statistic (series expansion via the incomplete beta)."""
    if not np.isfinite(t):
        return float("nan")
    x = dof / (dof + t * t)
    # regularized incomplete beta I_x(dof/2, 1/2) by continued fraction
    a, b = dof / 2.0, 0.5
    lbeta = math.lgamma(a) + math.lgamma(b) - math.lgamma(a + b)
    front = math.exp(a * math.log(x) + b * math.log(1 - x) - lbeta) / a
    f, c, d = 1.0, 1.0, 0.0
    for i in range(200):
        m = i // 2
        if i == 0:
            num = 1.0
        elif i % 2 == 0:
            num = m * (b - m) * x / ((a + 2 * m - 1) * (a + 2 * m))
        else:
            num = -(a + m) * (a + b + m) * x / ((a + 2 * m) * (a + 2 * m + 1))
        d = 1.0 + num * d
        d = 1.0 / (d if abs(d) > 1e-30 else 1e-30)
        c = 1.0 + num / (c if abs(c) > 1e-30 else 1e-30)
        f *= c * d
        if abs(1.0 - c * d) < 1e-12:
            break
    return min(1.0, front * (f - 1.0))


def select(sel, train_days):
    """argmax over candidates of the mean of `sel` on the training days (ties: first)."""
    return sel[train_days].mean(axis=1).idxmax()


def lodo(sel, ev, days, restrict=None):
    """Leave one day out: choose on the other days by `sel`, score the held-out day by `ev`."""
    rows = []
    if restrict is not None:
        sel = sel[restrict]
    for d in days:
        tr = [x for x in days if x != d]
        c = select(sel, tr)
        rows.append((d, c, sel.loc[c, tr].mean(), ev.loc[c, d]))
    return pd.DataFrame(rows, columns=["test_day", "chosen", "train_score", "test_pnl"])


def walk_forward(sel, ev, days):
    rows = []
    for i in range(1, len(days)):
        tr, d = days[:i], days[i]
        c = select(sel, tr)
        rows.append((d, c, sel.loc[c, tr].mean(), ev.loc[c, d]))
    return pd.DataFrame(rows, columns=["test_day", "chosen", "train_score", "test_pnl"])


def fmt_cand(c):
    return f"{c[0]} [{c[1]}]"


def md_table(df, floatfmt="{:,.0f}"):
    cols = list(df.columns)
    lines = ["| " + " | ".join(str(c) for c in cols) + " |", "|" + "---|" * len(cols)]
    for _, r in df.iterrows():
        cells = []
        for c in cols:
            v = r[c]
            if isinstance(v, (float, np.floating)):
                cells.append("" if not np.isfinite(v) else floatfmt.format(v))
            else:
                cells.append(str(v))
        lines.append("| " + " | ".join(cells) + " |")
    return "\n".join(lines)


def expected_max_sr(k, var_sr):
    """Bailey & Lopez de Prado: E[max of k null Sharpe estimates] (Euler-Mascheroni approx)."""
    if k < 2:
        return 0.0
    g = 0.5772156649
    nd = NormalDist()
    return math.sqrt(var_sr) * ((1 - g) * nd.inv_cdf(1 - 1.0 / k) + g * nd.inv_cdf(1 - 1.0 / (k * math.e)))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--primary-lat", type=float, default=50.0)
    ap.add_argument("--frozen", default="", help="spec name of the frozen candidate (for its tables)")
    ap.add_argument("--frozen-universe", default="onetick")
    args = ap.parse_args()

    df = load()
    days = sorted(df.day.unique(), key=day_key)
    lats = sorted(df.lat_us.unique())
    L = args.primary_lat
    out = []
    P = out.append
    P(f"# Market-making grid: {len(days)} dev days {', '.join(days)}; "
      f"{df.name.nunique()} specs x {len(UNIVERSES)} universes x {len(lats)} latencies\n")

    # ---- 1. in-sample overview (all dev days), primary latency --------------------
    pnl = daily(df, L)
    edge = daily(df, L, "edge")
    K = len(pnl)
    ins = []
    for c, row in pnl.iterrows():
        m, sd, sr, t = stats(row.values)
        ins.append((family(c[0]), fmt_cand(c), m, sd, sr, t, int((row > 0).sum()), edge.loc[c].mean()))
    ins = pd.DataFrame(ins, columns=["family", "candidate", "mean/day", "sd", "SR(daily)", "t", "days>0",
                                     "edge/day"])
    best_by_fam = ins.sort_values("mean/day", ascending=False).groupby("family").head(2)
    P(f"## 1. In-sample (all {len(days)} days), latency {L:g} us: top 2 per family by mean daily net $\n")
    P(md_table(best_by_fam.sort_values(["family", "mean/day"], ascending=[True, False]),
               "{:,.2f}"))
    P(f"\nCandidates at this latency: K = {K}. Positive mean: {(ins['mean/day'] > 0).sum()}; "
      f"positive on every day: {(ins['days>0'] == len(days)).sum()}; positive mean edge: "
      f"{(ins['edge/day'] > 0).sum()}.\n")
    P(f"Top 5 by mean daily edge (spread + rebate + 60 s adverse selection) at {L:g} us:\n")
    P(md_table(ins.sort_values("edge/day", ascending=False).head(5), "{:,.2f}"))
    P("")

    # ---- 2. leave-one-day-out and walk-forward, every latency ----------------------
    P("## 2. Out-of-sample selection (held-out days scored on NET P&L)\n")
    lodo_tabs = {}
    for rule in ["net", "edge"]:
        P(f"### Rule `{rule}`: choose the best mean train-day {rule}\n")
        oos_rows = []
        for lat in lats:
            ev = daily(df, lat)
            sel = ev if rule == "net" else daily(df, lat, "edge")
            lo = lodo(sel, ev, days)
            wf = walk_forward(sel, ev, days)
            lodo_tabs[(rule, lat)] = lo
            m, sd, sr, t = stats(lo.test_pnl)
            mw, sdw, srw, tw = stats(wf.test_pnl)
            oos_rows.append((f"{lat:g}", m, sd, sr, t, t_pvalue(t, len(lo) - 1), int((lo.test_pnl > 0).sum()),
                             mw, int((wf.test_pnl > 0).sum()), len(wf)))
        oos = pd.DataFrame(oos_rows, columns=["lat_us", "LODO mean $/day", "sd", "SR(daily)", "t", "p",
                                              "LODO days>0", "WF mean $/day", "WF days>0", "WF n"])
        P(md_table(oos, "{:,.2f}"))
        P(f"\nLODO detail at {L:g} us:\n")
        lo = lodo_tabs[(rule, L)].copy()
        lo["chosen"] = lo.chosen.map(fmt_cand)
        P(md_table(lo, "{:,.2f}"))
        P("")

    # per family LODO at the primary latency (best within family chosen on train days)
    for rule in ["net", "edge"]:
        P(f"### Per-family LODO at {L:g} us, rule `{rule}` (each family's best chosen on the 4 training "
          f"days, scored on held-out net)\n")
        sel = pnl if rule == "net" else edge
        fam_rows = []
        for fam in sorted(set(map(family, pnl.index.get_level_values(0)))):
            mask = [family(n) == fam for n in pnl.index.get_level_values(0)]
            lf = lodo(sel, pnl, days, restrict=mask)
            m, sd, sr, t = stats(lf.test_pnl)
            fam_rows.append((fam, int(sum(mask)), m, sd, sr, t, t_pvalue(t, len(lf) - 1),
                             int((lf.test_pnl > 0).sum()), " ".join(f"{v:,.0f}" for v in lf.test_pnl)))
        fam = pd.DataFrame(fam_rows, columns=["family", "K", "OOS mean $/day", "sd", "SR", "t", "p",
                                              "days>0", "per held-out day"])
        ps = fam.p.fillna(1.0).values  # Holm adjustment across families
        order = np.argsort(ps)
        holm = np.empty_like(ps)
        run = 0.0
        for rank, i in enumerate(order):
            run = max(run, min(1.0, (len(ps) - rank) * ps[i]))
            holm[i] = run
        fam["p Holm"] = holm
        P(md_table(fam, "{:,.2f}"))
        P("")

    # ---- 3. multiple-testing haircut on the in-sample best ------------------------
    best = ins.sort_values("mean/day", ascending=False).iloc[0]
    srs = ins["SR(daily)"].replace([np.inf, -np.inf], np.nan).dropna()
    emax = expected_max_sr(K, srs.var(ddof=1))
    p_best = t_pvalue(best.t, len(days) - 1)
    P(f"\n## 3. Multiple-testing haircut ({L:g} us)\n")
    P(f"- In-sample best: {best.candidate}: {best['mean/day']:,.2f} $/day, daily SR {best['SR(daily)']:.2f}, "
      f"t = {best.t:.2f} on {len(days)} days (p = {p_best:.3f}; Bonferroni x{K}: "
      f"{min(1, p_best * K):.3f}).")
    P(f"- Expected maximum daily SR among {K} candidates with zero true edge, given the observed "
      f"cross-candidate SR dispersion: {emax:.2f}. Best observed: {best['SR(daily)']:.2f}.")

    # ---- 4. frozen candidate tables --------------------------------------------------
    if args.frozen:
        fz, fu = args.frozen, args.frozen_universe
        syms = UNIVERSES[fu]
        P(f"\n## 4. Frozen candidate: {fz} [{fu}]\n")
        sub = df[(df.name == fz) & df.symbol.isin(syms)]
        # per day decomposition at primary latency
        dd = sub[sub.lat_us == L].groupby("day")[
            ["n_fills", "sh", "spread", "rebate", "as_1s", "as_10s", "as_60s", "inv_pnl", "take_cost",
             "take_fee", "net"]].sum()
        dd = dd.loc[sorted(dd.index, key=day_key)].astype(float)
        dd.loc["mean"] = dd.mean()
        P(f"Per-day decomposition at {L:g} us ($; as_h = adverse selection at horizon h; inv_pnl = all "
          f"inventory P&L incl. as):\n")
        P(md_table(dd.reset_index(), "{:,.1f}"))
        m, sd, sr, t = stats(dd.drop(index="mean").net)
        P(f"\nmean {m:,.1f} $/day, sd {sd:,.1f}, daily SR {sr:.2f} (annualised {sr * math.sqrt(252):.1f}), "
          f"t {t:.2f}\n")
        # per symbol
        ps_ = sub[sub.lat_us == L].groupby("symbol")[
            ["n_fills", "sh", "spread", "rebate", "as_60s", "net", "venue_exec_sh"]].sum()
        ps_["net/day"] = ps_.net / len(days)
        ps_["particip %"] = 100 * ps_.sh / ps_.venue_exec_sh
        ps_ = ps_.drop(columns="venue_exec_sh")
        P("Per symbol (sum over dev days; particip = our passive shares / NASDAQ executed shares "
          "in the quoting window):\n")
        P(md_table(ps_.reset_index(), "{:,.1f}"))
        # latency sensitivity
        lt = sub.groupby(["lat_us", "day"]).net.sum().unstack()
        lt = lt[sorted(lt.columns, key=day_key)]
        lt["mean"] = lt.mean(axis=1)
        P("\nLatency sensitivity (net $ per day):\n")
        P(md_table(lt.reset_index(), "{:,.0f}"))
        # rebate / SEC-fee sensitivity
        rb = []
        base = sub[sub.lat_us == L].groupby("day")[["net", "rebate", "sh", "sell_notional"]].sum()
        for r in [0.0010, 0.0015, 0.0020, 0.0025, 0.0030]:
            x = base.net - base.rebate + r * base.sh
            rb.append((f"${r:.4f}", x.mean(), x.std(ddof=1), int((x > 0).sum())))
        x = base.net - 20.7e-6 * base.sell_notional
        rb.append(("$0.0020 + SEC fee 20.7/M sells", x.mean(), x.std(ddof=1), int((x > 0).sum())))
        P("\nRebate sensitivity at " + f"{L:g} us (accounting only; decisions unchanged):\n")
        P(md_table(pd.DataFrame(rb, columns=["rebate/sh", "mean $/day", "sd", "days>0"]), "{:,.1f}"))
        # break-even rebate
        be = -(base.net - base.rebate).sum() / base.sh.sum()
        P(f"\nBreak-even rebate: ${be:.5f}/sh.\n")

    # ---- 5. mark-out curves (per share, ticks; one-tick names; primary latency) ----
    show = ["naive_c500"] + [c.split(" [")[0] for c in best_by_fam.groupby("family").head(1).candidate]
    if args.frozen:
        show.append(args.frozen)
    show = list(dict.fromkeys(show))
    hz = ["spread", "as_100ms", "as_1s", "as_10s", "as_60s"]
    xs = [0, 0.1, 1, 10, 60]
    P(f"\n## 5. Mark-out curves, one-tick names, {L:g} us (ticks per passive share, spread included; "
      f"add 0.2 for the rebate)\n")
    mrows = []
    fig, ax = plt.subplots(figsize=(6.5, 4))
    for n in show:
        s = df[(df.name == n) & (df.lat_us == L) & df.symbol.isin(ONETICK)]
        sh = s.sh.sum()
        if sh == 0:
            continue
        ys = [100 * s.spread.sum() / sh] + [100 * (s.spread.sum() + s[h].sum()) / sh for h in hz[1:]]
        mrows.append([n, int(sh / len(days))] + ys)
        ax.plot(range(len(xs)), ys, marker="o", label=n)
    ax.axhline(0, color="k", lw=0.6)
    ax.axhline(-0.2, color="grey", lw=0.6, ls="--", label="-rebate (break-even)")
    ax.set_xticks(range(len(xs)), ["0", "100ms", "1s", "10s", "60s"])
    ax.set_ylabel("mark-out, ticks per share")
    ax.set_title(f"Passive fill mark-outs, one-tick names, {L:g} us latency")
    ax.legend(fontsize=7)
    fig.tight_layout()
    fig.savefig(os.path.join(FIG, "mm_markouts.png"), dpi=130)
    P(md_table(pd.DataFrame(mrows, columns=["spec", "sh/day", "0", "100ms", "1s", "10s", "60s"]), "{:,.3f}"))

    # ---- 6. figure: latency sensitivity of family bests (in-sample, one-tick) -------
    fig, ax = plt.subplots(figsize=(6.5, 4))
    for n in show:
        y = []
        for lat in lats:
            s = df[(df.name == n) & (df.lat_us == lat) & df.symbol.isin(ONETICK)]
            y.append(s.net.sum() / len(days))
        ax.plot([str(int(v)) for v in lats], y, marker="o", label=n)
    ax.axhline(0, color="k", lw=0.6)
    ax.set_xlabel("latency (us)")
    ax.set_ylabel("net $ / day (one-tick names, 100-sh clips)")
    ax.set_title("Latency sensitivity (in-sample, all dev days)")
    ax.legend(fontsize=7)
    fig.tight_layout()
    fig.savefig(os.path.join(FIG, "mm_latency.png"), dpi=130)

    rep = "\n".join(out)
    os.makedirs(RES, exist_ok=True)
    with open(os.path.join(RES, "report.md"), "w") as f:
        f.write(rep + "\n")
    print(rep)


if __name__ == "__main__":
    main()

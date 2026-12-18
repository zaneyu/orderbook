"""Short-horizon predictability of mid-price moves from order-flow imbalance (OFI)
and queue imbalance on one day of NASDAQ TotalView-ITCH (2019-12-30, ten symbols).

Input: the 100 ms feature grid written by tools/features (see itch/features.hpp).
Output: tables under research/results/ (gitignored), figures under research/figures/.

    python ofi_study.py --csv /path/to/features_12302019_100ms.csv

Leakage guards (see README for the reasoning):
  * every feature at grid point t uses events stamped <= t only (C++ side, unit-tested);
    rolling windows here are trailing sums over rows <= t;
  * the train/test split is by time; train rows whose label window (t, t+h] crosses
    the split are purged, so no train label overlaps the test period;
  * normalisers (mean top-of-book depth), model coefficients and the trading-threshold
    multiplier are estimated on the train period only and then frozen;
  * labels overlap (h >> 100 ms grid): inference uses Newey-West (per symbol) and
    Driscoll-Kraay (pooled) errors with h/grid lags, never iid OLS errors.
"""

from __future__ import annotations

import argparse
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402
import pandas as pd  # noqa: E402

NS = 1_000_000_000
GRID_NS = 100_000_000
T_START = (9 * 3600 + 35 * 60) * NS   # 09:35 ET (skip the opening 5 min)
T_SPLIT = (12 * 3600 + 30 * 60) * NS  # 12:30 ET
T_END = (15 * 3600 + 55 * 60) * NS    # last label origin 15:55 ET (before the close)
HORIZONS = {"1s": 10, "10s": 100, "60s": 600}  # in 100 ms grid steps
FEE_TICKS = 0.30      # taker fee $0.003/sh = 0.30 penny ticks per share per side
REBATE_TICKS = 0.20   # maker rebate $0.002/sh (assumed, tier-dependent)
FEATURES = {
    "QI": ["qi"],
    "OFI": ["ofi_01", "ofi_1", "ofi_10"],
    "SV": ["sv_1", "sv_10"],
    "ALL": ["qi", "ofi_01", "ofi_1", "ofi_10", "sv_1", "sv_10"],
}
HERE = Path(__file__).resolve().parent


# ----------------------------------------------------------------------------- data

def load(csv: str) -> pd.DataFrame:
    df = pd.read_csv(csv)
    df = df[(df.bid >= 0) & (df.ask >= 0)].copy()
    df["mid"] = (df.bid + df.ask) / 2.0
    df["spread"] = df.ask - df.bid
    return df


def build(g: pd.DataFrame) -> pd.DataFrame:
    """Per-symbol features (trailing windows only) and forward labels."""
    g = g.sort_values("ts_ns").reset_index(drop=True)
    assert (np.diff(g.ts_ns) == GRID_NS).all(), "grid must be gap-free"
    train = (g.ts_ns <= T_SPLIT)
    depth = ((g.bsz1 + g.asz1) / 2.0)[train].mean()  # train-only normaliser
    g["depth_norm"] = depth
    g["ofi_01"] = g.ofi / depth
    g["ofi_1"] = g.ofi.rolling(10).sum() / depth     # (t-1s, t]
    g["ofi_10"] = g.ofi.rolling(100).sum() / depth   # (t-10s, t]
    g["sv_1"] = g.signed_vol.rolling(10).sum() / depth
    g["sv_10"] = g.signed_vol.rolling(100).sum() / depth
    for h, k in HORIZONS.items():
        fut = g.mid.shift(-k)
        g[f"y_{h}"] = fut - g.mid                       # ticks
        g[f"ybps_{h}"] = (fut - g.mid) / g.mid * 1e4    # bps
        g[f"bid_f_{h}"] = g.bid.shift(-k)
        g[f"ask_f_{h}"] = g.ask.shift(-k)
        # trade-through within (t, t+h]: our passive order at today's touch is
        # certainly executed (the level was consumed)
        b = g.bid.to_numpy(float)
        a = g.ask.to_numpy(float)
        g[f"bidmin_{h}"] = _fwd_extreme(b, k, np.min)
        g[f"askmax_{h}"] = _fwd_extreme(a, k, np.max)
    return g


def _fwd_extreme(x: np.ndarray, k: int, fn) -> np.ndarray:
    out = np.full(len(x), np.nan)
    if len(x) > k:
        w = np.lib.stride_tricks.sliding_window_view(x[1:], k)  # rows: x[t+1 .. t+k]
        out[: len(w)] = fn(w, axis=1)
    return out


# ------------------------------------------------------------------ inference helpers

def ols(X: np.ndarray, y: np.ndarray) -> tuple[np.ndarray, np.ndarray, np.ndarray]:
    XtX_inv = np.linalg.inv(X.T @ X)
    beta = XtX_inv @ (X.T @ y)
    return beta, y - X @ beta, XtX_inv


def _bartlett_S(xu: np.ndarray, lags: int) -> np.ndarray:
    S = xu.T @ xu
    for l in range(1, min(lags, len(xu) - 1) + 1):
        G = xu[l:].T @ xu[:-l]
        S += (1 - l / (lags + 1)) * (G + G.T)
    return S


def newey_west_t(X, u, XtX_inv, lags):
    S = _bartlett_S(X * u[:, None], lags)
    V = XtX_inv @ S @ XtX_inv
    return np.sqrt(np.diag(V))


def driscoll_kraay_se(X, u, XtX_inv, t_index, lags):
    """Panel HAC robust to cross-sectional correlation: sum moment contributions
    across symbols at each timestamp, then Newey-West over time."""
    xu = pd.DataFrame(X * u[:, None]).groupby(t_index).sum().to_numpy()
    S = _bartlett_S(xu, lags)
    V = XtX_inv @ S @ XtX_inv
    return np.sqrt(np.diag(V))


def r2_oos(y, yhat):
    """Out-of-sample R^2 against the zero forecast (no drift)."""
    return 1.0 - np.sum((y - yhat) ** 2) / np.sum(y ** 2)


def hit_rate(y, yhat):
    m = (y != 0) & (yhat != 0)
    return float(np.mean(np.sign(y[m]) == np.sign(yhat[m]))) if m.any() else np.nan


def design(d: pd.DataFrame, cols: list[str]) -> np.ndarray:
    return np.column_stack([np.ones(len(d))] + [d[c].to_numpy(float) for c in cols])


def split(g: pd.DataFrame, h: str):
    k = HORIZONS[h]
    lab = f"y_{h}"
    ok = g[lab].notna() & g["ofi_10"].notna()
    tr = g[ok & (g.ts_ns > T_START) & (g.ts_ns + k * GRID_NS <= T_SPLIT)]  # purged
    te = g[ok & (g.ts_ns > T_SPLIT) & (g.ts_ns <= T_END)]
    return tr, te


# ------------------------------------------------------- 1. contemporaneous CKS check

def contemporaneous(panel: dict[str, pd.DataFrame], figdir: Path) -> pd.DataFrame:
    """Non-overlapping 10 s buckets, 09:35-15:55: dMid_ticks = a + b*OFI (CKS 2014)."""
    rows = []
    for s, g in panel.items():
        gg = g[(g.ts_ns > T_START) & (g.ts_ns <= T_END)].copy()  # exclude the close
        gg["bucket"] = (gg.ts_ns - T_START - 1) // (10 * NS)
        agg = gg.groupby("bucket").agg(ofi=("ofi", "sum"), mid_last=("mid", "last"))
        agg["dmid"] = agg.mid_last.diff()   # mid change over the same 10 s bucket
        agg = agg.dropna()
        X = np.column_stack([np.ones(len(agg)), agg.ofi.to_numpy(float)])
        y = agg.dmid.to_numpy(float)
        b, u, XtX_inv = ols(X, y)
        se = newey_west_t(X, u, XtX_inv, 2)
        rows.append(dict(symbol=s, n=len(agg), beta_per_1k=b[1] * 1e3, t=b[1] / se[1],
                         r2=1 - u.var() / y.var(),
                         avg_depth=float(((g.bsz1 + g.asz1) / 2).mean())))
    res = pd.DataFrame(rows).set_index("symbol")

    fig, ax = plt.subplots(1, 2, figsize=(9, 3.6))
    g = panel["MSFT"]
    gg = g[(g.ts_ns > T_START) & (g.ts_ns <= T_END)].copy()
    gg["bucket"] = (gg.ts_ns - T_START - 1) // (10 * NS)
    agg = gg.groupby("bucket").agg(ofi=("ofi", "sum"), mid=("mid", "last"))
    agg["dmid"] = agg.mid.diff()
    agg = agg.dropna()
    ax[0].scatter(agg.ofi / 1e3, agg.dmid, s=3, alpha=0.25, color="#2b6cb0")
    q = pd.qcut(agg.ofi, 20, duplicates="drop")
    bm = agg.groupby(q, observed=True).agg(x=("ofi", "mean"), y=("dmid", "mean"))
    ax[0].plot(bm.x / 1e3, bm.y, "o-", color="#c05621", ms=3, label="vigintile means")
    ax[0].set_xlabel("OFI over 10 s (thousand shares)")
    ax[0].set_ylabel("mid change over same 10 s (ticks)")
    ax[0].set_title(f"MSFT: R² = {res.loc['MSFT', 'r2']:.2f}", fontsize=10)
    ax[0].legend(fontsize=8, frameon=False)
    ax[1].scatter(1 / res.avg_depth, res.beta_per_1k, color="#2b6cb0")
    for s, r in res.iterrows():
        ax[1].annotate(s, (1 / r.avg_depth, r.beta_per_1k), fontsize=7,
                       xytext=(3, 2), textcoords="offset points")
    ax[1].set_xscale("log")
    ax[1].set_yscale("log")
    ax[1].set_xlabel("1 / mean top-of-book depth (1/shares)")
    ax[1].set_ylabel("price impact β (ticks per 1k shares)")
    ax[1].set_title("CKS: impact ∝ 1/depth", fontsize=10)
    fig.tight_layout()
    fig.savefig(figdir / "fig1_contemporaneous_ofi.png", dpi=110)
    plt.close(fig)
    return res


# ---------------------------------------------------------- 2. predictive regressions

def predictive(panel: dict[str, pd.DataFrame]):
    per_sym, pooled, coefs = [], [], []
    for h, k in HORIZONS.items():
        # per symbol, labels in ticks
        for s, g in panel.items():
            tr, te = split(g, h)
            for name, cols in FEATURES.items():
                Xtr, Xte = design(tr, cols), design(te, cols)
                ytr, yte = tr[f"y_{h}"].to_numpy(float), te[f"y_{h}"].to_numpy(float)
                b, u, XtX_inv = ols(Xtr, ytr)
                yhat = Xte @ b
                rec = dict(h=h, symbol=s, model=name, n_train=len(tr), n_test=len(te),
                           r2_is=1 - np.sum(u ** 2) / np.sum(ytr ** 2),
                           r2_oos=r2_oos(yte, yhat), hit=hit_rate(yte, yhat),
                           zero_frac=float(np.mean(yte == 0)))
                if name == "ALL":
                    se = newey_west_t(Xtr, u, XtX_inv, k)
                    for c, bb, ss in zip(["const"] + cols, b, se):
                        coefs.append(dict(h=h, symbol=s, var=c, coef=bb, t_nw=bb / ss))
                per_sym.append(rec)
        # pooled across symbols, labels in bps, features already depth-normalised
        trs, tes = zip(*(split(g, h) for g in panel.values()))
        tr, te = pd.concat(trs), pd.concat(tes)
        for name, cols in FEATURES.items():
            Xtr, Xte = design(tr, cols), design(te, cols)
            ytr, yte = tr[f"ybps_{h}"].to_numpy(float), te[f"ybps_{h}"].to_numpy(float)
            b, u, XtX_inv = ols(Xtr, ytr)
            se = driscoll_kraay_se(Xtr, u, XtX_inv, tr.ts_ns.to_numpy(), k)
            yhat = Xte @ b
            pooled.append(dict(h=h, model=name, n_train=len(tr), n_test=len(te),
                               r2_is=1 - np.sum(u ** 2) / np.sum(ytr ** 2),
                               r2_oos=r2_oos(yte, yhat), hit=hit_rate(yte, yhat),
                               **{f"t_{c}": bb / ss for c, bb, ss in zip(cols, b[1:], se[1:])}))
    return pd.DataFrame(per_sym), pd.DataFrame(pooled), pd.DataFrame(coefs)


# ------------------------------------------------------------------ 3. tradability

def fit_all(g: pd.DataFrame, h: str):
    tr, te = split(g, h)
    cols = FEATURES["ALL"]
    b, _, _ = ols(design(tr, cols), tr[f"y_{h}"].to_numpy(float))
    return tr.assign(pred=design(tr, cols) @ b), te.assign(pred=design(te, cols) @ b)


def taker_trades(d: pd.DataFrame, h: str, fee: float, k_mult: float,
                 round_trip: bool, latency_steps: int = 0) -> pd.DataFrame:
    """Greedy non-overlapping taker trades. Signal at t: |pred| > k*(cost), where cost
    is half-spread + fee (exit marked at mid) or spread + 2*fee (exit by crossing).
    Entry at the touch `latency_steps` grid points after the signal."""
    k = HORIZONS[h]
    pred = d.pred.to_numpy()
    half = d.spread.to_numpy() / 2.0
    cost = (2 * half + 2 * fee) if round_trip else (half + fee)
    sig = np.abs(pred) > k_mult * cost
    bid, ask, mid = d.bid.to_numpy(float), d.ask.to_numpy(float), d.mid.to_numpy(float)
    bid_f, ask_f = d[f"bid_f_{h}"].to_numpy(float), d[f"ask_f_{h}"].to_numpy(float)
    mid_f = mid + d[f"y_{h}"].to_numpy(float)
    out, nxt = [], 0
    idx = np.flatnonzero(sig)
    for i in idx:
        if i < nxt or i + latency_steps >= len(d):
            continue
        j = i + latency_steps
        side = 1.0 if pred[i] > 0 else -1.0
        entry = ask[j] if side > 0 else bid[j]
        # with latency the exit horizon is still h after the signal's entry
        if latency_steps:
            if j + k >= len(d):
                continue
            ex_mid = mid[j + k]
            ex_px = bid[j + k] if side > 0 else ask[j + k]
        else:
            ex_mid = mid_f[i]
            ex_px = bid_f[i] if side > 0 else ask_f[i]
        exit_px = ex_px if round_trip else ex_mid
        fees = 2 * fee if round_trip else fee
        gross = side * (mid_f[i] - mid[i])  # mid-to-mid move captured by the signal
        net = side * (exit_px - entry) - fees
        if np.isnan(net):
            continue
        out.append((d.ts_ns.iat[i], side, gross, net, net / mid[i] * 1e4))
        nxt = i + k
    return pd.DataFrame(out, columns=["ts", "side", "gross_ticks", "net_ticks", "net_bps"])


def maker_trades(d: pd.DataFrame, h: str, sig_mask: np.ndarray) -> pd.DataFrame:
    """Same signals executed passively at the near touch at t, exit marked at mid(t+h).
    Two fill models bracket reality: 'always' (every order fills at t — optimistic) and
    'through' (fills only if the price trades through our level within (t, t+h] —
    the adversely selected fills, a lower bound on fill rate)."""
    k = HORIZONS[h]
    pred = d.pred.to_numpy()
    bid, ask, mid = d.bid.to_numpy(float), d.ask.to_numpy(float), d.mid.to_numpy(float)
    mid_f = mid + d[f"y_{h}"].to_numpy(float)
    bmin, amax = d[f"bidmin_{h}"].to_numpy(float), d[f"askmax_{h}"].to_numpy(float)
    out, nxt = [], 0
    for i in np.flatnonzero(sig_mask):
        if i < nxt:
            continue
        side = 1.0 if pred[i] > 0 else -1.0
        px = bid[i] if side > 0 else ask[i]
        through = (bmin[i] < bid[i]) if side > 0 else (amax[i] > ask[i])
        pnl = side * (mid_f[i] - px) + REBATE_TICKS
        out.append((side, pnl, pnl / mid[i] * 1e4, bool(through)))
        nxt = i + k
    return pd.DataFrame(out, columns=["side", "net_ticks", "net_bps", "through"])


def tradability(panel: dict[str, pd.DataFrame], figdir: Path):
    rows, sweep, maker = [], [], []
    k_grid = [1.0, 1.5, 2.0, 3.0, 5.0]
    fees = [0.0, 0.1, 0.2, 0.3, 0.5]
    for h in HORIZONS:
        fitted = {s: fit_all(g, h) for s, g in panel.items()}
        for rt in (False, True):
            # threshold multiplier chosen on TRAIN (in-sample fitted predictions)
            best_k, best_pnl = None, -np.inf
            for km in k_grid:
                tot = sum(taker_trades(tr, h, FEE_TICKS, km, rt).net_ticks.sum()
                          for tr, _ in fitted.values())
                if tot > best_pnl:
                    best_k, best_pnl = km, tot
            for km, tag in ((1.0, "k=1"), (best_k, f"k={best_k:g} (train)")):
                for lat in (0, 1):
                    tt = [taker_trades(te, h, FEE_TICKS, km, rt, lat).assign(symbol=s)
                          for s, (_, te) in fitted.items()]
                    t = pd.concat(tt)
                    rows.append(dict(h=h, exit="cross" if rt else "mid", rule=tag,
                                     latency_ms=100 * lat, n_trades=len(t),
                                     gross_ticks=t.gross_ticks.mean() if len(t) else np.nan,
                                     net_ticks=t.net_ticks.mean() if len(t) else np.nan,
                                     net_bps=t.net_bps.mean() if len(t) else np.nan,
                                     win=(t.net_ticks > 0).mean() if len(t) else np.nan,
                                     pnl_usd_100sh=t.net_ticks.sum() if len(t) else 0.0))
            for fee in fees:
                t = pd.concat([taker_trades(te, h, fee, 1.0, rt) for _, te in fitted.values()])
                sweep.append(dict(h=h, exit="cross" if rt else "mid", fee=fee, n=len(t),
                                  net_bps=t.net_bps.mean() if len(t) else np.nan,
                                  pnl_usd_100sh=t.net_ticks.sum() if len(t) else 0.0))
        # maker: same signals as the k=1, mid-exit taker rule
        for s, (_, te) in fitted.items():
            cost = te.spread.to_numpy() / 2 + FEE_TICKS
            m = maker_trades(te, h, np.abs(te.pred.to_numpy()) > cost)
            if len(m):
                maker.append(dict(h=h, symbol=s, n_signals=len(m),
                                  always_net_ticks=m.net_ticks.mean(),
                                  always_net_bps=m.net_bps.mean(),
                                  through_rate=m.through.mean(),
                                  through_net_ticks=m.net_ticks[m.through].mean(),
                                  through_net_bps=m.net_bps[m.through].mean(),
                                  nofill_net_ticks=m.net_ticks[~m.through].mean()))
    rows, sweep, maker = pd.DataFrame(rows), pd.DataFrame(sweep), pd.DataFrame(maker)

    fig, ax = plt.subplots(figsize=(5.2, 3.4))
    for (h, ex), g in sweep.groupby(["h", "exit"], sort=False):
        ax.plot(g.fee * 10, g.net_bps, "o-" if ex == "mid" else "s--", ms=3,
                label=f"{h}, exit at {ex}")
    ax.axhline(0, color="k", lw=0.6)
    ax.set_xlabel("taker fee ($ per 1000 shares, per side)")
    ax.set_ylabel("net bps per trade (test)")
    ax.set_title("Taker rule: |pred| > cost, test period", fontsize=10)
    ax.legend(fontsize=7, frameon=False, ncol=2)
    fig.tight_layout()
    fig.savefig(figdir / "fig4_taker_cost_sensitivity.png", dpi=110)
    plt.close(fig)
    return rows, sweep, maker


# ------------------------------------------------------------------------ figures

def fig_r2(per_sym: pd.DataFrame, pooled: pd.DataFrame, figdir: Path):
    fig, ax = plt.subplots(1, 2, figsize=(9.5, 3.6))
    models = list(FEATURES)
    x = np.arange(len(HORIZONS))
    w = 0.2
    for i, mname in enumerate(models):
        v = [pooled[(pooled.h == h) & (pooled.model == mname)].r2_oos.iat[0] * 100
             for h in HORIZONS]
        ax[0].bar(x + (i - 1.5) * w, v, w, label=mname)
    ax[0].set_xticks(x, list(HORIZONS))
    ax[0].axhline(0, color="k", lw=0.6)
    ax[0].set_ylabel("out-of-sample R² (%)")
    ax[0].set_title("Pooled (bps labels), test 12:30–15:55", fontsize=10)
    ax[0].legend(fontsize=8, frameon=False)
    p = per_sym[per_sym.model == "ALL"].pivot(index="symbol", columns="h", values="r2_oos")
    p = p[list(HORIZONS)] * 100
    p.plot.bar(ax=ax[1], width=0.75)
    ax[1].axhline(0, color="k", lw=0.6)
    ax[1].set_ylabel("out-of-sample R² (%)")
    ax[1].set_xlabel("")
    ax[1].set_title("Per symbol, ALL features", fontsize=10)
    ax[1].legend(fontsize=8, frameon=False, title=None)
    fig.tight_layout()
    fig.savefig(figdir / "fig2_oos_r2.png", dpi=110)
    plt.close(fig)


def fig_calibration(panel: dict[str, pd.DataFrame], figdir: Path):
    """Test-set predicted vs realised mid move, both in units of the half-spread at t
    (the one-way crossing cost before fees), by decile of the scaled prediction."""
    fig, axs = plt.subplots(1, 3, figsize=(10, 3.3))
    for ax, h in zip(axs, HORIZONS):
        te = pd.concat([fit_all(g, h)[1] for g in panel.values()])
        hs = te.spread / 2.0
        te = te.assign(px=te.pred / hs, yx=te[f"y_{h}"] / hs)
        q = pd.qcut(te.px, 10, duplicates="drop")
        b = te.groupby(q, observed=True).agg(p=("px", "mean"), y=("yx", "mean"))
        ax.axhspan(-1, 1, color="#c05621", alpha=0.12, label="inside half-spread")
        ax.plot(b.p, b.y, "o-", ms=3, label="realised mean")
        lim = max(1.3, abs(b.p).max() * 1.1, abs(b.y).max() * 1.1)
        ax.plot([-lim, lim], [-lim, lim], color="grey", lw=0.6, ls=":")
        ax.set_xlim(-lim, lim)
        ax.set_ylim(-lim, lim)
        ax.set_title(f"h = {h}", fontsize=10)
        ax.set_xlabel("predicted Δmid / half-spread")
        if h == "1s":
            ax.set_ylabel("realised Δmid / half-spread")
            ax.legend(fontsize=7, frameon=False, loc="upper left")
    fig.suptitle("Test period, all symbols, deciles of prediction: the signal is real "
                 "but lives inside the spread", fontsize=10)
    fig.tight_layout()
    fig.savefig(figdir / "fig3_calibration_vs_spread.png", dpi=110)
    plt.close(fig)


# --------------------------------------------------------------------------- main

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--csv", required=True)
    ap.add_argument("--out", default=str(HERE / "results"))
    ap.add_argument("--figs", default=str(HERE / "figures"))
    a = ap.parse_args()
    out, figdir = Path(a.out), Path(a.figs)
    out.mkdir(parents=True, exist_ok=True)
    figdir.mkdir(parents=True, exist_ok=True)
    pd.set_option("display.width", 200)
    pd.set_option("display.max_columns", 30)
    pd.set_option("display.float_format", lambda v: f"{v:.4g}")

    df = load(a.csv)
    panel = {s: build(g) for s, g in df.groupby("symbol")}

    summ = pd.DataFrame({s: dict(px=g.mid.median() / 100, spread_med=g.spread.median(),
                                 spread_mean=g.spread.mean(), depth1=g.depth_norm.iat[0],
                                 events_per_s=g.n_events.mean() * 10,
                                 fills_per_s=g.n_trades.mean() * 10)
                         for s, g in panel.items()}).T
    print("== sample summary (NASDAQ book, 09:35-16:00) ==\n", summ, "\n")
    summ.to_csv(out / "summary.csv")

    cont = contemporaneous(panel, figdir)
    print("== contemporaneous: 10 s dMid on 10 s OFI (CKS) ==\n", cont, "\n")
    cont.to_csv(out / "contemporaneous.csv")

    per_sym, pooled, coefs = predictive(panel)
    per_sym.to_csv(out / "predictive_per_symbol.csv", index=False)
    pooled.to_csv(out / "predictive_pooled.csv", index=False)
    coefs.to_csv(out / "coefs_per_symbol.csv", index=False)
    print("== pooled predictive (test OOS R2 vs zero forecast, hit rate) ==\n", pooled, "\n")
    print("== per-symbol OOS R2 (%), model ALL ==\n",
          (per_sym[per_sym.model == "ALL"].pivot(index="symbol", columns="h", values="r2_oos")
           [list(HORIZONS)] * 100), "\n")
    print("== per-symbol hit rate, model ALL ==\n",
          per_sym[per_sym.model == "ALL"].pivot(index="symbol", columns="h", values="hit")
          [list(HORIZONS)], "\n")
    print("== per-symbol OOS R2 (%) by model, median across symbols ==\n",
          (per_sym.groupby(["h", "model"]).r2_oos.median().unstack()[list(FEATURES)] * 100)
          .loc[list(HORIZONS)], "\n")
    print("== NW t-stats (train), model ALL, median across symbols ==\n",
          coefs.groupby(["h", "var"]).t_nw.median().unstack().loc[list(HORIZONS)], "\n")
    fig_r2(per_sym, pooled, figdir)
    fig_calibration(panel, figdir)

    trades, sweep, maker = tradability(panel, figdir)
    trades.to_csv(out / "taker.csv", index=False)
    sweep.to_csv(out / "taker_fee_sweep.csv", index=False)
    maker.to_csv(out / "maker.csv", index=False)
    print("== taker rule, test period (fee 0.3 tick/sh/side) ==\n", trades, "\n")
    print("== fee sweep (k=1, no latency) ==\n", sweep, "\n")
    mk = maker.groupby("h").apply(lambda g: pd.Series(dict(
        n_signals=g.n_signals.sum(),
        always_net_ticks=np.average(g.always_net_ticks, weights=g.n_signals),
        through_rate=np.average(g.through_rate, weights=g.n_signals),
        through_net_ticks=np.average(g.through_net_ticks.fillna(0), weights=g.n_signals * g.through_rate),
        nofill_net_ticks=np.average(g.nofill_net_ticks.fillna(0), weights=g.n_signals * (1 - g.through_rate) + 1e-12),
    )), include_groups=False).loc[list(HORIZONS)]
    print("== maker variant (same signals, passive at near touch, rebate 0.2 tick) ==\n", mk, "\n")
    print("== maker per symbol ==\n", maker, "\n")


if __name__ == "__main__":
    main()

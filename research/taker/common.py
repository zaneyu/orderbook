"""Shared constants, paths and the lockbox guard for the taker-signal study."""

from __future__ import annotations

import os
from pathlib import Path

DATA = Path(os.environ.get("ORDERBOOK_DATA", Path.home() / "orderbook-data"))
OUT = DATA / "taker"                      # parquet intermediates (large, outside the repo)
HERE = Path(__file__).resolve().parent
RESULTS = HERE.parent / "results" / "taker"   # gitignored tables
MODELS = HERE / "frozen"                       # committed frozen models + config

# Development days, chronological. Walk-forward trains on all earlier days.
DEV_DAYS = ["01302019", "03272019", "07302019", "08302019", "12302019"]
# Never read, replay or extract these during development. Only eval_lockbox.sh may,
# and only with LOCKBOX_EVAL=1 (set by that script), with frozen models.
LOCKBOX_DAYS = {"10302019", "01302020"}

SYMBOLS = ["AAPL", "MSFT", "INTC", "AMD", "NVDA", "TSLA", "CSCO", "QQQ", "SPY", "FB"]
COMPONENTS = ["AAPL", "MSFT", "INTC", "AMD", "NVDA", "TSLA", "CSCO", "FB"]
ETFS = ["SPY", "QQQ"]

NS = 1_000_000_000
GRID_NS = 100_000_000
T_FIRST = (9 * 3600 + 35 * 60) * NS     # first grid row 09:35:00.1
T_LAST_ORIGIN = (15 * 3600 + 55 * 60) * NS  # last label origin / entry (avoid the close)
HORIZONS = {"1s": 10, "5s": 50, "10s": 100, "30s": 300}  # grid steps
FEE = 0.0030          # $/share, NASDAQ taker, no rebate
PROBE_US = [50, 1000]  # grid-row latency probes written by the extractor
TRIG_US = [0, 50, 1000, 100000, 1000000, 5000000, 10000000, 30000000]
LATENCIES_US = [0, 50, 1000, 100000]


def guard(day: str) -> None:
    """Refuse lockbox days unless running inside eval_lockbox.sh."""
    if day in LOCKBOX_DAYS and os.environ.get("LOCKBOX_EVAL") != "1":
        raise SystemExit(f"{day} is a lockbox day: only research/eval_lockbox.sh may touch it")


def grid_path(day: str) -> Path:
    guard(day)
    return OUT / f"grid_{day}.parquet"


def trig_path(day: str) -> Path:
    guard(day)
    return OUT / f"trig_{day}.parquet"


def feat_path(day: str) -> Path:
    guard(day)
    return OUT / f"feat_{day}.parquet"


def itch_path(day: str) -> Path:
    guard(day)
    return DATA / f"{day}.NASDAQ_ITCH50.gz"

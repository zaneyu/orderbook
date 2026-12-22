"""Shared constants, paths, fee schedules and the lockbox guard for the multi-venue study."""

from __future__ import annotations

import json
import os
from datetime import date
from pathlib import Path

DATA = Path(os.environ.get("ORDERBOOK_DATA", Path.home() / "orderbook-data"))
OUT = DATA / "mv"                            # parquet intermediates (outside the repo)
HERE = Path(__file__).resolve().parent
RESULTS = HERE.parent / "results" / "mv"      # gitignored tables
FEES_JSON = HERE / "fees.json"

DEV_DAYS = ["01302019", "03272019", "07302019", "08302019", "12302019"]
LOCKBOX_DAYS = {"10302019", "01302020"}

SYMBOLS = ["AAPL", "MSFT", "INTC", "AMD", "NVDA", "TSLA", "CSCO", "QQQ", "SPY", "FB"]
ONE_TICK = ["MSFT", "INTC", "AMD", "CSCO", "QQQ", "SPY"]
TAPE = {s: "C" for s in SYMBOLS} | {"SPY": "B"}  # SPY is NYSE Arca-listed (Tape B)
VENUES = ["NASDAQ", "BX", "PSX"]                 # venue index in every extract
NS = 1_000_000_000
LAT_US = [0, 50, 1000]
MARK_MS = [100, 1000, 10000]


def guard(day: str) -> None:
    """Refuse lockbox days unless running inside eval_mv_lockbox.sh."""
    if day in LOCKBOX_DAYS and os.environ.get("LOCKBOX_EVAL") != "1":
        raise SystemExit(f"{day} is a lockbox day: only research/eval_mv_lockbox.sh may touch it")


def ymd(day: str) -> str:
    """MMDDYYYY (Nasdaq file names) -> YYYYMMDD (BX / PSX file names)."""
    return day[4:] + day[:4]


def day_date(day: str) -> date:
    return date(int(day[4:]), int(day[:2]), int(day[2:4]))


def venue_files(day: str) -> list[Path]:
    guard(day)
    return [DATA / f"{day}.NASDAQ_ITCH50.gz", DATA / "bx" / f"{ymd(day)}.BX_ITCH_50.gz",
            DATA / "psx" / f"{ymd(day)}.PSX_ITCH_50.gz"]


def path(kind: str, day: str) -> Path:
    guard(day)
    return OUT / f"{kind}_{day}.parquet"


def fees() -> dict:
    return json.loads(FEES_JSON.read_text())


def take_fee(venue: str, day: str, symbol: str, tier: str = "base", f: dict | None = None) -> float:
    """$/share a taker pays on `venue` on `day` (negative = the venue pays a credit)."""
    f = f or fees()
    d = day_date(day).isoformat()
    for s in f["take"][venue]:
        if s["from"] <= d <= s["to"]:
            v = s[tier]
            return float(v[TAPE[symbol]] if isinstance(v, dict) else v)
    raise KeyError(f"no {venue} schedule for {d}")

"""CSV -> parquet for one extracted day (the CSVs are deleted by extract.sh)."""

from __future__ import annotations

import sys
from pathlib import Path

import pyarrow.csv as pc
import pyarrow.parquet as pq

sys.path.insert(0, str(Path(__file__).resolve().parent))
from mvcommon import path  # noqa: E402

day, prefix = sys.argv[1], sys.argv[2]
kinds = [("grid", "grid"), ("stale", "stale"), ("qi", "qi"), ("locks", "clock_locks"),
         ("lags", "clock_lags")]
if len(sys.argv) > 3:  # only the named kinds, e.g. stalebx
    kinds = [(k, k) for k in sys.argv[3:]]
for kind, src in kinds:
    t = pc.read_csv(f"{prefix}_{src}.csv")
    pq.write_table(t, path(kind, day), compression="zstd")
    print(f"{day} {kind}: {t.num_rows} rows")

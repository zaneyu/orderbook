"""Convert the extractor's CSVs for one day to parquet (compact dtypes) and delete them.

    python to_parquet.py DAY grid.csv trig.csv
"""

from __future__ import annotations

import sys
from pathlib import Path

import numpy as np
import pandas as pd

sys.path.insert(0, str(Path(__file__).resolve().parent))
from common import grid_path, trig_path  # noqa: E402


def compact(df: pd.DataFrame) -> pd.DataFrame:
    for c in df.columns:
        if c == "symbol":
            df[c] = df[c].astype("category")
        elif c == "ts_ns":
            df[c] = df[c].astype(np.int64)
        elif df[c].dtype.kind == "f":
            df[c] = df[c].astype(np.float32)
        elif df[c].dtype.kind in "iu":
            lo, hi = df[c].min(), df[c].max()
            df[c] = df[c].astype(np.int32 if lo >= -(2**31) and hi < 2**31 else np.int64)
    return df


def main() -> None:
    day, grid_csv, trig_csv = sys.argv[1], Path(sys.argv[2]), Path(sys.argv[3])
    g = compact(pd.read_csv(grid_csv, engine="pyarrow"))
    g.to_parquet(grid_path(day), compression="zstd", index=False)
    t = compact(pd.read_csv(trig_csv, engine="pyarrow"))
    t.to_parquet(trig_path(day), compression="zstd", index=False)
    grid_csv.unlink()
    trig_csv.unlink()
    print(f"{day}: grid {g.shape}, triggers {t.shape}")


if __name__ == "__main__":
    main()

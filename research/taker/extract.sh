#!/usr/bin/env bash
# Stage 1: replay each day through the extractor (streamed, never decompressed to
# disk) and write grid_<day>.parquet + trig_<day>.parquet under $ORDERBOOK_DATA/taker.
#   research/taker/extract.sh 01302019 03272019 ...
# Lockbox days are refused unless LOCKBOX_EVAL=1 (set only by research/eval_lockbox.sh).
set -euo pipefail
cd "$(dirname "$0")/../.."
DATA=${ORDERBOOK_DATA:-/Users/zaneyu/orderbook-data}
PY=research/.venv/bin/python
mkdir -p "$DATA/taker"
make -s tools >/dev/null
for DAY in "$@"; do
  case "$DAY" in 10302019|01302020)
    [ "${LOCKBOX_EVAL:-0}" = 1 ] || { echo "refusing lockbox day $DAY" >&2; exit 3; } ;;
  esac
  [ -f "$DATA/taker/grid_$DAY.parquet" ] && { echo "$DAY: already extracted"; continue; }
  GZ="$DATA/$DAY.NASDAQ_ITCH50.gz"
  G="$DATA/taker/grid_$DAY.csv"; T="$DATA/taker/trig_$DAY.csv"
  gunzip -c "$GZ" | ./features --probe-us 50,1000 --triggers "$T" \
      --trig-us 0,50,1000,100000,1000000,5000000,10000000,30000000 --trig-min-bucket 6 \
      --out "$G" -
  $PY research/taker/to_parquet.py "$DAY" "$G" "$T"
done

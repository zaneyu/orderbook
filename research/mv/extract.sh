#!/usr/bin/env bash
# Stage 1: merged Nasdaq + BX + PSX replay per day (streamed from the .gz files, never
# decompressed to disk) -> grid / stale / qi / clock parquet under $ORDERBOOK_DATA/mv.
#   research/mv/extract.sh 01302019 03272019 ...
# Lockbox days are refused unless LOCKBOX_EVAL=1 (set only by research/eval_mv_lockbox.sh).
set -euo pipefail
cd "$(dirname "$0")/../.."
DATA=${ORDERBOOK_DATA:-/Users/zaneyu/orderbook-data}
PY=research/.venv/bin/python
mkdir -p "$DATA/mv"
make -s tools >/dev/null
for DAY in "$@"; do
  case "$DAY" in 10302019|01302020)
    [ "${LOCKBOX_EVAL:-0}" = 1 ] || { echo "refusing lockbox day $DAY" >&2; exit 3; } ;;
  esac
  YMD="${DAY:4:4}${DAY:0:4}"
  O="$DATA/mv/tmp_$DAY"
  # H4: BX as the reference book (venue order BX, NASDAQ, PSX): stale quotes after BX moves
  if [ ! -f "$DATA/mv/stalebx_$DAY.parquet" ]; then
    ./mv_study --venue "BX=$DATA/bx/$YMD.BX_ITCH_50.gz" --venue "NASDAQ=$DATA/$DAY.NASDAQ_ITCH50.gz" \
        --venue "PSX=$DATA/psx/$YMD.PSX_ITCH_50.gz" --lat-us 0,50,1000 --mark-ms 100,1000,10000 \
        --stale "${O}_stalebx.csv" > "$DATA/mv/summary_bx_$DAY.txt"
    $PY research/mv/to_parquet.py "$DAY" "$O" stalebx
    rm -f "${O}_stalebx.csv"
  fi
  [ -f "$DATA/mv/stale_$DAY.parquet" ] && { echo "$DAY: already extracted"; continue; }
  ./mv_study --venue "NASDAQ=$DATA/$DAY.NASDAQ_ITCH50.gz" --venue "BX=$DATA/bx/$YMD.BX_ITCH_50.gz" \
      --venue "PSX=$DATA/psx/$YMD.PSX_ITCH_50.gz" --lat-us 0,50,1000 --mark-ms 100,1000,10000 \
      --grid "${O}_grid.csv" --stale "${O}_stale.csv" --qi "${O}_qi.csv" --clock "${O}_clock" \
      > "$DATA/mv/summary_$DAY.txt"
  $PY research/mv/to_parquet.py "$DAY" "$O"
  rm -f "${O}"_*.csv
  cat "$DATA/mv/summary_$DAY.txt"
done

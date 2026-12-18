#!/usr/bin/env bash
# Run the strategy grid (research/mm_grid.txt) on development days, in parallel.
#   research/mm_run.sh [day ...]        (default: the five dev days)
# Writes research/results/mm/grid_<day>.csv. Refuses the lockbox days.
set -euo pipefail
cd "$(dirname "$0")/.."
DATA=${ITCH_DIR:-/Users/zaneyu/orderbook-data}
DAYS=("$@")
[ ${#DAYS[@]} -gt 0 ] || DAYS=(01302019 03272019 07302019 08302019 12302019)
for d in "${DAYS[@]}"; do
  case "$d" in 10302019|01302020) echo "refusing lockbox day $d" >&2; exit 1;; esac
done
make -s tools
mkdir -p research/results/mm
pids=()
for d in "${DAYS[@]}"; do
  f="$DATA/$d.NASDAQ_ITCH50.gz"
  [ -f "$f" ] || { echo "missing $f" >&2; exit 1; }
  # pipefail: a truncated/corrupt .gz fails gunzip's CRC/length check and the day fails
  ( gunzip -c "$f" | ./mm_backtest --grid research/mm_grid.txt --lat 0,5,50,500 --day "$d" \
      --out "research/results/mm/grid_$d.csv" - > "research/results/mm/grid_$d.txt" ) &
  pids+=($!)
done
rc=0
for i in "${!pids[@]}"; do
  wait "${pids[$i]}" || { echo "FAILED: ${DAYS[$i]}" >&2; rm -f "research/results/mm/grid_${DAYS[$i]}.csv"; rc=1; }
done
[ $rc -eq 0 ] && echo "done: ${DAYS[*]}"
exit $rc

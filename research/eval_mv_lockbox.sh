#!/usr/bin/env bash
# Evaluate the frozen multi-venue configs (research/frozen_mv.json: H2 BX execution,
# H3 stale small-venue quotes, H4 stale Nasdaq quotes after BX moves) on the given days:
# merged Nasdaq + BX + PSX replay, then scoring, NO refitting or re-selection.
#   research/eval_mv_lockbox.sh 10302019 01302020
# Day format MMDDYYYY. Expects, under $ORDERBOOK_DATA (default /Users/zaneyu/orderbook-data):
#   <MMDDYYYY>.NASDAQ_ITCH50.gz, bx/<YYYYMMDD>.BX_ITCH_50.gz, psx/<YYYYMMDD>.PSX_ITCH_50.gz
set -euo pipefail
[ $# -ge 1 ] || { echo "usage: research/eval_mv_lockbox.sh MMDDYYYY [MMDDYYYY ...]" >&2; exit 2; }
cd "$(dirname "$0")/.."
export LOCKBOX_EVAL=1
DATA=${ORDERBOOK_DATA:-/Users/zaneyu/orderbook-data}
PY=research/.venv/bin/python
if [ ! -x "$PY" ]; then
  uv venv --python 3.12 research/.venv
  uv pip install --python "$PY" -r research/requirements.txt
fi
for DAY in "$@"; do
  [[ "$DAY" =~ ^[0-9]{8}$ ]] || { echo "bad day $DAY (want MMDDYYYY)" >&2; exit 2; }
  YMD="${DAY:4:4}${DAY:0:4}"
  for F in "$DATA/$DAY.NASDAQ_ITCH50.gz" "$DATA/bx/$YMD.BX_ITCH_50.gz" "$DATA/psx/$YMD.PSX_ITCH_50.gz"; do
    [ -f "$F" ] || { echo "missing $F" >&2; exit 1; }
  done
done
research/mv/extract.sh "$@"
$PY research/mv/eval_frozen.py "$@"

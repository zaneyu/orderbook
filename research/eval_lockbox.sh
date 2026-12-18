#!/usr/bin/env bash
# Evaluate the frozen taker strategy (research/frozen_taker.json + research/taker/frozen/)
# on the given days: extraction + feature build + prediction + backtest, NO refitting.
#   research/eval_lockbox.sh 10302019 01302020
# Expects $ORDERBOOK_DATA/<MMDDYYYY>.NASDAQ_ITCH50.gz (default /Users/zaneyu/orderbook-data).
set -euo pipefail
[ $# -ge 1 ] || { echo "usage: research/eval_lockbox.sh MMDDYYYY [MMDDYYYY ...]" >&2; exit 2; }
cd "$(dirname "$0")/.."
export LOCKBOX_EVAL=1
PY=research/.venv/bin/python
if [ ! -x "$PY" ]; then
  uv venv --python 3.12 research/.venv
  uv pip install --python "$PY" -r research/requirements.txt
fi
research/taker/extract.sh "$@"
for DAY in "$@"; do
  [ -f "${ORDERBOOK_DATA:-/Users/zaneyu/orderbook-data}/taker/feat_$DAY.parquet" ] || \
    $PY research/taker/build_features.py "$DAY"
done
$PY research/taker/eval_frozen.py "$@"

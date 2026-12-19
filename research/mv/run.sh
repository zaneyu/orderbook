#!/usr/bin/env bash
# Multi-venue study, one command per stage (dev days only; see research/MV_README.md).
#   research/mv/run.sh extract    # merged Nasdaq+BX+PSX replay -> parquet (~1.5 min/day)
#   research/mv/run.sh h1         # combined-book features + walk-forward/LODO models (~30 min)
#   research/mv/run.sh h2h3h4     # event-time backtests (~3 min)
#   research/mv/run.sh clock      # clock-sync check
#   research/mv/run.sh freeze     # research/frozen_mv.json
#   research/mv/run.sh report     # results/mv/report.md + figures/mv_*.png
#   research/mv/run.sh all
set -euo pipefail
cd "$(dirname "$0")/../.."
DAYS="01302019 03272019 07302019 08302019 12302019"
PY=research/.venv/bin/python
if [ ! -x "$PY" ]; then
  uv venv --python 3.12 research/.venv
  uv pip install --python "$PY" -r research/requirements.txt
fi
stage() {
  case "$1" in
    extract) research/mv/extract.sh $DAYS ;;
    h1) $PY research/mv/h1.py features $DAYS
        $PY research/mv/h1.py models --scheme wf
        $PY research/mv/h1.py models --scheme lodo ;;
    h2h3h4) $PY research/mv/h3.py >/dev/null; $PY research/mv/h2.py; $PY research/mv/h4.py >/dev/null ;;
    clock) $PY research/mv/clock.py ;;
    freeze) $PY research/mv/freeze.py ;;
    report) $PY research/mv/report.py ;;
    all) for s in extract h1 h2h3h4 clock freeze report; do stage $s; done ;;
    *) echo "unknown stage $1" >&2; exit 2 ;;
  esac
}
stage "${1:?stage: extract|h1|h2h3h4|clock|freeze|report|all}"

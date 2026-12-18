#!/usr/bin/env bash
# Taker-signal study, one command per stage (dev days only; see research/README.md).
#   research/taker/run.sh extract    # ITCH -> grid/trigger parquet (≈1 min/day)
#   research/taker/run.sh features   # grid -> features + labels parquet
#   research/taker/run.sh models     # walk-forward + leave-one-day-out ridge / LightGBM
#   research/taker/run.sh strategies # taker backtests on walk-forward predictions
#   research/taker/run.sh freeze     # select + refit the frozen candidate on all dev days
#   research/taker/run.sh report     # tables (results/taker/report.md) + figures
#   research/taker/run.sh all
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
    extract) research/taker/extract.sh $DAYS ;;
    features) $PY research/taker/build_features.py $DAYS ;;
    models) $PY research/taker/models.py --scheme wf
            $PY research/taker/models.py --scheme lodo --lgbm-sets ALL ;;
    strategies) $PY research/taker/strategy.py ;;
    freeze) $PY research/taker/freeze.py ;;
    report) $PY research/taker/report.py ;;
    all) for s in extract features models strategies freeze report; do stage $s; done ;;
    *) echo "unknown stage $1" >&2; exit 2 ;;
  esac
}
stage "${1:?stage: extract|features|models|strategies|freeze|report|all}"

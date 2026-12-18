#!/usr/bin/env bash
# One-command reproduction: build the extractor, write the 100 ms feature grid next to
# the ITCH file (skipped if present), set up the venv, run the study.
#   research/run.sh /path/to/12302019.NASDAQ_ITCH50.gz
set -euo pipefail
DAY=${1:?usage: research/run.sh /path/to/MMDDYYYY.NASDAQ_ITCH50.gz}
cd "$(dirname "$0")/.."
CSV="$(dirname "$DAY")/features_$(basename "$DAY" .NASDAQ_ITCH50.gz)_100ms.csv"
make tools
[ -f "$CSV" ] || gunzip -c "$DAY" | ./features --out "$CSV" -
if [ ! -x research/.venv/bin/python ]; then
  uv venv --python 3.12 research/.venv
  uv pip install --python research/.venv/bin/python -r research/requirements.txt
fi
mkdir -p research/results
research/.venv/bin/python research/ofi_study.py --csv "$CSV" | tee research/results/report.txt

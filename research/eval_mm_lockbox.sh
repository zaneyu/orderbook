#!/usr/bin/env bash
# Evaluate the FROZEN market-making config (research/frozen_mm.cfg) on held-out days,
# with no parameter changes. Also runs the fixed naive baseline for reference.
#   research/eval_mm_lockbox.sh 10302019 01302020
# Data: $ITCH_DIR/<MMDDYYYY>.NASDAQ_ITCH50.gz (default /Users/zaneyu/orderbook-data),
# streamed with gunzip -c. Output: research/results/mm_lockbox/<day>.csv + a table.
set -euo pipefail
cd "$(dirname "$0")/.."
[ $# -gt 0 ] || { echo "usage: $0 MMDDYYYY [MMDDYYYY ...]" >&2; exit 2; }
DATA=${ITCH_DIR:-/Users/zaneyu/orderbook-data}
CFG=research/frozen_mm.cfg
SPEC=$(sed -n 's/^spec=//p' "$CFG")
SYMBOLS=$(sed -n 's/^symbols=//p' "$CFG")
LATS=$(sed -n 's/^lat_sweep=//p' "$CFG")
PRIMARY=$(sed -n 's/^primary_lat=//p' "$CFG")
BASELINE=$(sed -n 's/^baseline=//p' "$CFG")
SIM_ARGS=$(sed -n 's/^sim_args=//p' "$CFG")
[ -n "$SPEC" ] && [ -n "$SYMBOLS" ] && [ -n "$LATS" ] && [ -n "$PRIMARY" ] || { echo "bad $CFG" >&2; exit 1; }
make -s tools
OUT=research/results/mm_lockbox
mkdir -p "$OUT"
pids=()
for d in "$@"; do
  f="$DATA/$d.NASDAQ_ITCH50.gz"
  [ -f "$f" ] || { echo "missing $f" >&2; exit 1; }
  # shellcheck disable=SC2086  # SIM_ARGS is a list of flags
  ( gunzip -c "$f" | ./mm_backtest --spec "$SPEC" --spec "$BASELINE" --symbols "$SYMBOLS" \
      --lat "$LATS" $SIM_ARGS --day "$d" --out "$OUT/$d.csv" - > "$OUT/$d.txt" ) &
  pids+=($!)
done
for p in "${pids[@]}"; do wait "$p" || { echo "a day failed (corrupt/truncated input?)" >&2; exit 1; }; done
python3 - "$PRIMARY" "$OUT" "$@" <<'PY'
import csv, sys, math
primary, out, days = float(sys.argv[1]), sys.argv[2], sys.argv[3:]
rows = [r for d in days for r in csv.DictReader(open(f"{out}/{d}.csv"))]
agg = {}
for r in rows:
    k = (r["name"], float(r["lat_us"]), r["day"])
    a = agg.setdefault(k, dict.fromkeys(["net", "spread", "rebate", "as_1s", "as_60s", "inv_pnl", "take_cost", "take_fee", "sh", "fills"], 0.0))
    for c in ["net", "spread", "rebate", "as_1s", "as_60s", "inv_pnl", "take_cost", "take_fee"]:
        a[c] += float(r[c])
    a["sh"] += float(r["buy_sh"]) + float(r["sell_sh"])
    a["fills"] += float(r["n_fills"])
names = sorted({k[0] for k in agg})
lats = sorted({k[1] for k in agg})
print(f"\nPer day ($; 100-share clips; one-sided fills; rebate in cfg defaults):")
print(f"{'name':<28}{'lat_us':>7}{'day':>10}{'fills':>8}{'shares':>10}{'spread':>10}{'rebate':>9}{'as_60s':>10}{'inv_pnl':>10}{'take':>8}{'net':>10}")
for n in names:
    for l in lats:
        for d in days:
            a = agg.get((n, l, d))
            if a:
                print(f"{n:<28}{l:>7g}{d:>10}{a['fills']:>8.0f}{a['sh']:>10.0f}{a['spread']:>10.1f}{a['rebate']:>9.1f}{a['as_60s']:>10.1f}{a['inv_pnl']:>10.1f}{a['take_cost']-a['take_fee']:>8.1f}{a['net']:>10.1f}")
print("\nSummary (mean net $/day across the given days):")
for n in names:
    for l in lats:
        x = [agg[(n, l, d)]["net"] for d in days if (n, l, d) in agg]
        m = sum(x) / len(x)
        sd = math.sqrt(sum((v - m) ** 2 for v in x) / (len(x) - 1)) if len(x) > 1 else float("nan")
        tag = "  <- frozen claim" if l == primary and n != "baseline_naive" else ""
        print(f"  {n:<28} lat {l:>5g} us: mean {m:>9.1f}  sd {sd:>8.1f}  days>0 {sum(v > 0 for v in x)}/{len(x)}{tag}")
PY

#!/usr/bin/env bash
# PerfGuard timing gate: time two builds of perfguard on one pinned core and
# compare them (scripts/perfguard_compare.py).
#
#   bench/perfguard_timing.sh BASE_PERFGUARD HEAD_PERFGUARD ITCH_FILE [OUT_DIR]
#
# Rounds alternate base, head, head, base, ... so slow drift in the machine
# (frequency, other tenants) lands on both builds alike. Each round is one
# `perfguard run` of RUNS runs. Meant for a pinned Linux host (the EC2
# workflow's mode=perfguard); on a laptop the numbers mean little.
#
# Environment: ROUNDS=4 RUNS=3 CPU=<second physical core of socket 0>
set -euo pipefail

BASE=$1 HEAD=$2 FILE=$3
OUT=${4:-perfguard_timing}
ROUNDS=${ROUNDS:-4}
RUNS=${RUNS:-3}
if [ -z "${CPU:-}" ]; then
  if command -v lscpu >/dev/null; then
    mapfile -t CORES < <(lscpu -p=CPU,CORE,SOCKET | grep -v '^#' | awk -F, '$3==0 && !seen[$2]++ {print $1}')
    CPU=${CORES[1]:-0}
  else
    CPU=-1  # no pinning (macOS)
  fi
fi
mkdir -p "$OUT"
echo "rounds $ROUNDS x $RUNS runs per build, pinned to CPU $CPU" | tee "$OUT/setup.txt"

for r in $(seq 1 "$ROUNDS"); do
  if [ $((r % 2)) -eq 1 ]; then order="base head"; else order="head base"; fi
  for which in $order; do
    bin=$BASE
    [ "$which" = head ] && bin=$HEAD
    "$bin" run "$FILE" --runs "$RUNS" --warmup 1000000 --cpu "$CPU" --json "$OUT/${which}_$r.json" \
      > "$OUT/${which}_$r.txt" 2>&1 || { cat "$OUT/${which}_$r.txt"; exit 2; }
    echo "round $r $which: $(grep -E '^ +p50_ns' "$OUT/${which}_$r.txt" | awk '{print "p50 median " $2 " ns"}')"
  done
done

python3 scripts/perfguard_compare.py --base "$OUT"/base_*.json --head "$OUT"/head_*.json --md "$OUT/SUMMARY.md"

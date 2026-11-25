#!/usr/bin/env bash
# PerfGuard instruction-count gate: run `perfguard count` under Cachegrind for
# two builds (base and head) on the same input, and fail if head executes more
# than THRESHOLD percent more instructions in the book replay.
#
#   bench/cachegrind_gate.sh BASE_PERFGUARD HEAD_PERFGUARD ITCH_FILE [THRESHOLD_PCT]
#
# Instruction counts (Cachegrind's "I refs") do not depend on the machine's
# load or clock speed, so unlike timings they can gate on a shared CI runner;
# both builds run in the same job, on the same compiler and the same input.
# Prints a Markdown report; exit 0 = pass, 1 = regression, 2 = usage or error.
set -euo pipefail

BASE=$1 HEAD=$2 FILE=$3
THRESHOLD=${4:-1.0}
command -v valgrind >/dev/null || { echo "valgrind not installed" >&2; exit 2; }

count() {  # binary -> "I refs" of the instrumented replay, and the work it reports
  local out
  out=$(valgrind --tool=cachegrind --cache-sim=no --instr-at-start=no --cachegrind-out-file=/dev/null \
          "$1" count "$FILE" 2>&1) || { echo "$out" >&2; return 1; }
  grep -q "client requests: yes" <<< "$out" || { echo "$1 was built without Valgrind's headers" >&2; return 1; }
  local irefs work
  irefs=$(grep -E "I[[:space:]]+refs:" <<< "$out" | tail -1 | sed -E 's/.*refs:[[:space:]]*//; s/,//g')
  work=$(grep "^count:" <<< "$out")
  echo "$irefs|$work"
}

base=$(count "$BASE")
head=$(count "$HEAD")
b_ir=${base%%|*} h_ir=${head%%|*}
b_work=${base#*|} h_work=${head#*|}

echo "## PerfGuard instruction count (Cachegrind)"
echo
echo "| Build | Instructions (book replay after warmup) | Per book message |"
echo "|---|---:|---:|"
book=$(sed -E 's/.* ([0-9]+) book messages.*/\1/' <<< "$h_work")
printf '| base | %s | %.1f |\n' "$(printf "%'d" "$b_ir")" "$(echo "$b_ir / $book" | bc -l)"
printf '| head | %s | %.1f |\n' "$(printf "%'d" "$h_ir")" "$(echo "$h_ir / $book" | bc -l)"
change=$(echo "100 * ($h_ir - $b_ir) / $b_ir" | bc -l)
printf '\nChange: **%+.2f%%** (gate: more than +%s%% fails)\n\n' "$change" "$THRESHOLD"
echo "Input: \`$(basename "$FILE")\`, $h_work"

if [ "$b_work" != "$h_work" ]; then
  echo
  echo "**FAIL**: base and head did different work, so their counts are not comparable:"
  echo "base: $b_work"
  echo "head: $h_work"
  exit 1
fi
if (( $(echo "$change > $THRESHOLD" | bc -l) )); then
  echo
  echo "**FAIL**: the book replay executes ${change%.*}% more instructions than base."
  exit 1
fi
echo
echo "**PASS**"

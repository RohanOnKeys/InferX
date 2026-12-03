#!/bin/bash
# Summarize a stage 2 cost job (stage2_cost.sbatch): per sweep point, the
# count, min, median and max of
#   H7: run time of the segments (G4a line, ms) and the longest snapshot (us)
#   H6: kill to detection and kill to the next commit (ms), and the rollback
# plus the gate results of every point.
#
#   bash experiments/02_stateful_stencil/cost_summary.sh stage2_cost_<job>.out

set -euo pipefail
LOG=$1

stats() {   # input: "<label> <value>" lines; output: one line per label
  sort -k1,1 -k2,2n | awk '{a[$1] = a[$1] " " $2}
    END {for (l in a) {n = split(a[l], v, " ")
      med = (n % 2) ? v[(n + 1) / 2] : (v[n / 2] + v[n / 2 + 1]) / 2
      printf "%s n=%d min=%s median=%.1f max=%s\n", l, n, v[1], med, v[n]}}' | sort -V
}
field() {   # $1 probe name: "<label> <t_ms>"
  grep -h '^R:' "$LOG" | grep " probe=$1 " | sed 's/^R: scenario=\([^ ]*\) .* t_ms=\([^ ]*\)$/\1 \2/'
}

grep -E '^=== (identity|linked|done)|FAILED' "$LOG"
echo "--- trials"
grep RESULT "$LOG" | awk '{print $NF, $(NF-1)}' | sort | uniq -c
echo "--- gates per point"
grep -h '^R:' "$LOG" | grep -E ' probe=G[0-9a]+ ' | sed 's/^R: //' | awk '{print $1, $3, $5}' | sed 's/result=pass_.*/result=pass/' | sort -V | uniq -c
echo "--- H7: run time of the segments, ms"
field G4a | grep '^H7' | stats
echo "--- H7: longest snapshot per run, us"
grep -h '^R:' "$LOG" | grep ' probe=snapshot ' | grep 'scenario=H7' \
  | sed 's/^R: scenario=\([^ ]*\) .*max_us=\([0-9]*\).*/\1 \2/' | stats
echo "--- H7: segments committed"
grep -h '^R:' "$LOG" | grep ' probe=segments ' | grep 'scenario=H7' | sed 's/^R: //' | awk '{print $1, $5}' | sort -V | uniq -c
echo "--- H6: kill to detection, ms"
grep -h '^R:' "$LOG" | grep ' probe=detect.slot0 ' | grep 'scenario=H6' \
  | sed 's/^R: scenario=\([^ ]*\) .* t_ms=\([^ ]*\)$/\1 \2/' | stats
echo "--- H6: kill to next commit, ms"
field recovery | grep '^H6' | stats
echo "--- H6: rollback"
grep -h '^R:' "$LOG" | grep ' probe=rollback ' | grep 'scenario=H6' | sed 's/^R: //' | awk '{print $1, $5}' | sort -V | uniq -c

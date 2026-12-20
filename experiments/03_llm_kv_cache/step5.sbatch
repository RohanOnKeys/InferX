#!/bin/bash
#SBATCH --job-name=inferx-s3f
#SBATCH --partition=medusa
#SBATCH --nodes=1
#SBATCH --exclusive
#SBATCH --time=04:00:00
#SBATCH --output=stage3_step5_%j.out
#
# Stage 3, step 5: the failure matrix. Engines are killed or frozen while they
# hold sessions; each failure with recovery by recompute (R1) and by snapshot
# (R2). Plan sections 9.7 and 9.11.
# Uses the same engine checkout as c3.sbatch. Submit from the repository root
# after sourcing bench/setup/rostam_env.sh:
#   sbatch experiments/03_llm_kv_cache/step5.sbatch
# Optional: RUNS (default 2, the smoke run; full run 30), CASES (default: all),
# RUNNER (run_cluster.sh on one node, or run_cluster_nodes.sh with --nodes=3),
# MODEL, ENGINE_SRC, ENGINE_COMMIT, and the process layout in run_cluster.sh
# (ENGINES, SPARES, HPX_THREADS, COMPUTE).

cd "${SLURM_SUBMIT_DIR:-$PWD}"
. bench/setup/rostam_env.sh   # before set -u: Lmod is not -u safe
set -uo pipefail
: "${HPX_INSTALL:?set HPX_INSTALL to a supervision-enabled HPX install}"

E=experiments/03_llm_kv_cache
ENGINE_SRC=${ENGINE_SRC:-/work/$USER/src/llama-hpx-inferx}
ENGINE_COMMIT=${ENGINE_COMMIT:-d85932075cf6b3e256236dd1c69f72899088aed0}
export MODEL=${MODEL:-/work/$USER/models/smollm2-360m-instruct-q8_0.gguf}
export COMPUTE=${COMPUTE:-6}
N=${RUNS:-2}
RUNNER=${RUNNER:-run_cluster.sh}
# F6 needs snapshots, so it has no R1 case.
CASES=${CASES:-F0_R1 F0_R2 F1_R1 F1_R2 F2_R1 F2_R2 F3_R1 F3_R2 F4_R1 F4_R2 F6_R2 F7_R1 F7_R2}

echo "=== identity: job=${SLURM_JOB_ID:-none} node=$(hostname) nodes=${SLURM_JOB_NODELIST:-} runner=$RUNNER commit=$(git rev-parse --short HEAD) hpx_install=$HPX_INSTALL"
echo "=== engine: src=$ENGINE_SRC head=$(git -C "$ENGINE_SRC" rev-parse HEAD 2>/dev/null) model=$MODEL runs=$N"
[ "$(git -C "$ENGINE_SRC" rev-parse HEAD 2>/dev/null)" = "$ENGINE_COMMIT" ] \
  || { echo "ENGINE COMMIT MISMATCH: expected $ENGINE_COMMIT"; exit 10; }
[ -f "$MODEL" ] || { echo "MODEL MISSING: $MODEL"; exit 10; }

# The build directory of c3.sbatch: same engine, so llama.cpp is built once.
# Do not run two of these jobs at the same time.
B=$E/build_c3_$(echo "$HPX_INSTALL" | md5sum | cut -c1-8)
cmake -S $E -B $B -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_PREFIX_PATH="$HPX_INSTALL" -DENGINE_SRC="$ENGINE_SRC" \
  || { echo "CONFIGURE FAILED"; exit 11; }
cmake --build $B -j"$(nproc)" --target session_handover session_cluster logit_gap \
  || { echo "BUILD FAILED"; exit 12; }

OUT=$PWD/$E/_runs/${SLURM_JOB_ID:-local}
export REF=$OUT/reference SESSIONS=$PWD/$E/sessions.txt
mkdir -p "$REF"
LOG=$OUT/step5.log
: > "$LOG"

# The uninterrupted run on one engine.
timeout 600 $B/session_handover --role donor --dir "$REF" --model "$MODEL" \
  --sessions "$SESSIONS" --threads "$COMPUTE" > "$OUT/reference.log" 2>&1 \
  || { echo "REFERENCE FAILED"; tail -n 20 "$OUT/reference.log"; exit 13; }
rm -f "$REF"/*.kv

for ((r = 0; r < N; r++)); do
  for c in $CASES; do
    bash $E/"$RUNNER" "$PWD/$B/session_cluster" "$OUT" "$c" "$r" "$LOG" 2>> "$OUT/runner.err"
    echo "=== $(tail -n 1 "$LOG")"
  done
done

# How close the choice was at each distinct difference from the reference.
python3 $E/step5_summary.py points "$LOG" > "$OUT/points.txt"
: > "$OUT/gaps.txt"
if [ -s "$OUT/points.txt" ]; then
  timeout 1800 $B/logit_gap --ref "$REF" --points "$OUT/points.txt" --model "$MODEL" \
    --sessions "$SESSIONS" --threads "$COMPUTE" > "$OUT/gaps.txt" 2> "$OUT/gaps.err" \
    || { echo "GAPS FAILED"; tail -n 5 "$OUT/gaps.txt" "$OUT/gaps.err"; }
fi

# shellcheck disable=SC2086
python3 $E/step5_summary.py table "$LOG" "$OUT/gaps.txt" "$N" $CASES
echo "=== rc=$?"
echo "=== done"

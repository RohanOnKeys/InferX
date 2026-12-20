#!/bin/bash
#SBATCH --job-name=inferx-s3l
#SBATCH --partition=medusa
#SBATCH --nodes=1
#SBATCH --exclusive
#SBATCH --time=04:00:00
#SBATCH --output=stage3_step6_%j.out
#
# Stage 3, step 6: recovery time and snapshot cost against session length.
# Every session starts with the first L tokens of a note (context.txt), for
# each L in LENGTHS. At each length: F2 with recompute (R1) and with snapshots
# (R2) for the recovery time (H10), and F0 with and without snapshots for their
# cost (H11). Plan sections 9.9 and 9.11.
# Uses the same engine checkout as c3.sbatch. Submit from the repository root
# after sourcing bench/setup/rostam_env.sh:
#   sbatch experiments/03_llm_kv_cache/step6.sbatch
# Optional: RUNS (default 2, the smoke run; full run 10), LENGTHS (default
# "0 128 256 512 1024"), CASES (default "F0_R1 F0_R2 F2_R1 F2_R2"), MODEL,
# ENGINE_SRC, ENGINE_COMMIT, RUNNER (run_cluster.sh on one node, or
# run_cluster_nodes.sh with --nodes=3), and the process layout in run_cluster.sh.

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
LENGTHS=${LENGTHS:-0 128 256 512 1024}
CASES=${CASES:-F0_R1 F0_R2 F2_R1 F2_R2}
# Larger models take longer: recompute of two long sessions on a 4B model can
# exceed the 60 s default for one call.
export CALL_LIMIT_S=${CALL_LIMIT_S:-300} COORD_TIMEOUT_S=${COORD_TIMEOUT_S:-1800}

echo "=== identity: job=${SLURM_JOB_ID:-none} node=$(hostname) nodes=${SLURM_JOB_NODELIST:-} runner=$RUNNER commit=$(git rev-parse --short HEAD) hpx_install=$HPX_INSTALL"
echo "=== engine: src=$ENGINE_SRC head=$(git -C "$ENGINE_SRC" rev-parse HEAD 2>/dev/null) model=$MODEL runs=$N lengths=$LENGTHS call_limit_s=$CALL_LIMIT_S"
[ "$(git -C "$ENGINE_SRC" rev-parse HEAD 2>/dev/null)" = "$ENGINE_COMMIT" ] \
  || { echo "ENGINE COMMIT MISMATCH: expected $ENGINE_COMMIT"; exit 10; }
[ -f "$MODEL" ] || { echo "MODEL MISSING: $MODEL"; exit 10; }

# The build directory of c3.sbatch: same engine, so llama.cpp is built once.
# Do not run two of these jobs at the same time.
B=$E/build_c3_$(echo "$HPX_INSTALL" | md5sum | cut -c1-8)
cmake -S $E -B $B -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_PREFIX_PATH="$HPX_INSTALL" -DENGINE_SRC="$ENGINE_SRC" \
  || { echo "CONFIGURE FAILED"; exit 11; }
cmake --build $B -j"$(nproc)" --target session_handover session_cluster \
  || { echo "BUILD FAILED"; exit 12; }

OUT=$PWD/$E/_runs/${SLURM_JOB_ID:-local}
mkdir -p "$OUT"

# Per length: the fixtures with the note in front, and the uninterrupted run.
for L in $LENGTHS; do
  D=$OUT/L$L
  mkdir -p "$D/reference"
  { [ "$L" = 0 ] || echo "@context $L $PWD/$E/context.txt"; cat $E/sessions.txt; } > "$D/sessions.txt"
  : > "$D/run.log"
  timeout 900 $B/session_handover --role donor --dir "$D/reference" --model "$MODEL" \
    --sessions "$D/sessions.txt" --threads "$COMPUTE" > "$D/reference.log" 2>&1 \
    || { echo "REFERENCE FAILED for L=$L"; tail -n 20 "$D/reference.log"; exit 13; }
  rm -f "$D"/reference/*.kv
done

# Lengths and cases alternate, so that drift on the node spreads over all.
for ((r = 0; r < N; r++)); do
  for L in $LENGTHS; do
    for c in $CASES; do
      D=$OUT/L$L
      SESSIONS=$D/sessions.txt REF=$D/reference bash $E/"$RUNNER" \
        "$PWD/$B/session_cluster" "$D" "$c" "$r" "$D/run.log" 2>> "$OUT/runner.err"
      echo "=== L=$L $(tail -n 1 "$D/run.log")"
    done
  done
done

# shellcheck disable=SC2086
python3 $E/step6_summary.py "$OUT" "$N" $LENGTHS
echo "=== rc=$?"
echo "=== done"

#!/bin/bash
#SBATCH --job-name=inferx-s3c3
#SBATCH --partition=medusa
#SBATCH --nodes=1
#SBATCH --exclusive
#SBATCH --time=02:00:00
#SBATCH --output=stage3_c3_%j.out
#
# Stage 3, step 3 (C3 and C4): hand sessions over to a fresh engine in another
# process, from a KV snapshot and by recomputing. Plan section 9.11.
# Needs the engine with export_session and import_session, in its own checkout;
# experiments/03_llm_kv_cache/README.md has the commands.
# Submit from the repository root after sourcing bench/setup/rostam_env.sh:
#   sbatch experiments/03_llm_kv_cache/c3.sbatch
# Optional: RUNS (default 2, the smoke run; full run 30), THREADS (default 8),
# MODEL, ENGINE_SRC, ENGINE_COMMIT, PROC_TIMEOUT_S (default 600 per process).

cd "${SLURM_SUBMIT_DIR:-$PWD}"
. bench/setup/rostam_env.sh   # before set -u: Lmod is not -u safe
set -uo pipefail
: "${HPX_INSTALL:?set HPX_INSTALL to a supervision-enabled HPX install}"

E=experiments/03_llm_kv_cache
ENGINE_SRC=${ENGINE_SRC:-/work/$USER/src/llama-hpx-inferx}
ENGINE_COMMIT=${ENGINE_COMMIT:-d85932075cf6b3e256236dd1c69f72899088aed0}
MODEL=${MODEL:-/work/$USER/models/smollm2-360m-instruct-q8_0.gguf}
N=${RUNS:-2}

echo "=== identity: job=${SLURM_JOB_ID:-none} node=$(hostname) commit=$(git rev-parse --short HEAD) hpx_install=$HPX_INSTALL"
echo "=== engine: src=$ENGINE_SRC head=$(git -C "$ENGINE_SRC" rev-parse HEAD 2>/dev/null) model=$MODEL runs=$N"
[ "$(git -C "$ENGINE_SRC" rev-parse HEAD 2>/dev/null)" = "$ENGINE_COMMIT" ] \
  || { echo "ENGINE COMMIT MISMATCH: expected $ENGINE_COMMIT"; exit 10; }
[ -f "$MODEL" ] || { echo "MODEL MISSING: $MODEL"; exit 10; }

# One build directory per HPX install, apart from the one c2.sbatch uses.
B=$E/build_c3_$(echo "$HPX_INSTALL" | md5sum | cut -c1-8)
cmake -S $E -B $B -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_PREFIX_PATH="$HPX_INSTALL" -DENGINE_SRC="$ENGINE_SRC" \
  || { echo "CONFIGURE FAILED"; exit 11; }
cmake --build $B -j"$(nproc)" --target session_handover \
  || { echo "BUILD FAILED"; exit 12; }

OUT=$E/_runs/${SLURM_JOB_ID:-local}
mkdir -p "$OUT"
LOG=$OUT/c3.log
: > "$LOG"
D=$(mktemp -d "${TMPDIR:-/tmp}/inferx-c3-XXXXXX")   # node-local, snapshots
trap 'rm -rf "$D"' EXIT

run_role() {   # run_role <donor|spare> <run>
  timeout "${PROC_TIMEOUT_S:-600}" $B/session_handover --role "$1" --run "$2" \
    --dir "$D" --model "$MODEL" --sessions $E/sessions.txt \
    --threads "${THREADS:-8}" >> "$LOG" 2>&1
  echo "PROC run=$2 role=$1 rc=$?" >> "$LOG"
}

for ((r = 0; r < N; r++)); do
  rm -f "$D"/*
  run_role donor "$r"
  [ "$r" -eq 0 ] && cp "$D/reference.txt" "$OUT/reference.txt"
  cmp -s "$D/reference.txt" "$OUT/reference.txt" && same=1 || same=0
  echo "REFERENCE run=$r same=$same" >> "$LOG"
  run_role spare "$r"
  echo "=== run $r: $(tail -n 1 "$LOG")"
done

grep -m 1 '^=== threads' "$LOG"
grep -E '^(DIFF|BAD|ERROR|ENGINE_ERROR)|hpx::|rc=[1-9]' "$LOG" | cut -c1-300 | head -n 40
python3 $E/c3_summary.py "$LOG" "$N"
echo "=== rc=$?"
echo "=== done"

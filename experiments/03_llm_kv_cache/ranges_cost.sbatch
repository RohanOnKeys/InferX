#!/bin/bash
#SBATCH --job-name=inferx-rcost
#SBATCH --partition=medusa
#SBATCH --nodes=1
#SBATCH --exclusive
#SBATCH --time=08:00:00
#SBATCH --output=stage3_ranges_cost_%j.out
#
# Cost of a turn's range part against session length: how long the engine is
# busy with export_range and how large the part is, next to the full snapshot.
# Every session starts with the first L tokens of a note (context.txt), for each
# L in LENGTHS. Run 0 of each length also rebuilds the sessions from their parts
# in a fresh engine, with all checks of ranges.sbatch.
# Uses the engine checkout and build directory of ranges.sbatch: do not run two
# of these jobs at the same time. Submit from the repository root after sourcing
# bench/setup/rostam_env.sh:
#   sbatch experiments/03_llm_kv_cache/ranges_cost.sbatch
# Optional: RUNS (default 2, the smoke run; full run 10), LENGTHS (default
# "0 128 256 512 1024"), MODELS (default SmolLM2-360M and Llama 3.2 3B),
# THREADS (default 8), ENGINE_SRC, ENGINE_COMMIT, PROC_TIMEOUT_S (default 1800).

cd "${SLURM_SUBMIT_DIR:-$PWD}"
. bench/setup/rostam_env.sh   # before set -u: Lmod is not -u safe
set -uo pipefail
: "${HPX_INSTALL:?set HPX_INSTALL to a supervision-enabled HPX install}"

E=experiments/03_llm_kv_cache
ENGINE_SRC=${ENGINE_SRC:-/work/$USER/src/llama-hpx-ranges}
ENGINE_COMMIT=${ENGINE_COMMIT:-cf40f8f4ea801acbe8354a57f58b55db18d682b2}
MODELS=${MODELS:-/work/$USER/models/smollm2-360m-instruct-q8_0.gguf /work/$USER/models/Llama-3.2-3B-Instruct-Q8_0.gguf}
LENGTHS=${LENGTHS:-0 128 256 512 1024}
N=${RUNS:-2}

echo "=== identity: job=${SLURM_JOB_ID:-none} node=$(hostname) commit=$(git rev-parse --short HEAD) hpx_install=$HPX_INSTALL"
echo "=== engine: src=$ENGINE_SRC head=$(git -C "$ENGINE_SRC" rev-parse HEAD 2>/dev/null) runs=$N lengths=$LENGTHS"
[ "$(git -C "$ENGINE_SRC" rev-parse HEAD 2>/dev/null)" = "$ENGINE_COMMIT" ] \
  || { echo "ENGINE COMMIT MISMATCH: expected $ENGINE_COMMIT"; exit 10; }
for m in $MODELS; do
  [ -f "$m" ] || { echo "MODEL MISSING: $m"; exit 10; }
done

B=$E/build_ranges_$(echo "$HPX_INSTALL" | md5sum | cut -c1-8)
cmake -S $E -B $B -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_PREFIX_PATH="$HPX_INSTALL" -DENGINE_SRC="$ENGINE_SRC" \
  || { echo "CONFIGURE FAILED"; exit 11; }
cmake --build $B -j"$(nproc)" --target session_ranges \
  || { echo "BUILD FAILED"; exit 12; }

OUT=$PWD/$E/_runs/${SLURM_JOB_ID:-local}
D=$(mktemp -d "${TMPDIR:-/tmp}/inferx-rcost-XXXXXX") \
  || { echo "NO TEMP DIRECTORY"; exit 13; }   # node-local, parts
trap 'rm -rf "${D:?}"' EXIT
echo "=== parts in $D: $(df -h "$D" | tail -n 1)"

run_role() {   # run_role <donor|spare> <run> <model> <case dir> <write>
  timeout "${PROC_TIMEOUT_S:-1800}" $B/session_ranges --role "$1" --run "$2" \
    --dir "$D" --model "$3" --sessions "$4/sessions.txt" --write "$5" \
    --threads "${THREADS:-8}" >> "$4/run.log" 2>&1
  echo "PROC run=$2 role=$1 rc=$?" >> "$4/run.log"
}

for m in $MODELS; do
  for ((r = 0; r < N; r++)); do
    for L in $LENGTHS; do
      C=$OUT/$(basename "$m" .gguf)/L$L
      if [ "$r" -eq 0 ]; then
        mkdir -p "$C"
        { [ "$L" = 0 ] || echo "@context $L $PWD/$E/context.txt"; cat $E/sessions.txt; } > "$C/sessions.txt"
        : > "$C/run.log"
      fi
      rm -f "${D:?}"/*
      [ "$r" -eq 0 ] && write=1 || write=0
      run_role donor "$r" "$m" "$C" $write
      [ "$r" -eq 0 ] && cp "$D/reference.txt" "$C/reference.txt"
      cmp -s "$D/reference.txt" "$C/reference.txt" && same=1 || same=0
      echo "REFERENCE run=$r same=$same" >> "$C/run.log"
      [ "$r" -eq 0 ] && run_role spare "$r" "$m" "$C" 1
      echo "=== $(basename "$m" .gguf) L=$L run=$r same=$same $(grep '^PROC' "$C/run.log" | tail -n 1) at ${SECONDS}s"
    done
  done
done

grep -rhE '^(DIFF|BAD|ERROR|ENGINE_ERROR)|rc=[1-9]|refused=0|untouched=0|equal_state=0|snapshot_equal=0|merged_equal=0' \
  "$OUT" --include=run.log | cut -c1-300 | head -n 40
python3 $E/ranges_cost_summary.py "$OUT" "$N"
echo "=== rc=$?"
echo "=== done"

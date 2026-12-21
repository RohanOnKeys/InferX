#!/bin/bash
#SBATCH --job-name=inferx-ranges
#SBATCH --partition=medusa
#SBATCH --nodes=1
#SBATCH --exclusive
#SBATCH --time=02:00:00
#SBATCH --output=stage3_ranges_%j.out
#
# Session ranges: export a session's KV state in one part per turn and rebuild
# it from the parts in a fresh engine in another process.
# experiments/03_llm_kv_cache/README.md, "Session ranges", has the setup.
# Needs the engine with export_range and the import calls, in its own checkout.
# Submit from the repository root after sourcing bench/setup/rostam_env.sh:
#   sbatch experiments/03_llm_kv_cache/ranges.sbatch
# Optional: RUNS (default 2, the smoke run; full run 30), THREADS (default 8),
# MODEL, ENGINE_SRC, ENGINE_COMMIT, PROC_TIMEOUT_S (default 600 per process).

cd "${SLURM_SUBMIT_DIR:-$PWD}"
. bench/setup/rostam_env.sh   # before set -u: Lmod is not -u safe
set -uo pipefail
: "${HPX_INSTALL:?set HPX_INSTALL to a supervision-enabled HPX install}"

E=experiments/03_llm_kv_cache
ENGINE_SRC=${ENGINE_SRC:-/work/$USER/src/llama-hpx-ranges}
ENGINE_COMMIT=${ENGINE_COMMIT:-cf40f8f4ea801acbe8354a57f58b55db18d682b2}
MODEL=${MODEL:-/work/$USER/models/smollm2-360m-instruct-q8_0.gguf}
N=${RUNS:-2}

echo "=== identity: job=${SLURM_JOB_ID:-none} node=$(hostname) commit=$(git rev-parse --short HEAD) hpx_install=$HPX_INSTALL"
echo "=== engine: src=$ENGINE_SRC head=$(git -C "$ENGINE_SRC" rev-parse HEAD 2>/dev/null) model=$MODEL runs=$N"
[ "$(git -C "$ENGINE_SRC" rev-parse HEAD 2>/dev/null)" = "$ENGINE_COMMIT" ] \
  || { echo "ENGINE COMMIT MISMATCH: expected $ENGINE_COMMIT"; exit 10; }
[ -f "$MODEL" ] || { echo "MODEL MISSING: $MODEL"; exit 10; }

# Its own build directory: the engine checkout differs from the one the
# build_c3_ directory was configured with.
B=$E/build_ranges_$(echo "$HPX_INSTALL" | md5sum | cut -c1-8)
cmake -S $E -B $B -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_PREFIX_PATH="$HPX_INSTALL" -DENGINE_SRC="$ENGINE_SRC" \
  || { echo "CONFIGURE FAILED"; exit 11; }
cmake --build $B -j"$(nproc)" --target session_ranges llama-hpx-session-parts-test \
  || { echo "BUILD FAILED"; exit 12; }

OUT=$E/_runs/${SLURM_JOB_ID:-local}
mkdir -p "$OUT"
LOG=$OUT/ranges.log
: > "$LOG"

# The part format alone, without a model.
T=$(find $B -name llama-hpx-session-parts-test -type f | head -n 1)
[ -n "$T" ] || { echo "UNIT TEST BINARY MISSING"; exit 12; }
"$T" >> "$LOG" 2>&1
echo "=== unit test: rc=$? $(grep '^SESSION_PARTS_TEST' "$LOG")"
grep '^CHECK .* ok=0' "$LOG" | head -n 20

D=$(mktemp -d "${TMPDIR:-/tmp}/inferx-ranges-XXXXXX")   # node-local, parts
trap 'rm -rf "$D"' EXIT

run_role() {   # run_role <donor|spare> <run>
  timeout "${PROC_TIMEOUT_S:-600}" $B/session_ranges --role "$1" --run "$2" \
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
grep -m 1 '^=== part layout' "$LOG"
grep -E '^(DIFF|BAD|ERROR|ENGINE_ERROR)|hpx::|rc=[1-9]|refused=0|untouched=0|equal_state=0' "$LOG" | cut -c1-300 | head -n 40
grep -m 15 '^REFUSE run=0' "$LOG" | cut -c1-300
python3 $E/ranges_summary.py "$LOG" "$N"
echo "=== rc=$?"
echo "=== done"

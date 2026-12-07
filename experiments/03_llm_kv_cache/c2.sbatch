#!/bin/bash
#SBATCH --job-name=inferx-s3c2
#SBATCH --partition=medusa
#SBATCH --nodes=1
#SBATCH --exclusive
#SBATCH --time=02:00:00
#SBATCH --output=stage3_c2_%j.out
#
# Stage 3, step 2 (C2): run the same sessions on one engine RUNS times alone
# and RUNS times together, and compare the tokens. Plan section 9.11.
# Submit from the repository root after sourcing bench/setup/rostam_env.sh:
#   sbatch experiments/03_llm_kv_cache/c2.sbatch
# Optional: RUNS (default 2, the smoke run; full run 30), THREADS (default 8),
# MODEL, ENGINE_SRC, ENGINE_COMMIT, RUN_TIMEOUT_S (default 5400).

cd "${SLURM_SUBMIT_DIR:-$PWD}"
. bench/setup/rostam_env.sh   # before set -u: Lmod is not -u safe
set -uo pipefail
: "${HPX_INSTALL:?set HPX_INSTALL to a supervision-enabled HPX install}"

E=experiments/03_llm_kv_cache
ENGINE_SRC=${ENGINE_SRC:-/work/$USER/src/llama-hpx}
ENGINE_COMMIT=${ENGINE_COMMIT:-d6a73699c7a17ffa5008ff6d20e5cf8294cb7f2f}
MODEL=${MODEL:-/work/$USER/models/smollm2-360m-instruct-q8_0.gguf}

echo "=== identity: job=${SLURM_JOB_ID:-none} node=$(hostname) commit=$(git rev-parse --short HEAD) hpx_install=$HPX_INSTALL"
echo "=== engine: src=$ENGINE_SRC head=$(git -C "$ENGINE_SRC" rev-parse HEAD 2>/dev/null) model=$MODEL"
[ "$(git -C "$ENGINE_SRC" rev-parse HEAD 2>/dev/null)" = "$ENGINE_COMMIT" ] \
  || { echo "ENGINE COMMIT MISMATCH: expected $ENGINE_COMMIT"; exit 10; }
[ -f "$MODEL" ] || { echo "MODEL MISSING: $MODEL"; exit 10; }

B=$E/build_$(echo "$HPX_INSTALL" | md5sum | cut -c1-8)   # one per HPX install
cmake -S $E -B $B -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_PREFIX_PATH="$HPX_INSTALL" -DENGINE_SRC="$ENGINE_SRC" \
  || { echo "CONFIGURE FAILED"; exit 11; }
cmake --build $B -j"$(nproc)" --target session_reference \
  || { echo "BUILD FAILED"; exit 12; }

timeout "${RUN_TIMEOUT_S:-5400}" $B/session_reference --model "$MODEL" \
  --sessions $E/sessions.txt --runs "${RUNS:-2}" --threads "${THREADS:-8}"
echo "=== rc=$?"
echo "=== done"

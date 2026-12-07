#!/bin/bash
#SBATCH --job-name=inferx-s3c1
#SBATCH --partition=medusa
#SBATCH --nodes=1
#SBATCH --exclusive
#SBATCH --time=02:00:00
#SBATCH --output=stage3_c1_%j.out
#
# Stage 3, step 1 (C1): build the llama-hpx engine from byekrang/llama.cpp
# at the pinned commit against HPX_INSTALL, then run each of the fork's
# engine smoke tests with the development model. Plan section 9.11.
#
# Before the first run, on the login node (compute nodes may have no
# internet): clone the fork into ENGINE_SRC at ENGINE_COMMIT and download
# the model to MODEL; experiments/03_llm_kv_cache/README.md has the commands.
# Submit from the repository root after sourcing bench/setup/rostam_env.sh:
#   sbatch experiments/03_llm_kv_cache/c1.sbatch
# Optional: ENGINE_SRC, ENGINE_COMMIT, MODEL, SMOKE_TIMEOUT_S (default 600),
# GGML_OPENMP (default ON; OFF uses ggml's own thread pool, as on the fork's
# macOS development builds), SMOKES (space-separated subset of the tests).
#
# HPX pins each worker to one core, and a thread llama.cpp creates from a
# worker inherits that core, so both compute threads share it and decoding
# takes about 11 s per token. OMP_PLACES and OMP_PROC_BIND put them on
# separate cores; they act on the OpenMP build only (GGML_OPENMP=ON).

cd "${SLURM_SUBMIT_DIR:-$PWD}"
. bench/setup/rostam_env.sh   # before set -u: Lmod is not -u safe
set -uo pipefail
: "${HPX_INSTALL:?set HPX_INSTALL to a supervision-enabled HPX install}"

ENGINE_SRC=${ENGINE_SRC:-/work/$USER/src/llama-hpx}
ENGINE_COMMIT=${ENGINE_COMMIT:-d6a73699c7a17ffa5008ff6d20e5cf8294cb7f2f}
MODEL=${MODEL:-/work/$USER/models/smollm2-360m-instruct-q8_0.gguf}
TMO=${SMOKE_TIMEOUT_S:-600}
OMP=${GGML_OPENMP:-ON}
# One build directory per HPX install and OpenMP setting.
B=$ENGINE_SRC/build-inferx-$(echo "$HPX_INSTALL" | md5sum | cut -c1-8)$([ "$OMP" = ON ] || echo -omp-off)
OUT=experiments/03_llm_kv_cache/_runs/${SLURM_JOB_ID:-local}
mkdir -p "$OUT"

echo "=== identity: job=${SLURM_JOB_ID:-none} node=$(hostname) commit=$(git rev-parse --short HEAD) hpx_install=$HPX_INSTALL"
echo "=== engine: src=$ENGINE_SRC head=$(git -C "$ENGINE_SRC" rev-parse HEAD 2>/dev/null) model=$MODEL ggml_openmp=$OMP"
[ "$(git -C "$ENGINE_SRC" rev-parse HEAD 2>/dev/null)" = "$ENGINE_COMMIT" ] \
  || { echo "ENGINE COMMIT MISMATCH: expected $ENGINE_COMMIT"; exit 10; }
[ -f "$MODEL" ] || { echo "MODEL MISSING: $MODEL"; exit 10; }

ALL_SMOKES="llama-hpx-engine-smoke llama-hpx-engine-idle-smoke llama-hpx-engine-stream-smoke
llama-hpx-engine-keepalive-smoke llama-hpx-engine-queued-cancel-smoke
llama-hpx-engine-queued-cancel-engine-pool-smoke llama-hpx-engine-active-cancel-smoke
llama-hpx-engine-stale-token-smoke llama-hpx-engine-handle-cancel-smoke
llama-hpx-engine-sampling-config-carry-smoke llama-hpx-engine-keepalive-multi-submit-smoke
llama-hpx-engine-session-id-plumbing-smoke llama-hpx-engine-session-resident-finalize-smoke
llama-hpx-engine-session-exact-reuse-smoke llama-hpx-engine-session-evict-inactive-smoke
llama-hpx-engine-session-mismatch-fallback-smoke llama-hpx-engine-session-lcp-divergent-suffix-smoke
llama-hpx-engine-session-lcp-threshold-no-reuse-smoke llama-hpx-engine-session-cross-session-no-lcp-smoke
llama-hpx-engine-shutdown-queued-unadmittable-smoke llama-hpx-engine-cancel-freed-completion-admit-smoke
llama-hpx-engine-chunked-prefill-smoke llama-hpx-engine-cancel-mid-prefill-smoke
llama-hpx-engine-concurrent-chunked-prefill-smoke llama-hpx-engine-w1c-policy-smoke
llama-hpx-engine-sampling-stochastic-smoke llama-hpx-engine-sampling-independence-smoke"
SMOKES=${SMOKES:-$ALL_SMOKES}

cmake -S "$ENGINE_SRC" -B "$B" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DLLAMA_BUILD_HPX_CONTINUOUS_BATCH_GATE=ON -DLLAMA_CURL=OFF -DGGML_OPENMP="$OMP" \
  -DHPX_DIR="$HPX_INSTALL/lib64/cmake/HPX" -DCMAKE_PREFIX_PATH="$HPX_INSTALL" \
  || { echo "CONFIGURE FAILED"; exit 11; }
# shellcheck disable=SC2086
cmake --build "$B" -j"$(nproc)" --target llama-hpx-engine $SMOKES \
  || { echo "BUILD FAILED"; exit 12; }
echo "=== linked: $(ldd "$B/bin/llama-hpx-engine-smoke" | awk '$1 == "libhpx_core.so" {print $3; exit}')"

pass=0; fail=0
run_smoke() {   # run_smoke <label> <test> [extra arguments]
  local label=$1 s=$2 t0 rc ms; shift 2
  t0=$(date +%s%N)
  OMP_PLACES=cores OMP_PROC_BIND=spread     timeout "$TMO" "$B/bin/$s" --model "$MODEL" "$@" > "$OUT/$label.log" 2>&1
  rc=$?
  ms=$(( ($(date +%s%N) - t0) / 1000000 ))
  if [ $rc -eq 0 ]; then
    pass=$((pass + 1)); echo "SMOKE $label rc=0 ms=$ms"
  else
    fail=$((fail + 1)); echo "SMOKE $label rc=$rc ms=$ms"
    tail -n 5 "$OUT/$label.log" | sed 's/^/    /'
  fi
}
for s in $SMOKES; do
  if [ "$s" = llama-hpx-engine-w1c-policy-smoke ]; then
    mkdir -p "$OUT/w1c"
    for b in 0 32 64 128; do run_smoke "$s-B$b" "$s" --B "$b" --out-dir "$OUT/w1c"; done
  else
    run_smoke "$s" "$s"
  fi
done
echo "=== smokes: pass=$pass fail=$fail of $((pass + fail)) runs"
echo "=== done"

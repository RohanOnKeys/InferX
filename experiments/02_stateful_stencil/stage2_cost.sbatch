#!/bin/bash
#SBATCH --job-name=inferx-s2c
#SBATCH --partition=medusa
#SBATCH --nodes=1
#SBATCH --exclusive
#SBATCH --time=02:00:00
#SBATCH --output=stage2_cost_%j.out
#
# Stage 2 cost runs on one node (plan H6, H7). Submit from the repository
# root after sourcing bench/setup/rostam_env.sh:
#   sbatch experiments/02_stateful_stencil/stage2_cost.sbatch
# Optional: TRIALS (default 2, the smoke run; 30 for the full run),
# H7_KS, H6_KS, HPX_INSTALL. Then:
#   bash experiments/02_stateful_stencil/cost_summary.sh stage2_cost_<job>.out
#
# H7: failure-free cost of snapshots. F0 with no pause per step and 1000000
#     points per slot, so a step is real compute, for k in H7_KS (default
#     400 200 100 40 20 10); k = 400 is one segment, a single snapshot at the
#     end. Printed as scenario H7k<k>; the G4a line holds the run time.
# H6: recovery against rollback length. F2 with the 5 ms pause per step, for
#     k in H6_KS (default 10 20 40 80), the kill half way into segment 3.
#     Printed as H6k<k>; the recovery line holds kill to next commit.

cd "${SLURM_SUBMIT_DIR:-$PWD}"
. bench/setup/rostam_env.sh   # before set -u: Lmod is not -u safe
set -uo pipefail
: "${HPX_INSTALL:?set HPX_INSTALL to a supervision-enabled HPX install}"

E=experiments/02_stateful_stencil
echo "=== identity: job=${SLURM_JOB_ID:-none} node=$(hostname) commit=$(git rev-parse --short HEAD) hpx_install=$HPX_INSTALL"
B=$E/build_$(echo "$HPX_INSTALL" | md5sum | cut -c1-8)   # one per HPX install
cmake -S $E -B $B -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_PREFIX_PATH="$HPX_INSTALL" || { echo "CONFIGURE FAILED"; exit 11; }
cmake --build $B -j"$(nproc)" || { echo "BUILD FAILED"; exit 12; }
echo "=== linked: $(ldd $B/stateful_stencil | awk '$1 == "libhpx_core.so" {print $3; exit}')"

OUT=$E/_runs/${SLURM_JOB_ID:-local}
N=${TRIALS:-2}
for K in ${H7_KS:-400 200 100 40 20 10}; do
  echo "=== H7 k=$K"
  K=$K bash $E/run_stage2.sh $B/stateful_stencil $OUT/h7_k$K F0 "$N" \
    --r-step-sleep-us 0 --r-nx 1000000 --r-label H7k$K
done
for K in ${H6_KS:-10 20 40 80}; do
  echo "=== H6 k=$K"
  KILL_AFTER=$(awk "BEGIN{print $K * 0.005 / 2}") K=$K \
    bash $E/run_stage2.sh $B/stateful_stencil $OUT/h6_k$K F2 "$N" --r-label H6k$K
done
echo "=== done"

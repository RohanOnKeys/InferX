#!/bin/bash
#SBATCH --job-name=inferx-s2n
#SBATCH --partition=medusa
#SBATCH --nodes=3
#SBATCH --exclusive
#SBATCH --time=01:00:00
#SBATCH --output=stage2_nodes_%j.out
#
# Build the stage 2 harness and run its scenarios across the nodes of the
# allocation: root and coordinator on the first node, hosts and spares
# round-robin over the others. Submit from the repository root after
# sourcing bench/setup/rostam_env.sh:
#   sbatch experiments/02_stateful_stencil/stage2_nodes.sbatch
# Optional: TRIALS (default 2, the smoke run), SCENARIOS (default F0 F1 F2
# F3 F4 F6 F7), HPX_INSTALL, --nodes. A full run:
#   TRIALS=30 sbatch --time=04:00:00 experiments/02_stateful_stencil/stage2_nodes.sbatch
#
# Follows stage2.sbatch.

cd "${SLURM_SUBMIT_DIR:-$PWD}"
. bench/setup/rostam_env.sh   # before set -u: Lmod is not -u safe
set -uo pipefail
: "${HPX_INSTALL:?set HPX_INSTALL to a supervision-enabled HPX install}"

E=experiments/02_stateful_stencil
echo "=== identity: job=${SLURM_JOB_ID:-none} nodes=$SLURM_JOB_NODELIST commit=$(git rev-parse --short HEAD) hpx_install=$HPX_INSTALL"
B=$E/build_$(echo "$HPX_INSTALL" | md5sum | cut -c1-8)   # one per HPX install
cmake -S $E -B $B -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_PREFIX_PATH="$HPX_INSTALL" || { echo "CONFIGURE FAILED"; exit 11; }
cmake --build $B -j"$(nproc)" || { echo "BUILD FAILED"; exit 12; }
echo "=== linked: $(ldd $B/stateful_stencil | awk '$1 == "libhpx_core.so" {print $3; exit}')"

OUT=$E/_runs/${SLURM_JOB_ID:-local}
for S in ${SCENARIOS:-F0 F1 F2 F3 F4 F6 F7}; do
  bash $E/run_stage2_nodes.sh $B/stateful_stencil $OUT "$S" "${TRIALS:-2}"
done
echo "=== done"

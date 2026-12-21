# Reproducing the results

Every result in `docs/results/` comes from a script in this repository. This page lists, per
write-up, the command that produces it and the Rostam jobs it was first run as. All commands run
from the repository root on Rostam.

## One-time setup

| Step | Command | Notes |
| --- | --- | --- |
| Environment | `. bench/setup/rostam_env.sh` | modules gcc 15.1.0, cmake 3.29.2, boost 1.91.0, hwloc 2.12.0, Python 3.12.3; sets `HPX_INSTALL` and `LD_LIBRARY_PATH` |
| HPX | `sbatch -p medusa -N1 --exclusive -t 02:00:00 -o hpx_build_%j.out bench/setup/build_hpx.sh` | HPX master `161df7fc6` with supervision and the TCP parcelport; clone or fetch HPX on the login node first |

Source `bench/setup/rostam_env.sh` in the shell before `sbatch`; Slurm passes the environment on.

## Per result

| Write-up | What | Command | Jobs |
| --- | --- | --- | --- |
| [`stage1.md`](results/stage1.md) | smoke, 2 trials per scenario | `sbatch experiments/01_stateful_component/stage1.sbatch` | 225622 (`3597e17`), 225623 (`7e6f02a`) |
| [`stage1.md`](results/stage1.md) | full run, F0 to F5, 30 trials each | `TRIALS=30 sbatch --time=03:00:00 experiments/01_stateful_component/stage1.sbatch` | 225624 (`4b0e943`) |
| [`stage1.md`](results/stage1.md) | follow-up variants J0, J0q, F5a, F5b | `SCENARIOS="J0 J0q F5a F5b" TRIALS=30 sbatch --time=02:00:00 experiments/01_stateful_component/stage1.sbatch` (smoke: without `TRIALS`) | 225626 smoke, 225632 (`d3f1b8a`) |
| [`stage2.md`](results/stage2.md) | smoke, 2 trials per scenario | `sbatch experiments/02_stateful_stencil/stage2.sbatch` | 227424 (`33bddab`), 227425 (`f859a51`) |
| [`stage2.md`](results/stage2.md) | full run, 30 trials per scenario | `TRIALS=30 sbatch --time=02:00:00 experiments/02_stateful_stencil/stage2.sbatch` | 227426 (`f859a51`) |
| [`stage2.md`](results/stage2.md) | three nodes, smoke | `sbatch experiments/02_stateful_stencil/stage2_nodes.sbatch` | 227427 (`43463dd`), 227565 (`1c15cfd`) |
| [`stage2.md`](results/stage2.md) | three nodes, 30 trials per scenario | `TRIALS=30 sbatch --time=03:00:00 experiments/02_stateful_stencil/stage2_nodes.sbatch` | 227702 (`1c15cfd`) |
| [`stage2.md`](results/stage2.md) | cost runs H6, H7 | `TRIALS=30 sbatch experiments/02_stateful_stencil/stage2_cost.sbatch`, then `bash experiments/02_stateful_stencil/cost_summary.sh stage2_cost_<job>.out` | 228216 smoke, 228217 (`df67659`) |
| [stage 3 README](../experiments/03_llm_kv_cache/README.md#c1-results) | step 1 (C1), engine build and smoke tests | `sbatch experiments/03_llm_kv_cache/c1.sbatch`; options in the script header | 228719 (`0480f33`), 230747 and 230834 (`c64de7b`), 230842 with TinyLlama (`f945f35`); 230835 was a one-off job, not in the repository |
| [stage 3 README](../experiments/03_llm_kv_cache/README.md#c2-results) | step 2 (C2), stable reference | `RUNS=30 sbatch experiments/03_llm_kv_cache/c2.sbatch` (smoke: without `RUNS`) | 230857 smoke, 230858 (`e0a4db6`) |
| [stage 3 README](../experiments/03_llm_kv_cache/README.md#c3-and-c4-results) | step 3 (C3, C4), session handover | `RUNS=30 sbatch experiments/03_llm_kv_cache/c3.sbatch` (smoke: without `RUNS`); engine commit `d8593207` | 231249 smoke, 231250 (`503741f`) |
| [stage 3 README](../experiments/03_llm_kv_cache/README.md#c5-results) | step 4 (C5), engines on separate localities | `RUNS=30 sbatch experiments/03_llm_kv_cache/c5.sbatch` (smoke: without `RUNS`); engine commit `d8593207` | 231262 failed at startup (`0a15b6b`), 231268 smoke, 231269 (`818da26`) |
| [stage 3 README](../experiments/03_llm_kv_cache/README.md#step-5-results) | step 5, failure matrix | `RUNS=30 sbatch experiments/03_llm_kv_cache/step5.sbatch` (smoke: without `RUNS`); engine commit `d8593207` | 231304 smoke, 231309 (`96ef648`) |
| [stage 3 README](../experiments/03_llm_kv_cache/README.md#step-6-results) | step 6, session length and snapshot cost | `RUNS=10 sbatch experiments/03_llm_kv_cache/step6.sbatch` (smoke: without `RUNS`); engine commit `d8593207` | 236961 smoke, 236967 (`1bd1742`) |
| [stage 3 README](../experiments/03_llm_kv_cache/README.md#gemma-3-4b) | step 6 on Gemma 3 4B | `MODEL=<gemma-3-4b-it-Q8_0.gguf> RUNS=10 LENGTHS="0 128 256" sbatch ...step6.sbatch`, then `LENGTHS="512 1024"` with `--dependency=afterany:<first job>` (smoke: without `RUNS` and `LENGTHS`) | 238899 smoke, 238937 and 238938 (`3699dc2`) |
| [stage 3 README](../experiments/03_llm_kv_cache/README.md#step-7-results) | step 7, failure matrix on Gemma 3 4B | `MODEL=<gemma-3-4b-it-Q8_0.gguf> RUNS=30 sbatch --time=12:00:00 experiments/03_llm_kv_cache/step5.sbatch` (smoke: without `RUNS` and `--time`) | 239137 smoke, 239637 (`2147d36`) |
| [stage 3 README](../experiments/03_llm_kv_cache/README.md#results-across-three-nodes) | step 8, across three nodes, Gemma 3 4B | `RUNNER=run_cluster_nodes.sh MODEL=<gemma-3-4b-it-Q8_0.gguf> RUNS=30 sbatch --nodes=3 --time=12:00:00 experiments/03_llm_kv_cache/step5.sbatch` (smoke: without `RUNS`), then the same with `RUNS=10 LENGTHS="0 512 1024"` and `step6.sbatch` | 244956 smoke, 244976, 244977 (`d4b3302`) |
| [`session-ranges.md`](results/session-ranges.md) | C3 from per-turn parts, and refusals | `RUNS=30 sbatch experiments/03_llm_kv_cache/ranges.sbatch` (smoke: without `RUNS`); engine commit `cf40f8f4` | 244975 smoke of the first version (`a9108ac`, engine `8b628da9`), 245549 smoke (`e73b48d`), 245552 (`3250dd5`) |
| [`session-ranges.md`](results/session-ranges.md) | cost per turn against session length | `RUNS=10 MODELS=<model.gguf> sbatch experiments/03_llm_kv_cache/ranges_cost.sbatch`, once per model (smoke, both models: without `RUNS` and `MODELS`); engine commit `cf40f8f4` | 245551 smoke, 245553 SmolLM2, 245554 Qwen3-4B (`3250dd5`) |
| [`stage1.md`](results/stage1.md), [`stage2.md`](results/stage2.md) | tables from a job log | `bash experiments/01_stateful_component/summarize.sh stage1_<job>.out` | |

Job 225622 predates the probe timing fix (PR #6); its results are valid, its probe times are not.

## Outputs

Job logs land in the directory the job was submitted from. Raw run data goes under `_runs/` next to
each script and is ignored by git. The numbers in the write-ups are copied from those logs.

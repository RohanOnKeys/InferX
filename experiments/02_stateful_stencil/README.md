# 02: stateful 1D stencil

Codes used in this document (full list: [plan, codes](../../docs/plan.md#codes)):

| Code | Meaning |
| --- | --- |
| F0 | no failure; the control run |
| F1 | kill idle host: SIGKILL a host between segments, while no call to it is in flight |
| F2 | kill host mid-call: SIGKILL a host during a segment |
| F3 | zombie host: SIGSTOP a host until HPX fences it, then SIGCONT it |
| F4 | slow, not dead: SIGSTOP a host for less than the detection time, then SIGCONT |
| F6 | kill during snapshot: SIGKILL a host while it takes a snapshot |
| F7 | kill neighbours: SIGKILL the hosts of two adjacent partitions at once |
| G1 | the final field equals the failure-free reference, value for value |
| G2 | at most one owner epoch per partition is accepted at any step |
| G3 | no state or boundary exchange from a fenced owner epoch is accepted |
| G4a | the run finishes within a bound |
| G5 | every fence comes from HPX state or an HPX dispatch error, never from the harness |
| H5 | owner epochs and snapshots give the failure-free result under the failure scenarios |

**Status:** done on one node (job 227426) and across three nodes (job 227702), 30 trials per
scenario, plus cost runs for H6 and H7 (job 228217); results in
[`docs/results/stage2.md`](../../docs/results/stage2.md). Design: [plan section 8](../../docs/plan.md#8-stage-2-stateful-1d-stencil).
HPX: master `161df7fc6`.

## Question

Can a stencil whose partitions live on their hosts survive host loss, a zombie host and two lost
neighbours, and still give exactly the failure-free result, with one owner per partition at every
step?

## Design

| Part | What it does |
| --- | --- |
| Hosts | 4 localities, one partition (slot) each in a `stepper` component; the slots form a ring and push one boundary value per step to each neighbour |
| Spares | 2 localities started before any failure, each with an idle `stepper` |
| Coordinator | joins every host and spare through supervision; keeps the ownership table and the snapshots; runs the stencil in segments of k steps |
| Snapshot | at the end of each segment every host returns its partition as a `save_checkpoint` value; the coordinator commits the segment only when it holds all of them |
| Owner epoch | a generation number, increased on every recovery; every boundary message and every result carries it, and stale ones are dropped and counted |
| Detection | `check_admission` on the host's locality, or a dispatch error |
| Recovery | every slot rolls back to the last committed snapshot, each dead slot moves to a spare, the generation increases, and the segment runs again |
| Reference | the coordinator runs the same stencil serially; G1 compares the final field exactly |

Spares start before any failure and no locality is force-disconnected during a run: stage 1 found
that existing localities cannot reach a locality that joins after a `force_disconnect`
([hpx#8251](https://github.com/TheHPXProject/hpx/issues/8251)). Every kill in stage 2 recovers onto
a spare, so kill and replace (F5) is part of F1, F2, F6 and F7 rather than a separate scenario.

Defaults: 100000 points per slot, 400 steps, k = 40, a 5 ms pause per step so faults land inside a
segment, faults in segment 3 on host 0 (and host 1 in F7), poll timeout 500 ms.

## Contents

| Path | Purpose |
| --- | --- |
| `stateful_stencil.cpp` | the harness: root, host, spare and coordinator roles, the `stepper` component, recovery and gates |
| `run_stage2.sh` | runs one scenario a given number of trials on one host and prints the `R:` lines |
| `stage2.sbatch` | builds the harness against `HPX_INSTALL` and runs the scenarios on one Rostam node |
| `run_stage2_nodes.sh` | the same across the nodes of an allocation: root and coordinator on the first node, hosts and spares round-robin over the others, so every boundary exchange crosses nodes |
| `stage2_nodes.sbatch` | builds and runs `run_stage2_nodes.sh` on 3 nodes |
| `stage2_cost.sbatch` | cost runs on one node: H7 (no-failure run time against the snapshot interval k) and H6 (recovery time against k) |
| `cost_summary.sh` | count, min, median and max per sweep point of a cost job |
| `CMakeLists.txt` | standalone build; needs only an HPX install with supervision |
| `_runs/` | raw output per job, ignored by git |

`heat()` and the left and right boundary exchange follow HPX `examples/1d_stencil/1d_stencil_8.cpp`.

## Running

From the repository root on Rostam:

```bash
. bench/setup/rostam_env.sh
sbatch experiments/02_stateful_stencil/stage2.sbatch                          # smoke: 2 trials each
TRIALS=30 sbatch --time=02:00:00 experiments/02_stateful_stencil/stage2.sbatch   # full run, about 26 min
```

Across nodes (3 by default):

```bash
sbatch experiments/02_stateful_stencil/stage2_nodes.sbatch                          # smoke
TRIALS=30 sbatch --time=03:00:00 experiments/02_stateful_stencil/stage2_nodes.sbatch   # full run, about 37 min
```

Across nodes nothing waits on a file written on another node, since such files can appear late on
the shared file system: the coordinator finds hosts and spares through AGAS, every marker the
runner waits on is written by the coordinator on the first node, and remote processes pick their
port on their own node. Faults go through a signal agent per target host, started before the run,
which signals as soon as a line arrives on its input; a fault marker holds the wall-clock time taken
just before that line is written, and the runner prints the lag to the agent's signal
(`signal_lag`).

Cost runs (H6, H7), one node:

```bash
TRIALS=30 sbatch experiments/02_stateful_stencil/stage2_cost.sbatch
bash experiments/02_stateful_stencil/cost_summary.sh stage2_cost_<job>.out
```

`SCENARIOS="F2 F3"` narrows a run. The coordinator prints one `R:` line per event (detection,
rollback, replacement, recovery) and one per gate at the end; each trial ends with a `RESULT` line.
`bash experiments/01_stateful_component/summarize.sh stage2_<job>.out` groups them.

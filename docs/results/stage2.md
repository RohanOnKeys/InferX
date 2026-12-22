# Stage 2: stateful 1D stencil, on HPX master (161df7fc6)

Codes used in this document (full list: [plan, codes](../plan.md#codes)):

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
| H6 | recovery time follows the number of recomputed steps |
| H7 | failure-free cost of owner epochs and snapshots is small relative to a stencil step |

**Date:** 2026-12-02 (one node), 2026-12-03 (three nodes and cost runs). **Cluster:** Rostam, partition
`medusa`; medusa00 for the one-node jobs, medusa02 to medusa04 for the three-node jobs.
**HPX:** master `161df7fc6a85baa20b915894d4d07c83186cccbc`. **Plan:**
[`docs/plan.md`](../plan.md) section 8.

Code: [`experiments/02_stateful_stencil/`](../../experiments/02_stateful_stencil/)
(`stateful_stencil.cpp`, `run_stage2.sh`, `stage2.sbatch`, and for three nodes
`run_stage2_nodes.sh`, `stage2_nodes.sbatch`, and for the cost runs `stage2_cost.sbatch`,
`cost_summary.sh`). Earlier results:
[`stage1.md`](stage1.md).

## Summary

* **Snapshots through the coordinator are cheap only when infrequent (H7).** With 1.5 ms of compute
  per step and 8 MB per slot, each extra segment costs 24 to 34 ms: snapshots every 200 steps add
  5.5 percent to a failure-free run, every 40 steps 38 percent, every 10 steps 153 percent. H7
  holds for k of at least 200 and fails at the k = 40 used in the failure matrix.
* **After detection, recovery grows linearly with the steps re-run (H6),** at 5.2 ms per step,
  about one step's time. Detection, 0.9 to 1.5 s, dominates: the re-run is 6 to 22 percent of the
  time from kill to the next commit.
* **H5 holds across three nodes.** With every boundary exchange crossing nodes, all 210 trials pass
  G1 to G5 (job 227702, 30 per scenario). Detection and recovery take the same time as on one node,
  except that a host killed while idle is mostly found by admission after about 1.4 s instead of by
  a dispatch error within milliseconds.
* **H5 holds on one node.** In all 209 trials that ran their scenario, 30 per scenario except 29 for
  F4, the final field equals a serial failure-free reference value for value, at most one owner
  epoch per partition was accepted, the run completed, and every fence came from HPX. That covers
  a host killed idle, mid-segment and during its snapshot, a zombie host, a brief freeze and two
  neighbours killed at once.
* **Recovery takes about 1.6 s after a kill mid-segment,** of which about 1.4 s is detection at a
  500 ms poll timeout. A host killed while idle is found 5 ms after the kill by the error on the
  next dispatch, and the run commits again 0.23 s after the kill.
* **The zombie's late boundary messages arrive and are dropped.** In every F3 trial the survivors
  dropped 1 or 2 stale messages from the resumed host, and no result from a fenced owner was
  accepted.
* **A fire-and-forget send to a dead locality kills the sender.** In the first smoke job every
  neighbour of a killed host terminated with an uncaught `HPX(locality_was_disconnected)` from
  `hpx::post`. Sending with `hpx::async` and dropping the future removed it.
* One F4 trial did not start: a port picked as free was taken before a spare could bind it. The
  harness now restarts a process that fails to start.

## Setup

| Item | Value |
| --- | --- |
| Topology | root (locality 0), 4 hosts (1 to 4), 2 spares (5, 6), coordinator (7); one process each, one node |
| Nodes | Rostam `medusa`: 2 x Intel Xeon Gold 6148 (2.40 GHz, 20 cores each, 1 thread per core), 2 NUMA nodes, 92697 MB of memory, no accelerator; AlmaLinux 9.6, kernel 5.14.0-570.37.1, when checked on 2026-12-22; the kernel during the runs was not recorded |
| Launch | HPX connect mode, TCP parcelport on `localhost`, `--hpx:threads=4 --hpx:bind=none --hpx:ignore-batch-env` |
| Toolchain | gcc 15.1.0, cmake 3.29.2, boost 1.91.0, hwloc 2.12.0 (`bench/setup/rostam_env.sh`) |
| Stencil | heat equation from `1d_stencil_8`; 4 slots of 100000 points in a ring (400000 points); 400 steps; a 5 ms pause per step so faults land inside a segment |
| Segments | k = 40 steps, 10 segments; a `save_checkpoint` snapshot per slot at the end of each, committed only when all 4 are in |
| Owner epoch | one generation number, increased on every recovery, carried by every boundary message and result |
| Detection | `check_admission` on the host's locality, polled every 5 ms by the coordinator, or an error from `dispatch_work`; poll timeout 500 ms on every locality |
| Recovery | roll every slot back to the last commit, move each dead slot to a spare, increase the generation, re-run the segment |
| Faults | in segment 3 (steps 80 to 120) on host 0 (slot 0), and host 1 (slot 1) in F7; 0.1 s into the segment for F2, F3, F4, F7; F1 while the coordinator waits before segment 3; F6 while host 0 stalls 3 s in its step-120 snapshot; F4 freeze 200 ms |
| Reference | the coordinator runs the same stencil serially before the run |
| Timing | `std::chrono::steady_clock` in the coordinator, from the moment it sees the harness's marker file (polled every 5 ms) |

| Job | Commit | Purpose |
| --- | --- | --- |
| 227424 | `33bddab` | smoke, 2 trials per scenario; found the `hpx::post` termination |
| 227425 | `f859a51` | smoke after the fix, 2 trials per scenario, 2 min 11 s; all gates pass |
| 227426 | `f859a51` | full run, 30 trials per scenario, 26 min 6 s; every number below unless stated |
| 227427 | `43463dd` | three nodes, smoke; all gates pass, but each fault went through a new `srun` (about 100 ms) |
| 227565 | `1c15cfd` | three nodes, smoke with signal agents; all gates pass, faults in segment 3 |
| 227702 | `1c15cfd` | three nodes, 30 trials per scenario, 36 min 49 s; section "Across three nodes" |
| 228216 | `df67659` | cost runs, smoke, 2 trials per point |
| 228217 | `df67659` | cost runs, 30 trials per point, 1 h 39 min; section "Cost" |

## Results (job 227426, 30 trials each)

### Gates

| Scenario | Trials that ran | G1 | G2 | G3 | G4a | G5 |
| --- | --- | --- | --- | --- | --- | --- |
| F0 | 30 | 30 | 30 | 30 | 30 | 30 |
| F1 | 30 | 30 | 30 | 30 | 30 | 30 |
| F2 | 30 | 30 | 30 | 30 | 30 | 30 |
| F3 | 30 | 30 | 30 | 30 | 30 | 30 |
| F4 | 29 | 29 | 29 | 29 | 29 | 29 |
| F6 | 30 | 30 | 30 | 30 | 30 | 30 |
| F7 | 30 | 30 | 30 | 30 | 30 | 30 |

Each cell counts the trials that passed. The thirtieth F4 trial did not start (below).

### Detection and recovery

Min and max in ms from the harness marker.

| Scenario | Detected | Host seen dead | First commit after recovery |
| --- | --- | --- | --- |
| F1 | slot 0, `dispatch_work` error `locality_was_disconnected` | 5 to 5 | 224 to 230 |
| F2 | slot 0, admission | 1368 to 1404 | 1588 to 1628 |
| F3 | slot 0, admission | 1359 to 1404 | 1584 to 1630 |
| F6 | slot 0, admission | 1259 to 1299 | 1483 to 1523 |
| F7 | slot 0, admission; slot 1 admission in 23 trials, `target_fenced` at reconfiguration in 7 | 1354 to 1409 | 1579 to 1630 |

F0 and F4 detected nothing and recovered nothing. In every recovery each dead slot moved to a
spare (slot 0 from locality 1 to 5, slot 1 from 2 to 6), every slot rolled back from the segment
end at step 120 to the commit at step 80, and the segment ran again: 11 segments run, 10
committed. F7 needed two reconfigurations in the 7 trials where slot 1's fence showed only then.

From detection to the next commit takes about 220 ms in every scenario: reconfiguring 4 slots
from the snapshots and re-running one segment of 40 steps at about 5 ms each.

### Stale messages and results

| Scenario | Stale boundary messages dropped | Late results from fenced owners | Results rejected |
| --- | --- | --- | --- |
| F3 | 2 in 29 trials, 1 in 1 | 0 | 0 |
| F1 | 1 in 2 trials, 0 in 28 | 0 | 0 |
| Others | 0 | 0 | 0 |

In F3 the dropped messages come from the resumed host: it carries on with its old generation, and
its old neighbours, already reconfigured, drop what it sends. In F1 no host was frozen; the two
dropped messages are most likely from a survivor's aborted segment arriving after the
reconfiguration. That is an inference; the sender was not recorded.

### Snapshots

Every snapshot is 800021 bytes per slot (100000 doubles plus the checkpoint header). The longest
snapshot per run took 1.24 to 2.0 ms, with one run at 9.7 ms (F2).

## Across three nodes (job 227702, 30 trials each)

### Setup

| Item | Value |
| --- | --- |
| Placement | root and coordinator on medusa02; hosts 0 and 2 and spare 1 on medusa03; hosts 1 and 3 and spare 0 on medusa04, so every boundary exchange crosses nodes |
| Network | InfiniBand, 56 Gb/s link (`mlx4_0`), carrying IP; node names resolve to the InfiniBand addresses (checked on 2026-12-22) |
| Launch | as on one node, over the cluster network; remote processes started with `srun --overlap`, each picking its port on its own node |
| Discovery | the coordinator finds hosts and spares by name through AGAS (`/inferx/host/`, `/inferx/spare/`), not through files, which can appear late on another node |
| Faults | one signal agent per target host, started before the run, signals as soon as a line arrives on its input; the runner writes the fault marker with the wall-clock time just before that line |
| Signal lag | marker to the agent's signal: 20 to 21 ms in every trial, including any clock offset between the two nodes |

Locality ids vary between trials, since remote processes connect in a different order each time.

### Gates

G1, G2, G3, G4a and G5 pass in 30 of 30 trials of every scenario, F0 to F4, F6 and F7: 210 of 210.

### Detection and recovery

Min and max in ms from the fault marker.

| Scenario | Detected | Host seen dead | First commit after recovery |
| --- | --- | --- | --- |
| F1 | slot 0: admission in 26 trials (1348 to 1464), `dispatch_work` error `locality_was_disconnected` in 4 (27 to 29) | see left | 249 to 1772 |
| F2 | slot 0, admission | 1244 to 1544 | 1472 to 1772 |
| F3 | slot 0, admission | 1186 to 1363 | 1412 to 1631 |
| F6 | slot 0, admission | 1147 to 1255 | 1376 to 1483 |
| F7 | both slots during the segment in 20 trials (1240 to 1361); in 10, one of the two showed only at reconfiguration (`target_fenced` or `locality_was_disconnected`) and a second reconfiguration followed | see left | 1468 to 1622 |

Every recovery rolled back from step 120 to step 80. From detection to the next commit takes
about 230 ms, as on one node. In every F3 trial the survivors dropped 2 stale boundary messages
from the resumed host; no late result and no rejected result appeared in any scenario.

### Compared with one node

| | One node (227426) | Three nodes (227702) |
| --- | --- | --- |
| Gates | 209 of 209 that ran | 210 of 210 |
| F2 detection | 1368 to 1404 ms | 1244 to 1544 ms |
| F1 detection | `dispatch_work` error, 5 ms, 30 of 30 | admission, 1348 to 1464 ms, 26 of 30; dispatch error, 27 to 29 ms, 4 of 30 |
| Detection to next commit | about 220 ms | about 230 ms |

The F1 difference: on one node the next dispatch to the dead host fails at once, while across nodes
it mostly does not, and the host is found by HPX's failure detection instead. Why the error is fast
on one node and mostly absent across nodes is not established. Detection spreads more across nodes
(about 300 ms in F2, against 36 ms on one node); the cause is not established either.

## Cost (job 228217, 30 trials per point)

### Setup

| Item | Value |
| --- | --- |
| Node | medusa03, one node, as in the one-node matrix |
| H7 | F0, no pause per step, 1000000 points per slot (4000000 in all), 400 steps; k = 400, 200, 100, 40, 20, 10. k = 400 is one segment with one snapshot at the end, the baseline. The run time is the coordinator's time for all segments |
| H6 | F2 with the 5 ms pause per step and 100000 points per slot, as in the matrix; k = 10, 20, 40, 80; host 0 killed half way into segment 3 (k x 2.5 ms after the segment starts) |
| Labels | each point printed as its own scenario, `H7k<k>` or `H6k<k>` |
| Summary | `cost_summary.sh`: count, min, median and max per point |

G1 to G5 pass in 30 of 30 trials at every point, 300 of 300.

### H7: failure-free cost of snapshots

Medians of 30. The baseline step takes 608.7 / 400 = 1.52 ms.

| k | Segments | Run time | Over k = 400 | Per extra segment | Min to max |
| --- | --- | --- | --- | --- | --- |
| 400 | 1 | 608.7 ms | | | 597.8 to 624.3 |
| 200 | 2 | 642.2 ms | +33.5 ms, +5.5 % | 33.5 ms | 627.9 to 850.8 |
| 100 | 4 | 692.2 ms | +83.5 ms, +13.7 % | 27.8 ms | 674.2 to 883.2 |
| 40 | 10 | 839.3 ms | +230.6 ms, +37.9 % | 25.6 ms | 819.1 to 1050.6 |
| 20 | 20 | 1077.3 ms | +468.6 ms, +77.0 % | 24.7 ms | 1054.4 to 1466.5 |
| 10 | 40 | 1540.4 ms | +931.7 ms, +153.1 % | 23.9 ms | 1463.0 to 1927.8 |

The longest snapshot per run, taken by a host on its own partition (8 MB), has a median of 8.6 ms
at every k (8.4 to 9.2 ms). The rest of each segment's 24 to 34 ms is most likely the transfer of
4 x 8 MB to the coordinator and the commit; that split is an inference, not measured.

H7 sets the limit at 10 percent of the step time: k = 200 is under it, k = 100 and below are over
it, and the k = 40 of the failure matrix costs 38 percent at this grain size.

### H6: recovery against rollback length

Medians of 30, in ms from the kill. Every recovery rolled back exactly k steps (for example
`to_t20_from_seg_end_t30` for k = 10).

| k | Kill to detection | Kill to next commit | Difference | Detection min to max |
| --- | --- | --- | --- | --- |
| 10 | 1031.7 | 1101.5 | 69.8 | 1022.0 to 1039.0 |
| 20 | 908.6 | 1028.7 | 120.1 | 897.5 to 1619.3 |
| 40 | 1346.8 | 1572.3 | 225.5 | 1337.6 to 1353.1 |
| 80 | 1535.9 | 1967.2 | 431.3 | 1525.9 to 1551.3 |

The difference, detection to the next commit, fits 17.7 ms plus 5.17 ms per step of k (least
squares over the four medians, within 1.1 ms at every point), close to one step's time with the 5 ms pause: reconfiguration, then the
whole segment again. Detection does not follow k; it moves with where the kill falls in the
failure-detection cycle, which differs between the k values because the kill time is tied to k.
The re-run is 6 percent of the time to the next commit at k = 10 and 22 percent at k = 80.

## The `hpx::post` termination (job 227424)

In the first smoke job each slot sent its boundary values with `hpx::post`. In F1, F2 and F7 the
neighbours of the killed host also stopped, the coordinator saw them fenced, and the two spares
ran out in five of those six runs, which did not complete. The logs checked (host 1 in three trials) end in

```text
terminate called after throwing an instance of 'hpx::detail::exception_with_info<hpx::exception>'
  what():  HPX(locality_was_disconnected)
```

and a host that was not a neighbour (host 2) logged nothing. F0, F3, F4 and F6 passed every gate:
in F3 and F4 the host was frozen rather than dead, and in F6 the neighbours had finished sending
before the kill. With `hpx::async` in place of `hpx::post` (PR #12), no process terminated in job 227425, and
in job 227426 only the killed slots were ever detected.

## Harness problems found on the way

| Problem | Fix |
| --- | --- |
| Neighbours of a killed host terminated (above) | Boundaries sent with `hpx::async`, future dropped (PR #12) |
| F4 trial 14 of job 227426: spare 1 failed with `bind: Address already in use`; the coordinator then read an empty ready file and terminated on `stoul` | The runner restarts a process that exits before it is ready, up to three times; the coordinator reports a missing ready file and exits |

## Not established

* Where `hpx::post` raises the error, and whether terminating the sender is intended. Measured:
  the termination message and that `hpx::async` avoids it. Not measured: the code path.
* How the 24 to 34 ms per segment split between the transfer to the coordinator, the commit and
  the dispatch; only the snapshot itself (about 8.6 ms) is measured.
* H7 at other grain sizes: the overhead depends on the ratio of snapshot size to compute per step.
* H7 for the generation checks alone; they were not switched off separately.
* Behaviour with more than three nodes, more hosts, other placements, or when the spares run out.
* Why a dispatch to a host killed while idle fails at once on one node but mostly not across nodes,
  and why detection spreads more across nodes.
* Loss of the coordinator, which holds the snapshots; out of scope for this stage.

## Claims and non-claims

Claims, from job 227426 on HPX `161df7fc6`, one node, poll timeout 500 ms:

* With owner epochs, snapshots at segment ends and rollback onto spares, the stencil's final field
  equals the failure-free reference value for value in all 209 trials that ran: hosts killed idle,
  mid-segment, during a snapshot and in adjacent pairs, a zombie host and a brief freeze.
* No result from a fenced owner was accepted, and the zombie's late boundary messages were dropped
  in every F3 trial.
* Every fence came from `check_admission` or a `dispatch_work` error.
* Recovery after a kill mid-segment took 1.58 to 1.63 s from the kill to the next commit, about
  1.4 s of it detection.
* In job 227424, `hpx::post` to a locality that had just died terminated the sending process; with
  `hpx::async` it did not.
* Across three nodes (job 227702), with every boundary exchange crossing nodes, the same holds in
  all 210 trials, and recovery after a kill mid-segment took 1.47 to 1.77 s to the next commit.

* Snapshots through the coordinator added 5.5 percent to a failure-free run at k = 200 and 38
  percent at k = 40, with 1.52 ms per step and 8 MB per slot (job 228217).
* After detection, recovery took 18 ms plus 5.2 ms per re-run step (k = 10 to 80); detection took
  0.9 to 1.5 s and dominated.

Not claimed:

* Any result beyond three nodes, at other sizes, or with another poll timeout.
* A cost model beyond this grain size, snapshot size and node.
* That the `hpx::post` termination is an HPX bug; it may be the intended behaviour of an unhandled
  error in a fire-and-forget call.

## Next step

The LLM runtime with a resident KV cache (stage 3). The cost result carries over: snapshots of a
large KV cache routed through one coordinator would be expensive, so stage 3 needs either
infrequent snapshots, smaller deltas, or snapshots kept off the coordinator.

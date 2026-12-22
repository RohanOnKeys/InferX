# Stage 3: LLM runtime with a resident KV cache, on HPX master (161df7fc6)

Codes used in this document (full list: [plan, codes](../plan.md#codes)):

| Code | Meaning |
| --- | --- |
| C1 to C5 | the five setup checks of stage 3: build, stable reference, snapshot round trip, recompute baseline, token path ([stage 3 README](../../experiments/03_llm_kv_cache/README.md)) |
| R1 | recompute: the spare engine prefills the whole session, then continues decoding |
| R2 | snapshot: the spare engine imports the session's last saved KV state, prefills the tokens after it, then continues |
| F0 | no failure; the control run |
| F1 | kill idle engine: SIGKILL an engine between turns, with sessions resident |
| F2 | kill engine mid-turn: SIGKILL an engine during generation |
| F3 | zombie engine: SIGSTOP an engine until HPX fences it, then SIGCONT it |
| F4 | slow, not dead: SIGSTOP an engine for 200 ms, less than the detection time, then SIGCONT |
| F6 | kill during snapshot: SIGKILL an engine while it takes a snapshot |
| F7 | kill neighbours: SIGKILL both engines at once |
| G1 | every session's tokens equal the reference token for token; a recomputed session may differ only at a near-tie |
| G2 | no token delivered twice or out of order |
| G3 | no token from an old owner epoch reaches the client |
| G4a | every session finishes within a bound |
| G5 | every recovery comes from HPX state or an HPX dispatch error, and only for the engines the harness took away |
| H8 | recovering a session onto a spare engine gives the reference tokens, with R1 and with R2 |
| H9 | no token from a zombie engine reaches the client once its owner epoch is fenced |
| H10 | R2 recovers a session faster than R1 beyond some session length |
| H11 | one snapshot per turn costs little next to decoding |

**Date:** 2026-12-07 to 2026-12-21. **Cluster:** Rostam, partition `medusa`: one node per job
(medusa00, and medusa02 for jobs 238899, 239137 and 239637), and three nodes, medusa03 to medusa05,
for jobs 244956, 244976 and 244977. **HPX:** master `161df7fc6a85baa20b915894d4d07c83186cccbc`. **Engine:** `llama-hpx-engine`
from [byekrang/llama.cpp](https://github.com/byekrang/llama.cpp) at `d6a73699`, with session export
and import added on branch `inferx-session-state` of
[RohanOnKeys/llama.cpp](https://github.com/RohanOnKeys/llama.cpp), commit `d8593207`. **Models:**
SmolLM2-360M-Instruct, q8_0, and Gemma 3 4B Instruct, q8_0. **Plan:** [`docs/plan.md`](../plan.md)
section 9.

Code: [`experiments/03_llm_kv_cache/`](../../experiments/03_llm_kv_cache/) (`session_cluster.cpp`,
`run_cluster.sh`, `step5.sbatch`, `step6.sbatch` for the results below; `session_reference.cpp`,
`session_handover.cpp` and `c1.sbatch` to `c5.sbatch` for the setup checks). Step-by-step results
with every table: [stage 3 README](../../experiments/03_llm_kv_cache/README.md). Earlier results:
[`stage1.md`](stage1.md), [`stage2.md`](stage2.md).

This write-up covers the whole test sequence (plan section 9.11). Steps 1 to 7 run on one node: the
setup checks with SmolLM2, the failure matrix and the session length sweep with both models. Step 8
runs the failure matrix and part of the sweep across three nodes with Gemma 3 4B. A second Gemma
size is future work.

## Summary

* **Across three nodes the results are the same.** With the engines, the spares and the coordinator
  on separate nodes, so that every token and every snapshot crosses the network, all 390 runs of the
  failure matrix on Gemma 3 4B gave the same outcome as on one node: every session survived, R2 gave
  the reference tokens in 300 of 300 recovered sessions, zombie tokens were refused in 120 of 120,
  and G1 fails only in F6. At the longest length, the median snapshot (160 MB) took 200 ms to send
  to another node, against 212 ms
  within one node (jobs 244976, 244977).
* **Every session survived the loss of its engine, on both models.** In 389 runs of the failure
  matrix on SmolLM2 and 390 on Gemma 3 4B, sessions continued on a spare engine after their engine
  was killed between turns, killed mid-turn, killed while saving, frozen until fenced, or killed
  together with its neighbour. No token was delivered twice or out of order, and every recovery came
  from HPX admission and only for the engines the harness took away (jobs 231309, 239637).
* **A zombie cannot reach the client (H9).** In all 60 F3 runs on each model, the frozen engine
  resumed after the fence and sent tokens for its 120 sessions under the old owner epoch; every one
  was refused.
* **Snapshots give the same tokens, recompute mostly does not (H8).** With its latest snapshot, R2
  continued 300 of 300 recovered sessions with exactly the reference tokens on each model. R1 did so
  in 95 of 300 on SmolLM2 and 16 of 300 on Gemma 3 4B; the others first differ where two tokens were
  within 0.264 and 0.399 logits, under the near-tie limit of 0.5 fixed before the runs.
* **The one failing gate is F6.** When the engine dies while saving, the spare imports the snapshot
  before and prefills a whole turn, and sessions differ at a near-tie: 20 of 60 on SmolLM2, 55 of 60
  on Gemma 3 4B. The rule allows that only after recompute, so G1 fails in 15 and in 30 of 30 F6
  runs.
* **Snapshots make recovery faster, more so for long sessions (H10).** From the coordinator seeing
  the loss to the next token, R2 took 154 to 330 ms and R1 445 ms to 5.0 s, for sessions of 113 to
  1138 tokens: 0.35 to 0.07 of R1's time. R1 costs about 4.5 ms per token of session (job 236967).
* **On Gemma 3 4B the difference is larger.** R1 costs about 35 ms per token, so a session of 1136
  tokens took 39.2 s to resume by recompute and 1.4 s from its snapshot, 0.04 of R1's time. From the
  kill to the next token: 40.5 s against 2.8 s (jobs 238937, 238938).
* **Snapshots after every turn cost almost nothing (H11):** -2.3 to 2.4 percent of tokens per
  second at every length, with snapshots of 40.9 KB per token, 47 MB in the median at the longest
  length. On Gemma 3 4B: -1.0 to 1.1 percent, with 139 KB per token, 160 MB in the median at the
  longest length.
* **Detection is most of the recovery time:** 0.9 to 2.2 s at a 500 ms poll timeout. From kill to
  the next token, a session of 1138 tokens was back after 1.8 s with R2 and 6.3 s with R1. On Gemma
  3 4B detection takes the same time, but recompute takes longer than detection.
* **Long sessions are not reproducible token for token under shared batches.** With a note of 128
  or more tokens in front of each session, even failure-free runs differ from the one-session-at-a-
  time reference, at points that change from run to run. The likely cause is batch sharing; not
  proven.

## Setup

| Item | Value |
| --- | --- |
| Nodes | Rostam `medusa`: 2 x Intel Xeon Gold 6148 (2.40 GHz, 20 cores each, 1 thread per core), 2 NUMA nodes, 92697 MB of memory, no accelerator; AlmaLinux 9.6, kernel 5.14.0-570.37.1, when checked on 2026-12-22; the kernel during the runs was not recorded |
| Network | InfiniBand, 56 Gb/s link (`mlx4_0`), carrying IP; node names resolve to the InfiniBand addresses, so across nodes HPX's TCP parcelport runs over IP over InfiniBand |
| Topology | root (locality 0), 2 engines, 2 spares, coordinator; one process each, one node |
| Cores | `place_cores.py` gives each process its own cores on one NUMA node: 8 per engine and spare (3 HPX workers, 5 more for llama.cpp's thread pool, 6 compute threads), 3 each for root and coordinator |
| Launch | HPX connect mode, TCP parcelport on `localhost`, `--hpx:threads=3 --hpx:bind=none --hpx:ignore-batch-env`; each process sets its own core list, because HPX pins its workers to the first cores of the node in every process |
| Toolchain | gcc 15.1.0, cmake 3.29.2, boost 1.91.0, hwloc 2.12.0 (`bench/setup/rostam_env.sh`) |
| Workload | 4 sessions of 3 turns (`sessions.txt`), 2 per engine, played at the same time; at most 64 new tokens per turn; greedy sampling. Step 6 puts the first L tokens of a note (`context.txt`) in front of every session |
| Reference | the same sessions on one engine, one at a time, with no failure (`session_handover --role donor`) |
| Token path | the owner sends each token to the coordinator with (session, owner epoch, index) and waits for the answer; the coordinator delivers it only from the current epoch at the next index |
| Snapshots | R2: after every turn but the last, the owner exports the session's KV state and sends it over HPX to the spare that would take it over; never through the coordinator |
| Detection | the coordinator polls `check_admission` on the owner's locality every 5 ms while it waits for a call, or sees an error from `dispatch_work`; poll timeout 500 ms on every locality |
| Recovery | raise the session's owner epoch, move it to its spare; R2 imports the stored snapshot there; the turn continues from the last token delivered |
| Faults | in the second turn, on engine 0, and engine 1 in F7; mid-turn at 5 to 34 tokens of the first session, changing from run to run; F1 while every session waits to start the second turn; F6 while engine 0 stalls between export and send |
| Timing | the runner writes the wall-clock time just before the signal; the coordinator reads it at the end and uses it only to measure |

| Job | Commit | Purpose |
| --- | --- | --- |
| 230842 | `f945f35` | C1, the fork's engine smoke tests with TinyLlama |
| 230857, 230858 | `e0a4db6` | C2, stable reference: smoke and 30 runs |
| 231249, 231250 | `503741f` | C3 and C4, snapshot round trip and recompute baseline: smoke and 30 runs |
| 231262 | `0a15b6b` | C5 smoke; failed at start-up, see "Found on the way" |
| 231268, 231269 | `818da26` | C5, engines on separate localities: smoke and 30 runs per case |
| 231304, 231309 | `96ef648` | step 5, failure matrix: smoke and 30 runs per case |
| 236961, 236967 | `1bd1742` | step 6, session length and snapshot cost: smoke and 10 runs per case and length |
| 238899 | `3699dc2` | step 6 on Gemma 3 4B, smoke, on medusa02 |
| 238937, 238938 | `3699dc2` | step 6 on Gemma 3 4B, 10 runs per case and length: notes of 0 to 256 tokens, then 512 and 1024 |
| 239137, 239637 | `2147d36` | step 7, failure matrix on Gemma 3 4B: smoke and 30 runs per case, on medusa02 |
| 244956, 244976 | `d4b3302` | step 8, failure matrix on Gemma 3 4B across three nodes: smoke and 30 runs per case |
| 244977 | `d4b3302` | step 8, session length sweep across three nodes, notes of 0, 512 and 1024 tokens, 10 runs per case |

## Setup checks (C1 to C5)

| Check | Job | Result |
| --- | --- | --- |
| C1: the fork builds against HPX `161df7fc6` and its engine smoke tests pass | 230842 | accepted with 2 tests open: 25 of 30 runs pass; every greedy hash check that completed matches the fork's recorded value |
| C2: the same sessions twice on one engine give the same tokens | 230858 | 30 of 30 alone, 30 of 30 with the sessions sharing batches; every follow-up turn found its KV cache |
| C3: a session exported and imported into a fresh engine in another process continues with the same tokens | 231250 | 240 of 240 at a turn boundary, 240 of 240 in the middle of a turn; 5.04 MB, 1.80 ms to export, about 1 ms to import |
| C4: a session recomputed on a fresh engine differs only at a near-tie | 231309 | passes on the 205 differing recomputed sessions of step 5, at 23 distinct points, largest gap 0.264 |
| C5: with engines on separate localities and no failure, every token is delivered once and in order | 231269 | 30 of 30 runs in each of 3 cases, 22320 of 22320 tokens per case; snapshots over HPX 6.83 ms to export, 4.55 ms to send; a planned move 2.08 ms; old owners refused 120 of 120 |

## Failure matrix on SmolLM2 (job 231309, 30 runs per case)

### Gates

| Case | Runs | G1 | G2 | G3 | G4a | G5 | Sessions recovered | Equal to the reference |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| F0_R1 | 30 | 30 | 30 | 30 | 30 | 30 | 0 | 120/120 |
| F0_R2 | 30 | 30 | 30 | 30 | 30 | 30 | 0 | 120/120 |
| F1_R1 | 30 | 30 | 30 | 30 | 30 | 30 | 60 | 90/120 |
| F1_R2 | 30 | 30 | 30 | 30 | 30 | 30 | 60 | 120/120 |
| F2_R1 | 30 | 30 | 30 | 30 | 30 | 30 | 60 | 78/120 |
| F2_R2 | 30 | 30 | 30 | 30 | 30 | 30 | 60 | 120/120 |
| F3_R1 | 30 | 30 | 30 | 30 | 30 | 30 | 60 | 81/120 |
| F3_R2 | 30 | 30 | 30 | 30 | 30 | 30 | 60 | 120/120 |
| F4_R1 | 30 | 30 | 30 | 30 | 30 | 30 | 0 | 120/120 |
| F4_R2 | 29 | 29 | 29 | 29 | 29 | 29 | 0 | 116/116 |
| F6_R2 | 30 | 15 | 30 | 30 | 30 | 30 | 60 | 100/120 |
| F7_R1 | 30 | 30 | 30 | 30 | 30 | 30 | 120 | 26/120 |
| F7_R2 | 30 | 30 | 30 | 30 | 30 | 30 | 120 | 120/120 |

F6 runs with R2 only, because R1 takes no snapshots. One F4_R2 run did not start, see "Found on the
way". All 660 losses were seen through `check_admission`.

### Recovery

Medians (min to max), in ms. Detect: from the signal to the coordinator seeing the loss. Resume:
from there to the next token delivered. Total: from the signal to that token.

| Case | Tokens prefilled | Detect | Resume | Total |
| --- | --- | --- | --- | --- |
| F1_R1 | 104 (103 to 105) | 1548 (903 to 1627) | 425 (271 to 580) | 1873 (1180 to 2196) |
| F1_R2 | 20 (20 to 21) | 1525 (893 to 1609) | 130 (79 to 194) | 1653 (976 to 1778) |
| F2_R1 | 124 (107 to 137) | 1299 (993 to 1672) | 551 (283 to 726) | 1753 (1301 to 2308) |
| F2_R2 | 40 (24 to 53) | 1266 (918 to 1692) | 188 (95 to 344) | 1518 (1047 to 1953) |
| F3_R1 | 123 (107 to 137) | 1286 (936 to 1664) | 470 (282 to 722) | 1802 (1240 to 2344) |
| F3_R2 | 40 (24 to 53) | 1270 (890 to 1691) | 180 (91 to 348) | 1493 (1017 to 2017) |
| F6_R2 | 104 (18 to 106) | 1289 (972 to 1611) | 338 (80 to 589) | 1597 (1054 to 2163) |
| F7_R1 | 121 (104 to 138) | 1345 (950 to 2188) | 559 (277 to 724) | 1762 (1238 to 2832) |
| F7_R2 | 38 (21 to 53) | 1297 (893 to 2095) | 179 (83 to 346) | 1466 (1054 to 2343) |

### Tokens after recovery

* **R2 with its latest snapshot:** 300 of 300 recovered sessions in F1, F2, F3 and F7 equal the
  reference. These sessions prefilled up to 53 tokens.
* **R1:** 95 of 300 equal the reference. The other 205 first differ at 23 distinct points, all with
  a logit gap of at most 0.264 between the reference token and the one produced.
* **F6:** the engine died while saving the second turn, so the spare imported the first turn's
  snapshot and prefilled about 104 tokens. 20 of 60 recovered sessions differ, at 2 points, with
  gaps of 0.068 and 0.164. Recompute differs at the same 2 points with the same gaps, so the likely
  cause is the long prefill, not the snapshot itself.
* **The near-tie limit** of 0.5 logits was fixed before step 5 ran, from the largest gap known then
  (0.164, in C4).

## Failure matrix on Gemma 3 4B (job 239637, 30 runs per case)

All 390 runs started and ended. Times are medians in ms, with the same meaning as above.

| Case | G1 | G2 to G5 | Sessions recovered | Equal to the reference | Tokens prefilled | Detect | Resume | Total |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| F0_R1 | 30/30 | 30/30 | 0 | 120/120 | | | | |
| F0_R2 | 30/30 | 30/30 | 0 | 120/120 | | | | |
| F1_R1 | 30/30 | 30/30 | 60 | 60/120 | 103 | 1309 | 3522 | 4879 |
| F1_R2 | 30/30 | 30/30 | 60 | 120/120 | 20 | 1313 | 850 | 2118 |
| F2_R1 | 30/30 | 30/30 | 60 | 62/120 | 122 | 1335 | 3973 | 5275 |
| F2_R2 | 30/30 | 30/30 | 60 | 120/120 | 38 | 1313 | 1320 | 2743 |
| F3_R1 | 30/30 | 30/30 | 60 | 62/120 | 122 | 1307 | 4988 | 6120 |
| F3_R2 | 30/30 | 30/30 | 60 | 120/120 | 38 | 1268 | 1336 | 2639 |
| F4_R1 | 30/30 | 30/30 | 0 | 120/120 | | | | |
| F4_R2 | 30/30 | 30/30 | 0 | 120/120 | | | | |
| F6_R2 | 0/30 | 30/30 | 60 | 65/120 | 99 | 1317 | 2628 | 3955 |
| F7_R1 | 30/30 | 30/30 | 120 | 12/120 | 120 | 1298 | 3827 | 5242 |
| F7_R2 | 30/30 | 30/30 | 120 | 120/120 | 37 | 1352 | 1198 | 2686 |

* **The outcome is the same as on SmolLM2:** G2 to G5 pass in every run, all 660 losses were seen
  through `check_admission`, the resumed engine's tokens were refused in 120 of 120 sessions of F3,
  and G1 fails only in F6.
* **R2 with its latest snapshot:** 300 of 300 recovered sessions equal the reference.
* **R1:** 16 of 300 equal the reference, against 95 on SmolLM2. The other 284 first differ at 21
  distinct points, with gaps of at most 0.399 logits.
* **F6:** 55 of 60 recovered sessions differ, at 3 points, with gaps of 0.117 to 0.262. Recompute
  differs at 2 of the 3 with the same gaps.

## Session length and snapshot cost (job 236967, 10 runs per case and length)

Every session starts with the first L tokens of the note. Recovery in F2, medians over 20 recovered
sessions per method and length.

| Note (tokens) | Session at recovery | R1 resume | R2 resume | R2 / R1 | R1 total | R2 total |
| --- | --- | --- | --- | --- | --- | --- |
| 0 | 113 | 445 ms | 154 ms | 0.35 | 1649 ms | 1341 ms |
| 128 | 242 | 921 ms | 176 ms | 0.19 | 2165 ms | 1384 ms |
| 256 | 370 | 1430 ms | 198 ms | 0.14 | 2773 ms | 1466 ms |
| 512 | 626 | 2567 ms | 244 ms | 0.10 | 3779 ms | 1650 ms |
| 1024 | 1138 | 5035 ms | 330 ms | 0.07 | 6322 ms | 1802 ms |

Failure-free throughput, F0 without and with a snapshot after every turn:

Snapshot size, export and send are medians over every snapshot of F0_R2 at that length (both
saved turns, all sessions and runs).

| Note (tokens) | Tokens/s, no snapshots | Tokens/s, snapshots | Cost | Snapshot | Export | Send |
| --- | --- | --- | --- | --- | --- | --- |
| 0 | 148.4 | 145.2 | 2.2 % | 5.04 MB | 7.4 ms | 4.4 ms |
| 128 | 123.6 | 122.2 | 1.1 % | 10.33 MB | 11.4 ms | 9.0 ms |
| 256 | 101.7 | 104.0 | -2.3 % | 15.57 MB | 16.0 ms | 16.9 ms |
| 512 | 82.3 | 80.3 | 2.4 % | 26.06 MB | 25.6 ms | 31.0 ms |
| 1024 | 54.5 | 53.8 | 1.3 % | 47.04 MB | 42.3 ms | 68.1 ms |

* R1's resume grows by about 4.5 ms per token of session. R2 prefills about 30 tokens at every
  length; its resume grows from 154 to 330 ms.
* R2 is faster at every length tested, so the crossover of H10 lies below 113 tokens.
* The spread of the cost, including the negative value, shows the noise of the measure; every value
  is under the 10 percent limit of H11.
* In stage 2, snapshots routed through the coordinator cost 38 percent at the matrix's grain. Here
  each snapshot goes straight from the owner to the spare that would take over, and costs at most
  2.4 percent.

### Gemma 3 4B (jobs 238937 and 238938, 10 runs per case and length)

The same sweep with Gemma 3 4B Instruct (q8_0), call limit 300 s. All 200 runs ended with G2 to G5
passing.

| Note (tokens) | Session at recovery | R1 resume | R2 resume | R2 / R1 | R1 total | R2 total |
| --- | --- | --- | --- | --- | --- | --- |
| 0 | 112 | 3804 ms | 1182 ms | 0.31 | 5028 ms | 2525 ms |
| 128 | 240 | 7960 ms | 1146 ms | 0.14 | 9119 ms | 2521 ms |
| 256 | 368 | 12121 ms | 1217 ms | 0.10 | 13373 ms | 2576 ms |
| 512 | 624 | 20997 ms | 1262 ms | 0.06 | 22253 ms | 2613 ms |
| 1024 | 1136 | 39210 ms | 1394 ms | 0.04 | 40541 ms | 2795 ms |

| Note (tokens) | Tokens/s, no snapshots | Tokens/s, snapshots | Cost | Snapshot | Export | Send |
| --- | --- | --- | --- | --- | --- | --- |
| 0 | 14.9 | 15.1 | -1.0 % | 16.92 MB | 11.9 ms | 15.6 ms |
| 128 | 13.6 | 13.5 | 1.1 % | 30.99 MB | 27.3 ms | 42.1 ms |
| 256 | 12.4 | 12.5 | -0.4 % | 52.58 MB | 42.7 ms | 72.1 ms |
| 512 | 10.1 | 10.1 | 0.0 % | 88.24 MB | 73.1 ms | 123.5 ms |
| 1024 | 7.4 | 7.4 | 0.0 % | 159.56 MB | 110.4 ms | 212.5 ms |

* **Recompute costs about 35 ms per token of session on Gemma 3 4B,** 7.7 times SmolLM2's 4.5 ms.
  R2 prefills about 28 tokens and resumes in 1.15 to 1.39 s at every length, so it takes 0.31 to
  0.04 of R1's time. From the kill to the next token, a session of 1136 tokens was back after 2.8 s
  with R2 and 40.5 s with R1.
* **H10 and H11 hold for Gemma 3 4B too:** R2 is faster at every length, and snapshots cost -1.0 to
  1.1 percent of tokens per second, with 139 KB per token, 3.4 times SmolLM2's; 160 MB in the median
  at the longest length.
* **The smoke run (job 238899, 2 runs, on medusa02) showed 11.2 percent at 128 tokens,** over the
  limit; the full run, with 10 runs, shows 1.1 percent there. Throughput on medusa02 was also higher
  than on medusa00 (19.4 against 14.9 tokens per second without the note), so runs on different
  nodes are not compared.
* **Without the note, 20 of 160 sessions differ from the reference,** against 10 of 160 on SmolLM2;
  which of them were recovered is not broken down here.

## Across three nodes (jobs 244976 and 244977)

Gemma 3 4B, `run_cluster_nodes.sh`: root and coordinator on medusa03, both engines on medusa04,
both spares on medusa05, processes started through `srun --overlap`. Failures are signalled by a
helper on the engine node, started before the run, 19 to 21 ms after the recorded time in the smoke
run. The matrix took 4 h 08 min, the sweep 2 h 26 min.

### Failure matrix (30 runs per case)

All 390 runs started and ended. Times are medians in ms, with the same meaning as above.

| Case | G1 | G2 to G5 | Sessions recovered | Equal to the reference | Tokens prefilled | Detect | Resume | Total |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| F0_R1 | 30/30 | 30/30 | 0 | 120/120 | | | | |
| F0_R2 | 30/30 | 30/30 | 0 | 120/120 | | | | |
| F1_R1 | 30/30 | 30/30 | 60 | 60/120 | 103 | 1295 | 4489 | 5578 |
| F1_R2 | 30/30 | 30/30 | 60 | 120/120 | 20 | 1318 | 865 | 2124 |
| F2_R1 | 30/30 | 30/30 | 60 | 62/120 | 122 | 1414 | 3948 | 5351 |
| F2_R2 | 30/30 | 30/30 | 60 | 120/120 | 38 | 1222 | 1321 | 2466 |
| F3_R1 | 30/30 | 30/30 | 60 | 62/120 | 122 | 1380 | 3876 | 5195 |
| F3_R2 | 30/30 | 30/30 | 60 | 120/120 | 39 | 1241 | 1259 | 2594 |
| F4_R1 | 30/30 | 30/30 | 0 | 120/120 | | | | |
| F4_R2 | 30/30 | 30/30 | 0 | 120/120 | | | | |
| F6_R2 | 0/30 | 30/30 | 60 | 90/120 | 62 | 1357 | 2619 | 3964 |
| F7_R1 | 30/30 | 30/30 | 120 | 7/120 | 120 | 1271 | 4663 | 5900 |
| F7_R2 | 30/30 | 30/30 | 120 | 120/120 | 37 | 1278 | 1206 | 2555 |

* **Same outcome as on one node:** G2 to G5 pass in every run, all 660 losses were seen through
  `check_admission`, the resumed engine's tokens were refused in 120 of 120 sessions of F3, and G1
  fails only in F6.
* **R2 with its latest snapshot:** 300 of 300 recovered sessions equal the reference. **R1:** 11 of
  300; the other 289 first differ at 20 distinct points, with gaps of at most 0.270 logits.
* **F6:** 30 of 60 recovered sessions differ, at 2 points, with gaps of 0.262 and 0.200. Recompute
  differs at both with the same gaps.
* **Detection** takes 0.9 to 2.2 s, as on one node.

### Session length and snapshot cost (10 runs per case and length)

| Note (tokens) | Session at recovery | R1 resume | R2 resume | R2 / R1 | R1 total | R2 total |
| --- | --- | --- | --- | --- | --- | --- |
| 0 | 112 | 4676 ms | 1072 ms | 0.23 | 5731 ms | 2439 ms |
| 512 | 624 | 21111 ms | 1210 ms | 0.06 | 22655 ms | 2596 ms |
| 1024 | 1136 | 39420 ms | 1376 ms | 0.03 | 40658 ms | 2673 ms |

| Note (tokens) | Tokens/s, no snapshots | Tokens/s, snapshots | Cost | Snapshot | Export | Send, three nodes | Send, one node |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 0 | 27.6 | 27.8 | -0.4 % | 16.92 MB | 10.3 ms | 21.6 ms | 15.6 ms |
| 512 | 14.6 | 14.5 | 0.7 % | 88.24 MB | 71.0 ms | 111.0 ms | 123.5 ms |
| 1024 | 9.6 | 9.6 | 0.0 % | 159.56 MB | 128.3 ms | 199.9 ms | 212.5 ms |

* **R2 resumes in about the same time as on one node** at every length, and snapshots still cost at most
  0.7 percent of tokens per second.
* **Sending a snapshot across the network takes about as long as within one node:** about 0.8 GB/s
  across nodes and 0.7 to 1.1 GB/s within one. The network link is therefore unlikely to be the
  limit; where the time goes was not measured.
* **Throughput is higher than on one node** (27.6 against 14.9 tokens per second without the note).
  The nodes differ and the processes share less memory bandwidth, so the two are not compared.
* **With a note in front, sessions still differ from the one-session-at-a-time reference** without a
  failure (153 and 158 of 160 sessions at 512 and 1024 tokens), as on one node.

## Found on the way

* **`hpx::get_num_worker_threads()` counts every connected locality.** In a distributed run it
  returns the total over all localities (`runtime_distributed` asks AGAS), so the second engine saw
  9 workers instead of 3 and refused to start (job 231262). The per-process count is
  `hpx::get_os_thread_count()`.
* **HPX pins each worker to one core,** and a thread created from a worker inherits that core. In C1
  llama.cpp's compute threads shared one core with the worker that created them, and decoding slowed
  to seconds per token (job 230835). `--hpx:bind=none` passed through `HPX_COMMANDLINE_OPTIONS` left
  the workers pinned. Every stage 3 process sets its own core list.
* **Under Slurm, HPX takes the thread count from the batch environment** and overrides
  `hpx.os_threads` unless the batch environment is ignored. A setting missing from HPX's default
  configuration has to be written with `!=`, for example `hpx.ignore_batch_env!=1`.
* **The engine places every new prompt into one batch** without a capacity check; a batch over its
  capacity aborts in llama.cpp. Found before step 6 ran; both limits are now the whole context.
* **A port picked as free can be taken before the process binds it.** One coordinator in job 231309
  failed with `bind: Address already in use`; the runner now starts it again, as it did for the other
  processes.

## Claims and non-claims

Claims, on HPX `161df7fc6`, poll timeout 500 ms, on one node with SmolLM2-360M (q8_0; jobs 231309
and 236967) and Gemma 3 4B (q8_0; jobs 239637, 238937 and 238938), and across three nodes with
Gemma 3 4B (jobs 244976 and 244977):

* With owner epochs, per-token delivery checks and spare engines, every session finished after its
  engine was killed between turns, mid-turn, while saving, together with its neighbour, or frozen
  until fenced, in all 389 runs that started on SmolLM2, all 390 on Gemma 3 4B on one node and all
  390 across three nodes. No token was delivered twice or out of order.
* No token from a fenced owner epoch reached the client; in F3 the resumed engine's tokens were
  refused in 120 of 120 sessions on each model, and in 120 of 120 across three nodes.
* Every recovery came from `check_admission`, and only for the engines that were killed or frozen; a
  200 ms freeze moved no session.
* R2 with its latest snapshot gave the reference tokens in 300 of 300 recovered sessions on each
  model on one node and in 300 of 300 across three nodes; R1 in 95 of 300 on SmolLM2, 16 of 300 on
  Gemma 3 4B and 11 of 300 across three nodes, the rest differing at near-ties.
* For sessions of 113 to 1138 tokens, R2 resumed in 0.35 to 0.07 of R1's time, and snapshots after
  every turn cost at most 2.4 percent of tokens per second. On Gemma 3 4B, 0.31 to 0.04 of R1's time,
  at most 1.1 percent; across three nodes, 0.23 to 0.03 and at most 0.7 percent.
* Sending a snapshot (median 160 MB at the longest length) to a spare on another node took about as
  long as within one
  node.

Not claimed:

* Any result on other models, at other sizes, on more than three nodes or with another poll timeout.
* That snapshot recovery is exact when the latest snapshot is lost (F6).
* That sessions sharing batches are reproducible token for token at the lengths of step 6.
* Recovery from a second failure in the same session; every session was recovered at most once.
* That the near-tie differences come from the change in batch shape; it is the likely cause, not
  proven.

## Future work

* A second Gemma size, and more nodes.
* An exact recovery when the latest snapshot is lost: for example decoding the missing tokens one by
  one, as the lost engine did, in place of one long prefill. Not tried.
* Faster detection: it is about half of R2's recovery time on Gemma 3 4B and most of it on SmolLM2.
* Octo-Tiger (stage 4).

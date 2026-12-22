# 03: LLM runtime with a resident KV cache

Codes used in this document (full list: [plan, codes](../../docs/plan.md#codes)):

| Code | Meaning |
| --- | --- |
| C1 | base builds: the fork at the pinned commit builds against HPX `161df7fc6` and its engine smoke tests pass |
| C2 | stable reference: the same sessions run twice on one engine give identical tokens |
| C3 | snapshot round trip: a session exported mid-session and imported into a fresh engine in another process continues with the same tokens |
| C4 | recompute baseline: a session re-prefilled whole on a fresh engine continues with the reference tokens, or diverges only at a near-tie |
| C5 | token path: with engines on separate localities and no failure, every session's tokens are delivered once, in order, equal to the reference |
| R1 | recompute: the spare engine prefills the whole session, then continues decoding |
| R2 | snapshot: the spare engine imports the latest saved KV state, prefills the tokens after it, then continues |
| F0 | no failure; the control run |
| F1 | kill idle host: SIGKILL an engine between turns, with sessions resident |
| F2 | kill host mid-call: SIGKILL an engine during generation |
| F3 | zombie host: SIGSTOP an engine until HPX fences it, then SIGCONT it |
| F4 | slow, not dead: SIGSTOP an engine for less than the detection time, then SIGCONT |
| F6 | kill during snapshot: SIGKILL an engine while it exports a snapshot |
| F7 | kill neighbours: SIGKILL two engines at once |
| G1 | every session's tokens equal the reference token for token; divergences at a near-tie reported separately |
| G2 | one owner epoch per session at a time; no token delivered twice or out of order |
| G3 | no token from a fenced owner epoch reaches the client |
| G4a | every session completes within a bound |
| G5 | every fence comes from HPX state or an HPX dispatch error, never from the harness |
| H8 to H11 | stage 3 hypotheses, [plan section 4](../../docs/plan.md#4-hypotheses) |

**Status:** step 1 (C1) is accepted as a base to build on, with two of the fork's tests open
([C1 results](#c1-results)). Step 2 (C2) passes in 30 of 30 runs ([C2 results](#c2-results)).
Step 3: C3 passes in 30 of 30 runs; C4 passes on the recompute sessions of step 5
([C3 and C4 results](#c3-and-c4-results)). Step 4 (C5) passes in 30 of 30 runs of every case
([C5 results](#c5-results)). Step 5, the failure matrix, ran on one node: recovery works in every
case, and G1 fails only in F6, where the latest snapshot is lost ([step 5 results](#step-5-results)).
Step 6 ran on SmolLM2: snapshot recovery is faster at every length tested, and snapshots cost at
most 2.4 percent; on Gemma 3 4B too, with R2 up to 28 times faster to resume
([step 6 results](#step-6-results)). Step 7, the failure matrix on Gemma 3 4B, has the same outcome
as step 5 ([step 7 results](#step-7-results)). Step 8, across three nodes, gives the same results
([across three nodes](#across-three-nodes)). Stage 3 is done.
Write-up: [`docs/results/stage3.md`](../../docs/results/stage3.md). Design:
[plan section 9](../../docs/plan.md#9-stage-3-llm-runtime-with-a-resident-kv-cache).
HPX: master `161df7fc6`. Engine: `llama-hpx-engine` from
[byekrang/llama.cpp](https://github.com/byekrang/llama.cpp), branch `hpx-run-level-analyzer`, at a
pinned commit, built on Rostam and not copied here.

## Step 1 (C1): setup and build

Once, on the Rostam login node (compute nodes may have no internet):

```bash
mkdir -p /work/rohan/src /work/rohan/models
git clone --filter=blob:none https://github.com/byekrang/llama.cpp.git /work/rohan/src/llama-hpx
git -C /work/rohan/src/llama-hpx checkout -q d6a73699c7a17ffa5008ff6d20e5cf8294cb7f2f
curl -L -o /work/rohan/models/smollm2-360m-instruct-q8_0.gguf   https://huggingface.co/HuggingFaceTB/SmolLM2-360M-Instruct-GGUF/resolve/main/smollm2-360m-instruct-q8_0.gguf
```

Then, from the repository root:

```bash
. bench/setup/rostam_env.sh
sbatch experiments/03_llm_kv_cache/c1.sbatch
```

`c1.sbatch` builds the fork's `llama-hpx-engine` and its engine smoke tests against `HPX_INSTALL`
and runs each smoke test with `--model`; each prints `SMOKE <name> rc=<code> ms=<time>`, and the
job ends with the pass and fail counts. `w1c-policy` runs once per prefill budget (0, 32, 64, 128),
so the 27 tests make 30 runs.

Several tests compare a token hash recorded with TinyLlama 1.1B Chat, so they can only pass with
that model. The full C1 run uses it, for these tests only:

```bash
curl -L -o /work/rohan/models/tinyllama-1.1b-chat-v1.0.Q4_K_M.gguf https://huggingface.co/TheBloke/TinyLlama-1.1B-Chat-v1.0-GGUF/resolve/main/tinyllama-1.1b-chat-v1.0.Q4_K_M.gguf
MODEL=/work/rohan/models/tinyllama-1.1b-chat-v1.0.Q4_K_M.gguf sbatch experiments/03_llm_kv_cache/c1.sbatch
```

### C1 results

| Job | Setup | Result |
| --- | --- | --- |
| 228719 | SmolLM2, OpenMP on, all 27 tests | fork builds; 15 pass, 7 fail on the recorded hash, 4 segfault, 1 lacked arguments |
| 230747 | SmolLM2, OpenMP off, the 4 segfaulting tests and `w1c-policy` | the same 4 time out, then segfault; `w1c-policy` lacked `--B` |
| 230834 | SmolLM2, `HPX_COMMANDLINE_OPTIONS=--hpx:bind=none`, the basic test and the same 4 | basic test 137.6 s (138.9 s in 228719); the same 4 fail |
| 230835 | SmolLM2, one-off job: core list of every thread, then compute threads on separate cores | basic test passes within 3.0 s; none of the 4 reports a late result or segfaults: 1 passes, 3 fail on the recorded hash (1 of them then hangs until the 60 s limit) |
| 230842 | TinyLlama, compute threads on separate cores, all 27 tests (30 runs, 200 s limit each) | 25 of 30 runs pass, among them the 4 that segfaulted |

In job 230842 every greedy hash check that completed matches the value the fork recorded on macOS.
Two tests stay open:

- **`w1c-policy`** (4 runs) reached the 200 s limit. Most cases shown in its logs completed
  correctly; one waited longer than the test's own 60 s limit.
- **`sampling-independence`** expects a fixed hash for random sampling with seed 42 while a second
  request runs. Alone, seed 42 gives that hash; next to the second request it did not. The cause is
  not established. The fork documents that batch shape can change floating-point results. InferX
  uses greedy sampling, and C2 compares sessions run alone with sessions run together.

What the runs showed about threads:

- **Cause of the slow decoding:** HPX pins each worker to one core. The thread llama.cpp created
  from the worker inherited that core (both on core 18 in job 230835), so its two compute threads
  shared it. The tests then timed out.
- **The segfaults** appeared only after a timeout. The likely cause, inferred from the test sources,
  is that the tests free the llama.cpp context while the engine is still decoding.
- **`--hpx:bind=none`**, passed through the variable, left every worker pinned to one core.
- **Thread count:** the tests ask for one HPX worker. Under Slurm, HPX started one per core (40),
  because the batch environment overrides `hpx.os_threads`.
- **Workaround in `c1.sbatch`:** `OMP_PLACES=cores OMP_PROC_BIND=spread`. It also confines the HPX
  I/O and timer threads to core 0, so it is for these tests only; the InferX engine needs its own
  thread placement.

## Step 2 (C2): stable reference

`session_reference.cpp` plays the sessions of `sessions.txt` (four sessions, three turns each) on
one engine, greedy, with at most 64 new tokens per turn. Every run uses a fresh engine, and every
turn after the first must find its session's KV cache resident.

| Mode | What | Counts for |
| --- | --- | --- |
| alone | one session at a time; the first run is the reference | C2: every run equals the reference |
| together | all sessions at once, with start offsets that change from run to run | recorded: how many sessions differ from the reference, and the logit gap at each first difference |

The program sets its own threads: one HPX worker, and llama.cpp's other compute threads on separate
cores of the same NUMA node. It needs no environment variables.

```bash
. bench/setup/rostam_env.sh
sbatch experiments/03_llm_kv_cache/c2.sbatch            # smoke run, 2 runs per mode
RUNS=30 sbatch experiments/03_llm_kv_cache/c2.sbatch    # full run
```

### C2 results

SmolLM2-360M (q8_0), 8 compute threads, one HPX worker, one `medusa` node.

| Job | Runs per mode | Alone, equal to the reference | Together, equal to the reference | Sessions that differ, together |
| --- | --- | --- | --- | --- |
| 230857 (smoke) | 2 | 2 of 2 | 2 of 2 | 0 of 8 |
| 230858 | 30 | 30 of 30 | 30 of 30 | 0 of 120 |

- **C2 passes.** In every run, each of the 8 follow-up turns found its session's KV cache resident.
- **Sharing the batch changed no token** for these sessions and this model. A longer workload or
  another model can still contain a near-tie, so the rule in plan section 9.5 stays.
- **Speed (smoke run):** about 66 tokens per second alone and 114 together.

## Step 3 (C3 and C4): hand a session over

`session_handover.cpp` runs as two processes, one after the other. The donor plays every session and
exports its tokens and KV state after each turn but the last. The spare starts with a fresh engine,
continues every session from each exported turn, and compares the rest with the donor's tokens.

| | Resume at a turn boundary | Resume in the middle of a turn |
| --- | --- | --- |
| **Snapshot (R2):** import the KV state, prefill what comes after it | C3: must match in every run | match rate recorded |
| **Recompute (R1):** prefill the whole session | C4: match rate recorded | C4: match rate recorded |

A session that differs is printed with its first differing token and the logit gap there. The job
also records snapshot size, export and import time, and the time from the start of the resume to the
first new token.

The engine needs `export_session` and `import_session`: branch `inferx-session-state` of
[RohanOnKeys/llama.cpp](https://github.com/RohanOnKeys/llama.cpp), commit `d8593207`, one commit on
top of the pinned one. It has its own checkout, so steps 1 and 2 keep theirs. Exporting and importing a
session in parts, one per turn, is in [Session ranges](#session-ranges). Once, on the login
node:

```bash
cd /work/rohan/src/llama-hpx
git remote add rohan https://github.com/RohanOnKeys/llama.cpp.git
git fetch rohan inferx-session-state
git worktree add --detach /work/rohan/src/llama-hpx-inferx d85932075cf6b3e256236dd1c69f72899088aed0
```

Then, from the repository root:

```bash
. bench/setup/rostam_env.sh
sbatch experiments/03_llm_kv_cache/c3.sbatch            # smoke run, 2 runs
RUNS=30 sbatch experiments/03_llm_kv_cache/c3.sbatch    # full run
```

### C3 and C4 results

Job 231250, 30 runs (smoke run: 231249, 2 runs). SmolLM2-360M (q8_0), 8 compute threads, one
`medusa` node. Each run resumes four sessions from two cuts, so each row holds 8 distinct cases
repeated 30 times. Sizes and times are medians.

| Method | Resume point | Equal to the reference | Session tokens | Tokens prefilled | First new token |
| --- | --- | --- | --- | --- | --- |
| Snapshot (R2) | turn boundary | 240 of 240 | 144 | 20 | 69.6 ms |
| Snapshot (R2) | middle of a turn | 240 of 240 | 174 | 51 | 131.9 ms |
| Recompute (R1) | turn boundary | 120 of 240 (4 of 8 cases) | 144 | 144 | 355.4 ms |
| Recompute (R1) | middle of a turn | 90 of 240 (3 of 8 cases) | 174 | 174 | 416.7 ms |

- **C3 passes.** Every session continued from a snapshot equals the uninterrupted run, at a turn
  boundary and in the middle of a turn. All 60 processes ended cleanly and all 30 donors produced
  the same tokens.
- **Snapshots are cheap here:** 5.04 MB, 1.80 ms to export, about 1 ms to import.
- **C4 was left open here.** Recompute differs from the reference in 9 of the 16 cases, and the same 9 differ
  in every run. The repeats show that the differences are deterministic; they do not add cases, so
  16 cases are too few for a rate.
- **The gap at the first difference** is 0.004 to 0.164 in logits for 8 of the 9 cases. In the ninth,
  one run ended the turn. The plan had no numeric limit for a near-tie
  at that time, so these are not classified.
- **Likely cause, not proven:** the reference builds its KV cache in steps and recompute builds it in
  one prefill, which rounds differently. The history given to recompute is not the cause: the
  snapshot runs use the same one and match.
- **The times** start when the spare begins the resume. They leave out failure detection and moving
  the snapshot between processes.
- **C4 passes on the step 5 data**, with the near-tie limit of 0.5 logits set before step 5 ran
  ([plan section 9.5](../../docs/plan.md#95-recovery)). In step 5, 205 of 300 sessions recovered by
  recompute differed from the reference, at 23 distinct points, and every one at a near-tie: the
  largest gap is 0.264 ([step 5 results](#step-5-results)). Of the 9 cases above, 8 are under the
  limit too; the ninth, where a run ended the turn, was not measured.

## Step 4 (C5): engines on separate localities

`session_cluster.cpp` starts six HPX processes on one node, each on its own cores: a work-free root,
two engines, two spares and the coordinator. The coordinator plays the four sessions at the same
time, two on each engine. An engine sends every token to the coordinator with its session, owner
epoch and index. The coordinator delivers it only if the epoch is current and the index is the next
one; anything else is dropped and counted.

| Case | What |
| --- | --- |
| stay | every session stays on its engine; no snapshots |
| snapshot | after every turn but the last, the engine sends the session's KV state to a spare over HPX |
| move | as snapshot; after the first turn every session moves to the spare that stores it, under a new owner epoch; at the end the old owners run a turn under the old epoch |

No process is killed in this step. C5 passes when, in every run of every case:

- every session's tokens equal the uninterrupted run on one engine, delivered once and in order;
- no token is dropped, no engine is fenced, and every follow-up turn finds its KV cache, also after
  a move;
- in the move case, every old owner is refused and none of its tokens is delivered.

It uses the engine checkout of step 3:

```bash
. bench/setup/rostam_env.sh
sbatch experiments/03_llm_kv_cache/c5.sbatch            # smoke run, 2 runs per case
RUNS=30 sbatch experiments/03_llm_kv_cache/c5.sbatch    # full run
```

`run_cluster.sh` runs one case once and `place_cores.py` gives every process its own cores. The processes
set their own core lists because HPX pins its workers to the first cores of the node in every
process.

### C5 results

Job 231269, 30 runs per case (smoke run: 231268, 2 runs per case). SmolLM2-360M (q8_0), one `medusa`
node; every engine and spare has 3 HPX workers and 6 compute threads. Each run plays the same four
sessions. Sizes and times are medians.

| Case | Runs that pass | Sessions equal to the reference | Tokens delivered | Old owner refused | Tokens per second |
| --- | --- | --- | --- | --- | --- |
| stay | 30 of 30 | 120 of 120 | 22320 of 22320 | not tested | 139.8 |
| snapshot | 30 of 30 | 120 of 120 | 22320 of 22320 | not tested | 139.4 |
| move | 30 of 30 | 120 of 120 | 22320 of 22320 | 120 of 120 | 169.4 |

- **C5 passes.** Every token was delivered once and in order, no engine was fenced, and every
  follow-up turn found its KV cache, also after a move.
- **Old owners are refused.** After a move, no token of the old owner reached the client. The old
  owners were alive and not fenced here, so the owner epoch alone stopped them.
- **Snapshots over HPX** (480): 5.04 MB, 6.83 ms to export and 4.55 ms until the spare confirmed. The
  export was 1.80 ms in step 3. There the engine was idle; here it also serves another session, and
  the likely reason is that an export waits for the current decode step.
- **Taking a session over** (120 moves) took 2.08 ms, of which 1.28 ms is the import. The snapshot is
  already on the spare. The time leaves out failure detection, which does not happen in this step,
  and the first new token.
- **The move case is faster** than the other two. The cause is not established. The cost of
  snapshots (H11) is measured in step 6, not here.
- **First attempt:** job 231262 failed at startup in all 6 runs, because
  `hpx::get_num_worker_threads()` counts the workers of all connected localities. The program uses
  `hpx::get_os_thread_count()` instead.

## Step 5: the failure matrix

The same six processes as in step 4, now with failures. A case is a failure and a recovery method,
for example `F2_R1`. The sessions start their second turn together, and the failure hits in that
turn:

| Failure | What the runner does |
| --- | --- |
| F0 | nothing |
| F1 | SIGKILL engine 0 while every session waits to start the second turn |
| F2 | SIGKILL engine 0 in the middle of the second turn |
| F3 | SIGSTOP engine 0 in the middle of the second turn, SIGCONT once the coordinator has seen the fence |
| F4 | SIGSTOP engine 0 in the middle of the second turn, SIGCONT after 200 ms |
| F6 | SIGKILL engine 0 while it stalls in a snapshot, exported but not yet sent |
| F7 | SIGKILL engines 0 and 1 in the middle of the second turn |

- **Methods:** with R1 no snapshots are taken, and the spare prefills the whole session. With R2 every
  turn but the last is snapshotted to the spare that would take over, and that spare imports the
  last snapshot and prefills the tokens after it. F6 needs snapshots, so it runs with R2 only. That
  makes 13 cases.
- **The point in the turn changes from run to run:** 5 to 34 tokens of the first session, or half of
  its turn if that is less. Repeating one point would repeat one case, as in C4.
- **Detection:** the coordinator learns of a failure only from HPX, through admission or the error of
  a call. It then raises the session's owner epoch, which refuses the old owner's tokens, and
  continues the session on the spare. The runner writes the time of the failure to a file, and the
  coordinator reads it at the end to compute the times.
- **After a difference** from the reference the session goes on with its own tokens, so only its
  first difference counts. `logit_gap.cpp` computes the logit gap there after the last run.

A run passes a gate when:

| Gate | Check |
| --- | --- |
| G1 | every session equals the reference, or was recovered by recompute and first differs at a near-tie (gap of at most 0.5 logits, [plan section 9.5](../../docs/plan.md#95-recovery)); every other difference fails it |
| G2 | no token arrives at the wrong index |
| G3 | no token of the old owner is delivered after the move; in F3 the resumed engine must also have sent at least one, which is refused |
| G4a | every session finishes; every call has a 60 s limit (`CALL_LIMIT_S`; step 6 uses 300 s) |
| G5 | exactly the sessions of the killed or frozen engines are recovered, none before the failure, and none in F0 and F4 |

```bash
. bench/setup/rostam_env.sh
sbatch experiments/03_llm_kv_cache/step5.sbatch            # smoke run, 2 runs per case
RUNS=30 sbatch experiments/03_llm_kv_cache/step5.sbatch    # full run
```

### Step 5 results

Job 231309, 30 runs per case (smoke run: 231304, 2 runs per case). SmolLM2-360M (q8_0), one `medusa`
node, poll timeout 500 ms. A recovered session is one whose engine was killed or frozen.

| Case | Runs | Sessions equal | Near-tie | Other | G1 | G2 to G5 | Recovered | Late tokens refused |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| F0_R1 | 30/30 | 120/120 | 0 | 0 | 30/30 | 30/30 | 0 | |
| F0_R2 | 30/30 | 120/120 | 0 | 0 | 30/30 | 30/30 | 0 | |
| F1_R1 | 30/30 | 90/120 | 30 | 0 | 30/30 | 30/30 | 60/60 | |
| F1_R2 | 30/30 | 120/120 | 0 | 0 | 30/30 | 30/30 | 60/60 | |
| F2_R1 | 30/30 | 78/120 | 42 | 0 | 30/30 | 30/30 | 60/60 | |
| F2_R2 | 30/30 | 120/120 | 0 | 0 | 30/30 | 30/30 | 60/60 | |
| F3_R1 | 30/30 | 81/120 | 39 | 0 | 30/30 | 30/30 | 60/60 | 60/60 sessions |
| F3_R2 | 30/30 | 120/120 | 0 | 0 | 30/30 | 30/30 | 60/60 | 60/60 sessions |
| F4_R1 | 30/30 | 120/120 | 0 | 0 | 30/30 | 30/30 | 0 | |
| F4_R2 | 29/30 | 116/116 | 0 | 0 | 29/29 | 29/29 | 0 | |
| F6_R2 | 30/30 | 100/120 | 0 | 20 | 15/30 | 30/30 | 60/60 | |
| F7_R1 | 30/30 | 26/120 | 94 | 0 | 30/30 | 30/30 | 120/120 | |
| F7_R2 | 30/30 | 120/120 | 0 | 0 | 30/30 | 30/30 | 120/120 | |

Recovery of the sessions in F2 and F7, in ms, median (min to max). Detect runs from the failure to
the coordinator seeing it, resume from there to the next token delivered.

| Case | Tokens prefilled | Detect | Resume | Failure to next token |
| --- | --- | --- | --- | --- |
| F2_R1 | 124 (107 to 137) | 1299 (993 to 1672) | 551 (283 to 726) | 1753 (1301 to 2308) |
| F2_R2 | 40 (24 to 53) | 1266 (918 to 1692) | 188 (95 to 344) | 1518 (1047 to 1953) |
| F7_R1 | 121 (104 to 138) | 1345 (950 to 2188) | 559 (277 to 724) | 1762 (1238 to 2832) |
| F7_R2 | 38 (21 to 53) | 1297 (893 to 2095) | 179 (83 to 346) | 1466 (1054 to 2343) |

- **Every session survived.** In the 389 runs that started, every session finished on a spare, no
  token was delivered twice or out of order, and G2 to G5 pass. All 660 losses were seen through HPX
  admission, and only those of the killed or frozen engines.
- **H9 holds here:** in F3 the resumed engine sent tokens for all 120 of its sessions after the move,
  and every one was refused.
- **A brief freeze moves nothing:** F4 recovered no session in 59 runs.
- **Snapshot (R2) gives the reference tokens** in all 300 recovered sessions of F1, F2, F3 and F7.
  Recompute (R1) gives them in 95 of 300; the other 205 differ at a near-tie. The largest gap among
  the 23 distinct points is 0.264 logits, under the limit of 0.5.
- **G1 fails in F6.** The engine dies while it saves the second turn, so the spare imports the snapshot
  of the first turn and prefills the whole second turn, about 104 tokens, in one go. 20 of 60
  recovered sessions differ, at 2 points, with gaps of 0.068 and 0.164. Recompute differs at the same
  2 points with the same gaps, so the likely cause is the long prefill, as in R1, not the snapshot
  itself. The rule set before the run allows a near-tie only after recompute, so it stays a failed
  gate. R2 sessions that prefilled up to 53 tokens matched in every case.
- **Snapshots shorten the resume** to about a third: 179 to 188 ms against 551 to 559 ms in F2 and F7.
  Detection, 0.9 to 2.2 s, is most of the time either way. H10 needs the sweep over session length in
  step 6.
- **One run did not start:** in F4_R2 run 16 the coordinator ended in HPX start-up, before any
  session, with `bind: Address already in use`. The runner picks a free port before it starts a
  process, and another process took it in between. The runner already started the other processes
  again in that case; since then it does so for the coordinator too.
- **Failure-free speed** with and without snapshots: 144.8 and 145.2 tokens per second (F0). H11 is
  measured in step 6.

## Step 6: session length and snapshot cost

Every session starts with the first L tokens of a note about a town (`context.txt`), followed by its
usual three turns, for L of 0, 128, 256, 512 and 1024. A line `@context <L> <file>` in the fixtures
does this, so the reference and the cluster read the same sessions. At each length:

| Case | Measures |
| --- | --- |
| F2_R1, F2_R2 | recovery of the sessions of a killed engine by recompute and by snapshot: tokens prefilled, resume time (H10) |
| F0_R1, F0_R2 | tokens per second without and with a snapshot after every turn, and snapshot size and time (H11) |

Resume runs from the coordinator seeing the loss to the next token delivered. Detection comes before
it and does not depend on the method, so it is reported but not compared. H11 fails at a length if
snapshots cost more than 10 percent of the tokens per second.

```bash
. bench/setup/rostam_env.sh
sbatch experiments/03_llm_kv_cache/step6.sbatch            # smoke run, 2 runs per case and length
RUNS=10 sbatch experiments/03_llm_kv_cache/step6.sbatch    # full run
```

The full run has 10 runs per case and length, so each recovery median comes from 20 sessions. `MODEL`
selects another model for the same sweep.

### Step 6 results

Job 236967, 10 runs per case and length (smoke run: 236961, 2 runs). SmolLM2-360M (q8_0), one
`medusa` node. All 200 runs ended with G2 to G5 passing. Medians; resume runs from the coordinator
seeing the loss to the next token, total from the kill to the next token.

| Note (tokens) | Session at recovery | R1 resume | R2 resume | R2 / R1 | R1 total | R2 total |
| --- | --- | --- | --- | --- | --- | --- |
| 0 | 113 | 445 ms | 154 ms | 0.35 | 1649 ms | 1341 ms |
| 128 | 242 | 921 ms | 176 ms | 0.19 | 2165 ms | 1384 ms |
| 256 | 370 | 1430 ms | 198 ms | 0.14 | 2773 ms | 1466 ms |
| 512 | 626 | 2567 ms | 244 ms | 0.10 | 3779 ms | 1650 ms |
| 1024 | 1138 | 5035 ms | 330 ms | 0.07 | 6322 ms | 1802 ms |

| Note (tokens) | Tokens/s, no snapshots | Tokens/s, snapshots | Cost | Snapshot | Export | Send |
| --- | --- | --- | --- | --- | --- | --- |
| 0 | 148.4 | 145.2 | 2.2 % | 5.04 MB | 7.4 ms | 4.4 ms |
| 128 | 123.6 | 122.2 | 1.1 % | 10.33 MB | 11.4 ms | 9.0 ms |
| 256 | 101.7 | 104.0 | -2.3 % | 15.57 MB | 16.0 ms | 16.9 ms |
| 512 | 82.3 | 80.3 | 2.4 % | 26.06 MB | 25.6 ms | 31.0 ms |
| 1024 | 54.5 | 53.8 | 1.3 % | 47.04 MB | 42.3 ms | 68.1 ms |

- **Recompute grows with the session:** about 4.5 ms per token prefilled, from 445 ms to 5.0 s. R2
  prefills about 30 tokens at every length; its resume grows from 154 to 330 ms.
- **H10:** R2 resumes faster at every length, from 0.35 of R1's time down to 0.07. The crossover lies
  below the shortest session tested, 113 tokens.
- **H11 holds for SmolLM2:** snapshots after every turn cost -2.3 to 2.4 percent of tokens per second,
  under the 10 percent limit. The spread between lengths, including the negative value, shows the
  noise of the measure.
- **A snapshot takes 40.9 KB per token,** 47 MB in the median at the longest length. Snapshot
  size, export and send are medians over every snapshot of F0_R2 at a length.
- **With the note, sessions differ from the reference also without a failure:** 160 of 160 at 128 to
  512 tokens, 157 of 160 at 1024, and 10 of 160 without the note. In the smoke run the first
  differences were mostly in sessions never recovered, and the same session differed at other points
  in other runs. The likely cause is that two long sessions share each engine's batches in the
  cluster, while the reference plays one session at a time; not proven. Without the note, the
  failure-free runs of steps 4 and 5 matched in every session. Step 6 measures time and cost, so it
  does not compare tokens.

#### Gemma 3 4B

Jobs 238937 (notes of 0 to 256 tokens) and 238938 (512 and 1024), 10 runs per case and length, run
one after the other on medusa00 (smoke run: 238899, 2 runs, on medusa02). Gemma 3 4B Instruct, q8_0,
from [ggml-org/gemma-3-4b-it-GGUF](https://huggingface.co/ggml-org/gemma-3-4b-it-GGUF). Call limit
300 s. All 200 runs ended with G2 to G5 passing.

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

- **Recompute costs about 35 ms per token of session on Gemma 3 4B,** 7.7 times SmolLM2's 4.5 ms.
  R2 prefills about 28 tokens and resumes in 1.15 to 1.39 s at every length, so it takes 0.31 to
  0.04 of R1's time. From the kill to the next token, a session of 1136 tokens was back after 2.8 s
  with R2 and 40.5 s with R1.
- **H10 and H11 hold for Gemma 3 4B too:** R2 is faster at every length, and snapshots cost -1.0 to
  1.1 percent of tokens per second, with 139 KB per token, 3.4 times SmolLM2's; 160 MB in the median
  at the longest length.
- **The smoke run (job 238899, 2 runs, on medusa02) showed 11.2 percent at 128 tokens,** over the
  limit; the full run, with 10 runs, shows 1.1 percent there. Throughput on medusa02 was also higher
  than on medusa00 (19.4 against 14.9 tokens per second without the note), so runs on different
  nodes are not compared.
- **Without the note, 20 of 160 sessions differ from the reference,** against 10 of 160 on SmolLM2;
  which of them were recovered is not broken down here.

## Step 7: the failure matrix on Gemma 3 4B

The same job as step 5 with another model:

```bash
. bench/setup/rostam_env.sh
MODEL=/work/rohan/models/gemma-3-4b-it-Q8_0.gguf sbatch experiments/03_llm_kv_cache/step5.sbatch
MODEL=/work/rohan/models/gemma-3-4b-it-Q8_0.gguf RUNS=30 sbatch --time=12:00:00 experiments/03_llm_kv_cache/step5.sbatch
```

### Step 7 results

Job 239637, 30 runs per case, 5 h 57 min (smoke run: 239137, 2 runs per case, 27 min), both on
medusa02. Table with the gates and times of every case:
[write-up](../../docs/results/stage3.md#failure-matrix-on-gemma-3-4b-job-239637-30-runs-per-case).

- **Same outcome as SmolLM2:** all 390 runs ended, G2 to G5 pass in every run, and G1 fails only in
  F6.
- **Snapshot (R2) gives the reference tokens** in all 300 recovered sessions of F1, F2, F3 and F7.
  Recompute (R1) gives them in 16 of 300, against 95 on SmolLM2. The other 284 first differ at 21
  distinct points, all near-ties, the largest gap being 0.399 logits.
- **H9 holds:** the resumed engine's tokens were refused in 120 of 120 sessions of F3.
- **F6** fails G1 in all 30 runs: 55 of 60 recovered sessions differ, at 3 near-tie points.
- **Recovery in F2:** 2.7 s from the kill to the next token with R2, 5.3 s with R1 (medians).
  Detection takes 1.3 s of both, as on SmolLM2.

## Across three nodes

`run_cluster_nodes.sh` runs the same cases across three nodes of the allocation: root and coordinator
on the first, both engines on the second, both spares on the third, so every token and every snapshot
crosses the network. Remote processes start through `srun --overlap` and pick their port on their own
node; failures go through a signal helper per engine started before the run; the runner waits only on
markers written on its own node, because files written on another node can appear late. It has the
same interface and output as `run_cluster.sh`, so `step5.sbatch` and `step6.sbatch` take it through
`RUNNER`:

```bash
. bench/setup/rostam_env.sh
RUNNER=run_cluster_nodes.sh MODEL=/work/rohan/models/gemma-3-4b-it-Q8_0.gguf \
  sbatch --nodes=3 experiments/03_llm_kv_cache/step5.sbatch
```

### Results across three nodes

Gemma 3 4B on medusa03 to medusa05: smoke 244956 (2 runs per case, 20 min), failure matrix 244976 (30
runs per case, 4 h 08 min), session length sweep 244977 (`LENGTHS="0 512 1024"`, 10 runs per case and
length, 2 h 26 min). Tables: [write-up](../../docs/results/stage3.md#across-three-nodes-jobs-244976-and-244977).

- **The failure matrix gives the same outcome as on one node:** all 390 runs ended, G2 to G5 pass in
  every run, R2 gives the reference tokens in 300 of 300 recovered sessions (R1 in 11 of 300), zombie
  tokens were refused in 120 of 120 sessions, and G1 fails only in F6.
- **Recovery takes as long as on one node:** in F2, 2.5 s from the kill to the next token with R2 and
  5.4 s with R1 (medians).
- **Snapshots cost no more across nodes:** at most 0.7 percent of tokens per second, and the median snapshot of 160 MB takes
  200 ms to reach a spare on another node, against 212 ms within one node.

## Session ranges

A snapshot holds the whole session, so its size grows with every turn. Range export sends only
what a turn added: a part with the session's tokens and KV state for the token positions
`[from, to)`, every layer, K and V. A fresh engine rebuilds the session from its parts, in order.

The engine calls, on branch `inferx-session-ranges` of
[RohanOnKeys/llama.cpp](https://github.com/RohanOnKeys/llama.cpp), commit `cf40f8f4`, three commits
on top of `inferx-session-state`:

| Call | What |
| --- | --- |
| `export_range(session, from, to)` | one part for positions `[from, to)`; the session stays resident. `export_range(session, 0, n)` is the whole session. Refused: an empty range, `to` past the session's tokens, a session not resident |
| `begin_import(session, header)` | start rebuilding a session from parts; `header` is that of one of its parts. Refused: a session already here, another model or KV layout |
| `import_part(session, part)` | add the next part. After each accepted part the session is resident with all tokens so far |
| `import_parts(session, parts)` | `begin_import` and every part in one call; all parts are checked before any is loaded |

`export_session` and `import_session` stay as they were.

`export_range` reads only the cells of `[from, to)` from the KV cache, through two calls added to
llama.cpp on that branch (`llama_state_seq_get_size_range`, `llama_state_seq_get_data_range`). The
engine task does that copy and nothing else; the part is built and checksummed on another HPX task.

A part is a header and a payload. The header holds the format version, the session id, `from` and
`to`, a model id (a hash of the GGUF metadata), the KV layout (`n_layer`, `n_head_kv`, head
dimensions of K and V, K and V types, whether V is stored transposed), a hash of the session's
tokens before `from`, the payload size, and checksums of the payload and of the header. The payload
holds the tokens of the range, then for each layer the K rows and the V values of those positions,
copied unchanged from llama.cpp's KV cache. The byte layout is at the top of
`tools/hpx-continuous-batch-gate/session_parts.h` on that branch.

A part is refused, and the session in the importing engine stays exactly as it was, when it is for
another session, model or KV layout; when it does not start where the session ends (a gap or an
overlap) or does not continue the session's tokens; when its size or a checksum is wrong; when its
format version is unknown; or when the session changed in the importing engine since the last part.

Supported: models with one plain KV cache. Gemma 3 is refused for now: its sliding-window layers
keep a second cache.

`session_ranges.cpp` runs as two processes, like step 3. The donor plays every session and after
every turn exports the part that turn added; it also checks that the part equals one cut out of the
full snapshot and that the parts so far merge into the whole range, byte for byte, and records the
size and time of the full snapshot for comparison. The spare,
for every turn but the last, rebuilds every session from its parts up to that turn in a fresh engine
(part by part, and in one call) and continues it; every continued session must equal the reference
and must find its KV cache resident. It then rebuilds every session from all its parts and compares
the state with the donor's, byte for byte, and checks the refusals: a missing part, parts out of
order, a part of another session, a damaged, short or truncated part, an unknown version, the same
part twice, another model, one call with a missing part, and `begin_import` for a session already
there. The job first runs `llama-hpx-session-parts-test`, which checks the format without a model.

Once, on the login node:

```bash
cd /work/rohan/src/llama-hpx
git fetch rohan inferx-session-ranges
git worktree add --detach /work/rohan/src/llama-hpx-ranges cf40f8f4ea801acbe8354a57f58b55db18d682b2
```

Then, from the repository root:

```bash
. bench/setup/rostam_env.sh
sbatch experiments/03_llm_kv_cache/ranges.sbatch            # smoke run, 2 runs
RUNS=30 sbatch experiments/03_llm_kv_cache/ranges.sbatch    # full run
```

`ranges_cost.sbatch` measures the cost of a turn's part against session length: the time the engine
task is busy with the export and the size of the part, next to the full snapshot. As in step 6,
every session starts with the first 0, 128, 256, 512 or 1024 tokens of a note. It runs SmolLM2-360M
and Qwen3-4B; the first run of each length also rebuilds the sessions from their parts, with all
the checks above. It shares the build folder with `ranges.sbatch`, so the two never run at once.

```bash
curl -L -o /work/rohan/models/Qwen3-4B-Q8_0.gguf https://huggingface.co/Qwen/Qwen3-4B-GGUF/resolve/main/Qwen3-4B-Q8_0.gguf   # once, login node
sbatch experiments/03_llm_kv_cache/ranges_cost.sbatch            # smoke run, 2 runs per length
RUNS=10 sbatch experiments/03_llm_kv_cache/ranges_cost.sbatch    # full run
```

| Job | Engine | What | Result |
| --- | --- | --- | --- |
| 244975 | `8b628da9` | smoke run, SmolLM2-360M, 2 runs | 32 of 32 continued sessions equal the reference; 8 of 8 rebuilt states equal the donor's; 30 of 30 refusals; the job reports FAIL because one unit test expected a refusal that belongs to the engine (fixed since) |
| 245549 | `cf40f8f4` | smoke run, SmolLM2-360M, 2 runs | pass |
| 245551 | `cf40f8f4` | cost, smoke run, both models | pass |
| 245552 | `cf40f8f4` | full run, SmolLM2-360M, 30 runs | pass: 480 of 480 continued sessions equal the reference, 120 of 120 rebuilt states equal the donor's, 450 of 450 refusals |
| 245553 | `cf40f8f4` | cost, SmolLM2-360M, 10 runs per length | pass |
| 245554 | `cf40f8f4` | cost, Qwen3-4B, 10 runs per length | pass: a turn's part keeps the engine busy for 3.0 to 4.6 ms at 160 to 1266 session tokens, a full snapshot for 7.3 to 77.9 ms |

Job 244975 used the first version of `export_range`, which copied the whole session state. All
tables: [write-up](../../docs/results/session-ranges.md).

## Question

When the locality that holds a session's KV cache dies or freezes, can a spare engine take the
session over and produce exactly the tokens a failure-free run would, without the old engine's
tokens reaching the client, and is recomputing the session or restoring a snapshot the faster way
back?

## Test sequence

Each step starts only when the one before it passes; every full run follows a 2-trial smoke run.

| Step | What | Model | Where | Passes when |
| --- | --- | --- | --- | --- |
| 1 | C1: build the fork and run its engine smoke tests | SmolLM2; TinyLlama for the hash checks | one node | C1 |
| 2 | C2: stable reference | SmolLM2 | one node | C2, 30 runs |
| 3 | C3 and C4, after adding the export and import hooks | SmolLM2 | one node | C3 exact in 30 of 30; C4 rate recorded |
| 4 | C5: engines on separate localities, F0 | SmolLM2 | one node | C5, 30 runs |
| 5 | Failure matrix: F0 to F4 and F7 with R1 and R2, F6 with R2 | SmolLM2 | one node | G1 to G5, 30 trials each |
| 6 | Crossover and cost: session length swept; tokens per second with and without snapshots | SmolLM2, then Gemma at two sizes | one node | H10, H11 measured |
| 7 | Failure matrix on Gemma | Gemma 3 4B | one node | G1 to G5, 30 trials each |
| 8 | Failure matrix across three nodes, and part of the session length sweep | Gemma 3 4B | three nodes | G1 to G5, 30 trials each |

C3 checks the premise of R2 and C4 the premise of the near-tie rule for R1, before any failure
depends on them. A C3 failure stops the stage until it is understood.

## Workload

Four concurrent sessions of three turns each; every turn's prompt extends its session; at most 64
new tokens per turn; greedy sampling with a fixed seed; prompts from fixtures kept in this folder.
The reference is the same sessions on one engine with no failure, recorded token by token.

## What each run records

| Record | For |
| --- | --- |
| Every delivered token as (session, owner epoch, index, token id) | G1, G2, G3 |
| Dropped tokens: stale epoch, duplicate index, out of order | G2, G3 |
| First differing token and its logit margin, per divergence | G1, C4 |
| Fence time and source (admission or dispatch error) | G5 |
| Kill to the next token delivered for each affected session | recovery latency |
| Snapshot bytes, export time, import time | H10, H11 |
| Tokens per second, failure-free, with and without snapshots | H11 |

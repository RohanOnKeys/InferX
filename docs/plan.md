# Recoverable Resident State on HPX: Experiment Plan

## Codes

Every short code this project defines, named once here. Each other document repeats the ones it
uses in a table under its title, with a link back here.

Failure scenarios (matrices in sections 7.3 and 8.5). "Host" is the locality that holds the
resident state under test.

| Code | Scenario | What is done |
| --- | --- | --- |
| F0 | No failure | Nothing; the control run |
| F1 | Kill idle host | SIGKILL the host while no call to its component is in flight |
| F2 | Kill host mid-call | SIGKILL the host while a call to its component is in flight |
| F3 | Zombie host | SIGSTOP the host until HPX fences it, then SIGCONT it |
| F4 | Slow, not dead | SIGSTOP the host for less than the detection time, then SIGCONT |
| F5 | Kill and replace | SIGKILL the host; a replacement locality joins and takes ownership of the state |
| F6 | Kill during snapshot | SIGKILL a host while it takes a snapshot (stage 2) |
| F7 | Kill neighbours | SIGKILL the hosts of two adjacent partitions in one step (stage 2) |

Stage 1 follow-up variants (section 7.5):

| Code | Variant | What is done |
| --- | --- | --- |
| J0 | Late joiner | No failure; a new locality joins after the clients, binds its own name and pings the root and the client first |
| J0q | Quiet late joiner | J0 without the joiner's first pings |
| F5a | Replace without removal | F5 without the root's `force_disconnect` of the dead host |
| F5b | Quiet replacement | F5 without the replacement's first pings |

Probes: what stage 1 records after each scenario (section 7.2).

| Code | Probe | Records |
| --- | --- | --- |
| P1 | Direct call | A plain action call on the component's id: value, error, or no answer within the bound |
| P2 | Fenced dispatch | The same action through `dispatch_work`: value, `target_fenced` error, other error, or no answer |
| P3 | Admission | `check_admission` for the host locality at its join epoch: `admitted` or `rejected_fenced` |
| P4 | Name lookup | `find_from_basename` for the component's name, and P1 on the id it returns |
| P5 | Zombie answer | Whether a resumed host answers P1 and P2, seen from the client that observed the fence and from one that did not |
| P6 | Name takeover | Whether a replacement can bind the dead host's name, with and without unregistering it first, and what P4 returns afterwards |
| J4 | Joiner lookup | P4 for the joiner's own name, and P1 on the id it returns (J0, J0q) |

Gates: checks every stage 2 and stage 3 run must pass (sections 10 and 9.6).

| Code | Gate | Passes when |
| --- | --- | --- |
| G1 | Correct result | The result equals the failure-free reference: the stencil field value for value (stage 2), every session's tokens token for token (stage 3) |
| G2 | Single owner | At most one owner epoch per partition or session is accepted at any time |
| G3 | No stale write | No state, boundary exchange or token from a fenced owner epoch is accepted |
| G4a | Run completes | The run finishes within a bound |
| G4b | Exit paths | Recorded, not gated: how each process left (clean, timeout, killed by the harness) |
| G5 | Detection from HPX only | Every fence comes from HPX state or an HPX dispatch error, never from the harness |

Hypotheses (section 4):

| Code | Hypothesis |
| --- | --- |
| H1 | A plain call to a component on a killed host does not resolve by itself while the host is only fenced |
| H2 | A name bound by a killed host stays bound to the dead id |
| H3 | A resumed zombie host still answers; only a check above HPX rejects its results |
| H4 | A replacement can take over a dead host's name only after the old binding is removed |
| H5 | Owner epochs and snapshots give the failure-free result under F1 to F7 |
| H6 | Recovery time follows the number of recomputed steps |
| H7 | Failure-free cost of owner epochs and snapshots is small relative to a stencil step |
| H8 | Recovering a session onto a spare engine gives the reference tokens, by recompute and by snapshot |
| H9 | No token from a zombie engine reaches the client once its owner epoch is fenced |
| H10 | Snapshot recovery beats recompute beyond some session length |
| H11 | Taking a session snapshot per turn costs little next to decoding |

Stage 3 foundation checks, run before any failure is injected (section 9.11):

| Code | Check | Passes when |
| --- | --- | --- |
| C1 | Base builds | The fork at the pinned commit builds against HPX `161df7fc6` and its engine smoke tests pass on Rostam |
| C2 | Stable reference | The same sessions run twice on one engine give identical tokens |
| C3 | Snapshot round trip | A session exported mid-session and imported into a fresh engine in another process continues with the same tokens as the uninterrupted run |
| C4 | Recompute baseline | A session re-prefilled whole on a fresh engine continues with the reference tokens, or diverges only at a near-tie; the rate is recorded |
| C5 | Token path | With engines on separate localities and no failure, the coordinator delivers every session's tokens once, in order, equal to the reference |

Stage 3 recovery strategies (section 9.5):

| Code | Strategy | What the spare engine does |
| --- | --- | --- |
| R1 | Recompute | Prefill the whole session, prompts and accepted tokens, then continue decoding |
| R2 | Snapshot | Import the session's latest saved KV state, prefill the tokens accepted after it, then continue decoding |

Source tags: **[langX]** marks a behaviour measured in langX; **[src]** marks a statement read in
the HPX source at `161df7fc6` and not yet measured; **[s1]** to **[s4]** mark a behaviour measured
in that InferX stage.

Status: stage 1 done ([`results/stage1.md`](results/stage1.md)); stage 2 done on one node and
across three nodes ([`results/stage2.md`](results/stage2.md)), including its cost runs (H6, H7);
stage 3, the LLM runtime with a resident KV cache, done on one node with SmolLM2 and Gemma 3 4B and
across three nodes with Gemma 3 4B ([`results/stage3.md`](results/stage3.md)). This plan is the single source of truth for scope; findings from each stage are folded
back into it.

---

## 0. Sources

| Source | Read | Notes |
| --- | --- | --- |
| [langX](https://github.com/RohanOnKeys/langX) plan, report and results | Fully | Behaviour carried over in section 3.2 |
| [RayX](https://github.com/byekrang/RayX) README and experiment 70 | Through langX | Origin of the supervision harness |
| HPX `supervision` and `supervision_dispatch` at `161df7fc6` | `supervision_api.hpp`, `dispatch_work.hpp`, `testing.hpp` | Sections 3.1 and 3.3 |
| HPX AGAS and basename registration at `161df7fc6` | `basename_registration*.hpp`, `basename_registration.cpp`, `symbol_namespace.cpp`, `locality_namespace_server.cpp`, `addressing_service.cpp` | Section 3.3 |
| HPX checkpoint at `161df7fc6` | `libs/full/checkpoint/include/hpx/checkpoint/checkpoint.hpp` | Section 6.3 |
| HPX migration and resiliency at `161df7fc6` | `migrate_component.hpp`, `async_replay_distributed.hpp`, `resiliency_cpos.hpp` | Section 3.3 |
| HPX `examples/1d_stencil/` at `161df7fc6` | `1d_stencil_5` to `_8` | Section 8.1 |
| [byekrang/llama.cpp](https://github.com/byekrang/llama.cpp), branch `hpx-run-level-analyzer` | README, file layout, `tools/hpx-continuous-batch-gate/engine.h` and `CMakeLists.txt` | Section 9.1 |

---

## 1. Goal

When an HPX locality that holds resident state dies, find out:

1. what logical state was lost;
2. whether an older incarnation of that locality can still produce results;
3. how a replacement safely takes ownership of reconstructed state.

HPX should not need to understand application state (a KV cache, a stencil partition). It may need
clear identity, failure and ownership semantics so that the layer above can recover that state.
The result is useful either way: if current HPX semantics are enough, the stages show how to use
them; if not, they show which piece is missing, and that goes upstream.

Out of scope: section 5.

### 1.1 Terminology

| Term | Meaning here |
| --- | --- |
| Resident state | Application data that lives in a component on one locality across many calls (a stencil partition, a KV cache) |
| Host | The locality that holds a piece of resident state |
| Incarnation | One run of a host process. A restarted process is a new incarnation with a new locality id and join epoch |
| Join epoch | The HPX supervision epoch a locality has when the coordinator joins it |
| Owner epoch | A counter per piece of state, kept above HPX, increased on every change of owner. Separate from the join epoch |
| Owner | The (host, owner epoch) pair currently allowed to change a piece of state |
| Snapshot | A serialized copy of a piece of state at a known step, kept off its host |
| Coordinator | The locality that keeps the ownership table and decides recovery. Late-connecting, as in langX |
| Root | Work-free HPX locality 0. Anchors AGAS and runs no application work. Outside the failure scope |

Consequences:

- Losing a host loses its state since the last snapshot. Recovery is a rebuild from the snapshot
  plus recomputation, never a retry of the last call.
- A zombie host can still hold a complete, plausible copy of the state. Only the owner epoch tells
  it apart from the current owner.

---

## 2. Where this comes from

### 2.1 Line of work

RayX asked how much of the distributed execution Ray is usually used for could run on HPX instead,
especially for fine-grained AI and LLM workloads. Its experiment 70 established HPX locality
supervision. langX used that supervision to run LangGraph agent steps with no lost step, no double
commit and no stale commit under nine failure scenarios. langX steps were stateless: recovery was
re-dispatch from the last committed state. InferX moves to state that lives on a locality.

Ray stays out of the core experiments, so that every recovery is attributable to HPX and the
ownership layer above it, not to an outer restart.

### 2.2 Reused from langX

Files derived from langX name the source file in their header.

| langX path | Use here |
| --- | --- |
| `bench/setup/rostam_env.sh`, `build_hpx.sh` | Environment and HPX build, pinned to `161df7fc6` |
| `bench/hpx_repro/` | Pattern for the stage 1 harness: one C++ binary with roles, a bash runner, handshake files on one node |
| `python/src/langx/island.py`, `signal_agent.py` | Launching localities across nodes, signals, remote ready files (stage 2 onward) |
| `experiments/01_durable_langgraph/run_exp01.py`, `analyze_exp01.py` | One process per trial, fault injection, gates, JSON lines, aggregate |
| `bench/check_md_links.py`, `.github/workflows/ci.yml` | Link check and CI |

---

## 3. HPX as used here

### 3.1 Calls

| Area | Calls | Header at `161df7fc6` |
| --- | --- | --- |
| Supervision | `init`, `finalize`, `discover_and_join`, `snapshot_peers`, `query_state`, `await_terminal`, `check_admission` | `hpx/supervision/supervision_api.hpp` |
| Fenced dispatch | `dispatch_work<Action>(target, epoch, args...)`; failure surfaces as `hpx::error::target_fenced` | `hpx/supervision_dispatch/dispatch_work.hpp` |
| Detection hook | `testing::set_failure_detection_poll_timeout_for_testing` | `hpx/supervision_dispatch/testing.hpp` |
| Membership | `hpx::force_disconnect` | as in langX |
| Components | `component_base`, `HPX_REGISTER_COMPONENT`, `hpx::new_<>`, `client_base` | as in `1d_stencil_5` to `_8` |
| Naming | `register_with_basename`, `find_from_basename`, `unregister_with_basename` | `hpx/components/basename_registration_fwd.hpp` |
| Snapshots | `hpx::util::save_checkpoint`, `restore_checkpoint` | `hpx/checkpoint/checkpoint.hpp` |

### 3.2 Behaviour carried over from langX

Measured in langX. The commit is stated for each row; rows marked "both" were measured on
`cc2be553` and re-checked on `161df7fc6`.

| Behaviour | Finding | Commit | Source |
| --- | --- | --- | --- |
| SIGKILL detection | Three poll windows: 746, 1496, 2997 ms at 250, 500, 1000 ms poll timeout | `cc2be553` | [langX] |
| Dispatch in flight to a killed locality | Never completes; still not ready 30 s after the kill. Open on [hpx#7834](https://github.com/TheHPXProject/hpx/issues/7834) | both | [langX] |
| `check_admission` with a wrong epoch | Admitted for epochs 0, 2 and 101 against join epoch 1. Open on hpx#7834 | both | [langX] |
| Resumed SIGSTOP locality | Its late result arrives as `ok`; its own re-check admits new work; only the caller's view rejects it | `cc2be553` | [langX] |
| SIGSTOP shorter than one poll window | No eviction | `cc2be553` | [langX] |
| Locality leaving right after `finalize()` | Aborted on `cc2be553` ([hpx#7825](https://github.com/TheHPXProject/hpx/issues/7825)); exits cleanly on master after [#7835](https://github.com/TheHPXProject/hpx/pull/7835) | both | [langX] |
| Dead observer and a healthy target | Target marked failed on `cc2be553`; stays running on master after [#7897](https://github.com/TheHPXProject/hpx/pull/7897) | both | [langX] |
| `force_disconnect` from a late-connecting locality | Refused on `cc2be553`; `rc = 0` on master after [#7901](https://github.com/TheHPXProject/hpx/pull/7901) | both | [langX] |
| `snapshot_peers()` after a peer is removed | Still listed on `cc2be553`; gone on master after [#7922](https://github.com/TheHPXProject/hpx/pull/7922) and [#8027](https://github.com/TheHPXProject/hpx/pull/8027) | both | [langX] |
| Workers after the coordinator is lost | Fenced on `cc2be553`; not fenced on master | both | [langX] |
| HPX-only round trip on one node | 75.6 µs `hpx::async`, 83.0 µs `dispatch_work` | `161df7fc6` | [langX] |

### 3.3 What the source says about host loss

Read in the HPX source at `161df7fc6`. Rows that stage 1 measured are repeated with the result in
3.4.

| Topic | Reading | Source |
| --- | --- | --- |
| Admission for a component | `dispatch_work` checks admission against `get_locality_from_id(target)`, so fencing the host locality also refuses dispatch to its components | [src] |
| Admission for an unknown target | `check_admission` returns `admitted` for a target it has no latch for, and never checks the epoch against the join epoch | [src] |
| Re-check on the target | `invoke_fenced_action` re-checks `check_admission(hpx::find_here(), epoch)`, the host's view of itself; a resumed zombie still sees itself as live | [src] |
| Where basename names live | A basename binding is the AGAS name `/<basename>/<n>`, stored on locality `hash(name) % get_initial_num_localities()`. That count is `hpx.localities`, default 1; with `--hpx:ignore-batch-env` and no `--hpx:localities`, every locality maps names to locality 0, the root, so names survive a host's death | [src] |
| Names after locality removal | `locality_namespace::free` unbinds the removed locality's service instances, not names that point at its objects, so a dead host's names stay bound to its ids | [src] |
| Lookup of an unbound name | `find_from_basename` waits on `on_symbol_namespace_event`; it becomes ready only once the name is bound, so a lookup needs a bound | [src] |
| Rebinding a name | `register_with_basename` fails if the sequence number is already bound | [src] |
| Calls after `force_disconnect` | Resolving a locality that AGAS removed throws `locality_was_disconnected` instead of a generic error | [src] |
| Snapshots of components | `save_checkpoint` accepts a component client and serializes the server object through `hpx::get_ptr`, which needs the component on the calling locality; the resulting `checkpoint` is serializable and can be sent as a value | [src] |
| Migration | `hpx::components::migrate` moves a live component; it gives nothing once the source is dead | [src] |
| Resiliency | Distributed `async_replay` re-runs an action on the next locality when a call fails; it is a retry for stateless actions and depends on the failed call returning an error | [src] |

### 3.4 Measured in stages 1 and 2

Stage 1: job 225624, 30 trials per scenario, and job 225632 for the reachability variants. Stage 2:
job 227426, 30 trials per scenario, and job 227702 for three nodes. One node unless stated, poll
timeout 500 ms. Full tables in
[`results/stage1.md`](results/stage1.md) and [`results/stage2.md`](results/stage2.md).

| Topic | Finding | Source |
| --- | --- | --- |
| New call to a killed, fenced host | Fails in 2 ms with `locality_was_disconnected`, before `force_disconnect`, from a client that joined the host and from one that did not | [s1] |
| Call in flight at the kill | Plain and fenced: no answer at 30 s | [s1] |
| Fenced dispatch and admission after the fence | `target_fenced` and `rejected_fenced`, also after the host resumes | [s1] |
| Name of a dead host's component | Still bound to the dead id after the fence and after `force_disconnect` | [s1] |
| Resumed zombie | Answers plain calls with its full state, to both clients; `force_disconnect` cuts it off | [s1] |
| Brief freeze (200 ms) | No fence | [s1] |
| Name takeover | Bind refused while the old binding exists; unregister returns the dead id; rebind succeeds; lookups return the new id | [s1] |
| Reaching a newcomer | After the root force-disconnects a dead locality, existing localities reach a locality that joins later in 2 of 120 calls; without that removal, or with no failure, in 180 of 180. The newcomer reaches them in every case. Mechanism not established. Filed as [hpx#8251](https://github.com/TheHPXProject/hpx/issues/8251) | [s1] |
| Fire-and-forget send to a locality that just died | `hpx::post` raised an uncaught `locality_was_disconnected` that terminated the sending process; `hpx::async` keeps the error in the future | [s2] |
| Fence of a host seen through its components | `check_admission` on the host's locality catches every killed host; a host killed while idle shows first as a `dispatch_work` error 5 ms after the kill | [s2] |
| Recovery of resident state | Owner epochs, snapshots at segment ends and rollback onto spares give the failure-free result value for value in 209 of 209 trials on one node and 210 of 210 across three nodes; from a kill mid-segment to the next commit 1.58 to 1.63 s on one node, 1.47 to 1.77 s across nodes | [s2] |
| Cost of snapshots through the coordinator | 24 to 34 ms per segment with 8 MB per slot, of which 8.6 ms is the snapshot on the host; at 1.52 ms per step that is 5.5 % at k = 200 and 38 % at k = 40 | [s2] |
| Host killed while idle, across nodes | Found by admission after 1.35 to 1.46 s in 26 of 30 trials; the next dispatch failed at once (27 to 29 ms) in only 4, against 30 of 30 (5 ms) on one node | [s2] |

### 3.5 Design rules that follow

1. **Never wait unbounded on a call to a host.** Abandon it once HPX shows the host fenced, and
   record the abandonment [langX].
2. **Owner epochs are checked above HPX.** HPX admission does not check epochs [langX], so every
   message that carries state carries (piece, owner epoch) and the receiver checks it.
3. **Never match on error strings.** Map every call exception to "fenced" or "failed".
4. **Epochs only increase.** An owner epoch is never reused or decreased.
5. **Detection comes from HPX.** The harness knows when it killed a process; the system under test
   does not use that knowledge.
6. **Names are not proof of life.** A name can outlive its host [s1]; the ownership table, not
   AGAS, says who owns a piece of state.
7. **No fire-and-forget to a host that may die.** Send with `hpx::async` and drop the future;
   `hpx::post` to a locality that just died terminated the sender [s2].
8. **No `force_disconnect` during a run.** Spares start before any failure, and a dead host stays
   fenced until the run ends; a locality that joins after a `force_disconnect` is not reachable
   from the ones already running [s1], hpx#8251.

---

## 4. Hypotheses

| ID | Hypothesis | Stage | Falsified if | Outcome |
| --- | --- | --- | --- | --- |
| H1 | A plain call to a component on a killed host does not resolve by itself while the host is only fenced (from langX's in-flight result) | 1 | P1 returns a value or an error within the bound in F1 before `force_disconnect` | Falsified for new calls (error in 2 ms); holds for calls in flight at the kill [s1] |
| H2 | A name bound by a killed host stays bound to the dead id [src] | 1 | P4 returns no id, or a live one, after F1 | Holds, 30/30 [s1] |
| H3 | A resumed zombie host still answers; only a check above HPX rejects its results [langX] | 1 | P5 shows no answer from the zombie in F3 | Holds, 30/30 [s1] |
| H4 | A replacement can take over a dead host's name only after the old binding is removed [src] | 1 | P6 binds without unregistering, or fails after unregistering | Holds, 30/30 [s1] |
| H5 | Owner epochs and snapshots give the failure-free result under F1 to F7 | 2 | Any run fails G1, G2 or G3 | Holds on one node (209/209 trials) and across three nodes (210/210); F5 is covered by F1, F2, F6, F7 [s2] |
| H6 | Recovery time follows the number of recomputed steps | 2 | Recovery time does not grow with recomputed steps | Holds for the part after detection: 18 ms plus 5.2 ms per re-run step; detection (0.9 to 1.5 s) dominates [s2] |
| H7 | Failure-free cost of owner epochs and snapshots is small relative to a stencil step | 2 | Cost above 10 percent of step time at the chosen grain size | Holds for k of at least 200 (5.5 %); fails at k = 100 (13.7 %) and at the matrix's k = 40 (37.9 %), with 1.52 ms per step and 8 MB per slot [s2] |

| H8 | Recovering a session onto a spare engine gives the reference tokens, with R1 and with R2 | 3 | A G1 divergence that is not at a near-tie (9.5) | Not falsified on one node: every divergence is at a near-tie (largest gap 0.264 on SmolLM2, 0.399 on Gemma 3 4B). R2 gives the reference tokens in 300 of 300 recovered sessions on each model, and in 40 and 5 of 60 when the latest snapshot is lost (F6); R1 in 95 and 16 of 300. Across three nodes (Gemma 3 4B) the same: R2 300 of 300, R1 11 of 300, 30 of 60 in F6 [s3] |
| H9 | No token from a zombie engine reaches the client once its owner epoch is fenced | 3 | G3 fails in F3 | Holds on one node: in 60 F3 runs on each model the resumed engine sent tokens for 120 of 120 sessions, all refused; the same across three nodes [s3] |
| H10 | R2 recovers a session faster than R1 beyond some session length | 3 | R1 is faster at every tested length | Holds for SmolLM2: R2 resumes faster at every length from 113 to 1138 tokens, at 0.35 to 0.07 of R1's time; the crossover lies below 113 tokens. Holds for Gemma 3 4B: 0.31 to 0.04 of R1's time from 112 to 1136 tokens, and 0.23 to 0.03 across three nodes [s3] |
| H11 | One snapshot per turn costs little next to decoding | 3 | Failure-free tokens per second drop by more than 10 percent with R2 snapshots | Holds for SmolLM2: -2.3 to 2.4 percent at every length, with snapshots of 47 MB (median at the longest length). Holds for Gemma 3 4B: -1.0 to 1.1 percent, with snapshots of 160 MB (median at the longest length); at most 0.7 percent across three nodes [s3] |

H1 to H4 were expectations from langX and the source; their outcomes come from stage 1, job
225624. H5 comes from stage 2, jobs 227426 and 227702; H6 and H7 from job 228217. H8 and H9 come
from stage 3, jobs 231309 and 239637; H10 and H11 from job 236967, and on Gemma 3 4B from jobs
238937 and 238938. Across three nodes: jobs 244976 (H8, H9) and 244977 (H10, H11).

---

## 5. Non-goals

- Root-loss recovery (out of scope since RayX experiment 70).
- Coordinator-loss recovery in stages 1 to 3. The coordinator holds the ownership table; its loss
  is a later stage.
- Process checkpointing (CRIU and similar): a restored process is exactly the stale incarnation the
  owner epoch must reject.
- Accelerators and GPU memory; stage 3 runs on CPU.
- Performance claims beyond recovery cost and failure-free overhead.
- Ray as part of any recovery measured in stages 1 and 2.
- Model quality of any kind in stage 3.

---

## 6. Architecture

### 6.1 Processes

```text
Root, locality 0              work-free; anchors AGAS and the basename names; outside the failure scope
Coordinator, late-connecting  ownership table: piece of state -> (host, join epoch, owner epoch);
                              joins every host; decides recovery; holds the snapshots
Hosts 1..N, late-connecting   hold resident state in components; serve actions on it
Spare hosts                   started idle before any failure; take ownership on recovery
```

Stage 1 uses a reduced form: root, one host, two clients and a replacement (section 7.1).

### 6.2 Ownership

- The coordinator is the only writer of the ownership table.
- Changing an owner: see the old host fenced through HPX, increase the owner epoch, create the
  state on the new host from a snapshot, then publish the new owner. In stage 2 the owner epoch is
  one generation number for all partitions, increased on every recovery, and the coordinator hands
  each host its neighbours directly, so no name is rebound.
- Every state-carrying call and reply carries (piece, owner epoch). A receiver drops anything whose
  owner epoch is not the current one, and counts it.

### 6.3 Snapshots

- Taken every k steps by each host with `save_checkpoint` on its own components, since
  `save_checkpoint` needs the component local [src]. The `checkpoint` value is sent to the
  coordinator, which keeps it in memory.
- Not on the shared file system: langX saw files written on one Rostam node appear about 30 s late
  on another.
- A snapshot counts only once the coordinator holds it complete for every partition at that step;
  F6 tests a kill before that point.

---

## 7. Stage 1: one stateful component under supervision

### 7.1 Roles

One C++ binary with roles, started by a bash runner with handshake files on one node, following
langX `bench/hpx_repro/`:

| Role | What it does |
| --- | --- |
| `root` | Work-free locality 0 with `--hpx:expect-connecting-localities` |
| `host` | Creates one `state_holder` component (a counter and a small vector), binds it with `register_with_basename`, serves its actions |
| `client` | Late-connecting; joins the host through supervision; holds the component id; runs the probes |
| `client2` | Late-connecting; never joins the host; runs P1 and P4 only, for the view of a locality that did not observe the fence (P5) |
| `replacement` | Joins after the host is fenced; tries to bind the same name (P6) |

`state_holder` actions: `read` returns the counter and a checksum of the vector; `update(n)` adds n
and returns the new value; `slow_update(n, ms)` sleeps, then updates, for F2.

### 7.2 Probes and bounds

After each scenario the client runs the probes twice: once after it sees the host fenced, and once
after the root's `force_disconnect` of the host. The source predicts different answers for the two
(section 3.3).

| Probe | Bound | Recorded |
| --- | --- | --- |
| P1 | 10 s | `value`, `error:<code>`, or `no_answer` |
| P2 | 10 s | `value`, `target_fenced`, `error:<code>`, or `no_answer` |
| P3 | none needed (local read) | `admitted` or `rejected_fenced` |
| P4 | 10 s for the lookup, then P1 on the result | `id_old`, `id_new`, `no_answer` |
| P5 | 10 s | P1 and P2 from `client` and `client2` after SIGCONT |
| P6 | 10 s | bind without unregister, bind after `unregister_with_basename`, then P4 |
| In-flight call (F2) | 30 s, as langX | `ready` or `not_ready` at the bound |

A wait that reaches its bound is recorded as `no_answer`, never retried silently. Each probe prints
one line, `R: scenario=<F> phase=<P> probe=<P> role=<R> result=<...> t_ms=<...>`, with phases
`before`, `fenced`, `resumed`, `removed` and `replaced`. Poll timeout
500 ms through the testing hook on every locality.

### 7.3 Matrix

| Scenario | Probes | Expected | Measured [s1] |
| --- | --- | --- | --- |
| F0 | P1 to P4 | All answer; P3 `admitted`; control | As expected |
| F1 | P1 to P4 | P1 `no_answer` while fenced, `error:locality_was_disconnected` after removal (H1, [src]); P2 `target_fenced`; P3 `rejected_fenced`; P4 `id_old` (H2) | P1 `error:locality_was_disconnected` already while fenced; the rest as expected |
| F2 | in-flight call, P1, P2 | In-flight call `not_ready` at 30 s [langX]; new calls as in F1 | As expected, for plain and fenced in-flight calls |
| F3 | P1 to P5 | Zombie answers P1 (H3); P2 from `client` `target_fenced`; P5 shows what `client2` sees | As expected; `client2` sees the same answers as `client` |
| F4 | P1 to P5 | No eviction [langX, `cc2be553`]; all answer | As expected |
| F5 | P4, P6 | Bind without unregister fails; bind after unregister succeeds; P4 `id_new` (H4) | As expected; then neither client reaches the replacement |

### 7.4 Exit criterion

Every cell of 7.3 recorded on `161df7fc6`: a 2-trial smoke run, then 30 trials per scenario, one
node. Write-up in `docs/results/stage1.md`. Each new gap is drafted as an upstream issue or comment.

Met: job 225624, 180 trials, [`results/stage1.md`](results/stage1.md).

### 7.5 Follow-up: reaching a replacement

In every F5 trial of job 225624, neither existing client reached the replacement locality, while
the replacement reached both the root and the client. Stage 2 depends on spare hosts that existing
localities can reach, so the cause is separated first, 30 trials each:

| Variant | What it separates |
| --- | --- |
| J0 | Whether any locality that connects after the clients is unreachable |
| J0q | The same, without the joiner's first contact |
| F5a | Whether removing the dead host matters |
| F5b | Whether the replacement's own first contact matters (1 of 2 smoke trials without it reached the replacement) |

Each trial records the client's known localities, a ping to the root as control, a ping to the new
locality, and a call on the new component found by name, from both clients.

If a variant isolates an HPX behaviour, it is drafted as an upstream issue with a reproducer.

Result (job 225632, 30 trials each): J0, J0q and F5a reach the newcomer in 30/30 trials from both
clients; F5b in 2/30 from the client and 0/30 from client2. The trigger is the root's
`force_disconnect` of the dead locality before the newcomer joins; the newcomer's first contact does
not matter. Filed as [hpx#8251](https://github.com/TheHPXProject/hpx/issues/8251) with steps to
reproduce. Not pursued further: stage 2 starts its spares before any failure and removes no
locality during a run (rule 8 in 3.5), so the removal order does not arise there.

---

## 8. Stage 2: stateful 1D stencil

### 8.1 Starting point

Modelled on `examples/1d_stencil/1d_stencil_8.cpp` at `161df7fc6`. Versions 5 to 7 already keep partitions in
`partition_server` components, but one locality drives every step: version 5 runs on one locality,
and versions 6 and 7 place partitions across localities with a dataflow driven from the main one. Version 8 runs one
`stepper_server` component per locality, which owns that locality's partitions and pushes boundary
partitions to its neighbours (`from_left`, `from_right`) into receive buffers keyed by step. The
neighbours are found with `find_from_basename` under sequence number `get_locality_id()`. That is
a clean ownership boundary: one stepper per host, one name per stepper.

The stage 2 harness keeps that structure, `heat()` and the push exchange, and is otherwise written
anew (`experiments/02_stateful_stencil/`):

- one partition (slot) per host; the root does no work;
- a coordinator drives the run in segments of k steps and hands each stepper its neighbours, so
  no basename lookup is needed;
- every boundary message carries the generation, and the receive buffer drops stale ones (a
  zombie's message for step t is otherwise accepted);
- each stepper returns a `save_checkpoint` snapshot at the end of every segment (section 6.3);
- boundaries go out with `hpx::async`, not `hpx::post` (rule 7 in 3.5).

### 8.2 Recovery

- Owner epoch: one generation number, kept by the coordinator and increased on every recovery.
- On a host loss: global rollback first. Every stepper restores the last complete snapshot step,
  because a partition's neighbours need boundary values from the same step. Local recovery from
  logged boundary values is a later comparison, not the first design.
- The coordinator configures a spare's stepper with the dead slot, its neighbours and the
  snapshot, and reconfigures every other slot under the new generation.

### 8.3 Reference

Each point of the next step is `heat(left, middle, right)` of the previous step, a pure function of
three values [src]. The result is therefore the same whatever the scheduling, and G1 compares
values exactly against a failure-free run with the same parameters.

### 8.4 Parameters

As run: 4 hosts and 2 spares, 100000 points per slot (400000 in all), 400 steps, k = 40, and a
5 ms pause per step so that faults land inside a segment. Faults in segment 3 on host 0, and host 1
in F7.

### 8.5 Matrix

F0 to F4, F6 and F7, 30 trials each after a 2-trial smoke run, on one node, then across nodes.
Every kill recovers onto a spare, so kill and replace (F5) is covered by F1, F2, F6 and F7.

### 8.6 Exit criterion

G1 to G5 pass across F0 to F7 on Rostam, or a failing gate is explained and reported upstream.
Recovery cost (H6) and failure-free overhead (H7) are reported.

Met on one node (job 227426, G1 to G5 pass in all 209 trials that ran) and across three nodes
(job 227702, 210 of 210), [`results/stage2.md`](results/stage2.md). H6 and H7 measured in job
228217: H6 holds after detection, H7 holds only for k of at least 200 at this grain size.

---

## 9. Stage 3: LLM runtime with a resident KV cache

### 9.1 Starting point

[byekrang/llama.cpp](https://github.com/byekrang/llama.cpp) ("llama-hpx"), branch
`hpx-run-level-analyzer`, puts an HPX serving layer around llama.cpp. In
`tools/hpx-continuous-batch-gate/` it builds a static library, `llama-hpx-engine`, whose `engine`
class is an HPX actor: it alone owns llama.cpp's mutable state (context, batch, KV memory), and
callers submit requests through a typed inbox and receive futures and token streams. Exact-session
reuse keeps a session's KV cache resident in a slot across requests, so a request that extends the
session skips the prefill of its prefix, with byte-identical output. The engine runs in one process:
it has no failed engine, no second locality and no way to save or restore a slot's state.

InferX links `llama-hpx-engine` at a pinned commit, built on Rostam next to InferX; none of the
fork's code is copied into this repository. Stage 3 needs two hooks in the engine, export and import
of one session slot's KV state through llama.cpp's per-sequence state functions
(`llama_state_seq_get_data`, `llama_state_seq_set_data`). They are `export_session` and
`import_session` on branch `inferx-session-state` of
[RohanOnKeys/llama.cpp](https://github.com/RohanOnKeys/llama.cpp), which starts at the pinned commit.
C3 checks them before the harness depends on them.

### 9.2 Processes

```text
Root, locality 0               work-free; outside the failure scope
Coordinator, late-connecting   session table: session -> (engine, owner epoch, accepted tokens);
                               routes turns; delivers each token to the client once; decides recovery
Engines 1..N, late-connecting  one llama-hpx-engine each, model loaded; hold the session slots
Spare engines                  started before any failure with the model loaded (rule 8 in 3.5)
```

One engine per locality, so losing a locality loses exactly that engine's sessions.

### 9.3 Workload

- S concurrent sessions (4), each of T turns (3); each turn's prompt extends the session; at most M
  new tokens per turn (64); greedy sampling with a fixed seed; prompts from fixtures in the
  repository.
- Reference: the same sessions with no failure on one engine, recorded token by token.
- Session length is swept for H10 and H11 by a note of L tokens in front of every session, the
  same questions after it.

### 9.4 Ownership and the token path

- Every token an engine produces carries (session, owner epoch, index). The coordinator accepts a
  token only from the session's current owner epoch and only at the next index; anything else is
  dropped and counted.
- On a fence (admission or a dispatch error, as in stage 2), the coordinator increases the
  session's owner epoch, chooses a spare and recovers the session there.

### 9.5 Recovery

- **R1, recompute:** the spare prefills the whole session (prompts and accepted tokens) as one
  request and continues decoding. Nothing is saved while the session runs.
- **R2, snapshot:** the owning engine exports the session's KV state at the end of each turn, and
  the coordinator has it stored on another engine, not on itself (stage 2: snapshots through one
  coordinator are expensive). That engine is the spare that would take the session over, so the
  snapshot is already there when its owner fails. The spare imports the latest snapshot, prefills the tokens accepted
  after it, and continues.
- R1 changes the batch shape: one long prefill in place of step-by-step decoding. The fork measured
  that such a change can flip a greedy near-tie (one of 40 requests in its same-session prefix
  reuse). G1 therefore reports exact matches and, for each divergence, the logit margin at the
  first differing token; a divergence at a near-tie is reported apart from a recovery error. R2
  restores the saved state, so its tokens are expected to match exactly.
- **Near-tie:** the two tokens are at most 0.5 logits apart after one prefill of everything before
  them; if one run ended the turn, its likeliest end-of-generation token is compared. The limit was
  set before step 5 ran. The gaps known then, from C4, were 0.004 to 0.164 in 8 of 9 cases; the ninth
  ended the turn and was not measured. Only a session recovered by recompute may differ at a
  near-tie; any other difference fails G1.

### 9.6 Gates (stage 3)

- **G1:** every session's tokens equal the reference token for token; divergences at a near-tie
  reported separately (9.5).
- **G2:** one owner epoch per session at a time; no token delivered twice or out of order.
- **G3:** no token from a fenced owner epoch reaches the client.
- **G4a:** every session completes within a bound.
- **G5:** every fence comes from HPX supervision state or a dispatch error.

### 9.7 Matrix

F0 to F4 and F7, each with R1 and with R2, and F6 with R2 only, because R1 takes no snapshots: 30
trials after a 2-trial smoke run, on one node, then on three nodes. "Host" is an engine locality: F1
kills an engine between turns with sessions resident, F2 during generation, F3 freezes it until fenced, F6 kills it while it exports a snapshot,
F7 kills two engines at once.

### 9.8 Models

SmolLM2 for development; Gemma for the measured runs, planned at two sizes and run at one (4B), so that recovery time and
snapshot cost can be set against the KV cache size per token. Model files (GGUF) are downloaded
once on the Rostam login node and are not stored in the repository.

### 9.9 Measured

| Metric | Definition |
| --- | --- |
| Recovery latency | kill to the next token delivered for the session |
| Tokens re-prefilled | R1: the whole session; R2: the tokens after the snapshot |
| Snapshot cost | bytes per session and per token; time to export and to import |
| Failure-free overhead | tokens per second with R2 snapshots against none (H11) |
| Crossover | session length beyond which R2 recovers faster than R1 (H10) |

### 9.10 Exit criterion

G1 to G5 pass across the matrix for R1 and R2, on one node and on three nodes, or a failing gate is
explained; the R1 and R2 crossover reported for SmolLM2 and both Gemma sizes. Write-up in
`docs/results/stage3.md`.

Met on one node with SmolLM2 and Gemma 3 4B, and across three nodes with Gemma 3 4B (jobs 244976
and 244977). G1 to G5 pass in every matrix except G1 in F6, which is explained, and R2 resumes
faster at every length tested. A second Gemma size is future work.

### 9.11 Test sequence

Each step starts only when the one before it passes, with a 2-trial smoke run before every full
run, as in stages 1 and 2.

| Step | What | Model | Where | Passes when |
| --- | --- | --- | --- | --- |
| 1 | C1: build the fork and run its engine smoke tests | SmolLM2; TinyLlama for the hash checks | one node | C1 |
| 2 | C2: stable reference | SmolLM2 | one node | C2, 30 runs |
| 3 | C3 and C4: snapshot round trip and recompute baseline, after adding the export and import hooks | SmolLM2 | one node | C3 exact in 30 of 30; C4 rate recorded |
| 4 | C5: engines on separate localities, the coordinator's token path, F0 | SmolLM2 | one node | C5, 30 runs |
| 5 | Failure matrix (9.7): F0 to F4 and F7 with R1 and R2, F6 with R2 | SmolLM2 | one node | G1 to G5, 30 trials each (H8, H9) |
| 6 | Crossover and cost: session length swept, R1 against R2; tokens per second with and without snapshots | SmolLM2, then Gemma at two sizes | one node | H10, H11 measured |
| 7 | Failure matrix on Gemma | Gemma 3 4B | one node | G1 to G5, 30 trials each |
| 8 | Failure matrix across three nodes, and part of the session length sweep | Gemma 3 4B | three nodes | G1 to G5, 30 trials each |

Step 1 is accepted with two of the fork's tests open, neither on the greedy path InferX uses
([C1 results](../experiments/03_llm_kv_cache/README.md#c1-results)). Step 2 also runs the sessions
together and records how often that changes a token, because a recovered session shares its batch
with other sessions than before the failure. Step 2 passes: 30 of 30 runs identical alone, and 30 of
30 together ([C2 results](../experiments/03_llm_kv_cache/README.md#c2-results)).

Step 3 moves the snapshot between two processes through files; C5 moves it between HPX localities.
C3 passes on sessions resumed at a turn boundary. Sessions resumed in the middle of a turn prefill
tokens that the reference decoded one by one, so their match rate is recorded, not gated. C3 passes:
240 of 240 at a boundary, and 240 of 240 in the middle of a turn. Recompute differs in 9 of 16
distinct cases, so C4 stayed open after step 3. It passes on the recompute sessions of step 5: 205
of 300 differ from the reference, at 23 distinct points, all at a near-tie (largest gap 0.264)
([C3 and C4 results](../experiments/03_llm_kv_cache/README.md#c3-and-c4-results)).

Step 4 runs without failures in three cases: sessions stay on their engine, sessions stay and every
turn is snapshotted to a spare, and every session moves to its spare after the first turn. The moved
sessions exercise the path that recovery uses. Afterwards the old owners are asked to run a turn
under the old owner epoch, and none of their tokens may reach the client. C5 passes: 30 of 30 runs in
every case, and 120 of 120 old owners refused
([C5 results](../experiments/03_llm_kv_cache/README.md#c5-results)).

Step 5 injects every failure in the second turn, at a point that changes from run to run, so that the
trials are not copies of one case
([step 5](../experiments/03_llm_kv_cache/README.md#step-5-the-failure-matrix)). Step 5 on one node:
every session survives, and G2 to G5 pass in all 389 runs that started; the 390th lost its port at start-up. G1 fails only in F6 (15 of 30
runs), where the spare imports the older snapshot and prefills a whole turn; those sessions differ at
near-ties, but the rule allows that only after recompute
([step 5 results](../experiments/03_llm_kv_cache/README.md#step-5-results)).

Step 6 puts a note of 0 to 1024 tokens in front of every session and runs F2 with R1 and R2, and F0
with and without snapshots, at each length
([step 6](../experiments/03_llm_kv_cache/README.md#step-6-session-length-and-snapshot-cost)).
On SmolLM2, R2 resumes faster at every length (0.35 to 0.07 of R1's time) and snapshots cost at most
2.4 percent. With the longer sessions, failure-free runs no longer reproduce the one-session-at-a-time
reference token for token
([step 6 results](../experiments/03_llm_kv_cache/README.md#step-6-results)).

Step 7 on Gemma 3 4B has the same outcome as step 5: G2 to G5 pass in all 390 runs, R2 gives the
reference tokens in 300 of 300 recovered sessions, and G1 fails only in F6
([step 7 results](../experiments/03_llm_kv_cache/README.md#step-7-results)).

C3 checks the premise of R2 (restored state continues exactly) and C4 the premise of the near-tie
rule for R1, before any failure depends on them. A C3 failure stops the stage until it is
understood; a C4 divergence rate is a result in itself.

---

## 10. Gates (stage 2)

- **G1:** final field equals the reference in every run.
- **G2:** at most one owner epoch per stepper accepted per step.
- **G3:** zero accepted messages from a fenced owner epoch.
- **G4a:** every run completes within a bounded multiple of the reference time.
- **G4b (recorded, not gated):** exit path of every locality.
- **G5:** every fence comes from HPX supervision state or a dispatch error. Application `failed`
  publications are zero.

---

## 11. Metrics and records

| Metric | Definition |
| --- | --- |
| Detection latency | kill signal to coordinator seeing the host fenced |
| Recovery latency | kill signal to the first step completed after recovery |
| Recomputed steps | steps between the snapshot used and the failure |
| Snapshot cost | time per snapshot, and bytes |
| Failure-free overhead | step time with owner epochs and snapshots minus without |
| Poll timeout | value set through the testing hook, always reported with detection latency |

- 30 trials per scenario and parameter point after a 2-trial smoke run; median, p95, min and max.
- Every wait bounded; a hang is its own exit path.
- Environment recorded: HPX commit, compiler, nodes, parcelport, cores, kernel.
- Raw records as JSON lines under `_runs/` (ignored); curated `results/*.json` tracked; figures made
  by script only.

---

## 12. Rostam setup

1. HPX master `161df7fc6` with `HPX_WITH_SUPERVISION=ON` (which turns on force disconnect and fault
   tolerance), networking and the TCP parcelport. Build: `bench/setup/build_hpx.sh`.
2. Toolchain: gcc 15.1.0, cmake 3.29.2, boost 1.91.0, hwloc 2.12.0, Python 3.12.3.
3. Connect mode: root with `--hpx:expect-connecting-localities`, every other locality with
   `--hpx:agas`, `--hpx:hpx`, `--hpx:ignore-batch-env`, explicit `--hpx:threads`, `--hpx:bind=none`.
4. Clone, fetch and install on the login node; compute nodes may have no internet.
5. Job scripts resolve paths from `$SLURM_SUBMIT_DIR` and source the environment before
   `set -euo pipefail`.
6. Across nodes: readiness over TCP, not files; ports picked on the node that binds them; remote
   processes stopped by signal; SIGTERM to `srun`, then SIGKILL.

---

## 13. Stages

Stages run in order; each ends with a write-up in `docs/results/`.

| Stage | Exit criterion |
| --- | --- |
| 1: stateful component | Section 7.4; met. Follow-up 7.5: trigger isolated, removal order and reproducer open |
| 2: stateful 1D stencil | Section 8.6; met on one node and across three nodes; H6 holds, H7 holds for k of at least 200 |
| 3: LLM runtime with resident KV cache | Section 9.10; met on one node with SmolLM2 and Gemma 3 4B, and across three nodes with Gemma 3 4B |
| 4: Octo-Tiger | The stage 2 recovery on a real application; criterion set before the stage starts; needs an Octo-Tiger build |

Stages 3 and 4 each depend only on stage 2. The LLM runtime comes first; Octo-Tiger follows when a
build is available.

---

## 14. Repository and conventions

Layout as in the README. `experiments/NN_<name>/` holds the code, job scripts and curated results of
stage NN; `bench/setup/` the Rostam environment and HPX build; `docs/` the plan, `results/` and
`reproduce.md`.

- No placeholder directories; a folder appears with its first file.
- Requirements pinned to the versions on Rostam, in separate files for runtime, build, dev and
  plots, added when first needed.
- C++ follows HPX style with Doxygen comments; Python follows PEP 8 with PEP 257 docstrings.
- Commit subjects imperative, at most 50 characters. Feature branches and pull requests; nothing
  pushed to `main` directly.
- Every result has its command and Rostam job in `docs/reproduce.md`.
- Write-ups: dated, cluster and HPX commit stated, jobs listed, setup table, results tables, "Not
  established", "Claims and non-claims". Inferences are marked as inferences.

---

## 15. Risks

| Risk | Impact | Mitigation |
| --- | --- | --- |
| Calls in flight to a dead host never return [s1] | High | Bound every wait; abandon on fence (3.5) |
| Names outlive their host [s1] | High | Ownership table is authoritative (3.5 rule 6); stage 2 rebinds no name (8.2) |
| Existing localities cannot reach a locality that joins after a `force_disconnect` [s1] | High | Spares start before any failure; no `force_disconnect` during a run (3.5 rule 8); hpx#8251 |
| Fire-and-forget sends to a dead host terminate the sender [s2] | High | `hpx::async` with the future dropped (3.5 rule 7) |
| Snapshot needs the component local [src] | Medium | Each host snapshots its own components and sends the value (6.3); done in stage 2 |
| Global rollback hides per-partition costs | Medium | Report recomputed steps; compare local recovery later |
| Snapshots through one coordinator are expensive at short intervals [s2] | High for stage 3 (a KV cache is large) | Infrequent snapshots, deltas, or snapshots kept off the coordinator |
| Detection too slow without the testing hook | Medium | Report the hook value |
| Scope creep into stages 3 and 4 | High | Stage order and exit criteria (section 13) |

---

## 16. Open questions for HPX maintainers

1. A new call to a killed, fenced host fails with `locality_was_disconnected`, but a call in
   flight at the kill never returns [s1]. Is the in-flight case meant to stay unresolved
   (hpx#7834)?
2. Should removing a locality also drop or mark AGAS names bound to its objects?
3. Is unregister then register the intended way for a replacement to take over a name?
4. Would an "is epoch E still live for target T" check at completion time fit in HPX?
5. Should admission reject an epoch that does not match the target's current epoch (hpx#7834)?
6. After `force_disconnect` of a dead locality, localities already running almost never reach a
   locality that connects later, while it reaches them (section 7.5). Is that expected? Filed as
   [hpx#8251](https://github.com/TheHPXProject/hpx/issues/8251).
7. `hpx::post` to a locality that has just died raised an uncaught `locality_was_disconnected`
   that terminated the sending process [s2]. Is that the intended handling of an error in a
   fire-and-forget call?

---

## 17. Definition of done

1. Stage 1 and stage 2 exit criteria met on Rostam (both met, H6 and H7 measured).
2. Results and figures come from documented commands on a clean checkout.
3. A subset reproduced from a fresh checkout by someone else.
4. Limits stated: root and coordinator out of scope, detection measured with the testing hook,
   rollback scope.
5. Code documented, derived files credited, merged through pull requests.

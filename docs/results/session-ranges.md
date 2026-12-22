# Session ranges: a session's KV state in one part per turn (161df7fc6)

Codes used in this document (full list: [plan, codes](../plan.md#codes)):

| Code | Meaning |
| --- | --- |
| C3 | snapshot round trip: a session exported from one engine and imported into a fresh engine in another process continues with the same tokens. Here the session is rebuilt from its parts instead of one snapshot |

**Date:** 2026-12-21. **Cluster:** Rostam, partition `medusa`, one node per job (medusa00 for the cost
jobs). **HPX:** master `161df7fc6a85baa20b915894d4d07c83186cccbc`. **Engine:** `llama-hpx-engine` on
branch `inferx-session-ranges` of [RohanOnKeys/llama.cpp](https://github.com/RohanOnKeys/llama.cpp),
commit `cf40f8f4`. **Models:** SmolLM2-360M-Instruct and Qwen3-4B, both q8_0, with the KV cache in
f16 and flash attention on. **Nodes:** 2 x Intel Xeon Gold 6148 (40 cores), 92697 MB of memory, no accelerator.

Code: [`experiments/03_llm_kv_cache/`](../../experiments/03_llm_kv_cache/) (`session_ranges.cpp`,
`ranges.sbatch`, `ranges_cost.sbatch`). The calls, the part format and the commands are in the
[stage 3 README](../../experiments/03_llm_kv_cache/README.md#session-ranges).

## What changed

A snapshot ([`stage3.md`](stage3.md)) holds the whole session, so it grows with every turn. Over a
slow link that is too much to send after each one. The engine can now export only the token positions
a turn added, `export_range(session, from, to)`, and a fresh engine rebuilds the session from those
parts, in order. The engine task copies only the cells of the range out of the KV cache; the part is
built and checksummed on another HPX task.

## Summary

* **Sessions rebuilt from their parts continue exactly (C3).** 480 of 480 continued sessions gave the
  tokens of the uninterrupted run, and 120 of 120 sessions rebuilt from all their parts held the
  donor's KV state byte for byte (job 245552).
* **A bad or misplaced part changes nothing.** 450 of 450 were refused, each leaving its session as it
  was (job 245552).
* **The cost of a turn follows the part, not the session.** On Qwen3-4B, a turn of about 80 tokens
  kept the engine busy for 3.0 to 4.6 ms for sessions of 160 to 1266 tokens. A full snapshot took 7.3
  ms at 160 tokens and 77.9 ms at 1266 (job 245554).
* **A part is small next to a long session.** At 1266 tokens on Qwen3-4B, the last turn's part is
  12.1 MB and the snapshot 186.6 MB.

## C3 and refusals (job 245552, SmolLM2-360M, 30 runs)

| Check | Result |
| --- | --- |
| Part format, without a model | 76 of 76 |
| A part equals the one cut out of the full snapshot | 360 of 360 |
| The parts so far merge into the whole range | 360 of 360 |
| Continued after a rebuild, part by part | 240 of 240 equal the reference |
| Continued after a rebuild, in one call | 240 of 240 equal the reference |
| Rebuilt from all parts, state equals the donor's | 120 of 120 |
| Refused with the session unchanged, 15 kinds of bad call or part | 450 of 450 |

Every continued session found its KV cache resident, so it prefilled only the new prompt. The 30
donors produced the same tokens. The same checks passed on Qwen3-4B in the first run of every length
in jobs 245551 and 245554.

## Cost per turn (jobs 245553 and 245554, 10 runs per length)

Four sessions of three turns; a note of 0 to 1024 tokens in front makes them longer. *Busy* is the
time the engine task spends on the export, during which it decodes nothing. Medians of 40 exports.
The first turn's part is the whole session so far, note included, so it costs what a snapshot does.

### Qwen3-4B

| Note (tokens) | Turn | Session (tokens) | Part (tokens) | Part | Snapshot | Busy, part | Busy, snapshot |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 0 | 1 | 80 | 80 | 11.87 MB | 11.87 MB | 4.27 ms | 4.53 ms |
| 0 | 2 | 160 | 80 | 11.72 MB | 23.60 MB | 2.96 ms | 7.29 ms |
| 0 | 3 | 240 | 82 | 12.09 MB | 35.47 MB | 3.05 ms | 12.00 ms |
| 128 | 1 | 210 | 210 | 30.89 MB | 30.90 MB | 10.73 ms | 11.56 ms |
| 128 | 2 | 289 | 80 | 11.72 MB | 42.62 MB | 3.02 ms | 14.54 ms |
| 128 | 3 | 370 | 82 | 12.09 MB | 54.49 MB | 3.52 ms | 20.90 ms |
| 256 | 1 | 338 | 338 | 49.77 MB | 49.77 MB | 21.02 ms | 21.32 ms |
| 256 | 2 | 417 | 80 | 11.72 MB | 61.50 MB | 4.00 ms | 26.36 ms |
| 256 | 3 | 498 | 82 | 12.09 MB | 73.37 MB | 3.07 ms | 31.25 ms |
| 512 | 1 | 594 | 594 | 87.52 MB | 87.52 MB | 37.15 ms | 36.97 ms |
| 512 | 2 | 673 | 80 | 11.72 MB | 99.25 MB | 4.62 ms | 42.10 ms |
| 512 | 3 | 754 | 82 | 12.09 MB | 111.12 MB | 3.08 ms | 46.90 ms |
| 1024 | 1 | 1106 | 1106 | 163.02 MB | 163.03 MB | 68.19 ms | 68.22 ms |
| 1024 | 2 | 1185 | 80 | 11.72 MB | 174.75 MB | 4.03 ms | 73.16 ms |
| 1024 | 3 | 1266 | 82 | 12.09 MB | 186.62 MB | 3.08 ms | 77.91 ms |

### SmolLM2-360M

| Note (tokens) | Turn | Session (tokens) | Part (tokens) | Part | Snapshot | Busy, part | Busy, snapshot |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 0 | 1 | 82 | 82 | 3.38 MB | 3.38 MB | 1.49 ms | 1.49 ms |
| 0 | 2 | 164 | 82 | 3.34 MB | 6.72 MB | 2.50 ms | 1.63 ms |
| 0 | 3 | 246 | 82 | 3.38 MB | 10.08 MB | 1.35 ms | 3.58 ms |
| 128 | 1 | 212 | 212 | 8.66 MB | 8.67 MB | 2.65 ms | 3.84 ms |
| 128 | 2 | 293 | 82 | 3.34 MB | 12.01 MB | 0.89 ms | 4.40 ms |
| 128 | 3 | 376 | 83 | 3.40 MB | 15.39 MB | 1.08 ms | 4.49 ms |
| 256 | 1 | 340 | 340 | 13.91 MB | 13.91 MB | 4.81 ms | 4.96 ms |
| 256 | 2 | 421 | 82 | 3.34 MB | 17.25 MB | 0.90 ms | 4.99 ms |
| 256 | 3 | 503 | 82 | 3.38 MB | 20.61 MB | 0.91 ms | 6.27 ms |
| 512 | 1 | 596 | 596 | 24.39 MB | 24.40 MB | 7.37 ms | 9.12 ms |
| 512 | 2 | 677 | 82 | 3.34 MB | 27.74 MB | 0.92 ms | 8.94 ms |
| 512 | 3 | 759 | 82 | 3.38 MB | 31.10 MB | 0.92 ms | 10.31 ms |
| 1024 | 1 | 1108 | 1108 | 45.37 MB | 45.38 MB | 19.99 ms | 19.15 ms |
| 1024 | 2 | 1189 | 81 | 3.32 MB | 48.72 MB | 1.78 ms | 21.11 ms |
| 1024 | 3 | 1272 | 84 | 3.44 MB | 52.10 MB | 0.95 ms | 22.25 ms |

* From the second turn on, the caller had the part after 20.6 to 23.1 ms on Qwen3-4B and 5.8 to 8.3
  ms on SmolLM2. Most of that is building and checksumming the part, off the engine task.
* **One exception, on the shortest SmolLM2 sessions:** the second turn's part took 2.5 ms, longer than
  the snapshot's 1.6 ms. It repeats in all four jobs that ran this case, and does not appear on
  Qwen3-4B. The cause was not looked into.

## Not established

* Anything on an accelerator or over a slow link: all runs are on CPU, and the parts travel through
  files on one node.
* The effect of an export on sessions that are decoding: exports were timed while the engine had no
  other work.
* The cost with flash attention off. V is then stored transposed, and a range becomes many small
  reads; only the format's unit test covers that layout.
* Models with sliding-window layers, recurrent or hybrid memory: the engine refuses them.

## Claims and non-claims

Claims, on HPX `161df7fc6`, on one node, with SmolLM2-360M and Qwen3-4B (q8_0) and sessions of up to
1272 tokens:

* A session rebuilt from its per-turn parts in a fresh engine continues with the tokens of the
  uninterrupted run.
* The time the engine task spends on a turn's part does not grow with the session, while that of a
  full snapshot does.
* The calls refuse the 15 kinds of bad input tested, without changing the session.

Not claimed: that importing follows the size of a part. `import_part` loads the whole session again
with the new part added, because llama.cpp replaces a sequence when it loads one; `import_parts` loads
it once.

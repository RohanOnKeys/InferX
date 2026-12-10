#!/usr/bin/env python3
"""Summarize a step6.sbatch run: python3 step6_summary.py <dir> <runs> <L>...

<dir>/L<L>/run.log holds the runs at note length L. Prints, per length, the
recovery of the sessions of the killed engine in F2 by recompute (R1) and by
snapshot (R2), and the cost of snapshots in F0: tokens per second without
(F0_R1) and with them (F0_R2), and their size and time.

Resume runs from the coordinator seeing the loss to the next token; the
detection before it does not depend on the method. H11 fails at a length if
snapshots cost more than 10 percent of the tokens per second.
"""
import os
import sys
from statistics import median


def fields(line):
    return dict(p.split("=", 1) for p in line.split()[1:] if "=" in p)


def med(values):
    return median(values) if values else float("nan")


def main():
    out, runs, lengths = sys.argv[1], int(sys.argv[2]), sys.argv[3:]
    print("Recovery in F2, median over the recovered sessions (ms; tokens).")
    print(f"{'L':>5} {'session':>8} {'R1 prefill':>10} {'R1 resume':>10} "
          f"{'R2 prefill':>10} {'R2 resume':>10} {'R2/R1':>6} "
          f"{'R1 total':>9} {'R2 total':>9} {'runs ok':>9} {'differ':>7}")
    cost = []
    all_ok = True
    for L in lengths:
        rows = {"TRIAL": [], "RECOVER": [], "SAVE": [], "RESULT": []}
        with open(os.path.join(out, f"L{L}", "run.log"), encoding="utf-8",
                  errors="replace") as f:
            for line in f:
                kind = line.split(" ", 1)[0]
                if kind in rows:
                    rows[kind].append(fields(line))
        trials = rows["TRIAL"]
        ok = sum(t["ok"] == "1" for t in trials)
        expected = runs * len({t["case"] for t in rows["RESULT"]})
        all_ok = all_ok and ok == expected
        differ = sum(int(t["equal"].split("/")[1]) -
                     int(t["equal"].split("/")[0]) for t in trials)

        def rec(case, key):
            return med([float(r[key]) for r in rows["RECOVER"]
                        if r["case"] == case and float(r[key]) >= 0])

        session = med([float(r["prompt"]) for r in rows["RECOVER"]])
        r1, r2 = rec("F2_R1", "resume_ms"), rec("F2_R2", "resume_ms")
        print(f"{L:>5} {session:>8.0f} {rec('F2_R1', 'prefilled'):>10.0f} "
              f"{r1:>10.0f} {rec('F2_R2', 'prefilled'):>10.0f} {r2:>10.0f} "
              f"{r2 / r1:>6.2f} {rec('F2_R1', 'total_ms'):>9.0f} "
              f"{rec('F2_R2', 'total_ms'):>9.0f} {f'{ok}/{expected}':>9} "
              f"{differ:>7}")

        def speed(case):
            return med([float(t["tokens_per_s"]) for t in trials
                        if t["case"] == case])

        saves = [s for s in rows["SAVE"] if s["case"] == "F0_R2"]
        cost.append((L, speed("F0_R1"), speed("F0_R2"),
                     med([float(s["bytes"]) / 1e6 for s in saves]),
                     med([float(s["bytes"]) / float(s["tokens"]) / 1e3
                          for s in saves]),
                     med([float(s["export_ms"]) for s in saves]),
                     med([float(s["send_ms"]) for s in saves])))

    print("\nSnapshot cost in F0, medians. Overhead: tokens per second lost "
          "with snapshots (H11: at most 10 %).")
    print(f"{'L':>5} {'tok/s none':>10} {'tok/s R2':>9} {'overhead':>9} "
          f"{'MB':>7} {'KB/token':>9} {'export ms':>10} {'send ms':>8}")
    for L, a, b, mb, kb, ex, se in cost:
        print(f"{L:>5} {a:>10.1f} {b:>9.1f} {100 * (a - b) / a:>8.1f}% "
              f"{mb:>7.2f} {kb:>9.1f} {ex:>10.2f} {se:>8.2f}")
    print("STEP6", "RUNS OK" if all_ok else "SOME RUNS FAILED")
    return 0 if all_ok else 1


if __name__ == "__main__":
    sys.exit(main())

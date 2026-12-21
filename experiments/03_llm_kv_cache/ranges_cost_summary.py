#!/usr/bin/env python3
"""Summarize a ranges_cost.sbatch job: python3 ranges_cost_summary.py <out> <runs>

<out> holds one directory per model, with one directory L<length> per note
length. Prints, per model, length and turn, the session length, the size of the
turn's part and of the full snapshot, and how long the engine task was busy
exporting each (medians over sessions and runs). RANGES_COST passes when every
process ended cleanly, every donor of a length produced the same tokens, every
part equals the one cut out of the full snapshot, the parts merge into the whole
range, and in the first run of each length every rebuilt session continued with
the reference tokens and every refusal check held.
"""
import sys
from pathlib import Path
from statistics import median

KINDS = ("RANGE", "PROC", "REFERENCE", "RESUME", "ALLPARTS", "RECOVER",
         "REFUSE")


def fields(line):
    line = line.split(" reason=", 1)[0]
    return dict(p.split("=", 1) for p in line.split()[1:] if "=" in p)


def med(rows, key, scale=1.0):
    return median(float(r[key]) for r in rows) / scale


def main():
    out, runs = Path(sys.argv[1]), int(sys.argv[2])
    cases = sorted(out.glob("*/L*/run.log"),
                   key=lambda p: (p.parts[-3], int(p.parts[-2][1:])))
    print("Medians. busy: time the engine task spent on the export. "
          "call: until the caller had the part.")
    print(f"{'model':26} {'note':>5} {'turn':>4} {'session':>8} {'part':>6} "
          f"{'part MB':>8} {'snap MB':>8} {'part busy ms':>12} "
          f"{'snap busy ms':>12} {'part call ms':>12}")
    problems = []
    for path in cases:
        model, length = path.parts[-3], path.parts[-2]
        rows = {k: [] for k in KINDS}
        with open(path, encoding="utf-8", errors="replace") as f:
            for line in f:
                kind = line.split(" ", 1)[0]
                if kind in rows:
                    rows[kind].append(fields(line))
        ranges = rows["RANGE"]
        for r in ranges:
            r["tokens"] = int(r["to"]) - int(r["from"])
        for turn in sorted({int(r["turn"]) for r in ranges}):
            rs = [r for r in ranges if int(r["turn"]) == turn]
            print(f"{model[:26]:26} {length[1:]:>5} {turn + 1:4} "
                  f"{med(rs, 'to'):8.0f} {med(rs, 'tokens'):6.0f} "
                  f"{med(rs, 'part_bytes', 1e6):8.2f} "
                  f"{med(rs, 'snapshot_bytes', 1e6):8.2f} "
                  f"{med(rs, 'part_engine_ms'):12.2f} "
                  f"{med(rs, 'snapshot_engine_ms'):12.2f} "
                  f"{med(rs, 'part_ms'):12.2f}")

        def every(kind, expected, *keys):
            got = rows[kind]
            good = sum(all(r[k] == "1" for k in keys) for r in got)
            if not got or good != len(got) or expected not in (None, len(got)):
                problems.append(f"{model} {length}: {kind} {good} good of "
                                f"{len(got)}, expected {expected or 'all'}")

        clean = sum(p["rc"] == "0" for p in rows["PROC"])
        if not clean == len(rows["PROC"]) == runs + 1:
            problems.append(f"{model} {length}: {clean} of {runs + 1} "
                            "processes ended cleanly")
        every("REFERENCE", runs, "same")
        every("RANGE", None, "merged_equal", "snapshot_equal")
        every("RESUME", None, "equal", "reused", "carried_ok")
        every("ALLPARTS", None, "equal_state")
        every("RECOVER", 1, "equal_state")
        every("REFUSE", None, "refused", "untouched")

    for p in problems:
        print("PROBLEM", p)
    ok = bool(cases) and not problems
    print(f"SUMMARY cases={len(cases)} runs_per_case={runs} "
          f"problems={len(problems)}")
    print("RANGES_COST", "PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())

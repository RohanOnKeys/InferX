#!/usr/bin/env python3
"""Summarize a c3.sbatch log: python3 c3_summary.py <c3.log> <runs>

Prints one row per method and point, then the C3 verdict. C3 passes when every
process of every run ended cleanly, every donor produced the same tokens, and
every session continued from a snapshot at a turn boundary equals the
reference.
"""
import sys
from statistics import median


def fields(line):
    return dict(p.split("=", 1) for p in line.split()[1:] if "=" in p)


def main():
    path, runs = sys.argv[1], int(sys.argv[2])
    resume, export, proc, donors = [], [], [], []
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            kind = line.split(" ", 1)[0]
            if kind == "RESUME":
                resume.append(fields(line))
            elif kind == "EXPORT":
                export.append(fields(line))
            elif kind == "PROC":
                proc.append(fields(line))
            elif kind == "REFERENCE":
                donors.append(fields(line))

    def med(rows, key, scale=1.0):
        values = [float(r[key]) for r in rows if float(r[key]) >= 0]
        return median(values) / scale if values else float("nan")

    print("method     point     equal      prompt  prefilled  snapshot MB  "
          "import ms  first token ms   (medians)")
    for method in ("snapshot", "recompute"):
        for point in ("boundary", "midturn"):
            rows = [r for r in resume
                    if r["method"] == method and r["point"] == point]
            equal = sum(r["equal"] == "1" for r in rows)
            print(f"{method:10} {point:9} {equal:4}/{len(rows):<4} "
                  f"{med(rows, 'prompt'):8.0f} {med(rows, 'prefilled'):10.0f} "
                  f"{med(rows, 'bytes', 1e6):12.2f} "
                  f"{med(rows, 'import_ms'):10.2f} "
                  f"{med(rows, 'first_token_ms'):15.1f}")
    if export:
        print(f"export: {len(export)} snapshots, median "
              f"{med(export, 'bytes', 1e6):.2f} MB in "
              f"{med(export, 'export_ms'):.2f} ms")

    clean = sum(p["rc"] == "0" for p in proc)
    same = sum(d["same"] == "1" for d in donors)
    gate = [r for r in resume
            if r["method"] == "snapshot" and r["point"] == "boundary"]
    equal = sum(r["equal"] == "1" for r in gate)
    ok = (clean == len(proc) == 2 * runs and same == len(donors) == runs
          and bool(gate) and equal == len(gate))
    print(f"SUMMARY processes_ok={clean}/{2 * runs} donors_same={same}/{runs} "
          f"snapshot_boundary_equal={equal}/{len(gate)}")
    print("C3", "PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())

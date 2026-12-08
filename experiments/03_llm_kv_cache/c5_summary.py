#!/usr/bin/env python3
"""Summarize a c5.sbatch log: python3 c5_summary.py <c5.log> <runs> <case>...

C5 passes when, in every run of every case, the coordinator delivered each
session's tokens once, in order and equal to the reference, and nothing else
went wrong (ok=1 in the CASE line).
"""
import sys
from statistics import median


def fields(line):
    return dict(p.split("=", 1) for p in line.split()[1:] if "=" in p)


def main():
    path, runs, cases = sys.argv[1], int(sys.argv[2]), sys.argv[3:]
    rows = {"CASE": [], "SAVE": [], "MOVE": [], "RESULT": []}
    problems = []
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            kind = line.split(" ", 1)[0]
            if kind in rows:
                rows[kind].append(fields(line))
            elif kind == "LOGLINE":
                problems.append(line.rstrip())

    def med(items, key):
        values = [float(r[key]) for r in items]
        return median(values) if values else float("nan")

    print("case       ok        sessions equal   tokens delivered   "
          "old owner refused   tokens/s (median)")
    all_ok = True
    for case in cases:
        mine = [r for r in rows["CASE"] if r["case"] == case]
        ended = [r for r in rows["RESULT"]
                 if r["case"] == case and r["exit"] == "0"]
        ok = sum(r["ok"] == "1" for r in mine)
        all_ok = all_ok and ok == len(mine) == len(ended) == runs

        def total(key):
            pairs = [r[key].split("/") for r in mine if "/" in r[key]]
            return (f"{sum(int(a) for a, _ in pairs)}/"
                    f"{sum(int(b) for _, b in pairs)}" if pairs else "-")

        print(f"{case:10} {f'{ok}/{runs}':9} {total('equal'):16} "
              f"{total('delivered'):18} {total('old_refused'):19} "
              f"{med(mine, 'tokens_per_s'):.1f}")
    if rows["SAVE"]:
        print(f"snapshot over HPX: {len(rows['SAVE'])}, median "
              f"{med(rows['SAVE'], 'bytes') / 1e6:.2f} MB, export "
              f"{med(rows['SAVE'], 'export_ms'):.2f} ms, send "
              f"{med(rows['SAVE'], 'send_ms'):.2f} ms")
    if rows["MOVE"]:
        print(f"take over: {len(rows['MOVE'])}, median "
              f"{med(rows['MOVE'], 'ms'):.2f} ms, of which import "
              f"{med(rows['MOVE'], 'import_ms'):.2f} ms")
    for p in problems[:30]:
        print(p[:300])
    if len(problems) > 30:
        print(f"... {len(problems) - 30} more")
    print("C5", "PASS" if all_ok else "FAIL")
    return 0 if all_ok else 1


if __name__ == "__main__":
    sys.exit(main())

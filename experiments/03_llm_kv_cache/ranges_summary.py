#!/usr/bin/env python3
"""Summarize a ranges.sbatch log: python3 ranges_summary.py <ranges.log> <runs>

Prints the bytes of a turn's range part next to the whole range and the full
snapshot, the resume rows per method and cut, and the refusal checks, then the
verdict. The ranges check (C3 for ranges) passes when the unit test passed,
every process of every run ended cleanly, every donor produced the same tokens,
every part equals the one cut out of the full snapshot and the parts after each
turn merged into the whole range byte for byte, every session rebuilt from parts continued with the reference tokens from its parts'
KV cache, every session rebuilt from all its parts holds the donor's state byte
for byte, and every bad or misplaced part was refused without changing its
session.
"""
import sys
from collections import defaultdict
from statistics import median


def fields(line):
    return dict(p.split("=", 1) for p in line.split()[1:] if "=" in p)


def med(rows, key, scale=1.0):
    values = [float(r[key]) for r in rows if float(r[key]) >= 0]
    return median(values) / scale if values else float("nan")


def count(rows, key):
    return sum(r[key] == "1" for r in rows)


def main():
    path, runs = sys.argv[1], int(sys.argv[2])
    rows = defaultdict(list)
    unit = None
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            kind = line.split(" ", 1)[0]
            if kind == "REFUSE":
                # The reason is free text: keep only the fields before it.
                rows[kind].append(fields(line.split(" reason=", 1)[0]))
            elif kind in ("RANGE", "RESUME", "ALLPARTS", "RECOVER", "PROC",
                          "REFERENCE", "REFUSALS"):
                rows[kind].append(fields(line))
            elif kind == "SESSION_PARTS_TEST":
                unit = fields(line)

    ranges = rows["RANGE"]
    print("turn  parts  part KB  whole KB  snapshot KB  part/snapshot  "
          "part busy ms  snapshot busy ms  part call ms  merged  cut   "
          "(medians)")
    for turn in sorted({int(r["turn"]) for r in ranges}):
        rs = [r for r in ranges if int(r["turn"]) == turn]
        part, snap = med(rs, "part_bytes"), med(rs, "snapshot_bytes")
        print(f"{turn:4} {len(rs):6} {part / 1e3:8.1f} "
              f"{med(rs, 'whole_bytes', 1e3):9.1f} {snap / 1e3:12.1f} "
              f"{part / snap:14.3f} {med(rs, 'part_engine_ms'):13.2f} "
              f"{med(rs, 'snapshot_engine_ms'):17.2f} "
              f"{med(rs, 'part_ms'):13.2f} "
              f"{count(rs, 'merged_equal'):4}/{len(rs)} "
              f"{count(rs, 'snapshot_equal'):3}/{len(rs)}")
    if ranges:
        tokens = [int(r["to"]) - int(r["from"]) for r in ranges]
        per_token = [float(r["part_bytes"]) / t for r, t in zip(ranges, tokens)]
        print(f"part bytes per token: median {median(per_token) / 1e3:.2f} KB")

    resume = rows["RESUME"]
    print("method    cut  equal      reused     prefilled  part KB  "
          "import ms  first token ms   (medians)")
    for method in ("stepwise", "oneshot"):
        for cut in sorted({int(r["cut"]) for r in resume}):
            rs = [r for r in resume
                  if r["method"] == method and int(r["cut"]) == cut]
            print(f"{method:9} {cut:3} {count(rs, 'equal'):4}/{len(rs):<4} "
                  f"{count(rs, 'reused'):4}/{len(rs):<4} "
                  f"{med(rs, 'prefilled'):10.0f} "
                  f"{med(rs, 'part_bytes', 1e3):8.1f} "
                  f"{med(rs, 'import_ms'):10.2f} "
                  f"{med(rs, 'first_token_ms'):15.1f}")

    refuse = rows["REFUSE"]
    print("refusal check            refused   untouched")
    for check in dict.fromkeys(r["check"] for r in refuse):
        rs = [r for r in refuse if r["check"] == check]
        print(f"{check:24} {count(rs, 'refused'):3}/{len(rs):<4} "
              f"{count(rs, 'untouched'):5}/{len(rs)}")

    clean = sum(p["rc"] == "0" for p in rows["PROC"])
    same = count(rows["REFERENCE"], "same")
    merged = count(ranges, "merged_equal")
    cut = count(ranges, "snapshot_equal")
    equal = sum(r["equal"] == "1" and r["reused"] == "1"
                and r["carried_ok"] == "1" for r in resume)
    allparts = count(rows["ALLPARTS"], "equal_state")
    recover = count(rows["RECOVER"], "equal_state")
    refused = sum(r["refused"] == "1" and r["untouched"] == "1"
                  for r in refuse)
    unit_ok = unit is not None and unit.get("fail") == "0"
    ok = (unit_ok
          and clean == len(rows["PROC"]) == 2 * runs
          and same == len(rows["REFERENCE"]) == runs
          and bool(ranges) and merged == len(ranges) == cut
          and bool(resume) and equal == len(resume)
          and bool(rows["ALLPARTS"]) and allparts == len(rows["ALLPARTS"])
          and len(rows["RECOVER"]) == runs and recover == runs
          and bool(refuse) and refused == len(refuse))
    unit_text = f"{unit['pass']}/{int(unit['pass']) + int(unit['fail'])}" \
        if unit else "missing"
    print(f"SUMMARY unit_test={unit_text} processes_ok={clean}/{2 * runs} "
          f"donors_same={same}/{runs} merged={merged}/{len(ranges)} "
          f"cut_equal={cut}/{len(ranges)} "
          f"resumed_equal={equal}/{len(resume)} "
          f"all_parts_equal={allparts}/{len(rows['ALLPARTS'])} "
          f"recovered={recover}/{runs} refused={refused}/{len(refuse)}")
    print("RANGES", "PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())

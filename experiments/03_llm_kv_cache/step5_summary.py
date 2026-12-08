#!/usr/bin/env python3
"""Summarize a step5.sbatch log.

    python3 step5_summary.py points <log>
    python3 step5_summary.py table <log> <gaps> <runs> <case>...

points prints the distinct first differences from the reference, as input for
logit_gap. table prints the gates and the recovery times, with the output of
logit_gap in the file <gaps>.

G1 passes if every session either equals the reference or was recovered by
recompute and first differs at a near-tie: the two tokens are at most
NEAR_TIE logits apart. Every other difference fails it (plan, section 9.5).
G2 to G5 are checked by the coordinator.
"""
import sys
from collections import Counter
from statistics import median

NEAR_TIE = 0.5


def fields(line):
    return dict(p.split("=", 1) for p in line.split()[1:] if "=" in p)


def read(path):
    rows = {"TRIAL": [], "RECOVER": [], "SAVE": [], "RESULT": [], "DIFF": []}
    other = []
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            kind = line.split(" ", 1)[0]
            if kind in rows:
                rows[kind].append(fields(line))
            elif kind == "LOGLINE":    # LOGLINE <case>_run<n>/<file>:<text>
                text = line.split(".log:", 1)[-1]
                if text.startswith("DIFF "):
                    rows["DIFF"].append(fields(text))
                else:
                    other.append(line.rstrip())
    return rows, other


def point(d):
    return d["session"], d["turn"], d["index"], d["got"]


def spread(values):
    if not values:
        return "-"
    return f"{median(values):.0f} ({min(values):.0f}-{max(values):.0f})"


def table(path, gap_path, runs, cases):
    rows, other = read(path)
    gaps = {}
    with open(gap_path, encoding="utf-8") as f:
        for line in f:
            if line.startswith("GAP "):
                d = fields(line)
                gaps[point(d)] = float(d["gap"])

    def near(d):
        return (d["how"] == "recompute"
                and abs(gaps.get(point(d), float("inf"))) <= NEAR_TIE)

    all_ok = True
    print(f"{'case':6} {'runs':6} {'sessions':9} {'near-tie':9} {'other':6} "
          f"{'G1':6} {'G2':6} {'G3':6} {'G4a':6} {'G5':6} {'recovered':10} "
          f"{'late sender refused':20} tokens/s")
    for case in cases:
        trials = [r for r in rows["TRIAL"] if r["case"] == case]
        ended = [r for r in rows["RESULT"]
                 if r["case"] == case and r["exit"] == "0"]
        diffs = [d for d in rows["DIFF"] if d["case"] == case]
        bad = {d["run"] for d in diffs if not near(d)}

        def total(key):
            pairs = [r[key].split("/") for r in trials]
            return (f"{sum(int(a) for a, _ in pairs)}/"
                    f"{sum(int(b) for _, b in pairs)}")

        # A run without all its sessions has not shown G1 either.
        gates = [sum(r["g4a"] == "1" and r["run"] not in bad for r in trials)]
        gates += [sum(r[g] == "1" for r in trials)
                  for g in ("g2", "g3", "g4a", "g5")]
        # F3 tests nothing unless the resumed engine sent something.
        late = total("late") if case.startswith("F3") else "-"
        silent = case.startswith("F3") and any(
            r["late"].startswith("0/") for r in trials)
        ok = (len(trials) == len(ended) == runs and not silent
              and all(g == runs for g in gates))
        all_ok = all_ok and ok
        speed = [float(r["tokens_per_s"]) for r in trials]
        g = [f"{x}/{runs}" for x in gates]
        print(f"{case:6} {f'{len(ended)}/{runs}':6} {total('equal'):9} "
              f"{sum(near(d) for d in diffs):<9} "
              f"{sum(not near(d) for d in diffs):<6} "
              f"{g[0]:6} {g[1]:6} {g[2]:6} {g[3]:6} {g[4]:6} "
              f"{total('recovered'):10} {late:20} "
              f"{f'{median(speed):.1f}' if speed else '-'}")

    print("\nRecovered sessions, ms as median (min-max). detect: failure to the "
          "coordinator seeing it;\nresume: from there to the next token; "
          "total: failure to the next token.")
    print(f"{'case':6} {'sessions':9} {'how':20} {'prefilled':14} "
          f"{'detect':18} {'resume':16} {'total':18} seen through")
    for case in cases:
        rec = [r for r in rows["RECOVER"] if r["case"] == case]
        if not rec:
            continue

        def col(key):
            return spread([float(r[key]) for r in rec if float(r[key]) >= 0])

        def count(key):
            return ",".join(f"{k}:{n}" for k, n in
                            Counter(r[key] for r in rec).most_common())

        print(f"{case:6} {len(rec):<9} {count('how'):20} "
              f"{col('prefilled'):14} {col('detect_ms'):18} "
              f"{col('resume_ms'):16} {col('total_ms'):18} {count('source')}")

    points = Counter(point(d) + (d["how"],) for d in rows["DIFF"])
    if points:
        print(f"\nFirst differences, {len(points)} distinct "
              f"(near-tie: gap at most {NEAR_TIE}; token -1 ended the turn):")
        for (s, t, i, got, how), n in sorted(points.items()):
            gap = gaps.get((s, t, i, got))
            print(f"  {s} turn={t} index={i} got={got} how={how} times={n} "
                  f"gap={'unknown' if gap is None else f'{gap:.4f}'}")

    exits = Counter(r["exit"] for r in rows["RESULT"] if r["exit"] != "0")
    if exits:
        print("\nexits other than 0:", dict(exits))
    # Processes print HPX errors when a peer dies, so most of these are
    # expected; problems come first.
    other.sort(key=lambda x: not any(
        k in x for k in (":PROBLEM", ":ERROR", "terminate")))
    for line in other[:15]:
        print(line[:250])
    if len(other) > 15:
        print(f"... {len(other) - 15} more")
    print("STEP5", "PASS" if all_ok else "FAIL")
    return 0 if all_ok else 1


def main():
    if sys.argv[1] == "points":
        for p in sorted({point(d) for d in read(sys.argv[2])[0]["DIFF"]}):
            print(*p)
        return 0
    return table(sys.argv[2], sys.argv[3], int(sys.argv[4]), sys.argv[5:])


if __name__ == "__main__":
    sys.exit(main())

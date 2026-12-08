#!/usr/bin/env python3
"""Give each process its own cores on one node.

    lscpu -p=CPU,CORE,SOCKET,NODE | python3 place_cores.py 8 8 8 8 3 3

Prints one line per process, in the order of the arguments: the list of its
cores, one hardware thread per core, all on one NUMA node. The largest
processes are placed first. Fails if they do not fit.
"""
import sys


def main():
    want = [int(a) for a in sys.argv[1:]]
    free, seen = {}, set()
    for line in sys.stdin:
        if line.startswith("#") or not line.strip():
            continue
        cpu, core, socket, node = (line.strip().split(",") + [""])[:4]
        if (core, socket) in seen:
            continue    # second hardware thread of a core
        seen.add((core, socket))
        free.setdefault(int(node or 0), []).append(int(cpu))
    placed = {}
    for i in sorted(range(len(want)), key=lambda i: -want[i]):
        for node in sorted(free):
            if len(free[node]) >= want[i]:
                placed[i], free[node] = free[node][:want[i]], free[node][want[i]:]
                break
        else:
            sys.exit(f"process {i} needs {want[i]} cores; left per NUMA node: "
                     f"{ {n: len(c) for n, c in free.items()} }")
    for i in range(len(want)):
        print(",".join(map(str, placed[i])))


if __name__ == "__main__":
    main()

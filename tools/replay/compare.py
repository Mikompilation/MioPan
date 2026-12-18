#!/usr/bin/env python3
"""Compare two state logs (MIOPAN_STATE_LOG) tick by tick.

    compare.py a.tsv b.tsv              every column must be equal
    compare.py a.tsv b.tsv --tolerance 5   named floats may differ by 5

Exit code 0 when the logs agree, 1 when they do not.  The report names each
column that differs and the first tick it did, earliest first, because the
first one is the cause more often than the rest.
"""

import argparse
import sys


def read(path):
    with open(path, encoding="utf-8") as log:
        names = log.readline().rstrip("\n").split("\t")
        rows = []
        for line in log:
            cells = line.rstrip("\n").split("\t")
            # The last row of a run that was killed may be cut short.
            if line.endswith("\n") and len(cells) == len(names):
                rows.append(cells)
    return names, rows


def is_float(name):
    """The columns miopan_statelog.cpp writes with PutFloat()."""
    if name.startswith("save."):
        return False
    return name.rsplit(".", 1)[-1] in (
        "x", "y", "z", "rot", "wait", "fov", "pitch", "charge") and name != "ev.wait"


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("a")
    parser.add_argument("b")
    parser.add_argument("--tolerance", type=float, default=0.0,
                        help="how far apart a named float may be")
    parser.add_argument("--ignore", action="append", default=[],
                        help="leave out columns starting with this; repeatable")
    parser.add_argument("--only", action="append", default=[],
                        help="compare just columns starting with this; repeatable")
    parser.add_argument("--limit", type=int, default=40,
                        help="how many columns to name")
    args = parser.parse_args()

    names, a = read(args.a)
    names_b, b = read(args.b)
    if names != names_b:
        # A later build may log more.  Compare what both have, and say so.
        shared = [name for name in names if name in names_b]
        only = [name for name in names + names_b if name not in shared]
        print(f"not compared, in one log only: {', '.join(only)}")
        from_a = [names.index(name) for name in shared]
        from_b = [names_b.index(name) for name in shared]
        a = [[row[i] for i in from_a] for row in a]
        b = [[row[i] for i in from_b] for row in b]
        names = shared
    if not a or not b:
        print("an empty log: nothing was compared")
        return 1

    first = {}
    count = {}
    worst = {}
    ticks = min(len(a), len(b))
    columns = [i for i, name in enumerate(names)
               if not any(name.startswith(prefix) for prefix in args.ignore) and
               (not args.only or any(name.startswith(prefix) for prefix in args.only))]
    for row in range(ticks):
        if a[row] == b[row]:
            continue
        for i in columns:
            x, y = a[row][i], b[row][i]
            if x == y:
                continue
            if is_float(names[i]):
                gap = abs(float(x) - float(y))
                if gap <= args.tolerance:
                    continue
                worst[i] = max(worst.get(i, 0.0), gap)
            first.setdefault(i, row)
            count[i] = count.get(i, 0) + 1

    played = sum(1 for row in a[:ticks] if row[names.index("phase")] == "normal")
    print(f"{ticks} ticks compared, {played} of them in normal play")
    if len(a) != len(b):
        print(f"DIFFERENT LENGTH: {len(a)} and {len(b)} ticks")
    if not first:
        print("every column agrees" if len(a) == len(b) else
              "every column agrees as far as the shorter goes")
        return 0 if len(a) == len(b) else 1

    print(f"{len(first)} of {len(columns)} columns differ:")
    for i in sorted(first, key=lambda i: (first[i], i))[:args.limit]:
        row = first[i]
        line = (f"  {names[i]:24} from tick {a[row][0]:>6} ({a[row][1]}), "
                f"{count[i]} ticks: {a[row][i]} / {b[row][i]}")
        if i in worst:
            line += f"  (at most {worst[i]:.6g} apart)"
        print(line)
    if len(first) > args.limit:
        print(f"  ... and {len(first) - args.limit} more")
    return 1


if __name__ == "__main__":
    sys.exit(main())

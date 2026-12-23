#!/usr/bin/env python3
"""Compare two FASM files feature by feature, as canonical single-bit features.

    fasmdiff.py <reference.fasm> <other.fasm> [<report.txt>]

The reference is usually Vivado's bitstream decoded with prjxray's bit2fasm
(--canonical), the other nextpnr's FASM of the same netlist imported from
Vivado.  Each line `TILE.NAME[hi:lo] = N'b...` (or `= N'h...`, `= N'd...`)
becomes one `TILE.NAME[i]` per set bit; a plain `TILE.NAME` stays as it is.
Comments and blank lines are ignored.

Prints, per tile type and feature kind (the feature name with its numbers
replaced by N), how many features only the reference has and how many only
the other has, the largest first.  The report file, when given, lists every
differing feature.
"""
import re
import sys
from collections import Counter

VALUE = re.compile(r"^(\d+)'([bhdo])([0-9a-fA-F_]+)$")
RANGE = re.compile(r"^(.*)\[(\d+)(?::(\d+))?\]$")


def features(path):
    out = set()
    with open(path) as f:
        for line in f:
            line = line.split("#", 1)[0].strip()
            if not line:
                continue
            if "=" in line:
                name, val = (x.strip() for x in line.split("=", 1))
            else:
                name, val = line, None
            m = RANGE.match(name)
            if m:
                base, hi = m.group(1), int(m.group(2))
                lo = int(m.group(3)) if m.group(3) is not None else hi
            else:
                base, hi, lo = name, None, None
            if val is None:
                out.add(name)
                continue
            v = VALUE.match(val.replace(" ", ""))
            if v:
                n = int(v.group(3).replace("_", ""), {"b": 2, "h": 16, "d": 10, "o": 8}[v.group(2)])
            else:
                n = int(val, 0)
            if hi is None:
                if n:
                    out.add(base)
                continue
            for i in range(lo, hi + 1):
                if (n >> (i - lo)) & 1:
                    out.add(f"{base}[{i}]")
    return out


def kind(feature):
    tile, _, rest = feature.partition(".")
    ttype = re.sub(r"_X\d+Y\d+$", "", tile)
    return ttype + "." + re.sub(r"\d+", "N", rest)


def main():
    ref, other = features(sys.argv[1]), features(sys.argv[2])
    only_ref, only_other = ref - other, other - ref
    print(f"reference {len(ref)} features, other {len(other)}, common {len(ref & other)}, "
          f"only in the reference {len(only_ref)}, only in the other {len(only_other)}")
    a, b = Counter(kind(x) for x in only_ref), Counter(kind(x) for x in only_other)
    rows = sorted(set(a) | set(b), key=lambda k: -(a[k] + b[k]))
    print(f"{'only ref':>9} {'only other':>10}  kind")
    for k in rows[:60]:
        print(f"{a[k]:9d} {b[k]:10d}  {k}")
    if len(sys.argv) > 3:
        with open(sys.argv[3], "w") as f:
            for x in sorted(only_ref):
                f.write(f"-\t{x}\n")
            for x in sorted(only_other):
                f.write(f"+\t{x}\n")


if __name__ == "__main__":
    main()

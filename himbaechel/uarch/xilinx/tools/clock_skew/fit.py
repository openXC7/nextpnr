#!/usr/bin/env python3
"""fit.py OUTDIR [DIE]

From vivado.tcl's dumps: the clock tree's rates for clock_tree.cc, and
Vivado's effective skew (destination - source clock delay - pessimism removal)
on every path, by whether its two clock pins share a clock region.

  rates  least squares over the flip-flop clock pins of every clock, Vivado's
         BUFG -> pin net delay against (region rows away from the BUFGs,
         columns away from the spine), per corner; the geometry (HROW rows,
         spine column, BUFG rows) comes from tiles.txt, as nextpnr takes it
         from the chipdb.  The block RAM clock pin offset is Vivado's effective
         skew on flip-flop -> block RAM paths in one region (its net delay
         alone is earlier than a flip-flop's: the rest is inside the RAMB36).
  skew   per kind of path and corner, the median effective skew; between two
         regions it is the clock-path variation hold-fix's region margin is for.
"""
import collections
import os
import statistics
import sys

import numpy as np

out = sys.argv[1]
die = sys.argv[2] if len(sys.argv) > 2 else "<die>"  # the chipdb's die name, e.g. xc7a50t
hrow, spine, bufg_rows = [], None, []
for line in open(os.path.join(out, "tiles.txt")):
    t, row, col, typ = line.rstrip("\n").split("\t")
    if typ.startswith("CLK_HROW_"):
        hrow.append(int(row))
        spine = int(col)
    if typ.startswith(("CLK_BUFG_TOP", "CLK_BUFG_BOT")):
        bufg_rows.append(int(row))
hrow = sorted(set(hrow))
centre = sum(bufg_rows) / len(bufg_rows)


def rows_away(y):
    """Region rows between a pin's region and the BUFGs, as clock_tree_delay_at counts them."""
    rr = min(hrow, key=lambda r: abs(r - y))
    off = rr - centre
    return sum(1 for r in hrow if (r - centre > 0) == (off > 0) and abs(r - centre) < abs(off))


pins = {}
for line in open(os.path.join(out, "clock_pins.tsv")):
    p, site, cr, tile, row, col, ref = line.rstrip("\n").split("\t")
    pins[p] = (cr, int(row), int(col), ref.startswith("RAMB"))
cell_pin = {p.rsplit("/", 1)[0]: v for p, v in pins.items()}

K = ["FAST_MIN", "FAST_MAX", "SLOW_MIN", "SLOW_MAX"]
ff = []
hdr = None
for line in open(os.path.join(out, "clock_net_delays.tsv")):
    f = line.rstrip("\n").split("\t")
    if hdr is None:
        hdr = f
        continue
    d = dict(zip(hdr, f))
    cr, row, col, bram = pins[d["pin"]]
    if not bram:
        ff.append((rows_away(row), abs(col - spine), [int(d[k]) for k in K]))
print("%s: %d clock region rows (HROW rows %s), spine at column %d, BUFGs at row %.1f; %d flip-flop clock pins"
      % (die, len(hrow), hrow, spine, centre, len(ff)))
A = np.array([[1, r, c] for r, c, _ in ff], float)
rates = {}
for i, k in enumerate(K):
    y = np.array([v[i] for _, _, v in ff], float)
    c, *_ = np.linalg.lstsq(A, y, rcond=None)
    rms = float(np.sqrt(np.mean((A @ c - y) ** 2)))
    rates[k] = c
    print("  %-8s base %5.0f ps, %5.1f ps a region row, %5.1f ps per 10 columns (rms %.0f ps)"
          % (k, c[0], c[1], 10 * c[2], rms))


def paths(kind):
    rows = []
    hdr = None
    for line in open(os.path.join(out, kind + ".tsv")):
        f = line.rstrip("\n").split("\t")
        if hdr is None:
            hdr = f
            continue
        d = dict(zip(hdr, f))
        if not d["SKEW"] or not d["STARTPOINT_PIN"]:
            continue
        s = cell_pin.get(d["STARTPOINT_PIN"].rsplit("/", 1)[0])
        e = cell_pin.get(d["ENDPOINT_PIN"].rsplit("/", 1)[0])
        if s is None or e is None:
            continue
        typ = ("BRAM" if s[3] else "FF") + " -> " + ("BRAM" if e[3] else "FF")
        rows.append((typ, s[0] == e[0], 1000 * float(d["SKEW"]), 1000 * float(d["SLACK"])))
    return rows


print("\neffective skew (ps; + delays the capture clock): median [min, max], worst slack")
bram_pin = {}
for kind in ("hold_Fast", "hold_Slow", "setup_Fast", "setup_Slow"):
    st = collections.defaultdict(list)
    for typ, same, skew, slack in paths(kind):
        st[(typ, same)].append((skew, slack))
    print("  " + kind)
    for (typ, same), v in sorted(st.items()):
        sk = [x[0] for x in v]
        print("    %-13s %-22s n=%6d  %5.0f [%5.0f, %5.0f]  slack %6.0f"
              % (typ, "one region" if same else "between regions", len(v), statistics.median(sk), min(sk),
                 max(sk), min(x[1] for x in v)))
    if (("FF -> BRAM", True)) in st:
        bram_pin[kind] = statistics.median(x[0] for x in st[("FF -> BRAM", True)])

row, col10 = rates["SLOW_MAX"][1], 10 * rates["SLOW_MAX"][2]
bram = bram_pin.get("hold_Slow", 60)
print("\nclock_tree.cc (slow corner, as nextpnr's delays):")
print('        {"%s", %d, %d, %d, <flat_route_ps>, false},' % (die, round(row), round(col10), round(bram)))
print("<flat_route_ps>: the routed delay nextpnr gives a global clock sink on the die (any routed design's clock pin)")

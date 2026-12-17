#!/usr/bin/env python3
"""compare.py OUTDIR NEXTPNR_HOLD_DUMP [CORNER]

nextpnr's hold slack on each register-to-register arc (-o hold-dump, taken
with -o hold-region-margin=0) against Vivado's on the same path in one corner
(vivado.tcl's hold_<CORNER>.tsv; Fast by default), by kind of arc and by
whether its clock pins share a clock region.  Vivado's minus nextpnr's is what
nextpnr is too optimistic by where it is negative; the region margin is the
part of it between regions that is not there in one region.
"""
import collections
import os
import statistics
import sys

out, dump = sys.argv[1], sys.argv[2]
corner = sys.argv[3] if len(sys.argv) > 3 else "Fast"
kind = {}
for line in open(os.path.join(out, "cells.tsv")):
    f = line.split("\t")
    kind[f[0]] = f[1]
viv = {}
hdr = None
for line in open(os.path.join(out, "hold_%s.tsv" % corner)):
    f = line.rstrip("\n").split("\t")
    if hdr is None:
        hdr = f
        continue
    d = dict(zip(hdr, f))
    if d["SLACK"] and d["STARTPOINT_PIN"]:
        viv[(d["STARTPOINT_PIN"].rsplit("/", 1)[0], d["ENDPOINT_PIN"].rsplit("/", 1)[0])] = 1000 * float(d["SLACK"])
st = collections.defaultdict(list)
hdr = None
for line in open(dump):
    f = line.rstrip("\n").split("\t")
    if hdr is None:
        hdr = f
        continue
    d = dict(zip(hdr, f))
    src, dst = d["from"].rsplit("/", 1)[0], d["to"].rsplit("/", 1)[0]
    v = viv.get((src, dst))
    if v is None:
        continue
    typ = "%s -> %s" % (kind.get(src, "?"), kind.get(dst, "?"))
    st[(typ, d["crosses_regions"] == "1")].append((float(d["slack"]), v, d))
print("hold slack (ps), nextpnr against Vivado %s corner, per arc" % corner)
print("%-12s %-16s %6s  %9s %9s  %s" % ("arc", "clock pins", "n", "nextpnr", "Vivado", "Vivado - nextpnr: median [min, 5%, max]"))
for (typ, crosses), v in sorted(st.items()):
    dif = sorted(b - a for a, b, _ in v)
    print("%-12s %-16s %6d  %9.0f %9.0f  %+5.0f [%+5.0f, %+5.0f, %+5.0f]"
          % (typ, "between regions" if crosses else "one region", len(v), statistics.median(a for a, _, _ in v),
             statistics.median(b for _, b, _ in v), statistics.median(dif), dif[0], dif[len(dif) // 20], dif[-1]))

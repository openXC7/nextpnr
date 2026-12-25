#!/usr/bin/env python3
# ffroutethru.py <route.xml> <out>: the flip-flops Vivado uses as route-throughs, for nextpnr's -o ff-routethru-ref=.
# Vivado passes a signal through a main flip-flop held transparent (the slice in latch mode, CLKINV set, the clock pin
# left at its idle 0) when the position's output mux is taken: a 5LUT's O5 out through AQ beside an F7 on AMUX, or a
# carry's top sum out through DQ beside the carry-out on DMUX.  RapidWright shows such a bel as a cell of type
# <FF_ROUTETHRU>; the bel's input mux (<sitepip bel="AFFMUX" in="O5">) names what it passes.
# Writes "<site>/<bel>\t<mux input>" per route-through, e.g. "SLICE_X113Y190/AFF\tO5".
import re, sys

src, dst = sys.argv[1], sys.argv[2]
out = []
site, rts, muxes = None, [], {}
for line in open(src):
    if "<siteinst " in line:
        m = re.search(r'name="([^"]+)"', line)
        site, rts, muxes = (m.group(1) if m else None), [], {}
    elif site and 'ffroutethru="true"' in line:
        rts.append(re.search(r'bel="([^"]+)"', line).group(1))
    elif site and "<sitepip " in line:
        m = re.search(r'bel="([A-D]5?FFMUX)" in="([^"]+)"', line)
        if m:
            muxes[m.group(1)] = m.group(2)
    elif site and "</siteinst>" in line:
        for bel in rts:
            mux = muxes.get(bel[0] + ("5FFMUX" if bel[1] == "5" else "FFMUX"))
            if mux:
                out.append("%s/%s\t%s" % (site, bel, mux))
        site = None
with open(dst, "w") as f:
    f.write("".join(l + "\n" for l in out))
print("%d flip-flop route-throughs" % len(out))

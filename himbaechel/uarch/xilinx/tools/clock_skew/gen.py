#!/usr/bin/env python3
"""gen.py OUTDIR [--clocks N] [--every K]

A design that fills a part with flip-flops and block RAMs on N global clocks,
to measure the clock arrival Vivado gives every clock pin.  Reads sites.tcl's
OUTDIR/sites.txt and OUTDIR/clkpin.txt; writes

  OUTDIR/top.v        the netlist (unisim primitives only, for Vivado and Yosys)
  OUTDIR/place.tcl    place_cell for every slice cell, LOC for block RAMs and BUFGs
  OUTDIR/cells.tsv    cell, kind, clock, site, bel, tile ROW, tile COLUMN
  OUTDIR/top.xdc      the clock and its pin, for Vivado and nextpnr

  - each used slice: AFF and BFF fed straight from the previous flip-flop
    (through the AX/BX bypass), CFF/DFF and C5FF/D5FF through an inverter in
    the x6LUT/x5LUT; six flip-flops on one clock.  nextpnr does not take an
    x5FF beside a bypass-fed xFF (its router leaves the xFF's input mux
    unbound; xilinx_place.cc), so A5FF and B5FF stay empty
  - slice and RAMB36 sites take the clocks in turn by position
    ((row + column) % N), so each clock reaches every clock region and column
  - per clock the flip-flops form one chain, in column-snake order, so each
    flip-flop's D comes from a neighbour on the same clock
  - each RAMB36: DIADI[0] from the nearest flip-flop on its clock, DOADO[0]
    into the C5LUT of another nearby one
  - one clock pin, an IBUF, N BUFGs spread over the BUFGCTRL sites of both
    halves of the die

--every K uses one slice in K (by position): the large parts (an xc7vx485t has
75,900 slices) need not be filled to measure their rates.
"""
import argparse
import collections
import os

ap = argparse.ArgumentParser()
ap.add_argument("out")
ap.add_argument("--clocks", type=int, default=8)
ap.add_argument("--every", type=int, default=1)
a = ap.parse_args()
NCLK = a.clocks

slices, brams, bufgs = [], [], []
for line in open(os.path.join(a.out, "sites.txt")):
    typ, site, cr, tile, row, col = line.rstrip("\n").split("\t")
    row, col = int(row), int(col)
    xy = site.rsplit("_", 1)[1]
    sx, sy = int(xy[1:xy.index("Y")]), int(xy[xy.index("Y") + 1:])
    if typ in ("SLICEL", "SLICEM"):
        slices.append((site, row, col, sx, sy))
    elif typ == "RAMB36":
        brams.append((site, row, col))
    elif typ == "BUFGCTRL":
        bufgs.append((sy, site))
pin, iostd = open(os.path.join(a.out, "clkpin.txt")).read().split()
bufgs.sort()
step = len(bufgs) / NCLK
bufg_sites = [bufgs[int(i * step + step / 2)][1] for i in range(NCLK)]
if a.every > 1:
    slices = [s for s in slices if (s[3] + s[4]) % a.every == 0]


def clk_of(row, col):
    return (row + col) % NCLK


per_clk = collections.defaultdict(list)
for s in slices:
    per_clk[clk_of(s[1], s[2])].append(s)
for c in per_clk:  # column snake: up one column, down the next
    per_clk[c].sort(key=lambda s: (s[2], s[3], s[1] if s[2] % 2 == 0 else -s[1]))


def nearest(c, row, col, taken):
    """The slice on clock c nearest a block RAM tile (row, col), not yet taken."""
    best = min((abs(s[1] - row) + abs(s[2] - col), s[0]) for s in per_clk[c] if s[0] not in taken)
    return best[1]


bram_src, bram_dst, taken_src, taken_dst = {}, {}, set(), set()
for site, row, col in brams:
    c = clk_of(row, col)
    s1 = nearest(c, row, col, taken_src)
    taken_src.add(s1)
    bram_src.setdefault(s1, []).append(site)
    s2 = nearest(c, row, col, taken_dst | {s1})
    taken_dst.add(s2)
    bram_dst[s2] = site
bram_rc = {site: (row, col) for site, row, col in brams}

FFS = ["AFF", "BFF", "CFF", "C5FF", "DFF", "D5FF"]
DT = '(* DONT_TOUCH = "true" *)'
head, body, place, locs, cells = [], [], [], [], []
head.append("module top(input clk_in, input din, output [%d:0] dout);" % (NCLK - 1))
body.append("  wire clk_ibuf, din_ibuf;")
body.append("  %s IBUF ibuf_din (.I(din), .O(din_ibuf));" % DT)
body.append("  %s IBUF ibuf_clk (.I(clk_in), .O(clk_ibuf));" % DT)
for c in range(NCLK):
    body.append("  wire clk%d;" % c)
    body.append("  %s BUFG bufg%d (.I(clk_ibuf), .O(clk%d));" % (DT, c, c))
    locs.append("set_property LOC %s [get_cells bufg%d]" % (bufg_sites[c], c))
for site, _, _ in brams:
    head.append("  wire [31:0] ram_%s_dov;" % site)
for c in range(NCLK):
    prev = "din_ibuf"
    for site, row, col, sx, sy in per_clk[c]:
        for f in FFS:
            ff = "s_%s_%s" % (site, f)
            q = ff + "_q"
            body.append("  wire %s;" % q)
            d = prev
            if f[0] in "CD":
                lbel = f[0] + ("5LUT" if "5" in f else "6LUT")
                lut = "s_%s_%s" % (site, lbel)
                d = lut + "_o"
                body.append("  wire %s;" % d)
                if f == "C5FF" and site in bram_dst:
                    do = "ram_%s_dov[0]" % bram_dst[site]
                    body.append("  %s LUT2 #(.INIT(4'h6)) %s (.I0(%s), .I1(%s), .O(%s));" % (DT, lut, prev, do, d))
                else:
                    body.append("  %s LUT1 #(.INIT(2'h1)) %s (.I0(%s), .O(%s));" % (DT, lut, prev, d))
                place.append((lut, "%s/%s" % (site, lbel)))
                cells.append((lut, "LUT", c, site, lbel, row, col))
            body.append("  %s FDRE #(.INIT(1'b0)) %s (.C(clk%d), .CE(1'b1), .R(1'b0), .D(%s), .Q(%s));"
                        % (DT, ff, c, d, q))
            place.append((ff, "%s/%s" % (site, f)))
            cells.append((ff, "FF", c, site, f, row, col))
            prev = q
        for bs in bram_src.get(site, []):
            rn = "ram_" + bs
            body.append("  %s RAMB36E1 #(.READ_WIDTH_A(1), .WRITE_WIDTH_A(1), .READ_WIDTH_B(1), .WRITE_WIDTH_B(1), "
                        ".DOA_REG(0), .DOB_REG(0)) %s (" % (DT, rn))
            body.append("    .CLKARDCLK(clk%d), .CLKBWRCLK(clk%d), .ENARDEN(1'b1), .ENBWREN(1'b0), .REGCEAREGCE(1'b0), "
                        ".REGCEB(1'b0), .RSTRAMARSTRAM(1'b0), .RSTRAMB(1'b0), .RSTREGARSTREG(1'b0), .RSTREGB(1'b0), "
                        ".ADDRARDADDR(16'h0), .ADDRBWRADDR(16'h0), .WEA(4'hf), .WEBWE(8'h0), "
                        ".DIADI({31'h0, s_%s_AFF_q}), .DIBDI(32'h0), .DIPADIP(4'h0), .DIPBDIP(4'h0), "
                        ".CASCADEINA(1'b0), .CASCADEINB(1'b0), .INJECTDBITERR(1'b0), .INJECTSBITERR(1'b0), "
                        ".DOADO(%s_dov));" % (c, c, site, rn))
            locs.append("set_property LOC %s [get_cells %s]" % (bs, rn))
            cells.append((rn, "BRAM", c, bs, "RAMB36E1", *bram_rc[bs]))
    body.append("  %s OBUF obuf_dout%d (.I(%s), .O(dout[%d]));" % (DT, c, prev, c))
body.append("endmodule")
open(os.path.join(a.out, "top.v"), "w").write("\n".join(head + body) + "\n")
with open(os.path.join(a.out, "place.tcl"), "w") as f:
    f.write("\n".join(locs) + "\n")
    for i in range(0, len(place), 2000):
        f.write("place_cell {%s}\n" % " ".join("%s %s" % p for p in place[i:i + 2000]))
with open(os.path.join(a.out, "cells.tsv"), "w") as f:
    for r in cells:
        f.write("\t".join(map(str, r)) + "\n")
with open(os.path.join(a.out, "top.xdc"), "w") as f:
    f.write("create_clock -period 10 [get_ports clk_in]\n")
    f.write("set_property PACKAGE_PIN %s [get_ports clk_in]\n" % pin)
    iopins = open(os.path.join(a.out, "iopins.txt")).read().split()
    for port, p in zip(["din"] + ["dout[%d]" % c for c in range(NCLK)], iopins):
        f.write("set_property PACKAGE_PIN %s [get_ports {%s}]\n" % (p, port))
    for port in ["clk_in", "din"] + ["dout[%d]" % c for c in range(NCLK)]:  # nextpnr takes no wildcard here
        f.write("set_property IOSTANDARD %s [get_ports {%s}]\n" % (iostd, port))
print("gen.py: %d clocks at %s; %d slices, %d flip-flops, %d block RAMs; clock pin %s"
      % (NCLK, " ".join(bufg_sites), len(slices), sum(1 for r in cells if r[1] == "FF"), len(brams), pin))

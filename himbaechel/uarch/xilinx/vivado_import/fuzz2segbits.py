#!/usr/bin/env python3
"""Turn the differential fuzz (fuzz.tcl, diffsteps.sh, bitdiff.py) into prjxray segbits lines.

    fuzz2segbits.py <bitdiff report> [<net>=<mux>:<ck_in> ...] > new_segbits.txt

Each <net>=<mux>:<ck_in> names a clock the fuzz moved through the CK_INs: the HCLK_CMT_MUX_CLK_<mux> it enters
by and the CK_IN of its route as Vivado made it (from routes.txt), e.g.
    u_eth/i_phy/k7_1000basex_rxoutclk=5:0 u_eth/i_phy/k7_1000basex_txoutclk=7:1

The report has, per step, "== step <k> <net>", "   pips: <what>" and lines "   -|+ <tile>:<frame>_<bit> ...".
- "<net>\\tno IMUX_DELAY<n>": the net's TXDATA input moved from the GTX interface's delay leg to its direct leg.
  The one bit cleared, in the frames of the INT_R tile the GTX_INT_INTERFACE tile of the same name shares, is
  GTX_INT_INTERFACE.GTXE2_INT_INTERFACE_IMUX_OUT<n>.GTXE2_INT_INTERFACE_IMUX_DELAY<n>.
- "<net>\\tCK_IN<i>": the clock moved to HCLK_CMT_CK_IN<i>. The bits set in the HCLK_CMT_L tile are
  HCLK_CMT_L.HCLK_CMT_CK_IN<i>.HCLK_CMT_MUX_CLK_<m> (m from MUX_CLK below); the bits cleared at the first such
  step are the net's original CK_IN pip, as Vivado routed it.
Every pip must come out with the same bits each time it is seen, or the script stops.
A pip through an HCLK_CMT_MUX_CLK also needs that input's enable bit (in virtex7 29_181 for MUX_CLK_5, 29_182 for
MUX_CLK_7), which stays set while the clock enters by the same MUX_CLK, so the differential cannot see it: take it
from the database's own entries for that MUX_CLK.
"""
import re
import sys
from collections import defaultdict

# net -> (the HCLK_CMT_MUX_CLK it enters by, its CK_IN in Vivado's own route), from the command line
MUX_CLK = {}


def main():
    for a in sys.argv[2:]:
        net, _, mc = a.rpartition("=")
        mux, _, ck = mc.partition(":")
        MUX_CLK[net] = (int(mux), int(ck))
    steps = []
    for line in open(sys.argv[1]):
        if line.startswith("== step "):
            head = line[len("== step "):].rstrip("\n").split("\t")
            k, net = head[0].split(" ", 1)
            steps.append({"net": net, "what": head[1] if len(head) > 1 else "", "bits": []})
        elif line.startswith("   pips: "):
            steps[-1]["what"] = line[len("   pips: "):].strip()
        elif line.startswith("   - ") or line.startswith("   + "):
            steps[-1]["bits"].append((line[3], line[5:].split()))
    seen = defaultdict(set)  # feature -> {frozenset of bits}

    def tile_bits(bits, sign, prefix):
        out = set()
        for s, places in bits:
            if s != sign:
                continue
            for p in places:
                tile, _, fb = p.partition(":")
                if tile.startswith(prefix):
                    fr, b = fb.split("_")
                    out.add(f"{int(fr):02d}_{int(b):02d}")
        return frozenset(out)

    first_ck = {}
    for st in steps:
        m = re.match(r"no IMUX_DELAY(\d+)$", st["what"])
        if m:
            n = m.group(1)
            bits = tile_bits(st["bits"], "-", "INT_R_")
            seen[f"GTX_INT_INTERFACE.GTXE2_INT_INTERFACE_IMUX_OUT{n}.GTXE2_INT_INTERFACE_IMUX_DELAY{n}"].add(bits)
            continue
        m = re.match(r"CK_IN(\d+)$", st["what"])
        if m:
            mux, orig = MUX_CLK[st["net"]]
            i = int(m.group(1))
            seen[f"HCLK_CMT_L.HCLK_CMT_CK_IN{i}.HCLK_CMT_MUX_CLK_{mux}"].add(tile_bits(st["bits"], "+", "HCLK_CMT_L_"))
            if st["net"] not in first_ck:
                first_ck[st["net"]] = True
                seen[f"HCLK_CMT_L.HCLK_CMT_CK_IN{orig}.HCLK_CMT_MUX_CLK_{mux}"].add(
                    tile_bits(st["bits"], "-", "HCLK_CMT_L_"))
    bad = False
    for feat in sorted(seen):
        if len(seen[feat]) != 1 or not next(iter(seen[feat])):
            print(f"# inconsistent or empty: {feat} {sorted(map(sorted, seen[feat]))}", file=sys.stderr)
            bad = True
            continue
        print(feat, " ".join(sorted(next(iter(seen[feat])))))
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()

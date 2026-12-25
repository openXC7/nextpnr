#!/usr/bin/env python3
# mkpre.py <match.py output> <netlist.json> <out>: the list for -o preplaced= as the 2026-11-24 exercise settled it
# (c100_v3.preplaced): cells in SLICE, RAMB36 and DSP48 sites, and the global clock buffers, MMCMs and PLLs on Vivado's
# sites (nextpnr names their bels after the cell type: BUFGCTRL_X0Y3/BUFG becomes BUFGCTRL_X0Y3/BUFGCTRL); the I/O
# and the I/O logic stay with nextpnr's packer and the XDC, which give them the same sites; each CARRY4 also under
# the name nextpnr's packer gives the CARRY4 it rebuilds from that
# cell; and only where Vivado's bel is of the kind the netlist cell needs (Vivado's opt_design turns some MUXF7 into LUTs
# under the same name).
import sys,re,json,collections
j=json.load(open(sys.argv[2])); cells=max(j["modules"].values(),key=lambda m:len(m["cells"]))["cells"]
def ok(t,b):
    if t in ("RAM128X1D","RAM256X1D") and b in ("F7AMUX","F7BMUX","F8MUX"): return True  # its decode muxes
    if t.startswith("LUT") or t.startswith("SRL") or t.startswith("RAM") and not t.startswith("RAMB"): return b.endswith("LUT")
    if t in("FDRE","FDCE","FDSE","FDPE"): return b.endswith("FF")
    if t=="MUXF7": return b in("F7AMUX","F7BMUX")
    if t=="MUXF8": return b=="F8MUX"
    if t=="CARRY4": return b=="CARRY4"
    if t.startswith("RAMB"): return b.startswith("RAMB")
    if t.startswith("DSP"): return b.startswith("DSP")
    if t in CLOCK_BEL: return b == CLOCK_BEL[t][0]
    return False
# Vivado's bel name and nextpnr's for each clocking type
CLOCK_BEL = {"BUFG": ("BUFG", "BUFGCTRL"), "BUFGCTRL": ("BUFGCTRL", "BUFGCTRL"), "BUFGCE": ("BUFG", "BUFGCTRL"),
             "MMCME2_ADV": ("MMCME2_ADV", "MMCME2_ADV"), "MMCME2_BASE": ("MMCME2_ADV", "MMCME2_ADV"),
             "PLLE2_ADV": ("PLLE2_ADV", "PLLE2_ADV"), "PLLE2_BASE": ("PLLE2_ADV", "PLLE2_ADV")}
n=0; bad=collections.Counter(); kept=collections.Counter()
with open(sys.argv[3],"w") as o:
    for l in open(sys.argv[1]):
        c,b=l.rstrip("\n").split("\t")
        t=cells[c if c in cells else c.rsplit("/",1)[0]]["type"] if (c in cells or c.rsplit("/",1)[0] in cells) else None
        # a plain flip-flop in the I/O logic (IOB=TRUE, here or on the port): the packer puts it in the pad's site
        if t in ("FDRE","FDCE","FDSE","FDPE") and re.match(r"(OLOGIC_X\d+Y\d+/OUTFF|ILOGIC_X\d+Y\d+/IFF)$",b):
            o.write(l); n+=1; kept[t+" in I/O logic"]+=1; continue
        # an OSERDES that drives only its byte group's tristate (TBYTEOUT): no pad gives the packer its site
        if t=="OSERDESE2" and b.endswith("/OSERDESE2") and not any(cells[c]["connections"].get(p) for p in ("OQ","OFB","TQ")):
            o.write(l); n+=1; kept[t+" (TBYTEOUT only)"]+=1; continue
        if not re.match(r"(SLICE|RAMB36|RAMB18|DSP48|BUFGCTRL|MMCME2_ADV|PLLE2_ADV)_X",b): bad["site "+b.split("_X")[0]]+=1; continue
        if not ok(t,b.split("/")[1]): bad[t+" on "+re.sub("^[A-D]","",b.split("/")[1])]+=1; continue
        if t in CLOCK_BEL:
            l=f"{c}\t{b.split('/')[0]}/{CLOCK_BEL[t][1]}\n"
        o.write(l); n+=1; kept[t]+=1
        if b.endswith("/CARRY4"): o.write(f"{c}$split$muxcy0$PACKED_CARRY4$\t{b}\n")
print(n,"cells kept",kept.most_common()); print("dropped",bad.most_common())
print("netlist cells",len(cells),collections.Counter(c["type"] for c in cells.values()).most_common(12))

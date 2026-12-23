#!/usr/bin/env python3
# constbits.py <in.json> <out.json>: System-Verilog-suite writes the constants as the undriven nets $PACKER_GND_NET and
# $PACKER_VCC_NET; nextpnr's packer creates nets of those names itself, so they become the yosys JSON's "0" and "1" bits.
# Top-level ports that reach no cell are left out, and the IBUFs on GT reference-clock pads.
import json,sys
j=json.load(open(sys.argv[1]))
for m in j["modules"].values():
    nn=m.get("netnames",{}); cmap={}
    for name,val in (("$PACKER_GND_NET","0"),("$PACKER_VCC_NET","1")):
        if name in nn:
            for b in nn.pop(name)["bits"]: cmap[b]=val
    # a top-level port that reaches no cell (an input Vivado optimised away, with its buffer): nextpnr wants an IO
    # buffer on every port, so the port is left out
    used=set(b for c in m["cells"].values() for bits in c["connections"].values() for b in bits)
    for pn in [pn for pn,p in m.get("ports",{}).items() if not any(b in used for b in p["bits"] if isinstance(b,int))]:
        print("unconnected port left out:",pn); del m["ports"][pn]
    # Vivado's IBUF on a GT reference-clock pad (it sits in the IPAD site): in a yosys netlist IBUFDS_GTE2 takes the
    # port itself, and nextpnr's packer would look for an IOB for the IBUF, so the IBUF is left out
    loads={}
    for n,c in m["cells"].items():
        for pn,bits in c["connections"].items():
            if c.get("port_directions",{}).get(pn)=="input":
                for b in bits: loads.setdefault(b,[]).append((n,pn))
    for n in [n for n,c in m["cells"].items() if c["type"]=="IBUF"]:
        c=m["cells"][n]; o=c["connections"]["O"][0]; i=c["connections"]["I"][0]
        ls=loads.get(o,[])
        if ls and all(m["cells"][ln]["type"]=="IBUFDS_GTE2" and lp in ("I","IB") for ln,lp in ls):
            for ln,lp in ls: m["cells"][ln]["connections"][lp]=[i]
            del m["cells"][n]; print("GT reference-clock pad IBUF left out:",n)
    if not cmap: continue
    fix=lambda bits:[cmap.get(b,b) if isinstance(b,int) else b for b in bits]
    for c in m["cells"].values():
        c["connections"]={p:fix(b) for p,b in c["connections"].items()}
    for p in m.get("ports",{}).values(): p["bits"]=fix(p["bits"])
    for n in nn.values(): n["bits"]=fix(n["bits"])
    print("constant bits",cmap)
json.dump(j,open(sys.argv[2],"w"))

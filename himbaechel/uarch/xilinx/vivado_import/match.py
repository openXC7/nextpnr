#!/usr/bin/env python3
# match.py <opendcp.xml> <netlist.json> <out.preplaced> [<netlist.edf>]: Vivado's placement of each cell the netlist
# also has, as "<cell>\t<site>/<bel>" lines for nextpnr's -o preplaced=
# <netlist.edf>, the EDIF Vivado read, names some registers differently from the JSON (the mapper's EDIF renames a
# slice of a wide register to "<name>_reg[<n>]" with its own numbering); with it, such a register is matched to the
# JSON register that drives the same loads, before any guess from the name.
import json,collections,re,sys
xml,net,out=sys.argv[1:4]
edf=sys.argv[4] if len(sys.argv)>4 else None
j=json.load(open(net)); m=max(j["modules"].values(),key=lambda m:len(m["cells"])); cells=m["cells"]
# the mapper's names for some registers: a one-bit register "<name>_0" (Vivado "<name>_reg"), and a slice of a
# wider one "<name>_<w>_b<offset in binary>__<w>__<i>" (Vivado "<name>_reg[<offset + i>]")
alias={}
for c in cells:
    mm=re.match(r"(.*)_\d+_b([01]+)__\d+__(\d+)$",c)
    if mm: alias.setdefault(f"{mm.group(1)}_reg[{int(mm.group(2),2)+int(mm.group(3))}]",c)
# registers by the loads their output drives, in the JSON and in the EDIF; a Vivado name whose register drives the
# same loads as exactly one JSON register is that register
sigalias={}
if edf:
    users=collections.defaultdict(list)
    for n,c in cells.items():
        for pn,bits in c["connections"].items():
            if c.get("port_directions",{}).get(pn)=="input":
                for b in bits: users[b].append((n,pn))
    jsig=collections.defaultdict(list)
    for n,c in cells.items():
        if c["type"].startswith("FD") and c["connections"].get("Q"):
            q=c["connections"]["Q"][0]
            if not isinstance(q,str) and users[q]: jsig[tuple(sorted(users[q]))].append(n)
    disp={}; ftype={}; nets=[]; curnet=None; last=None
    for ln in open(edf):
        mi=re.search(r'\(instance \(rename (\S+) "([^"]+)"\)',ln) or re.search(r'\(instance ([^\s()]+)',ln)
        if mi:
            last=mi.group(1); disp[last]=mi.group(2) if mi.lastindex==2 else last; continue
        mt=re.search(r'\(cellRef (\w+)',ln)
        if mt and last and last not in ftype: ftype[last]=mt.group(1); continue
        if "(net " in ln:
            curnet=[]; nets.append(curnet); continue
        mp=re.search(r'\(portRef (\S+?) \(instanceRef (\S+?)\)\)',ln)
        if mp and curnet is not None: curnet.append((mp.group(2),mp.group(1)))
    vname_sig=collections.defaultdict(list)
    for net_ in nets:
        qs=[i for i,pn in net_ if pn=="Q" and ftype.get(i,"").startswith("FD")]
        for q in qs:
            loads=tuple(sorted((disp.get(i,i),pn) for i,pn in net_ if not (i==q and pn=="Q") and pn not in("Q","O","O5","O6")))
            if loads: vname_sig[disp.get(q,q)].append(loads)
    amb=set()
    for vn,sigs in vname_sig.items():
        js=jsig.get(sigs[0],[])
        if len(sigs)==1 and len(js)==1:
            if vn in sigalias and sigalias[vn]!=js[0]: amb.add(vn)
            sigalias[vn]=js[0]
    for vn in amb: del sigalias[vn]
    print("registers matched by their loads:",len(sigalias))
# the same name with every run of "_" made one: System-Verilog-suite joins some levels with "_", not "__"
def squash(n): return re.sub(r"_+","_",re.sub(r"[^A-Za-z0-9_]","_",n))
sq=collections.defaultdict(list)
for c in cells: sq[squash(c)].append(c)
sq={k:v[0] for k,v in sq.items() if len(v)==1}
def cands(n):
    # the name as it is (a netlist written after phys_opt has its _comp/_rewire cells), then without phys_opt's
    # suffix (one from before it: phys_opt changed the LUT's inputs, its place still stands)
    yield from cands1(n)
    m=re.sub(r"_(rewire|comp)(_\d+)?$","",n)
    if m!=n: yield from cands1(m)
def cands1(n):
    p=n.split("/"); base=p[-1]
    # System-Verilog-suite's flattening of Vivado's EDIF: each level its EDIF identifier, levels joined by "__"
    yield "__".join(re.sub(r"[^A-Za-z0-9_]","_",x) for x in p)
    yield n; yield base
    if base in sigalias: yield sigalias[base]
    flat="_".join(p)
    yield flat
    f2=re.sub(r"_reg\[(\d+)\]$",r"_\1",flat); yield f2
    yield re.sub(r"_reg$","",flat)
    yield re.sub(r"_reg$","_0",flat)
    if flat in alias: yield alias[flat]
    yield re.sub(r"\[(\d+)\]$",r"_\1",flat)
    if squash(n) in sq: yield sq[squash(n)]
    if len(p)>1 and p[-1] in("DP","SP"):
        yield p[-2]; yield "_".join(p[:-1])
hit=collections.Counter(); miss=collections.Counter(); ex=collections.defaultdict(list); site=None; done={}
rt=open(out.rsplit(".",1)[0]+".routethru","w")
# each LUT's pins as Vivado assigned them: "<cell>\t<site>/<bel>\t<logical>:<physical> ..." (for -o lut-pins)
lp=open(out.rsplit(".",1)[0]+".lutpins","w"); cur=None
# each carry stage's DI source as Vivado's site mux (ACY0..DCY0) has it: "<carry4>\t<stage>\tX" (the bypass pin) or
# "\tO5" (the 5LUT), for -o carry-di-ref=
cd_out=open(out.rsplit(".",1)[0]+".carrydi","w"); site_carry=None
xf=open(xml)
def rt_next(_): return next(xf)
with open(out,"w") as o:
    for ln in xf:
        t=ln.strip()
        if cur is not None:
            if t.startswith("<pin "):
                pa=dict(re.findall(r'(\w+)="([^"]*)"',t)); cur[1].append(f"{pa['log']}:{pa['bel']}"); continue
            if t.startswith("</cell>"):
                if cur[1]: lp.write(cur[0]+"\t"+" ".join(cur[1])+"\n")
                cur=None; continue
        if t.startswith("<siteinst "): site=re.search(r'site="([^"]*)"',t).group(1); site_carry=None
        elif t.startswith("<sitepip ") and site_carry:
            sp=dict(re.findall(r'(\w+)="([^"]*)"',t))
            mc=re.fullmatch(r"([A-D])CY0",sp.get("bel",""))
            if mc: cd_out.write(f"{site_carry}\t{'ABCD'.index(mc.group(1))}\t{'O5' if sp['in']=='O5' else 'X'}\n")
        elif t.startswith("<cell "):
            a=dict(re.findall(r'(\w+)="([^"]*)"',t))
            if "routethru" in a:
                # a flip-flop, a carry input or a MUXF7 input fed through a LUT (Vivado's route-through):
                # "<cell>\t<pin>\t<site>/<bel>\t<lut pin>" (the pin D, the carry's S[k] / DI[k], or the F7's I0 / I1,
                # whose LUT is then in another slice)
                if (a["type"].startswith("FD") or a["type"] in ("CARRY4","MUXF7")) and a["bel"].endswith("LUT"):
                    pm=re.search(r'<pin bel="(A\d)" log="([^"]+)"/>', rt_next(ln))
                    for c in cands(a["name"]):
                        if c in cells:
                            if pm: rt.write(f"{c}\t{pm.group(2)}\t{site}/{a['bel']}\t{pm.group(1)}\n")
                            break
                continue
            if a["type"].startswith("&lt;"): continue
            # a whole-slice LUTRAM's parts (RAM32M: .../RAMA, .../RAMA_D1, ...; RAM64M: .../RAMA ...): nextpnr's
            # packer names them "<macro>/DPR<i>_<j>" (j 0 the 5LUT, 1 the 6LUT) and "<macro>/DPR<i>"
            mw=re.fullmatch(r"(.*)/RAM([A-D])(_D1)?",a["name"])
            if mw and a["type"].startswith(("RAMD","RAMS")):
                for c in cands(mw.group(1)):
                    if c in cells and cells[c]["type"] in ("RAM32M","RAM64M"):
                        i="ABCD".index(mw.group(2))
                        if cells[c]["type"]=="RAM64M": part=f"{c}/DPR{i}"
                        else: part=f"{c}/DPR{i}_{0 if a['bel'].endswith('5LUT') else 1}"
                        hit[a["type"]]+=1
                        if part not in done:
                            done[part]=1; done[c]=1; o.write(f"{part}\t{site}/{a['bel']}\n")
                        break
                else:
                    miss[a["type"]]+=1
                continue
            # a RAM128X1D's parts (.../SP.LOW, SP.HIGH, DP.LOW, DP.HIGH, and the F7.SP and F7.DP muxes): nextpnr's
            # packer lays them out as Vivado does (D, C, B, A; F7B, F7A) under "<macro>/ADDR0", "/ADDR1", "/DPR0",
            # "/DPR1" and "<macro>/ADDR0$intcell$SPO_muxf_0_0", "...DPO_muxf_0_0"
            m128=re.fullmatch(r"(.*)/(SP\.LOW|SP\.HIGH|DP\.LOW|DP\.HIGH|F7\.SP|F7\.DP)",a["name"])
            if m128 and a["type"] in ("RAMD64E","MUXF7"):
                part_name={"SP.LOW":"ADDR0","SP.HIGH":"ADDR1","DP.LOW":"DPR0","DP.HIGH":"DPR1",
                           "F7.SP":"ADDR0$intcell$SPO_muxf_0_0","F7.DP":"ADDR0$intcell$DPO_muxf_0_0"}[m128.group(2)]
                for c in cands(m128.group(1)):
                    if c in cells and cells[c]["type"]=="RAM128X1D":
                        hit[a["type"]]+=1; part=f"{c}/{part_name}"
                        if part not in done:
                            done[part]=1; done[c]=1; o.write(f"{part}\t{site}/{a['bel']}\n")
                        break
                else:
                    miss[a["type"]]+=1
                continue
            # a LUTRAM macro's halves (RAMD64E .../DP, .../SP; a single-port RAM32X1S or RAM64X1S is RAMS32 or
            # RAMS64E .../SP): nextpnr's packer names them "<macro>/DP", "<macro>/SP"
            if a["type"].startswith(("RAMD","RAMS")) and a["name"].rsplit("/",1)[-1] in ("DP","SP"):
                half=a["name"].rsplit("/",1)[-1]
                for c in cands(a["name"].rsplit("/",1)[0]):
                    if c in cells:
                        hit[a["type"]]+=1
                        if half=="SP" and c not in done:
                            # the macro itself at its SP LUT, for the packer's grouping by reference site; and the
                            # address LUT the packer makes of the first macro of a slice, which holds that SP
                            done[c]=1; o.write(f"{c}\t{site}/{a['bel']}\n{c}/ADDR\t{site}/{a['bel']}\n")
                        if c+"/"+half not in done:
                            done[c+"/"+half]=1; o.write(f"{c}/{half}\t{site}/{a['bel']}\n")
                        break
                else:
                    miss[a["type"]]+=1
                continue
            for c in cands(a["name"]):
                if c in cells:
                    hit[a["type"]]+=1
                    if c not in done:
                        done[c]=1; o.write(f"{c}\t{site}/{a['bel']}\n")
                    if a["type"]=="CARRY4": site_carry=c
                    if re.fullmatch(r"LUT[1-6]",a["type"]) and a["bel"].endswith("LUT"):
                        cur=(f"{c}\t{site}/{a['bel']}",[])
                    break
            else:
                miss[a["type"]]+=1
                if len(ex[a["type"]])<3: ex[a["type"]].append(a["name"])
rt.close(); lp.close(); cd_out.close()
print("matched",sum(hit.values()),hit.most_common()); print("vivado-only",sum(miss.values()),miss.most_common())
left=collections.Counter(c["type"] for n,c in cells.items() if n not in done)
print("netlist cells without a Vivado place",sum(left.values()),left.most_common())
import random
random.seed(1)
for t,_ in left.most_common(8):
    pool=[n for n,c in cells.items() if n not in done and c["type"]==t]; print(t,random.sample(pool,min(4,len(pool))))

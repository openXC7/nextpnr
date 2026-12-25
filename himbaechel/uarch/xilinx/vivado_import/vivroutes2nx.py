#!/usr/bin/env python3
"""vivroutes2nx.py: a Vivado route (dcp2routes output) in nextpnr-himbaechel xilinx pip names, for -o vivado-routes.

    vivroutes2nx.py <route.routes> <tilegrid.json> <out.vroutes>

dcp2routes writes one line per pip, '<net> <TILE>/<src>-><TILE>/<dst>'; nextpnr-himbaechel names a pip
'X<grid_x>Y<grid_y>/<dst>/<src>' with the same tile-local wire names. The output has one line per net,
'<vivado net>\\t<pip>;<pip>;...'. Net names are kept only for messages: Vivado's EDIF renames most nets,
so nextpnr finds each net by what the route connects, not by name.
"""
import json, sys, collections
src, tgf, out = sys.argv[1:4]
tg = json.load(open(tgf))
xy = {k: 'X%dY%d' % (v['grid_x'], v['grid_y']) for k, v in tg.items()}
nets = collections.OrderedDict(); bad = collections.Counter()
for l in open(src):
    if l.startswith('#'): continue
    net, p = l.rstrip('\n').rsplit(' ', 1)
    s, d = p.split('->')
    ts, ws = s.split('/', 1); td, wd = d.split('/', 1)
    if ts != td or ts not in xy:
        bad[ts if ts not in xy else 'cross-tile'] += 1; continue
    nets.setdefault(net, []).append('%s/%s/%s' % (xy[ts], wd, ws))
with open(out, 'w') as f:
    for n, ps in nets.items():
        f.write(n + '\t' + ';'.join(ps) + '\n')
print('%d nets, %d pips; not converted: %s' % (len(nets), sum(map(len, nets.values())), dict(bad) or 'none'))

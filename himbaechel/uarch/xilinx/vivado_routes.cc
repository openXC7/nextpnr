/*
 *  nextpnr -- Next Generation Place and Route
 *
 *  -o vivado-routes=<file>: a Vivado route of the same placement, bound before routing.
 *
 *  Permission to use, copy, modify, and/or distribute this software for any
 *  purpose with or without fee is hereby granted, provided that the above
 *  copyright notice and this permission notice appear in all copies.
 *
 *  THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 *  WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 *  MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 *  ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 *  WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 *  ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 *  OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include <boost/algorithm/string.hpp>
#include <fstream>
#include <map>
#include <queue>

#include "log.h"
#include "nextpnr.h"
#include "util.h"

#define HIMBAECHEL_CONSTIDS "uarch/xilinx/constids.inc"
#include "himbaechel_constids.h"

#include "xilinx.h"

NEXTPNR_NAMESPACE_BEGIN

// The file (vivroutes2nx.py from dcp2routes) has one line per Vivado net, "<name>\t<pip>;<pip>;...", the pips in
// nextpnr's names. Vivado's interconnect pips run from a site pin's tile wire to a site pin's tile wire; nextpnr
// also routes inside the site (site pins, LUT input permutation, route-throughs). So for each line:
//
//  - the net is found by connectivity, since Vivado's EDIF renames most nets: the cell output a short walk uphill
//    through site wires from the route's root reaches, with the sinks the leaves reach as the tie-break;
//  - every pip is bound (locked) when its wire is free;
//  - each sink of the net is joined to the bound tree by a short uphill search from its bel pin, through free
//    wires: the site pin, the LUT permutation pip of the physical pin Vivado used, a route-through;
//  - what does not lead to a sink is let go, and the router routes whatever is left.
//
// The placement has to be Vivado's (-o preplaced), or the routes lead nowhere.
// -o lut-pins=<file> (match.py's .lutpins): "<cell>\t<site>/<bel>\t<logical>:<physical> ...", each LUT's inputs on
// the physical pins Vivado gave them. The chipdb has no permutation pip into or out of A6, and Vivado puts any input
// on A6 (its fastest pin), so a Vivado route can only be followed with the LUT's own pins renamed: the port becomes
// the physical pin and X_ORIG_PORT names the logical input, as fixup_routing does after a permuted route.
void XilinxImpl::apply_lut_pins()
{
    const ArchArgs &args = ctx->args;
    if (!args.options.count("lut-pins"))
        return;
    std::string path = args.options.at("lut-pins").as<std::string>();
    std::ifstream in(path);
    if (!in)
        log_error("cannot read lut-pins file '%s'\n", path.c_str());
    const IdString ports[6] = {id_A1, id_A2, id_A3, id_A4, id_A5, id_A6};
    int changed = 0, same = 0, missing = 0, mismatch = 0, on5 = 0;
    std::string line;
    while (std::getline(in, line)) {
        std::vector<std::string> f;
        boost::split(f, line, boost::is_any_of("\t"));
        if (f.size() < 3)
            continue;
        auto it = ctx->cells.find(ctx->id(f[0]));
        if (it == ctx->cells.end()) {
            missing++;
            continue;
        }
        CellInfo *ci = it->second.get();
        // logical input -> net, as the cell has it now
        dict<std::string, NetInfo *> lognet;
        for (IdString p : ports) {
            NetInfo *n = ci->getPort(p);
            if (n == nullptr)
                continue;
            std::string orig = str_or_default(ci->attrs, ctx->idf("X_ORIG_PORT_%s", p.c_str(ctx)), "");
            std::vector<std::string> logs;
            boost::split(logs, orig, boost::is_any_of(" "));
            for (auto &l : logs)
                if (!l.empty())
                    lognet[l] = n;
        }
        // physical pin -> logical inputs, as Vivado has it
        std::map<int, std::vector<std::string>> phys;
        bool ok = true;
        pool<std::string> covered;
        std::vector<std::string> pairs;
        boost::split(pairs, f[2], boost::is_any_of(" "));
        for (auto &pr : pairs) {
            auto c = pr.find(':');
            if (c == std::string::npos)
                continue;
            std::string lg = pr.substr(0, c), ph = pr.substr(c + 1);
            if (ph.size() != 2 || ph[0] != 'A' || ph[1] < '1' || ph[1] > '6')
                continue; // the output
            if (!lognet.count(lg))
                continue; // an input the cell leaves unconnected (a constant)
            phys[ph[1] - '1'].push_back(lg);
            covered.insert(lg);
        }
        for (auto &ln : lognet)
            ok &= covered.count(ln.first) > 0;
        for (auto &ph : phys)
            for (auto &lg : ph.second)
                ok &= lognet.at(lg) == lognet.at(ph.second.front()); // one pin carries one net
        // a LUT nextpnr has on a 5LUT bel has no A6 (Vivado had it on a 6LUT, or a 5LUT/6LUT pair differs)
        const bool on_5lut = ci->bel != BelId() && boost::ends_with(ctx->getBelName(ci->bel)[1].str(ctx), "5LUT");
        if (on_5lut && phys.count(5)) {
            on5++;
            continue;
        }
        if (!ok || phys.empty()) {
            mismatch++;
            continue;
        }
        bool identity = true;
        for (auto &ph : phys) {
            std::string orig = str_or_default(ci->attrs, ctx->idf("X_ORIG_PORT_%s", ports[ph.first].c_str(ctx)), "");
            identity &= ci->getPort(ports[ph.first]) == lognet.at(ph.second.front()) && orig == boost::join(ph.second, " ");
        }
        if (identity) {
            same++;
            continue;
        }
        for (IdString p : ports) {
            if (ci->ports.count(p))
                ci->disconnectPort(p);
            ci->attrs.erase(ctx->idf("X_ORIG_PORT_%s", p.c_str(ctx)));
        }
        for (auto &ph : phys) {
            IdString p = ports[ph.first];
            if (!ci->ports.count(p))
                ci->addInput(p);
            // a pin the LUT did not have before (assignArchInfo gave the others their 1:1 bel pin)
            if (!ci->cell_bel_pins.count(p))
                ci->cell_bel_pins[p].push_back(p);
            ci->connectPort(p, lognet.at(ph.second.front()));
            ci->attrs[ctx->idf("X_ORIG_PORT_%s", p.c_str(ctx))] = boost::join(ph.second, " ");
        }
        changed++;
    }
    log_info("LUT pins: %d LUTs given Vivado's pin assignment, %d had it already, %d not in this design, %d whose "
             "inputs did not agree (left as they were), %d on a 5LUT where Vivado used A6 (left as they were).\n",
             changed, same, missing, mismatch, on5);
}

void XilinxImpl::apply_vivado_routes()
{
    const ArchArgs &args = ctx->args;
    if (!args.options.count("vivado-routes"))
        return;
    apply_lut_pins();
    std::string path = args.options.at("vivado-routes").as<std::string>();
    std::ifstream in(path);
    if (!in)
        log_error("cannot read vivado-routes file '%s'\n", path.c_str());
    // locked: Vivado's route as it is (for timing it); strong (the default): the router's starting point, which
    // it may rip up where a net it still has to route needs a wire
    const std::string str_opt =
            args.options.count("vivado-routes-strength") ? args.options.at("vivado-routes-strength").as<std::string>()
                                                          : "strong";
    if (str_opt != "strong" && str_opt != "locked")
        log_error("-o vivado-routes-strength is strong or locked, not '%s'\n", str_opt.c_str());
    const PlaceStrength strength = str_opt == "locked" ? STRENGTH_LOCKED : STRENGTH_STRONG;
    if (strength == STRENGTH_STRONG)
        ctx->settings[ctx->id("router2/releaseStrong")] = Property(1);

    dict<WireId, bool> site_wire_cache;
    auto is_site_wire = [&](WireId w) {
        auto f = site_wire_cache.find(w);
        if (f != site_wire_cache.end())
            return f->second;
        IdStringList n = ctx->getWireName(w);
        // "SITEWIRE/<site>/<wire>", or a tile wire of a site, "<tile>/SLICE_X1Y0.AQ"
        bool s = n.size() > 0 &&
                 (n[0] == ctx->id("SITEWIRE") || n[n.size() - 1].str(ctx).find('.') != std::string::npos);
        site_wire_cache[w] = s;
        return s;
    };
    // the nets a cell pin on this wire drives (out) or loads (in)
    auto nets_on_wire = [&](WireId w, PortType dir, std::vector<NetInfo *> &out) {
        for (BelPin bp : ctx->getWireBelPins(w)) {
            if (ctx->getBelPinType(bp.bel, bp.pin) != dir)
                continue;
            CellInfo *ci = ctx->getBoundBelCell(bp.bel);
            if (ci == nullptr)
                continue;
            for (auto &port : ci->ports) {
                if (port.second.type != dir || port.second.net == nullptr)
                    continue;
                for (IdString bpin : ctx->getBelPinsForCellPin(ci, port.first))
                    if (bpin == bp.pin) {
                        out.push_back(port.second.net);
                        break;
                    }
            }
        }
    };
    // cell pins a few site wires up (drivers) or down (loads) from a site pin's tile wire
    auto site_walk = [&](WireId start, bool uphill, std::vector<NetInfo *> &out) {
        std::vector<WireId> frontier{start}, next;
        pool<WireId> seen{start};
        for (int depth = 0; depth < 8 && !frontier.empty(); depth++) {
            next.clear();
            for (WireId w : frontier) {
                nets_on_wire(w, uphill ? PORT_OUT : PORT_IN, out);
                auto visit = [&](WireId u) {
                    if (u == WireId() || !is_site_wire(u) || seen.count(u))
                        return;
                    seen.insert(u);
                    next.push_back(u);
                };
                if (uphill)
                    for (PipId p : ctx->getPipsUphill(w))
                        visit(ctx->getPipSrcWire(p));
                else
                    for (PipId p : ctx->getPipsDownhill(w))
                        visit(ctx->getPipDstWire(p));
            }
            std::swap(frontier, next);
        }
    };

    int lines = 0, nets_bound = 0, no_net = 0, ambiguous_resolved = 0, claimed_twice = 0, already_routed = 0,
        constant = 0;
    long pips_total = 0, pips_unresolved = 0, pips_collided = 0, pips_bound = 0, sinks_total = 0, sinks_vivado = 0,
         sinks_bridged = 0, sinks_failed = 0, pruned = 0, bridge_pips = 0, roots_bridged = 0, roots_failed = 0;
    std::ofstream why;
    if (args.options.count("vivado-routes-why"))
        why.open(args.options.at("vivado-routes-why").as<std::string>());
    pool<IdString> claimed;
    struct Imported
    {
        NetInfo *ni;
        WireId src;
        pool<WireId> srcs, dsts;
    };
    std::vector<Imported> imported;
    std::string line;
    while (std::getline(in, line)) {
        auto tab = line.find('\t');
        if (tab == std::string::npos)
            continue;
        lines++;
        std::string vname = line.substr(0, tab);
        std::vector<std::string> strs;
        boost::split(strs, line.substr(tab + 1), boost::is_any_of(";"));
        std::vector<PipId> pips;
        pool<WireId> srcs, dsts;
        for (auto &s : strs) {
            if (s.empty())
                continue;
            pips_total++;
            PipId p = ctx->getPipByNameStr(s);
            if (p == PipId()) {
                pips_unresolved++;
                continue;
            }
            pips.push_back(p);
            srcs.insert(ctx->getPipSrcWire(p));
            dsts.insert(ctx->getPipDstWire(p));
        }
        if (pips.empty())
            continue;
        if (vname.rfind("GLOBAL_LOGIC", 0) == 0) {
            constant++;
            continue;
        }
        // which net: the driver above the root(s), the loads below the leaves as tie-break
        std::vector<NetInfo *> drivers, loads;
        for (WireId w : srcs)
            if (!dsts.count(w))
                site_walk(w, true, drivers);
        std::sort(drivers.begin(), drivers.end());
        drivers.erase(std::unique(drivers.begin(), drivers.end()), drivers.end());
        // the leaves' loads must agree with the driver: a site pin several cells can drive (O6, O5, a wide mux,
        // the carry) gives more than one, and a cell Vivado put on the other LUT of a pair gives the wrong one
        for (WireId w : dsts)
            if (!srcs.count(w))
                site_walk(w, false, loads);
        std::map<NetInfo *, int> votes;
        for (NetInfo *n : loads)
            votes[n]++;
        NetInfo *ni = nullptr;
        int best = 0;
        for (NetInfo *d : drivers) {
            int v = votes.count(d) ? votes.at(d) : 0;
            if (v > best || (ni == nullptr && loads.empty())) {
                best = v;
                ni = d;
            }
        }
        if (drivers.size() > 1 && ni != nullptr)
            ambiguous_resolved++;
        if (drivers.empty() && !votes.empty()) {
            for (auto &v : votes)
                if (v.second > best) {
                    best = v.second;
                    ni = v.first;
                }
            if (ni != nullptr)
                ambiguous_resolved++;
        }
        if (ni == nullptr && why) {
            why << vname << "\troots";
            for (WireId w : srcs)
                if (!dsts.count(w))
                    why << " " << ctx->nameOfWire(w);
            why << "\tdrivers";
            for (NetInfo *d : drivers)
                why << " " << ctx->nameOf(d) << ":" << (votes.count(d) ? votes.at(d) : 0);
            why << "\tloads";
            int shown = 0;
            for (auto &v : votes)
                if (shown++ < 6)
                    why << " " << ctx->nameOf(v.first) << ":" << v.second;
            why << "\n";
        }
        if (ni == nullptr) {
            if (no_net < 10)
                log_info("Vivado routes: no net found for '%s' (%zu drivers)\n", vname.c_str(), drivers.size());
            no_net++;
            continue;
        }
        if (ni->constant_value != IdString() || ni->driver.cell == nullptr) {
            constant++;
            continue;
        }
        if (claimed.count(ni->name)) {
            if (claimed_twice < 10)
                log_info("Vivado routes: '%s' found net '%s' again\n", vname.c_str(), ctx->nameOf(ni));
            claimed_twice++;
            continue;
        }
        claimed.insert(ni->name);
        if (!ni->wires.empty()) {
            already_routed++; // a clock route_clocks did: kept
            continue;
        }
        WireId src = ctx->getNetinfoSourceWire(ni);
        if (src == WireId() || ctx->getBoundWireNet(src) != nullptr) {
            no_net++;
            continue;
        }
        ctx->bindWire(src, ni, strength);
        for (PipId p : pips) {
            WireId dst = ctx->getPipDstWire(p);
            NetInfo *b = ctx->getBoundWireNet(dst);
            if (b == ni)
                continue;
            if (b != nullptr || !ctx->checkPipAvailForNet(p, ni)) {
                pips_collided++;
                continue;
            }
            ctx->bindPip(p, ni, strength);
            pips_bound++;
        }
        imported.push_back(Imported{ni, src, std::move(srcs), std::move(dsts)});
    }
    // Every net's own pips are bound before any gap is bridged, so a bridge never takes a wire another net's
    // Vivado route needs.
    for (auto &im : imported) {
        NetInfo *ni = im.ni;
        WireId src = im.src;
        const pool<WireId> &srcs = im.srcs, &dsts = im.dsts;
        // join each sink to the tree
        pool<WireId> rooted{src};
        auto walk_to_root = [&](WireId w, WireId &gap) {
            std::vector<WireId> path;
            gap = w;
            for (int guard = 0; guard < 100000; guard++) {
                if (rooted.count(w)) {
                    for (WireId x : path)
                        rooted.insert(x);
                    return true;
                }
                auto f = ni->wires.find(w);
                if (f == ni->wires.end() || f->second.pip == PipId()) {
                    gap = w;
                    return false;
                }
                path.push_back(w);
                w = ctx->getPipSrcWire(f->second.pip);
            }
            return false;
        };
        // join an unbound wire (or one bound to another net: no) to the rooted tree by a short uphill search
        auto bridge = [&](WireId gap, bool site_only) -> bool {
            // gap: unbound (or a fragment's top, bound with no pip, never the source): search uphill from it
            NetInfo *gb = ctx->getBoundWireNet(gap);
            if (gb != nullptr && gb != ni) {
                return false;
            }
            dict<WireId, PipId> came; // wire -> the pip from it down towards the gap
            std::queue<WireId> q;
            q.push(gap);
            came[gap] = PipId();
            WireId hit;
            int explored = 0;
            while (!q.empty() && explored < 4000) {
                WireId w = q.front();
                q.pop();
                explored++;
                for (PipId p : ctx->getPipsUphill(w)) {
                    WireId u = ctx->getPipSrcWire(p);
                    if (u == WireId() || came.count(u))
                        continue;
                    if (site_only && ctx->getBoundWireNet(u) != ni && !is_site_wire(u))
                        continue;
                    if (!ctx->checkPipAvailForNet(p, ni))
                        continue;
                    NetInfo *ub = ctx->getBoundWireNet(u);
                    if (ub == ni) {
                        WireId g2;
                        if (walk_to_root(u, g2)) {
                            came[u] = p;
                            hit = u;
                            break;
                        }
                        continue;
                    }
                    if (ub != nullptr)
                        continue;
                    came[u] = p;
                    q.push(u);
                }
                if (hit != WireId())
                    break;
            }
            if (hit == WireId()) {
                return false;
            }
            // bind from the tree down to the gap
            if (gb == ni && ni->wires.at(gap).pip == PipId())
                ctx->unbindWire(gap); // a fragment top bound bare: re-bound through its pip below
            for (WireId w = hit; w != gap;) {
                PipId p = came.at(w);
                WireId d = ctx->getPipDstWire(p);
                ctx->bindPip(p, ni, strength);
                bridge_pips++;
                w = d;
            }
            return true;
        };
        // each root of Vivado's tree (the site pin a route leaves from) to the source, through the site
        for (WireId r : srcs)
            if (!dsts.count(r) && !rooted.count(r)) {
                NetInfo *rb = ctx->getBoundWireNet(r);
                if (rb == nullptr && bridge(r, true))
                    roots_bridged++;
                else if (rb == nullptr || rb != ni)
                    roots_failed++;
            }
        for (auto &usr : ni->users) {
            for (int i = 0; i < ctx->getNetinfoSinkWireCount(ni, usr); i++) {
                WireId sink = ctx->getNetinfoSinkWire(ni, usr, i);
                if (sink == WireId())
                    continue;
                sinks_total++;
                WireId gap;
                if (walk_to_root(sink, gap)) {
                    sinks_vivado++;
                    continue;
                }
                // a sink's own site first (site pin, LUT permutation, route-through), then anywhere: the gap a pip
                // this chipdb lacks left
                if (!bridge(gap, true) && !bridge(gap, false)) {
                    sinks_failed++;
                    continue;
                }
                WireId g3;
                if (walk_to_root(sink, g3))
                    sinks_bridged++;
                else
                    sinks_failed++;
            }
        }
        // let go of what leads to no sink
        pool<WireId> keep;
        for (auto &usr : ni->users)
            for (int i = 0; i < ctx->getNetinfoSinkWireCount(ni, usr); i++) {
                WireId cur = ctx->getNetinfoSinkWire(ni, usr, i);
                WireId g;
                if (cur == WireId() || !walk_to_root(cur, g))
                    continue;
                while (cur != WireId() && ni->wires.count(cur) && !keep.count(cur)) {
                    keep.insert(cur);
                    PipId p = ni->wires.at(cur).pip;
                    if (p == PipId())
                        break;
                    cur = ctx->getPipSrcWire(p);
                }
            }
        std::vector<WireId> drop;
        for (auto &w : ni->wires)
            if (!keep.count(w.first))
                drop.push_back(w.first);
        for (WireId w : drop) {
            PipId p = ni->wires.at(w).pip;
            if (p != PipId())
                ctx->unbindPip(p);
            else
                ctx->unbindWire(w);
        }
        pruned += drop.size();
        nets_bound++;
    }
    // NPNR_VR_DBG=<net>: that net's sinks after the import, and who holds what lies uphill of each
    if (const char *dbg = getenv("NPNR_VR_DBG")) {
        auto it = ctx->nets.find(ctx->id(dbg));
        if (it != ctx->nets.end()) {
            NetInfo *ni = it->second.get();
            log_info("VR_DBG net %s: %zu wires, source %s, claimed %d\n", dbg, ni->wires.size(),
                     ctx->nameOfWire(ctx->getNetinfoSourceWire(ni)), int(claimed.count(ni->name)));
            {
                std::vector<std::pair<WireId, int>> st{{ctx->getNetinfoSourceWire(ni), 0}};
                pool<WireId> seen;
                while (!st.empty()) {
                    auto [w, d] = st.back();
                    st.pop_back();
                    if (d >= 5)
                        continue;
                    for (PipId p : ctx->getPipsDownhill(w)) {
                        WireId u = ctx->getPipDstWire(p);
                        NetInfo *pb = ctx->getBoundPipNet(p), *ub = ctx->getBoundWireNet(u);
                        log_info("VR_DBG src %*s%s -> %s pip:%s avail:%d wire:%s\n", 2 * d, "", ctx->nameOfWire(w),
                                 ctx->nameOfWire(u), pb ? ctx->nameOf(pb) : "-", int(ctx->checkPipAvailForNet(p, ni)),
                                 ub ? ctx->nameOf(ub) : "-");
                        if (!seen.count(u) && is_site_wire(u)) {
                            seen.insert(u);
                            st.push_back({u, d + 1});
                        }
                    }
                }
            }
            for (auto &usr : ni->users)
                for (int i = 0; i < ctx->getNetinfoSinkWireCount(ni, usr); i++) {
                    WireId sink = ctx->getNetinfoSinkWire(ni, usr, i);
                    log_info("VR_DBG  sink %s.%s %s bound %s\n", ctx->nameOf(usr.cell), usr.port.c_str(ctx),
                             ctx->nameOfWire(sink), ctx->getBoundWireNet(sink) ? ctx->nameOf(ctx->getBoundWireNet(sink)) : "-");
                    std::vector<std::pair<WireId, int>> st{{sink, 0}};
                    pool<WireId> seen{sink};
                    while (!st.empty()) {
                        auto [w, d] = st.back();
                        st.pop_back();
                        if (d >= 4)
                            continue;
                        for (PipId p : ctx->getPipsUphill(w)) {
                            WireId u = ctx->getPipSrcWire(p);
                            NetInfo *pb = ctx->getBoundPipNet(p), *ub = ctx->getBoundWireNet(u);
                            log_info("VR_DBG  %*s%s <- %s pip:%s avail:%d wire:%s\n", 2 * d, "", ctx->nameOfWire(w),
                                     ctx->nameOfWire(u), pb ? ctx->nameOf(pb) : "-", int(ctx->checkPipAvailForNet(p, ni)),
                                     ub ? ctx->nameOf(ub) : "-");
                            if (!seen.count(u) && ub != ni) {
                                seen.insert(u);
                                st.push_back({u, d + 1});
                            }
                        }
                    }
                }
        }
    }
    log_info("Vivado routes: %d lines, %d nets bound (%d found through their loads), %d with no net found, %d found "
             "twice, %d already routed (clocks), %d constant.\n",
             lines, nets_bound, ambiguous_resolved, no_net, claimed_twice, already_routed, constant);
    log_info("Vivado routes: pips %ld, %ld bound, %ld not in this chipdb, %ld collided; %ld bridging pips, %ld pruned "
             "wires.\n",
             pips_total, pips_bound, pips_unresolved, pips_collided, bridge_pips, pruned);
    log_info("Vivado routes: route roots %ld joined to their source, %ld not.\n", roots_bridged, roots_failed);
    log_info("Vivado routes: sinks %ld: %ld on Vivado's route, %ld joined by a short search, %ld left to the "
             "router.\n",
             sinks_total, sinks_vivado, sinks_bridged, sinks_failed);
}

NEXTPNR_NAMESPACE_END

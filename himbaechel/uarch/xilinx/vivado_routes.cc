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

#include "extra_data.h"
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
        vivado_pinned_luts.insert(ci->name);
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

// After apply_lut_pins, the LUTs it did not pin (the packer's flip-flop passes and carry feed-throughs, a netlist
// LUT whose pins did not agree) are fitted around those it did, so a Vivado route reaches each on the pin it used:
// each input on the pin its partner in the position has the same net on, else on the reference's pin
// (X_LUT_PIN_REF, -o lut-routethru-ref), else on a pin the partner leaves free. A fractured pair keeps A6 high.
void XilinxImpl::fit_packer_lut_pins()
{
    const IdString ports[6] = {id_A1, id_A2, id_A3, id_A4, id_A5, id_A6};
    NetInfo *vcc = ctx->nets.at(ctx->id("$PACKER_VCC_NET")).get();
    int refitted = 0, on_ref_pin = 0, a6_tied = 0, no_room = 0;
    for (auto &ts : tile_status) {
        if (!ts.lts)
            continue;
        for (int z = 0; z < 8; z++) {
            CellInfo *lut5 = ts.lts->cells[z << 4 | BEL_5LUT];
            CellInfo *lut6 = ts.lts->cells[z << 4 | BEL_6LUT];
            if (lut5 == nullptr && lut6 == nullptr)
                continue;
            for (CellInfo *ci : {lut6, lut5}) {
                if (ci == nullptr || vivado_pinned_luts.count(ci->name) || ci->attrs.count(id_X_LUT_AS_DRAM) ||
                    ci->attrs.count(id_X_LUT_AS_SRL))
                    continue;
                CellInfo *partner = ci == lut6 ? lut5 : lut6;
                const bool on_5lut = ci == lut5;
                const int npins = (on_5lut || partner != nullptr) ? 5 : 6; // A6 is the pair's, held high
                // the partner's pins
                std::vector<NetInfo *> taken(6, nullptr);
                if (partner != nullptr)
                    for (int k = 0; k < 6; k++)
                        taken[k] = partner->getPort(ports[k]);
                // this LUT's inputs: net -> its logical names
                std::vector<std::pair<NetInfo *, std::string>> ins;
                for (int k = 0; k < 6; k++) {
                    NetInfo *n = ci->getPort(ports[k]);
                    if (n == nullptr || (k == 5 && n == vcc && partner != nullptr))
                        continue;
                    ins.emplace_back(n, str_or_default(ci->attrs, ctx->idf("X_ORIG_PORT_%s", ports[k].c_str(ctx)), ""));
                }
                // an input with no logical name cannot be moved: the FASM writer would have no way to permute
                // the INIT for it
                bool unnamed = false;
                for (auto &in : ins)
                    unnamed |= in.second.empty();
                if (unnamed) {
                    no_room++;
                    continue;
                }
                std::vector<int> pin_of(ins.size(), -1);
                std::vector<bool> used(6, false);
                for (int k = 0; k < 6; k++)
                    used[k] = taken[k] != nullptr;
                // a net the partner has: its pin
                for (size_t j = 0; j < ins.size(); j++)
                    for (int k = 0; k < npins; k++)
                        if (taken[k] == ins[j].first) {
                            pin_of[j] = k;
                            break;
                        }
                // the reference's pin
                auto fr = ci->attrs.find(ctx->id("X_LUT_PIN_REF"));
                if (fr != ci->attrs.end() && ins.size() == 1 && pin_of[0] < 0) {
                    int k = fr->second.as_string()[1] - '1';
                    if (k >= 0 && k < npins && !used[k]) {
                        pin_of[0] = k;
                        on_ref_pin++;
                    }
                }
                for (size_t j = 0; j < ins.size(); j++)
                    if (pin_of[j] >= 0)
                        used[pin_of[j]] = true;
                bool room = true;
                for (size_t j = 0; j < ins.size(); j++) {
                    if (pin_of[j] >= 0)
                        continue;
                    for (int k = 0; k < npins && pin_of[j] < 0; k++)
                        if (!used[k]) {
                            pin_of[j] = k;
                            used[k] = true;
                        }
                    room &= pin_of[j] >= 0;
                }
                if (!room) {
                    no_room++;
                    continue;
                }
                for (int k = 0; k < 6; k++) {
                    if (ci->ports.count(ports[k]))
                        ci->disconnectPort(ports[k]);
                    ci->attrs.erase(ctx->idf("X_ORIG_PORT_%s", ports[k].c_str(ctx)));
                }
                for (size_t j = 0; j < ins.size(); j++) {
                    IdString p = ports[pin_of[j]];
                    if (!ci->ports.count(p))
                        ci->addInput(p);
                    if (!ci->cell_bel_pins.count(p))
                        ci->cell_bel_pins[p].push_back(p);
                    ci->connectPort(p, ins[j].first);
                    IdString ok = ctx->idf("X_ORIG_PORT_%s", p.c_str(ctx));
                    std::string orig = str_or_default(ci->attrs, ok, "");
                    ci->attrs[ok] = orig.empty() ? ins[j].second : orig + " " + ins[j].second;
                }
                refitted++;
            }
            // a fractured pair: A6 of the 6LUT high (apply_lut_pins drops a tie the cell had no logical input for)
            if (lut5 != nullptr && lut6 != nullptr && !lut6->attrs.count(id_X_LUT_AS_DRAM) &&
                !lut6->attrs.count(id_X_LUT_AS_SRL) && lut6->getPort(id_A6) == nullptr) {
                if (!lut6->ports.count(id_A6))
                    lut6->addInput(id_A6);
                if (!lut6->cell_bel_pins.count(id_A6))
                    lut6->cell_bel_pins[id_A6].push_back(id_A6);
                lut6->connectPort(id_A6, vcc);
                a6_tied++;
            }
        }
    }
    log_info("LUT pins: %d LUTs fitted around Vivado's pins (%d on the reference's route-through pin), %d with no "
             "room left or an input with no logical name (as they were); A6 tied high in %d fractured pairs.\n",
             refitted, on_ref_pin, no_room, a6_tied);
}

void XilinxImpl::apply_vivado_routes()
{
    const ArchArgs &args = ctx->args;
    if (!args.options.count("vivado-routes"))
        return;
    apply_lut_pins();
    fit_packer_lut_pins();
    // A flip-flop's constant CE (VCC) or SR (GND) needs no route: Vivado takes it from the slice's CEUSEDMUX /
    // SRUSEDMUX constant leg (CEUSEDVCC, SRUSEDGND) and may give both INT control wires (CTRL0/1) to other nets'
    // SR and CE, so a VCC route into the pin would find no wire. The FASM writer already programs a constant CE
    // or SR as the unused mux (CEUSEDMUX / SRUSEDMUX off), as it does an unconnected one.
    int ce_freed = 0, sr_freed = 0;
    const IdString vcc_net = ctx->id("$PACKER_VCC_NET"), gnd_net = ctx->id("$PACKER_GND_NET");
    for (auto &cell : ctx->cells) {
        CellInfo *ci = cell.second.get();
        if (ci->type != id_SLICE_FFX)
            continue;
        NetInfo *ce = ci->getPort(id_CE), *sr = ci->getPort(id_SR);
        if (ce != nullptr && ce->name == vcc_net) {
            ci->disconnectPort(id_CE);
            ce_freed++;
        }
        if (sr != nullptr && sr->name == gnd_net) {
            ci->disconnectPort(id_SR);
            sr_freed++;
        }
    }
    log_info("Vivado routes: %d flip-flops' constant CE and %d constant SR left to the slice's constant legs.\n",
             ce_freed, sr_freed);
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

    int constants_imported = 0;
    int lines = 0, nets_bound = 0, no_net = 0, ambiguous_resolved = 0, claimed_twice = 0, already_routed = 0,
        constant = 0;
    long pips_total = 0, pips_unresolved = 0, pips_collided = 0, pips_bound = 0, sinks_total = 0, sinks_vivado = 0,
         sinks_bridged = 0, sinks_failed = 0, pruned = 0, bridge_pips = 0, roots_bridged = 0, roots_failed = 0;
    std::ofstream why;
    if (args.options.count("vivado-routes-why"))
        why.open(args.options.at("vivado-routes-why").as<std::string>());
    pool<IdString> claimed;
    pool<IdString> nets_incomplete; // a sink Vivado's route did not reach
    // each sink wire's net, so a bridge never runs through another net's sink
    dict<WireId, NetInfo *> sink_of;
    for (auto &net : ctx->nets) {
        NetInfo *n = net.second.get();
        for (auto &usr : n->users)
            for (int i = 0; i < ctx->getNetinfoSinkWireCount(n, usr); i++)
                sink_of[ctx->getNetinfoSinkWire(n, usr, i)] = n;
    }
    struct Imported
    {
        NetInfo *ni;
        WireId src;
        pool<WireId> srcs, dsts;
    };
    std::vector<Imported> imported;
    // The clocks route_clocks routed: Vivado routes them too, on wires its other nets may need, so their routes
    // give way to Vivado's. A net Vivado has no route for gets its own back after the import.
    std::vector<std::pair<NetInfo *, std::vector<std::pair<WireId, PipId>>>> prerouted;
    for (auto &net : ctx->nets) {
        NetInfo *ni = net.second.get();
        if (ni->wires.empty())
            continue;
        std::vector<std::pair<WireId, PipId>> ws;
        for (auto &w : ni->wires)
            ws.emplace_back(w.first, w.second.pip);
        prerouted.emplace_back(ni, std::move(ws));
        ctx->ripupNet(ni->name);
    }
    // Two passes: a route whose root pin has one driver first, then those with several (an O5 and an O6 behind
    // one output mux), so these choose among the nets the first pass left unclaimed
    std::vector<std::string> all_lines;
    for (std::string l; std::getline(in, l);)
        all_lines.push_back(std::move(l));
    std::vector<size_t> deferred;
    std::vector<size_t> order(all_lines.size());
    for (size_t i = 0; i < order.size(); i++)
        order[i] = i;
    for (int vpass = 0; vpass < 2; vpass++)
    for (size_t li : (vpass == 0 ? order : deferred)) {
        const std::string &line = all_lines[li];
        auto tab = line.find('\t');
        if (tab == std::string::npos)
            continue;
        if (vpass == 0)
            lines++;
        std::string vname = line.substr(0, tab);
        std::vector<std::string> strs;
        boost::split(strs, line.substr(tab + 1), boost::is_any_of(";"));
        std::vector<PipId> pips;
        pool<WireId> srcs, dsts;
        for (auto &s : strs) {
            if (s.empty())
                continue;
            if (vpass == 0)
                pips_total++;
            PipId p = ctx->getPipByNameStr(s);
            if (p == PipId()) {
                if (vpass == 1)
                    continue;
                pips_unresolved++;
                if (why.is_open())
                    why << "nopip\t" << vname << "\t" << s << "\n";
                continue;
            }
            pips.push_back(p);
            srcs.insert(ctx->getPipSrcWire(p));
            dsts.insert(ctx->getPipDstWire(p));
        }
        if (pips.empty())
            continue;
        // Vivado's constants (GLOBAL_LOGIC0/1): nextpnr's GND and VCC nets, whose source is the one constant node
        // every tile's GND_WIRE / VCC_WIRE is part of, so each of Vivado's roots there joins it
        NetInfo *ni = nullptr;
        std::vector<NetInfo *> drivers, loads;
        const bool vivado_constant = vname.rfind("GLOBAL_LOGIC", 0) == 0;
        if (vivado_constant) {
            auto fc = ctx->nets.find(ctx->id(vname == "GLOBAL_LOGIC0" ? "$PACKER_GND_NET" : "$PACKER_VCC_NET"));
            if (fc == ctx->nets.end()) {
                constant++;
                continue;
            }
            ni = fc->second.get();
            constants_imported++;
        } else {
            // which net: the driver above the root(s), the loads below the leaves as tie-break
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
            // a load on the output of a one-input LUT of the packer (a carry input's feed-through, a flip-flop's pass) is
            // a load of that LUT's input net: in Vivado the signal went through the LUT as a route-through
            auto through_packer_lut = [&](NetInfo *n) {
                for (int hop = 0; hop < 2 && n != nullptr && n->driver.cell != nullptr; hop++) {
                    CellInfo *dc = n->driver.cell;
                    const std::string dn = dc->name.str(ctx);
                    const bool packer_pass = dc->type == id_SLICE_LUTX &&
                                             (dn.find("$LUT$") != std::string::npos || dn.find("$o5pass") != std::string::npos);
                    if (!packer_pass)
                        break;
                    NetInfo *in = nullptr;
                    int inputs = 0;
                    for (IdString p : {id_A1, id_A2, id_A3, id_A4, id_A5, id_A6})
                        if (NetInfo *x = dc->getPort(p); x != nullptr && x->name != ctx->id("$PACKER_VCC_NET")) {
                            in = x;
                            inputs++;
                        }
                    if (inputs != 1)
                        break;
                    n = in;
                }
                return n;
            };
            std::map<NetInfo *, int> votes;
            for (NetInfo *n : loads)
                votes[through_packer_lut(n)]++;
            ni = nullptr;
            int best = 0;
            // a net whose own route is already in counts behind every unclaimed driver of the same pin (an O5 and
            // an O6 behind one output mux share their drivers, and the first route claims one of them): the usual
            // choice among the unclaimed drivers first, then among all
            for (int pass = 0; pass < 2 && ni == nullptr; pass++) {
                best = 0;
                for (NetInfo *d : drivers) {
                    if (pass == 0 && claimed.count(d->name))
                        continue;
                    int v = votes.count(d) ? votes.at(d) : 0;
                    if (v > best || (ni == nullptr && loads.empty())) {
                        best = v;
                        ni = d;
                    }
                }
            }
            if (vpass == 0 && drivers.size() > 1) {
                deferred.push_back(li);
                continue;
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
        }
        if (!vivado_constant && (ni->constant_value != IdString() || ni->driver.cell == nullptr)) {
            constant++;
            continue;
        }
        if (claimed.count(ni->name)) {
            if (why.is_open()) {
                why << "twice\t" << vname << "\t" << ni->name.str(ctx) << "\tdrivers";
                for (NetInfo *d : drivers)
                    why << " " << ctx->nameOf(d) << "(" << (d->driver.cell ? ctx->nameOf(d->driver.cell) : "-")
                        << ")";
                why << "\tloads";
                for (NetInfo *l : loads)
                    why << " " << ctx->nameOf(l);
                why << "\n";
            }
            if (claimed_twice < 10)
                log_info("Vivado routes: '%s' found net '%s' again\n", vname.c_str(), ctx->nameOf(ni));
            claimed_twice++;
            continue;
        }
        claimed.insert(ni->name);
        if (!ni->wires.empty()) {
            already_routed++; // (none: route_clocks' routes were released above)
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
            // an import-only pip (PIP_CFG_IMPORT_ONLY: the block RAM address cascade, a clock-network entry) is
            // refused to the router, not to Vivado's own route
            const auto &pd = chip_pip_info(ctx->chip_info, p);
            const bool import_only =
                    pd.flags == PIP_TILE_ROUTING &&
                    (uint32_t(reinterpret_cast<const XlnxPipExtraDataPOD *>(pd.extra_data.get())->pip_config) &
                     PIP_CFG_IMPORT_ONLY);
            if (b != nullptr || (!import_only && !ctx->checkPipAvailForNet(p, ni))) {
                pips_collided++;
                if (why.is_open())
                    why << "collide\t" << vname << "\t" << ctx->nameOfPip(p) << "\t"
                        << (b != nullptr ? b->name.str(ctx) : std::string("unavailable")) << "\n";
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
        // a constant net's every wire of its constant value is a source (router2 ends a constant route at the
        // first it reaches): Vivado's roots at each tile's GND_WIRE / VCC_WIRE are rooted as they stand
        const IdString cv = ni->constant_value;
        auto is_const_source = [&](WireId w) { return cv != IdString() && ctx->getWireConstantValue(w) == cv; };
        if (cv != IdString())
            for (WireId r : srcs)
                if (!dsts.count(r) && is_const_source(r)) {
                    NetInfo *rb = ctx->getBoundWireNet(r);
                    if (rb == nullptr)
                        ctx->bindWire(r, ni, strength);
                    if (rb == nullptr || rb == ni)
                        rooted.insert(r);
                }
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
                    // (a tile's own constant wire is a source for a constant net, a LUT tie-off's)
                    if (site_only && ctx->getBoundWireNet(u) != ni && !is_site_wire(u) && !is_const_source(u))
                        continue;
                    if (!ctx->checkPipAvailForNet(p, ni))
                        continue;
                    NetInfo *ub = ctx->getBoundWireNet(u);
                    // never through another net's sink wire (a DI1 mux output a LUTRAM in the next position
                    // reads, say): that net could then not be routed at all
                    auto so = sink_of.find(u);
                    if (so != sink_of.end() && so->second != ni)
                        continue;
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
                    if (is_const_source(u)) {
                        ctx->bindWire(u, ni, strength);
                        rooted.insert(u);
                        came[u] = p;
                        hit = u;
                        break;
                    }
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
                else if (rb == nullptr || rb != ni) {
                    roots_failed++;
                    if (why.is_open())
                        why << "noroot\t" << ni->name.str(ctx) << "\t" << ctx->nameOfWire(r) << "\t"
                            << (rb == nullptr ? std::string("no site path to the source")
                                              : "wire held by " + rb->name.str(ctx))
                            << "\n";
                }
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
                auto note_sink = [&](const char *why_not, WireId at) {
                    nets_incomplete.insert(ni->name);
                    if (why.is_open()) {
                        NetInfo *held = at != WireId() ? ctx->getBoundWireNet(at) : nullptr;
                        why << "nosink\t" << ni->name.str(ctx) << "\t" << usr.cell->name.str(ctx) << "."
                            << usr.port.str(ctx) << "\t" << ctx->nameOfWire(sink) << "\t" << why_not << "\t"
                            << (at != WireId() ? ctx->nameOfWire(at) : std::string("-")) << "\t"
                            << (held ? held->name.str(ctx) : std::string("-")) << "\n";
                    }
                };
                if (!bridge(gap, true) && !bridge(gap, false)) {
                    sinks_failed++;
                    note_sink("no bridge from the gap", gap);
                    continue;
                }
                WireId g3;
                if (walk_to_root(sink, g3))
                    sinks_bridged++;
                else {
                    sinks_failed++;
                    note_sink("bridged, still no root", g3);
                }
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
    int clocks_replaced = 0, clocks_restored = 0, clocks_lost = 0;
    for (auto &pr : prerouted) {
        NetInfo *ni = pr.first;
        if (claimed.count(ni->name) && !nets_incomplete.count(ni->name)) {
            clocks_replaced++;
            continue;
        }
        // Vivado's route stops short of a sink (a pip prjxray has no bits for, say): the clock router's own
        // complete route rather than the general router's, when its wires are still free
        std::vector<std::pair<WireId, PipId>> mine;
        for (auto &w : ni->wires)
            mine.emplace_back(w.first, w.second.pip);
        if (!mine.empty())
            ctx->ripupNet(ni->name);
        bool free = true;
        for (auto &w : pr.second)
            free &= ctx->getBoundWireNet(w.first) == nullptr && (w.second == PipId() || ctx->checkPipAvail(w.second));
        if (!free) {
            // Vivado's partial route back, the router to finish it
            for (auto &w : mine)
                if (w.second == PipId())
                    ctx->bindWire(w.first, ni, STRENGTH_STRONG);
            for (auto &w : mine)
                if (w.second != PipId())
                    ctx->bindPip(w.second, ni, STRENGTH_STRONG);
            clocks_lost++;
            continue;
        }
        for (auto &w : pr.second)
            if (w.second == PipId())
                ctx->bindWire(w.first, ni, STRENGTH_LOCKED);
        for (auto &w : pr.second)
            if (w.second != PipId())
                ctx->bindPip(w.second, ni, STRENGTH_LOCKED);
        clocks_restored++;
    }
    log_info("Vivado routes: %d nets route_clocks routed now on Vivado's route, %d given their own route back, %d "
             "left to the router.\n",
             clocks_replaced, clocks_restored, clocks_lost);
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
    log_info("Vivado routes: %d constant nets (GLOBAL_LOGIC0/1) imported as GND/VCC.\n", constants_imported);
    log_info("Vivado routes: route roots %ld joined to their source, %ld not.\n", roots_bridged, roots_failed);
    log_info("Vivado routes: sinks %ld: %ld on Vivado's route, %ld joined by a short search, %ld left to the "
             "router.\n",
             sinks_total, sinks_vivado, sinks_bridged, sinks_failed);
}

NEXTPNR_NAMESPACE_END

/*
 *  nextpnr -- Next Generation Place and Route
 *
 *  Hold-time fixing by feedthrough-LUT insertion (xc7).
 *
 *  A measured interconnect delay model lets the placer pack timing paths
 *  tighter (better setup/fmax), but nothing in the flow lengthens a path that
 *  is now TOO SHORT: a flop-to-flop or flop-to-BRAM-data arc whose min delay
 *  falls below the sink's hold requirement.  The timing engine already reports
 *  these (`ctx->timing_result.min_delay_violations`); on a flow that does not
 *  pass --timing-allow-fail they are fatal.  Vivado's phys_opt and OpenROAD's
 *  rsz repair_hold both fix this the same way: insert delay on the short path.
 *
 *  Here that delay is a feedthrough LUT -- a 6-LUT wired as an identity buffer
 *  (O6 = A1) spliced between the driver and the one violating sink.  It adds
 *  the LUT's own delay plus the routing to and from it; a sink that still
 *  violates after one buffer gets another on the next pass (the buffers chain,
 *  because each pass re-runs timing and re-targets the net now feeding the
 *  sink).  Only the violating sink is rerouted through the buffer; the net's
 *  other sinks are untouched.
 *
 *  The pass runs AFTER routing (in postRoute, before FASM): route -> analyse
 *  hold -> insert+place buffers -> reroute (router2 keeps already-routed arcs
 *  and routes only the new ones) -> re-analyse, up to a bounded number of
 *  passes.  Opt-in via -o hold-fix (an optional value sets the maximum number
 *  of passes, 8 by default).
 */

#include <fstream>
#include <functional>
#include <queue>

#include "log.h"
#include "nextpnr.h"
#include "router2.h"
#include "timing.h"
#include "util.h"

#include "extra_data.h"
#include "himbaechel_helpers.h"
#include "xilinx.h"

#define HIMBAECHEL_CONSTIDS "uarch/xilinx/constids.inc"
#include "himbaechel_constids.h"

NEXTPNR_NAMESPACE_BEGIN

namespace {
constexpr int DEFAULT_MAX_PASSES = 8;
// How far out (in tiles) to look for a free LUT bel to host a buffer. A buffer needs a slice tile with every bel free,
// and a dense design leaves few: in litex-ddr-arty-s7 on the xc7s50 the nearest were 19 and 24 tiles from the block
// RAM inputs that needed one.
constexpr int PLACE_SEARCH_RADIUS = 32;
// Hold deficits up to this are fixed by a routing detour (no cell); larger ones
// by a feedthrough LUT.  A detour adds pure interconnect delay, so it is the
// cheaper fix when a few extra hops suffice; beyond that a buffer is more
// compact than a long, congestion-prone scenic route.  A detour also adds at
// most this much more than the deficit.  Override with
// --xilinx-hold-detour-max <ns>.
constexpr double DEFAULT_DETOUR_MAX_NS = 0.5;
// The hold an arc between two clock regions must have over the analyser's sum (register_arc_holds).  From
// tools/clock_skew (register-to-register arcs routed by both tools from one placement): Vivado's fast-corner hold
// slack is about 0.3 x nextpnr's + 120 ps in one region (nextpnr's near-slow delays leave an arc it passes that
// much in hand, more than the fit's 1% tail); between two regions Vivado takes a further 210-270 ps (flip-flops) or
// 245-320 ps (block RAMs) on the xc7vx485t and the xc7a50t.  (skew - 120 ps) / 0.3 is 0.27-0.66 ns of nextpnr's
// slack; 0.5 ns is the middle.  Override with -o hold-region-margin=<ns>, 0 to leave it out.
constexpr double DEFAULT_REGION_CROSSING_NS = 0.5;
// How many combinational cells register_arc_holds follows back from a register input: each adds a cell and a
// route to the path, and two of them put a path well past the region margin.
constexpr int MAX_LOGIC_LEVELS = 2;
// The setup slack a margin detour must leave at its sink: 0.1 ns, and the 110 ps of setup Vivado takes from a
// path between two clock regions at the slow corner (tools/clock_skew), which the analyser does not see either.
constexpr double MARGIN_DETOUR_SETUP_GUARD_NS = 0.25;
// Tiles of slack around the branch..sink box the detour search may roam.
constexpr int DETOUR_BBOX_MARGIN = 8;
} // namespace

// Centre tile of a wire (mirrors router2's setup_wires).
static void wire_xy(Context *ctx, WireId w, int &x, int &y)
{
    BoundingBox bb = ctx->getRouteBoundingBox(w, w);
    x = (bb.x0 + bb.x1) / 2;
    y = (bb.y0 + bb.y1) / 2;
}

// The delay of one routing step, as timing analysis counts it: the pip and
// the wire it drives.
static delay_t step_delay(Context *ctx, PipId pip)
{
    return ctx->getPipDelay(pip).maxDelay() + ctx->getWireDelay(ctx->getPipDstWire(pip)).maxDelay();
}

// Lengthen the routing to ONE sink of `net` by at least `extra_delay` and by at most `extra_delay + max_overshoot`,
// adding no cell: rip that sink's private branch and re-bind it along a more circuitous path.  The new branch leaves the
// net's tree at one of its wires in the branch..sink box, goes to some wire w by the shortest route, and from w to the
// sink by the shortest route.  Of those paths with no wire twice, the one that reaches the sink earliest while still
// meeting the target is taken, so that the arc gets the delay it lacks and little more.  If no such path exists, or one
// of its wires cannot be bound, the original routing is put back exactly as it was (pips and strengths) and false is
// returned, so the caller can fall back to a feedthrough buffer.
bool XilinxImpl::detour_hold_arc(NetInfo *net, const PortRef &sink, delay_t extra_delay, delay_t max_overshoot)
{
    const WireId sink_wire = ctx->getNetinfoSinkWire(net, sink, 0);
    const bool sink_is_routed = sink_wire != WireId() && net->wires.count(sink_wire);
    if (!sink_is_routed)
        return false;

    // Fan-out count of each wire in the net's routing tree.
    dict<WireId, int> child_count;
    for (auto &wp : net->wires) {
        PipId pip = wp.second.pip;
        const bool wire_has_a_driving_pip = pip != PipId();
        if (wire_has_a_driving_pip)
            child_count[ctx->getPipSrcWire(pip)]++;
    }

    // Walk sink -> src to the branch point (a wire with >1 child, or the src), saving this sink's private wires,
    // their driving pips and the strength each was bound with, to put them back on failure.
    std::vector<WireId> priv;
    std::vector<PipId> priv_pips;
    std::vector<PlaceStrength> priv_strengths;
    WireId cur = sink_wire, branch = WireId();
    delay_t branch_delay = 0;
    for (int guard = 0; guard < 100000; guard++) {
        auto it = net->wires.find(cur);
        const bool reached_net_source = it == net->wires.end() || it->second.pip == PipId();
        if (reached_net_source) {
            branch = cur;
            break;
        }
        PipId pip = it->second.pip;
        priv.push_back(cur);
        priv_pips.push_back(pip);
        priv_strengths.push_back(it->second.strength);
        branch_delay += step_delay(ctx, pip);
        WireId parent = ctx->getPipSrcWire(pip);
        const bool parent_is_branch_point = child_count.at(parent) > 1;
        if (parent_is_branch_point) {
            branch = parent;
            break;
        }
        cur = parent;
    }
    const bool found_private_branch = branch != WireId() && !priv.empty();
    if (!found_private_branch)
        return false;
    const pool<WireId> priv_set(priv.begin(), priv.end());

    // The delay from the net's source to each wire of its tree.  The new branch may leave the tree at any of its wires,
    // not only where the old one left: around a dense block of LUT RAMs every other exit of that wire can be taken.
    // It walks up to a wire whose delay is known (or to the source) and fills in the wires below on the way back,
    // without recursion: a path from the source can be as long as the route is.
    dict<WireId, delay_t> arrival;
    auto arrival_at = [&](WireId w) -> delay_t {
        std::vector<WireId> to_fill;
        delay_t d = 0;
        WireId cursor = w;
        while (true) {
            auto known = arrival.find(cursor);
            const bool arrival_is_known = known != arrival.end();
            if (arrival_is_known) {
                d = known->second;
                break;
            }
            auto it = net->wires.find(cursor);
            const bool is_the_source = it == net->wires.end() || it->second.pip == PipId();
            if (is_the_source) {
                arrival[cursor] = 0;
                break;
            }
            to_fill.push_back(cursor);
            cursor = ctx->getPipSrcWire(it->second.pip);
        }
        for (auto it = to_fill.rbegin(); it != to_fill.rend(); ++it) {
            d += step_delay(ctx, net->wires.at(*it).pip);
            arrival[*it] = d;
        }
        return d;
    };
    const delay_t target = arrival_at(branch) + branch_delay + extra_delay;
    const delay_t limit = target + max_overshoot;

    // Search box: the branch..sink bounding box, expanded by a margin.
    int bx, by, sx, sy;
    wire_xy(ctx, branch, bx, by);
    wire_xy(ctx, sink_wire, sx, sy);
    const int x0 = std::min(bx, sx) - DETOUR_BBOX_MARGIN, x1 = std::max(bx, sx) + DETOUR_BBOX_MARGIN;
    const int y0 = std::min(by, sy) - DETOUR_BBOX_MARGIN, y1 = std::max(by, sy) + DETOUR_BBOX_MARGIN;
    auto in_box = [&](WireId w) {
        int x, y;
        wire_xy(ctx, w, x, y);
        return x >= x0 && x <= x1 && y >= y0 && y <= y1;
    };
    // The wires of the tree the new branch can leave from: those in the box, but the private branch's.
    auto is_an_exit = [&](WireId w) {
        const bool on_the_tree = net->wires.count(w) != 0 && priv_set.count(w) == 0;
        return on_the_tree && in_box(w);
    };
    // A wire the new branch may use: one of the private branch's (ripped before binding), or a free one in the box that
    // the arch does not withhold (-o pr-reserve).  The rest of the net's tree is not: a wire has one driving pip.
    delay_t earliest_exit = limit;
    for (auto &wp : net->wires) {
        const bool exit_is_earlier = is_an_exit(wp.first) && arrival_at(wp.first) < earliest_exit;
        if (exit_is_earlier)
            earliest_exit = arrival_at(wp.first);
    }
    auto usable = [&](WireId w) {
        const bool is_private = priv_set.count(w) != 0;
        if (is_private)
            return true;
        const bool is_free = ctx->getBoundWireNet(w) == nullptr && ctx->checkWireAvail(w);
        return is_free && in_box(w);
    };

    struct QE
    {
        delay_t d;
        WireId w;
    };
    struct QCmp
    {
        bool operator()(const QE &a, const QE &b) const { return a.d > b.d; }
    };

    // Dijkstra backwards from the sink over uphill pips: distT[w] = cheapest delay from w down to the sink;
    // next_pip[w] = the downhill pip to take.  It stops at the wires of the tree, and where even the earliest exit would
    // reach the sink past the limit.
    dict<WireId, delay_t> distT;
    dict<WireId, PipId> next_pip;
    {
        std::priority_queue<QE, std::vector<QE>, QCmp> pq;
        distT[sink_wire] = 0;
        pq.push({0, sink_wire});
        while (!pq.empty()) {
            QE e = pq.top();
            pq.pop();
            const bool stale_queue_entry = e.d > distT.at(e.w);
            const bool reached_the_tree = is_an_exit(e.w);
            const bool nothing_to_expand = stale_queue_entry || reached_the_tree;
            if (nothing_to_expand)
                continue;
            for (PipId up : ctx->getPipsUphill(e.w)) {
                WireId s = ctx->getPipSrcWire(up);
                // The pip must be available too, not just the wire: a LUT route-through pip is only usable while its
                // LUT bel is free, and a detour through an occupied LUT writes a second INIT over the cell's (the
                // FASM then carries both).
                const bool candidate_wire = (is_an_exit(s) || usable(s)) && ctx->checkPipAvailForNet(up, net);
                if (!candidate_wire)
                    continue;
                const delay_t nd = e.d + step_delay(ctx, up);
                const bool past_the_limit = earliest_exit + nd > limit;
                if (past_the_limit)
                    continue;
                auto it = distT.find(s);
                const bool shorter_path_to_sink = it == distT.end() || nd < it->second;
                if (shorter_path_to_sink) {
                    distT[s] = nd;
                    next_pip[s] = up; // downhill pip s -> e.w
                    pq.push({nd, s});
                }
            }
        }
    }

    // Dijkstra forwards from every exit of the tree that reaches the sink, each starting at its delay from the net's
    // source: distS[w] = the earliest arrival at w; prev_pip[w] = the pip that reaches it (none at an exit).  Only
    // wires that still reach the sink count.
    dict<WireId, delay_t> distS;
    dict<WireId, PipId> prev_pip;
    {
        std::priority_queue<QE, std::vector<QE>, QCmp> pq;
        for (auto &wp : net->wires) {
            const bool exit_reaches_the_sink = is_an_exit(wp.first) && distT.count(wp.first) != 0;
            if (!exit_reaches_the_sink)
                continue;
            const delay_t d = arrival_at(wp.first);
            distS[wp.first] = d;
            pq.push({d, wp.first});
        }
        while (!pq.empty()) {
            QE e = pq.top();
            pq.pop();
            const bool stale_queue_entry = e.d > distS.at(e.w);
            const bool reached_the_sink = e.w == sink_wire;
            const bool nothing_to_expand = stale_queue_entry || reached_the_sink;
            if (nothing_to_expand)
                continue;
            for (PipId dh : ctx->getPipsDownhill(e.w)) {
                WireId n = ctx->getPipDstWire(dh);
                const bool candidate_wire = usable(n) && distT.count(n) && ctx->checkPipAvailForNet(dh, net);
                if (!candidate_wire)
                    continue;
                const delay_t nd = e.d + step_delay(ctx, dh);
                const bool past_the_limit = nd + distT.at(n) > limit;
                if (past_the_limit)
                    continue;
                auto it = distS.find(n);
                const bool earlier_arrival = it == distS.end() || nd < it->second;
                if (earlier_arrival) {
                    distS[n] = nd;
                    prev_pip[n] = dh;
                    pq.push({nd, n});
                }
            }
        }
    }

    // The wires the path can go through, by the arrival at the sink through each, the earliest first.
    struct Via
    {
        delay_t total;
        WireId w;
    };
    std::vector<Via> vias;
    for (auto &ds : distS) {
        const delay_t total = ds.second + distT.at(ds.first);
        const bool meets_the_target = total >= target && total <= limit;
        if (meets_the_target)
            vias.push_back({total, ds.first});
    }
    std::sort(vias.begin(), vias.end(), [](const Via &a, const Via &b) {
        const bool same_total = a.total == b.total;
        if (same_total)
            return a.w < b.w;
        return a.total < b.total;
    });

    // The first via whose two halves share no wire: from the exit it leaves the tree at, to the via, to the sink.
    std::vector<PipId> path;
    for (const Via &v : vias) {
        std::vector<PipId> head, tail;
        pool<WireId> seen;
        bool repeats_a_wire = false;
        for (WireId w = v.w; prev_pip.count(w) != 0; w = ctx->getPipSrcWire(prev_pip.at(w))) {
            const bool wire_seen = !seen.insert(w).second;
            if (wire_seen) {
                repeats_a_wire = true;
                break;
            }
            head.push_back(prev_pip.at(w));
        }
        for (WireId w = v.w; !repeats_a_wire && w != sink_wire;) {
            PipId p = next_pip.at(w);
            w = ctx->getPipDstWire(p);
            const bool wire_seen = !seen.insert(w).second || is_an_exit(w);
            if (wire_seen)
                repeats_a_wire = true;
            tail.push_back(p);
        }
        const bool via_makes_a_loop = repeats_a_wire;
        if (via_makes_a_loop)
            continue;
        path.assign(head.rbegin(), head.rend());
        path.insert(path.end(), tail.begin(), tail.end());
        break;
    }
    const bool found_a_path = !path.empty();
    if (!found_a_path)
        return false; // nothing was ripped yet

    // Rip this sink's private branch (leaving the rest of the tree intact), and bind the detour.  Any collision (a pip
    // a wire of the path cannot take) unbinds what was bound and puts the original branch back.
    for (WireId w : priv)
        ctx->unbindWire(w);
    std::vector<PipId> bound;
    for (PipId p : path) {
        const WireId d = ctx->getPipDstWire(p);
        const bool wire_taken = ctx->getBoundWireNet(d) != nullptr || !ctx->checkPipAvailForNet(p, net);
        if (wire_taken) {
            for (int i = int(bound.size()) - 1; i >= 0; i--)
                ctx->unbindPip(bound[i]);
            for (int i = int(priv.size()) - 1; i >= 0; i--)
                ctx->bindPip(priv_pips[i], net, priv_strengths[i]);
            return false;
        }
        ctx->bindPip(p, net, STRENGTH_LOCKED);
        bound.push_back(p);
    }
    return true;
}

// Try to place `buf` at a free SLICE_LUTX 6-LUT bel, searching outward from
// `origin`.  Binds and validates each candidate; a lone combinational LUT is
// legal in any otherwise-free 6-LUT bel, so this normally succeeds on the
// first ring.  Returns the chosen bel, or BelId() if none validated.
BelId XilinxImpl::place_hold_buffer(CellInfo *buf, Loc origin)
{
    auto try_tile = [&](int x, int y) -> BelId {
        bool tile_on_grid = x >= 0 && y >= 0 && x < ctx->getGridDimX() && y < ctx->getGridDimY();
        if (!tile_on_grid)
            return BelId();
        for (BelId bel : ctx->getBelsByTile(x, y)) {
            if (ctx->getBelType(bel) != id_SLICE_LUTX)
                continue;
            Loc l = ctx->getBelLocation(bel);
            bool is_6lut_bel = (l.z & 0xF) == BEL_6LUT;
            if (!is_6lut_bel)
                continue;
            if (!ctx->checkBelAvail(bel))
                continue;
            // Require the whole tile's slice bels free before hosting a buffer.
            // A lone LUT shares physical input pins with its sibling 5-LUT
            // (A1-A6) and slice control wires (SRUSEDMUX etc.) with the rest of
            // the slice; a neighbouring cell -- or a second hold buffer -- with
            // different nets there collides at route setup ("attempting to
            // reserve sink input path wire ... for nets X and Y").  Demanding an
            // empty tile also stops two buffers landing in one tile, since the
            // first bind makes the tile non-empty for the next search.
            bool tile_free = true;
            for (BelId b2 : ctx->getBelsByTile(x, y)) {
                IdString bt = ctx->getBelType(b2);
                bool is_slice_bel = bt == id_SLICE_LUTX || bt == id_SLICE_FFX;
                bool slice_bel_occupied = is_slice_bel && !ctx->checkBelAvail(b2);
                if (slice_bel_occupied) {
                    tile_free = false;
                    break;
                }
            }
            if (!tile_free)
                continue;
            ctx->bindBel(bel, buf, STRENGTH_STRONG);
            const bool buffer_bel_is_legal = isBelLocationValid(bel);
            if (buffer_bel_is_legal)
                return bel;
            ctx->unbindBel(bel);
        }
        return BelId();
    };

    for (int r = 0; r <= PLACE_SEARCH_RADIUS; r++) {
        if (r == 0) {
            BelId b = try_tile(origin.x, origin.y);
            if (b != BelId())
                return b;
            continue;
        }
        for (int dx = -r; dx <= r; dx++) {
            int dy = r - std::abs(dx);
            BelId b = try_tile(origin.x + dx, origin.y + dy);
            if (b != BelId())
                return b;
            if (dy != 0) {
                b = try_tile(origin.x + dx, origin.y - dy);
                if (b != BelId())
                    return b;
            }
        }
    }
    return BelId();
}

// The hold violations left once hold-fix has changed the design.  The timing
// report after routing made each hold violation it printed an error; hold-fix
// clears that error to judge the result again, and that analysis prints no
// paths, so nothing else fails the run for the violations still there.  They
// fail it here, in one line (their paths were printed after routing), or only
// warn with --timing-allow-fail, as the report after routing does.  postRoute
// calls it after its last timing analysis, so that the result judged is the
// one of the finished design.
void XilinxImpl::report_hold_left()
{
    const auto &left = ctx->timing_result.min_delay_violations;
    const bool no_violation_is_left = left.empty();
    if (no_violation_is_left)
        return;
    // A min-delay path's segment delays sum to its hold slack; its last
    // segment ends at the flop input it reaches.
    delay_t worst_slack = std::numeric_limits<delay_t>::max();
    IdString worst_cell, worst_port;
    for (const auto &path : left) {
        delay_t slack = 0;
        for (const auto &seg : path.segments)
            slack += seg.delay;
        const bool path_is_the_worst_so_far = !path.segments.empty() && slack < worst_slack;
        if (path_is_the_worst_so_far) {
            worst_slack = slack;
            worst_cell = path.segments.back().to.first;
            worst_port = path.segments.back().to.second;
        }
    }
    std::string worst;
    const bool a_path_has_an_end = worst_cell != IdString();
    if (a_path_has_an_end)
        worst = stringf("; the worst, %.3f ns, at %s.%s", ctx->getDelayNS(worst_slack), worst_cell.c_str(ctx),
                        worst_port.c_str(ctx));
    const bool timing_may_fail = bool_or_default(ctx->settings, ctx->id("timing/allowFail"), false);
    if (timing_may_fail)
        log_warning("Hold-fix: %zu hold violation(s) remain%s.\n", left.size(), worst.c_str());
    else
        log_nonfatal_error("Hold-fix: %zu hold violation(s) remain%s.\n", left.size(), worst.c_str());
}

// Hold on the paths from one register into another on one global clock, straight or through up to
// MAX_LOGIC_LEVELS combinational cells, each judged with the analyser's sum (launch clock + clock-to-out + the
// path's routes and cells - capture clock - hold) and, when the two clock pins are in different clock regions, a
// margin on top.  Vivado times a path with on-chip variation on the clock paths below the point where they part,
// which its common path pessimism removal cannot take back: in one clock region they part at the leaf and the term
// is nil, but between two regions they part at the spine or the HROW.  On the xc7a50t that cost a path 270 ps of
// hold in the fast corner (and of setup: 110 ps in the slow one; tools/clock_skew), which one delay per pin cannot
// express and the common analyser, which carries one arrival per port, has no place for.  nextpnr passed such
// paths that Vivado failed: block RAM inputs on litex-ddr-arty-s7 (#333).  One record per launch register and
// endpoint, its shortest path; `net` and `to` are the endpoint's arc, which a detour lengthens.
std::vector<XilinxImpl::RegisterArcHold> XilinxImpl::register_arc_holds(delay_t crossing_margin) const
{
    std::vector<RegisterArcHold> arcs;
    if (!ct_geometry)
        return arcs;
    for (auto &cell_entry : ctx->cells) {
        CellInfo *snk = cell_entry.second.get();
        if (snk->bel == BelId())
            continue;
        for (auto &port_entry : snk->ports) {
            const PortInfo &pi = port_entry.second;
            const NetInfo *net = pi.net;
            const bool input_on_a_net = pi.type == PORT_IN && net != nullptr && net->driver.cell != nullptr;
            if (!input_on_a_net)
                continue;
            int snk_clocks = 0;
            const bool sink_is_a_register =
                    ctx->getPortTimingClass(snk, pi.name, snk_clocks) == TMG_REGISTER_INPUT && snk_clocks > 0;
            if (!sink_is_a_register)
                continue;
            const TimingClockingInfo capture = ctx->getPortClockingInfo(snk, pi.name, 0);
            const NetInfo *clock = snk->getPort(capture.clock_port);
            const bool clock_is_global =
                    clock != nullptr && clock->driver.cell != nullptr && is_global_clock_bel(clock->driver.cell->bel);
            if (!clock_is_global)
                continue;
            const PortRef endpoint{snk, pi.name};
            const delay_t capture_delay =
                    ctx->getNetinfoRouteDelayQuad(clock, PortRef{snk, capture.clock_port}).maxDelay();
            const int capture_region = clock_region_of(snk->bel);
            // the shortest path from each launch register on the same clock net
            dict<IdString, RegisterArcHold> by_launch;
            std::function<void(const NetInfo *, const PortRef &, delay_t, int)> walk = [&](const NetInfo *n,
                                                                                           const PortRef &usr,
                                                                                           delay_t after, int levels) {
                CellInfo *drv = n->driver.cell;
                if (drv == nullptr || drv->bel == BelId())
                    return;
                const delay_t here = after + ctx->getNetinfoRouteDelayQuad(n, usr).minDelay();
                int drv_clocks = 0;
                const TimingPortClass cls = ctx->getPortTimingClass(drv, n->driver.port, drv_clocks);
                const bool driver_is_a_register = cls == TMG_REGISTER_OUTPUT && drv_clocks > 0;
                if (driver_is_a_register) {
                    const TimingClockingInfo launch = ctx->getPortClockingInfo(drv, n->driver.port, 0);
                    const bool same_clock_net = drv->getPort(launch.clock_port) == clock;
                    if (!same_clock_net)
                        return;
                    RegisterArcHold a;
                    a.net = net->name;
                    a.from = std::make_pair(drv->name, n->driver.port);
                    a.to = std::make_pair(snk->name, pi.name);
                    a.launch_clock = ctx->getNetinfoRouteDelayQuad(clock, PortRef{drv, launch.clock_port}).minDelay();
                    a.capture_clock = capture_delay;
                    a.clock_to_out = launch.clockToQ.minDelay();
                    a.route = here;
                    a.hold = capture.hold.maxDelay();
                    a.levels = levels;
                    a.crosses_regions = clock_region_of(drv->bel) != capture_region;
                    a.slack = a.launch_clock + a.clock_to_out + a.route - a.capture_clock - a.hold -
                              (a.crosses_regions ? crossing_margin : 0);
                    auto known = by_launch.find(drv->name);
                    const bool shorter = known == by_launch.end() || a.slack < known->second.slack;
                    if (shorter)
                        by_launch[drv->name] = a;
                    return;
                }
                const bool through_logic = cls == TMG_COMB_OUTPUT && levels < MAX_LOGIC_LEVELS;
                if (!through_logic)
                    return;
                for (auto &in_entry : drv->ports) {
                    const PortInfo &in = in_entry.second;
                    if (in.type != PORT_IN || in.net == nullptr)
                        continue;
                    DelayQuad cell_delay;
                    if (!ctx->getCellDelay(drv, in.name, n->driver.port, cell_delay))
                        continue;
                    walk(in.net, PortRef{drv, in.name}, here + cell_delay.minDelay(), levels + 1);
                }
            };
            walk(net, endpoint, 0, 0);
            for (auto &l : by_launch)
                arcs.push_back(l.second);
        }
    }
    return arcs;
}

double XilinxImpl::hold_region_margin_ns() const
{
    const auto &options = ctx->args.options;
    const double margin = options.count("hold-region-margin") ? options.at("hold-region-margin").as<double>()
                                                              : DEFAULT_REGION_CROSSING_NS;
    if (margin < 0)
        log_error("-o hold-region-margin=%g: the margin is a hold slack to keep, 0 or more (0 leaves it out)\n",
                  margin);
    return margin;
}

void XilinxImpl::dump_register_arc_holds(const std::string &path, delay_t crossing_margin) const
{
    std::ofstream out(path);
    if (!out)
        log_error("hold-dump: cannot write '%s'\n", path.c_str());
    out << "from\tto\tlaunch_clock\tcapture_clock\tclock_to_out\tpath\tlogic_levels\thold\tcrosses_regions\tslack\n";
    for (const auto &a : register_arc_holds(crossing_margin))
        out << a.from.first.str(ctx) << "/" << a.from.second.str(ctx) << "\t" << a.to.first.str(ctx) << "/"
            << a.to.second.str(ctx) << "\t" << a.launch_clock << "\t" << a.capture_clock << "\t" << a.clock_to_out
            << "\t" << a.route << "\t" << a.levels << "\t" << a.hold << "\t" << (a.crosses_regions ? 1 : 0) << "\t"
            << a.slack << "\n";
    log_info("hold-dump: register-to-register paths written to %s\n", path.c_str());
}

void XilinxImpl::fixup_hold()
{
    const ArchArgs &args = ctx->args;
    if (!args.options.count("hold-fix"))
        return;
    int max_passes = DEFAULT_MAX_PASSES;
    {
        std::string v = args.options["hold-fix"].as<std::string>();
        if (!v.empty()) {
            try {
                max_passes = std::stoi(v);
            } catch (...) {
                max_passes = DEFAULT_MAX_PASSES;
            }
        }
    }

    double detour_max_ns = DEFAULT_DETOUR_MAX_NS;
    if (args.options.count("hold-detour-max"))
        detour_max_ns = args.options["hold-detour-max"].as<double>();
    delay_t detour_max = ctx->getDelayFromNS(detour_max_ns);
    delay_t detour_margin = ctx->getDelayFromNS(0.02); // clear the deficit, don't just meet it
    const double crossing_ns = hold_region_margin_ns();
    const delay_t crossing_margin = ctx->getDelayFromNS(crossing_ns);

    if (getenv("HOLDFIX_PROBE")) {
        // Does device wire iteration itself crash here, before any 2nd router2?
        // If so the corruption predates this pass entirely.
        long n = 0;
        for (auto w : ctx->getWires()) {
            (void)w;
            n++;
        }
        log_info("Hold-fix PROBE: iterated %ld wires OK.\n", n);
        return;
    }

    Router2Cfg rcfg(ctx);
    configureRouter2(rcfg);

    // Bisection aid: reroute the already-routed design without inserting
    // anything, to separate a router2 re-entrancy problem from an insertion bug.
    if (getenv("HOLDFIX_REROUTE_ONLY")) {
        log_info("Hold-fix: HOLDFIX_REROUTE_ONLY set -- rerouting with no insertion.\n");
        router2(ctx, rcfg);
        timing_analysis(ctx, true, true, false, true, true);
        return;
    }

    // createNet also records the name in net_aliases; erasing only the net would leave the alias behind, and the next buffer
    // given the same name (the count only moves on for the buffers that stay) would trip createNet's assertion.
    auto erase_net = [this](NetInfo *net) {
        const IdString name = net->name;
        ctx->nets.erase(name);
        ctx->net_aliases.erase(name);
    };

    // What router2's is_wire_undriveable knows of the graph: a wire is driveable when the net's own driver bel has
    // an output pin on it, or an available pip leads into it from a driveable wire, assumed past seven steps.  What
    // else that test reads, the other nets' reservations, is router2's own state.  The net's own routing is still
    // bound here and is ripped up before the reroute, so a pip it holds counts as available.
    auto wire_is_undriveable = [this](const NetInfo *net, WireId wire) {
        std::function<bool(WireId, int)> walk = [&](WireId w, int depth) -> bool {
            const bool deep_in_general_routing = depth > 7;
            if (deep_in_general_routing)
                return false;
            for (auto bp : ctx->getWireBelPins(w)) {
                const bool pin_is_the_drivers = net->driver.cell == nullptr || bp.bel == net->driver.cell->bel;
                const bool pin_is_an_output = ctx->getBelPinType(bp.bel, bp.pin) != PORT_IN;
                const bool driver_output_is_on_the_wire = pin_is_the_drivers && pin_is_an_output;
                if (driver_output_is_on_the_wire)
                    return false;
            }
            for (PipId p : ctx->getPipsUphill(w)) {
                const bool pip_is_available = ctx->checkPipAvailForNet(p, net);
                const bool pip_is_not_available = !pip_is_available;
                if (pip_is_not_available)
                    continue;
                const bool source_is_driveable = !walk(ctx->getPipSrcWire(p), depth + 1);
                if (source_is_driveable)
                    return false;
            }
            return true;
        };
        return walk(wire, 0);
    };

    // The wires an arc to `usr` has to use: its sink wire and, above it, each wire with a single driveable source,
    // up to the net's source wire, which is what router2 reserves for the arc (reserve_sink_wires_for_arc).  Ports
    // whose chains share a wire must stay on one net.
    auto sink_chain = [this, &wire_is_undriveable](const NetInfo *net, const PortRef &usr) {
        std::vector<WireId> chain;
        const WireId source = ctx->getNetinfoSourceWire(net);
        pool<WireId> visited;
        WireId cursor = ctx->getNetinfoSinkWire(net, usr, 0);
        while (cursor != WireId() && !visited.count(cursor)) {
            visited.insert(cursor);
            chain.push_back(cursor);
            const bool reached_the_source = cursor == source;
            if (reached_the_source)
                break;
            WireId above;
            int drivers = 0;
            for (PipId p : ctx->getPipsUphill(cursor)) {
                const WireId w = ctx->getPipSrcWire(p);
                const bool nothing_drives_it = wire_is_undriveable(net, w);
                if (nothing_drives_it)
                    continue;
                above = w;
                drivers++;
                const bool more_than_one_driver = drivers > 1;
                if (more_than_one_driver)
                    break;
            }
            const bool single_driver = drivers == 1;
            const bool there_is_not_a_single_driver = !single_driver;
            if (there_is_not_a_single_driver)
                break;
            cursor = above;
        }
        return chain;
    };

    // total_buffers numbers the buffers' names and counts the splices, undone ones too; total_placed counts the
    // buffers that stayed
    int total_buffers = 0, total_detours = 0, total_placed = 0;
    for (int pass = 0; pass < max_passes; pass++) {
        const auto &violations = ctx->timing_result.min_delay_violations;
        // the arcs between clock regions short of the margin; the analyser's own violations are among them where
        // the margin is nil, and the target of a wire keeps the largest deficit
        std::vector<RegisterArcHold> crossing;
        if (crossing_margin > 0)
            for (const auto &a : register_arc_holds(crossing_margin))
                if (a.crosses_regions && a.slack < 0)
                    crossing.push_back(a);
        if (violations.empty() && crossing.empty()) {
            if (pass == 0)
                log_info("Hold-fix: no hold violations to fix.\n");
            break;
        }
        if (!crossing.empty())
            log_info("Hold-fix pass %d: %zu path(s) between clock regions with under %.3f ns of hold slack.\n", pass,
                     crossing.size(), crossing_ns);

        // Collect the unique violating sinks this pass, with the extra delay
        // each needs.  For a min-delay violation the sum of the path segment
        // delays IS the (negative) hold slack, so the deficit is its magnitude.
        struct Target
        {
            IdString net, sink_cell, sink_port;
            delay_t extra;
            // only the region margin asks for it (nextpnr's own analysis passes the arc): a routing detour or
            // nothing, never a buffer and the repair route it needs, which can cost a dense design more setup than
            // the margin is worth
            bool margin_only = false;
        };
        std::vector<Target> targets;
        dict<std::string, size_t> target_of_key; // the target that fixes each wire
        for (const auto &cp : violations) {
            const CriticalPath::Segment *last_routing = nullptr;
            delay_t sum = 0;
            for (const auto &seg : cp.segments) {
                sum += seg.delay;
                if (seg.type == CriticalPath::Segment::Type::ROUTING)
                    last_routing = &seg;
            }
            if (!last_routing)
                continue;
            // Several ports can hang off one wire that router2 reserves for the arc (a 5LUT and a 6LUT in one
            // position; in a SLICEM the write-address pins of all four LUTs; WA7 and WA8 behind the CX and BX
            // bypass pins), so one short arc is reported once per port: key the target by the top of that chain
            // where there is one, and the wire is fixed once, for the largest deficit reported on it.
            std::string key = last_routing->to.first.str(ctx) + "/" + last_routing->to.second.str(ctx);
            {
                auto cit = ctx->cells.find(last_routing->to.first);
                auto nit = ctx->nets.find(last_routing->net);
                const bool cell_and_net_exist = cit != ctx->cells.end() && nit != ctx->nets.end();
                const bool cell_is_placed = cell_and_net_exist && cit->second->bel != BelId();
                const bool port_is_on_the_net =
                        cell_is_placed && cit->second->getPort(last_routing->to.second) == nit->second.get();
                if (port_is_on_the_net) {
                    PortRef pr;
                    pr.cell = cit->second.get();
                    pr.port = last_routing->to.second;
                    const std::vector<WireId> chain = sink_chain(nit->second.get(), pr);
                    const bool has_a_sink_wire = !chain.empty();
                    if (has_a_sink_wire)
                        key = ctx->nameOfWire(chain.back());
                }
            }
            delay_t extra = (sum < 0 ? -sum : delay_t(0)) + detour_margin;
            auto existing = target_of_key.find(key);
            const bool the_wire_already_has_a_target = existing != target_of_key.end();
            if (the_wire_already_has_a_target) {
                // another port of the same wire: what fixes the wire must clear the largest deficit among them
                Target &first = targets.at(existing->second);
                first.extra = std::max(first.extra, extra);
                continue;
            }
            target_of_key[key] = targets.size();
            targets.push_back({last_routing->net, last_routing->to.first, last_routing->to.second, extra});
        }
        // Margin targets, one per wire router2 reserves for the arc (sink_chain's top), as for the violations:
        // the largest delay any arc there asks for, and only where every port on that wire keeps the setup slack
        // to take it with MARGIN_DETOUR_SETUP_GUARD_NS to spare, since the detour lengthens them all.  A wire with
        // a violation of nextpnr's own is that target's alone this pass: the violation may need a buffer, the
        // margin never does.
        TimingAnalyser setup_tmg(ctx);
        if (!crossing.empty()) {
            setup_tmg.setup_only = true;
            setup_tmg.with_clock_skew = bool_or_default(ctx->settings, ctx->id("timing/clockSkew"), false);
            setup_tmg.setup();
        }
        const delay_t setup_guard = ctx->getDelayFromNS(MARGIN_DETOUR_SETUP_GUARD_NS);
        struct MarginTarget
        {
            IdString net, sink_cell, sink_port;
            delay_t extra = 0;
        };
        dict<std::string, MarginTarget> margin_targets;
        std::vector<std::string> margin_order;
        for (const auto &a : crossing) {
            auto cit = ctx->cells.find(a.to.first);
            auto nit = ctx->nets.find(a.net);
            const bool sink_is_on_the_net = cit != ctx->cells.end() && nit != ctx->nets.end() &&
                                            cit->second->getPort(a.to.second) == nit->second.get();
            if (!sink_is_on_the_net)
                continue;
            const std::vector<WireId> chain = sink_chain(nit->second.get(), PortRef{cit->second.get(), a.to.second});
            const std::string key =
                    chain.empty() ? a.to.first.str(ctx) + "/" + a.to.second.str(ctx) : ctx->nameOfWire(chain.back());
            auto existing = margin_targets.find(key);
            if (existing == margin_targets.end()) {
                margin_targets[key] = MarginTarget{a.net, a.to.first, a.to.second, -a.slack + detour_margin};
                margin_order.push_back(key);
            } else {
                existing->second.extra = std::max(existing->second.extra, -a.slack + detour_margin);
            }
        }
        int margin_short_of_setup = 0, margin_on_a_violation = 0;
        for (const auto &key : margin_order) {
            const MarginTarget &m = margin_targets.at(key);
            const bool wire_has_a_violation = target_of_key.count(key) != 0;
            if (wire_has_a_violation) {
                margin_on_a_violation++;
                continue;
            }
            // the setup slack of every port of the net whose arc takes this wire
            NetInfo *net = ctx->nets.at(m.net).get();
            delay_t least_setup = std::numeric_limits<delay_t>::max();
            for (auto &usr : net->users) {
                const std::vector<WireId> chain = sink_chain(net, usr);
                const bool takes_the_wire = (!chain.empty() && ctx->nameOfWire(chain.back()) == key) ||
                                            (usr.cell->name == m.sink_cell && usr.port == m.sink_port);
                if (takes_the_wire)
                    least_setup = std::min<delay_t>(least_setup,
                                                    setup_tmg.get_setup_slack(CellPortKey(usr.cell->name, usr.port)));
            }
            const bool setup_cannot_take_it = least_setup < m.extra + setup_guard;
            if (setup_cannot_take_it) {
                margin_short_of_setup++;
                continue;
            }
            target_of_key[key] = targets.size();
            targets.push_back({m.net, m.sink_cell, m.sink_port, m.extra, true});
        }
        if (margin_on_a_violation > 0)
            log_info("Hold-fix pass %d: %d wire(s) with a margin target fixed for their violation first.\n", pass,
                     margin_on_a_violation);
        if (margin_short_of_setup > 0)
            log_info("Hold-fix pass %d: %d wire(s) between clock regions left as they are: the setup slack of a port "
                     "on them would not take the margin.\n",
                     pass, margin_short_of_setup);
        if (targets.empty())
            break;

        // 1. For small deficits, lengthen the routing with a detour (no cell).
        //    Anything above the threshold -- and any detour that could not reach
        //    its target -- falls through to a feedthrough LUT.
        std::vector<Target> ft;
        int detoured = 0;
        for (const auto &t : targets) {
            bool target_still_exists = ctx->nets.count(t.net) && ctx->cells.count(t.sink_cell);
            if (!target_still_exists)
                continue;
            NetInfo *net = ctx->nets.at(t.net).get();
            CellInfo *sink = ctx->cells.at(t.sink_cell).get();
            bool driven_and_placed = net->driver.cell != nullptr && sink->bel != BelId();
            if (!driven_and_placed)
                continue;
            bool stale_report = sink->getPort(t.sink_port) != net; // report vs current netlist
            if (stale_report)
                continue;
            bool small_enough_to_detour = t.extra <= detour_max;
            if (small_enough_to_detour) {
                PortRef pr;
                pr.cell = sink;
                pr.port = t.sink_port;
                const bool detour_was_bound = detour_hold_arc(net, pr, t.extra, detour_max);
                if (detour_was_bound) {
                    detoured++;
                    continue;
                }
            }
            if (t.margin_only)
                continue;
            ft.push_back(t);
        }

        // 2. Create identity-buffer cells and splice them onto the remaining
        //    violating sink arcs.  No bel binding yet -- tags must be
        //    (re)assigned first.
        struct Pending
        {
            CellInfo *buf;
            IdString sink_cell;
            Loc origin;
            std::vector<PortRef> moved; // the sink's port and the ports moved with it, for the undo paths
        };
        std::vector<Pending> pending;
        pool<IdString> touched_nets;
        int no_exit = 0;
        int companions = 0; // ports moved onto a buffer because their arcs share a wire with the sink's
        for (const auto &t : ft) {
            if (!ctx->nets.count(t.net))
                continue;
            NetInfo *net = ctx->nets.at(t.net).get();
            if (net->driver.cell == nullptr)
                continue;
            if (!ctx->cells.count(t.sink_cell))
                continue;
            CellInfo *sink = ctx->cells.at(t.sink_cell).get();
            if (sink->bel == BelId())
                continue;
            bool stale_report = sink->getPort(t.sink_port) != net; // report vs current netlist
            if (stale_report)
                continue;

            NetInfo *buf_out = ctx->createNet(ctx->idf("%s$holdbuf%d$net", net->name.c_str(ctx), total_buffers));
            CellInfo *buf = ctx->createCell(ctx->idf("%s$holdbuf%d", net->name.c_str(ctx), total_buffers), id_SLICE_LUTX);
            // -o pr-window: the buffer is on the sink's side of the boundary, whatever the net is called
            if (prw_active && pr_window_cell(sink))
                prw_cells.insert(buf->name);
            buf->addInput(id_A1);
            buf->addOutput(id_O6);
            // Present the cell as a packed LUT1 identity buffer, exactly as the
            // LUT packer would (X_ORIG_TYPE + per-pin X_ORIG_PORT_* attrs), so
            // the FASM writer's get_inputs()/get_lut_init() accept it and expand
            // the 2-bit logical INIT (O6 = A1) to the physical 64.  Without
            // these attrs the writer asserts "unsupported LUT-type cell".
            buf->params[id_INIT] = Property(2, 2); // LUT1 truth table: O = I0
            buf->attrs[id_X_ORIG_TYPE] = std::string("LUT1");
            buf->attrs[ctx->id("X_ORIG_PORT_A1")] = std::string("I0");
            buf->attrs[ctx->id("X_ORIG_PORT_O6")] = std::string("O");
            buf->connectPort(id_A1, net);       // buffer input  = original net
            buf->connectPort(id_O6, buf_out);   // buffer output = new net

            // Move this sink from the original net onto the buffer output, and with it every other port of the net
            // whose arc must use a wire of this one's: a 5LUT and a 6LUT in one position read A1-A5 from one wire
            // each; in a SLICEM the write address of all four LUTs comes from the D LUT's pins, so one wire carries
            // the WA4 of four LUT RAMs and the D LUT's A4; WA7 and WA8 sit behind the CX and BX bypass pins that
            // the F7 and F8 muxes select with.  Left on the original net, those ports would need the wire for it,
            // and router2 stops at route setup ("attempting to reserve sink input path wire ... for nets
            // ...$holdbuf1$net and ...$holdbuf0$net").
            std::vector<PortRef> group;
            {
                PortRef own;
                own.cell = sink;
                own.port = t.sink_port;
                group.push_back(own);
            }
            pool<WireId> own_chain;
            for (WireId w : sink_chain(net, group.front()))
                own_chain.insert(w);
            const bool sink_has_a_wire = !own_chain.empty();
            if (sink_has_a_wire) {
                for (const auto &u : net->users) {
                    const bool is_the_sink_port = u.cell == sink && u.port == t.sink_port;
                    if (is_the_sink_port)
                        continue;
                    const bool user_is_placed = u.cell != nullptr && u.cell->bel != BelId();
                    const bool user_is_not_placed = !user_is_placed;
                    if (user_is_not_placed)
                        continue;
                    int shared_wires = 0;
                    for (WireId w : sink_chain(net, u))
                        shared_wires += own_chain.count(w);
                    const bool shares_a_wire = shared_wires > 0;
                    if (shares_a_wire)
                        group.push_back(u);
                }
            }
            for (const PortRef &pr : group) {
                pr.cell->disconnectPort(pr.port);
                pr.cell->connectPort(pr.port, buf_out);
            }
            companions += int(group.size()) - 1;

            // The buffer is a fabric consumer of the source, which an O5, a
            // carry sum or a 5FF Q can only reach through its position's one
            // output mux.  If the source's slice has no exit left (a 5FF whose
            // Q already uses it), the buffer would make an unroutable site:
            // leave this arc alone rather than hand it to the router.
            const bool source_is_placed = net->driver.cell->bel != BelId();
            const bool source_slice_has_no_exit_for_a_buffer =
                    source_is_placed && !isBelLocationValid(net->driver.cell->bel);
            if (source_slice_has_no_exit_for_a_buffer) {
                const bool holdfix_verbose = getenv("HOLDFIX_VERBOSE") != nullptr;
                if (holdfix_verbose)
                    log_info("Hold-fix: %s -> %s.%s left: the source's slice has no output mux free for a buffer\n",
                             ctx->nameOf(net), ctx->nameOf(sink), t.sink_port.c_str(ctx));
                for (const PortRef &pr : group) {
                    pr.cell->disconnectPort(pr.port);
                    pr.cell->connectPort(pr.port, net);
                }
                companions -= int(group.size()) - 1;
                buf->disconnectPort(id_A1);
                buf->disconnectPort(id_O6);
                ctx->cells.erase(buf->name);
                erase_net(buf_out);
                no_exit++;
                continue;
            }

            pending.push_back({buf, t.sink_cell, ctx->getBelLocation(sink->bel), group});
            touched_nets.insert(net->name);
            total_buffers++;
        }
        // 3. Place and reroute the feedthrough buffers (if any remained after
        //    detours).  Detours have already re-bound their routing directly.
        int placed = 0, failed = 0;
        pool<IdString> unbuffered_nets;   // nets whose buffer did not land
        if (!pending.empty()) {
            // Reindex and re-tag so get_tags() (used by bindBel ->
            // notifyBelChange and isBelLocationValid) sees the new cells.
            ctx->assignArchInfo();
            assign_cell_tags();

            // Undo one splice: reconnect the sink, and the ports moved with it,
            // to the original input net, and drop the buffer.
            auto undo_splice = [&](Pending &q) {
                NetInfo *orig = q.buf->getPort(id_A1);
                NetInfo *buf_out = q.buf->getPort(id_O6);
                q.buf->disconnectPort(id_A1);
                q.buf->disconnectPort(id_O6);
                for (const PortRef &pr : q.moved) {
                    const bool port_is_on_the_buffer = pr.cell->getPort(pr.port) == buf_out;
                    const bool port_is_not_on_the_buffer = !port_is_on_the_buffer;
                    if (port_is_not_on_the_buffer)
                        continue;
                    pr.cell->disconnectPort(pr.port);
                    const bool the_original_net_exists = orig != nullptr;
                    if (the_original_net_exists)
                        pr.cell->connectPort(pr.port, orig);
                }
                companions -= int(q.moved.size()) - 1;
                ctx->cells.erase(q.buf->name);
                if (buf_out)
                    erase_net(buf_out);
                // The net is as it was, so it is not one of the touched: a
                // net whose buffer never landed must not be ripped up.
                const bool the_sink_was_reconnected_to_a_net = (orig != nullptr);
                if (the_sink_was_reconnected_to_a_net)
                    unbuffered_nets.insert(orig->name);
            };

            // The sink's own slice must still be legal with its port on the
            // buffer's net.  A flop that took D straight from a LUT in its own
            // position now needs the position's X bypass, which the
            // position's 5FF, an F7/F8 select, a carry input or a LUT RAM
            // address may already hold: router2 then cannot reach the flop
            // ("Failed to route arc ... to ...DFFMUX_OUT").  The tags were
            // refreshed above, so ask the tile checker, and leave such an arc
            // unbuffered.
            // Check every sink first, then undo: an undo erases the buffer's
            // net, which the tags of other cells in the tile still point to
            // until the tags are rebuilt.
            // The ports moved with the sink are checked too: a companion can
            // sit in another position, whose state changes with its port.
            int sink_blocked = 0;
            std::vector<bool> sink_slice_is_illegal(pending.size(), false);
            for (size_t k = 0; k < pending.size(); k++) {
                for (const PortRef &pr : pending[k].moved) {
                    CellInfo *ci = pr.cell;
                    const bool port_is_in_a_logic_tile = ci != nullptr && ci->bel != BelId() && is_logic_tile(ci->bel);
                    if (!port_is_in_a_logic_tile)
                        continue;
                    update_logic_bel(ci->bel, ci);
                }
                for (const PortRef &pr : pending[k].moved) {
                    CellInfo *ci = pr.cell;
                    const bool port_is_in_a_logic_tile = ci != nullptr && ci->bel != BelId() && is_logic_tile(ci->bel);
                    const bool port_slice_is_illegal = port_is_in_a_logic_tile && !isBelLocationValid(ci->bel);
                    if (port_slice_is_illegal)
                        sink_slice_is_illegal[k] = true;
                }
            }
            std::vector<Pending> kept;
            for (size_t k = 0; k < pending.size(); k++) {
                const bool sink_slice_is_legal = !sink_slice_is_illegal[k];
                if (sink_slice_is_legal) {
                    kept.push_back(pending[k]);
                    continue;
                }
                const bool holdfix_verbose = getenv("HOLDFIX_VERBOSE") != nullptr;
                if (holdfix_verbose)
                    log_info("Hold-fix: %s left: its slice has no bypass free for a buffer's net\n",
                             pending[k].sink_cell.c_str(ctx));
                undo_splice(pending[k]);
                sink_blocked++;
            }
            pending.swap(kept);
            const bool some_sinks_were_left = sink_blocked != 0;
            if (some_sinks_were_left) {
                ctx->assignArchInfo();
                assign_cell_tags();
                for (auto &c : ctx->cells) {
                    CellInfo *ci = c.second.get();
                    const bool cell_is_in_a_logic_tile = ci->bel != BelId() && is_logic_tile(ci->bel);
                    if (cell_is_in_a_logic_tile)
                        update_logic_bel(ci->bel, ci);
                }
                log_warning("Hold-fix pass %d: %d arc(s) left unbuffered, their sink's slice has no bypass free.\n",
                            pass, sink_blocked);
            }

            // Place each buffer near its sink; on the rare failure, undo the
            // splice so the netlist stays consistent.
            for (auto &p : pending) {
                BelId bel = place_hold_buffer(p.buf, p.origin);
                const bool buffer_found_a_bel = bel != BelId();
                if (buffer_found_a_bel) {
                    placed++;
                    continue;
                }
                failed++;
                undo_splice(p);
            }
            for (IdString nn : unbuffered_nets) {
                bool still_buffered = false;
                for (auto &q : pending) {
                    const bool buffer_survived =
                            ctx->cells.count(q.buf->name) != 0 && q.buf->getPort(id_A1) != nullptr;
                    const bool buffer_still_feeds_this_net = buffer_survived && q.buf->getPort(id_A1)->name == nn;
                    if (buffer_still_feeds_this_net)
                        still_buffered = true;
                }
                const bool no_buffer_is_left_on_this_net = !still_buffered;
                if (no_buffer_is_left_on_this_net)
                    touched_nets.erase(nn);
            }
            const bool some_buffers_had_no_bel = failed != 0;
            if (some_buffers_had_no_bel)
                log_warning("Hold-fix pass %d: %d buffer(s) had no free LUT bel nearby, skipped.\n", pass, failed);
        }
        const bool some_arcs_were_left_unbuffered = no_exit != 0;
        if (some_arcs_were_left_unbuffered)
            log_warning("Hold-fix pass %d: %d arc(s) left unbuffered, their source's slice has no output mux free.\n",
                        pass, no_exit);
        // Only if a buffer actually landed: with none placed the netlist is
        // exactly as it was, and rerouting would move routing that is
        // already good -- in a replay, routing that was meant to be frozen.
        const bool a_buffer_was_placed = placed > 0;
        const bool some_net_was_touched = !touched_nets.empty();
        const bool a_reroute_is_warranted = a_buffer_was_placed && some_net_was_touched;
        if (a_reroute_is_warranted) {

            // Rip up only the touched source nets (minimal perturbation).  Each
            // buffer's input is a new sink on its source net, so rerouting just
            // those nets picks up the buffer arc while every other net keeps its
            // routing -- what keeps the pass convergent.  A full rip-up instead
            // re-routes the whole design and, because a buffer shifts its source
            // net's routing to its other sinks, churns fresh hold violations and
            // diverges (6 -> 38).  router2 still rips a pre-routed net locally if
            // a buffer arc overuses one of its wires (check_arc_routing's
            // curr_cong test), so congestion resolves without a global rip-up;
            // empty-tile placement keeps the new arcs clear of unresolvable
            // reserved-wire collisions, which is what deadlocked an earlier try.
            // ...plus the nets driven from the same tile as a touched net's
            // source: a touched net's only exit (a LUT5's O5 has one, the
            // slice's output mux) may be held by a neighbour's first-pass
            // route, which the incremental reroute cannot take back.  Locked
            // routes (a replay's reference) stay.
            pool<int> src_tiles;
            for (IdString nn : touched_nets) {
                const bool net_still_exists = ctx->nets.count(nn) != 0;
                const bool source_is_placed = net_still_exists && ctx->nets.at(nn)->driver.cell != nullptr &&
                                              ctx->nets.at(nn)->driver.cell->bel != BelId();
                if (source_is_placed)
                    src_tiles.insert(ctx->nets.at(nn)->driver.cell->bel.tile);
            }
            pool<IdString> ripup(touched_nets.begin(), touched_nets.end());
            for (auto &n : ctx->nets) {
                NetInfo *ni = n.second.get();
                const bool net_is_not_driven_from_a_touched_source_tile =
                        ni->driver.cell == nullptr || ni->driver.cell->bel == BelId() ||
                        src_tiles.count(ni->driver.cell->bel.tile) == 0;
                if (net_is_not_driven_from_a_touched_source_tile)
                    continue;
                bool net_carries_a_locked_route = false;
                for (auto &w : ni->wires) {
                    const bool wire_is_locked = w.second.strength >= STRENGTH_LOCKED;
                    if (wire_is_locked)
                        net_carries_a_locked_route = true;
                }
                const bool net_is_free_to_rip_up = !net_carries_a_locked_route;
                if (net_is_free_to_rip_up)
                    ripup.insert(n.first);
            }
            for (IdString nn : ripup) {
                if (!ctx->nets.count(nn))
                    continue;
                NetInfo *net = ctx->nets.at(nn).get();
                std::vector<WireId> wires;
                wires.reserve(net->wires.size());
                for (auto &w : net->wires)
                    wires.push_back(w.first);
                for (WireId w : wires)
                    ctx->unbindWire(w);
            }

            // Reroute (incremental: already-routed arcs are kept).  Reindex+
            // retag after any undo erasures so get_tags() stays valid.
            ctx->assignArchInfo();
            assign_cell_tags();
            // With --tmg-ripup, router2 also rips up every arc whose setup
            // slack is under 2 * getDelayEpsilon(), until iteration 1500. This
            // repair route only has to route the nets just unbound, so turn the
            // ripup off for this call, and only when it is on. Read the setting
            // as router2 does: router1's legality check stores it as the string
            // "0".
            auto tmg_found = ctx->idstring_str_to_idx->find("router/tmg_ripup");
            const bool tmg_ripup_key_exists = tmg_found != ctx->idstring_str_to_idx->end();
            const IdString tmg_ripup_key(tmg_ripup_key_exists ? tmg_found->second : 0);
            const bool tmg_ripup_is_set = tmg_ripup_key_exists && ctx->settings.count(tmg_ripup_key) != 0;
            const Property saved_tmg_ripup = tmg_ripup_is_set ? ctx->settings.at(tmg_ripup_key) : Property();
            const bool tmg_ripup_is_on =
                    tmg_ripup_is_set && ctx->setting<bool>("timing_driven") && ctx->setting<bool>("router/tmg_ripup");
            if (tmg_ripup_is_on) {
                ctx->settings[tmg_ripup_key] = Property(0);
                log_info("Hold-fix: timing ripup off for this repair route.\n");
            }
            pr_window_index_nets(); // the buffers moved sinks to new nets
            router2(ctx, rcfg);
            const bool restore_tmg_ripup = tmg_ripup_is_on;
            if (restore_tmg_ripup)
                ctx->settings[tmg_ripup_key] = saved_tmg_ripup;
        }

        // 4. Re-analyse.  Detours changed routing directly; feedthroughs via the
        //    reroute above.
        timing_analysis(ctx, true /*slack_histogram*/, true /*print_fmax*/, false /*print_path*/,
                        true /*warn_on_failure*/, true /*update_results*/);
        total_detours += detoured;
        const bool ports_moved_with_a_buffer = companions > 0;
        if (ports_moved_with_a_buffer)
            log_info("Hold-fix pass %d: %d port(s) moved onto a buffer with the arc whose wires they share.\n", pass,
                     companions);
        log_info("Hold-fix pass %d: %d detour(s), %d feedthrough buffer(s); %zu hold violation(s) remain.\n", pass,
                 detoured, placed, ctx->timing_result.min_delay_violations.size());
        total_placed += placed;
        bool pass_changed_nothing = detoured == 0 && placed == 0;
        if (pass_changed_nothing)
            break;
    }

    if (crossing_margin > 0) {
        int short_crossings = 0;
        for (const auto &a : register_arc_holds(crossing_margin))
            if (a.crosses_regions && a.slack < 0)
                short_crossings++;
        if (short_crossings > 0)
            log_info("Hold-fix: %d path(s) between clock regions still under %.3f ns of hold slack (not an error: "
                     "the margin is for Vivado's clock-path variation; -o hold-region-margin).\n",
                     short_crossings, crossing_ns);
    }
    bool anything_was_fixed = total_detours > 0 || total_placed > 0;
    if (anything_was_fixed) {
        log_info("Hold-fix: %d detour(s) + %d feedthrough buffer(s) total; %zu hold violation(s) remain.\n",
                 total_detours, total_placed, ctx->timing_result.min_delay_violations.size());

        // The timing analysis in Arch::route ran BEFORE this pass and flagged the
        // hold violations we have now fixed as a nonfatal error -- a sticky flag
        // that fails the run regardless of the fix.  Re-judge the finished design
        // so the exit status reflects the POST-fix state: a clean fix passes,
        // while a genuine setup failure (this analysis) or any residual hold
        // violation (report_hold_left: this analysis prints no paths, and only
        // the printed ones are errors) still fails.  This is what lets hold-fix
        // run without --timing-allow-fail and still surface real timing
        // failures.  The fmax is computed too: update_results replaces
        // ctx->timing_result, which --report reads, and without it the report
        // of a fixed design has an empty fmax.  postRoute calls
        // report_hold_left after its last timing analysis: re-binding the
        // permuted LUT inputs analyses the design again after this one.
        had_nonfatal_error = false;
        timing_analysis(ctx, false /*histogram*/, true /*fmax*/, false /*path*/, true /*warn_on_failure*/,
                        true /*update_results*/);
        hold_left_to_judge = true;
    }
}

NEXTPNR_NAMESPACE_END

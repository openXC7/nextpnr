/*
 *  nextpnr -- Next Generation Place and Route
 *
 *  Post-placement replication of merged flip-flops.
 *
 *  The synthesis merges equivalent flip-flops (same D, clock, enable, reset
 *  and initial value) into one and marks the survivor with MERGED_EQUIV, the
 *  names of those it absorbed.  That is right for area and for a placement
 *  that keeps the sinks together, and wrong when they end up far apart: on a
 *  4-lane kHeavyHash miner the four lanes' identical matrix registers became
 *  one bank fanning out to four compact lanes, and a quarter of the design's
 *  nets then crossed the die centre and routed one at a time.
 *
 *  So after placement each merged flip-flop is offered a split: its placed
 *  sinks are clustered (k-means on the tile grid, k up to one more than the
 *  number merged), and when the clusters' wirelength is well below the single
 *  net's, the flip-flop is copied once per extra cluster -- same D, clock,
 *  enable, reset and INIT, named <original>$dup<n> -- each copy taking its
 *  cluster's sinks and a free flip-flop site next to them.  The LVS checker
 *  knows a $dup copy stands for its original.  -o replicate-merged=off
 *  disables it.
 *
 *  Permission to use, copy, modify, and/or distribute this software for any
 *  purpose with or without fee is hereby granted, provided that the above
 *  copyright notice and this permission notice appear in all copies.
 */

#include <algorithm>
#include <cmath>
#include <limits>

#include "log.h"
#include "nextpnr.h"
#include "timing.h"
#include "xilinx.h"

#define HIMBAECHEL_CONSTIDS "uarch/xilinx/constids.inc"
#include "himbaechel_constids.h"

NEXTPNR_NAMESPACE_BEGIN

namespace {

struct Pt
{
    int x, y;
};

// Isotropic grid distance matching measured 7-series delay (~19 ps/tile in both X and Y)
int64_t hpwl(const std::vector<Pt> &pts)
{
    if (pts.empty())
        return 0;
    int x0 = pts[0].x, x1 = pts[0].x, y0 = pts[0].y, y1 = pts[0].y;
    for (auto &p : pts) {
        x0 = std::min(x0, p.x);
        x1 = std::max(x1, p.x);
        y0 = std::min(y0, p.y);
        y1 = std::max(y1, p.y);
    }
    return int64_t(x1 - x0) + (y1 - y0);
}

// k-means with farthest-point seeding; returns each point's cluster
std::vector<int> kmeans(const std::vector<Pt> &pts, int k, std::vector<Pt> &centres)
{
    centres.clear();
    centres.push_back(pts[0]);
    while (int(centres.size()) < k) {
        int64_t best = -1;
        Pt bp = pts[0];
        for (auto &p : pts) {
            int64_t d = std::numeric_limits<int64_t>::max();
            for (auto &c : centres)
                d = std::min<int64_t>(d, std::abs(p.x - c.x) + std::abs(p.y - c.y));
            if (d > best) {
                best = d;
                bp = p;
            }
        }
        centres.push_back(bp);
    }
    std::vector<int> assign(pts.size(), 0);
    for (int iter = 0; iter < 12; iter++) {
        bool changed = false;
        for (size_t i = 0; i < pts.size(); i++) {
            int bc = 0;
            int64_t bd = std::numeric_limits<int64_t>::max();
            for (int c = 0; c < k; c++) {
                int64_t d = std::abs(pts[i].x - centres[c].x) + std::abs(pts[i].y - centres[c].y);
                if (d < bd) {
                    bd = d;
                    bc = c;
                }
            }
            if (assign[i] != bc) {
                assign[i] = bc;
                changed = true;
            }
        }
        std::vector<int64_t> sx(k, 0), sy(k, 0), n(k, 0);
        for (size_t i = 0; i < pts.size(); i++) {
            sx[assign[i]] += pts[i].x;
            sy[assign[i]] += pts[i].y;
            n[assign[i]]++;
        }
        for (int c = 0; c < k; c++)
            if (n[c] > 0)
                centres[c] = Pt{int(sx[c] / n[c]), int(sy[c] / n[c])};
        if (!changed)
            break;
    }
    return assign;
}

} // namespace

void XilinxImpl::replicate_merged_ffs()
{
    // Opt-in: -o replicate=on (or 1)
    const std::string opt = ctx->args.options.count("replicate") ? ctx->args.options.at("replicate").as<std::string>() : "off";
    if (opt == "off" || opt == "0")
        return;
    if (opt != "on" && opt != "1")
        log_error("-o replicate=%s: expected on, 1, off or 0\n", opt.c_str());
    // named here, when the pass runs: not a constid, which would renumber every IdString made after it
    const IdString id_MERGED_EQUIV = ctx->id("MERGED_EQUIV");
    const int copy_cost = 24;          // HPWL a copy has to save to be worth a flip-flop and a net
    const size_t min_sinks = 4;
    const int search_radius = 40;      // tiles around a cluster's centre to look for a free site

    // Every placed flip-flop is a candidate: one the synthesis never merged
    // can have its sinks spread just as far.  The merge flag only raises how
    // many copies it may become (its pre-merge count); the rest get up to two.
    std::vector<CellInfo *> merged;
    size_t flagged = 0;
    for (auto &cell : ctx->cells) {
        CellInfo *ci = cell.second.get();
        if (ci->type != id_SLICE_FFX || ci->bel == BelId())
            continue;
        if (ci->belStrength > STRENGTH_STRONG || ci->cluster != ClusterId())
            continue;
        if (ci->attrs.count(id_MERGED_EQUIV))
            flagged++;
        merged.push_back(ci);
    }
    if (merged.empty())
        return;
    std::sort(merged.begin(), merged.end(), [](CellInfo *a, CellInfo *b) { return a->name < b->name; });

    struct Copy
    {
        CellInfo *cell;
        Pt centre;
        NetInfo *original_q;              // where its sinks came from, for rolling the split back
        std::vector<PortRef> taken_sinks; // the sinks moved onto the copy
    };
    std::vector<Copy> copies;
    int64_t saved = 0;
    int split = 0;
    for (CellInfo *ci : merged) {
        NetInfo *q = ci->getPort(id_Q);
        if (q == nullptr)
            continue;
        int absorbed = 2;
        if (ci->attrs.count(id_MERGED_EQUIV)) {
            const std::string names = ci->attrs.at(id_MERGED_EQUIV).as_string();
            absorbed = int(std::count(names.begin(), names.end(), ';')) + 1;
        }
        std::vector<PortRef> sinks;
        std::vector<Pt> pts;
        for (auto &usr : q->users) {
            if (usr.cell == nullptr || usr.cell->bel == BelId())
                continue;
            Loc l = ctx->getBelLocation(usr.cell->bel);
            sinks.push_back(usr);
            pts.push_back(Pt{l.x, l.y});
        }
        if (sinks.size() < min_sinks)
            continue;
        Loc here = ctx->getBelLocation(ci->bel);
        std::vector<Pt> all = pts;
        all.push_back(Pt{here.x, here.y});
        const int64_t single = hpwl(all);
        // A split has to buy a quarter of the net's wirelength, not just beat
        // it: clustering always finds something marginally shorter, and a
        // copy is a flip-flop, a site and a net.
        int best_k = 1, best_keep = 0;
        int64_t best_cost = single * 3 / 4;
        std::vector<int> best_assign;
        std::vector<Pt> best_centres;
        const int kmax = std::min(absorbed + 1, std::min(4, int(sinks.size())));
        for (int k = 2; k <= kmax; k++) {
            std::vector<Pt> centres;
            std::vector<int> assign = kmeans(pts, k, centres);
            // the biggest cluster keeps the original, which stays where it is; each copy sits by its cluster
            std::vector<int> csize(k, 0);
            for (int a : assign)
                csize[a]++;
            const int keep = int(std::max_element(csize.begin(), csize.end()) - csize.begin());
            int64_t cost = int64_t(k - 1) * copy_cost;
            for (int c = 0; c < k; c++) {
                std::vector<Pt> members;
                for (size_t i = 0; i < pts.size(); i++)
                    if (assign[i] == c)
                        members.push_back(pts[i]);
                if (members.empty())
                    continue;
                members.push_back(c == keep ? Pt{here.x, here.y} : centres[c]);
                cost += hpwl(members);
            }
            if (cost < best_cost) {
                best_cost = cost;
                best_k = k;
                best_keep = keep;
                best_assign = assign;
                best_centres = centres;
            }
        }
        if (best_k == 1)
            continue;
        best_cost = std::min(best_cost, single); // the saving below is against the whole net
        // the biggest cluster keeps the original (as costed above)
        std::vector<int> size(best_k, 0);
        for (int a : best_assign)
            size[a]++;
        const int keep = best_keep;
        int n = 0;
        for (int c = 0; c < best_k; c++) {
            if (c == keep || size[c] == 0)
                continue;
            // the next number whose cell and net names are both free (a netlist may have either already)
            do
                n++;
            while (ctx->cells.count(ctx->idf("%s$dup%d", ci->name.c_str(ctx), n)) ||
                   ctx->nets.count(ctx->idf("%s$dup%d$Q", ci->name.c_str(ctx), n)) ||
                   ctx->net_aliases.count(ctx->idf("%s$dup%d$Q", ci->name.c_str(ctx), n)));
            CellInfo *copy = ctx->createCell(ctx->idf("%s$dup%d", ci->name.c_str(ctx), n), id_SLICE_FFX);
            copy->params = ci->params;
            copy->attrs = ci->attrs;
            copy->attrs.erase(id_MERGED_EQUIV);
            // a new cell: a BEL the original was pinned to does not name the copy (such an original is bound at
            // STRENGTH_USER and not a candidate, so this is only defensive)
            copy->attrs.erase(id_BEL);
            copy->region = ci->region; // a copy keeps to the original's floorplan
            for (auto &port : ci->ports) {
                if (port.second.type == PORT_OUT)
                    copy->addOutput(port.first);
                else
                    copy->addInput(port.first);
                if (port.second.type != PORT_OUT && port.second.net != nullptr)
                    copy->connectPort(port.first, port.second.net);
            }
            NetInfo *nq = ctx->createNet(ctx->idf("%s$dup%d$Q", ci->name.c_str(ctx), n));
            copy->connectPort(id_Q, nq);
            Copy cp{copy, best_centres[c], q, {}};
            for (size_t i = 0; i < sinks.size(); i++) {
                if (best_assign[i] != c)
                    continue;
                sinks[i].cell->disconnectPort(sinks[i].port);
                sinks[i].cell->connectPort(sinks[i].port, nq);
                cp.taken_sinks.push_back(sinks[i]);
            }
            copies.push_back(cp);
        }
        split++;
        saved += single - best_cost;
    }
    if (copies.empty()) {
        log_info("replicate: %zu flip-flops (%zu merged by the synthesis), none worth splitting\n", merged.size(),
                 flagged);
        return;
    }
    // The new cells need their indices and legality tags before they can be placed
    ctx->assignArchInfo();
    assign_cell_tags();

    int placed = 0, undone = 0;
    for (auto &cp : copies) {
        const Region *region = cp.cell->region;
        BelId found;
        for (int r = 0; r <= search_radius && found == BelId(); r++) {
            for (int dx = -r; dx <= r && found == BelId(); dx++) {
                for (int dy = -r; dy <= r && found == BelId(); dy++) {
                    if (std::max(std::abs(dx), std::abs(dy)) != r)
                        continue;
                    int x = cp.centre.x + dx, y = cp.centre.y + dy;
                    if (x < 0 || y < 0 || x >= ctx->getGridDimX() || y >= ctx->getGridDimY())
                        continue;
                    for (BelId bel : ctx->getBelsByTile(x, y)) {
                        if (ctx->getBelType(bel) != id_SLICE_FFX || !ctx->checkBelAvail(bel))
                            continue;
                        if (region != nullptr && region->constr_bels && !region->bels.count(bel))
                            continue;
                        ctx->bindBel(bel, cp.cell, STRENGTH_WEAK);
                        // The copy is one more load on each net it reads, and a load can make its driver's
                        // slice illegal: an F7 mux that fed only the flip-flop beside it now has to leave
                        // the slice through the output mux, which a 5LUT's O5 may hold (two of four runs of
                        // one netlist then failed with an arc that could not be routed).
                        bool legal = ctx->isBelLocationValid(bel);
                        for (auto &port : cp.cell->ports) {
                            if (!legal)
                                break;
                            NetInfo *in = port.second.type == PORT_IN ? port.second.net : nullptr;
                            CellInfo *drv = in != nullptr ? in->driver.cell : nullptr;
                            if (drv == nullptr || drv->bel == BelId() || !is_logic_tile(drv->bel))
                                continue;
                            notifyBelChange(drv->bel, drv); // its tile is judged again
                            legal = ctx->isBelLocationValid(drv->bel);
                        }
                        if (legal) {
                            found = bel;
                            break;
                        }
                        ctx->unbindBel(bel);
                    }
                }
            }
        }
        if (found == BelId()) {
            // No site near the cluster: this copy was not worth having.  Its
            // sinks go back to the original, whose placement is still legal,
            // and the copy and its net disappear.
            log_warning("replicate: no free flip-flop site within %d tiles of (%d,%d) for '%s'; keeping the "
                        "original\n",
                        search_radius, cp.centre.x, cp.centre.y, ctx->nameOf(cp.cell));
            for (auto &sink : cp.taken_sinks) {
                sink.cell->disconnectPort(sink.port);
                sink.cell->connectPort(sink.port, cp.original_q);
            }
            IdString copy_name = cp.cell->name;
            NetInfo *nq = cp.cell->getPort(id_Q);
            // ...and whatever else reads the copy by now: the copy of a flip-flop fed straight from this
            // one took its D from this net when it was made, and is in nobody's list of sinks
            std::vector<PortRef> late_readers;
            for (auto &usr : nq->users)
                late_readers.push_back(usr);
            for (auto &usr : late_readers) {
                usr.cell->disconnectPort(usr.port);
                usr.cell->connectPort(usr.port, cp.original_q);
            }
            std::vector<CellInfo *> drivers; // their tiles were judged with the copy as a load
            for (auto &port : cp.cell->ports) {
                if (port.second.net == nullptr)
                    continue;
                CellInfo *drv = port.second.type == PORT_IN ? port.second.net->driver.cell : nullptr;
                if (drv != nullptr && drv->bel != BelId() && is_logic_tile(drv->bel))
                    drivers.push_back(drv);
                cp.cell->disconnectPort(port.first);
            }
            for (CellInfo *drv : drivers)
                notifyBelChange(drv->bel, drv);
            ctx->net_aliases.erase(nq->name); // createNet made it its own alias
            ctx->nets.erase(nq->name);
            ctx->cells.erase(copy_name);
            undone++;
            continue;
        }
        placed++;
    }
    if (undone > 0) {
        // The legality tags were made while the undone copies still had their sinks: they name nets that
        // are gone
        ctx->assignArchInfo();
        assign_cell_tags();
    }
    log_info("replicate: %d of %zu flip-flops (%zu merged by the synthesis) split into %d copies%s, wirelength down "
             "by %lld\n",
             split, merged.size(), flagged, placed, undone ? stringf(" (%d undone, no site)", undone).c_str() : "",
             (long long)saved);
}

int XilinxImpl::replicate_critical_drivers(int max_drivers)
{
    const bool tmdriv = ctx->setting<bool>("timing_driven");
    const std::string opt = ctx->args.options.count("replicate-critical")
                                    ? ctx->args.options.at("replicate-critical").as<std::string>()
                                    : (tmdriv ? "on" : "off");
    if (opt == "off" || opt == "0")
        return 0;
    if (opt != "on" && opt != "1")
        log_error("-o replicate-critical=%s: expected on, 1, off or 0\n", opt.c_str());

    constexpr delay_t NO_TIME = std::numeric_limits<delay_t>::max();
    constexpr delay_t TARGET_SLACK_PS = 1000;     // fanout >= 8: replicate when slack < +1.0 ns
    constexpr delay_t HIGH_FO_SLACK_PS = 1500;    // fanout >= 24: account for RC + tree routing overhead
    constexpr delay_t WIDE_HIGH_FO_SLACK_PS = 2500; // fanout >= 24 & span >= 40: wide-span bus/CE nets
    constexpr delay_t ULTRA_FO_SLACK_PS = 2200;   // fanout >= 64: severe RC + routing-tree delay not in predictDelay
    constexpr delay_t SPLIT_LUT_SLACK_PS = 1500;  // fanout 2..7 critical LUT with wide span (>= 32): split cone
    constexpr int MIN_FANOUT = 8;
    constexpr int HIGH_FANOUT = 16;
    constexpr int ULTRA_FANOUT = 64;
    constexpr int ALWAYS_SPLIT_FANOUT = 128;      // fanout >= 128: always split spatially regardless of predicted slack
    constexpr int MIN_SPAN = 18;
    constexpr int SPLIT_LUT_MIN_SPAN = 24;
    constexpr int ULTRA_MIN_SPAN = 12;
    int total_lut_cells = 0, total_lut6_bels = 0;
    for (const auto &cell : ctx->cells)
        if (cell.second->type == id_SLICE_LUTX)
            total_lut_cells++;
    for (BelId b : ctx->getBels()) {
        if (ctx->getBelType(b) == id_SLICE_LUTX && (ctx->getBelLocation(b).z & 0xF) == BEL_6LUT)
            total_lut6_bels++;
    }
    const int true_free_luts = std::max(0, total_lut6_bels - total_lut_cells);
    const int MAX_DRIVERS_TO_SPLIT =
            (max_drivers > 0) ? std::min(max_drivers, std::max(16, true_free_luts / 80))
                              : std::min(std::max(128, int(ctx->cells.size() / 90)), std::max(64, true_free_luts / 40));
    constexpr delay_t MIN_SAVING_PS = 150;
    constexpr delay_t HIGH_FO_MIN_SAVING_PS = 100;
    constexpr delay_t SPLIT_LUT_MIN_SAVING_PS = 300;
    constexpr delay_t ULTRA_MIN_SAVING_PS = 80;
    constexpr int SEARCH_RADIUS = 24;

    auto est_fanout_rc = [](int fo) -> delay_t {
        if (fo <= 1)
            return 0;
        return delay_t(65.0 * (std::sqrt(double(fo)) - 1.0));
    };

    TimingAnalyser tmg(ctx);
    tmg.setup_only = true;
    tmg.with_clock_skew = false; // clocks are not routed yet; avoid fake fabric BUFG delay skew
    tmg.setup();

    delay_t global_wns = NO_TIME;
    for (auto &cell : ctx->cells) {
        delay_t a, s;
        for (auto &p : cell.second->ports)
            if (p.second.type == PORT_IN && p.second.net != nullptr &&
                tmg.get_arrival_slack(CellPortKey(cell.first, p.first), a, s))
                global_wns = std::min(global_wns, s);
    }

    auto is_eligible = [&](const CellInfo *ci, IdString &out_port) -> bool {
        if (ci->bel == BelId() || ci->belStrength > STRENGTH_STRONG)
            return false;
        if (ci->type == id_SLICE_FFX) {
            // Any placed FF can be cloned into a standalone FF reading the same D/CK/CE/SR while
            // leaving the original FF untouched inside its cluster (LUTFF, CARRY4, LUT6_2, etc.).
            if (!ci->constr_children.empty())
                return false;
            out_port = id_Q;
            return true;
        }
        if (ci->type == id_SLICE_LUTX) {
            // Allow standalone LUTs as well as plain O6-only LUTs inside clusters (e.g. 2-cell LUTFF,
            // CARRY4 S-LUT, or MUXF7 input LUT): the original LUT remains untouched in its cluster
            // (retaining all same-tile and same-cluster sinks) while standalone copies serve off-tile loads.
            if (ci->attrs.count(id_X_LUT_AS_SRL) || ci->attrs.count(id_X_LUT_AS_DRAM))
                return false;
            for (const auto &p : ci->ports)
                if (p.second.type == PORT_OUT && p.first != id_O6 && p.second.net != nullptr)
                    return false;
            out_port = id_O6;
            return true;
        }
        return false;
    };

    struct CandDriver
    {
        delay_t adj_slack; // worst_slack minus estimated fanout RC penalty
        delay_t worst_slack;
        int fanout;
        CellInfo *cell;
        IdString out_port;
    };
    std::vector<CandDriver> candidates;
    for (auto &cell : ctx->cells) {
        CellInfo *ci = cell.second.get();
        IdString out_port;
        if (!is_eligible(ci, out_port))
            continue;
        NetInfo *net = ci->getPort(out_port);
        if (net == nullptr)
            continue;
        const int fo = int(net->users.entries());
        const bool small_lut_split = (ci->type == id_SLICE_LUTX && fo >= 2 && fo < MIN_FANOUT);
        if (fo < MIN_FANOUT && !small_lut_split)
            continue;
        delay_t net_wns = NO_TIME;
        std::vector<Pt> pts;
        Loc hl = ctx->getBelLocation(ci->bel);
        pts.push_back(Pt{hl.x, hl.y});
        for (const auto &usr : net->users) {
            if (usr.cell == nullptr || usr.cell->bel == BelId())
                continue;
            Loc l = ctx->getBelLocation(usr.cell->bel);
            pts.push_back(Pt{l.x, l.y});
            delay_t a, s;
            if (tmg.get_arrival_slack(CellPortKey(usr), a, s))
                net_wns = std::min(net_wns, s);
        }
        const int64_t net_span = hpwl(pts);
        const int min_span =
                small_lut_split ? SPLIT_LUT_MIN_SPAN : ((fo >= ULTRA_FANOUT) ? ULTRA_MIN_SPAN : MIN_SPAN);
        if (net_wns == NO_TIME || net_span < min_span)
            continue;
        if (small_lut_split) {
            if (net_wns >= SPLIT_LUT_SLACK_PS)
                continue;
            // Cap split-cone LUT priority boost so wide high-fanout CE/control nets always sort first
            candidates.push_back(
                    CandDriver{net_wns - std::min<delay_t>(300, delay_t(net_span * 5)), net_wns, fo, ci, out_port});
            continue;
        } else if (fo < ALWAYS_SPLIT_FANOUT) {
            const delay_t fo_thresh =
                    (fo >= ULTRA_FANOUT)
                            ? ULTRA_FO_SLACK_PS
                            : ((fo >= HIGH_FANOUT) ? (net_span >= 30 ? WIDE_HIGH_FO_SLACK_PS : HIGH_FO_SLACK_PS)
                                                   : TARGET_SLACK_PS);
            if (net_wns >= fo_thresh)
                continue;
        }
        const delay_t span_prio = (fo >= HIGH_FANOUT) ? std::min<delay_t>(400, delay_t(net_span * 4)) : 0;
        candidates.push_back(CandDriver{net_wns - est_fanout_rc(fo) - span_prio, net_wns, fo, ci, out_port});
    }
    if (candidates.empty())
        return 0;
    std::sort(candidates.begin(), candidates.end(), [](const CandDriver &a, const CandDriver &b) {
        return a.adj_slack != b.adj_slack ? a.adj_slack < b.adj_slack : a.cell->name < b.cell->name;
    });

    // Pre-pass: if any candidate FF's D pin is driven by a BEL_5LUT (standalone or 2-cell LUTFF),
    // promote that driver to a nearby free BEL_6LUT / (BEL_6LUT, BEL_FF) BEFORE creating any copies,
    // while every tile is 100% legal! This prevents tile-level OUTMUX interference when multiple
    // replicated FFs share a CLB tile (e.g. an address counter bus like s_rp_r[0..4] or l_wp[0..4]).
    auto cell_min_slack = [&](const CellInfo *c) -> delay_t {
        delay_t mn = NO_TIME;
        for (const auto &p : c->ports) {
            if (p.second.net == nullptr || p.first == id_CK)
                continue;
            delay_t a = 0, s = NO_TIME;
            if (tmg.get_arrival_slack(CellPortKey(c->name, p.first), a, s))
                mn = std::min(mn, s);
        }
        return mn;
    };

    auto try_relocate_5lut = [&](CellInfo *l5, bool check_vacated, BelId extra_check_bel) -> bool {
        if (l5 == nullptr || l5->type != id_SLICE_LUTX || l5->bel == BelId() || !is_logic_tile(l5->bel))
            return false;
        const Loc dloc = ctx->getBelLocation(l5->bel);
        if ((dloc.z & 0xF) != BEL_5LUT || l5->belStrength > STRENGTH_STRONG)
            return false;
        const int max_r = (cell_min_slack(l5) < 800) ? 4 : 14;
        // Standalone BEL_5LUT -> move to a free BEL_6LUT
        if (l5->cluster == ClusterId() && l5->constr_children.empty()) {
            const BelId old_b = l5->bel;
            const PlaceStrength old_s = l5->belStrength;
            ctx->unbindBel(old_b);
            bool ok = false;
            if ((!check_vacated || ctx->isBelLocationValid(old_b)) &&
                (extra_check_bel == BelId() || ctx->isBelLocationValid(extra_check_bel))) {
                for (int r = 0; r <= max_r && !ok; r++) {
                    for (int dx = -r; dx <= r && !ok; dx++) {
                        for (int dy = -r; dy <= r && !ok; dy++) {
                            if (std::max(std::abs(dx), std::abs(dy)) != r)
                                continue;
                            int x = dloc.x + dx, y = dloc.y + dy;
                            if (x < 0 || y < 0 || x >= ctx->getGridDimX() || y >= ctx->getGridDimY())
                                continue;
                            for (BelId b : ctx->getBelsByTile(x, y)) {
                                if (ctx->getBelType(b) != id_SLICE_LUTX || !ctx->checkBelAvail(b) ||
                                    !l5->testRegion(b) || (ctx->getBelLocation(b).z & 0xF) != BEL_6LUT)
                                    continue;
                                ctx->bindBel(b, l5, old_s);
                                if (ctx->isBelLocationValid(b) &&
                                    (extra_check_bel == BelId() || ctx->isBelLocationValid(extra_check_bel))) {
                                    ok = true;
                                    break;
                                }
                                ctx->unbindBel(b);
                            }
                        }
                    }
                }
            }
            if (!ok)
                ctx->bindBel(old_b, l5, old_s);
            return ok;
        }
        // 2-cell LUTFF root on BEL_5LUT -> move to (BEL_6LUT, BEL_FF) or detach pair to move LUT onto BEL_6LUT
        if (l5->cluster == l5->name && l5->constr_children.size() == 1) {
            CellInfo *ch = l5->constr_children.front();
            if (ch->type == id_SLICE_FFX && ch->bel != BelId() && ch->belStrength <= STRENGTH_STRONG) {
                const BelId old_lb = l5->bel, old_fb = ch->bel;
                const PlaceStrength old_ls = l5->belStrength, old_fs = ch->belStrength;
                ctx->unbindBel(old_lb);
                ctx->unbindBel(old_fb);
                bool ok = false;
                if ((!check_vacated || ctx->isBelLocationValid(old_lb)) &&
                    (extra_check_bel == BelId() || ctx->isBelLocationValid(extra_check_bel))) {
                    const int lutff_r = std::min(max_r, (cell_min_slack(ch) < 800) ? 4 : 14);
                    for (int r = 0; r <= lutff_r && !ok; r++) {
                        for (int dx = -r; dx <= r && !ok; dx++) {
                            for (int dy = -r; dy <= r && !ok; dy++) {
                                if (std::max(std::abs(dx), std::abs(dy)) != r)
                                    continue;
                                int x = dloc.x + dx, y = dloc.y + dy;
                                if (x < 0 || y < 0 || x >= ctx->getGridDimX() || y >= ctx->getGridDimY())
                                    continue;
                                for (BelId b : ctx->getBelsByTile(x, y)) {
                                    if (ctx->getBelType(b) != id_SLICE_LUTX || !ctx->checkBelAvail(b) ||
                                        !l5->testRegion(b))
                                        continue;
                                    Loc bl = ctx->getBelLocation(b);
                                    if ((bl.z & 0xF) != BEL_6LUT)
                                        continue;
                                    bl.z = (bl.z & ~0xF) | BEL_FF;
                                    BelId fb = ctx->getBelByLocation(bl);
                                    if (fb == BelId() || !ctx->checkBelAvail(fb) || !ch->testRegion(fb))
                                        continue;
                                    ctx->bindBel(b, l5, old_ls);
                                    ctx->bindBel(fb, ch, old_fs);
                                    if (ctx->isBelLocationValid(b) &&
                                        (extra_check_bel == BelId() || ctx->isBelLocationValid(extra_check_bel))) {
                                        ok = true;
                                        break;
                                    }
                                    ctx->unbindBel(fb);
                                    ctx->unbindBel(b);
                                }
                            }
                        }
                    }
                    // Fallback: detach the LUTFF pair, keep FF legally in place, move only the LUT to BEL_6LUT
                    if (!ok) {
                        ctx->bindBel(old_fb, ch, old_fs);
                        if (extra_check_bel == BelId() || ctx->isBelLocationValid(extra_check_bel)) {
                            for (int r = 0; r <= std::min(max_r, 10) && !ok; r++) {
                                for (int dx = -r; dx <= r && !ok; dx++) {
                                    for (int dy = -r; dy <= r && !ok; dy++) {
                                        if (std::max(std::abs(dx), std::abs(dy)) != r)
                                            continue;
                                        int x = dloc.x + dx, y = dloc.y + dy;
                                        if (x < 0 || y < 0 || x >= ctx->getGridDimX() || y >= ctx->getGridDimY())
                                            continue;
                                        for (BelId b : ctx->getBelsByTile(x, y)) {
                                            if (ctx->getBelType(b) != id_SLICE_LUTX || !ctx->checkBelAvail(b) ||
                                                !l5->testRegion(b) || (ctx->getBelLocation(b).z & 0xF) != BEL_6LUT)
                                                continue;
                                            ctx->bindBel(b, l5, old_ls);
                                            if (ctx->isBelLocationValid(b) && ctx->isBelLocationValid(old_fb) &&
                                                (extra_check_bel == BelId() ||
                                                 ctx->isBelLocationValid(extra_check_bel))) {
                                                l5->cluster = ClusterId();
                                                l5->constr_children.clear();
                                                ch->cluster = ClusterId();
                                                ch->constr_x = ch->constr_y = ch->constr_z = 0;
                                                ch->constr_abs_z = false;
                                                ok = true;
                                                break;
                                            }
                                            ctx->unbindBel(b);
                                        }
                                    }
                                }
                            }
                        }
                        if (!ok)
                            ctx->unbindBel(old_fb);
                    }
                }
                if (!ok) {
                    ctx->bindBel(old_lb, l5, old_ls);
                    ctx->bindBel(old_fb, ch, old_fs);
                }
                return ok;
            }
        }
        return false;
    };

    auto try_relocate_conflicting_driver = [&](CellInfo *drv, bool check_vacated) -> bool {
        if (drv == nullptr || drv->bel == BelId() || !is_logic_tile(drv->bel))
            return false;
        const Loc dloc = ctx->getBelLocation(drv->bel);
        const int dz = dloc.z & 0xF;
        // Case 1 & 2: drv itself is a BEL_5LUT (standalone or 2-cell LUTFF)
        if (drv->type == id_SLICE_LUTX && dz == BEL_5LUT) {
            if (try_relocate_5lut(drv, check_vacated, BelId()))
                return true;
        }
        // Case 2b: drv itself is a standalone BEL_FF2 -> move to a free BEL_FF
        if (drv->type == id_SLICE_FFX && dz == BEL_FF2 && drv->cluster == ClusterId() &&
            drv->constr_children.empty() && drv->belStrength <= STRENGTH_STRONG) {
            const BelId old_b = drv->bel;
            const PlaceStrength old_s = drv->belStrength;
            ctx->unbindBel(old_b);
            bool ok = false;
            if (!check_vacated || ctx->isBelLocationValid(old_b)) {
                const int ff_r = (cell_min_slack(drv) < 800) ? 4 : 12;
                for (int r = 0; r <= ff_r && !ok; r++) {
                    for (int dx = -r; dx <= r && !ok; dx++) {
                        for (int dy = -r; dy <= r && !ok; dy++) {
                            if (std::max(std::abs(dx), std::abs(dy)) != r)
                                continue;
                            int x = dloc.x + dx, y = dloc.y + dy;
                            if (x < 0 || y < 0 || x >= ctx->getGridDimX() || y >= ctx->getGridDimY())
                                continue;
                            for (BelId b : ctx->getBelsByTile(x, y)) {
                                if (ctx->getBelType(b) != id_SLICE_FFX || !ctx->checkBelAvail(b) ||
                                    !drv->testRegion(b) || (ctx->getBelLocation(b).z & 0xF) != BEL_FF)
                                    continue;
                                ctx->bindBel(b, drv, old_s);
                                if (ctx->isBelLocationValid(b)) {
                                    ok = true;
                                    break;
                                }
                                ctx->unbindBel(b);
                            }
                        }
                    }
                }
            }
            if (!ok)
                ctx->bindBel(old_b, drv, old_s);
            if (ok)
                return true;
        }
        // Case 3: Another occupant (BEL_FF2 or BEL_5LUT, standalone or LUTFF) in drv's subslice(s)
        // holds OUTMUX. CARRY4 spans 4 subslices in its half-tile; BEL_F8MUX exits via subslice +1.
        int eighths[4] = {};
        int n_eighths = 0;
        if (drv->type == id_CARRY4) {
            const int base = ((dloc.z >> 6) & 1) * 4;
            for (int k = 0; k < 4; k++)
                eighths[n_eighths++] = base + k;
        } else if (drv->type == id_SELMUX2_1 && dz == BEL_F8MUX) {
            eighths[n_eighths++] = (dloc.z >> 4) + 1;
        } else {
            eighths[n_eighths++] = (dloc.z >> 4);
        }
        for (int ei = 0; ei < n_eighths; ei++) {
            const int e = eighths[ei];
            // 3a: standalone BEL_FF2 in this subslice -> move to a free BEL_FF
            Loc ff2_loc = dloc;
            ff2_loc.z = (e << 4) | BEL_FF2;
            BelId ff2_bel = ctx->getBelByLocation(ff2_loc);
            CellInfo *ff2 = (ff2_bel != BelId()) ? ctx->getBoundBelCell(ff2_bel) : nullptr;
            if (ff2 != nullptr && ff2 != drv && ff2->type == id_SLICE_FFX && ff2->cluster == ClusterId() &&
                ff2->constr_children.empty() && ff2->belStrength <= STRENGTH_STRONG) {
                const PlaceStrength old_s = ff2->belStrength;
                ctx->unbindBel(ff2_bel);
                bool ok = false;
                notifyBelChange(drv->bel, drv);
                if (ctx->isBelLocationValid(drv->bel)) {
                    const int ff2_r = (cell_min_slack(ff2) < 800) ? 4 : 12;
                    for (int r = 0; r <= ff2_r && !ok; r++) {
                        for (int dx = -r; dx <= r && !ok; dx++) {
                            for (int dy = -r; dy <= r && !ok; dy++) {
                                if (std::max(std::abs(dx), std::abs(dy)) != r)
                                    continue;
                                int x = dloc.x + dx, y = dloc.y + dy;
                                if (x < 0 || y < 0 || x >= ctx->getGridDimX() || y >= ctx->getGridDimY())
                                    continue;
                                for (BelId b : ctx->getBelsByTile(x, y)) {
                                    if (ctx->getBelType(b) != id_SLICE_FFX || !ctx->checkBelAvail(b) ||
                                        !ff2->testRegion(b))
                                        continue;
                                    if ((ctx->getBelLocation(b).z & 0xF) != BEL_FF)
                                        continue;
                                    ctx->bindBel(b, ff2, old_s);
                                    if (ctx->isBelLocationValid(b) && ctx->isBelLocationValid(drv->bel)) {
                                        ok = true;
                                        break;
                                    }
                                    ctx->unbindBel(b);
                                }
                            }
                        }
                    }
                }
                if (ok)
                    return true;
                ctx->bindBel(ff2_bel, ff2, old_s);
                notifyBelChange(drv->bel, drv);
            }
            // 3b: BEL_5LUT (standalone or 2-cell LUTFF) in this subslice -> promote/detach onto BEL_6LUT
            Loc l5_loc = dloc;
            l5_loc.z = (e << 4) | BEL_5LUT;
            BelId l5_bel = ctx->getBelByLocation(l5_loc);
            CellInfo *l5 = (l5_bel != BelId()) ? ctx->getBoundBelCell(l5_bel) : nullptr;
            if (l5 != nullptr && l5 != drv && try_relocate_5lut(l5, false, drv->bel))
                return true;
        }
        return false;
    };

    {
        pool<IdString> pre_promoted;
        for (size_t idx = 0; idx < candidates.size() && idx < size_t(MAX_DRIVERS_TO_SPLIT * 2); idx++) {
            CellInfo *ci = candidates[idx].cell;
            for (const auto &p : ci->ports) {
                if (p.second.type != PORT_IN || p.second.net == nullptr || p.first == id_CK)
                    continue;
                CellInfo *drv = p.second.net->driver.cell;
                if (drv != nullptr && drv->type == id_SLICE_LUTX && drv->bel != BelId() &&
                    (ctx->getBelLocation(drv->bel).z & 0xF) == BEL_5LUT && pre_promoted.insert(drv->name).second) {
                    try_relocate_conflicting_driver(drv, true);
                }
            }
        }
    }

    const IdString id_MERGED_EQUIV = ctx->id("MERGED_EQUIV");
    struct CopyInArc
    {
        IdString pin;
        Loc src_loc;
        IdString src_pin;
        delay_t src_arrival;
        delay_t comb_delay;
        delay_t required;
        int orig_fo = 1;
    };
    struct CopyOutArc
    {
        Loc dst_loc;
        IdString dst_pin;
        delay_t required;
    };
    struct Copy
    {
        CellInfo *orig;
        CellInfo *cell;
        IdString out_port;
        Pt target;
        NetInfo *original_net;
        std::vector<PortRef> taken_sinks;
        std::vector<CopyInArc> in_arcs;
        std::vector<CopyOutArc> out_arcs;
        delay_t in_floor = -NO_TIME;
    };
    std::vector<Copy> copies;
    pool<IdString> created_nets;
    int drivers_split = 0;

    for (const auto &cd : candidates) {
        if (drivers_split >= MAX_DRIVERS_TO_SPLIT)
            break;
        CellInfo *ci = cd.cell;
        // Skip drivers whose inputs already depend on an unplaced copy created earlier in this batch
        bool reads_new_net = false;
        for (const auto &p : ci->ports)
            if (p.second.type == PORT_IN && p.second.net != nullptr && created_nets.count(p.second.net->name)) {
                reads_new_net = true;
                break;
            }
        if (reads_new_net)
            continue;
        NetInfo *net = ci->getPort(cd.out_port);
        if (net == nullptr)
            continue;
        const Loc here = ctx->getBelLocation(ci->bel);
        const bool is_lut = (ci->type == id_SLICE_LUTX);

        // Gather input timing constraints of this driver
        std::vector<CopyInArc> in_arcs;
        Loc crit_in_loc = here;
        delay_t worst_in_arr = std::numeric_limits<delay_t>::min();
        delay_t orig_in_slack = NO_TIME;
        delay_t ff_out_arr = 0;
        if (!is_lut) {
            delay_t os;
            if (!tmg.get_arrival_slack(CellPortKey(ci->name, cd.out_port), ff_out_arr, os))
                continue;
        }
        for (const auto &p : ci->ports) {
            if (p.second.type != PORT_IN || p.second.net == nullptr || p.first == id_CK)
                continue;
            CellInfo *d = p.second.net->driver.cell;
            if (d == nullptr || d->bel == BelId())
                continue;
            delay_t sa, ss;
            if (!tmg.get_arrival_slack(CellPortKey(d->name, p.second.net->driver.port), sa, ss))
                continue;
            delay_t ca, cs;
            if (!tmg.get_arrival_slack(CellPortKey(ci->name, p.first), ca, cs))
                continue;
            orig_in_slack = std::min(orig_in_slack, cs);
            CopyInArc ia;
            ia.pin = p.first;
            ia.src_loc = ctx->getBelLocation(d->bel);
            ia.src_pin = p.second.net->driver.port;
            ia.src_arrival = sa;
            ia.comb_delay = 0;
            ia.required = ca + cs;
            ia.orig_fo = int(p.second.net->users.entries());
            if (is_lut) {
                DelayQuad dq;
                if (ctx->getCellDelay(ci, p.first, id_O6, dq))
                    ia.comb_delay = dq.maxDelay();
                const delay_t arr = sa + predictDelay(ia.src_loc, ia.src_pin, here, p.first) + ia.comb_delay;
                if (arr > worst_in_arr) {
                    worst_in_arr = arr;
                    crit_in_loc = ia.src_loc;
                }
            } else {
                // For FF, track tightest input pin
                if (cs < 0 || worst_in_arr == std::numeric_limits<delay_t>::min()) {
                    worst_in_arr = -cs;
                    crit_in_loc = ia.src_loc;
                }
            }
            in_arcs.push_back(ia);
        }

        // Group all movable sinks by tile (x, y) so same-tile (5LUT, 6LUT) input sharing,
        // SLICEM RAM32X1D address sharing, and half-slice FF CE/SR control sets ALWAYS move together.
        // Sinks in the driver's own tile stay on the original driver to preserve local intra-slice routes.
        struct SinkInfo
        {
            PortRef ref;
            Loc loc;
            delay_t required;
            delay_t slack;
            bool timed;
        };
        struct TileGroup
        {
            Pt pt;
            delay_t min_slack = NO_TIME;
            std::vector<SinkInfo> sinks;
        };
        dict<int64_t, size_t> tile_map;
        std::vector<TileGroup> all_tiles;
        int total_sinks = 0;
        int movable_sinks = 0;
        for (const auto &usr : net->users) {
            if (usr.cell == nullptr || usr.cell->bel == BelId())
                continue;
            total_sinks++;
            if (usr.port == id_CK || usr.port == id_WCLK)
                continue;
            Loc l = ctx->getBelLocation(usr.cell->bel);
            if ((l.x == here.x && l.y == here.y) ||
                (ci->cluster != ClusterId() && usr.cell->cluster == ci->cluster))
                continue; // keep same-tile and same-cluster sinks on the original driver
            delay_t ua = 0, us = NO_TIME;
            bool timed = tmg.get_arrival_slack(CellPortKey(usr), ua, us);
            const int64_t key = (int64_t(l.x) << 20) | int64_t(l.y);
            size_t idx;
            auto it = tile_map.find(key);
            if (it == tile_map.end()) {
                idx = all_tiles.size();
                tile_map[key] = idx;
                all_tiles.push_back(TileGroup{Pt{l.x, l.y}, NO_TIME, {}});
            } else {
                idx = it->second;
            }
            all_tiles[idx].sinks.push_back(SinkInfo{usr, l, timed ? (ua + us) : NO_TIME, us, timed});
            if (timed)
                all_tiles[idx].min_slack = std::min(all_tiles[idx].min_slack, us);
            movable_sinks++;
        }
        if (all_tiles.empty() || (total_sinks >= MIN_FANOUT && movable_sinks < 2))
            continue;

        const bool small_lut_split = (is_lut && total_sinks < MIN_FANOUT);
        const bool ultra_fo = (total_sinks >= ULTRA_FANOUT);
        std::vector<Pt> all_pts;
        all_pts.reserve(all_tiles.size() + 1);
        all_pts.push_back(Pt{here.x, here.y});
        for (const auto &tg : all_tiles)
            all_pts.push_back(tg.pt);
        const int64_t full_span = hpwl(all_pts);
        const delay_t sink_thresh =
                small_lut_split
                        ? SPLIT_LUT_SLACK_PS
                        : (ultra_fo ? ULTRA_FO_SLACK_PS
                                    : ((total_sinks >= HIGH_FANOUT)
                                               ? (full_span >= 30 ? WIDE_HIGH_FO_SLACK_PS : HIGH_FO_SLACK_PS)
                                               : TARGET_SLACK_PS));

        // Select tile groups to split:
        // - For ultra-high fanout (>= 64), partition ALL movable tile groups spatially so fanout drops sharply.
        // - Otherwise, select tile groups containing at least one sink below sink_thresh (bringing all sinks
        //   in those tiles together).
        std::vector<TileGroup *> sel_tiles;
        int sel_sink_count = 0;
        for (auto &tg : all_tiles) {
            if (ultra_fo || (tg.min_slack != NO_TIME && tg.min_slack < sink_thresh)) {
                sel_tiles.push_back(&tg);
                sel_sink_count += int(tg.sinks.size());
            }
        }
        if (sel_tiles.empty())
            continue;

        std::vector<Pt> fpts;
        fpts.reserve(sel_tiles.size());
        for (const TileGroup *tg : sel_tiles)
            fpts.push_back(tg->pt);
        const int fspan = int(hpwl(fpts));

        int k = 1;
        if (ultra_fo) {
            if (sel_sink_count >= 256)
                k = std::min(24, std::max(4, (sel_sink_count + 27) / 28));
            else
                k = std::min(8, std::max(3, (sel_sink_count + 23) / 24));
            k = std::min(k, int(sel_tiles.size()));
        } else if (small_lut_split) {
            if (sel_tiles.size() >= 2 && fspan >= SPLIT_LUT_MIN_SPAN)
                k = 2;
        } else if (total_sinks >= HIGH_FANOUT) {
            if (sel_tiles.size() >= 2 && sel_sink_count >= 4 && fspan >= 18)
                k = std::min(4, std::max(2, (sel_sink_count + 7) / 8));
            k = std::min(k, int(sel_tiles.size()));
        } else {
            if (sel_tiles.size() >= 2 && sel_sink_count >= 4 && fspan >= 30)
                k = 2;
            if (sel_tiles.size() >= 3 && sel_sink_count >= 12 && fspan >= 60)
                k = 3;
            k = std::min(k, int(sel_tiles.size()));
        }

        std::vector<Pt> centres;
        std::vector<int> assign(sel_tiles.size(), 0);
        if (k > 1) {
            assign = kmeans(fpts, k, centres);
        } else {
            int64_t sx = 0, sy = 0, wt = 0;
            for (const TileGroup *tg : sel_tiles) {
                int64_t w = int64_t(tg->sinks.size());
                sx += int64_t(tg->pt.x) * w;
                sy += int64_t(tg->pt.y) * w;
                wt += w;
            }
            centres.push_back(Pt{int(sx / std::max<int64_t>(1, wt)), int(sy / std::max<int64_t>(1, wt))});
        }

        // Leave the cluster closest to the original driver on the original driver if all movable sinks
        // were selected (or always for ultra-high fanout so original keeps its local cluster).
        int skip_cluster = -1;
        if ((ultra_fo || sel_sink_count == total_sinks) && k > 1) {
            int64_t best_d = std::numeric_limits<int64_t>::max();
            for (int c = 0; c < k; c++) {
                int64_t d = std::abs(centres[c].x - here.x) + std::abs(centres[c].y - here.y);
                if (d < best_d) {
                    best_d = d;
                    skip_cluster = c;
                }
            }
        } else if (sel_sink_count == total_sinks && k == 1) {
            continue; // timing_move can move the original cell itself
        }

        // Evaluate worst output slack (and, for FFs, separate input slack on D/CE/SR!) at cand_pt.
        // An FF's D input and Q output belong to two separate clock cycles: spending spare D slack
        // (keeping in_s >= safe floor) to cut a 512-fanout Q net's RC + span is a pure win!
        auto eval_cluster_slack = [&](int c, Pt cand_pt, delay_t &out_in_s, delay_t &out_out_s) -> delay_t {
            Loc cloc(cand_pt.x, cand_pt.y, 0);
            delay_t in_worst = NO_TIME, out_worst = NO_TIME;
            if (is_lut) {
                delay_t arr = std::numeric_limits<delay_t>::min();
                for (const auto &ia : in_arcs)
                    arr = std::max(arr, ia.src_arrival + predictDelay(ia.src_loc, ia.src_pin, cloc, ia.pin) +
                                                ia.comb_delay);
                if (arr == std::numeric_limits<delay_t>::min()) {
                    out_in_s = out_out_s = NO_TIME;
                    return NO_TIME;
                }
                for (size_t i = 0; i < sel_tiles.size(); i++) {
                    if (assign[i] != c)
                        continue;
                    for (const auto &si : sel_tiles[i]->sinks) {
                        if (!si.timed)
                            continue;
                        delay_t d = predictDelay(cloc, cd.out_port, si.loc, si.ref.port);
                        out_worst = std::min(out_worst, si.required - (arr + d));
                    }
                }
                out_in_s = out_worst;
                out_out_s = out_worst;
                return out_worst;
            } else {
                const int extra_copies = std::max(1, k - (skip_cluster >= 0 ? 1 : 0));
                for (const auto &ia : in_arcs) {
                    delay_t d = predictDelay(ia.src_loc, ia.src_pin, cloc, ia.pin);
                    if (ia.pin == id_D)
                        d += std::max<delay_t>(0, est_fanout_rc(ia.orig_fo + extra_copies) - est_fanout_rc(ia.orig_fo));
                    in_worst = std::min(in_worst, ia.required - (ia.src_arrival + d));
                }
                for (size_t i = 0; i < sel_tiles.size(); i++) {
                    if (assign[i] != c)
                        continue;
                    for (const auto &si : sel_tiles[i]->sinks) {
                        if (!si.timed)
                            continue;
                        delay_t d = predictDelay(cloc, cd.out_port, si.loc, si.ref.port);
                        out_worst = std::min(out_worst, si.required - (ff_out_arr + d));
                    }
                }
                out_in_s = in_worst;
                out_out_s = out_worst;
                return std::min(in_worst, out_worst);
            }
        };

        const delay_t orig_rc = est_fanout_rc(total_sinks);
        const delay_t req_saving =
                small_lut_split
                        ? SPLIT_LUT_MIN_SAVING_PS
                        : (ultra_fo ? ULTRA_MIN_SAVING_PS
                                    : ((total_sinks >= HIGH_FANOUT) ? HIGH_FO_MIN_SAVING_PS : MIN_SAVING_PS));
        // Never allow a copy's placement to degrade global WNS or create a new tight input path!
        const delay_t wns_floor =
                (global_wns != NO_TIME) ? std::min<delay_t>(global_wns, delay_t(250)) : delay_t(250);
        const delay_t in_floor =
                (orig_in_slack != NO_TIME) ? std::min<delay_t>(wns_floor, orig_in_slack) : wns_floor;
        // For FFs, balance D-input slack and Q-output slack smoothly: cap D-input credit at
        // FF_IN_SAFE_PS (+1.50 ns) and maximize min(min(in_s, FF_IN_SAFE_PS), out_s) with no
        // artificial cliff, so a clone always lands at the timing-balanced point between D and Q.
        constexpr delay_t FF_IN_SAFE_PS = 1500;

        int made_for_driver = 0;
        int dup_idx = 0;
        for (int c = 0; c < k; c++) {
            if (c == skip_cluster)
                continue;
            std::vector<PortRef> cluster_sinks;
            delay_t orig_c_slack = NO_TIME;
            for (size_t i = 0; i < sel_tiles.size(); i++) {
                if (assign[i] != c)
                    continue;
                for (const auto &si : sel_tiles[i]->sinks) {
                    cluster_sinks.push_back(si.ref);
                    if (si.timed)
                        orig_c_slack = std::min(orig_c_slack, si.slack);
                }
            }
            if (cluster_sinks.empty() || orig_c_slack == NO_TIME)
                continue;

            // Sample midpoint candidates between critical input and cluster centroid (and centroid itself).
            // For high-fanout LUT copies (>= 8 sinks), prefer sitting closer to the sink cluster when
            // predicted path slack is flat along the Manhattan box, so the multi-sink output net stays
            // short and compact rather than camping on the input driver 40 tiles away.
            auto score_pt = [&](Pt p, delay_t &in_s, delay_t &out_s) -> delay_t {
                eval_cluster_slack(c, p, in_s, out_s);
                if (out_s == NO_TIME)
                    return std::numeric_limits<delay_t>::min();
                if (!is_lut && in_s != NO_TIME)
                    return std::min(std::min(in_s, FF_IN_SAFE_PS), out_s);
                if (is_lut && cluster_sinks.size() >= 8) {
                    const int dist_c = std::abs(p.x - centres[c].x) + std::abs(p.y - centres[c].y);
                    return out_s - delay_t(4 * dist_c);
                }
                return out_s;
            };
            Pt best_pt = centres[c];
            delay_t best_in_s = NO_TIME, best_out_s = NO_TIME;
            delay_t best_score = score_pt(best_pt, best_in_s, best_out_s);
            for (int frac = 0; frac <= 8; frac++) {
                Pt p{(crit_in_loc.x * frac + centres[c].x * (8 - frac)) / 8,
                     (crit_in_loc.y * frac + centres[c].y * (8 - frac)) / 8};
                delay_t is_c = NO_TIME, os_c = NO_TIME;
                delay_t sc = score_pt(p, is_c, os_c);
                if (sc > best_score) {
                    best_score = sc;
                    best_pt = p;
                    best_in_s = is_c;
                    best_out_s = os_c;
                }
            }
            const delay_t rc_gain = std::max<delay_t>(0, orig_rc - est_fanout_rc(int(cluster_sinks.size())));
            if (best_out_s == NO_TIME || best_out_s + rc_gain < orig_c_slack + req_saving)
                continue;
            // Never allow a copy placement to worsen global WNS or create a tight input path
            if (best_in_s != NO_TIME && best_in_s < in_floor)
                continue;
            if (!is_lut && best_in_s != NO_TIME && best_in_s < std::min<delay_t>(orig_c_slack, delay_t(500)))
                continue;
            if (is_lut && best_out_s < std::min<delay_t>(orig_c_slack - 100, 200))
                continue;

            // Only assign a TileGroup to this copy if it does not move the tile significantly farther
            // away than the original driver (prevents pulling an outlier sink 40+ rows off-course).
            std::vector<PortRef> filtered_sinks;
            filtered_sinks.reserve(cluster_sinks.size());
            const int64_t dist_slack = ultra_fo ? 6 : 2;
            for (size_t i = 0; i < sel_tiles.size(); i++) {
                if (assign[i] != c)
                    continue;
                const Pt tpt = sel_tiles[i]->pt;
                const int64_t d_new = std::abs(tpt.x - best_pt.x) + std::abs(tpt.y - best_pt.y);
                const int64_t d_old = std::abs(tpt.x - here.x) + std::abs(tpt.y - here.y);
                if (d_new <= d_old + dist_slack) {
                    for (const auto &si : sel_tiles[i]->sinks)
                        filtered_sinks.push_back(si.ref);
                }
            }
            if (filtered_sinks.empty())
                continue;
            cluster_sinks.swap(filtered_sinks);

            do
                dup_idx++;
            while (ctx->cells.count(ctx->idf("%s$tdup%d", ci->name.c_str(ctx), dup_idx)) ||
                   ctx->nets.count(ctx->idf("%s$tdup%d$O", ci->name.c_str(ctx), dup_idx)) ||
                   ctx->net_aliases.count(ctx->idf("%s$tdup%d$O", ci->name.c_str(ctx), dup_idx)));

            CellInfo *copy = ctx->createCell(ctx->idf("%s$tdup%d", ci->name.c_str(ctx), dup_idx), ci->type);
            copy->params = ci->params;
            copy->attrs = ci->attrs;
            copy->attrs.erase(id_MERGED_EQUIV);
            copy->attrs.erase(id_BEL);
            copy->region = ci->region;
            for (const auto &port : ci->ports) {
                if (port.second.type == PORT_OUT)
                    copy->addOutput(port.first);
                else
                    copy->addInput(port.first);
                if (port.second.type != PORT_OUT && port.second.net != nullptr)
                    copy->connectPort(port.first, port.second.net);
            }
            NetInfo *nout = ctx->createNet(ctx->idf("%s$tdup%d$O", ci->name.c_str(ctx), dup_idx));
            created_nets.insert(nout->name);
            copy->connectPort(cd.out_port, nout);

            Copy cp{ci, copy, cd.out_port, best_pt, net, {}, in_arcs, {},
                    (best_in_s != NO_TIME) ? std::min<delay_t>(in_floor, best_in_s - 80) : -NO_TIME};
            for (auto &sink : cluster_sinks) {
                sink.cell->disconnectPort(sink.port);
                sink.cell->connectPort(sink.port, nout);
                cp.taken_sinks.push_back(sink);
                delay_t ua = 0, us = NO_TIME;
                if (is_lut && sink.cell != nullptr && sink.cell->bel != BelId() &&
                    tmg.get_arrival_slack(CellPortKey(sink), ua, us))
                    cp.out_arcs.push_back(CopyOutArc{ctx->getBelLocation(sink.cell->bel), sink.port, ua + us});
            }
            copies.push_back(std::move(cp));
            made_for_driver++;
        }
        if (made_for_driver > 0)
            drivers_split++;
    }

    if (copies.empty())
        return 0;

    ctx->assignArchInfo();
    assign_cell_tags();

    // Verify EVERY logic tile touched by sink rewiring is still 100% legal; revert any illegal sink tile.
    bool reverted_any_sink = false;
    for (auto &cp : copies) {
        dict<int, std::vector<size_t>> tile_sinks;
        for (size_t i = 0; i < cp.taken_sinks.size(); i++) {
            const auto &sk = cp.taken_sinks[i];
            if (sk.cell != nullptr && sk.cell->bel != BelId() && is_logic_tile(sk.cell->bel))
                tile_sinks[sk.cell->bel.tile].push_back(i);
        }
        pool<size_t> bad_idx;
        for (const auto &kv : tile_sinks) {
            const auto &rep = cp.taken_sinks[kv.second.front()];
            notifyBelChange(rep.cell->bel, rep.cell);
            if (!ctx->isBelLocationValid(rep.cell->bel)) {
                for (size_t idx : kv.second) {
                    const auto &sk = cp.taken_sinks[idx];
                    sk.cell->disconnectPort(sk.port);
                    sk.cell->connectPort(sk.port, cp.original_net);
                    bad_idx.insert(idx);
                }
                reverted_any_sink = true;
            }
        }
        if (!bad_idx.empty()) {
            std::vector<PortRef> kept;
            kept.reserve(cp.taken_sinks.size() - bad_idx.size());
            for (size_t i = 0; i < cp.taken_sinks.size(); i++)
                if (!bad_idx.count(i))
                    kept.push_back(cp.taken_sinks[i]);
            cp.taken_sinks.swap(kept);
        }
    }
    if (reverted_any_sink) {
        ctx->assignArchInfo();
        assign_cell_tags();
        for (auto &cp : copies)
            for (const auto &sk : cp.taken_sinks)
                if (sk.cell != nullptr && sk.cell->bel != BelId() && is_logic_tile(sk.cell->bel))
                    notifyBelChange(sk.cell->bel, sk.cell);
    }

    // O(1) cell_tag refresh for a single touched cell (avoids full-chip assign_cell_tags on every undo)
    auto refresh_single_tag = [&](CellInfo *ci) {
        if (ci == nullptr || ci->flat_index < 0 || size_t(ci->flat_index) >= cell_tags.size())
            return;
        auto &ct = cell_tags.at(ci->flat_index);
        if (ci->type == id_SLICE_LUTX) {
            ct.lut.input_count = 0;
            for (IdString a : {id_A1, id_A2, id_A3, id_A4, id_A5, id_A6}) {
                NetInfo *pn = ci->getPort(a);
                if (pn != nullptr)
                    ct.lut.input_sigs[ct.lut.input_count++] = pn;
            }
            for (int i = ct.lut.input_count; i < 6; i++)
                ct.lut.input_sigs[i] = nullptr;
            ct.lut.di1_net = ci->getPort(id_DI1);
            ct.lut.di2_net = ci->getPort(id_DI2);
            ct.lut.wclk = ci->getPort(id_CLK);
            ct.lut.we = ci->getPort(id_WE);
            const IdString addr_msb_sigs[] = {id_WA7, id_WA8, id_WA9};
            for (int i = 0; i < 3; i++)
                ct.lut.address_msb[i] = ci->getPort(addr_msb_sigs[i]);
            ct.lut.only_drives_carry = false;
            if (ci->cluster != ClusterId() && ct.lut.output_count > 0 && ct.lut.output_sigs[0] != nullptr &&
                ct.lut.output_sigs[0]->users.entries() == 1) {
                const PortRef &reader = *ct.lut.output_sigs[0]->users.begin();
                ct.lut.only_drives_carry =
                        (reader.cell->type == id_CARRY4 && reader.cell->cluster == ci->cluster &&
                         reader.port != id_CYINIT && reader.port != id_CIN);
            }
        } else if (ci->type == id_SLICE_FFX) {
            ct.ff.d = ci->getPort(id_D);
            ct.ff.clk = ci->getPort(id_CK);
            ct.ff.ce = ci->getPort(id_CE);
            ct.ff.sr = ci->getPort(id_SR);
        }
    };

    std::vector<IdString> dead_copy_cells;
    std::vector<IdString> dead_copy_nets;
    int placed = 0, undone = 0, undone_sink = 0, undone_drv = 0, undone_site = 0;
    for (auto &cp : copies) {
        BelId found;
        bool had_drv_fail = false;
        if (!cp.taken_sinks.empty()) {
            const Region *region = cp.cell->region;
            const bool is_lut = (cp.cell->type == id_SLICE_LUTX);
            const bool needs_a6 = is_lut && (cp.cell->getPort(id_A6) != nullptr);
            // Check input drivers' slice validity once up front; if a BEL_5LUT/OUTMUX conflict
            // blocks the copy, try promoting the driver or moving a conflicting standalone BEL_FF2.
            bool drivers_legal = true;
            if (cp.orig != nullptr && cp.orig->bel != BelId() && is_logic_tile(cp.orig->bel)) {
                refresh_single_tag(cp.orig);
                notifyBelChange(cp.orig->bel, cp.orig);
                if (!ctx->isBelLocationValid(cp.orig->bel)) {
                    drivers_legal = false;
                    had_drv_fail = true;
                }
            }
            for (auto &port : cp.cell->ports) {
                if (!drivers_legal)
                    break;
                NetInfo *in = port.second.type == PORT_IN ? port.second.net : nullptr;
                CellInfo *drv = in != nullptr ? in->driver.cell : nullptr;
                if (drv == nullptr || drv->bel == BelId() || !is_logic_tile(drv->bel))
                    continue;
                refresh_single_tag(drv);
                notifyBelChange(drv->bel, drv);
                if (!ctx->isBelLocationValid(drv->bel)) {
                    if (!try_relocate_conflicting_driver(drv, false)) {
                        drivers_legal = false;
                        had_drv_fail = true;
                        if (ctx->verbose)
                            log_info("    replicate-critical: drv fail on copy %s (port %s, drv %s type %s z=%d cluster=%s)\n",
                                     ctx->nameOf(cp.cell), port.first.c_str(ctx), ctx->nameOf(drv),
                                     drv->type.c_str(ctx), ctx->getBelLocation(drv->bel).z & 0xF,
                                     drv->cluster == ClusterId() ? "-" : drv->cluster.c_str(ctx));
                        break;
                    }
                }
            }
            const bool cap_density = (ctx->cells.size() > 25000);
            for (int r = 0; drivers_legal && r <= SEARCH_RADIUS && found == BelId(); r++) {
                for (int dx = -r; dx <= r && found == BelId(); dx++) {
                    for (int dy = -r; dy <= r && found == BelId(); dy++) {
                        if (std::max(std::abs(dx), std::abs(dy)) != r)
                            continue;
                        int x = cp.target.x + dx, y = cp.target.y + dy;
                        if (x < 0 || y < 0 || x >= ctx->getGridDimX() || y >= ctx->getGridDimY())
                            continue;
                        int used_luts = 0, used_ffs = 0;
                        std::vector<BelId> tile_bels;
                        for (BelId bel : ctx->getBelsByTile(x, y)) {
                            const IdString bt = ctx->getBelType(bel);
                            if (cap_density && !ctx->checkBelAvail(bel)) {
                                if (bt == id_SLICE_LUTX)
                                    used_luts++;
                                else if (bt == id_SLICE_FFX)
                                    used_ffs++;
                            }
                            if (bt != cp.cell->type || !ctx->checkBelAvail(bel))
                                continue;
                            if (region != nullptr && region->constr_bels && !region->bels.count(bel))
                                continue;
                            if (is_lut) {
                                const int bz = ctx->getBelLocation(bel).z & 0xF;
                                if (bz != BEL_6LUT && (needs_a6 || bz != BEL_5LUT))
                                    continue;
                            }
                            tile_bels.push_back(bel);
                        }
                        if (cap_density && ((is_lut && used_luts >= (r <= 4 ? 6 : 5)) ||
                                            (!is_lut && used_ffs >= (r <= 4 ? 7 : 6))))
                            continue;
                        if (is_lut) {
                            std::stable_sort(tile_bels.begin(), tile_bels.end(), [&](BelId a, BelId b) {
                                return (ctx->getBelLocation(a).z & 0xF) < (ctx->getBelLocation(b).z & 0xF);
                            });
                        }
                        for (BelId bel : tile_bels) {
                            if (r > 1 && !cp.in_arcs.empty() && cp.in_floor > -NO_TIME / 2) {
                                const Loc bl = ctx->getBelLocation(bel);
                                if (!is_lut) {
                                    delay_t act_in = NO_TIME;
                                    for (const auto &ia : cp.in_arcs) {
                                        delay_t d = predictDelay(ia.src_loc, ia.src_pin, bl, ia.pin);
                                        act_in = std::min(act_in, ia.required - (ia.src_arrival + d));
                                    }
                                    if (act_in < cp.in_floor)
                                        continue;
                                } else if (!cp.out_arcs.empty()) {
                                    delay_t arr = std::numeric_limits<delay_t>::min();
                                    for (const auto &ia : cp.in_arcs)
                                        arr = std::max(arr, ia.src_arrival +
                                                                    predictDelay(ia.src_loc, ia.src_pin, bl, ia.pin) +
                                                                    ia.comb_delay);
                                    delay_t act_out = NO_TIME;
                                    for (const auto &oa : cp.out_arcs)
                                        act_out = std::min(act_out,
                                                           oa.required -
                                                                   (arr + predictDelay(bl, cp.out_port, oa.dst_loc,
                                                                                       oa.dst_pin)));
                                    if (act_out < cp.in_floor)
                                        continue;
                                }
                            }
                            ctx->bindBel(bel, cp.cell, STRENGTH_WEAK);
                            if (ctx->isBelLocationValid(bel)) {
                                found = bel;
                                break;
                            }
                            ctx->unbindBel(bel);
                        }
                    }
                }
            }
        }
        if (found == BelId()) {
            if (cp.taken_sinks.empty())
                undone_sink++;
            else if (had_drv_fail)
                undone_drv++;
            else
                undone_site++;
            for (auto &sink : cp.taken_sinks) {
                sink.cell->disconnectPort(sink.port);
                sink.cell->connectPort(sink.port, cp.original_net);
                refresh_single_tag(sink.cell);
            }
            IdString copy_name = cp.cell->name;
            NetInfo *nout = cp.cell->getPort(cp.out_port);
            std::vector<PortRef> late_readers;
            if (nout != nullptr)
                for (auto &usr : nout->users)
                    late_readers.push_back(usr);
            for (auto &usr : late_readers) {
                usr.cell->disconnectPort(usr.port);
                usr.cell->connectPort(usr.port, cp.original_net);
                refresh_single_tag(usr.cell);
            }
            std::vector<CellInfo *> drivers;
            for (auto &port : cp.cell->ports) {
                if (port.second.net == nullptr)
                    continue;
                CellInfo *drv = port.second.type == PORT_IN ? port.second.net->driver.cell : nullptr;
                if (drv != nullptr && drv->bel != BelId() && is_logic_tile(drv->bel))
                    drivers.push_back(drv);
                cp.cell->disconnectPort(port.first);
            }
            refresh_single_tag(cp.cell);
            for (CellInfo *drv : drivers) {
                refresh_single_tag(drv);
                notifyBelChange(drv->bel, drv);
            }
            if (cp.orig != nullptr && cp.orig->bel != BelId() && is_logic_tile(cp.orig->bel)) {
                refresh_single_tag(cp.orig);
                notifyBelChange(cp.orig->bel, cp.orig);
            }
            // Defer erase until after the loop so no cell_tags entry ever sees a freed NetInfo,
            // avoiding O(N_cells) assignArchInfo()+assign_cell_tags() per undone copy.
            if (nout != nullptr)
                dead_copy_nets.push_back(nout->name);
            dead_copy_cells.push_back(copy_name);
            for (const auto &sink : cp.taken_sinks)
                if (sink.cell != nullptr && sink.cell->bel != BelId() && is_logic_tile(sink.cell->bel))
                    notifyBelChange(sink.cell->bel, sink.cell);
            for (const auto &usr : late_readers)
                if (usr.cell != nullptr && usr.cell->bel != BelId() && is_logic_tile(usr.cell->bel))
                    notifyBelChange(usr.cell->bel, usr.cell);
            undone++;
            continue;
        }
        placed++;
    }
    for (IdString nn : dead_copy_nets) {
        ctx->net_aliases.erase(nn);
        ctx->nets.erase(nn);
    }
    for (IdString cn : dead_copy_cells)
        ctx->cells.erase(cn);
    ctx->assignArchInfo();
    assign_cell_tags();
    // Final safety rollback: if any placed copy shares an input driver or original driver whose
    // tile became invalid (e.g. CARRY4 S-LUT only_drives_carry transition), undo that copy cleanly.
    std::vector<IdString> post_dead_cells, post_dead_nets;
    for (auto &cp : copies) {
        if (cp.cell == nullptr || !ctx->cells.count(cp.cell->name) || cp.cell->bel == BelId())
            continue;
        bool bad = false;
        if (cp.orig != nullptr && cp.orig->bel != BelId() && is_logic_tile(cp.orig->bel)) {
            notifyBelChange(cp.orig->bel, cp.orig);
            if (!ctx->isBelLocationValid(cp.orig->bel))
                bad = true;
        }
        for (auto &port : cp.cell->ports) {
            if (bad)
                break;
            NetInfo *in = port.second.type == PORT_IN ? port.second.net : nullptr;
            CellInfo *drv = in != nullptr ? in->driver.cell : nullptr;
            if (drv != nullptr && drv->bel != BelId() && is_logic_tile(drv->bel)) {
                notifyBelChange(drv->bel, drv);
                if (!ctx->isBelLocationValid(drv->bel))
                    bad = true;
            }
        }
        if (!bad)
            continue;
        ctx->unbindBel(cp.cell->bel);
        NetInfo *nout = cp.cell->getPort(cp.out_port);
        std::vector<PortRef> readers;
        if (nout != nullptr)
            for (auto &usr : nout->users)
                readers.push_back(usr);
        for (auto &usr : readers) {
            usr.cell->disconnectPort(usr.port);
            usr.cell->connectPort(usr.port, cp.original_net);
        }
        for (auto &port : cp.cell->ports)
            if (port.second.net != nullptr)
                cp.cell->disconnectPort(port.first);
        if (nout != nullptr)
            post_dead_nets.push_back(nout->name);
        post_dead_cells.push_back(cp.cell->name);
        placed--;
        undone++;
        undone_drv++;
    }
    if (!post_dead_cells.empty()) {
        for (IdString nn : post_dead_nets) {
            ctx->net_aliases.erase(nn);
            ctx->nets.erase(nn);
        }
        for (IdString cn : post_dead_cells)
            ctx->cells.erase(cn);
        ctx->assignArchInfo();
        assign_cell_tags();
    }
    // Final invariant check across all placed copy tiles and original drivers
    for (size_t ti = 0; ti < tile_status.size(); ti++) {
        auto &ts = tile_status[ti];
        if (!ts.lts)
            continue;
        for (int z = 0; z < 128; z++) {
            CellInfo *c = ts.lts->cells[z];
            if (c != nullptr && c->bel != BelId()) {
                notifyBelChange(c->bel, c);
                if (!ctx->isBelLocationValid(c->bel))
                    log_warning("replicate-critical: tile %zu still invalid after placement (cell %s)\n", ti,
                                ctx->nameOf(c));
                break;
            }
        }
    }
    log_info("replicate-critical: %d critical high-fanout drivers split into %d copies%s\n", drivers_split, placed,
             undone ? stringf(" (%d undone: %d sink, %d drv, %d site)", undone, undone_sink, undone_drv, undone_site)
                              .c_str()
                    : "");
    return placed;
}

NEXTPNR_NAMESPACE_END

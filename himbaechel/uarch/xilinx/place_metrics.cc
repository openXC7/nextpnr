/*
 *  nextpnr -- Next Generation Place and Route
 *
 *  A figure of merit for a placement, from the placement and the timing graph alone (-o place-metrics=<file>).
 *
 *  The post-placement Fmax estimate sums predicted delays along the paths that are critical under those predictions.
 *  What it does not say is how the critical paths lie on the device: whether their cells follow one another from the
 *  start of the path to its end, or sit in clusters far apart with the path crossing between them.  The second kind
 *  of placement routes much worse than its estimate (long hops on high-fanout nets through the congested middle),
 *  and these numbers measure it:
 *
 *    1. Path detour ratio.  For each of the N worst paths (one per endpoint, the latest-arriving path into it), the
 *       sum over its connections of the driver-to-sink Manhattan distance in tiles, over the Manhattan distance from
 *       the path's first cell to its last (at least 4).  1 is a path laid out in a line; 4 crosses its own span four
 *       times.  Also the excess in tiles (sum less the end-to-end distance), and the number of direction reversals
 *       (successive hops of 10 tiles or more in one axis going opposite ways).
 *    2. Critical wire length.  The total driver-to-sink distance, and the count, of the connections whose slack is
 *       within 5%, 10% and 20% of the clock period of the worst slack; and, as a measure that does not move with
 *       each placement's own worst slack, of those with slack below fixed fractions of the period.
 *    3. Long hops.  The connections on the N worst paths longer than 50 tiles, and the longest.
    4. Congestion against wire capacity.  Each net's wire demand is estimated from its bounding box (RUDY: the
       horizontal wire, q(n) x (width - 1), spread evenly over the box, and the vertical likewise, q(n) the
       Steiner/HPWL ratio for n pins, Cheng's table) and summed over bins of B x B tiles (-o place-metrics-bin, 6:
       a hex length).  A bin's supply is its INT (switchbox) tiles times one switchbox's wire, in tile crossings per
       direction, counted from the 7-series INT tile: singles, doubles, quads, hexes, straight and diagonal, and a
       share of the long lines.  Input pins likewise against the switchbox's input muxes.  Reported: the
       distribution of demand / supply over the bins, the bins above 80% and 100%, the overflow (demand above
       supply, as a share of all demand), the hottest bins, and the congestion the critical connections cross (the
       mean utilisation over each critical connection's box).  -o place-metrics-heat=<file> writes every bin.
    5. Legality.  Logic tiles the slice rules refuse (zero for a legal placement).
 *
 *  Nothing here changes the design.  With -o place-metrics-arcs=<file> every timed connection is also written, one
 *  per line, for analysis outside, and with -o place-metrics-hops=<file> every hop of the N paths; with -o arc-delays=<file> as well, the predicted delay and slack of each connection
 *  are kept and written beside the routed ones after routing.
 *
 *  Permission to use, copy, modify, and/or distribute this software for any
 *  purpose with or without fee is hereby granted, provided that the above
 *  copyright notice and this permission notice appear in all copies.
 */

#include <algorithm>
#include <map>
#include <cmath>
#include <cstdio>
#include <fstream>

#include "log.h"
#include "place_fom.h"
#include "nextpnr.h"
#include "timing.h"
#include "util.h"

#include "extra_data.h"
#include "xilinx.h"

#define HIMBAECHEL_CONSTIDS "uarch/xilinx/constids.inc"
#include "himbaechel_constids.h"

NEXTPNR_NAMESPACE_BEGIN

namespace {

struct Hop
{
    const NetInfo *net;
    const CellInfo *driver, *sink;
    IdString sink_port;
    Loc from, to;
    int dist;
    int fanout;
    delay_t est, slack;
};

struct Path
{
    const CellInfo *start = nullptr, *end = nullptr;
    IdString end_port;
    delay_t arrival = 0, slack = 0, route = 0;
    std::vector<Hop> hops; // from the start of the path to its end
    int wire = 0, span = 0, excess = 0, reversals = 0, longest = 0;
    double detour = 0;
};

int manhattan(const Loc &a, const Loc &b) { return std::abs(a.x - b.x) + std::abs(a.y - b.y); }

double median_of(std::vector<double> v)
{
    if (v.empty())
        return 0;
    std::sort(v.begin(), v.end());
    return v.size() % 2 ? v[v.size() / 2] : 0.5 * (v[v.size() / 2 - 1] + v[v.size() / 2]);
}

} // namespace

// The wire supply of each tile for a congestion estimate (the placement metric's section 4, and HeAP's
// congestion map): per 7-series switchbox (INT_L/INT_R), in tile crossings per direction of the wires that start
// there,
//   horizontal: singles EL1 ER1 WL1 WR1 4 x 1 each (16), doubles EE2 WW2 4 x 2 (16), quads EE4 WW4 4 x 4 (32),
//               diagonal doubles NE2 NW2 SE2 SW2 4 x 1 (16), diagonal hexes 4 x 2 (32), long lines LH ~6
//   vertical:   singles NL1 NR1 SL1 SR1 (16), doubles NN2 SS2 (16), hexes NN6 SS6 4 x 6 (48), diagonal
//               doubles (16), diagonal hexes 4 x 4 (64), long lines LV/LVB ~15
//   input pins: IMUX 48, BYP 8, FAN 8
// Those are crossings of switchbox columns.  Demand is measured in the grid's own columns, and the grid has a
// column for every tile kind (CLB, INT, BRAM, DSP, interface, I/O), so a wire one switchbox long crosses about
// cols_per_int grid columns: the horizontal supply is scaled by it (grid width over the number of columns with a
// switchbox).  Rows match switchboxes one to one.  Approximate (the long lines are reachable only every few
// tiles), but absolute.  Returns the number of switchboxes.
int xc7_wire_supply(const Context *ctx, std::vector<float> &cap_h, std::vector<float> &cap_v,
                    std::vector<float> *cap_pin, double *cols_per_int_out)
{
    const double sb_h = 118, sb_v = 175, sb_pin = 64;
    const int W = ctx->chip_info->width, H = ctx->chip_info->height;
    cap_h.assign(size_t(W) * H, 0.0f);
    cap_v.assign(size_t(W) * H, 0.0f);
    if (cap_pin)
        cap_pin->assign(size_t(W) * H, 0.0f);
    std::vector<bool> col_has_sb(W, false);
    std::vector<int> sbs;
    for (int t = 0; t < ctx->chip_info->tile_insts.ssize(); t++) {
        const std::string tt = IdString(chip_tile_info(ctx->chip_info, t).type_name).str(ctx);
        const bool is_switchbox = tt == "INT_L" || tt == "INT_R" ||
                                  (tt.rfind("INT_L_", 0) == 0 && tt.find("SLV") != std::string::npos) ||
                                  (tt.rfind("INT_R_", 0) == 0 && tt.find("SLV") != std::string::npos);
        if (!is_switchbox)
            continue;
        sbs.push_back(t);
        col_has_sb[t % W] = true;
    }
    int sb_cols = 0;
    for (bool b : col_has_sb)
        sb_cols += b;
    const double cols_per_int = sb_cols > 0 ? double(W) / sb_cols : 1.0;
    for (int t : sbs) {
        cap_h[t] = float(sb_h * cols_per_int);
        cap_v[t] = float(sb_v);
        if (cap_pin)
            (*cap_pin)[t] = float(sb_pin);
    }
    if (cols_per_int_out)
        *cols_per_int_out = cols_per_int;
    return int(sbs.size());
}

void XilinxImpl::place_metrics()
{
    const ArchArgs &args = ctx->args;
    const bool asked = args.options.count("place-metrics") != 0;
    const bool keep_estimates = asked && args.options.count("arc-delays") != 0;
    if (!asked)
        return;
    const std::string path = args.options.at("place-metrics").as<std::string>();
    int n_paths = 200;
    if (args.options.count("place-metrics-paths"))
        n_paths = std::max(1, std::atoi(args.options.at("place-metrics-paths").as<std::string>().c_str()));
    // -o place-metrics-hops-paths=<M>: the hops file covers the M worst paths (the report still the N worst)
    int n_hops_paths = n_paths;
    if (args.options.count("place-metrics-hops-paths"))
        n_hops_paths = std::max(0, std::atoi(args.options.at("place-metrics-hops-paths").as<std::string>().c_str()));
    const int long_hop = 50, min_span = 4, reversal_min = 10;

    FILE *out = std::fopen(path.c_str(), "w");
    if (out == nullptr)
        log_error("cannot write place-metrics file '%s'\n", path.c_str());

    TimingAnalyser tmg(ctx);
    tmg.setup_only = true;
    tmg.with_clock_skew = true;
    tmg.setup();

    // ---- every timed connection ----
    struct Conn
    {
        const NetInfo *net;
        const PortRef *usr;
        int dist;
        delay_t est, slack;
    };
    std::vector<Conn> conns;
    for (auto &net : ctx->nets) {
        const NetInfo *ni = net.second.get();
        if (ni->driver.cell == nullptr || ni->driver.cell->bel == BelId())
            continue;
        const Loc from = ctx->getBelLocation(ni->driver.cell->bel);
        for (auto &usr : ni->users) {
            if (usr.cell->bel == BelId())
                continue;
            delay_t est = ctx->getNetinfoRouteDelay(ni, usr);
            delay_t arrival, slack;
            const bool timed = tmg.get_arrival_slack(CellPortKey(usr), arrival, slack);
            if (keep_estimates)
                preroute_estimates[std::make_pair(ni->driver.cell->name, std::make_pair(usr.cell->name, usr.port))] =
                        std::make_pair(est, timed ? slack : std::numeric_limits<delay_t>::max());
            if (!timed)
                continue;
            conns.push_back(Conn{ni, &usr, manhattan(from, ctx->getBelLocation(usr.cell->bel)), est, slack});
        }
    }
    if (conns.empty()) {
        std::fprintf(out, "no timed connections\n");
        std::fclose(out);
        return;
    }

    // ---- endpoints, worst first ----
    struct Endpoint
    {
        const CellInfo *cell;
        IdString port;
        delay_t arrival, slack;
    };
    std::vector<Endpoint> eps;
    for (auto &c : conns) {
        const CellInfo *ci = c.usr->cell;
        int clocks = 0;
        TimingPortClass cls = ctx->getPortTimingClass(ci, c.usr->port, clocks);
        if (cls != TMG_REGISTER_INPUT && cls != TMG_ENDPOINT)
            continue;
        delay_t arrival, slack;
        if (tmg.get_arrival_slack(CellPortKey(*c.usr), arrival, slack))
            eps.push_back(Endpoint{ci, c.usr->port, arrival, slack});
    }
    std::sort(eps.begin(), eps.end(), [](const Endpoint &a, const Endpoint &b) {
        return a.slack != b.slack ? a.slack < b.slack
                                  : (a.cell->name != b.cell->name ? a.cell->name < b.cell->name : a.port < b.port);
    });
    if (eps.empty()) {
        std::fprintf(out, "no timed endpoints\n");
        std::fclose(out);
        return;
    }

    // The clock period the fractions are of: that of the worst endpoint's clock.
    delay_t period = 0;
    std::string clock_name = "?";
    {
        const Endpoint &w = eps.front();
        int clocks = 0;
        ctx->getPortTimingClass(w.cell, w.port, clocks);
        if (clocks > 0) {
            TimingClockingInfo info = ctx->getPortClockingInfo(w.cell, w.port, 0);
            const NetInfo *clk = w.cell->getPort(info.clock_port);
            if (clk != nullptr) {
                clock_name = clk->name.str(ctx);
                if (clk->clkconstr)
                    period = clk->clkconstr->period.minDelay();
            }
        }
        if (period <= 0)
            period = ctx->getDelayFromNS(1.0e9 / ctx->setting<float>("target_freq"));
    }
    const delay_t worst_slack = eps.front().slack;
    const double period_ns = ctx->getDelayNS(period), worst_ns = ctx->getDelayNS(worst_slack);

    // ---- the worst path into each of the N worst endpoints ----
    std::vector<Path> paths;
    for (int i = 0; i < int(eps.size()) && i < std::max(n_paths, n_hops_paths); i++) {
        Path p;
        p.end = eps[i].cell;
        p.end_port = eps[i].port;
        p.arrival = eps[i].arrival;
        p.slack = eps[i].slack;
        const CellInfo *cell = eps[i].cell;
        IdString port = eps[i].port;
        pool<std::pair<IdString, IdString>> visited;
        while (visited.insert(std::make_pair(cell->name, port)).second) {
            const NetInfo *ni = cell->getPort(port);
            if (ni == nullptr || ni->driver.cell == nullptr || ni->driver.cell->bel == BelId())
                break;
            const CellInfo *drv = ni->driver.cell;
            Hop h;
            h.net = ni;
            h.driver = drv;
            h.sink = cell;
            h.sink_port = port;
            h.from = ctx->getBelLocation(drv->bel);
            h.to = ctx->getBelLocation(cell->bel);
            h.dist = manhattan(h.from, h.to);
            h.fanout = int(ni->users.entries());
            h.est = 0;
            for (auto &usr : ni->users)
                if (usr.cell == cell && usr.port == port) {
                    h.est = ctx->getNetinfoRouteDelay(ni, usr);
                    break;
                }
            delay_t a = 0;
            h.slack = 0;
            tmg.get_arrival_slack(CellPortKey(cell->name, port), a, h.slack);
            p.hops.push_back(h);
            // through the driver: a combinational output continues at its latest-arriving input
            int clocks = 0;
            TimingPortClass cls = ctx->getPortTimingClass(drv, ni->driver.port, clocks);
            if (cls != TMG_COMB_OUTPUT)
                break;
            IdString best;
            delay_t best_arrival = std::numeric_limits<delay_t>::lowest();
            for (auto &dp : drv->ports) {
                if (dp.second.type != PORT_IN || dp.second.net == nullptr)
                    continue;
                DelayQuad dq;
                if (!ctx->getCellDelay(drv, dp.first, ni->driver.port, dq))
                    continue;
                delay_t arr, sl;
                if (!tmg.get_arrival_slack(CellPortKey(drv->name, dp.first), arr, sl))
                    continue;
                if (arr + dq.maxDelay() > best_arrival) {
                    best_arrival = arr + dq.maxDelay();
                    best = dp.first;
                }
            }
            if (best == IdString())
                break;
            cell = drv;
            port = best;
        }
        if (p.hops.empty())
            continue;
        std::reverse(p.hops.begin(), p.hops.end());
        p.start = p.hops.front().driver;
        p.span = manhattan(ctx->getBelLocation(p.start->bel), ctx->getBelLocation(p.end->bel));
        int last_dx = 0, last_dy = 0;
        for (auto &h : p.hops) {
            p.wire += h.dist;
            p.route += h.est;
            p.longest = std::max(p.longest, h.dist);
            const int dx = h.to.x - h.from.x, dy = h.to.y - h.from.y;
            if (std::abs(dx) >= reversal_min) {
                if (last_dx != 0 && (dx > 0) != (last_dx > 0))
                    p.reversals++;
                last_dx = dx;
            }
            if (std::abs(dy) >= reversal_min) {
                if (last_dy != 0 && (dy > 0) != (last_dy > 0))
                    p.reversals++;
                last_dy = dy;
            }
        }
        p.excess = p.wire - p.span;
        p.detour = double(p.wire) / std::max(min_span, p.span);
        paths.push_back(std::move(p));
    }

    // the report has the N worst paths and the hops file the M worst, M more or fewer than N
    std::vector<Path> hops_paths;
    if (args.options.count("place-metrics-hops"))
        hops_paths.assign(paths.begin(), paths.begin() + std::min<size_t>(paths.size(), n_hops_paths));
    if (int(paths.size()) > n_paths)
        paths.resize(n_paths);

    // ---- report ----
    std::fprintf(out, "# nextpnr place-metrics: placement figure of merit (no routing; predicted delays)\n");
    std::fprintf(out, "clock %s period %.3f ns; worst setup slack %.3f ns; estimated Fmax %.2f MHz\n",
                 clock_name.c_str(), period_ns, worst_ns, 1000.0 / (period_ns - worst_ns));
    {
        // every clock's own figure, so runs whose worst clock differs can still be set side by side
        std::map<std::string, std::pair<double, double>> by_clock; // name -> (period, worst slack), ns
        for (auto &e : eps) {
            int clocks = 0;
            ctx->getPortTimingClass(e.cell, e.port, clocks);
            if (clocks <= 0)
                continue;
            TimingClockingInfo info = ctx->getPortClockingInfo(e.cell, e.port, 0);
            const NetInfo *clk = e.cell->getPort(info.clock_port);
            if (clk == nullptr || !clk->clkconstr)
                continue;
            auto it = by_clock.find(clk->name.str(ctx));
            const double sl = ctx->getDelayNS(e.slack);
            if (it == by_clock.end())
                by_clock[clk->name.str(ctx)] = {ctx->getDelayNS(clk->clkconstr->period.minDelay()), sl};
            else
                it->second.second = std::min(it->second.second, sl);
        }
        for (auto &c : by_clock)
            std::fprintf(out, "  per clock: %s period %.3f ns; worst setup slack %.3f ns; estimated Fmax %.2f MHz\n",
                         c.first.c_str(), c.second.first, c.second.second, 1000.0 / (c.second.first - c.second.second));
    }
    std::fprintf(out, "timed connections %d; timed endpoints %d; paths analysed %d\n", int(conns.size()),
                 int(eps.size()), int(paths.size()));

    // how much of a reference placement (-o preplaced) the placement still has
    dict<IdString, char> ref_status; // 'V' on the reference bel, 'm' named by the file but elsewhere; absent: not named
    auto ref_tag = [&](const CellInfo *ci) {
        auto f = ref_status.find(ci->name);
        return f == ref_status.end() ? '-' : f->second;
    };
    const bool have_ref = args.options.count("preplaced") != 0;
    if (have_ref) {
        std::ifstream in(args.options.at("preplaced").as<std::string>());
        dict<std::string, BelId> by_site_name;
        for (auto bel : ctx->getBels()) {
            SiteIndex si = get_bel_site(bel);
            if (si.site >= 0 && si.site < int32_t(tile_extra_data(si.tile)->sites.ssize()))
                by_site_name[get_site_bel_name(bel).str(ctx)] = bel;
        }
        int named = 0, here = 0, same_bel = 0, same_tile = 0, within2 = 0, unplaced = 0, unknown_bel = 0;
        long moved_dist = 0;
        dict<IdString, std::pair<int, int>> by_type; // cell type -> (named and present, on the reference bel)
        pool<IdString> named_cells;
        std::string line;
        while (std::getline(in, line)) {
            auto tab = line.find('\t');
            if (tab == std::string::npos)
                continue;
            named++;
            auto it = ctx->cells.find(ctx->id(line.substr(0, tab)));
            if (it == ctx->cells.end())
                continue;
            here++;
            named_cells.insert(it->first);
            const CellInfo *ci = it->second.get();
            std::string bel_name = line.substr(tab + 1);
            BelId ref = ctx->getBelByNameStr(bel_name);
            if (ref == BelId()) {
                auto found = by_site_name.find(bel_name);
                if (found != by_site_name.end())
                    ref = found->second;
            }
            by_type[ci->type].first++;
            ref_status[ci->name] = (ref != BelId() && ci->bel == ref) ? 'V' : 'm';
            if (ref == BelId()) {
                unknown_bel++;
                continue;
            }
            if (ci->bel == BelId()) {
                unplaced++;
                continue;
            }
            const int d = manhattan(ctx->getBelLocation(ref), ctx->getBelLocation(ci->bel));
            moved_dist += d;
            if (ci->bel == ref) {
                same_bel++;
                by_type[ci->type].second++;
            }
            if (ci->bel.tile == ref.tile)
                same_tile++;
            if (d <= 2)
                within2++;
        }
        int placed_cells = 0;
        for (auto &cell : ctx->cells)
            if (cell.second->bel != BelId())
                placed_cells++;
        std::fprintf(out, "\n== reference placement (-o preplaced) ==\n");
        std::fprintf(out,
                     "cells in the design (placed) %d; named by the file %d, of them in this design %d (%.1f%% of the "
                     "design's cells)\n",
                     placed_cells, named, here, 100.0 * here / std::max(1, placed_cells));
        std::fprintf(out,
                     "on the reference bel %d (%.1f%% of the design, %.1f%% of those named); in the reference tile %d; "
                     "within 2 tiles %d; reference bel unknown %d; mean displacement of the named cells %.2f tiles\n",
                     same_bel, 100.0 * same_bel / std::max(1, placed_cells), 100.0 * same_bel / std::max(1, here),
                     same_tile, within2, unknown_bel, double(moved_dist) / std::max(1, here - unknown_bel - unplaced));
        std::fprintf(out, "cells the file does not name (placed by nextpnr): %d\n", placed_cells - here);
        std::vector<std::pair<IdString, std::pair<int, int>>> types(by_type.begin(), by_type.end());
        std::sort(types.begin(), types.end(),
                  [](const std::pair<IdString, std::pair<int, int>> &a,
                     const std::pair<IdString, std::pair<int, int>> &b) { return a.second.first > b.second.first; });
        for (auto &t : types)
            std::fprintf(out, "  %-24s named %7d on the reference bel %7d\n", t.first.c_str(ctx), t.second.first,
                         t.second.second);
        dict<IdString, int> unnamed_types;
        for (auto &cell : ctx->cells)
            if (cell.second->bel != BelId() && !named_cells.count(cell.first))
                unnamed_types[cell.second->type]++;
        std::vector<std::pair<IdString, int>> ut(unnamed_types.begin(), unnamed_types.end());
        std::sort(ut.begin(), ut.end(),
                  [](const std::pair<IdString, int> &a, const std::pair<IdString, int> &b) { return a.second > b.second; });
        for (auto &t : ut)
            std::fprintf(out, "  %-24s not named %7d\n", t.first.c_str(ctx), t.second);
    }

    // 1. path detour ratio
    {
        std::vector<double> detour, excess, reversals, wire, span, delay, route_share;
        double worst = 0, sum = 0;
        for (auto &p : paths) {
            detour.push_back(p.detour);
            excess.push_back(p.excess);
            reversals.push_back(p.reversals);
            wire.push_back(p.wire);
            span.push_back(p.span);
            delay.push_back(ctx->getDelayNS(p.arrival));
            route_share.push_back(p.arrival > 0 ? double(p.route) / double(p.arrival) : 0);
            worst = std::max(worst, p.detour);
            sum += p.detour;
        }
        auto mean = [](const std::vector<double> &v) {
            double s = 0;
            for (double x : v)
                s += x;
            return v.empty() ? 0 : s / v.size();
        };
        auto maxv = [](const std::vector<double> &v) { return v.empty() ? 0 : *std::max_element(v.begin(), v.end()); };
        std::fprintf(out, "\n== 1. path detour ratio, %d worst paths (wire / max(%d, start-to-end distance)) ==\n",
                     int(paths.size()), min_span);
        std::fprintf(out, "detour ratio:              worst %.2f  mean %.2f  median %.2f\n", worst,
                     sum / std::max<size_t>(1, paths.size()), median_of(detour));
        std::fprintf(out, "path wire (tiles):         worst %.0f  mean %.1f  median %.1f\n", maxv(wire), mean(wire),
                     median_of(wire));
        std::fprintf(out, "start-to-end (tiles):      worst %.0f  mean %.1f  median %.1f\n", maxv(span), mean(span),
                     median_of(span));
        std::fprintf(out, "excess wire (tiles):       worst %.0f  mean %.1f  median %.1f\n", maxv(excess),
                     mean(excess), median_of(excess));
        std::fprintf(out, "direction reversals:       worst %.0f  mean %.2f  median %.1f   (hops of %d+ tiles in an axis)\n",
                     maxv(reversals), mean(reversals), median_of(reversals), reversal_min);
        std::fprintf(out, "estimated path delay (ns): worst %.3f  mean %.3f  median %.3f\n", maxv(delay), mean(delay),
                     median_of(delay));
        std::fprintf(out, "routing share of delay:    worst %.2f  mean %.2f  median %.2f\n", maxv(route_share),
                     mean(route_share), median_of(route_share));
    }

    // 2. critical wire length
    {
        std::fprintf(out, "\n== 2. critical wire length (all timed connections) ==\n");
        for (double frac : {0.05, 0.10, 0.20}) {
            const delay_t limit = worst_slack + delay_t(frac * period);
            long total = 0, count = 0, longs = 0;
            for (auto &c : conns)
                if (c.slack <= limit) {
                    total += c.dist;
                    count++;
                    if (c.dist > long_hop)
                        longs++;
                }
            std::fprintf(out,
                         "slack within %2.0f%% of the period of the worst (<= %.3f ns): %7ld connections, %9ld tiles, "
                         "mean %.2f, %ld over %d tiles\n",
                         100 * frac, ctx->getDelayNS(limit), count, total, count ? double(total) / count : 0.0, longs,
                         long_hop);
        }
        // against fixed slacks, so two placements are measured over the same requirement
        for (double frac : {0.0, -0.10, -0.20, -0.30, -0.40, -0.50}) {
            const delay_t limit = delay_t(frac * period);
            long total = 0, count = 0, longs = 0;
            for (auto &c : conns)
                if (c.slack <= limit) {
                    total += c.dist;
                    count++;
                    if (c.dist > long_hop)
                        longs++;
                }
            std::fprintf(out,
                         "slack <= %6.3f ns (%.0f MHz not met):                       %7ld connections, %9ld tiles, "
                         "mean %.2f, %ld over %d tiles\n",
                         ctx->getDelayNS(limit), 1000.0 / (period_ns - ctx->getDelayNS(limit)), count, total,
                         count ? double(total) / count : 0.0, longs, long_hop);
        }
        // criticality-weighted: every connection, weight falling with the distance of its slack from the worst
        double w2 = 0, w8 = 0;
        for (auto &c : conns) {
            double crit = 1.0 - double(c.slack - worst_slack) / double(period);
            crit = std::min(1.0, std::max(0.0, crit));
            w2 += c.dist * crit * crit;
            w8 += c.dist * std::pow(crit, 8);
        }
        std::fprintf(out, "criticality-weighted wire length: sum(dist * crit^2) %.0f, sum(dist * crit^8) %.0f tiles\n",
                     w2, w8);
        long all = 0;
        for (auto &c : conns)
            all += c.dist;
        std::fprintf(out, "all timed connections: %d, %ld tiles (mean %.2f)\n", int(conns.size()), all,
                     double(all) / conns.size());
    }

    // 3. long hops on the N worst paths
    {
        int count = 0, longest = 0;
        pool<std::pair<IdString, IdString>> seen;
        int unique = 0, unique_long = 0;
        long unique_wire = 0;
        const Hop *lh = nullptr;
        for (auto &p : paths)
            for (auto &h : p.hops) {
                if (h.dist > long_hop)
                    count++;
                if (h.dist > longest) {
                    longest = h.dist;
                    lh = &h;
                }
                if (seen.insert(std::make_pair(h.sink->name, h.sink_port)).second) {
                    unique++;
                    unique_wire += h.dist;
                    if (h.dist > long_hop)
                        unique_long++;
                }
            }
        std::fprintf(out, "\n== 3. long hops on the %d worst paths ==\n", int(paths.size()));
        std::fprintf(out, "connections over %d tiles: %d (counted once per path); %d distinct of %d distinct connections\n",
                     long_hop, count, unique_long, unique);
        std::fprintf(out, "distinct connections' wire: %ld tiles (mean %.2f)\n", unique_wire,
                     unique ? double(unique_wire) / unique : 0.0);
        if (have_ref) {
            // a long hop between two cells still on their reference bels is the reference placement's own; any other
            // was made by this run's placing of what the reference did not fix
            int both = 0, other = 0;
            pool<std::pair<IdString, IdString>> once;
            for (auto &p : paths)
                for (auto &h : p.hops)
                    if (h.dist > long_hop && once.insert(std::make_pair(h.sink->name, h.sink_port)).second)
                        (ref_tag(h.driver) == 'V' && ref_tag(h.sink) == 'V' ? both : other)++;
            std::fprintf(out, "distinct long hops with both cells on their reference bels: %d; with a cell that is not: %d\n",
                         both, other);
        }
        if (lh != nullptr)
            std::fprintf(out, "longest: %d tiles, (%d,%d) -> (%d,%d), fanout %d, net %s\n", longest, lh->from.x,
                         lh->from.y, lh->to.x, lh->to.y, lh->fanout, ctx->nameOf(lh->net));
    }

    // 4. path winding (place_fom.h): the N worst paths as polylines through their cells' tiles
    double w_tort = 0, w_revs = 0, w_turn = 0;
    {
        std::vector<double> tort, revs, turn;
        for (auto &p : paths) {
            std::vector<Loc> pts;
            pts.push_back(p.hops.front().from);
            for (auto &h : p.hops)
                pts.push_back(h.to);
            const PlaceFom::Winding w = PlaceFom::path_winding(pts);
            tort.push_back(w.tortuosity);
            revs.push_back(w.reversals);
            turn.push_back(w.turning);
        }
        auto mean = [](const std::vector<double> &v) {
            double s = 0;
            for (double x : v)
                s += x;
            return v.empty() ? 0 : s / v.size();
        };
        auto maxv = [](const std::vector<double> &v) { return v.empty() ? 0 : *std::max_element(v.begin(), v.end()); };
        w_tort = mean(tort), w_revs = mean(revs), w_turn = mean(turn);
        std::fprintf(out, "\n== 4. path winding, %d worst paths ==\n", int(paths.size()));
        std::fprintf(out, "tortuosity:                worst %.2f  mean %.2f  median %.2f   (length / max(4, start-to-end))\n",
                     maxv(tort), w_tort, median_of(tort));
        std::fprintf(out, "axis reversals:            worst %.0f  mean %.2f  median %.1f   (steps of 3+ tiles)\n",
                     maxv(revs), w_revs, median_of(revs));
        std::fprintf(out, "total turning (half-turns): worst %.2f  mean %.2f  median %.2f\n", maxv(turn), w_turn,
                     median_of(turn));
    }

    // 5. routing demand (place_fom.h): RUDY over the tile grid, and the congested length of the connections
    double d_over250 = 0, d_hot = 0, d_cl_all = 0, d_cl_crit = 0;
    {
        const int big_pins = 1000;
        const double cap = 250.0;
        PlaceFom::RoutingDemand rd;
        rd.reset(ctx->getGridDimX(), ctx->getGridDimY());
        int nets = 0;
        for (auto &net : ctx->nets) {
            const NetInfo *ni = net.second.get();
            int x0 = INT32_MAX, y0 = INT32_MAX, x1 = -1, y1 = -1, pins = 0;
            auto take = [&](const CellInfo *ci) {
                if (ci == nullptr || ci->bel == BelId())
                    return;
                const Loc l = ctx->getBelLocation(ci->bel);
                x0 = std::min(x0, l.x), x1 = std::max(x1, l.x), y0 = std::min(y0, l.y), y1 = std::max(y1, l.y);
                pins++;
            };
            if (ni->users.entries() + 1 > size_t(big_pins))
                continue;
            take(ni->driver.cell);
            for (auto &usr : ni->users)
                take(usr.cell);
            if (pins < 2)
                continue;
            rd.add_net(x0, y0, x1, y1, pins);
            nets++;
        }
        rd.finish(cap);
        // per placed cell, as scripts/placement_fom.py measures it
        long cells = 0, hot = 0;
        double over[4] = {0, 0, 0, 0}, weighted = 0;
        const double levels[4] = {200, 250, 300, 350};
        for (auto &cell : ctx->cells) {
            const CellInfo *ci = cell.second.get();
            if (ci->bel == BelId())
                continue;
            const Loc l = ctx->getBelLocation(ci->bel);
            const double d = rd.demand(l.x, l.y);
            cells++;
            weighted += d;
            if (d > 300)
                hot++;
            for (int i = 0; i < 4; i++)
                over[i] += std::max(0.0, d - levels[i]);
        }
        const double nc = std::max<long>(1, cells);
        d_over250 = over[1] / nc;
        d_hot = 100.0 * hot / nc;
        // congested length over plain length: all timed connections, and those on the N worst paths
        double cl = 0, len = 0;
        for (auto &c : conns) {
            const Loc a = ctx->getBelLocation(c.net->driver.cell->bel), b = ctx->getBelLocation(c.usr->cell->bel);
            cl += rd.congested_length(a.x, a.y, b.x, b.y);
            len += c.dist;
        }
        d_cl_all = len > 0 ? cl / len : 1.0;
        double pcl = 0, plen = 0;
        for (auto &p : paths)
            for (auto &h : p.hops) {
                pcl += rd.congested_length(h.from.x, h.from.y, h.to.x, h.to.y);
                plen += h.dist;
            }
        d_cl_crit = plen > 0 ? pcl / plen : 1.0;
        std::fprintf(out, "\n== 5. routing demand (RUDY, nets under %d pins: %d) ==\n", big_pins, nets);
        std::fprintf(out, "per placed cell (%ld): mean demand %.1f; overflow over 200 %.1f, 250 %.1f, 300 %.1f, 350 %.1f\n",
                     cells, weighted / nc, over[0] / nc, over[1] / nc, over[2] / nc, over[3] / nc);
        std::fprintf(out, "cells in tiles over 300: %.2f%%\n", d_hot);
        std::fprintf(out,
                     "congested length / length (rho = 1 + (demand/%.0f)^2 over the box): all timed connections %.4f, "
                     "the %d worst paths %.4f\n",
                     cap, d_cl_all, int(paths.size()), d_cl_crit);
    }
    // the Steiner allocation's routability figures (routing_util.cc), as fields of their own on the same line
    const SteinerSummary st = steiner_summary();
    if (st.valid) {
        std::fprintf(out, "\n== 6. routability (Steiner allocation over the INT tiles, calibrated, %s) ==\n",
                     "smoothed over 5x5");
        std::fprintf(out, "global use vertical %.2f%%, horizontal %.2f%%; window utilisation peak %.1f%%, 99th %.1f%%; "
                          "INT tiles above full %.3f%%, overflow beyond full %.4f per tile; raw overflow %.4f%% of the "
                          "tracks\n",
                     100 * st.util_v, 100 * st.util_h, 100 * st.peak, 100 * st.p99, 100 * st.hot, st.over,
                     100 * st.raw_ovf);
    }
    std::fprintf(out, "\nfom: fmax %.2f tort %.3f revs %.3f turn %.3f over250 %.2f hot %.3f cl_all %.4f cl_crit %.4f",
                 1000.0 / (period_ns - worst_ns), w_tort, w_revs, w_turn, d_over250, d_hot, d_cl_all, d_cl_crit);
    if (st.valid)
        std::fprintf(out, " st_v %.4f st_h %.4f st_peak %.4f st_p99 %.4f st_hot %.5f st_over %.5f st_raw %.5f",
                     st.util_v, st.util_h, st.peak, st.p99, st.hot, st.over, st.raw_ovf);
    std::fprintf(out, "\n");
    if (st.valid)
        log_info("place-metrics: routability: use V %.1f%% H %.1f%%, window peak %.0f%% (99th %.0f%%), %.2f%% of INT "
                 "tiles above full, raw overflow %.3f%%\n",
                 100 * st.util_v, 100 * st.util_h, 100 * st.peak, 100 * st.p99, 100 * st.hot, 100 * st.raw_ovf);

    // per path
    std::fprintf(out, "\n== the %d worst paths ==\n", int(paths.size()));
    std::fprintf(out, "#rank\tslack_ns\tdelay_ns\troute_ns\thops\twire\tspan\tdetour\texcess\treversals\tlongest\tstart\tend\n");
    for (size_t i = 0; i < paths.size(); i++) {
        auto &p = paths[i];
        std::fprintf(out, "%d\t%.3f\t%.3f\t%.3f\t%d\t%d\t%d\t%.2f\t%d\t%d\t%d\t%s\t%s.%s\n", int(i + 1),
                     ctx->getDelayNS(p.slack), ctx->getDelayNS(p.arrival), ctx->getDelayNS(p.route),
                     int(p.hops.size()), p.wire, p.span, p.detour, p.excess, p.reversals, p.longest,
                     ctx->nameOf(p.start), ctx->nameOf(p.end), p.end_port.c_str(ctx));
    }
    std::fprintf(out, "\n== hops of the 10 worst paths ==\n");
    for (size_t i = 0; i < paths.size() && i < 10; i++) {
        auto &p = paths[i];
        std::fprintf(out, "path %d: slack %.3f ns, delay %.3f ns (routing %.3f), wire %d, span %d, detour %.2f, reversals %d\n",
                     int(i + 1), ctx->getDelayNS(p.slack), ctx->getDelayNS(p.arrival), ctx->getDelayNS(p.route),
                     p.wire, p.span, p.detour, p.reversals);
        std::fprintf(out, "  from %s\n  to   %s.%s\n", ctx->nameOf(p.start), ctx->nameOf(p.end), p.end_port.c_str(ctx));
        for (auto &h : p.hops)
            std::fprintf(out, "    (%3d,%3d) -> (%3d,%3d)  %3d tiles  fanout %4d  %.3f ns  %s-> %s.%s\n", h.from.x,
                         h.from.y, h.to.x, h.to.y, h.dist, h.fanout, ctx->getDelayNS(h.est),
                         have_ref ? stringf("[%c%c] ", ref_tag(h.driver), ref_tag(h.sink)).c_str() : "",
                         ctx->nameOf(h.sink), h.sink_port.c_str(ctx));
    }
    // ---- 4. congestion against wire capacity ----
    {
        int bin = 6;
        if (args.options.count("place-metrics-bin"))
            bin = std::max(1, std::atoi(args.options.at("place-metrics-bin").as<std::string>().c_str()));
        const int W = ctx->chip_info->width, H = ctx->chip_info->height;
        const int BW = (W + bin - 1) / bin, BH = (H + bin - 1) / bin;
        std::vector<float> sup_h, sup_v, sup_pin;
        double cols_per_int = 1;
        const int int_tiles = xc7_wire_supply(ctx, sup_h, sup_v, &sup_pin, &cols_per_int);
        std::vector<double> ch(BW * BH, 0), cv(BW * BH, 0), cp(BW * BH, 0), dh(BW * BH, 0), dv(BW * BH, 0),
                dp(BW * BH, 0);
        for (int t = 0; t < W * H; t++) {
            const int b = (t / W / bin) * BW + (t % W) / bin;
            ch[b] += sup_h[t];
            cv[b] += sup_v[t];
            cp[b] += sup_pin[t];
        }
        // Cheng's Steiner/HPWL ratio for n pins
        auto q_of = [](int n) {
            static const double q[] = {1, 1, 1, 1, 1.0828, 1.1536, 1.2206, 1.2823, 1.3385, 1.3991, 1.4493,
                                       1.4974, 1.5455, 1.5937, 1.6418, 1.6899, 1.7304, 1.7709, 1.8114, 1.8519,
                                       1.8924, 1.9288, 1.9652, 2.0015, 2.0379, 2.0743, 2.1061, 2.1379, 2.1698,
                                       2.2016, 2.2334, 2.2646, 2.2958, 2.3271, 2.3583, 2.3895, 2.4187, 2.4479,
                                       2.4772, 2.5064, 2.5356, 2.5610, 2.5864, 2.6117, 2.6371, 2.6625, 2.6887,
                                       2.7148, 2.7410, 2.7671, 2.7933};
            return n <= 50 ? q[n] : 2.7933 + 0.02616 * (n - 50);
        };
        auto overlap = [](int a0, int a1, int b0, int b1) { return std::max(0, std::min(a1, b1) - std::max(a0, b0) + 1); };
        int nets_counted = 0;
        for (auto &net : ctx->nets) {
            const NetInfo *ni = net.second.get();
            if (ni->driver.cell == nullptr || ni->driver.cell->bel == BelId() || ni->users.entries() == 0)
                continue;
            // the global clock network and the constants have wire of their own
            const IdString dt = ni->driver.cell->type;
            if (dt.in(id_BUFGCTRL, id_BUFHCE_BUFHCE) || ni->name == ctx->id("$PACKER_GND_NET") ||
                ni->name == ctx->id("$PACKER_VCC_NET"))
                continue;
            Loc d = ctx->getBelLocation(ni->driver.cell->bel);
            int x0 = d.x, x1 = d.x, y0 = d.y, y1 = d.y, n = 1;
            for (auto &usr : ni->users) {
                if (usr.cell->bel == BelId())
                    continue;
                Loc u = ctx->getBelLocation(usr.cell->bel);
                x0 = std::min(x0, u.x);
                x1 = std::max(x1, u.x);
                y0 = std::min(y0, u.y);
                y1 = std::max(y1, u.y);
                n++;
                dp[(u.y / bin) * BW + u.x / bin] += 1;
            }
            if (n < 2)
                continue;
            nets_counted++;
            const int w = x1 - x0 + 1, h = y1 - y0 + 1;
            const double q = q_of(n);
            const double per_tile_h = q * (w - 1) / double(w * h), per_tile_v = q * (h - 1) / double(w * h);
            for (int by = y0 / bin; by <= y1 / bin; by++) {
                const int oy = overlap(y0, y1, by * bin, by * bin + bin - 1);
                for (int bx = x0 / bin; bx <= x1 / bin; bx++) {
                    const int area = oy * overlap(x0, x1, bx * bin, bx * bin + bin - 1);
                    dh[by * BW + bx] += per_tile_h * area;
                    dv[by * BW + bx] += per_tile_v * area;
                }
            }
        }
        std::vector<double> uh, uv, up, umax;
        std::vector<double> u_of_bin(BW * BH, 0);
        double over = 0, total = 0;
        int hot80 = 0, hot100 = 0, pin100 = 0, bins = 0;
        for (int b = 0; b < BW * BH; b++) {
            if (ch[b] <= 0)
                continue;
            bins++;
            const double a = dh[b] / ch[b], v = dv[b] / cv[b], pn = dp[b] / cp[b];
            uh.push_back(a);
            uv.push_back(v);
            up.push_back(pn);
            const double m = std::max(a, v);
            umax.push_back(m);
            u_of_bin[b] = m;
            hot80 += m > 0.8;
            hot100 += m > 1.0;
            pin100 += pn > 1.0;
            over += std::max(0.0, dh[b] - ch[b]) + std::max(0.0, dv[b] - cv[b]);
            total += dh[b] + dv[b];
        }
        auto pct = [](std::vector<double> v, double p) {
            if (v.empty())
                return 0.0;
            std::sort(v.begin(), v.end());
            return v[std::min(v.size() - 1, size_t(p * (v.size() - 1) + 0.5))];
        };
        auto meanv = [](const std::vector<double> &v) {
            double t = 0;
            for (double x : v)
                t += x;
            return v.empty() ? 0.0 : t / v.size();
        };
        std::fprintf(out, "\n== 4. congestion against wire capacity (bins of %d x %d tiles, %d with switchboxes; %d INT tiles, "
                     "%.2f grid columns to a switchbox column; %d nets) ==\n",
                     bin, bin, bins, int_tiles, cols_per_int, nets_counted);
        std::fprintf(out, "utilisation     mean    p50    p90    p99    max\n");
        std::fprintf(out, "horizontal    %6.3f %6.3f %6.3f %6.3f %6.3f\n", meanv(uh), pct(uh, .5), pct(uh, .9), pct(uh, .99),
                     pct(uh, 1));
        std::fprintf(out, "vertical      %6.3f %6.3f %6.3f %6.3f %6.3f\n", meanv(uv), pct(uv, .5), pct(uv, .9), pct(uv, .99),
                     pct(uv, 1));
        std::fprintf(out, "input pins    %6.3f %6.3f %6.3f %6.3f %6.3f\n", meanv(up), pct(up, .5), pct(up, .9), pct(up, .99),
                     pct(up, 1));
        std::fprintf(out, "bins over 80%%: %d, over 100%%: %d (wire); over 100%% input pins: %d; overflow %.2f%% of demand\n",
                     hot80, hot100, pin100, total > 0 ? 100.0 * over / total : 0.0);
        // the congestion the critical connections must cross: mean utilisation over each one's box
        std::vector<double> crit_u;
        const delay_t crit_limit = worst_slack + delay_t(0.1 * period);
        for (auto &c : conns) {
            if (c.slack > crit_limit)
                continue;
            const Loc a = ctx->getBelLocation(c.net->driver.cell->bel), b = ctx->getBelLocation(c.usr->cell->bel);
            double t = 0;
            int k = 0;
            for (int by = std::min(a.y, b.y) / bin; by <= std::max(a.y, b.y) / bin; by++)
                for (int bx = std::min(a.x, b.x) / bin; bx <= std::max(a.x, b.x) / bin; bx++) {
                    t += u_of_bin[by * BW + bx];
                    k++;
                }
            crit_u.push_back(k ? t / k : 0);
        }
        std::fprintf(out, "critical connections (slack within 10%% of the period of the worst): %d; utilisation they cross: mean %.3f p90 %.3f max %.3f\n",
                     int(crit_u.size()), meanv(crit_u), pct(crit_u, .9), pct(crit_u, 1));
        std::vector<int> order;
        for (int b = 0; b < BW * BH; b++)
            if (ch[b] > 0)
                order.push_back(b);
        std::sort(order.begin(), order.end(), [&](int a, int b) { return u_of_bin[a] > u_of_bin[b]; });
        std::fprintf(out, "hottest bins (tile x, y of the corner: horizontal / vertical / input pins):");
        for (size_t i = 0; i < std::min<size_t>(8, order.size()); i++) {
            const int b = order[i];
            std::fprintf(out, " (%d,%d) %.2f/%.2f/%.2f", (b % BW) * bin, (b / BW) * bin, dh[b] / ch[b], dv[b] / cv[b],
                         dp[b] / cp[b]);
        }
        std::fprintf(out, "\n");
        std::fprintf(out, "MERIT congestion uh_p99 %.4f uv_p99 %.4f umax_p99 %.4f over80 %d over100 %d overflow_pct %.4f crit_u_mean %.4f crit_u_p90 %.4f pins_p99 %.4f\n",
                     pct(uh, .99), pct(uv, .99), pct(umax, .99), hot80, hot100, total > 0 ? 100.0 * over / total : 0.0,
                     meanv(crit_u), pct(crit_u, .9), pct(up, .99));
        if (args.options.count("place-metrics-heat")) {
            const std::string heat_path = args.options.at("place-metrics-heat").as<std::string>();
            std::ofstream heat(heat_path);
            if (!heat)
                log_error("cannot write place-metrics-heat file '%s'\n", heat_path.c_str());
            heat << "#x\ty\tcap_h\tcap_v\tcap_pin\tdem_h\tdem_v\tdem_pin\n";
            for (int b = 0; b < BW * BH; b++)
                heat << (b % BW) * bin << '\t' << (b / BW) * bin << '\t' << ch[b] << '\t' << cv[b] << '\t' << cp[b] << '\t'
                     << dh[b] << '\t' << dv[b] << '\t' << dp[b] << '\n';
        }
    }

    // ---- 5. legality ----
    {
        pool<int> seen;
        int tiles = 0, illegal = 0;
        for (auto &cell : ctx->cells) {
            const CellInfo *ci = cell.second.get();
            if (ci->bel == BelId() || !is_logic_tile(ci->bel) || seen.count(ci->bel.tile))
                continue;
            seen.insert(ci->bel.tile);
            tiles++;
            illegal += !ctx->isBelLocationValid(ci->bel);
        }
        std::fprintf(out, "\n== 5. legality ==\nlogic tiles used %d, refused by the slice rules %d\n", tiles, illegal);
        std::fprintf(out, "MERIT timing est_fmax %.3f wns_ns %.4f legal_bad_tiles %d\n", 1000.0 / (period_ns - worst_ns),
                     worst_ns, illegal);
    }

    const bool written = !std::ferror(out);
    if (std::fclose(out) != 0 || !written)
        log_error("could not write place-metrics file '%s'\n", path.c_str());
    log_info("place-metrics: winding tort %.2f revs %.2f turn %.2f; demand over250 %.2f hot %.2f%%, congested length %.4f (worst paths %.4f)\n", w_tort, w_revs, w_turn, d_over250, d_hot, d_cl_all, d_cl_crit);
    log_info("place-metrics: %d paths, estimated Fmax %.2f MHz, written to %s\n", int(paths.size()),
             1000.0 / (period_ns - worst_ns), path.c_str());

    // the hops of all the paths, one per line
    if (args.options.count("place-metrics-hops")) {
        const std::string hops_path = args.options.at("place-metrics-hops").as<std::string>();
        std::ofstream hops(hops_path);
        if (!hops)
            log_error("cannot write place-metrics-hops file '%s'\n", hops_path.c_str());
        hops << "#path\thop\tdriver\tdx\tdy\tsink\tport\tsx\tsy\tdist\tfanout\test_ns\tslack_ns\tdriver_ref\tsink_ref\n";
        for (size_t i = 0; i < hops_paths.size(); i++)
            for (size_t k = 0; k < hops_paths[i].hops.size(); k++) {
                const Hop &h = hops_paths[i].hops[k];
                hops << (i + 1) << '\t' << (k + 1) << '\t' << ctx->nameOf(h.driver) << '\t' << h.from.x << '\t'
                     << h.from.y << '\t' << ctx->nameOf(h.sink) << '\t' << h.sink_port.c_str(ctx) << '\t' << h.to.x
                     << '\t' << h.to.y << '\t' << h.dist << '\t' << h.fanout << '\t' << ctx->getDelayNS(h.est)
                     << '\t' << ctx->getDelayNS(h.slack) << '\t' << ref_tag(h.driver) << '\t' << ref_tag(h.sink)
                     << '\n';
            }
        hops.close();
        if (!hops)
            log_error("could not write place-metrics-hops file '%s'\n", hops_path.c_str());
    }

    // every timed connection, for analysis outside
    if (args.options.count("place-metrics-arcs")) {
        const std::string arcs_path = args.options.at("place-metrics-arcs").as<std::string>();
        std::ofstream arcs(arcs_path);
        if (!arcs)
            log_error("cannot write place-metrics-arcs file '%s'\n", arcs_path.c_str());
        arcs << "#driver\tdx\tdy\tsink\tport\tsx\tsy\tdist\tfanout\test_ns\tslack_ns\tdriver_ref\tsink_ref\n";
        for (auto &c : conns) {
            const Loc a = ctx->getBelLocation(c.net->driver.cell->bel), b = ctx->getBelLocation(c.usr->cell->bel);
            arcs << ctx->nameOf(c.net->driver.cell) << '\t' << a.x << '\t' << a.y << '\t' << ctx->nameOf(c.usr->cell)
                 << '\t' << c.usr->port.c_str(ctx) << '\t' << b.x << '\t' << b.y << '\t' << c.dist << '\t'
                 << int(c.net->users.entries()) << '\t' << ctx->getDelayNS(c.est) << '\t' << ctx->getDelayNS(c.slack)
                 << '\t' << ref_tag(c.net->driver.cell) << '\t' << ref_tag(c.usr->cell) << '\n';
        }
        arcs.close();
        if (!arcs)
            log_error("could not write place-metrics-arcs file '%s'\n", arcs_path.c_str());
    }
}

NEXTPNR_NAMESPACE_END

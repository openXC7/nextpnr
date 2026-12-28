/*
 *  nextpnr -- Next Generation Place and Route
 *
 *  Routing utilisation after routing (-o routing-utilization=<file>), in the terms Vivado's router reports it:
 *
 *    1. Global vertical and horizontal routing utilisation: of the general interconnect tracks in the INT tiles, the
 *       share a net holds.  A track is counted once, in the INT tile it starts from (its BEG wire: EE2BEG0, NN6BEG3),
 *       whatever its length.  Vertical is north and south, horizontal east and west; the diagonals (NE2, SW6, ...)
 *       count in both of their directions; the long lines (LV, LVB, LH) count too, and are also reported apart.
 *       The middle segments (EE2A, NN6C) are not counted: this chipdb does not join them to their track's node, so
 *       they never show as used.  Of the ways of counting tried against Vivado's own figures for six VC707 designs
 *       routed by Vivado and imported (0.03% to 37%), this one comes closest to a single factor: Vivado's figure is
 *       1.11 times this one on average, 0.99 to 1.29 over the designs and both axes; weighting a track by its
 *       length, or leaving out the long lines or the diagonals, spreads the factor further
 *       (vivado-import-ci/timing/util_rules.py in xc7-bitstream-tools).
 *    2. Congestion by direction: for each of north, south, east and west, and each square window of 1, 2, 4 ... 64
 *       INT tiles (aligned to multiples of its size, as Vivado bounds its areas: INT_L_X42Y202 -> INT_R_X43Y203), the
 *       most congested window's used share of that direction's tracks, and the largest window whose share is at least
 *       85% (Vivado's "North Dir 2x2 Area, Max Cong = 87.8%").  The long lines are left out here: they are a third
 *       or more of a tile's tracks and almost none are used, so with them in no window comes near Vivado's figures;
 *       without them, sigil's north and south come out at 4x4, 89.3% and 88.3% (Vivado: 4x4, 90.8% and 88.7%), and
 *       Lumiere's within ten points of Vivado's in each direction, east and west lower at 16x16 (78% to Vivado's 86%).
 *
 *  INT tiles are placed by the X and Y of their names (INT_L_X42Y202), the grid Vivado's areas are given in.
 *  Nothing here changes the design.
 *
 *  Permission to use, copy, modify, and/or distribute this software for any
 *  purpose with or without fee is hereby granted, provided that the above
 *  copyright notice and this permission notice appear in all copies.
 */

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <regex>
#include <unordered_set>
#include <functional>
#include <memory>

#include "log.h"
#include "nextpnr.h"

#include "xilinx.h"

// the fitted weights of the congestion estimate (write_congestion_estimate)
#define RUDY_A_V 1.0
#define RUDY_B_V 0.0
#define RUDY_A_H 1.0
#define RUDY_B_H 0.0

NEXTPNR_NAMESPACE_BEGIN

namespace {

enum Dir
{
    NORTH,
    SOUTH,
    EAST,
    WEST,
    NDIR
};
const char *dir_name[NDIR] = {"North", "South", "East", "West"};

// Which directions an INT tile wire carries a track in, or none: the BEG of a general interconnect track (NN2BEG0,
// NE6BEG3) or a long line (LV_L9, LH4); not a middle segment or an END, not a local wire (IMUX, BYP, FAN, LOGIC_OUTS,
// GCLK).  -o routing-utilization-tiles reports the middle segments too, so other ways of counting can be tried.
struct WireClass
{
    std::array<bool, NDIR> dir{};
    bool any = false, long_line = false, counted = false;
    std::string family; // NN6, EL1, LV, ... ; with the segment: NN6BEG, NN6C
    std::string segment;
};

WireClass classify(const std::string &name)
{
    WireClass c;
    static const std::regex seg(R"(^(NN|SS|EE|WW|NE|NW|SE|SW|NL|NR|SL|SR|EL|ER|WL|WR)([1246])(BEG|A|B|C|D|E)\d+$)");
    static const std::regex lng(R"(^(LV|LVB|LH)(_L)?\d+$)");
    std::smatch m;
    if (std::regex_match(name, m, seg)) {
        const std::string fam = m[1];
        c.family = fam + std::string(m[2]);
        c.segment = c.family + std::string(m[3]);
        auto on = [&](Dir d) { c.dir[d] = true; };
        if (fam[0] == 'N')
            on(NORTH);
        if (fam[0] == 'S')
            on(SOUTH);
        if (fam[0] == 'E' || fam == "NE" || fam == "SE")
            on(EAST);
        if (fam[0] == 'W' || fam == "NW" || fam == "SW")
            on(WEST);
        // the singles' second letter is the side they turn to (NL1: north, to the left), not a direction of travel
        // only a track's BEG counts toward the figures; the rest are kept for the per-tile file
        c.any = true;
        c.counted = std::string(m[3]) == "BEG";
    } else if (std::regex_match(name, m, lng)) {
        const std::string fam = m[1];
        c.family = c.segment = fam;
        if (fam == "LH")
            c.dir[EAST] = c.dir[WEST] = true;
        else
            c.dir[NORTH] = c.dir[SOUTH] = true;
        c.any = c.long_line = c.counted = true;
    }
    return c;
}

} // namespace

void XilinxImpl::write_routing_utilization(const std::string &path)
{
    FILE *out = std::fopen(path.c_str(), "w");
    if (!out)
        log_error("cannot write routing-utilization file '%s'\n", path.c_str());

    static const std::regex int_name(R"(^INT_[LR]_X(\d+)Y(\d+)$)");
    // per tile type: the class of each of its wires (computed once per type)
    dict<int32_t, std::vector<WireClass>> type_classes;
    struct Cell
    {
        std::array<int, NDIR> cap{}, used{};
    };
    std::vector<std::pair<std::pair<int, int>, Cell>> tiles;
    int max_x = 0, max_y = 0;
    // totals: [vertical, horizontal] x [all, long lines]
    long cap_v = 0, used_v = 0, cap_h = 0, used_h = 0, cap_lv = 0, used_lv = 0, cap_lh = 0, used_lh = 0;
    // by segment (NN6BEG, NN6A, ...): [capacity, used], over the device; and per tile, for -o routing-utilization-tiles
    std::map<std::string, std::pair<long, long>> by_segment;
    const bool dump_tiles = ctx->args.options.count("routing-utilization-tiles");
    FILE *tiles_out = nullptr;
    if (dump_tiles) {
        const std::string tp = ctx->args.options.at("routing-utilization-tiles").as<std::string>();
        tiles_out = std::fopen(tp.c_str(), "w");
        if (!tiles_out)
            log_error("cannot write routing-utilization-tiles file '%s'\n", tp.c_str());
        std::fprintf(tiles_out, "x\ty\tsegment\tcapacity\tused\n");
    }

    for (int tile = 0; tile < ctx->chip_info->tile_insts.ssize(); tile++) {
        std::smatch m;
        const std::string tn = tile_name(tile);
        if (!std::regex_match(tn, m, int_name))
            continue;
        const auto &td = chip_tile_info(ctx->chip_info, tile);
        auto &classes = type_classes[td.type_name];
        if (classes.empty()) {
            classes.resize(td.wires.ssize());
            for (int i = 0; i < td.wires.ssize(); i++)
                classes[i] = classify(IdString(td.wires[i].name).str(ctx));
        }
        Cell cell;
        const int tx = std::stoi(m[1]), ty = std::stoi(m[2]);
        std::map<std::string, std::pair<int, int>> here;
        for (int i = 0; i < td.wires.ssize(); i++) {
            const WireClass &c = classes[i];
            if (!c.any)
                continue;
            WireId w = ctx->normalise_wire(tile, i);
            const bool used = ctx->getBoundWireNet(w) != nullptr;
            auto &bs = by_segment[c.segment];
            bs.first++;
            bs.second += used;
            if (dump_tiles) {
                here[c.segment].first++;
                here[c.segment].second += used;
            }
            if (!c.counted)
                continue;
            for (int d = 0; d < NDIR && !c.long_line; d++)
                if (c.dir[d]) {
                    cell.cap[d]++;
                    cell.used[d] += used;
                }
            // the global figures count a track once per tile, in each axis it travels
            const bool vert = c.dir[NORTH] || c.dir[SOUTH], horiz = c.dir[EAST] || c.dir[WEST];
            if (vert) {
                cap_v++;
                used_v += used;
                if (c.long_line) {
                    cap_lv++;
                    used_lv += used;
                }
            }
            if (horiz) {
                cap_h++;
                used_h += used;
                if (c.long_line) {
                    cap_lh++;
                    used_lh += used;
                }
            }
        }
        if (dump_tiles)
            for (auto &h : here)
                std::fprintf(tiles_out, "%d\t%d\t%s\t%d\t%d\n", tx, ty, h.first.c_str(), h.second.first,
                             h.second.second);
        const int x = tx, y = ty;
        max_x = std::max(max_x, x);
        max_y = std::max(max_y, y);
        tiles.emplace_back(std::make_pair(x, y), cell);
    }

    auto pct = [](long u, long c) { return c ? 100.0 * double(u) / double(c) : 0.0; };
    std::fprintf(out, "# nextpnr routing-utilization: tracks of the INT tiles that a net holds (after routing; a track counted once, at its BEG)\n");
    std::fprintf(out, "INT tiles %d, grid %d x %d\n", int(tiles.size()), max_x + 1, max_y + 1);
    std::fprintf(out, "Global Vertical Routing Utilization    = %.4f %%  (%ld of %ld track-tiles)\n", pct(used_v, cap_v),
                 used_v, cap_v);
    std::fprintf(out, "Global Horizontal Routing Utilization  = %.4f %%  (%ld of %ld track-tiles)\n", pct(used_h, cap_h),
                 used_h, cap_h);
    std::fprintf(out, "  of them long lines: vertical %.4f %% (%ld of %ld), horizontal %.4f %% (%ld of %ld)\n",
                 pct(used_lv, cap_lv), used_lv, cap_lv, pct(used_lh, cap_lh), used_lh, cap_lh);
    std::fprintf(out, "\nby segment (capacity in track-tiles, used, %%):\n");
    for (auto &b : by_segment)
        std::fprintf(out, "  %-10s %9ld %9ld %7.3f%%\n", b.first.c_str(), b.second.first, b.second.second,
                     pct(b.second.second, b.second.first));
    if (tiles_out)
        std::fclose(tiles_out);
    log_info("routing-utilization: global vertical %.2f%%, horizontal %.2f%%, written to %s\n", pct(used_v, cap_v),
             pct(used_h, cap_h), path.c_str());

    // per direction, a grid of the INT tiles' capacity and use, summed in aligned windows
    const int W = max_x + 1, H = max_y + 1;
    std::fprintf(out, "\nCongestion by direction: the most congested aligned window of each size (used / capacity of "
                      "that direction's tracks), and the largest window at 85%% or more\n");
    std::fprintf(out, "%-6s", "dir");
    const std::vector<int> sizes = {1, 2, 4, 8, 16, 32, 64};
    for (int s : sizes)
        std::fprintf(out, " %8s", (std::to_string(s) + "x" + std::to_string(s)).c_str());
    std::fprintf(out, "   region at 85%%  where (lower left -> upper right, INT tile X Y)\n");
    for (int d = 0; d < NDIR; d++) {
        std::vector<long> cap(size_t(W) * H, 0), used(size_t(W) * H, 0);
        for (auto &t : tiles) {
            cap[size_t(t.first.second) * W + t.first.first] += t.second.cap[d];
            used[size_t(t.first.second) * W + t.first.first] += t.second.used[d];
        }
        std::fprintf(out, "%-6s", dir_name[d]);
        int region = 0;
        double region_cong = 0;
        int rx = 0, ry = 0;
        for (int s : sizes) {
            double best = 0;
            int bx = 0, by = 0;
            for (int y0 = 0; y0 < H; y0 += s)
                for (int x0 = 0; x0 < W; x0 += s) {
                    long c = 0, u = 0;
                    for (int y = y0; y < std::min(H, y0 + s); y++)
                        for (int x = x0; x < std::min(W, x0 + s); x++) {
                            c += cap[size_t(y) * W + x];
                            u += used[size_t(y) * W + x];
                        }
                    // a window that is mostly not fabric (a column of block RAM, the edge) is judged on the tracks it has
                    if (c == 0)
                        continue;
                    const double r = double(u) / double(c);
                    if (r > best) {
                        best = r;
                        bx = x0;
                        by = y0;
                    }
                }
            std::fprintf(out, " %7.2f%%", 100 * best);
            if (best >= 0.85) {
                region = s;
                region_cong = best;
                rx = bx;
                ry = by;
            }
        }
        if (region)
            std::fprintf(out, "   %dx%d (%.2f%%)  X%dY%d -> X%dY%d\n", region, region, 100 * region_cong, rx, ry,
                         std::min(W - 1, rx + region - 1), std::min(H - 1, ry + region - 1));
        else
            std::fprintf(out, "   none\n");
    }
    std::fclose(out);
}

NEXTPNR_NAMESPACE_END

NEXTPNR_NAMESPACE_BEGIN

// -o congestion-estimate=<file>: the RUDY estimate placer_heap's congestion spreading makes (each net's wire spread
// over its bounding box), made from the placement alone, on the INT tiles' grid, and with what the placer's lacks:
//   - by direction: a net's wire to the north of its driver is demand on the north tracks, and so on, not one figure
//     for every direction;
//   - against capacity: a tile's demand over the tracks it has in that direction (the tracks -o routing-utilization
//     counts), not a share of the median tile, so 85% means the same as in Vivado's report;
//   - Steiner length, not the bounding box's half perimeter, for a net of many pins (Cheng's q(n));
//   - a term for the connections a net makes whatever its box, which RUDY misses: a net whose pins share an INT
//     tile still takes a track to bounce through, and a sink costs a track into its tile.
// The weights of those terms are fitted against the tracks Vivado's own routes take on the same placements
// (vivado-import-ci/timing/rudy_fit.py); -o congestion-estimate-tiles writes the per-tile terms the fit reads.
// The INT tiles' grid, with each tile's tracks by direction: built once (XilinxImpl::steiner_grid()), copied for each
// estimate, which fills in the demand.
struct IntTile
{
    int x, y; // the X and Y of the name
    std::array<int, NDIR> cap{};
    std::array<double, NDIR> span{}; // sum over nets of q * extent in d / box area
    double count = 0;                // sum over nets of (pins - 1) / box area
    // the Steiner allocation: tracks started here, by direction, and long lines tapped here, by axis
    std::array<double, NDIR> alloc{};
    std::array<int, 2> cap_long{};
    std::array<double, 2> alloc_long{};
};
struct SteinerGrid
{
    std::vector<IntTile> ints;
    std::vector<std::vector<std::pair<int, int>>> row; // per grid row, (grid x, index into ints) sorted by grid x
    int W = 0, H = 0;                                   // the X and Y of the INT tiles' names
    std::vector<int> at;                                // INT tile at (X, Y), or -1
    // the INT tile a grid location routes through: the nearest in its grid row
    int int_of(Loc l) const
    {
        if (l.y < 0 || l.y >= int(row.size()))
            return -1;
        const auto &r = row.at(l.y);
        if (r.empty())
            return -1;
        auto it = std::lower_bound(r.begin(), r.end(), std::make_pair(l.x, -1));
        if (it == r.end())
            return std::prev(it)->second;
        if (it != r.begin() && l.x - std::prev(it)->first < it->first - l.x)
            return std::prev(it)->second;
        return it->second;
    }
};

namespace {
// The Steiner allocation: each net's tree (a rectilinear minimum spanning tree grown from its driver, or a trunk
// through the driver for a net of very many pins); each edge diagonals as far as it goes both ways, then an L, the one
// of its two whose tiles are the less used so far, each straight run cut into the tracks a router would take: a long
// line for every whole span of one (18 tiles vertically, 12 horizontally), then hexes (vertical) or quads
// (horizontal), doubles and singles.  A track is put down in the tile it starts from, as -o routing-utilization
// counts it.  int_of_cell gives the INT tile a cell routes through (-1: none, or not placed).  Returns the tree edges.
long steiner_allocate(Context *ctx, SteinerGrid &g, const std::function<int(const CellInfo *)> &int_of_cell)
{
    auto &ints = g.ints;
    const int W = g.W, H = g.H;
    auto &at = g.at;
    for (auto &t : ints) {
        t.alloc = {};
        t.alloc_long = {};
    }
    auto tile_at = [&](int x, int y) -> IntTile * {
        if (x < 0 || y < 0 || x >= W || y >= H)
            return nullptr;
        const int i = at[size_t(y) * W + x];
        return i < 0 ? nullptr : &ints[i];
    };
    const int step_x[NDIR] = {0, 0, 1, -1}, step_y[NDIR] = {1, -1, 0, 0};
    // the tracks the net being allocated has put down already, by tile and direction: its other edges share them,
    // as a router's Steiner tree shares its trunk
    std::unordered_set<long> own;
    auto own_key = [&](IntTile *t, int k) { return long(t - ints.data()) * 16 + k; };
    // a straight run of n tiles from (x, y) in direction d: its cost so far (the use of the tiles it starts tracks
    // in), and, if commit, the tracks put down
    auto run = [&](int x, int y, int d, int n, bool commit) -> double {
        const bool vert = d == NORTH || d == SOUTH;
        const int span_long = vert ? 18 : 12;
        const int lens[3] = {vert ? 6 : 4, 2, 1};
        double cost = 0;
        while (n > 0) {
            IntTile *t = tile_at(x, y);
            int l;
            if (n >= span_long) {
                l = span_long;
                if (t && !own.count(own_key(t, 8 + d))) {
                    if (commit) {
                        t->alloc_long[vert ? 0 : 1] += 1;
                        own.insert(own_key(t, 8 + d));
                    } else
                        cost += t->cap_long[vert ? 0 : 1] ? t->alloc_long[vert ? 0 : 1] / t->cap_long[vert ? 0 : 1] : 1;
                }
            } else {
                l = 1;
                for (int k : lens)
                    if (k <= n) {
                        l = k;
                        break;
                    }
                if (t && !own.count(own_key(t, d))) {
                    if (commit) {
                        t->alloc[d] += 1;
                        own.insert(own_key(t, d));
                    } else
                        cost += t->cap[d] ? t->alloc[d] / t->cap[d] : 1;
                }
            }
            x += step_x[d] * l;
            y += step_y[d] * l;
            n -= l;
        }
        return cost;
    };
    auto hrun = [&](int x0, int x1, int y, bool commit) {
        return x1 == x0 ? 0.0 : run(x0, y, x1 > x0 ? EAST : WEST, std::abs(x1 - x0), commit);
    };
    auto vrun = [&](int x, int y0, int y1, bool commit) {
        return y1 == y0 ? 0.0 : run(x, y0, y1 > y0 ? NORTH : SOUTH, std::abs(y1 - y0), commit);
    };
    // a diagonal track (NE6: 4 rows and 2 columns; NE2: 1 and 1) counts in both of its directions, as the
    // measurement counts it
    auto diagonal = [&](int x, int y, int dv, int dh) {
        IntTile *t = tile_at(x, y);
        if (t && !own.count(own_key(t, 4 + dv * 2 + (dh - EAST)))) {
            own.insert(own_key(t, 4 + dv * 2 + (dh - EAST)));
            t->alloc[dv] += 1;
            t->alloc[dh] += 1;
        }
    };
    auto edge = [&](int ax, int ay, int bx, int by) {
        // as far as the connection goes both ways, diagonals from its start: hexes, then doubles
        const int sx = bx > ax ? 1 : -1, sy = by > ay ? 1 : -1;
        const int dv = sy > 0 ? NORTH : SOUTH, dh = sx > 0 ? EAST : WEST;
        while (std::abs(by - ay) >= 4 && std::abs(bx - ax) >= 2) {
            diagonal(ax, ay, dv, dh);
            ax += 2 * sx;
            ay += 4 * sy;
        }
        while (ay != by && ax != bx) {
            diagonal(ax, ay, dv, dh);
            ax += sx;
            ay += sy;
        }
        // the rest straight: horizontal then vertical, or vertical then horizontal
        const double c1 = hrun(ax, bx, ay, false) + vrun(bx, ay, by, false);
        const double c2 = vrun(ax, ay, by, false) + hrun(ax, bx, by, false);
        if (c1 <= c2) {
            hrun(ax, bx, ay, true);
            vrun(bx, ay, by, true);
        } else {
            vrun(ax, ay, by, true);
            hrun(ax, bx, by, true);
        }
    };
    long edges = 0;
    {
        // the smaller nets first: a router finds them their short routes, the big ones go round
        std::vector<std::pair<long, std::vector<std::pair<int, int>>>> trees;
        for (auto &np : ctx->nets) {
            NetInfo *ni = np.second.get();
            if (ni->driver.cell == nullptr || ni->users.empty())
                continue;
            if (ni->name == ctx->id("$PACKER_GND_NET") || ni->name == ctx->id("$PACKER_VCC_NET"))
                continue;
            const std::string dt = ni->driver.cell->type.str(ctx);
            if (dt.rfind("BUFG", 0) == 0 || dt.rfind("BUFH", 0) == 0 || dt == "BUFR" || dt == "BUFIO" ||
                dt == "BUFMRCE")
                continue;
            const int d0 = int_of_cell(ni->driver.cell);
            if (d0 < 0)
                continue;
            std::vector<std::pair<int, int>> pts = {{ints[d0].x, ints[d0].y}};
            dict<std::pair<int, int>, int> seen;
            seen[pts[0]] = 1;
            int minx = pts[0].first, maxx = minx, miny = pts[0].second, maxy = miny;
            for (auto &u : ni->users) {
                if (u.cell == nullptr)
                    continue;
                const int si = int_of_cell(u.cell);
                if (si < 0)
                    continue;
                std::pair<int, int> pt{ints[si].x, ints[si].y};
                if (seen.count(pt))
                    continue;
                seen[pt] = 1;
                pts.push_back(pt);
                minx = std::min(minx, pt.first);
                maxx = std::max(maxx, pt.first);
                miny = std::min(miny, pt.second);
                maxy = std::max(maxy, pt.second);
            }
            if (pts.size() < 2)
                continue;
            trees.emplace_back(long(maxx - minx) + (maxy - miny), std::move(pts));
        }
        std::stable_sort(trees.begin(), trees.end(),
                         [](const auto &a, const auto &b) { return a.first < b.first; });
        for (auto &tr : trees) {
            auto &pts = tr.second;
            own.clear();
            const int n = int(pts.size());
            if (n > 1000) {
                // a vertical trunk through the driver, and a stub from each pin to it
                std::vector<int> ys;
                for (auto &p : pts)
                    ys.push_back(p.second);
                const int ylo = *std::min_element(ys.begin(), ys.end()), yhi = *std::max_element(ys.begin(), ys.end());
                const int tx = pts[0].first, ty = pts[0].second;
                vrun(tx, ty, yhi, true);
                vrun(tx, ty, ylo, true);
                for (int i = 1; i < n; i++)
                    hrun(tx, pts[i].first, pts[i].second, true);
                edges += n;
                continue;
            }
            // Prim's, from the driver
            std::vector<int> best(n, INT32_MAX), parent(n, 0);
            std::vector<bool> in(n, false);
            best[0] = 0;
            for (int k = 0; k < n; k++) {
                int u = -1;
                for (int i = 0; i < n; i++)
                    if (!in[i] && (u < 0 || best[i] < best[u]))
                        u = i;
                in[u] = true;
                if (u != 0) {
                    edge(pts[parent[u]].first, pts[parent[u]].second, pts[u].first, pts[u].second);
                    edges++;
                }
                for (int i = 0; i < n; i++)
                    if (!in[i]) {
                        const int dd = std::abs(pts[i].first - pts[u].first) + std::abs(pts[i].second - pts[u].second);
                        if (dd < best[i]) {
                            best[i] = dd;
                            parent[i] = u;
                        }
                    }
            }
        }
    }
    return edges;
}
} // namespace

const SteinerGrid &XilinxImpl::steiner_grid()
{
    if (steiner_grid_)
        return *steiner_grid_;
    static const std::regex int_name(R"(^INT_[LR]_X(\d+)Y(\d+)$)");
    dict<int32_t, std::vector<WireClass>> type_classes;
    // INT tiles: per grid row, (grid x, index into ints) sorted by grid x
    auto g = std::make_shared<SteinerGrid>();
    auto &ints = g->ints;
    auto &row = g->row;
    row.resize(ctx->chip_info->height);
    int max_x = 0, max_y = 0;
    for (int tile = 0; tile < ctx->chip_info->tile_insts.ssize(); tile++) {
        std::smatch m;
        const std::string tn = tile_name(tile);
        if (!std::regex_match(tn, m, int_name))
            continue;
        const auto &td = chip_tile_info(ctx->chip_info, tile);
        auto &classes = type_classes[td.type_name];
        if (classes.empty()) {
            classes.resize(td.wires.ssize());
            for (int i = 0; i < td.wires.ssize(); i++)
                classes[i] = classify(IdString(td.wires[i].name).str(ctx));
        }
        IntTile it;
        it.x = std::stoi(m[1]);
        it.y = std::stoi(m[2]);
        for (int i = 0; i < td.wires.ssize(); i++) {
            const WireClass &c = classes[i];
            if (c.any && c.counted && !c.long_line)
                for (int d = 0; d < NDIR; d++)
                    it.cap[d] += c.dir[d];
            if (c.any && c.long_line)
                it.cap_long[(c.dir[NORTH] || c.dir[SOUTH]) ? 0 : 1]++;
        }
        int gx, gy;
        tile_xy(ctx->chip_info, tile, gx, gy);
        row.at(gy).emplace_back(gx, int(ints.size()));
        max_x = std::max(max_x, it.x);
        max_y = std::max(max_y, it.y);
        ints.push_back(it);
    }
    for (auto &r : row)
        std::sort(r.begin(), r.end());
    // the INT tiles by the X and Y of their names, for spreading a box
    g->W = max_x + 1;
    g->H = max_y + 1;
    g->at.assign(size_t(g->W) * g->H, -1);
    for (int i = 0; i < int(ints.size()); i++)
        g->at[size_t(ints[i].y) * g->W + ints[i].x] = i;
    steiner_grid_ = g;
    return *g;
}

void XilinxImpl::write_congestion_estimate(const std::string &path)
{
    SteinerGrid g = steiner_grid();
    auto &ints = g.ints;
    const int W = g.W, H = g.H;
    auto &at = g.at;
    auto int_of = [&](BelId bel) { return g.int_of(ctx->getBelLocation(bel)); };
    auto q = [](int pins) {
        // Cheng, "RISA: accurate and efficient placement routability modeling" (1994): the Steiner tree of a net
        // of n pins over its bounding box's half perimeter
        static const double t[] = {1.0, 1.0, 1.0, 1.0, 1.0828, 1.1536, 1.2206, 1.2823, 1.3385, 1.3991, 1.4493};
        if (pins <= 10)
            return t[std::max(0, pins)];
        if (pins <= 50)
            return 1.4493 + (pins - 10) * (2.7933 - 1.4493) / 40.0;
        return 2.7933 + 0.02616 * (pins - 50);
    };
    int nets = 0, skipped_clock = 0;
    for (auto &np : ctx->nets) {
        NetInfo *ni = np.second.get();
        if (ni->driver.cell == nullptr || ni->users.empty() || ni->driver.cell->bel == BelId())
            continue;
        if (ni->name == ctx->id("$PACKER_GND_NET") || ni->name == ctx->id("$PACKER_VCC_NET"))
            continue;
        // the global clock networks are not INT tracks
        const std::string dt = ni->driver.cell->type.str(ctx);
        if (dt.rfind("BUFG", 0) == 0 || dt.rfind("BUFH", 0) == 0 || dt == "BUFR" || dt == "BUFIO" || dt == "BUFMRCE") {
            skipped_clock++;
            continue;
        }
        const int d0 = int_of(ni->driver.cell->bel);
        if (d0 < 0)
            continue;
        const int dx = ints[d0].x, dy = ints[d0].y;
        int minx = dx, maxx = dx, miny = dy, maxy = dy, pins = 1;
        for (auto &u : ni->users) {
            if (u.cell == nullptr || u.cell->bel == BelId())
                continue;
            const int s = int_of(u.cell->bel);
            if (s < 0)
                continue;
            minx = std::min(minx, ints[s].x);
            maxx = std::max(maxx, ints[s].x);
            miny = std::min(miny, ints[s].y);
            maxy = std::max(maxy, ints[s].y);
            pins++;
        }
        if (pins < 2)
            continue;
        nets++;
        const double area = double(maxx - minx + 1) * double(maxy - miny + 1), qn = q(pins);
        const std::array<double, NDIR> ext = {qn * (maxy - dy) / area, qn * (dy - miny) / area,
                                              qn * (maxx - dx) / area, qn * (dx - minx) / area};
        const double cnt = (pins - 1) / area;
        for (int y = miny; y <= maxy; y++)
            for (int x = minx; x <= maxx; x++) {
                const int i = at[size_t(y) * W + x];
                if (i < 0)
                    continue;
                for (int d = 0; d < NDIR; d++)
                    ints[i].span[d] += ext[d];
                ints[i].count += cnt;
            }
    }
    const long edges = steiner_allocate(ctx, g, [&](const CellInfo *c) {
        return c->bel == BelId() ? -1 : g.int_of(ctx->getBelLocation(c->bel));
    });

    if (ctx->args.options.count("congestion-estimate-tiles")) {
        const std::string tp = ctx->args.options.at("congestion-estimate-tiles").as<std::string>();
        FILE *t = std::fopen(tp.c_str(), "w");
        if (!t)
            log_error("cannot write congestion-estimate-tiles file '%s'\n", tp.c_str());
        std::fprintf(t, "x\ty\tcapN\tcapS\tcapE\tcapW\tspanN\tspanS\tspanE\tspanW\tcount\tallocN\tallocS\tallocE\tallocW\tcapLV\tcapLH\tallocLV\tallocLH\n");
        for (auto &it : ints)
            std::fprintf(t, "%d\t%d\t%d\t%d\t%d\t%d\t%.5f\t%.5f\t%.5f\t%.5f\t%.5f\t%g\t%g\t%g\t%g\t%d\t%d\t%g\t%g\n", it.x,
                         it.y, it.cap[0], it.cap[1], it.cap[2], it.cap[3], it.span[0], it.span[1], it.span[2],
                         it.span[3], it.count, it.alloc[0], it.alloc[1], it.alloc[2], it.alloc[3], it.cap_long[0],
                         it.cap_long[1], it.alloc_long[0], it.alloc_long[1]);
        std::fclose(t);
    }
    // demand in tracks: a * span + b * count, per axis (fitted; see the comment above)
    const double a[NDIR] = {RUDY_A_V, RUDY_A_V, RUDY_A_H, RUDY_A_H}, b[NDIR] = {RUDY_B_V, RUDY_B_V, RUDY_B_H, RUDY_B_H};
    FILE *out = std::fopen(path.c_str(), "w");
    if (!out)
        log_error("cannot write congestion-estimate file '%s'\n", path.c_str());
    double dv = 0, dh = 0;
    long cv = 0, ch = 0;
    for (auto &it : ints) {
        dv += a[0] * (it.span[0] + it.span[1]) + 2 * b[0] * it.count;
        dh += a[2] * (it.span[2] + it.span[3]) + 2 * b[2] * it.count;
        cv += it.cap[0] + it.cap[1];
        ch += it.cap[2] + it.cap[3];
    }
    std::fprintf(out, "# nextpnr congestion-estimate: RUDY from the placement, by direction, against the INT tiles' "
                      "tracks (no routing)\n");
    std::fprintf(out, "nets %d (global clocks left out: %d)\n", nets, skipped_clock);
    std::fprintf(out, "Estimated Global Vertical Routing Utilization    = %.4f %%\n", cv ? 100 * dv / cv : 0.0);
    std::fprintf(out, "Estimated Global Horizontal Routing Utilization  = %.4f %%\n", ch ? 100 * dh / ch : 0.0);
    {
        double av = 0, ah = 0, alv = 0, alh = 0, ov[NDIR] = {}, ovl[2] = {};
        long clv = 0, clh = 0;
        int over_tiles[NDIR] = {};
        for (auto &it : ints) {
            av += it.alloc[0] + it.alloc[1];
            ah += it.alloc[2] + it.alloc[3];
            alv += it.alloc_long[0];
            alh += it.alloc_long[1];
            clv += it.cap_long[0];
            clh += it.cap_long[1];
            for (int d = 0; d < NDIR; d++)
                if (it.alloc[d] > it.cap[d]) {
                    ov[d] += it.alloc[d] - it.cap[d];
                    over_tiles[d]++;
                }
            for (int k = 0; k < 2; k++)
                ovl[k] += std::max(0.0, it.alloc_long[k] - it.cap_long[k]);
        }
        std::fprintf(out, "\nSteiner allocation: %ld tree edges, each an L, cut into long lines, hexes or quads, "
                          "doubles and singles\n", edges);
        std::fprintf(out, "Allocated Global Vertical Routing Utilization    = %.4f %%  (%.0f of %ld track-tiles)\n",
                     cv ? 100 * av / cv : 0.0, av, cv);
        std::fprintf(out, "Allocated Global Horizontal Routing Utilization  = %.4f %%  (%.0f of %ld track-tiles)\n",
                     ch ? 100 * ah / ch : 0.0, ah, ch);
        std::fprintf(out, "  long lines: vertical %.4f %% (%.0f of %ld), horizontal %.4f %% (%.0f of %ld)\n",
                     clv ? 100 * alv / clv : 0.0, alv, clv, clh ? 100 * alh / clh : 0.0, alh, clh);
        std::fprintf(out, "Overflow (tracks wanted beyond a tile's own, summed):");
        for (int d = 0; d < NDIR; d++)
            std::fprintf(out, " %s %.0f in %d tiles;", dir_name[d], ov[d], over_tiles[d]);
        std::fprintf(out, " long lines V %.0f, H %.0f\n", ovl[0], ovl[1]);
        log_info("congestion-estimate: Steiner allocation %.2f%% vertical, %.2f%% horizontal, overflow N %.0f S %.0f "
                 "E %.0f W %.0f\n", cv ? 100 * av / cv : 0.0, ch ? 100 * ah / ch : 0.0, ov[0], ov[1], ov[2], ov[3]);
    }
    for (int pass = 0; pass < 2; pass++) {
    std::fprintf(out, "\n%s congestion by direction: the most congested aligned window of each size\n%-6s",
                 pass ? "Allocated" : "RUDY", "dir");
    const std::vector<int> sizes = {1, 2, 4, 8, 16, 32, 64};
    for (int s : sizes)
        std::fprintf(out, " %8s", (std::to_string(s) + "x" + std::to_string(s)).c_str());
    std::fprintf(out, "   region at 85%%  where (lower left -> upper right, INT tile X Y)\n");
    for (int d = 0; d < NDIR; d++) {
        std::vector<double> cap(size_t(W) * H, 0), dem(size_t(W) * H, 0);
        for (auto &it : ints) {
            cap[size_t(it.y) * W + it.x] += it.cap[d];
            dem[size_t(it.y) * W + it.x] += pass ? it.alloc[d] : a[d] * it.span[d] + b[d] * it.count;
        }
        std::fprintf(out, "%-6s", dir_name[d]);
        int region = 0, rx = 0, ry = 0;
        double region_cong = 0;
        for (int s : sizes) {
            double best = 0;
            int bx = 0, by = 0;
            for (int y0 = 0; y0 < H; y0 += s)
                for (int x0 = 0; x0 < W; x0 += s) {
                    double c = 0, u = 0;
                    for (int y = y0; y < std::min(H, y0 + s); y++)
                        for (int x = x0; x < std::min(W, x0 + s); x++) {
                            c += cap[size_t(y) * W + x];
                            u += dem[size_t(y) * W + x];
                        }
                    if (c > 0 && u / c > best) {
                        best = u / c;
                        bx = x0;
                        by = y0;
                    }
                }
            std::fprintf(out, " %7.2f%%", 100 * best);
            if (best >= 0.85) {
                region = s;
                region_cong = best;
                rx = bx;
                ry = by;
            }
        }
        if (region)
            std::fprintf(out, "   %dx%d (%.2f%%)  X%dY%d -> X%dY%d\n", region, region, 100 * region_cong, rx, ry,
                         std::min(W - 1, rx + region - 1), std::min(H - 1, ry + region - 1));
        else
            std::fprintf(out, "   none\n");
    }
    }
    std::fclose(out);
    log_info("congestion-estimate: global vertical %.2f%%, horizontal %.2f%% (estimated), written to %s\n",
             cv ? 100 * dv / cv : 0.0, ch ? 100 * dh / ch : 0.0, path.c_str());
}

// placer_heap's congestion spreading with -o congestion-model=steiner: for cells at the locations loc_of gives (the
// placer's, before any bel is bound), the Steiner allocation's tracks over each INT tile's own, the larger of its
// vertical and horizontal, with the calibration against Vivado's routes (the allocation under-counts, about 1.2x
// vertically and 1.3x horizontally on six designs) and smoothed over 5x5 INT tiles (single tiles were where it agreed
// least).  Per grid tile, that of the INT tile it routes through; 1.0 is full.
bool XilinxImpl::getPlacementCongestion(const std::function<bool(const CellInfo *, Loc &)> &loc_of,
                                       std::vector<std::vector<float>> &congestion,
                                std::vector<std::vector<float>> *horizontal) const
{
    auto *self = const_cast<XilinxImpl *>(this);
    SteinerGrid g = self->steiner_grid();
    const auto &opt = ctx->args.options;
    const double kv = opt.count("congestion-scale-v") ? std::stod(opt.at("congestion-scale-v").as<std::string>()) : 1.2;
    const double kh = opt.count("congestion-scale-h") ? std::stod(opt.at("congestion-scale-h").as<std::string>()) : 1.3;
    const int rad = opt.count("congestion-smooth") ? std::stoi(opt.at("congestion-smooth").as<std::string>()) : 2;
    steiner_allocate(ctx, g, [&](const CellInfo *c) {
        Loc l;
        if (!loc_of(c, l))
            return -1;
        return g.int_of(l);
    });
    const int W = g.W, H = g.H;
    std::vector<double> util(size_t(W) * H, 0), util_h(size_t(W) * H, 0);
    // per INT tile, the more used axis; summed over the window as demand over capacity
    std::vector<double> dv(size_t(W) * H, 0), cvv(size_t(W) * H, 0), dh(size_t(W) * H, 0), chh(size_t(W) * H, 0);
    for (auto &t : g.ints) {
        const size_t i = size_t(t.y) * W + t.x;
        dv[i] = kv * (t.alloc[0] + t.alloc[1]);
        cvv[i] = t.cap[0] + t.cap[1];
        dh[i] = kh * (t.alloc[2] + t.alloc[3]);
        chh[i] = t.cap[2] + t.cap[3];
    }
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            double a = 0, b = 0, c = 0, d = 0;
            for (int yy = std::max(0, y - rad); yy <= std::min(H - 1, y + rad); yy++)
                for (int xx = std::max(0, x - rad); xx <= std::min(W - 1, x + rad); xx++) {
                    const size_t i = size_t(yy) * W + xx;
                    a += dv[i];
                    b += cvv[i];
                    c += dh[i];
                    d += chh[i];
                }
            const double uv = b > 0 ? a / b : 0.0, uh = d > 0 ? c / d : 0.0;
            util[size_t(y) * W + x] = horizontal ? uv : std::max(uv, uh);
            util_h[size_t(y) * W + x] = uh;
        }
    const int GX = ctx->getGridDimX(), GY = ctx->getGridDimY();
    congestion.assign(GX, std::vector<float>(GY, 0.0f));
    if (horizontal)
        horizontal->assign(GX, std::vector<float>(GY, 0.0f));
    for (int x = 0; x < GX; x++)
        for (int y = 0; y < GY; y++) {
            const int i = g.int_of(Loc(x, y, 0));
            if (i < 0)
                continue;
            const size_t k = size_t(g.ints[i].y) * W + g.ints[i].x;
            congestion[x][y] = float(util[k]);
            if (horizontal)
                (*horizontal)[x][y] = float(util_h[k]);
        }
    return true;
}

// The placement's routability in a few figures, for -o place-metrics's "fom:" line (autotune reads them): the Steiner
// allocation of the placed design, calibrated and smoothed as for the placers (getPlacementCongestion), over the INT
// tiles: the global use of the tracks by axis, the peak and 99th percentile of the window utilisation, the share of INT
// tiles above full, and the overflow beyond full summed over the tiles per tile; and the unsmoothed overflow (tracks
// wanted beyond a tile's own, summed, over all the tracks), the allocation's own figure.
XilinxImpl::SteinerSummary XilinxImpl::steiner_summary()
{
    SteinerSummary r;
    SteinerGrid g = steiner_grid();
    const auto &opt = ctx->args.options;
    const double kv = opt.count("congestion-scale-v") ? std::stod(opt.at("congestion-scale-v").as<std::string>()) : 1.2;
    const double kh = opt.count("congestion-scale-h") ? std::stod(opt.at("congestion-scale-h").as<std::string>()) : 1.3;
    const int rad = opt.count("congestion-smooth") ? std::stoi(opt.at("congestion-smooth").as<std::string>()) : 2;
    steiner_allocate(ctx, g, [&](const CellInfo *c) { return c->bel == BelId() ? -1 : g.int_of(ctx->getBelLocation(c->bel)); });
    const int W = g.W, H = g.H;
    std::vector<double> dv(size_t(W) * H, 0), cvv(size_t(W) * H, 0), dh(size_t(W) * H, 0), chh(size_t(W) * H, 0);
    double av = 0, cv = 0, ah = 0, ch = 0, raw_ovf = 0, raw_cap = 0;
    for (auto &t : g.ints) {
        const size_t i = size_t(t.y) * W + t.x;
        dv[i] = kv * (t.alloc[0] + t.alloc[1]);
        cvv[i] = t.cap[0] + t.cap[1];
        dh[i] = kh * (t.alloc[2] + t.alloc[3]);
        chh[i] = t.cap[2] + t.cap[3];
        av += dv[i], cv += cvv[i], ah += dh[i], ch += chh[i];
        for (int d = 0; d < 4; d++) {
            raw_ovf += std::max(0.0, double(t.alloc[d]) - double(t.cap[d]));
            raw_cap += t.cap[d];
        }
    }
    std::vector<double> u;
    u.reserve(g.ints.size());
    for (auto &t : g.ints) {
        double a = 0, b = 0, c = 0, d = 0;
        for (int yy = std::max(0, t.y - rad); yy <= std::min(H - 1, t.y + rad); yy++)
            for (int xx = std::max(0, t.x - rad); xx <= std::min(W - 1, t.x + rad); xx++) {
                const size_t i = size_t(yy) * W + xx;
                a += dv[i], b += cvv[i], c += dh[i], d += chh[i];
            }
        u.push_back(std::max(b > 0 ? a / b : 0.0, d > 0 ? c / d : 0.0));
    }
    if (u.empty())
        return r;
    r.valid = true;
    r.util_v = cv > 0 ? av / cv : 0;
    r.util_h = ch > 0 ? ah / ch : 0;
    for (double x : u) {
        r.hot += x > 1.0;
        r.over += std::max(0.0, x - 1.0);
    }
    r.hot /= u.size();
    r.over /= u.size();
    std::sort(u.begin(), u.end());
    r.peak = u.back();
    r.p99 = u[std::min(u.size() - 1, size_t(0.99 * u.size()))];
    r.raw_ovf = raw_cap > 0 ? raw_ovf / raw_cap : 0;
    return r;
}

NEXTPNR_NAMESPACE_END

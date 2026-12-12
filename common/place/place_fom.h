/*
 *  nextpnr -- Next Generation Place and Route
 *
 *  Placement figures of merit that predict the routed result, shared by the placement report
 *  (himbaechel/uarch/xilinx/place_metrics.cc) and, for feedback, by the placers.
 *
 *  Path winding.  A critical path as a polyline through its cells' tiles:
 *    tortuosity  its length over the distance from its first cell to its last (at least min_span): 1 is a straight path
 *    reversals   steps of min_step tiles or more in one axis against that axis's previous direction
 *    turning     the sum of the absolute changes of heading between successive steps, in half-turns: 0 for a straight
 *                path, 1 for each full reversal; a zig-zag counts every bend
 *  On the photoframe (legend64 sonata, xc7a50t) reversals and turning ranked the routed Fmax of the layouts that
 *  routed better than the post-placement Fmax estimate did, which ranked them backwards.
 *
 *  Routing demand.  RUDY (rectangular uniform wire density): each net spreads (w + h) / (w * h) * sqrt(pins - 1) over
 *  the tiles of its bounding box; nets of more than big_pins pins are global (clocks, resets) and left out.  Its
 *  overflow above a level, per placed cell, and the share of placed cells in tiles above hot_level, separated the
 *  photoframe layouts router2 could route from those it could not.  From the demand a resistivity
 *  rho = 1 + (demand / cap)^2 per tile: a connection's congested length is its Manhattan length times the mean
 *  resistivity of its bounding box, so crossing congestion costs more than its length.  Box means come from a summed
 *  area table, O(1) per connection, cheap enough for a placer's inner loop.
 *
 *  Permission to use, copy, modify, and/or distribute this software for any
 *  purpose with or without fee is hereby granted, provided that the above
 *  copyright notice and this permission notice appear in all copies.
 */

#ifndef PLACE_FOM_H
#define PLACE_FOM_H

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <vector>

#include "nextpnr_namespaces.h"

NEXTPNR_NAMESPACE_BEGIN

namespace PlaceFom {

struct Winding
{
    double tortuosity = 1.0;
    int reversals = 0;
    double turning = 0.0;
    int length = 0, span = 0;
};

// pts: (x, y) of the cells in path order
template <typename Pt> Winding path_winding(const std::vector<Pt> &pts, int min_step = 3, int min_span = 4)
{
    Winding w;
    if (pts.size() < 2)
        return w;
    for (size_t i = 0; i + 1 < pts.size(); i++)
        w.length += std::abs(pts[i + 1].x - pts[i].x) + std::abs(pts[i + 1].y - pts[i].y);
    w.span = std::abs(pts.back().x - pts.front().x) + std::abs(pts.back().y - pts.front().y);
    w.tortuosity = double(w.length) / std::max(min_span, w.span);
    int last_x = 0, last_y = 0;
    double head = 0, turn = 0;
    bool have_head = false;
    for (size_t i = 0; i + 1 < pts.size(); i++) {
        const int dx = pts[i + 1].x - pts[i].x, dy = pts[i + 1].y - pts[i].y;
        if (std::abs(dx) >= min_step) {
            const int s = dx > 0 ? 1 : -1;
            if (last_x != 0 && s != last_x)
                w.reversals++;
            last_x = s;
        }
        if (std::abs(dy) >= min_step) {
            const int s = dy > 0 ? 1 : -1;
            if (last_y != 0 && s != last_y)
                w.reversals++;
            last_y = s;
        }
        if (dx == 0 && dy == 0)
            continue;
        const double hd = std::atan2(double(dy), double(dx));
        if (have_head) {
            const double dd = std::abs(hd - head);
            turn += std::min(dd, 2 * M_PI - dd);
        }
        head = hd;
        have_head = true;
    }
    w.turning = turn / M_PI;
    return w;
}

class RoutingDemand
{
  public:
    int width = 0, height = 0;
    double cap = 250.0;

    void reset(int w, int h)
    {
        width = w;
        height = h;
        diff.assign(size_t(w + 1) * (h + 1), 0.0);
        dem.assign(size_t(w) * h, 0.0);
        rho_sat.assign(size_t(w + 1) * (h + 1), 0.0);
    }
    // a net of the given pin count whose bounding box is [x0, x1] x [y0, y1], inclusive
    void add_net(int x0, int y0, int x1, int y1, int pins)
    {
        if (pins < 2)
            return;
        x0 = clampx(x0), x1 = clampx(x1), y0 = clampy(y0), y1 = clampy(y1);
        const double w = x1 - x0 + 1, h = y1 - y0 + 1;
        const double d = (w + h) / (w * h) * std::sqrt(double(std::max(1, pins - 1)));
        // a 2D difference array: the rectangle in O(1), all of them summed in finish()
        diff[at1(x0, y0)] += d;
        diff[at1(x1 + 1, y0)] -= d;
        diff[at1(x0, y1 + 1)] -= d;
        diff[at1(x1 + 1, y1 + 1)] += d;
    }
    // sum the nets into the demand and build the resistivity's summed area table
    void finish(double cap_)
    {
        cap = cap_;
        for (int x = 0; x < width; x++)
            for (int y = 0; y < height; y++) {
                double v = diff[at1(x, y)];
                if (x > 0)
                    v += acc(x - 1, y);
                if (y > 0)
                    v += acc(x, y - 1);
                if (x > 0 && y > 0)
                    v -= acc(x - 1, y - 1);
                dem[size_t(x) * height + y] = v; // prefix sum of the differences is the demand itself
            }
        for (int x = 0; x < width; x++)
            for (int y = 0; y < height; y++) {
                const double r = rho(x, y);
                rho_sat[at1(x + 1, y + 1)] =
                        r + rho_sat[at1(x, y + 1)] + rho_sat[at1(x + 1, y)] - rho_sat[at1(x, y)];
            }
    }
    double demand(int x, int y) const { return dem[size_t(clampx(x)) * height + clampy(y)]; }
    double rho(int x, int y) const
    {
        const double q = demand(x, y) / cap;
        return 1.0 + q * q;
    }
    // mean resistivity over [x0, x1] x [y0, y1]
    double box_rho(int x0, int y0, int x1, int y1) const
    {
        if (x0 > x1)
            std::swap(x0, x1);
        if (y0 > y1)
            std::swap(y0, y1);
        x0 = clampx(x0), x1 = clampx(x1), y0 = clampy(y0), y1 = clampy(y1);
        const double s = rho_sat[at1(x1 + 1, y1 + 1)] - rho_sat[at1(x0, y1 + 1)] - rho_sat[at1(x1 + 1, y0)] +
                         rho_sat[at1(x0, y0)];
        return s / (double(x1 - x0 + 1) * (y1 - y0 + 1));
    }
    // a connection's Manhattan length weighted by the congestion it crosses
    double congested_length(int x0, int y0, int x1, int y1) const
    {
        const int len = std::abs(x1 - x0) + std::abs(y1 - y0);
        return len == 0 ? 0.0 : len * box_rho(x0, y0, x1, y1);
    }

  private:
    std::vector<double> diff, dem, rho_sat;
    size_t at1(int x, int y) const { return size_t(x) * (height + 1) + y; }
    double acc(int x, int y) const { return dem[size_t(x) * height + y]; }
    int clampx(int x) const { return std::max(0, std::min(width - 1, x)); }
    int clampy(int y) const { return std::max(0, std::min(height - 1, y)); }
};

} // namespace PlaceFom

NEXTPNR_NAMESPACE_END

#endif

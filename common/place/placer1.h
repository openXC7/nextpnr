/*
 *  nextpnr -- Next Generation Place and Route
 *
 *  Copyright (C) 2018  Claire Xenia Wolf <claire@yosyshq.com>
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
 *
 */
#ifndef PLACE_H
#define PLACE_H

#include "log.h"
#include "nextpnr.h"

NEXTPNR_NAMESPACE_BEGIN

struct Placer1Cfg
{
    Placer1Cfg(Context *ctx);
    float constraintWeight, netShareWeight;
    int minBelsForGridPick;
    float startTemp;
    int timingFanoutThresh;
    bool timing_driven;
    int hpwl_scale_x, hpwl_scale_y;
    // VPR-style directed moves (placer1/directedMoves): besides the uniform move inside the range limit, a move to the
    // median of a cell's nets, a move of a critical cell into the region between its most critical driver and sink
    // (the feasible region), and a uniform move of a critical cell; an epsilon-greedy agent picks among them by the
    // cost each has recently saved.  Cells are critical at placer1/directedCrit (default 0.8) or above.
    bool directed_moves = false;
    float directed_crit = 0.8;
    // the refinement after an analytic placer: its starting temperature, its move window, the passes over the cells
    // per temperature, the exponent of the criticalities in the timing cost, and the timing cost's weight against the
    // wirelength's (lambda). (From pmnmalo/nextpnr-spartan, where the Spartan-3E refines by a warm annealing.)
    float refineTemp = 1e-7;
    int refineDiameter = 3;
    int passes = 15;
    float critExp = 8;
    float lambda = 0.5;
    // placer1/congestionWeight (0: off): a net's wire through tiles the architecture's congestion estimate
    // (Arch::getPlacementCongestion) reads above placer1/congestionTarget costs that much more per tile of it
    float congestionWeight, congestionTarget;
};

extern bool placer1(Context *ctx, Placer1Cfg cfg);
extern bool placer1_refine(Context *ctx, Placer1Cfg cfg);

NEXTPNR_NAMESPACE_END

#endif // PLACE_H

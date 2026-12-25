/*
 *  nextpnr -- Next Generation Place and Route
 *
 *  Copyright (C) 2019  gatecat <gatecat@ds0.me>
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
 *  [[cite]] HeAP
 *  Analytical Placement for Heterogeneous FPGAs, Marcel Gort and Jason H. Anderson
 *  https://janders.eecg.utoronto.ca/pdfs/marcelfpl12.pdf
 *
 *  [[cite]] SimPL
 *  SimPL: An Effective Placement Algorithm, Myung-Chul Kim, Dong-Jin Lee and Igor L. Markov
 *  http://www.ece.umich.edu/cse/awards/pdfs/iccad10-simpl.pdf
 */

#ifndef PLACER_HEAP_H
#define PLACER_HEAP_H
#include "log.h"
#include "nextpnr.h"

#include <functional>

NEXTPNR_NAMESPACE_BEGIN

struct PlacerHeapCfg
{
    PlacerHeapCfg(Context *ctx);

    float alpha, beta;
    float criticalityExponent;
    float timingWeight;
    bool timing_driven;
    // Congestion-driven spreading (prototype, off by default): estimate routing
    // congestion (RUDY) from the current placement and shrink the spreader's
    // effective bel capacity in hot tiles, so cells spread out of congested
    // regions the router cannot otherwise route.  congestionWeight scales how
    // hard hot tiles are penalised.
    bool congestionSpread;
    int legaliseEffort; // rip-up budget: max(5000, legaliseEffort * cells) legalisations
    float congestionWeight;
    // Wire supply for the congestion map, one entry per tile (y * width + x), in crossings of the grid's own
    // columns (horizontal) and rows (vertical); set by the arch.  With it the map is absolute: RUDY demand over
    // supply in bins of congestionBin x congestionBin tiles, and only bins above congestionTarget utilisation
    // are penalised.  Without it the map is relative to the median tile, as before.
    std::vector<float> congestionCapH, congestionCapV;
    int congestionBin = 6;
    float congestionTarget = 0.8f;
    // nets left out of the map: those driven by these cell types (the global clock network) or so named (the
    // constants), which have wire of their own
    pool<IdString> congestionIgnoreDrivers, congestionIgnoreNets;
    // placerHeap/congestionModel: "rudy" (the median-normalised RUDY map) or "steiner" (the architecture's estimate
    // of demand over capacity, Arch::getPlacementCongestion), the spreader shrinking a tile above congestionTarget
    std::string congestionModel; // (congestionTarget, above, serves the absolute map and this one)
    int congestionStall; // steiner: wirelength-only iterations without improvement before the map spreads
    float solverTolerance;
    bool placeAllAtOnce;
    // --placer-heap-seed FILE: lines "cell\tx\ty", the solver's starting
    // positions (an external placer's result, in tile coordinates) instead
    // of random ones.  --placer-heap-legalise-only: no solving at all --
    // spread and legalise the seeded positions once, then refine.
    std::string seedFile;
    bool legaliseOnly = false;
    float netShareWeight;
    bool parallelRefine;
    bool chainRipup;
    int cell_placement_timeout;

    int hpwl_scale_x, hpwl_scale_y;
    // the simulated annealing refinement's (Placer1Cfg's refineTemp, refineDiameter, passes, critExp, lambda)
    float refineTemp = 1e-7;
    int refineDiameter = 3;
    int refinePasses = 15;
    float refineCritExp = 8;
    float refineLambda = 0.5;
    int spread_scale_x, spread_scale_y;

    // These cell types will be randomly locked to prevent singular matrices
    pool<IdString> ioBufTypes;
    // These cell types are part of the same unit (e.g. slices split into
    // components) so will always be spread together
    std::vector<pool<BelBucketId>> cellGroups;

    // this is an optional callback to prioritise certain cells/clusters for legalisation
    std::function<float(Context *, CellInfo *)> get_cell_legalisation_weight = [](Context *, CellInfo *) { return 1; };

    bool disableCtrlSet;

    /*
    Control set API
    HeAP legalisation can be sped up by directly searching for nearby tiles to place an FF with a compatible control
    set. Only one shared control set is currently supported, however, as a full validity check is always performed too,
    this doesn't need to encompass every possible incompatibility (this is only for performance/QoR not correctness)

    ff_bel_bucket is the bel bucket ID for the flipflop (or logic cell if combined with LUT) bel type

    ff_control_set_groups contains the Z-location of flipflops in a control set group.
    Each entry in this represents a SLICE, i.e. the set of flipflops that share the control set. In XC7 this would be
    the two SLICEs in a tile.

    get_cell_control_set should return a unique index for every control set possibility. i.e. if this function returns
    the same value the flipflops could be placed in the same group.
    */

    BelBucketId ff_bel_bucket = BelBucketId();
    std::vector<std::vector<int>> ff_control_set_groups;

    // ctrl_set_max_radius is specified as a schedule per iteration, in general this should decrease over time
    std::vector<int> ctrl_set_max_radius;

    // TODO: control sets might have a hierarchy, like ultrascale+ CE vs CLK/SR
    std::function<int32_t(Context *, const CellInfo *)> get_cell_control_set = [](Context *, const CellInfo *) {
        return -1;
    };
};

extern bool placer_heap(Context *ctx, PlacerHeapCfg cfg);
NEXTPNR_NAMESPACE_END
#endif

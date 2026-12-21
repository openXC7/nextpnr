/*
 *  nextpnr -- Next Generation Place and Route
 *
 *  Copyright (C) 2022-23  gatecat <gatecat@ds0.me>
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
 *
 */

#ifndef PLACER_STATIC_H
#define PLACER_STATIC_H
#include "log.h"
#include "nextpnr.h"

#include <optional>

NEXTPNR_NAMESPACE_BEGIN

struct StaticRect
{
    StaticRect() : w(0), h(0) {};
    StaticRect(float w, float h) : w(w), h(h) {};
    float w, h;
    float area() const { return w * h; }
};

struct StaticCellGroupCfg
{
    // name of the group for debugging purposes
    IdString name;
    // bel buckets in this group
    pool<BelBucketId> bel_buckets;
    // cell & bel types in this group and the (normalised) area of that cell/bel type
    dict<IdString, StaticRect> cell_area, bel_area;
    // these cells (generally auxilliary CLB cells like RAMW; carry; MUX) are considered to have zero area when part of
    // a macro with other non-zero-area cells
    pool<IdString> zero_area_cells;
    // size of spacers to insert
    StaticRect spacer_rect{0.5, 0.5};
};

struct PlacerStaticCfg
{
    PlacerStaticCfg(Context *ctx);

    // These cell types will be randomly locked to prevent singular matrices
    pool<IdString> ioBufTypes;
    // Nets driven by these cell types will be ignored
    pool<IdString> glbBufTypes;
    int hpwl_scale_x = 1;
    int hpwl_scale_y = 1;
    bool timing_driven = false;
    // groups of cells that should be placed together.
    // groups < logic_groups are logic like LUTs and FFs, further groups for BRAM/DSP/misc
    std::vector<StaticCellGroupCfg> cell_groups;
    int logic_groups = 2;

    // allow chains to ripup other chains during legalisation
    bool chainRipup = false;

    // this is an optional callback to override the area of a cell e.g. based on configuration
    std::function<std::optional<StaticRect>(Context *, const CellInfo *)> get_cell_area_override =
            [](Context *, const CellInfo *) { return std::optional<StaticRect>{}; };

    // override the default delay estimation formula (we can't use predictDelay because we don't have concrete bels)
    std::function<delay_t(Context *, const PlacerStaticCfg &, Loc, IdString, Loc, IdString)> predict_delay;

    // optional: cells that fit only a small share of the bels of their type (e.g. LUT RAM and SRLs, SLICEM only);
    // the window legaliser places these before the others
    std::function<bool(Context *, const CellInfo *)> is_restricted_cell;

    // The global placement stops once the overlap of every logic group is below stop_overlap, or once it is below
    // stall_overlap and has not improved for stall_iters iterations.
    float stop_overlap = 0.1f;
    float stall_overlap = 0.2f;
    int stall_iters = 50;
    // Legaliser for the logic groups: "strict" (randomised search with ripup, the original) or "window"
    // (deterministic nearest-site search in order of displacement cost; macros first, then cells in solver order).
    std::string legaliser = "strict";
    // window legaliser: macros within one placer cell are ordered with the single cells (rather than all first)
    bool window_small_macros_with_cells = true;
    // What follows legalisation: "sa" (placer1's annealer refinement, the original), "dp" (the windowed detailed
    // optimiser below), "dp+sa", "sa+dp" or "none".
    std::string refine = "sa";
    // Detailed optimiser: passes, how far (in tiles) around a cell's optimal region candidate sites are tried, the
    // weight of criticality-weighted delay against wirelength and the criticality exponent
    int dp_passes = 6;
    int dp_radius = 3;
    float dp_timing_weight = 1.0f;
    // global placement: a connection's wirelength gradient is weighted 1 + timing_weight * crit^timing_exp; a driver
    // takes its loads' criticality only on nets with fewer than timing_drv_fanout loads
    float timing_weight = 5.0f;
    float timing_exp = 2.0f;
    int timing_drv_fanout = 5;
    int dp_crit_exp = 8;
    // Log wirelength and connection-length figures at each stage (end of global placement, after legalisation,
    // after refinement)
    bool stage_metrics = true;
    // override the starting radius for legalisation (e.g. for rare cells like large RAMs)
    dict<IdString, int> radius_override;

    bool parallelRefine;
};

extern bool placer_static(Context *ctx, PlacerStaticCfg cfg);
NEXTPNR_NAMESPACE_END
#endif
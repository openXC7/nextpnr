/*
 *  nextpnr -- Next Generation Place and Route
 *
 *  Copyright (C) 2026  nextpnr contributors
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

#include <algorithm>
#include <string>
#include <vector>
#include "command.h"
#include "gtest/gtest.h"
#include "nextpnr.h"
#include "placer_heap.h"
#include "uarch/xilinx/xilinx.h"

#define HIMBAECHEL_CONSTIDS "uarch/xilinx/constids.inc"
#include "himbaechel_constids.h"

USING_NEXTPNR_NAMESPACE

// A LUT with its flip-flop stays where the legaliser puts it. With a region inside a larger one, the pairs of the outer
// one could fill the inner one, and its own pairs had nowhere to go.
class XilinxPlacerRegionTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        init_share_dirname();
        ArchArgs chipArgs;
        chipArgs.device = "xc7a50tcsg324-1";
        ctx = new Context(chipArgs);
        ctx->uarch->init(ctx);
        ctx->late_init();
        xil = reinterpret_cast<XilinxImpl *>(ctx->uarch.get());
        // as the command line sets them
        ctx->settings[ctx->id("timing_driven")] = Property(0, 1);
        ctx->settings[ctx->id("target_freq")] = std::to_string(100e6);
        ctx->settings[ctx->id("placerHeap/alpha")] = std::to_string(0.1);
        ctx->settings[ctx->id("placerHeap/beta")] = std::to_string(0.9);
        ctx->settings[ctx->id("placerHeap/criticalityExponent")] = std::to_string(2);
        ctx->settings[ctx->id("placerHeap/timingWeight")] = std::to_string(10);
        clock = ctx->createNet(ctx->id("clock"));
    }

    void TearDown() override { delete ctx; }

    CellInfo *flip_flop(const std::string &name, NetInfo *d)
    {
        CellInfo *ff = ctx->createCell(ctx->id(name), id_SLICE_FFX);
        for (auto p : {id_D, id_CK, id_CE, id_SR})
            ff->addInput(p);
        ff->addOutput(id_Q);
        ff->attrs[id_X_ORIG_TYPE] = Property("FDRE");
        ff->connectPort(id_D, d);
        ff->connectPort(id_CK, clock);
        ff->connectPort(id_Q, ctx->createNet(ctx->id(name + "_q")));
        return ff;
    }

    // a LUT with its flip-flop, held to a region
    CellInfo *pair(const std::string &name, IdString region)
    {
        CellInfo *lut = ctx->createCell(ctx->id(name), id_SLICE_LUTX);
        lut->addInput(id_A1);
        lut->addOutput(id_O6);
        lut->params[id_INIT] = Property(1, 2);
        lut->attrs[id_X_ORIG_TYPE] = std::string("LUT1");
        lut->connectPort(id_O6, ctx->createNet(ctx->id(name + "_o")));
        CellInfo *ff = flip_flop(name + "_ff", lut->getPort(id_O6));
        lut->cluster = ff->cluster = lut->name;
        lut->constr_children.push_back(ff);
        lut->constr_abs_z = ff->constr_abs_z = false;
        ff->constr_z = BEL_FF - BEL_6LUT;
        ctx->constrainCellToRegion(lut->name, region);
        return lut;
    }

    Context *ctx = nullptr;
    XilinxImpl *xil = nullptr;
    NetInfo *clock = nullptr;
};

TEST_F(XilinxPlacerRegionTest, the_cells_of_a_region_inside_another_find_room)
{
    // the outer region is four logic tiles of a column, and the inner one the first of them
    std::vector<Loc> tiles;
    for (BelId bel : ctx->getBels()) {
        const Loc loc = ctx->getBelLocation(bel);
        const bool is_first_ff = ctx->getBelType(bel) == id_SLICE_FFX && loc.z == BEL_FF;
        if (is_first_ff)
            tiles.push_back(loc);
    }
    auto has_three_below = [&](Loc top) {
        return std::count_if(tiles.begin(), tiles.end(),
                             [&](Loc t) { return t.x == top.x && t.y > top.y && t.y <= top.y + 3; }) == 3;
    };
    const auto found = std::find_if(tiles.begin() + tiles.size() / 2, tiles.end(), has_three_below);
    ASSERT_NE(found, tiles.end());
    const Loc first = *found;
    const IdString inner = ctx->id("inner"), outer = ctx->id("outer");
    ctx->createRectangularRegion(inner, first.x, first.y, first.x, first.y);
    ctx->createRectangularRegion(outer, first.x, first.y, first.x, first.y + 3);

    // A tile has room for eight pairs, so both regions have some to spare. Each pair reads another one.
    std::vector<CellInfo *> luts;
    for (int i = 0; i < 7; i++)
        luts.push_back(pair("inside" + std::to_string(i), inner));
    for (int i = 0; i < 20; i++)
        luts.push_back(pair("around" + std::to_string(i), outer));
    for (size_t i = 0; i < luts.size(); i++) {
        const CellInfo *read = luts.at((i * 7 + 1) % luts.size());
        luts.at(i)->connectPort(id_A1, ctx->nets.at(ctx->id(read->name.str(ctx) + "_ff_q")).get());
    }
    ctx->assignArchInfo();
    xil->assign_cell_tags();
    xil->cell_tags_set = true;

    PlacerHeapCfg cfg(ctx);
    xil->configurePlacerHeap(cfg);
    ASSERT_NO_THROW(EXPECT_TRUE(placer_heap(ctx, cfg)));
    for (int i = 0; i < 7; i++) {
        const Loc loc = ctx->getBelLocation(luts.at(i)->bel);
        EXPECT_EQ(loc.x, first.x);
        EXPECT_EQ(loc.y, first.y);
    }
}

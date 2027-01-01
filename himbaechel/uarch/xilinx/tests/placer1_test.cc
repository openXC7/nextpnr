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

#include <string>
#include "command.h"
#include "gtest/gtest.h"
#include "log.h"
#include "nextpnr.h"
#include "placer1.h"
#include "uarch/xilinx/xilinx.h"

#define HIMBAECHEL_CONSTIDS "uarch/xilinx/constids.inc"
#include "himbaechel_constids.h"

USING_NEXTPNR_NAMESPACE

// A cell that packing bound to a bel and that has a BEL attribute for the same bel must keep that bel.
// A BEL attribute for a bel that another cell holds is an error.
class XilinxPlacer1ConstraintTest : public ::testing::Test
{
  protected:
    virtual void SetUp()
    {
        init_share_dirname();
        chipArgs.device = "xc7a50tcsg324-1";
        ctx = new Context(chipArgs);
        ctx->uarch->init(ctx);
        ctx->late_init();
        ctx->settings[ctx->id("timing_driven")] = std::string("0");
    }

    virtual void TearDown() { delete ctx; }

    BelId first_free_ff_bel() const
    {
        for (BelId bel : ctx->getBels()) {
            const bool free_ff = ctx->getBelType(bel) == id_SLICE_FFX && ctx->checkBelAvail(bel);
            if (free_ff)
                return bel;
        }
        return BelId();
    }

    CellInfo *constrained_ff(const std::string &name, BelId bel)
    {
        CellInfo *ff = ctx->createCell(ctx->id(name), id_SLICE_FFX);
        ff->attrs[id_BEL] = std::string(ctx->nameOfBel(bel));
        return ff;
    }

    ArchArgs chipArgs;
    BelId first_free_5lut_bel() const
    {
        for (BelId bel : ctx->getBels()) {
            const bool free_5lut = ctx->getBelType(bel) == id_SLICE_LUTX && ctx->checkBelAvail(bel) &&
                                   std::string(ctx->nameOfBel(bel)).find("5LUT") != std::string::npos;
            if (free_5lut)
                return bel;
        }
        return BelId();
    }

    Context *ctx = nullptr;
};

TEST_F(XilinxPlacer1ConstraintTest, a_cell_bound_by_packing_keeps_its_constrained_bel)
{
    const BelId bel = first_free_ff_bel();
    ASSERT_NE(bel, BelId());
    CellInfo *ff = constrained_ff("ff", bel);
    ctx->bindBel(bel, ff, STRENGTH_LOCKED);

    EXPECT_TRUE(placer1(ctx, Placer1Cfg(ctx)));
    EXPECT_EQ(ff->bel, bel);
}

TEST_F(XilinxPlacer1ConstraintTest, a_constrained_bel_held_by_another_cell_is_an_error)
{
    const BelId bel = first_free_ff_bel();
    ASSERT_NE(bel, BelId());
    CellInfo *holder = ctx->createCell(ctx->id("holder"), id_SLICE_FFX);
    ctx->bindBel(bel, holder, STRENGTH_LOCKED);
    constrained_ff("ff", bel);

    EXPECT_FALSE(placer1(ctx, Placer1Cfg(ctx)));
}

TEST_F(XilinxPlacer1ConstraintTest, a_cell_bound_by_packing_to_a_bel_that_is_not_valid_is_an_error_even_with_force)
{
    // A 5LUT bel has no A6 input
    const BelId bel = first_free_5lut_bel();
    ASSERT_NE(bel, BelId());
    CellInfo *lut = ctx->createCell(ctx->id("lut"), id_SLICE_LUTX);
    lut->attrs[id_BEL] = std::string(ctx->nameOfBel(bel));
    lut->addInput(id_A6);
    lut->connectPort(id_A6, ctx->createNet(ctx->id("a6")));
    XilinxImpl *xil = reinterpret_cast<XilinxImpl *>(ctx->uarch.get());
    xil->assign_cell_tags();
    xil->cell_tags_set = true;
    ctx->bindBel(bel, lut, STRENGTH_LOCKED);
    ctx->force = true;

    EXPECT_FALSE(placer1(ctx, Placer1Cfg(ctx)));
}

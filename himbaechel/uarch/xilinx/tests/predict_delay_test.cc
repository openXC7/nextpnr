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
#include "nextpnr.h"
#include "uarch/xilinx/xilinx.h"

#define HIMBAECHEL_CONSTIDS "uarch/xilinx/constids.inc"
#include "himbaechel_constids.h"

USING_NEXTPNR_NAMESPACE

// predictDelay gets locations, not bels: the clock tree's insertion delay and the delays inside a slice tile depend on
// which bel is at the location.
class XilinxPredictDelayTest : public ::testing::Test
{
  protected:
    virtual void SetUp()
    {
        init_share_dirname();
        chipArgs.device = "xc7a50tcsg324-1";
        // This die has no measured clock delays: borrow the xc7vx485t's
        chipArgs.options.insert(
                std::make_pair("clock-tree", boost::program_options::variable_value(std::string("force"), false)));
        ctx = new Context(chipArgs);
        ctx->uarch->init(ctx);
        ctx->late_init();
        xil = reinterpret_cast<XilinxImpl *>(ctx->uarch.get());
        xil->init_clock_tree(); // prePlace does it
    }

    virtual void TearDown() { delete ctx; }

    // The first bel of a type
    BelId bel_of_type(IdString type) const
    {
        for (BelId bel : ctx->getBels()) {
            const bool found = ctx->getBelType(bel) == type;
            if (found)
                return bel;
        }
        return BelId();
    }

    delay_t predict(BelId src, BelId dst) const
    {
        return ctx->predictDelay(ctx->getBelLocation(src), id_O, ctx->getBelLocation(dst), id_I);
    }

    ArchArgs chipArgs;
    Context *ctx;
    XilinxImpl *xil;
};

TEST_F(XilinxPredictDelayTest, the_location_of_a_bufg_is_a_global_clock_and_no_other_is)
{
    int bufgs = 0;
    for (BelId bel : ctx->getBels()) {
        const bool is_bufg = xil->is_global_clock_bel(bel);
        bufgs += is_bufg && ctx->getBelType(bel) == id_BUFGCTRL; // not its inverters
        ASSERT_EQ(xil->is_global_clock_at(ctx->getBelLocation(bel)), is_bufg) << ctx->nameOfBel(bel);
    }
    ASSERT_EQ(bufgs, 32);
}

TEST_F(XilinxPredictDelayTest, a_bufg_sink_has_the_insertion_delay_of_its_tile)
{
    BelId bufg;
    for (BelId bel : ctx->getBels()) {
        const bool is_bufg = xil->is_global_clock_bel(bel);
        if (is_bufg)
            bufg = bel;
    }
    ASSERT_NE(bufg, BelId());
    for (IdString type : {id_SLICE_FFX, id_RAMB18E1_RAMB18E1}) {
        const BelId sink = bel_of_type(type);
        ASSERT_NE(sink, BelId());
        ASSERT_GT(xil->clock_tree_delay(sink), 0);
        ASSERT_EQ(predict(bufg, sink), xil->ct_rates.flat_route_ps + xil->clock_tree_delay(sink));
    }
}

TEST_F(XilinxPredictDelayTest, inside_a_slice_tile_the_bels_set_the_delay)
{
    const BelId lut = bel_of_type(id_SLICE_LUTX);
    ASSERT_NE(lut, BelId());
    Loc loc = ctx->getBelLocation(lut);
    auto at = [&](int slice, int bel) { return ctx->getBelByLocation(Loc(loc.x, loc.y, (slice << 4) | bel)); };
    const BelId lut0 = at(0, BEL_6LUT), ff0 = at(0, BEL_FF), ff2_0 = at(0, BEL_FF2), lut1 = at(1, BEL_6LUT);
    const bool all_found = lut0 != BelId() && ff0 != BelId() && ff2_0 != BelId() && lut1 != BelId();
    ASSERT_TRUE(all_found);
    ASSERT_EQ(predict(ff0, lut0), 0);
    ASSERT_EQ(predict(ff0, lut1), 150);
    ASSERT_EQ(predict(ff2_0, lut1), 700);
}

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

#include "command.h"
#include "gtest/gtest.h"
#include "log.h"
#include "nextpnr.h"
#include "uarch/xilinx/xilinx.h"

USING_NEXTPNR_NAMESPACE

// The clock tree of the xc7a50t: its regions, and its rates (tools/clock_skew).  Three region rows, their HROWs at
// tile rows 26, 78 and 130; the spine at column 60; the BUFGs at rows 103 and 108, between Y0 and Y1.
class XilinxClockRegionTest : public ::testing::Test
{
  protected:
    virtual void SetUp()
    {
        init_share_dirname();
        chipArgs.device = "xc7a50tcsg324-1";
        ctx = new Context(chipArgs);
        ctx->uarch->init(ctx);
        ctx->late_init();
        xil = reinterpret_cast<XilinxImpl *>(ctx->uarch.get());
        xil->init_clock_tree();
    }

    virtual void TearDown() { delete ctx; }

    BelId bel(const char *name) { return ctx->getBelByNameStr(name); }

    ArchArgs chipArgs;
    Context *ctx;
    XilinxImpl *xil;
};

TEST_F(XilinxClockRegionTest, the_two_slices_of_a_tile_share_a_region)
{
    ASSERT_NE(bel("X14Y10/SLICE_X0Y0.AFF"), BelId());
    EXPECT_EQ(xil->clock_region_of(bel("X14Y10/SLICE_X0Y0.AFF")), xil->clock_region_of(bel("X14Y10/SLICE_X1Y0.DFF")));
}

TEST_F(XilinxClockRegionTest, a_region_row_apart_is_another_region)
{
    EXPECT_NE(xil->clock_region_of(bel("X14Y10/SLICE_X0Y0.AFF")), xil->clock_region_of(bel("X14Y140/SLICE_X0Y0.AFF")));
}

TEST_F(XilinxClockRegionTest, the_other_side_of_the_spine_is_another_region)
{
    ASSERT_NE(bel("X62Y10/SLICE_X0Y0.AFF"), BelId());
    EXPECT_NE(xil->clock_region_of(bel("X14Y10/SLICE_X0Y0.AFF")), xil->clock_region_of(bel("X62Y10/SLICE_X0Y0.AFF")));
}

TEST_F(XilinxClockRegionTest, no_bel_has_no_region) { EXPECT_EQ(xil->clock_region_of(BelId()), -1); }

// The xc7a50t's rates are measured: its skew model is on, and a sink one region row beyond the two rows beside the
// BUFGs is 144 ps later than one in them, at the same column.
TEST_F(XilinxClockRegionTest, the_xc7a50t_has_measured_rates)
{
    EXPECT_TRUE(xil->ct_enabled);
    EXPECT_EQ(xil->clock_tree_delay_at(14, 10, false) - xil->clock_tree_delay_at(14, 140, false), 144);
    EXPECT_EQ(xil->clock_tree_delay_at(14, 80, false), xil->clock_tree_delay_at(14, 140, false));
}

// Its second block RAM placement is not measured: bram-place keeps gating itself off there.
TEST_F(XilinxClockRegionTest, bram_place_stays_gated_on_the_xc7a50t) { EXPECT_FALSE(xil->bram_place_measured()); }

// The region margin hold-fix keeps: 0.5 ns unless given; a negative one is refused, not taken as "off".
TEST_F(XilinxClockRegionTest, the_region_margin_defaults_to_half_a_nanosecond)
{
    EXPECT_DOUBLE_EQ(xil->hold_region_margin_ns(), 0.5);
}

TEST_F(XilinxClockRegionTest, a_negative_region_margin_is_an_error)
{
    ctx->args.options.insert(std::make_pair("hold-region-margin", po::variable_value(-0.1, false)));
    EXPECT_THROW(xil->hold_region_margin_ns(), log_execution_error_exception);
}

// No register path on an empty design.
TEST_F(XilinxClockRegionTest, an_empty_design_has_no_register_paths)
{
    EXPECT_TRUE(xil->register_arc_holds(ctx->getDelayFromNS(0.5)).empty());
}

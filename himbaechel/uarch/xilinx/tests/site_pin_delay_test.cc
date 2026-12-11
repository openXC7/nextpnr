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

#include <vector>
#include "command.h"
#include "gtest/gtest.h"
#include "nextpnr.h"
#include "uarch/xilinx/extra_data.h"
#define HIMBAECHEL_CONSTIDS "uarch/xilinx/constids.inc"
#include "himbaechel_constids.h"

USING_NEXTPNR_NAMESPACE

// The pips into a LUT's inputs carry the delay X-Ray gives each physical site pin: from hundreds of ps on A1 to a
// few on A6 (the generator's site_pin_timing). With the 20 ps stub on every site pip the router cannot tell them apart.
class XilinxSitePinDelayTest : public ::testing::Test
{
  protected:
    virtual void SetUp()
    {
        init_share_dirname();
        chipArgs.device = "xc7a50tcsg324-1";
        ctx = new Context(chipArgs);
        ctx->uarch->init(ctx);
        ctx->late_init();
    }

    virtual void TearDown() { delete ctx; }

    // The delay of the permutation pip into this site wire from each physical pin (1 to 6), -1 where there is none.
    std::vector<delay_t> delay_by_physical_pin(WireId logical_input) const
    {
        std::vector<delay_t> delays(7, -1);
        for (PipId pip : ctx->getPipsUphill(logical_input)) {
            const auto &pip_data = chip_pip_info(ctx->chip_info, pip);
            const bool is_permutation = pip_data.flags == PIP_LUT_PERMUTATION;
            if (!is_permutation)
                continue;
            const auto &extra = *reinterpret_cast<const XlnxPipExtraDataPOD *>(pip_data.extra_data.get());
            const int physical = ((extra.pip_config >> 4) & 0xF) + 1;
            delays.at(physical) = ctx->getPipDelay(pip).maxDelay();
        }
        return delays;
    }

    ArchArgs chipArgs;
    Context *ctx;
};

TEST_F(XilinxSitePinDelayTest, lut_input_pips_carry_the_physical_pin_delay)
{
    int clb = -1;
    const int ntiles = ctx->chip_info->width * ctx->chip_info->height;
    for (int tile = 0; tile < ntiles && clb < 0; tile++) {
        const bool is_clbll = IdString(chip_tile_info(ctx->chip_info, tile).type_name).str(ctx) == "CLBLL_L";
        if (is_clbll)
            clb = tile;
    }
    ASSERT_GE(clb, 0);
    const int x = clb % ctx->chip_info->width, y = clb / ctx->chip_info->width;
    // The A 6-LUT of the tile's first slice
    BelId lut6 = ctx->getBelByLocation(Loc(x, y, BEL_6LUT));
    ASSERT_NE(lut6, BelId());

    const std::vector<delay_t> into_a1 = delay_by_physical_pin(ctx->getBelPinWire(lut6, id_A1));
    const std::vector<delay_t> into_a2 = delay_by_physical_pin(ctx->getBelPinWire(lut6, id_A2));
    const std::vector<delay_t> into_a6 = delay_by_physical_pin(ctx->getBelPinWire(lut6, id_A6));
    // X-Ray's slow maximum of physical pins A1 to A6 of a SLICEL in a CLBLL_L (artix7 tile_type_CLBLL_L.json, the
    // larger of the last two figures of each site pin's delay), in whole ps as the generator writes them
    const std::vector<delay_t> xray = {-1, 516, 507, 344, 284, 112, 5};
    for (int pin = 1; pin <= 5; pin++) {
        EXPECT_EQ(into_a1.at(pin), xray.at(pin));
        // The delay is the physical pin's, whichever logical input the pip leads to
        EXPECT_EQ(into_a2.at(pin), xray.at(pin));
    }
    EXPECT_EQ(into_a6.at(6), xray.at(6));
}

// A kintex7 LUT is three times faster than the artix7 one the 100/125 ps stub comes from: Vivado gives every input of a
// LUT6 on an xc7k70t-2 43 ps in the slow corner.
class XilinxKintex7LutArcTest : public XilinxSitePinDelayTest
{
  protected:
    void SetUp() override
    {
        init_share_dirname();
        chipArgs.device = "xc7k160tffg676-2";
        ctx = new Context(chipArgs);
        ctx->uarch->init(ctx);
        ctx->late_init();
    }
};

TEST_F(XilinxKintex7LutArcTest, a_lut_arc_is_the_kintex7_one)
{
    ASSERT_NE(ctx->speed_grade, nullptr);
    int arcs_to_o6 = 0;
    for (const auto &cell_type : ctx->speed_grade->cell_types) {
        const bool is_lut = IdString(cell_type.type_variant) == id_SLICE_LUTX;
        if (!is_lut)
            continue;
        for (const auto &pin : cell_type.pins) {
            const bool is_o6 = IdString(pin.pin) == id_O6;
            if (!is_o6)
                continue;
            for (const auto &arc : pin.comb_arcs) {
                EXPECT_EQ(arc.delay.slow_max, 43);
                arcs_to_o6++;
            }
        }
    }
    EXPECT_EQ(arcs_to_o6, 6);
}

// A grade the generator has a measured factor for (gen/speed-grades.json) has its own tables in the chipdb and the part's
// suffix picks them: an xc7a50t-2 is faster than the -1 that X-Ray's artix7 delays are. A grade without a factor keeps
// DEFAULT, X-Ray's delays.
class XilinxSpeedGradeTest : public XilinxSitePinDelayTest
{
  protected:
    // The grade the part's suffix picks, and on it the delay of the A1 site pin of the first CLBLL_L's first LUT.
    std::pair<std::string, delay_t> grade_and_a1_delay(const std::string &device)
    {
        delete ctx;
        chipArgs.device = device;
        ctx = new Context(chipArgs);
        ctx->uarch->init(ctx);
        ctx->late_init();
        int clb = -1;
        const int ntiles = ctx->chip_info->width * ctx->chip_info->height;
        for (int tile = 0; tile < ntiles && clb < 0; tile++) {
            const bool is_clbll = IdString(chip_tile_info(ctx->chip_info, tile).type_name).str(ctx) == "CLBLL_L";
            if (is_clbll)
                clb = tile;
        }
        BelId lut6 = ctx->getBelByLocation(Loc(clb % ctx->chip_info->width, clb / ctx->chip_info->width, BEL_6LUT));
        return {IdString(ctx->speed_grade->name).str(ctx), delay_by_physical_pin(ctx->getBelPinWire(lut6, id_A1)).at(1)};
    }
};

TEST_F(XilinxSpeedGradeTest, the_part_suffix_picks_the_tables_of_its_grade)
{
    const auto grade_1 = grade_and_a1_delay("xc7a50tcsg324-1");
    const auto grade_2 = grade_and_a1_delay("xc7a50tcsg324-2");
    const auto grade_2l = grade_and_a1_delay("xc7a50tcsg324-2L");
    const auto no_grade = grade_and_a1_delay("xc7a50tcsg324");
    EXPECT_EQ(grade_1.first, "DEFAULT");
    EXPECT_EQ(grade_2.first, "2");
    EXPECT_EQ(grade_2l.first, "DEFAULT");
    EXPECT_EQ(no_grade.first, "DEFAULT");
    EXPECT_GT(grade_2.second, 0);
    EXPECT_LT(grade_2.second, grade_1.second);
    EXPECT_EQ(grade_2l.second, grade_1.second);
    EXPECT_EQ(no_grade.second, grade_1.second);
}

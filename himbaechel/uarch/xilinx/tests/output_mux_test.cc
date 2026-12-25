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
#include "uarch/xilinx/extra_data.h"

#define HIMBAECHEL_CONSTIDS "uarch/xilinx/constids.inc"
#include "himbaechel_constids.h"

USING_NEXTPNR_NAMESPACE

// A 5-LUT, a 5FF, an F7/F8 mux and the carry's outputs leave a slice by an output mux, a 6-LUT and a main flip-flop by
// a pin of their own. Vivado and X-Ray charge the mux, up to 0.2 ns on an artix7 -1, and so must the router and the
// placer.
class XilinxOutputMuxTest : public ::testing::Test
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
        ctx->uarch->prePlace(); // reads the delays the estimate uses
        tile = first_tile("CLBLL_L");
    }

    void TearDown() override { delete ctx; }

    Loc first_tile(const std::string &type) const
    {
        for (BelId bel : ctx->getBels()) {
            const bool is_of_the_type = IdString(chip_tile_info(ctx->chip_info, bel.tile).type_name).str(ctx) == type;
            if (is_of_the_type)
                return ctx->getBelLocation(bel);
        }
        return Loc();
    }

    Loc at(int position, int bel) const { return Loc(tile.x, tile.y, (position << 4) | bel); }

    // The delay of the site pip out of this bel pin whose bel is named so, -1 without one
    delay_t exit_delay(Loc loc, IdString pin, const std::string &exit) const
    {
        for (PipId pip : ctx->getPipsDownhill(ctx->getBelPinWire(ctx->getBelByLocation(loc), pin))) {
            const auto &data = chip_pip_info(ctx->chip_info, pip);
            const bool is_site_pip = PipClass(data.flags) == PipClass::PIP_SITE_INTERNAL;
            if (!is_site_pip)
                continue;
            const auto &extra = *reinterpret_cast<const XlnxPipExtraDataPOD *>(data.extra_data.get());
            const bool is_the_exit = IdString(extra.bel_name).str(ctx) == exit;
            if (is_the_exit)
                return ctx->getPipDelay(pip).maxDelay();
        }
        return -1;
    }

    // What the estimate adds for a source over the 6-LUT of position A, to a 6-LUT three tiles up
    delay_t added(Loc src, IdString pin) const
    {
        const Loc dst(tile.x, tile.y + 3, BEL_6LUT);
        return ctx->predictDelay(src, pin, dst, id_A1) - ctx->predictDelay(at(0, BEL_6LUT), id_O6, dst, id_A1);
    }

    Context *ctx;
    Loc tile;
};

TEST_F(XilinxOutputMuxTest, the_output_mux_pips_have_xrays_delay)
{
    // artix7 slicel.sdf, (INSTANCE SLICEL/AMUX) and BMUX, slow maximum
    EXPECT_EQ(exit_delay(at(0, BEL_5LUT), id_O5, "AOUTMUX"), 202);
    EXPECT_EQ(exit_delay(at(0, BEL_FF2), id_Q, "AOUTMUX"), 175);
    EXPECT_EQ(exit_delay(at(0, BEL_F7MUX), id_OUT, "AOUTMUX"), 175);
    EXPECT_EQ(exit_delay(at(0, BEL_F8MUX), id_OUT, "BOUTMUX"), 192);
    EXPECT_EQ(exit_delay(at(0, BEL_CARRY4), id_O0, "AOUTMUX"), 175);
    EXPECT_EQ(exit_delay(at(0, BEL_CARRY4), id_CO0, "AOUTMUX"), 249);
}

TEST_F(XilinxOutputMuxTest, the_estimate_adds_what_the_route_pays)
{
    const delay_t own_pin = exit_delay(at(0, BEL_6LUT), id_O6, "AUSED");
    ASSERT_GE(own_pin, 0);
    EXPECT_EQ(added(at(0, BEL_5LUT), id_O5), exit_delay(at(0, BEL_5LUT), id_O5, "AOUTMUX") - own_pin);
    EXPECT_EQ(added(at(5, BEL_FF2), id_Q), exit_delay(at(5, BEL_FF2), id_Q, "BOUTMUX") - own_pin);
    EXPECT_EQ(added(at(4, BEL_F8MUX), id_OUT), exit_delay(at(4, BEL_F8MUX), id_OUT, "BOUTMUX") - own_pin);
    EXPECT_EQ(added(at(0, BEL_CARRY4), id_O2), exit_delay(at(0, BEL_CARRY4), id_O2, "COUTMUX") - own_pin);
    EXPECT_GT(added(at(0, BEL_5LUT), id_O5), 100);
    // a pin of their own
    EXPECT_EQ(added(at(1, BEL_6LUT), id_O6), 0);
    EXPECT_EQ(added(at(0, BEL_FF), id_Q), 0);
}

TEST_F(XilinxOutputMuxTest, inside_the_slice_the_output_mux_is_not_used)
{
    auto delay = [&](Loc src, IdString pin, Loc dst, IdString dst_pin) {
        return ctx->predictDelay(src, pin, dst, dst_pin);
    };
    EXPECT_EQ(delay(at(1, BEL_5LUT), id_O5, at(1, BEL_FF), id_D), 0);
    EXPECT_EQ(delay(at(1, BEL_5LUT), id_O5, at(1, BEL_FF2), id_D), 0);
    EXPECT_EQ(delay(at(0, BEL_5LUT), id_O5, at(0, BEL_CARRY4), id_DI0), 0);
    EXPECT_EQ(delay(at(0, BEL_CARRY4), id_O0, at(0, BEL_FF), id_D), 0);
    // to the 6-LUT beside it a 5-LUT goes out and back in
    EXPECT_GT(delay(at(1, BEL_5LUT), id_O5, at(1, BEL_6LUT), id_A1), 100);
}

TEST_F(XilinxOutputMuxTest, the_a_luts_shift_out_leaves_by_doutmux)
{
    tile = first_tile("CLBLM_L");
    const bool slicem_is_first = exit_delay(at(0, BEL_6LUT), id_MC31, "DOUTMUX") != -1;
    const int a = slicem_is_first ? 0 : 4;
    // artix7 slicem.sdf, (INSTANCE SLICEM/DMUX) from A6LUT, slow maximum
    ASSERT_EQ(exit_delay(at(a, BEL_6LUT), id_MC31, "DOUTMUX"), 173);
    const delay_t own_pin = exit_delay(at(a, BEL_6LUT), id_O6, "AUSED");
    EXPECT_EQ(added(at(a, BEL_6LUT), id_MC31), 173 - own_pin);
    // position D's flip-flop takes it inside the slice
    ASSERT_NE(exit_delay(at(a, BEL_6LUT), id_MC31, "DFFMUX"), -1);
    EXPECT_EQ(ctx->predictDelay(at(a, BEL_6LUT), id_MC31, at(a + 3, BEL_FF), id_D),
              ctx->predictDelay(at(a, BEL_6LUT), id_O6, at(a + 3, BEL_FF), id_D));
    // the B, C and D LUTs' never leaves
    for (int position = a + 1; position < a + 4; position++) {
        EXPECT_EQ(exit_delay(at(position, BEL_6LUT), id_MC31, "DOUTMUX"), -1);
        EXPECT_EQ(added(at(position, BEL_6LUT), id_MC31), 0);
    }
}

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

#include <cstdlib>
#include <vector>
#include "command.h"
#include "gtest/gtest.h"
#include "nextpnr.h"
#include "uarch/xilinx/xilinx.h"

#define HIMBAECHEL_CONSTIDS "uarch/xilinx/constids.inc"
#include "himbaechel_constids.h"

USING_NEXTPNR_NAMESPACE

// Where hold-fix puts a feedthrough buffer: a slice tile with every bel free, the nearest to the sink. In a dense
// design that tile can be far from the sink.
class XilinxHoldBufferTest : public ::testing::Test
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
    }

    virtual void TearDown() { delete ctx; }

    bool is_slice_tile(int x, int y) const
    {
        const bool on_grid = x >= 0 && y >= 0 && x < ctx->getGridDimX() && y < ctx->getGridDimY();
        if (!on_grid)
            return false;
        for (BelId bel : ctx->getBelsByTile(x, y)) {
            const bool is_lut = ctx->getBelType(bel) == id_SLICE_LUTX;
            if (is_lut)
                return true;
        }
        return false;
    }

    ArchArgs chipArgs;
    Context *ctx;
    XilinxImpl *xil;
};

TEST_F(XilinxHoldBufferTest, a_buffer_takes_the_only_free_slice_tile_twenty_tiles_away)
{
    // A slice tile in the middle of the die, and one 20 tiles from it.
    const int cx = ctx->getGridDimX() / 2, cy = ctx->getGridDimY() / 2;
    Loc origin(-1, -1, 0), free_tile(-1, -1, 0);
    for (int d = 0; d < 20 && origin.x < 0; d++) {
        for (int dx = -d; dx <= d && origin.x < 0; dx++) {
            const int dy = d - std::abs(dx);
            const bool both_are_slice_tiles = is_slice_tile(cx + dx, cy + dy) && is_slice_tile(cx + dx, cy + dy + 20);
            if (both_are_slice_tiles) {
                origin = Loc(cx + dx, cy + dy, 0);
                free_tile = Loc(cx + dx, cy + dy + 20, 0);
            }
        }
    }
    ASSERT_GE(origin.x, 0);

    // Every slice bel within 20 tiles of the origin is taken, but those of the free tile.
    std::vector<std::pair<CellInfo *, BelId>> taken;
    for (int x = origin.x - 20; x <= origin.x + 20; x++) {
        for (int y = origin.y - 20; y <= origin.y + 20; y++) {
            const bool in_reach = std::abs(x - origin.x) + std::abs(y - origin.y) <= 20;
            const bool is_the_free_tile = x == free_tile.x && y == free_tile.y;
            const bool tile_is_filled = in_reach && !is_the_free_tile && is_slice_tile(x, y);
            if (!tile_is_filled)
                continue;
            for (BelId bel : ctx->getBelsByTile(x, y)) {
                const IdString type = ctx->getBelType(bel);
                const bool is_slice_bel = type == id_SLICE_LUTX || type == id_SLICE_FFX;
                if (!is_slice_bel)
                    continue;
                CellInfo *ci = ctx->createCell(ctx->idf("taken%d", int(taken.size())), type);
                taken.emplace_back(ci, bel);
            }
        }
    }
    CellInfo *buf = ctx->createCell(ctx->id("buf"), id_SLICE_LUTX);
    buf->addInput(id_A1);
    buf->addOutput(id_O6);
    buf->params[id_INIT] = Property(2, 2);
    buf->attrs[id_X_ORIG_TYPE] = std::string("LUT1");
    ctx->assignArchInfo();
    xil->assign_cell_tags();
    for (auto &cell_bel : taken)
        ctx->bindBel(cell_bel.second, cell_bel.first, STRENGTH_STRONG);

    const BelId bel = xil->place_hold_buffer(buf, origin);
    ASSERT_NE(bel, BelId());
    const Loc at = ctx->getBelLocation(bel);
    EXPECT_EQ(at.x, free_tile.x);
    EXPECT_EQ(at.y, free_tile.y);
    EXPECT_EQ(ctx->getBoundBelCell(bel), buf);
}

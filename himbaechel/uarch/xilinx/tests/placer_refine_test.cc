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

#include <cmath>
#include <cstdlib>
#include <string>
#include <vector>
#include "command.h"
#include "gtest/gtest.h"
#include "nextpnr.h"
#include "detail_place_core.h"
#include "parallel_refine.h"
#include "placer1.h"
#include "uarch/xilinx/xilinx.h"

#define HIMBAECHEL_CONSTIDS "uarch/xilinx/constids.inc"
#include "himbaechel_constids.h"

USING_NEXTPNR_NAMESPACE

// Refinement tries bels up to three tiles away, so a cell that legalisation took far from its nets stays there when all
// of those are taken. With wantedMoves it also tries the place its nets want.  The case: a flip-flop, or a LUT with its
// flip-flop, behind a wall of others that cannot move, and what it connects to on the other side of the device.
class XilinxPlacerRefineTest : public ::testing::Test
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
        ctx->settings[ctx->id("timing_driven")] = Property(1, 1);
        ctx->settings[ctx->id("target_freq")] = std::to_string(100e6);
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
        const bool is_in_the_case = d != nullptr || name == "source";
        if (is_in_the_case)
            ff->connectPort(id_CK, clock);
        ff->connectPort(id_Q, ctx->createNet(ctx->id(name + "_q")));
        return ff;
    }

    CellInfo *lut1(const std::string &name, NetInfo *a)
    {
        CellInfo *lut = ctx->createCell(ctx->id(name), id_SLICE_LUTX);
        lut->addInput(id_A1);
        lut->addOutput(id_O6);
        lut->params[id_INIT] = Property(1, 2);
        lut->attrs[id_X_ORIG_TYPE] = std::string("LUT1");
        lut->connectPort(id_A1, a);
        lut->connectPort(id_O6, ctx->createNet(ctx->id(name + "_o")));
        return lut;
    }

    static int tiles_between(Loc a, Loc b) { return std::abs(a.x - b.x) + std::abs(a.y - b.y); }

    // Places the case, refines, and gives how far from its nets the cell ends, in tiles
    int refined_distance(bool with_lut, bool wanted_moves)
    {
        CellInfo *source = flip_flop("source", nullptr);
        CellInfo *lut = with_lut ? lut1("lut", source->getPort(id_Q)) : nullptr;
        CellInfo *moved = flip_flop("moved", with_lut ? lut->getPort(id_O6) : source->getPort(id_Q));
        std::vector<CellInfo *> fixed{source, flip_flop("reader0", moved->getPort(id_Q)),
                                      flip_flop("reader1", moved->getPort(id_Q))};

        // the first and the last logic tile of the grid, and the flip-flops near the last one
        std::vector<BelId> ffs;
        for (BelId bel : ctx->getBels()) {
            const bool is_ff = ctx->getBelType(bel) == id_SLICE_FFX;
            if (is_ff)
                ffs.push_back(bel);
        }
        const Loc home = ctx->getBelLocation(ffs.front()), away = ctx->getBelLocation(ffs.back());
        EXPECT_GT(tiles_between(home, away), 40);
        const Loc moved_loc(away.x, away.y, BEL_FF);
        std::vector<std::pair<BelId, CellInfo *>> wall;
        for (BelId bel : ffs) {
            const Loc loc = ctx->getBelLocation(bel);
            const bool is_near = std::abs(loc.x - away.x) <= 6 && std::abs(loc.y - away.y) <= 6;
            const bool is_in_its_tile = loc.x == moved_loc.x && loc.y == moved_loc.y;
            if (is_near && !is_in_its_tile)
                wall.emplace_back(bel, flip_flop("wall" + std::to_string(wall.size()), nullptr));
        }
        if (with_lut) {
            lut->cluster = moved->cluster = lut->name;
            lut->constr_children.push_back(moved);
            lut->constr_abs_z = moved->constr_abs_z = false;
            moved->constr_z = BEL_FF - BEL_6LUT;
        }
        ctx->assignArchInfo();
        xil->assign_cell_tags();
        xil->cell_tags_set = true;

        for (size_t i = 0; i < fixed.size(); i++)
            ctx->bindBel(ctx->getBelByLocation(Loc(home.x, home.y, (int(i) << 4) | BEL_FF)), fixed.at(i),
                         STRENGTH_LOCKED);
        for (auto &w : wall)
            ctx->bindBel(w.first, w.second, STRENGTH_LOCKED);
        ctx->bindBel(ctx->getBelByLocation(moved_loc), moved, with_lut ? STRENGTH_STRONG : STRENGTH_WEAK);
        if (with_lut)
            ctx->bindBel(ctx->getBelByLocation(Loc(away.x, away.y, BEL_6LUT)), lut, STRENGTH_STRONG);

        Placer1Cfg cfg(ctx);
        cfg.wantedMoves = wanted_moves;
        EXPECT_TRUE(placer1_refine(ctx, cfg));
        if (with_lut) {
            const Loc a = ctx->getBelLocation(lut->bel), b = ctx->getBelLocation(moved->bel);
            EXPECT_EQ(tiles_between(a, b), 0);
            EXPECT_EQ(b.z - a.z, BEL_FF - BEL_6LUT);
        }
        return tiles_between(ctx->getBelLocation(moved->bel), home);
    }

    Context *ctx;
    XilinxImpl *xil;
    NetInfo *clock; // with it the paths have a timing cost
};

TEST_F(XilinxPlacerRefineTest, by_default_a_cell_behind_a_wall_stays_there)
{
    EXPECT_GT(refined_distance(false, false), 40);
}

TEST_F(XilinxPlacerRefineTest, with_wanted_moves_it_goes_to_its_nets) { EXPECT_LE(refined_distance(false, true), 3); }

TEST_F(XilinxPlacerRefineTest, and_so_does_a_lut_with_its_flip_flop) { EXPECT_LE(refined_distance(true, true), 3); }

TEST_F(XilinxPlacerRefineTest, placer1_refine_preserves_constr_bels_region)
{
    std::vector<BelId> ffs;
    for (BelId bel : ctx->getBels()) {
        if (ctx->getBelType(bel) == id_SLICE_FFX && ctx->getBelLocation(bel).z == BEL_FF) {
            ffs.push_back(bel);
            if (ffs.size() >= 16)
                break;
        }
    }
    ASSERT_GE(ffs.size(), 2U);

    BelId bel_a = ffs[0];
    Loc la = ctx->getBelLocation(bel_a);
    BelId bel_b = BelId();
    for (size_t i = 1; i < ffs.size(); i++) {
        Loc l = ctx->getBelLocation(ffs[i]);
        if ((l.x != la.x || l.y != la.y) && std::abs(l.x - la.x) <= 3 && std::abs(l.y - la.y) <= 3) {
            bel_b = ffs[i];
            break;
        }
    }
    ASSERT_NE(bel_a, BelId());
    ASSERT_NE(bel_b, BelId());

    CellInfo *src = flip_flop("src", nullptr);
    CellInfo *dst_constrained = flip_flop("dst_constrained", src->getPort(id_Q));
    CellInfo *free_neighbor = flip_flop("free_neighbor", src->getPort(id_Q));
    CellInfo *sink_near_b = flip_flop("sink_near_b", dst_constrained->getPort(id_Q));

    ctx->createRectangularRegion(ctx->id("reg_a"), 0, 0, -1, -1);
    ctx->addBelToRegion(ctx->id("reg_a"), bel_a);
    ctx->constrainCellToRegion(dst_constrained->name, ctx->id("reg_a"));

    ctx->assignArchInfo();
    xil->assign_cell_tags();
    xil->cell_tags_set = true;

    ctx->bindBel(bel_a, dst_constrained, STRENGTH_WEAK);
    ctx->bindBel(bel_b, free_neighbor, STRENGTH_WEAK);
    // Anchor source near bel_b and sink near bel_a to give swaps an incentive.
    Loc lb = ctx->getBelLocation(bel_b);
    BelId src_bel = ctx->getBelByLocation(Loc(lb.x, lb.y, (1 << 4) | BEL_FF));
    BelId sink_bel = ctx->getBelByLocation(Loc(ctx->getBelLocation(bel_a).x, ctx->getBelLocation(bel_a).y, (1 << 4) | BEL_FF));
    ASSERT_NE(src_bel, BelId());
    ASSERT_NE(sink_bel, BelId());
    ctx->bindBel(src_bel, src, STRENGTH_LOCKED);
    ctx->bindBel(sink_bel, sink_near_b, STRENGTH_LOCKED);

    Placer1Cfg cfg(ctx);
    EXPECT_TRUE(placer1_refine(ctx, cfg));
    EXPECT_TRUE(dst_constrained->testRegion(dst_constrained->bel));
    EXPECT_EQ(dst_constrained->bel, bel_a);
}

TEST_F(XilinxPlacerRefineTest, parallel_refine_accept_rate_guards_zero_moves)
{
    double zero_rate = parallel_refine_accept_rate(0, 0);
    EXPECT_TRUE(std::isfinite(zero_rate));
    EXPECT_DOUBLE_EQ(zero_rate, 0.0);
    EXPECT_DOUBLE_EQ(parallel_refine_accept_rate(3, 10), 0.3);
}

#if !defined(NPNR_DISABLE_THREADS)
TEST_F(XilinxPlacerRefineTest, parallel_refine_preserves_constr_bels_region_and_handles_all_locked)
{
    std::vector<BelId> ffs;
    for (BelId bel : ctx->getBels()) {
        if (ctx->getBelType(bel) == id_SLICE_FFX && ctx->getBelLocation(bel).z == BEL_FF) {
            ffs.push_back(bel);
            if (ffs.size() >= 16)
                break;
        }
    }
    ASSERT_GE(ffs.size(), 8U);

    // Put a constrained LUT+FF cluster and an unconstrained FF in neighboring tiles.
    NetInfo *src_net = ctx->createNet(ctx->id("pr_src"));
    CellInfo *lut = lut1("pr_lut", src_net);
    CellInfo *ff = flip_flop("pr_ff", lut->getPort(id_O6));
    lut->cluster = ff->cluster = lut->name;
    lut->constr_children.push_back(ff);
    lut->constr_abs_z = ff->constr_abs_z = false;
    ff->constr_z = BEL_FF - BEL_6LUT;

    CellInfo *free_ff = flip_flop("pr_free_ff", src_net);
    BelId bel_0 = ffs[0];
    Loc l0 = ctx->getBelLocation(bel_0);
    BelId bel_1 = BelId();
    for (size_t i = 1; i < ffs.size(); i++) {
        Loc cand = ctx->getBelLocation(ffs[i]);
        if (cand.x != l0.x || cand.y != l0.y) {
            bel_1 = ffs[i];
            break;
        }
    }
    ASSERT_NE(bel_1, BelId());
    Loc l1 = ctx->getBelLocation(bel_1);
    BelId lut_bel = ctx->getBelByLocation(Loc(l0.x, l0.y, BEL_6LUT));
    ASSERT_NE(lut_bel, BelId());

    ctx->createRectangularRegion(ctx->id("pr_reg"), 0, 0, -1, -1);
    ctx->addBelToRegion(ctx->id("pr_reg"), lut_bel);
    ctx->addBelToRegion(ctx->id("pr_reg"), bel_0);
    ctx->constrainCellToRegion(lut->name, ctx->id("pr_reg"));
    ctx->constrainCellToRegion(ff->name, ctx->id("pr_reg"));

    ctx->assignArchInfo();
    xil->assign_cell_tags();
    xil->cell_tags_set = true;

    ctx->bindBel(lut_bel, lut, STRENGTH_STRONG);
    ctx->bindBel(bel_0, ff, STRENGTH_STRONG);
    ctx->bindBel(bel_1, free_ff, STRENGTH_WEAK);
    EXPECT_TRUE(l0.x != l1.x || l0.y != l1.y);

    ParallelRefineCfg pr_cfg(ctx);
    pr_cfg.threads = 4;
    pr_cfg.inner_iters = 5;
    pr_cfg.min_thread_size = 1;
    EXPECT_TRUE(parallel_refine(ctx, pr_cfg));
    EXPECT_NE(lut->bel, BelId());
    EXPECT_NE(ff->bel, BelId());
    EXPECT_NE(free_ff->bel, BelId());
    EXPECT_TRUE(lut->testRegion(lut->bel));
    EXPECT_TRUE(ff->testRegion(ff->bel));

    // All-locked design (n_move == 0) must terminate cleanly without NaN / crash.
    ctx->unbindBel(lut->bel);
    ctx->unbindBel(ff->bel);
    ctx->unbindBel(free_ff->bel);
    ctx->bindBel(lut_bel, lut, STRENGTH_LOCKED);
    ctx->bindBel(bel_0, ff, STRENGTH_LOCKED);
    ctx->bindBel(bel_1, free_ff, STRENGTH_LOCKED);
    EXPECT_TRUE(parallel_refine(ctx, pr_cfg));
    EXPECT_EQ(lut->bel, lut_bel);
    EXPECT_EQ(ff->bel, bel_0);
    EXPECT_EQ(free_ff->bel, bel_1);
}
#endif

TEST_F(XilinxPlacerRefineTest, place_partition_split_is_strictly_disjoint_on_degenerate_axis)
{
    BelId single_bel = BelId();
    for (BelId bel : ctx->getBels()) {
        if (ctx->getBelType(bel) == id_SLICE_FFX) {
            single_bel = bel;
            break;
        }
    }
    ASSERT_NE(single_bel, BelId());
    Loc loc = ctx->getBelLocation(single_bel);

    CellInfo *c0 = flip_flop("deg_c0", nullptr);
    ctx->bindBel(single_bel, c0, STRENGTH_WEAK);

    PlacePartition part(ctx), l, r;
    ASSERT_EQ(part.cells.size(), 1U);
    part.split(ctx, false, 0.5f, l, r);
    EXPECT_TRUE(l.x1 < r.x0);
    EXPECT_TRUE(r.cells.empty());

    part.split(ctx, true, 0.5f, l, r);
    EXPECT_TRUE(l.y1 < r.y0);
    EXPECT_TRUE(r.cells.empty());

    // Split with all cells in one column also yields strictly disjoint X intervals.
    int other_sub = ((loc.z >> 4) == 0) ? 1 : 0;
    BelId same_col_bel = ctx->getBelByLocation(Loc(loc.x, loc.y, (other_sub << 4) | BEL_FF));
    ASSERT_NE(same_col_bel, BelId());
    CellInfo *c1 = flip_flop("deg_c1", nullptr);
    ctx->bindBel(same_col_bel, c1, STRENGTH_WEAK);
    PlacePartition part2(ctx), l2, r2;
    part2.split(ctx, false, 0.5f, l2, r2);
    EXPECT_TRUE(l2.x1 < r2.x0);
    EXPECT_EQ(l2.cells.size(), 2U);
    EXPECT_TRUE(r2.cells.empty());
}

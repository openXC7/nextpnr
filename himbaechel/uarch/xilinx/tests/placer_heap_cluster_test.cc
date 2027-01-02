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

#include <set>
#include <string>
#include <utility>
#include <vector>
#include "command.h"
#include "gtest/gtest.h"
#include "nextpnr.h"
#include "placer_heap.h"
#include "uarch/xilinx/xilinx.h"

#define HIMBAECHEL_CONSTIDS "uarch/xilinx/constids.inc"
#include "himbaechel_constids.h"

USING_NEXTPNR_NAMESPACE

class XilinxPlacerHeapClusterTest : public ::testing::Test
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
        ctx->settings[ctx->id("timing_driven")] = Property(0, 1);
        ctx->settings[ctx->id("target_freq")] = std::to_string(100e6);
        ctx->settings[ctx->id("placerHeap/alpha")] = std::string("0.1");
        ctx->settings[ctx->id("placerHeap/beta")] = std::string("0.9");
        ctx->settings[ctx->id("placerHeap/criticalityExponent")] = Property(2);
        ctx->settings[ctx->id("placerHeap/timingWeight")] = Property(10);
        // Disable post-HeAP placer1_refine (which rebinds moved clusters with STRENGTH_WEAK)
        // so we directly verify HeAP's try_place_cluster() placement strength and rollback.
        ctx->settings[ctx->id("placer/noRefine")] = Property(1, 1);
    }

    void TearDown() override { delete ctx; }

    CellInfo *make_ff(const std::string &name, NetInfo *clk, NetInfo *d)
    {
        CellInfo *ff = ctx->createCell(ctx->id(name), id_SLICE_FFX);
        for (auto p : {id_D, id_CK, id_CE, id_SR})
            ff->addInput(p);
        ff->addOutput(id_Q);
        ff->attrs[id_X_ORIG_TYPE] = Property("FDRE");
        ff->connectPort(id_CK, clk);
        ff->connectPort(id_D, d);
        ff->connectPort(id_Q, ctx->createNet(ctx->id(name + "_q")));
        return ff;
    }

    CellInfo *make_lut1(const std::string &name, NetInfo *a)
    {
        CellInfo *lut = ctx->createCell(ctx->id(name), id_SLICE_LUTX);
        lut->addInput(id_A1);
        lut->addOutput(id_O6);
        lut->params[id_INIT] = Property(2, 2);
        lut->attrs[id_X_ORIG_TYPE] = std::string("LUT1");
        lut->connectPort(id_A1, a);
        lut->connectPort(id_O6, ctx->createNet(ctx->id(name + "_o")));
        return lut;
    }

    std::pair<CellInfo *, CellInfo *> make_lut_ff_cluster(const std::string &prefix, NetInfo *clk, NetInfo *in_net)
    {
        CellInfo *lut = make_lut1(prefix + "_lut", in_net);
        CellInfo *ff = make_ff(prefix + "_ff", clk, lut->getPort(id_O6));
        lut->cluster = ff->cluster = lut->name;
        lut->constr_children.push_back(ff);
        lut->constr_abs_z = ff->constr_abs_z = false;
        ff->constr_z = BEL_FF - BEL_6LUT;
        return {lut, ff};
    }

    Context *ctx = nullptr;
    XilinxImpl *xil = nullptr;
};

TEST_F(XilinxPlacerHeapClusterTest, constrained_clusters_stay_bound_valid_and_strong_with_chain_ripup)
{
    std::vector<std::pair<int, int>> tiles;
    std::set<std::pair<int, int>> seen;
    for (BelId bel : ctx->getBels()) {
        if (ctx->getBelType(bel) == id_SLICE_LUTX) {
            Loc l = ctx->getBelLocation(bel);
            if (seen.emplace(l.x, l.y).second) {
                tiles.emplace_back(l.x, l.y);
                if (tiles.size() == 2)
                    break;
            }
        }
    }
    ASSERT_EQ(tiles.size(), 2U);
    const auto t0 = tiles[0];
    const auto t1 = tiles[1];

    IdString reg_t0_t1 = ctx->id("reg_t0_t1");
    IdString reg_t0_only = ctx->id("reg_t0_only");
    ctx->createRectangularRegion(reg_t0_t1, 0, 0, -1, -1);
    ctx->createRectangularRegion(reg_t0_only, 0, 0, -1, -1);
    for (BelId bel : ctx->getBels()) {
        auto t = ctx->getBelType(bel);
        Loc l = ctx->getBelLocation(bel);
        if (!((t == id_SLICE_LUTX && (l.z & 0xf) == BEL_6LUT) || (t == id_SLICE_FFX && (l.z & 0xf) == BEL_FF)))
            continue;
        if (l.x == t0.first && l.y == t0.second) {
            ctx->addBelToRegion(reg_t0_only, bel);
            ctx->addBelToRegion(reg_t0_t1, bel);
        } else if (l.x == t1.first && l.y == t1.second) {
            ctx->addBelToRegion(reg_t0_t1, bel);
        }
    }

    NetInfo *clk_a = ctx->createNet(ctx->id("clk_a"));
    NetInfo *clk_b = ctx->createNet(ctx->id("clk_b"));
    NetInfo *src = ctx->createNet(ctx->id("src"));

    // Lock a clk_b LUT+FF in subslice 0 of T0 so half-slice 0 cannot accept clk_a clusters.
    CellInfo *lock_b_lut = make_lut1("lock_b_lut", src);
    CellInfo *lock_b_ff = make_ff("lock_b_ff", clk_b, lock_b_lut->getPort(id_O6));
    NetInfo *anchor_q = lock_b_ff->getPort(id_Q);

    BelId lock_lut_bel = ctx->getBelByLocation(Loc(t0.first, t0.second, BEL_6LUT));
    BelId lock_ff_bel = ctx->getBelByLocation(Loc(t0.first, t0.second, BEL_FF));
    ASSERT_NE(lock_lut_bel, BelId());
    ASSERT_NE(lock_ff_bel, BelId());

    // Fill the remaining 7 subslices of T0 first: 3 clk_b (half-slice 0) + 4 clk_a (half-slice 1).
    std::vector<std::pair<CellInfo *, CellInfo *>> all_clusters;
    std::vector<std::pair<CellInfo *, CellInfo *>> clk_b_clusters;
    std::vector<std::pair<CellInfo *, CellInfo *>> clk_a_clusters;
    for (int i = 0; i < 3; i++) {
        auto pair = make_lut_ff_cluster("cb" + std::to_string(i), clk_b, anchor_q);
        ctx->constrainCellToRegion(pair.first->name, reg_t0_t1);
        ctx->constrainCellToRegion(pair.second->name, reg_t0_t1);
        all_clusters.push_back(pair);
        clk_b_clusters.push_back(pair);
    }
    for (int i = 0; i < 4; i++) {
        auto pair = make_lut_ff_cluster("ca" + std::to_string(i), clk_a, anchor_q);
        ctx->constrainCellToRegion(pair.first->name, reg_t0_t1);
        ctx->constrainCellToRegion(pair.second->name, reg_t0_t1);
        all_clusters.push_back(pair);
        clk_a_clusters.push_back(pair);
    }

    // Legalize target_a last inside T0 only; it must reject clk_b rollbacks against lock_b_ff
    // and rip up + relocate one clk_a cluster to T1.
    auto target_a = make_lut_ff_cluster("target_a", clk_a, anchor_q);
    ctx->constrainCellToRegion(target_a.first->name, reg_t0_only);
    ctx->constrainCellToRegion(target_a.second->name, reg_t0_only);
    all_clusters.push_back(target_a);

    ctx->assignArchInfo();
    xil->assign_cell_tags();
    xil->cell_tags_set = true;

    ctx->bindBel(lock_lut_bel, lock_b_lut, STRENGTH_LOCKED);
    ctx->bindBel(lock_ff_bel, lock_b_ff, STRENGTH_LOCKED);

    PlacerHeapCfg cfg(ctx);
    cfg.chainRipup = true;
    cfg.timing_driven = false;
    // Keep control-set checks enabled (xc7_logic_tile_valid() enforces FF clock sharing
    // unconditionally in halfs[0] regardless of HeAP's control-set placement hint).
    // chain_ripup_radius is max(max_x, max_y); allow radius to grow past the 10k-attempt small-design default.
    cfg.cell_placement_timeout = 0;
    cfg.get_cell_legalisation_weight = [&](Context *, CellInfo *ci) { return ci == target_a.first ? 0.5f : 10.0f; };
    ASSERT_TRUE(placer_heap(ctx, cfg));

    for (const auto &pair : all_clusters) {
        CellInfo *lut = pair.first;
        CellInfo *ff = pair.second;
        ASSERT_NE(lut->bel, BelId()) << lut->name.str(ctx);
        ASSERT_NE(ff->bel, BelId()) << ff->name.str(ctx);
        EXPECT_EQ(ctx->getBoundBelCell(lut->bel), lut);
        EXPECT_EQ(ctx->getBoundBelCell(ff->bel), ff);
        EXPECT_TRUE(lut->testRegion(lut->bel));
        EXPECT_TRUE(ff->testRegion(ff->bel));
        EXPECT_TRUE(ctx->isBelLocationValid(lut->bel));
        EXPECT_TRUE(ctx->isBelLocationValid(ff->bel));
        EXPECT_EQ(lut->belStrength, STRENGTH_STRONG);
        EXPECT_EQ(ff->belStrength, STRENGTH_STRONG);
        Loc ll = ctx->getBelLocation(lut->bel);
        Loc lf = ctx->getBelLocation(ff->bel);
        EXPECT_EQ(ll.x, lf.x);
        EXPECT_EQ(ll.y, lf.y);
        EXPECT_EQ(lf.z - ll.z, BEL_FF - BEL_6LUT);
    }

    Loc tl = ctx->getBelLocation(target_a.first->bel);
    EXPECT_EQ(tl.x, t0.first);
    EXPECT_EQ(tl.y, t0.second);

    int relocated_to_t1 = 0;
    for (const auto &pair : clk_a_clusters) {
        Loc l = ctx->getBelLocation(pair.first->bel);
        if (l.x == t1.first && l.y == t1.second)
            relocated_to_t1++;
    }
    // All 3 clk_b clusters remain bound and STRENGTH_STRONG in T0 half-slice 0 (rolled back
    // cleanly if target_a tried placing in half-slice 0 against locked lock_b_ff).
    for (const auto &pair : clk_b_clusters) {
        Loc lb = ctx->getBelLocation(pair.first->bel);
        EXPECT_EQ(lb.x, t0.first);
        EXPECT_EQ(lb.y, t0.second);
        EXPECT_LT(lb.z >> 4, 4);
        EXPECT_EQ(pair.first->belStrength, STRENGTH_STRONG);
        EXPECT_EQ(pair.second->belStrength, STRENGTH_STRONG);
    }

    EXPECT_GE(relocated_to_t1, 1) << "T0=(" << t0.first << "," << t0.second << ") T1=(" << t1.first << ","
                                  << t1.second << ") target_a=(" << tl.x << "," << tl.y << "," << tl.z
                                  << ") lock_b=(" << ctx->getBelLocation(lock_b_ff->bel).x << ","
                                  << ctx->getBelLocation(lock_b_ff->bel).y << ","
                                  << ctx->getBelLocation(lock_b_ff->bel).z << ") ca0=("
                                  << ctx->getBelLocation(clk_a_clusters[0].first->bel).x << ","
                                  << ctx->getBelLocation(clk_a_clusters[0].first->bel).y << ","
                                  << ctx->getBelLocation(clk_a_clusters[0].first->bel).z << ")";
}

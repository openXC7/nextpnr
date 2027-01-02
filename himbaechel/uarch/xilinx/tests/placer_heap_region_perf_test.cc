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

class XilinxPlacerHeapRegionPerfTest : public ::testing::Test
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

    Context *ctx = nullptr;
    XilinxImpl *xil = nullptr;
};

TEST_F(XilinxPlacerHeapRegionPerfTest, adjacent_regions_keep_control_set_candidates_inside_region)
{
    std::vector<std::pair<int, int>> tiles;
    std::set<std::pair<int, int>> seen;
    for (BelId bel : ctx->getBels()) {
        if (ctx->getBelType(bel) == id_SLICE_FFX) {
            Loc l = ctx->getBelLocation(bel);
            if (seen.emplace(l.x, l.y).second) {
                tiles.emplace_back(l.x, l.y);
                if (tiles.size() == 3)
                    break;
            }
        }
    }
    ASSERT_EQ(tiles.size(), 3U);

    IdString reg_a = ctx->id("reg_a");
    IdString reg_b = ctx->id("reg_b");
    ctx->createRectangularRegion(reg_a, 0, 0, -1, -1);
    ctx->createRectangularRegion(reg_b, 0, 0, -1, -1);
    for (BelId bel : ctx->getBels()) {
        if (ctx->getBelType(bel) != id_SLICE_FFX)
            continue;
        Loc l = ctx->getBelLocation(bel);
        if (l.x == tiles[0].first && l.y == tiles[0].second)
            ctx->addBelToRegion(reg_a, bel);
        else if ((l.x == tiles[1].first && l.y == tiles[1].second) ||
                 (l.x == tiles[2].first && l.y == tiles[2].second))
            ctx->addBelToRegion(reg_b, bel);
    }

    NetInfo *clk = ctx->createNet(ctx->id("shared_clk"));
    NetInfo *raw_src = ctx->createNet(ctx->id("raw_src"));
    CellInfo *src_drv = make_ff("src_drv", clk, raw_src);
    NetInfo *src = src_drv->getPort(id_Q);
    BelId drv_bel = ctx->getBelByLocation(Loc(tiles[0].first, tiles[0].second, BEL_FF));
    ASSERT_NE(drv_bel, BelId());
    // Lock src_drv outside the test regions so all test FFs have real connectivity and enter HeAP legalisation.
    BelId drv_outside = BelId();
    for (BelId bel : ctx->getBels()) {
        if (ctx->getBelType(bel) != id_SLICE_FFX)
            continue;
        Loc l = ctx->getBelLocation(bel);
        bool in_test = false;
        for (int i = 0; i < 3; i++)
            if (l.x == tiles[i].first && l.y == tiles[i].second)
                in_test = true;
        if (!in_test) {
            drv_outside = bel;
            break;
        }
    }
    ASSERT_NE(drv_outside, BelId());

    std::vector<CellInfo *> ffs_a, ffs_b;
    for (int i = 0; i < 4; i++) {
        CellInfo *ff = make_ff("a_" + std::to_string(i), clk, src);
        ctx->constrainCellToRegion(ff->name, reg_a);
        ffs_a.push_back(ff);
    }
    for (int i = 0; i < 16; i++) {
        CellInfo *ff = make_ff("b_" + std::to_string(i), clk, src);
        ctx->constrainCellToRegion(ff->name, reg_b);
        ffs_b.push_back(ff);
    }

    ctx->assignArchInfo();
    xil->assign_cell_tags();
    xil->cell_tags_set = true;
    ctx->bindBel(drv_outside, src_drv, STRENGTH_LOCKED);

    PlacerHeapCfg cfg(ctx);
    cfg.timing_driven = false;
    cfg.ff_bel_bucket = ctx->getBelBucketForCellType(id_SLICE_FFX);
    std::vector<int> z_all;
    for (BelId bel : ctx->getBels()) {
        if (ctx->getBelType(bel) == id_SLICE_FFX) {
            Loc l = ctx->getBelLocation(bel);
            if (l.x == tiles[0].first && l.y == tiles[0].second)
                z_all.push_back(l.z);
        }
    }
    std::sort(z_all.begin(), z_all.end());
    cfg.ff_control_set_groups = {z_all};
    cfg.ctrl_set_max_radius = {18, 12, 6, 3};
    cfg.get_cell_control_set = [](Context *, const CellInfo *) { return 0; };
    ASSERT_TRUE(placer_heap(ctx, cfg));

    for (CellInfo *ff : ffs_a) {
        ASSERT_NE(ff->bel, BelId());
        EXPECT_TRUE(ff->testRegion(ff->bel));
    }
    for (CellInfo *ff : ffs_b) {
        ASSERT_NE(ff->bel, BelId());
        EXPECT_TRUE(ff->testRegion(ff->bel));
    }
}

TEST_F(XilinxPlacerHeapRegionPerfTest, sparse_two_tile_region_places_reliably_under_tight_attempt_budget)
{
    std::pair<int, int> first_xy{-1, -1}, far_xy{-1, -1};
    for (BelId bel : ctx->getBels()) {
        if (ctx->getBelType(bel) != id_SLICE_FFX)
            continue;
        Loc l = ctx->getBelLocation(bel);
        if (first_xy.first == -1) {
            first_xy = {l.x, l.y};
        } else if (std::abs(l.x - first_xy.first) >= 30 && std::abs(l.y - first_xy.second) >= 30) {
            far_xy = {l.x, l.y};
            break;
        }
    }
    ASSERT_NE(far_xy.first, -1);

    IdString sparse_reg = ctx->id("sparse_reg");
    ctx->createRectangularRegion(sparse_reg, 0, 0, -1, -1);
    for (BelId bel : ctx->getBels()) {
        if (ctx->getBelType(bel) != id_SLICE_FFX)
            continue;
        Loc l = ctx->getBelLocation(bel);
        if ((l.x == first_xy.first && l.y == first_xy.second) || (l.x == far_xy.first && l.y == far_xy.second))
            ctx->addBelToRegion(sparse_reg, bel);
    }

    NetInfo *clk = ctx->createNet(ctx->id("sp_clk"));
    NetInfo *raw_src = ctx->createNet(ctx->id("sp_raw_src"));
    CellInfo *src_drv = make_ff("sp_drv", clk, raw_src);
    NetInfo *src = src_drv->getPort(id_Q);
    BelId drv_outside = BelId();
    for (BelId bel : ctx->getBels()) {
        if (ctx->getBelType(bel) != id_SLICE_FFX)
            continue;
        Loc l = ctx->getBelLocation(bel);
        if (!(l.x == first_xy.first && l.y == first_xy.second) && !(l.x == far_xy.first && l.y == far_xy.second)) {
            drv_outside = bel;
            break;
        }
    }
    ASSERT_NE(drv_outside, BelId());

    std::vector<CellInfo *> cells;
    for (int i = 0; i < 6; i++) {
        CellInfo *ff = make_ff("sp_" + std::to_string(i), clk, src);
        ctx->constrainCellToRegion(ff->name, sparse_reg);
        cells.push_back(ff);
    }

    ctx->assignArchInfo();
    xil->assign_cell_tags();
    xil->cell_tags_set = true;
    ctx->bindBel(drv_outside, src_drv, STRENGTH_LOCKED);

    PlacerHeapCfg cfg(ctx);
    cfg.timing_driven = false;
    cfg.disableCtrlSet = true;
    cfg.cell_placement_timeout = 500;
    ASSERT_TRUE(placer_heap(ctx, cfg));

    for (CellInfo *ff : cells) {
        ASSERT_NE(ff->bel, BelId());
        EXPECT_TRUE(ff->testRegion(ff->bel));
    }
}

TEST_F(XilinxPlacerHeapRegionPerfTest, hollow_region_ctrl_set_skips_out_of_region_tiles_before_limit)
{
    // Collect SLICE_FFX tiles and pick a center tile_near, a legal tile_far inside ctrl_set_max_radius=18,
    // and >= 11 closer out-of-region tiles STRICTLY inside the bounding box of {tile_near, tile_far}.
    std::vector<std::pair<int, int>> all_tiles;
    std::set<std::pair<int, int>> seen;
    for (BelId bel : ctx->getBels()) {
        if (ctx->getBelType(bel) != id_SLICE_FFX)
            continue;
        Loc l = ctx->getBelLocation(bel);
        if (seen.emplace(l.x, l.y).second)
            all_tiles.emplace_back(l.x, l.y);
    }

    std::pair<int, int> tile_near{-1, -1}, tile_far{-1, -1};
    std::vector<std::pair<int, int>> between;
    for (const auto &a : all_tiles) {
        for (const auto &b : all_tiles) {
            int dx = b.first - a.first;
            int dy = b.second - a.second;
            int dist = std::max(std::abs(dx), std::abs(dy));
            if (dist < 10 || dist > 17 || dx <= 0 || dy <= 0)
                continue;
            std::vector<std::pair<int, int>> cand;
            for (const auto &c : all_tiles) {
                if (c == a || c == b)
                    continue;
                if (c.first >= a.first && c.first <= b.first && c.second >= a.second && c.second <= b.second) {
                    int dc = std::max(std::abs(c.first - a.first), std::abs(c.second - a.second));
                    if (dc < dist)
                        cand.push_back(c);
                }
            }
            if (cand.size() >= 11) {
                tile_near = a;
                tile_far = b;
                between = cand;
                break;
            }
        }
        if (tile_near.first != -1)
            break;
    }
    ASSERT_NE(tile_near.first, -1) << "Could not find hollow bounding box with >=11 interior tiles";

    // Build hollow region containing ONLY tile_near and tile_far.
    IdString hollow_reg = ctx->id("hollow_reg");
    ctx->createRectangularRegion(hollow_reg, 0, 0, -1, -1);
    std::vector<BelId> near_bels, far_bels;
    for (BelId bel : ctx->getBels()) {
        if (ctx->getBelType(bel) != id_SLICE_FFX)
            continue;
        Loc l = ctx->getBelLocation(bel);
        if ((l.z & 0xf) != BEL_FF)
            continue;
        if (l.x == tile_near.first && l.y == tile_near.second) {
            near_bels.push_back(bel);
        } else if (l.x == tile_far.first && l.y == tile_far.second) {
            ctx->addBelToRegion(hollow_reg, bel);
            far_bels.push_back(bel);
        }
    }
    ASSERT_GE(near_bels.size(), 2U);
    ASSERT_GE(far_bels.size(), 2U);
    // Add all but one BEL_FF of tile_near to hollow_reg and lock those with clk1; keep one BEL_FF
    // unlocked and outside hollow_reg so control_sets allocates a tile entry for tile_near.
    for (size_t i = 0; i + 1 < near_bels.size(); i++)
        ctx->addBelToRegion(hollow_reg, near_bels[i]);

    NetInfo *clk0 = ctx->createNet(ctx->id("hc_clk0"));
    NetInfo *clk1 = ctx->createNet(ctx->id("hc_clk1"));
    NetInfo *raw_src = ctx->createNet(ctx->id("hc_raw_src"));
    CellInfo *src_drv = make_ff("hc_drv", clk0, raw_src);
    NetInfo *src = src_drv->getPort(id_Q);

    // Fill every hollow_reg slot at tile_near with locked clk1 FFs so the target (ctrl_set=0) is pulled near
    // tile_near yet cannot sit in any legal slot there.
    std::vector<std::pair<BelId, CellInfo *>> locked_binds;
    for (size_t i = 0; i + 1 < near_bels.size(); i++) {
        CellInfo *lf = make_ff("hc_near_" + std::to_string(i), clk1, src);
        locked_binds.emplace_back(near_bels[i], lf);
    }
    // Put 11 closer out-of-region tiles with ctrl_set=0 locked FFs strictly inside the region bbox.
    // Pull target toward tile_near via a second connection from hc_near_0 isn't needed: hc_near_0..k use clk1,
    // wait — hc_mid[0..10] are all out-of-region and closer to tile_near than tile_far, using clk0.
    for (size_t i = 0; i < 11; i++) {
        BelId bel = ctx->getBelByLocation(Loc(between[i].first, between[i].second, BEL_FF));
        ASSERT_NE(bel, BelId());
        CellInfo *lf = make_ff("hc_mid_" + std::to_string(i), clk0, src);
        locked_binds.emplace_back(bel, lf);
    }
    // Put 1 locked ctrl_set=0 FF at tile_far (leaving other BELs free for the target).
    CellInfo *far_seed = make_ff("hc_far_seed", clk0, src);
    locked_binds.emplace_back(far_bels[0], far_seed);

    // Target FF constrained to hollow_reg with ctrl_set=0 and a 1-attempt random-search budget.
    // Without exact region filtering before the 10-candidate limit, the 11 closer out-of-region tiles
    // saturate the candidate list and the target cannot reach tile_far before hitting timeout=1.
    CellInfo *target = make_ff("hc_target", clk0, src);
    ctx->constrainCellToRegion(target->name, hollow_reg);

    ctx->assignArchInfo();
    xil->assign_cell_tags();
    xil->cell_tags_set = true;
    for (const auto &lb : locked_binds)
        ctx->bindBel(lb.first, lb.second, STRENGTH_LOCKED);
    // Bind src_drv on the first tile_near FF replacement? Keep src_drv in the last near_bel? Actually make_ff clk0 already exists at hc_mid[0].
    // Just lock src_drv outside the region on an unused tile.
    BelId drv_bel = BelId();
    int best_drv_d = 1000000;
    for (BelId bel : ctx->getBels()) {
        if (ctx->getBelType(bel) != id_SLICE_FFX || !ctx->checkBelAvail(bel))
            continue;
        Loc l = ctx->getBelLocation(bel);
        if ((l.z & 0xf) != BEL_FF)
            continue;
        if ((l.x == tile_near.first && l.y == tile_near.second) || (l.x == tile_far.first && l.y == tile_far.second))
            continue;
        int d = std::max(std::abs(l.x - tile_near.first), std::abs(l.y - tile_near.second));
        if (d < best_drv_d) {
            best_drv_d = d;
            drv_bel = bel;
        }
    }
    ASSERT_NE(drv_bel, BelId());
    ctx->bindBel(drv_bel, src_drv, STRENGTH_LOCKED);

    PlacerHeapCfg cfg(ctx);
    cfg.timing_driven = false;
    cfg.cell_placement_timeout = 1;
    cfg.ff_bel_bucket = ctx->getBelBucketForCellType(id_SLICE_FFX);
    std::vector<int> z_all;
    for (BelId bel : ctx->getBels()) {
        if (ctx->getBelType(bel) != id_SLICE_FFX)
            continue;
        Loc l = ctx->getBelLocation(bel);
        if (l.x == tile_far.first && l.y == tile_far.second)
            z_all.push_back(l.z);
    }
    std::sort(z_all.begin(), z_all.end());
    cfg.ff_control_set_groups = {z_all};
    cfg.ctrl_set_max_radius = {18, 18, 18, 18};
    cfg.get_cell_control_set = [clk0](Context *, const CellInfo *ci) {
        return ci->getPort(id_CK) == clk0 ? 0 : 1;
    };
    ASSERT_TRUE(placer_heap(ctx, cfg));
    ASSERT_NE(target->bel, BelId());
    EXPECT_TRUE(target->testRegion(target->bel));
    Loc tl = ctx->getBelLocation(target->bel);
    EXPECT_EQ(tl.x, tile_far.first);
    EXPECT_EQ(tl.y, tile_far.second);
}

TEST_F(XilinxPlacerHeapRegionPerfTest, sparse_region_ignores_unavailable_tiles_and_preserves_locality)
{
    std::vector<std::pair<int, int>> all_tiles;
    std::set<std::pair<int, int>> seen;
    for (BelId bel : ctx->getBels()) {
        if (ctx->getBelType(bel) != id_SLICE_FFX)
            continue;
        Loc l = ctx->getBelLocation(bel);
        if (seen.emplace(l.x, l.y).second)
            all_tiles.emplace_back(l.x, l.y);
    }
    ASSERT_GE(all_tiles.size(), 20U);

    std::pair<int, int> drv_xy = all_tiles[0];
    std::pair<int, int> unavail_xy{-1, -1}, near_xy{-1, -1}, far_xy{-1, -1};
    for (size_t i = 1; i < all_tiles.size(); i++) {
        int d = std::max(std::abs(all_tiles[i].first - drv_xy.first), std::abs(all_tiles[i].second - drv_xy.second));
        if (unavail_xy.first == -1 && d <= 3)
            unavail_xy = all_tiles[i];
        else if (near_xy.first == -1 && d >= 4 && d <= 8)
            near_xy = all_tiles[i];
        else if (far_xy.first == -1 && d >= 30) {
            far_xy = all_tiles[i];
            break;
        }
    }
    ASSERT_NE(unavail_xy.first, -1);
    ASSERT_NE(near_xy.first, -1);
    ASSERT_NE(far_xy.first, -1);

    IdString loc_reg = ctx->id("loc_reg");
    ctx->createRectangularRegion(loc_reg, 0, 0, -1, -1);
    std::vector<BelId> unavail_bels;
    for (BelId bel : ctx->getBels()) {
        if (ctx->getBelType(bel) != id_SLICE_FFX)
            continue;
        Loc l = ctx->getBelLocation(bel);
        if ((l.z & 0xf) != BEL_FF)
            continue;
        if ((l.x == unavail_xy.first && l.y == unavail_xy.second) ||
            (l.x == near_xy.first && l.y == near_xy.second) || (l.x == far_xy.first && l.y == far_xy.second)) {
            ctx->addBelToRegion(loc_reg, bel);
            if (l.x == unavail_xy.first && l.y == unavail_xy.second)
                unavail_bels.push_back(bel);
        }
    }
    ASSERT_FALSE(unavail_bels.empty());

    NetInfo *clk = ctx->createNet(ctx->id("loc_clk"));
    NetInfo *raw_src = ctx->createNet(ctx->id("loc_raw_src"));
    CellInfo *src_drv = make_ff("loc_drv", clk, raw_src);
    NetInfo *src = src_drv->getPort(id_Q);

    std::vector<std::pair<BelId, CellInfo *>> locked;
    for (size_t i = 0; i < unavail_bels.size(); i++)
        locked.emplace_back(unavail_bels[i], make_ff("loc_u_" + std::to_string(i), clk, src));

    CellInfo *target = make_ff("loc_target", clk, src);
    ctx->constrainCellToRegion(target->name, loc_reg);

    ctx->assignArchInfo();
    xil->assign_cell_tags();
    xil->cell_tags_set = true;
    BelId drv_bel = ctx->getBelByLocation(Loc(drv_xy.first, drv_xy.second, BEL_FF));
    ASSERT_NE(drv_bel, BelId());
    ctx->bindBel(drv_bel, src_drv, STRENGTH_LOCKED);
    for (const auto &lb : locked)
        ctx->bindBel(lb.first, lb.second, STRENGTH_LOCKED);

    PlacerHeapCfg cfg(ctx);
    cfg.timing_driven = false;
    cfg.disableCtrlSet = true;
    cfg.cell_placement_timeout = 200;
    ASSERT_TRUE(placer_heap(ctx, cfg));

    ASSERT_NE(target->bel, BelId());
    EXPECT_TRUE(target->testRegion(target->bel));
    Loc tl = ctx->getBelLocation(target->bel);
    EXPECT_EQ(tl.x, near_xy.first);
    EXPECT_EQ(tl.y, near_xy.second);
}

TEST_F(XilinxPlacerHeapRegionPerfTest, cluster_with_unconstrained_root_and_constrained_member_places_reliably)
{
    std::pair<int, int> first_xy{-1, -1}, far_xy{-1, -1};
    for (BelId bel : ctx->getBels()) {
        if (ctx->getBelType(bel) != id_SLICE_FFX)
            continue;
        Loc l = ctx->getBelLocation(bel);
        if (first_xy.first == -1) {
            first_xy = {l.x, l.y};
        } else if (std::abs(l.x - first_xy.first) >= 30 && std::abs(l.y - first_xy.second) >= 30) {
            far_xy = {l.x, l.y};
            break;
        }
    }
    ASSERT_NE(far_xy.first, -1);

    IdString member_reg = ctx->id("member_reg");
    ctx->createRectangularRegion(member_reg, 0, 0, -1, -1);
    for (BelId bel : ctx->getBels()) {
        if (ctx->getBelType(bel) != id_SLICE_FFX)
            continue;
        Loc l = ctx->getBelLocation(bel);
        if ((l.x == first_xy.first && l.y == first_xy.second) || (l.x == far_xy.first && l.y == far_xy.second))
            ctx->addBelToRegion(member_reg, bel);
    }

    NetInfo *clk = ctx->createNet(ctx->id("cl_clk"));
    NetInfo *raw_src = ctx->createNet(ctx->id("cl_raw_src"));
    CellInfo *src_drv = make_ff("cl_drv", clk, raw_src);
    NetInfo *src = src_drv->getPort(id_Q);

    BelId drv_outside = BelId();
    for (BelId bel : ctx->getBels()) {
        if (ctx->getBelType(bel) != id_SLICE_FFX)
            continue;
        Loc l = ctx->getBelLocation(bel);
        if (!(l.x == first_xy.first && l.y == first_xy.second) && !(l.x == far_xy.first && l.y == far_xy.second)) {
            drv_outside = bel;
            break;
        }
    }
    ASSERT_NE(drv_outside, BelId());

    // Build a 2-cell LUT+FF cluster where root LUT is unconstrained (region == nullptr)
    // and member FF is constrained to the sparse 2-tile member_reg.
    CellInfo *lut = ctx->createCell(ctx->id("cl_root_lut"), id_SLICE_LUTX);
    lut->addInput(id_A1);
    lut->addOutput(id_O6);
    lut->params[id_INIT] = Property(2, 2);
    lut->attrs[id_X_ORIG_TYPE] = std::string("LUT1");
    lut->connectPort(id_A1, src);
    lut->connectPort(id_O6, ctx->createNet(ctx->id("cl_root_lut_o")));

    CellInfo *ff = make_ff("cl_mem_ff", clk, lut->getPort(id_O6));
    lut->cluster = ff->cluster = lut->name;
    lut->constr_children.push_back(ff);
    lut->constr_abs_z = ff->constr_abs_z = false;
    ff->constr_z = BEL_FF - BEL_6LUT;
    ctx->constrainCellToRegion(ff->name, member_reg);

    ctx->assignArchInfo();
    xil->assign_cell_tags();
    xil->cell_tags_set = true;
    ctx->bindBel(drv_outside, src_drv, STRENGTH_LOCKED);

    PlacerHeapCfg cfg(ctx);
    cfg.timing_driven = false;
    cfg.disableCtrlSet = true;
    cfg.cell_placement_timeout = 500;
    ASSERT_TRUE(placer_heap(ctx, cfg));

    ASSERT_NE(lut->bel, BelId());
    ASSERT_NE(ff->bel, BelId());
    EXPECT_EQ(lut->region, nullptr);
    EXPECT_TRUE(ff->testRegion(ff->bel));
    Loc ll = ctx->getBelLocation(lut->bel);
    Loc lf = ctx->getBelLocation(ff->bel);
    EXPECT_EQ(ll.x, lf.x);
    EXPECT_EQ(ll.y, lf.y);
}

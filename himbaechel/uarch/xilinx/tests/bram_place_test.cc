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
#include <cstdlib>
#include <set>
#include <string>
#include <utility>
#include <vector>
#include "command.h"
#include "gtest/gtest.h"
#include "log.h"
#include "nextpnr.h"
#include "uarch/xilinx/xilinx.h"

#define HIMBAECHEL_CONSTIDS "uarch/xilinx/constids.inc"
#include "himbaechel_constids.h"

USING_NEXTPNR_NAMESPACE

// bram-place moves a block RAM only to a free site nearer its readers than its own; with -o bram-place-nearer=off it
// lifts every block RAM and regrows the read-mux groups around their readers, the largest group first.  The case: a
// lone block RAM on the site nearest its readers, and a group of two read at the same place but put far away.
// Moved nearer, the lone block RAM keeps that site; regrown, the group takes it.  Thirteen more block RAMs that
// nothing reads make up the sixteen the pass needs.
class XilinxBramPlaceTest : public ::testing::Test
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

    void set_option(const char *name, const char *value)
    {
        ctx->args.options.insert(
                std::make_pair(std::string(name), po::variable_value(boost::any(std::string(value)), false)));
    }

    // The free bels of a type in tile (x, y)
    std::vector<BelId> free_bels(int x, int y, IdString type) const
    {
        std::vector<BelId> found;
        const bool on_grid = x >= 0 && y >= 0 && x < ctx->getGridDimX() && y < ctx->getGridDimY();
        if (!on_grid)
            return found;
        for (BelId bel : ctx->getBelsByTile(x, y)) {
            const bool free_of_type = ctx->getBelType(bel) == type && ctx->checkBelAvail(bel);
            if (free_of_type)
                found.push_back(bel);
        }
        return found;
    }

    CellInfo *block_ram(const std::string &name, int data_outputs)
    {
        CellInfo *ci = ctx->createCell(ctx->id(name), id_RAMB36E1_RAMB36E1);
        for (int i = 0; i < data_outputs; i++) {
            IdString port = ctx->idf("DOADO%d", i);
            ci->addOutput(port);
            ci->connectPort(port, ctx->createNet(ctx->idf("%s_do%d", name.c_str(), i)));
        }
        return ci;
    }

    CellInfo *flip_flop(const std::string &name, NetInfo *d)
    {
        CellInfo *ff = ctx->createCell(ctx->id(name), id_SLICE_FFX);
        for (auto p : {id_D, id_CK, id_CE, id_SR})
            ff->addInput(p);
        ff->addOutput(id_Q);
        ff->attrs[id_X_ORIG_TYPE] = Property("FDRE");
        ff->connectPort(id_D, d);
        return ff;
    }

    // Builds and places the case; false if no block RAM site has the logic tiles it needs
    bool build_case()
    {
        // A tile of each block RAM site, nearest the middle of the die first
        std::vector<BelId> sites;
        std::set<std::pair<int, int>> tiles;
        for (BelId bel : ctx->getBels()) {
            const bool takes_ramb36 = ctx->isValidBelForCellType(id_RAMB36E1_RAMB36E1, bel);
            if (!takes_ramb36)
                continue;
            const Loc l = ctx->getBelLocation(bel);
            const bool first_of_its_tile = tiles.insert(std::make_pair(l.x, l.y)).second;
            if (first_of_its_tile)
                sites.push_back(bel);
        }
        const int mx = ctx->getGridDimX() / 2, my = ctx->getGridDimY() / 2;
        auto from = [&](BelId bel, int x, int y) {
            const Loc l = ctx->getBelLocation(bel);
            return std::abs(l.x - x) + std::abs(l.y - y);
        };
        std::stable_sort(sites.begin(), sites.end(),
                         [&](BelId a, BelId b) { return from(a, mx, my) < from(b, mx, my); });
        const bool too_few_sites = sites.size() < 16;
        if (too_few_sites)
            return false;
        // The readers: two flip-flops of each block RAM, as far left of its site as right, so the readers' centroid is
        // the site itself
        int d = 0;
        for (BelId s : sites) {
            const Loc l = ctx->getBelLocation(s);
            for (int k = 1; k <= 12 && d == 0; k++) {
                const bool room_left = free_bels(l.x - k, l.y, id_SLICE_FFX).size() >= 3 &&
                                       !free_bels(l.x - k, l.y, id_SLICE_LUTX).empty();
                const bool room_right = free_bels(l.x + k, l.y, id_SLICE_FFX).size() >= 3;
                const bool room_both_sides = room_left && room_right;
                if (room_both_sides)
                    d = k;
            }
            const bool found_logic_tiles = d != 0;
            if (found_logic_tiles) {
                near_site = s;
                break;
            }
        }
        const bool no_site_has_room = d == 0;
        if (no_site_has_room)
            return false;
        const Loc at = ctx->getBelLocation(near_site);
        // The other sites, farthest from it first
        std::vector<BelId> far;
        for (BelId s : sites) {
            const bool is_the_near_site = s == near_site;
            if (!is_the_near_site)
                far.push_back(s);
        }
        std::stable_sort(far.begin(), far.end(),
                         [&](BelId a, BelId b) { return from(a, at.x, at.y) > from(b, at.x, at.y); });

        lone = block_ram("lone", 2);
        pair = {block_ram("pair0", 3), block_ram("pair1", 3)};
        for (int i = 0; i < 13; i++)
            unread.push_back(block_ram("unread" + std::to_string(i), 0));
        std::vector<CellInfo *> left, right;
        for (CellInfo *ram : {lone, pair.at(0), pair.at(1)}) {
            const std::string n = ram->name.str(ctx);
            left.push_back(flip_flop(n + "_left", ram->getPort(ctx->id("DOADO0"))));
            right.push_back(flip_flop(n + "_right", ram->getPort(ctx->id("DOADO1"))));
        }
        // A LUT that reads both block RAMs of the pair makes them one group
        CellInfo *lut = ctx->createCell(ctx->id("pair_mux"), id_SLICE_LUTX);
        lut->addInput(id_A1);
        lut->addInput(id_A2);
        lut->addOutput(id_O6);
        lut->params[id_INIT] = Property(6, 4);
        lut->attrs[id_X_ORIG_TYPE] = std::string("LUT2");
        lut->connectPort(id_A1, pair.at(0)->getPort(ctx->id("DOADO2")));
        lut->connectPort(id_A2, pair.at(1)->getPort(ctx->id("DOADO2")));
        ctx->assignArchInfo();
        xil->assign_cell_tags();
        xil->cell_tags_set = true;

        const std::vector<BelId> left_ffs = free_bels(at.x - d, at.y, id_SLICE_FFX);
        const std::vector<BelId> right_ffs = free_bels(at.x + d, at.y, id_SLICE_FFX);
        for (size_t i = 0; i < left.size(); i++) {
            ctx->bindBel(left_ffs.at(i), left.at(i), STRENGTH_WEAK);
            ctx->bindBel(right_ffs.at(i), right.at(i), STRENGTH_WEAK);
        }
        ctx->bindBel(free_bels(at.x - d, at.y, id_SLICE_LUTX).front(), lut, STRENGTH_WEAK);
        ctx->bindBel(near_site, lone, STRENGTH_WEAK);
        ctx->bindBel(far.at(0), pair.at(0), STRENGTH_WEAK);
        ctx->bindBel(far.at(1), pair.at(1), STRENGTH_WEAK);
        for (size_t i = 0; i < unread.size(); i++)
            ctx->bindBel(far.at(2 + i), unread.at(i), STRENGTH_WEAK);
        for (CellInfo *ram : pair)
            start.push_back(ram->bel);
        for (CellInfo *ram : unread)
            start.push_back(ram->bel);
        return true;
    }

    bool in_near_tile(const CellInfo *ci) const
    {
        const Loc a = ctx->getBelLocation(ci->bel), b = ctx->getBelLocation(near_site);
        return a.x == b.x && a.y == b.y;
    }

    int tiles_from_near_site(BelId bel) const
    {
        const Loc a = ctx->getBelLocation(bel), b = ctx->getBelLocation(near_site);
        return std::abs(a.x - b.x) + std::abs(a.y - b.y);
    }

    ArchArgs chipArgs;
    Context *ctx;
    XilinxImpl *xil;
    BelId near_site;                // the lone block RAM's site: its readers' centroid
    CellInfo *lone = nullptr;       // read by two flip-flops either side of near_site
    std::vector<CellInfo *> pair;   // read by the same, through a LUT that makes them one group
    std::vector<CellInfo *> unread; // nothing reads them
    std::vector<BelId> start;       // where the pair, then the unread ones, started
};

TEST_F(XilinxBramPlaceTest, regrown_the_larger_group_takes_the_site_nearest_its_readers)
{
    ASSERT_TRUE(build_case());
    set_option("bram-place", "force");
    set_option("bram-place-nearer", "off");
    EXPECT_TRUE(xil->place_brams_by_group());
    EXPECT_FALSE(in_near_tile(lone));
    EXPECT_TRUE(in_near_tile(pair.at(0)) || in_near_tile(pair.at(1)));
}

TEST_F(XilinxBramPlaceTest, by_default_a_block_ram_moved_nearer_keeps_the_site_nearest_its_readers)
{
    ASSERT_TRUE(build_case());
    set_option("bram-place", "force");
    EXPECT_TRUE(xil->place_brams_by_group());
    EXPECT_EQ(lone->bel, near_site);
    for (size_t i = 0; i < pair.size(); i++) {
        EXPECT_FALSE(in_near_tile(pair.at(i))) << i;
        EXPECT_LT(tiles_from_near_site(pair.at(i)->bel), tiles_from_near_site(start.at(i))) << i;
    }
    for (size_t i = 0; i < unread.size(); i++)
        EXPECT_EQ(unread.at(i)->bel, start.at(pair.size() + i)) << i;
}

TEST_F(XilinxBramPlaceTest, an_unknown_nearer_value_is_an_error)
{
    ASSERT_TRUE(build_case());
    set_option("bram-place", "force");
    set_option("bram-place-nearer", "yes");
    EXPECT_THROW(xil->place_brams_by_group(), log_execution_error_exception);
}

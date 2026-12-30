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

#include <map>
#include <regex>
#include <sstream>
#include <string>
#include <vector>
#include "command.h"
#include "gtest/gtest.h"
#include "log.h"
#include "nextpnr.h"
#include "uarch/xilinx/pack.h"
#include "uarch/xilinx/xilinx.h"
#define HIMBAECHEL_CONSTIDS "uarch/xilinx/constids.inc"
#include "himbaechel_constids.h"

USING_NEXTPNR_NAMESPACE

// The device utilisation counts the bels of a bucket that are not hidden.
// An xc7a35t is the xc7a50t die: the same chipdb, fewer LUTs, flip-flops,
// block RAMs and DSPs.  The expected numbers are what Vivado 2026.1 reports
// as available for each part (report_utilization of an empty design).
class XilinxPartResourcesTest : public ::testing::Test
{
  protected:
    virtual void SetUp() { init_share_dirname(); }

    dict<IdString, int> counted(const std::string &device)
    {
        ArchArgs chipArgs;
        chipArgs.device = device;
        Context ctx(chipArgs);
        ctx.uarch->init(&ctx);
        ctx.late_init();
        dict<IdString, int> result;
        for (auto bel : ctx.getBels()) {
            if (!ctx.getBelHidden(bel))
                result[ctx.getBelBucketForBel(bel)]++;
        }
        return result;
    }
};

TEST_F(XilinxPartResourcesTest, xc7a50t_counts_its_luts_once)
{
    auto n = counted("xc7a50tcsg324-1");
    EXPECT_EQ(n[id_SLICE_LUTX], 32600);
    EXPECT_EQ(n[id_SLICE_FFX], 65200);
    EXPECT_EQ(n[id_CARRY4], 8150);
    EXPECT_EQ(n[id_DSP48E1], 120);
    EXPECT_EQ(n[id_RAMB36E1], 75);
    EXPECT_EQ(n[id_RAMB18E1], 150);
}

TEST_F(XilinxPartResourcesTest, xc7a35t_counts_what_it_offers)
{
    auto n = counted("xc7a35tcsg324-1");
    EXPECT_EQ(n[id_SLICE_LUTX], 20800);
    EXPECT_EQ(n[id_SLICE_FFX], 41600);
    EXPECT_EQ(n[id_DSP48E1], 90);
    EXPECT_EQ(n[id_RAMB36E1], 50);
    EXPECT_EQ(n[id_RAMB18E1], 100);
    // Vivado limits these four only: the slices (one CARRY4 each) are the die's
    EXPECT_EQ(n[id_CARRY4], 8150);
}

TEST_F(XilinxPartResourcesTest, csg324_counts_its_bonded_io)
{
    for (auto device : {"xc7a35tcsg324-1", "xc7a50tcsg324-1"}) {
        auto n = counted(device);
        EXPECT_EQ(n[id_IOB33_INBUF_EN], 210) << device;
        EXPECT_EQ(n[id_IOB33_OUTBUF], 210) << device;
        EXPECT_EQ(n[id_ILOGICE3_IFF], 210) << device;
        EXPECT_EQ(n[id_OLOGICE3_OUTFF], 210) << device;
        // User I/O only. The two XADC pads are bonded IPAD sites and are
        // not in this row.
        EXPECT_EQ(n[id_PAD], 210) << device;
        // every IDELAY counts, bonded or not, as in Vivado
        EXPECT_EQ(n[id_IDELAYE2], 250) << device;
    }
}

// The LUT limit of a part counts LUTs, and the packer puts two cells in one LUT.
// Each test is a design of exactly the 20800 LUTs of an xc7a35t, in more cells.
class XilinxLutLimitTest : public ::testing::Test
{
  protected:
    virtual void SetUp()
    {
        init_share_dirname();
        chipArgs.device = "xc7a35tcsg324-1";
        ctx = new Context(chipArgs);
        ctx->uarch->init(ctx);
        ctx->late_init();
        xil = static_cast<XilinxImpl *>(ctx->uarch.get());
    }

    virtual void TearDown() { delete ctx; }

    CellInfo *add_lut() { return ctx->createCell(ctx->idf("lut%d", lut_count++), id_SLICE_LUTX); }

    NetInfo *add_net() { return ctx->createNet(ctx->idf("net%d", net_count++)); }

    void expect_the_part_is_full()
    {
        EXPECT_NO_THROW(xil->check_part_limits());
        add_lut();
        EXPECT_THROW(xil->check_part_limits(), log_execution_error_exception);
    }

    ArchArgs chipArgs;
    Context *ctx;
    XilinxImpl *xil;
    int lut_count = 0, net_count = 0;
};

TEST_F(XilinxLutLimitTest, a_lut_on_its_own_is_one_lut)
{
    for (int i = 0; i < 20800; i++)
        add_lut();
    expect_the_part_is_full();
}

// A RAM32M is eight cells in the four LUTs of a slice.
TEST_F(XilinxLutLimitTest, a_ram32m_is_four_luts)
{
    for (int i = 0; i < 5200; i++)
        ctx->createCell(ctx->idf("ram%d", i), id_RAM32M);
    XC7Packer p(ctx, xil);
    p.pack_dram();
    ASSERT_EQ(ctx->cells.size(), 41600u);
    expect_the_part_is_full();
}

// A carry bit is the LUT of its S and the LUT of its DI, in one LUT.
TEST_F(XilinxLutLimitTest, a_carry_bit_is_one_lut)
{
    for (int i = 0; i < 5200; i++) {
        CellInfo *carry = ctx->createCell(ctx->idf("carry%d", i), id_CARRY4);
        for (auto port : {id_CI, id_CYINIT})
            carry->addInput(port);
        for (int z = 0; z < 4; z++) {
            for (IdString port : {ctx->idf("S[%d]", z), ctx->idf("DI[%d]", z)}) {
                carry->addInput(port);
                carry->connectPort(port, add_net());
            }
            carry->addOutput(ctx->idf("O[%d]", z));
            carry->connectPort(ctx->idf("O[%d]", z), add_net());
            carry->addOutput(ctx->idf("CO[%d]", z));
        }
    }
    XC7Packer p(ctx, xil);
    // Disable DI bypass so each carry bit creates both a 6LUT (S) and 5LUT (DI) feedthrough,
    // exercising the dual-LUT carry-bit count check.
    ctx->args.options.insert(
            std::make_pair(std::string("carry-di-bypass"), po::variable_value(boost::any(std::string("off")), false)));
    // pack_carries() ties open carry inputs to the ground net, which pack_constants() makes, as in a build
    p.pack_constants();
    p.pack_carries();
    p.pack_luts();
    // the carries, their LUTs and the two constant drivers
    ASSERT_EQ(ctx->cells.size(), 5200u + 41600u + 2u);
    expect_the_part_is_full();
}

// A LUT6_2 is the LUT of its O6 and the LUT of its O5, in one LUT.
TEST_F(XilinxLutLimitTest, a_lut6_2_is_one_lut)
{
    for (int i = 0; i < 20800; i++) {
        CellInfo *lut = ctx->createCell(ctx->idf("pair%d", i), id_LUT6_2);
        for (auto port : {id_O5, id_O6}) {
            lut->addOutput(port);
            lut->connectPort(port, add_net());
        }
    }
    XC7Packer p(ctx, xil);
    auto pairs = p.split_lut6_2();
    p.pack_luts();
    p.constrain_lut6_2_pairs(pairs);
    ASSERT_EQ(ctx->cells.size(), 41600u);
    expect_the_part_is_full();
}

// Once placed, two cells in one LUT are one LUT, whoever put them there.
TEST_F(XilinxLutLimitTest, two_cells_placed_in_a_lut_are_one_lut)
{
    for (int i = 0; i < 20799; i++)
        add_lut();
    BelId lut6, lut5;
    for (BelId bel : ctx->getBels()) {
        const bool first_lut6 = lut6 == BelId() && xil->is_logic_tile(bel) && ctx->getBelType(bel) == id_SLICE_LUTX;
        if (first_lut6)
            lut6 = bel;
    }
    ASSERT_NE(lut6, BelId());
    Loc loc = ctx->getBelLocation(lut6);
    lut6 = ctx->getBelByLocation(Loc(loc.x, loc.y, (loc.z & ~0xF) | BEL_6LUT));
    lut5 = ctx->getBelByLocation(Loc(loc.x, loc.y, (loc.z & ~0xF) | BEL_5LUT));
    ASSERT_NE(lut5, BelId());
    ctx->bindBel(lut6, add_lut(), STRENGTH_LOCKED);
    ctx->bindBel(lut5, add_lut(), STRENGTH_LOCKED);
    expect_the_part_is_full();
}

// The JSON report is what apio reads. Cells on a type whose bels are all
// hidden (the constant drivers) must not appear as used with nothing
// available. These two are created and not placed, so they count as their
// type. A placed cell counts on the bel it occupies. PAD is the user I/O,
// not the XADC pads.
TEST_F(XilinxPartResourcesTest, report_used_stays_within_available)
{
    ArchArgs chipArgs;
    chipArgs.device = "xc7a35tcsg324-1";
    Context ctx(chipArgs);
    ctx.uarch->init(&ctx);
    ctx.late_init();
    ctx.createCell(ctx.id("$PACKER_GND_DRV"), id_PSEUDO_GND);
    ctx.createCell(ctx.id("$PACKER_VCC_DRV"), id_PSEUDO_VCC);
    std::ostringstream out;
    ctx.writeJsonReport(out);
    const std::string text = out.str();
    const bool gnd_is_absent = text.find("\"PSEUDO_GND\"") == std::string::npos;
    const bool vcc_is_absent = text.find("\"PSEUDO_VCC\"") == std::string::npos;
    EXPECT_TRUE(gnd_is_absent);
    EXPECT_TRUE(vcc_is_absent);
    // The root object is a std::map, so "fmax" is written before "utilization".
    // Take the utilization object by its braces.
    const size_t util_at = text.find("\"utilization\"");
    ASSERT_NE(util_at, std::string::npos);
    const size_t brace = text.find('{', util_at);
    ASSERT_NE(brace, std::string::npos);
    int depth = 0;
    size_t util_end = std::string::npos;
    for (size_t i = brace; i < text.size(); ++i) {
        const bool opens = text[i] == '{';
        const bool closes = text[i] == '}';
        if (opens)
            depth++;
        if (closes)
            depth--;
        const bool closed_the_object = closes && depth == 0;
        if (closed_the_object) {
            util_end = i;
            break;
        }
    }
    ASSERT_NE(util_end, std::string::npos);
    const std::string util = text.substr(brace, util_end - brace + 1);
    const std::regex row("\"([A-Za-z0-9_]+)\": \\{\"available\": (-?[0-9]+), \"used\": (-?[0-9]+)\\}");
    auto begin = std::sregex_iterator(util.begin(), util.end(), row);
    auto end = std::sregex_iterator();
    int rows = 0;
    bool saw_lut = false;
    bool saw_ff = false;
    bool saw_pad = false;
    bool saw_iob = false;
    for (auto it = begin; it != end; ++it) {
        const std::string name = (*it)[1].str();
        const int available = std::stoi((*it)[2].str());
        const int used = std::stoi((*it)[3].str());
        EXPECT_GE(used, 0) << name;
        EXPECT_LE(used, available) << name;
        if (name == "SLICE_LUTX") {
            EXPECT_EQ(available, 20800);
            saw_lut = true;
        }
        if (name == "SLICE_FFX") {
            EXPECT_EQ(available, 41600);
            saw_ff = true;
        }
        if (name == "PAD") {
            EXPECT_EQ(available, 210);
            saw_pad = true;
        }
        if (name == "IOB33_INBUF_EN") {
            EXPECT_EQ(available, 210);
            saw_iob = true;
        }
        rows++;
    }
    EXPECT_GT(rows, 10);
    EXPECT_TRUE(saw_lut);
    EXPECT_TRUE(saw_ff);
    EXPECT_TRUE(saw_pad);
    EXPECT_TRUE(saw_iob);
}

// A placed cell counts on the bel it occupies. The packer turns an IDDR into an
// ILOGICE3_IFF cell and an ODDR into an OLOGICE3_OUTFF cell and binds each to
// its site's flip-flop bel; in a High Performance bank those bels are
// ILOGICE2_IFF and OLOGICE2_OUTFF. Counted by cell type, the report had them
// on the E3 rows and nothing used on the E2 rows.
TEST_F(XilinxPartResourcesTest, report_counts_a_placed_cell_on_its_bel)
{
    ArchArgs chipArgs;
    chipArgs.device = "xc7k325tffg676-1";
    Context ctx(chipArgs);
    ctx.uarch->init(&ctx);
    ctx.late_init();
    BelId iff_bel;
    BelId outff_bel;
    for (auto bel : ctx.getBels()) {
        const std::string bucket = ctx.getBelBucketName(ctx.getBelBucketForBel(bel)).str(&ctx);
        const bool first_hp_iff = bucket == "ILOGICE2_IFF" && iff_bel == BelId();
        if (first_hp_iff)
            iff_bel = bel;
        const bool first_hp_outff = bucket == "OLOGICE2_OUTFF" && outff_bel == BelId();
        if (first_hp_outff)
            outff_bel = bel;
    }
    ASSERT_NE(iff_bel, BelId());
    ASSERT_NE(outff_bel, BelId());
    ctx.bindBel(iff_bel, ctx.createCell(ctx.id("iddr"), id_ILOGICE3_IFF), STRENGTH_LOCKED);
    ctx.bindBel(outff_bel, ctx.createCell(ctx.id("oddr"), id_OLOGICE3_OUTFF), STRENGTH_LOCKED);
    std::ostringstream out;
    ctx.writeJsonReport(out);
    const std::string text = out.str();
    std::map<std::string, std::pair<int, int>> rows;
    const std::regex row("\"([A-Za-z0-9_]+)\": \\{\"available\": (-?[0-9]+), \"used\": (-?[0-9]+)\\}");
    for (auto it = std::sregex_iterator(text.begin(), text.end(), row); it != std::sregex_iterator(); ++it)
        rows[(*it)[1].str()] = std::make_pair(std::stoi((*it)[2].str()), std::stoi((*it)[3].str()));
    for (const auto &entry : rows)
        EXPECT_LE(entry.second.second, entry.second.first) << entry.first;
    ASSERT_EQ(rows.count("ILOGICE2_IFF"), 1u);
    ASSERT_EQ(rows.count("OLOGICE2_OUTFF"), 1u);
    EXPECT_EQ(rows.at("ILOGICE2_IFF").second, 1);
    EXPECT_EQ(rows.at("OLOGICE2_OUTFF").second, 1);
    const bool hr_iff_listed = rows.count("ILOGICE3_IFF") != 0;
    if (hr_iff_listed)
        EXPECT_EQ(rows.at("ILOGICE3_IFF").second, 0);
    const bool hr_outff_listed = rows.count("OLOGICE3_OUTFF") != 0;
    if (hr_outff_listed)
        EXPECT_EQ(rows.at("OLOGICE3_OUTFF").second, 0);
}

namespace {
std::map<std::string, std::pair<int, int>> utilization_rows(Context &ctx)
{
    std::ostringstream out;
    ctx.writeJsonReport(out);
    const std::string text = out.str();
    std::map<std::string, std::pair<int, int>> rows;
    const std::regex row("\"([A-Za-z0-9_]+)\": \\{\"available\": (-?[0-9]+), \"used\": (-?[0-9]+)\\}");
    for (auto it = std::sregex_iterator(text.begin(), text.end(), row); it != std::sregex_iterator(); ++it)
        rows[(*it)[1].str()] = std::make_pair(std::stoi((*it)[2].str()), std::stoi((*it)[3].str()));
    return rows;
}

std::string site_prefix_of(Context &ctx, BelId bel)
{
    XilinxImpl *xi = static_cast<XilinxImpl *>(ctx.uarch.get());
    SiteIndex site = xi->get_bel_site(bel);
    const auto *extra = xi->tile_extra_data(site.tile);
    const bool site_ok = extra != nullptr && site.site >= 0 && site.site < extra->sites.ssize();
    if (!site_ok)
        return std::string();
    return IdString(extra->sites[site.site].name_prefix).str(&ctx);
}
} // namespace

// PAD available is the user I/O: the IOB input buffers, HR and HP together.
// On Artix that drops the GTP and XADC pads. On Spartan-7 and Zynq it was
// already that count. Kintex GTX pads are IPAD and OPAD sites too.
TEST_F(XilinxPartResourcesTest, pad_available_is_the_user_io)
{
    const char *devices[] = {"xc7a35tcsg324-1", "xc7a35tcpg236-1", "xc7a100tfgg676-1",
                             "xc7s50csga324-1", "xc7z010clg400-1", "xc7k325tffg676-1"};
    for (const char *device : devices) {
        auto n = counted(device);
        const int user_io = n[id_IOB33_INBUF_EN] + n[id_IOB18_INBUF_DCIEN];
        EXPECT_EQ(n[id_PAD], user_io) << device;
        EXPECT_GT(user_io, 0) << device;
    }
    auto cpg236 = counted("xc7a35tcpg236-1");
    EXPECT_EQ(cpg236[id_PAD], 106);
    EXPECT_EQ(cpg236[id_IOB33_INBUF_EN], 106);
}

// The PAD row of the used count is the cells on PAD bels, hidden or not: the
// report counts a placed cell on the bucket of the bel it occupies. A cell
// on the PAD bel of an IPAD or OPAD site (a GTP pad or the XADC VP/VN pair on
// Artix-7) therefore counts as PAD used, while PAD available leaves that bel
// out. The bel itself stays placeable.
TEST_F(XilinxPartResourcesTest, a_used_gtp_or_xadc_pad_counts_in_pad_used)
{
    for (const char *device : {"xc7a35tcsg324-1", "xc7a35tcpg236-1"}) {
        ArchArgs chipArgs;
        chipArgs.device = device;
        Context ctx(chipArgs);
        ctx.uarch->init(&ctx);
        ctx.late_init();
        BelId special = BelId();
        BelId user = BelId();
        for (auto bel : ctx.getBels()) {
            const bool is_pad = ctx.getBelType(bel) == id_PAD;
            if (!is_pad)
                continue;
            const std::string prefix = site_prefix_of(ctx, bel);
            const bool first_special = (prefix == "IPAD" || prefix == "OPAD") && special == BelId();
            if (first_special)
                special = bel;
            const bool first_user = prefix == "IOB" && !ctx.getBelHidden(bel) && user == BelId();
            if (first_user)
                user = bel;
        }
        ASSERT_NE(special, BelId()) << device;
        ASSERT_NE(user, BelId()) << device;
        EXPECT_TRUE(ctx.getBelHidden(special)) << device;
        EXPECT_FALSE(ctx.getBelHidden(user)) << device;
        auto before = utilization_rows(ctx);
        ASSERT_EQ(before.count("PAD"), 1u) << device;
        EXPECT_EQ(before.at("PAD").second, 0) << device;
        ctx.bindBel(special, ctx.createCell(ctx.id("special_pad"), id_PAD), STRENGTH_LOCKED);
        auto rows = utilization_rows(ctx);
        // The available count does not move, the used count does.
        EXPECT_EQ(rows.at("PAD").first, before.at("PAD").first) << device;
        EXPECT_EQ(rows.at("PAD").second, 1) << device;
        ctx.bindBel(user, ctx.createCell(ctx.id("user_pad"), id_PAD), STRENGTH_LOCKED);
        rows = utilization_rows(ctx);
        EXPECT_EQ(rows.at("PAD").second, 2) << device;
    }
}

// SLICE_LUTX available counts each LUT once (its LUT6 bel), so used counts the
// LUTs that hold a cell: a LUT6 and a LUT5 that share one LUT are one LUT used.
// Counted by cell, the pair was two, and a design whose LUTs all fit could
// report more LUTs used than the part has.
class XilinxLutUtilisationTest : public ::testing::Test
{
  protected:
    virtual void SetUp()
    {
        init_share_dirname();
        chipArgs.device = "xc7a35tcsg324-1";
        ctx = new Context(chipArgs);
        ctx->uarch->init(ctx);
        ctx->late_init();
        xil = static_cast<XilinxImpl *>(ctx->uarch.get());
        for (int i = 0; i < 6; i++)
            nets.push_back(ctx->createNet(ctx->idf("n%d", i)));
    }

    virtual void TearDown() { delete ctx; }

    // A packed LUT reading the first `inputs` nets on A1..
    CellInfo *lut(const char *name, int inputs)
    {
        CellInfo *ci = ctx->createCell(ctx->id(name), id_SLICE_LUTX);
        const IdString pins[] = {id_A1, id_A2, id_A3, id_A4, id_A5, id_A6};
        for (int i = 0; i < inputs; i++) {
            ci->addInput(pins[i]);
            ci->connectPort(pins[i], nets.at(i));
        }
        ci->addOutput(id_O6);
        ci->connectPort(id_O6, ctx->createNet(ctx->idf("%s_o", name)));
        return ci;
    }

    // The bel of the given name in the first logic tile
    BelId logic_bel(const char *name)
    {
        IdString want = ctx->id(name);
        for (BelId bel : ctx->getBels())
            if (xil->is_logic_tile(bel) && ctx->getBelName(bel)[1] == want)
                return bel;
        return BelId();
    }

    void tag_cells()
    {
        ctx->assignArchInfo();
        xil->assign_cell_tags();
        xil->cell_tags_set = true;
    }

    ArchArgs chipArgs;
    Context *ctx;
    XilinxImpl *xil;
    std::vector<NetInfo *> nets;
};

// The WE of a slice is one for its LUT RAMs and shift registers. A cell with its CE or WE open obeys the one of the
// cell it shares the slice with, so the placer keeps them apart, whichever of the two comes first.
TEST_F(XilinxLutUtilisationTest, a_shift_register_with_its_ce_open_does_not_share_a_slice_with_one_that_has_it)
{
    NetInfo *clk = ctx->createNet(ctx->id("clk")), *ce = ctx->createNet(ctx->id("ce"));
    auto srl = [&](const char *name, NetInfo *we) {
        CellInfo *ci = lut(name, 4);
        ci->attrs[id_X_LUT_AS_SRL] = std::string("1");
        for (IdString port : {id_CLK, id_WE})
            ci->addInput(port);
        ci->connectPort(id_CLK, clk);
        const bool we_is_connected = we != nullptr;
        if (we_is_connected)
            ci->connectPort(id_WE, we);
        return ci;
    };
    CellInfo *open = srl("open", nullptr), *open2 = srl("open2", nullptr), *with_ce = srl("with_ce", ce);
    tag_cells();
    // A slice with shift registers: X0Y0 of a CLBLM
    BelId a6, b6;
    for (BelId bel : ctx->getBels()) {
        const bool is_lower_half = xil->is_logic_tile(bel) && xil->tile_name(bel.tile).find("CLBLM") == 0;
        if (!is_lower_half)
            continue;
        const std::string name = ctx->getBelName(bel)[1].str(ctx);
        const bool is_a6 = name == "SLICE_X0Y0.A6LUT", is_b6 = name == "SLICE_X0Y0.B6LUT";
        const bool is_first_tile = a6 == BelId() || bel.tile == a6.tile;
        if (is_a6 && is_first_tile)
            a6 = bel;
        if (is_b6 && is_first_tile)
            b6 = bel;
    }
    ASSERT_NE(a6, BelId());
    ASSERT_NE(b6, BelId());
    ASSERT_EQ(a6.tile, b6.tile);
    auto fits = [&](CellInfo *in_a, CellInfo *in_b) {
        ctx->bindBel(a6, in_a, STRENGTH_LOCKED);
        ctx->bindBel(b6, in_b, STRENGTH_LOCKED);
        const bool valid = ctx->isBelLocationValid(a6);
        ctx->unbindBel(a6);
        ctx->unbindBel(b6);
        return valid;
    };
    EXPECT_FALSE(fits(open, with_ce));
    EXPECT_FALSE(fits(with_ce, open));
    EXPECT_TRUE(fits(open, open2));
}

TEST_F(XilinxLutUtilisationTest, a_lut6_and_a_lut5_in_one_lut_count_once)
{
    CellInfo *six = lut("six", 5);
    CellInfo *five = lut("five", 5);
    tag_cells();
    BelId a6 = logic_bel("SLICE_X0Y0.A6LUT");
    BelId a5 = logic_bel("SLICE_X0Y0.A5LUT");
    ASSERT_NE(a6, BelId());
    ASSERT_NE(a5, BelId());
    ctx->bindBel(a6, six, STRENGTH_LOCKED);
    ctx->bindBel(a5, five, STRENGTH_LOCKED);
    // The placer accepts the pair: five shared inputs, one output each.
    EXPECT_TRUE(ctx->isBelLocationValid(a6));
    auto rows = utilization_rows(*ctx);
    ASSERT_EQ(rows.count("SLICE_LUTX"), 1u);
    EXPECT_EQ(rows.at("SLICE_LUTX").first, 20800);
    EXPECT_EQ(rows.at("SLICE_LUTX").second, 1);
}

TEST_F(XilinxLutUtilisationTest, a_lut6_with_six_inputs_and_a_lut5_take_two_luts)
{
    CellInfo *six = lut("six", 6);
    CellInfo *five = lut("five", 5);
    tag_cells();
    BelId a6 = logic_bel("SLICE_X0Y0.A6LUT");
    BelId a5 = logic_bel("SLICE_X0Y0.A5LUT");
    BelId b5 = logic_bel("SLICE_X0Y0.B5LUT");
    ASSERT_NE(a6, BelId());
    ASSERT_NE(a5, BelId());
    ASSERT_NE(b5, BelId());
    ctx->bindBel(a6, six, STRENGTH_LOCKED);
    ctx->bindBel(a5, five, STRENGTH_LOCKED);
    // A LUT6 that reads six inputs leaves no room for a LUT5 in its LUT.
    EXPECT_FALSE(ctx->isBelLocationValid(a6));
    ctx->unbindBel(a5);
    ctx->bindBel(b5, five, STRENGTH_LOCKED);
    EXPECT_TRUE(ctx->isBelLocationValid(a6));
    // A LUT5 alone in a LUT uses that LUT.
    auto rows = utilization_rows(*ctx);
    ASSERT_EQ(rows.count("SLICE_LUTX"), 1u);
    EXPECT_EQ(rows.at("SLICE_LUTX").second, 2);
}

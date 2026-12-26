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
#include <memory>
#include <sstream>
#include <string>
#include <vector>
#include "command.h"
#include "gtest/gtest.h"
#include "nextpnr.h"
#include "uarch/xilinx/extra_data.h"
#include "uarch/xilinx/xilinx.h"
#define HIMBAECHEL_CONSTIDS "uarch/xilinx/constids.inc"
#include "himbaechel_constids.h"

USING_NEXTPNR_NAMESPACE

// The FASM writer on a routed, unplaced fragment: nets bound through the
// chipdb by hand, no cells, the output read back as text.
class XilinxFasmTest : public ::testing::Test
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

    unsigned pip_type(PipId pip) const { return chip_pip_info(ctx->chip_info, pip).flags; }

    const XlnxPipExtraDataPOD &pip_extra(PipId pip) const
    {
        return *reinterpret_cast<const XlnxPipExtraDataPOD *>(chip_pip_info(ctx->chip_info, pip).extra_data.get());
    }

    // The first tile of the given type, by the chipdb's own tile order.
    int find_tile(const std::string &type_prefix) const
    {
        const int ntiles = ctx->chip_info->width * ctx->chip_info->height;
        for (int tile = 0; tile < ntiles; tile++) {
            const std::string type = IdString(chip_tile_info(ctx->chip_info, tile).type_name).str(ctx);
            if (type.rfind(type_prefix, 0) == 0)
                return tile;
        }
        return -1;
    }

    std::string write_fasm() const
    {
        std::stringstream out;
        xil->write_fasm(out);
        return out.str();
    }

    ArchArgs chipArgs;
    Context *ctx;
    XilinxImpl *xil;
};

TEST_F(XilinxFasmTest, route_through_in_a_tile_with_no_cells_writes_its_outmux)
{
    // A LUT route-through that leaves its slice through the [A-D]MUX output
    // (BMUX <- B6LUT_O6 through BOUTMUX) in a tile holding no cell at all.
    // write_luts_config wrote the route-through's INIT for every tile but the
    // OUTMUX feature only for tiles with cells, so this net was open on the
    // board: the LUT carried the signal and nothing selected it at the exit.
    // The blinky never places a route-through in an empty slice, so the FASM
    // is checked on a fragment bound by hand.
    const int tile = find_tile("CLBLL_L");
    ASSERT_GE(tile, 0);
    const int x = tile % ctx->chip_info->width, y = tile / ctx->chip_info->width;

    // Position B of half 0 (SLICEL_X0): its 6LUT and the O6 site wire.
    const int half = 0, pos = 1;
    BelId lut6 = ctx->getBelByLocation(Loc(x, y, (half << 6) | (pos << 4) | BEL_6LUT));
    ASSERT_NE(lut6, BelId());
    WireId o6 = ctx->getBelPinWire(lut6, id_O6);
    ASSERT_NE(o6, WireId());

    // The route-through pip on B's inputs.  On main's chipdb it ends at the
    // site's output tile wire (CLBLL_LL_B); with #175's generator a route-through
    // ends at the B6LUT_O6 site wire instead and leaves through BOUTMUX, which is
    // the route this fix was found on.  Take the O6 form when the chipdb has it,
    // else the direct one: the writer's job is the same, write what is bound.
    WireId b1_tile_wire;
    for (PipId entry : ctx->getPipsUphill(ctx->getBelPinWire(lut6, id_A1))) {
        if (pip_type(entry) == PIP_LUT_PERMUTATION || pip_type(entry) == PIP_SITE_ENTRY) {
            b1_tile_wire = ctx->getPipSrcWire(entry);
            break;
        }
    }
    ASSERT_NE(b1_tile_wire, WireId());
    PipId route_through;
    for (PipId pip : ctx->getPipsDownhill(b1_tile_wire)) {
        if (pip_type(pip) != PIP_LUT_ROUTETHRU)
            continue;
        const bool ends_at_o6 = ctx->getPipDstWire(pip) == o6;
        if (ends_at_o6 || route_through == PipId())
            route_through = pip;
    }
    ASSERT_NE(route_through, PipId());

    // Out of the site: BOUTMUX's O6 leg onto BMUX, then the site exit pip.
    PipId outmux;
    for (PipId pip : ctx->getPipsDownhill(o6)) {
        if (IdString(pip_extra(pip).bel_name).str(ctx) == "BOUTMUX") {
            outmux = pip;
            break;
        }
    }
    ASSERT_NE(outmux, PipId());
    ASSERT_EQ(IdString(pip_extra(outmux).pip_config).str(ctx), "O6");
    PipId site_exit;
    for (PipId pip : ctx->getPipsDownhill(ctx->getPipDstWire(outmux))) {
        if (pip_type(pip) == PIP_SITE_EXIT) {
            site_exit = pip;
            break;
        }
    }
    ASSERT_NE(site_exit, PipId());

    NetInfo *net = ctx->createNet(ctx->id("through_an_empty_slice"));
    ctx->bindWire(b1_tile_wire, net, STRENGTH_STRONG);
    ctx->bindPip(route_through, net, STRENGTH_STRONG);
    const bool direct_form = ctx->getPipDstWire(route_through) != o6;
    if (direct_form)
        ctx->bindWire(o6, net, STRENGTH_STRONG); // what the LUT carries to the OUTMUX, on this chipdb not a pip
    ctx->bindPip(outmux, net, STRENGTH_STRONG);
    ctx->bindPip(site_exit, net, STRENGTH_STRONG);

    // The condition under test: no cell was ever placed in this tile.
    ASSERT_EQ(xil->tile_status.at(tile).lts, nullptr);

    const std::string fasm = write_fasm();
    const std::string prefix = xil->tile_name(tile) + ".SLICEL_X0.";
    EXPECT_NE(fasm.find(prefix + "BLUT.INIT[63:0]"), std::string::npos) << fasm;
    EXPECT_NE(fasm.find(prefix + "BOUTMUX.O6"), std::string::npos) << fasm;
}

// A global clock enabled every rebuffer of the clock column. Vivado enables the ones between its BUFG and the clock
// rows that tap it.
TEST_F(XilinxFasmTest, a_global_clock_enables_only_the_rebuffers_on_its_way)
{
    CellInfo *bufg = ctx->createCell(ctx->id("bufg"), id_BUFGCTRL);
    for (BelId bel : ctx->getBels()) {
        const bool is_bufg = ctx->getBelType(bel) == id_BUFGCTRL;
        if (is_bufg) {
            ctx->bindBel(bel, bufg, STRENGTH_LOCKED);
            break;
        }
    }
    ASSERT_NE(bufg->bel, BelId());
    bufg->addOutput(id_O);
    NetInfo *net = ctx->createNet(ctx->id("gclk"));
    bufg->connectPort(id_O, net);

    // Route the BUFG, by hand, to the nearest wire of a clock row that taps a lane.
    const WireId source = ctx->getBelPinWire(bufg->bel, id_O);
    dict<WireId, PipId> came_from;
    std::vector<WireId> queue{source};
    came_from[source] = PipId();
    WireId target;
    for (size_t head = 0; head < queue.size() && target == WireId(); head++) {
        for (PipId pip : ctx->getPipsDownhill(queue.at(head))) {
            const WireId dst = ctx->getPipDstWire(pip);
            const bool skip_pip = came_from.count(dst) || !ctx->checkPipAvail(pip);
            if (skip_pip)
                continue;
            came_from[dst] = pip;
            queue.push_back(dst);
            const bool is_row_tap = ctx->get_tile_type(pip.tile).str(ctx).rfind("CLK_HROW", 0) == 0;
            if (is_row_tap) {
                target = dst;
                break;
            }
        }
    }
    ASSERT_NE(target, WireId());
    for (WireId w = target; w != source; w = ctx->getPipSrcWire(came_from.at(w)))
        ctx->bindPip(came_from.at(w), net, STRENGTH_STRONG);
    ctx->bindWire(source, net, STRENGTH_STRONG);

    int rebuffers = 0;
    for (int tile = 0; tile < ctx->chip_info->tile_insts.ssize(); tile++)
        rebuffers += ctx->get_tile_type(tile) == ctx->id("CLK_BUFG_REBUF");
    const std::string fasm = write_fasm();
    int enables = 0;
    std::stringstream lines(fasm);
    for (std::string line; std::getline(lines, line);)
        enables += line.rfind("CLK_BUFG_REBUF_", 0) == 0 && line.find("_ENABLE_") != std::string::npos;
    EXPECT_GT(enables, 0) << fasm;
    EXPECT_LT(enables, 2 * rebuffers) << fasm;
}

// An output on a right-hand HP bank of a Kintex-7, with the slew the XDC leaves unset: SLOW
class XilinxFasmHpSlewTest : public XilinxFasmTest
{
  protected:
    void SetUp() override
    {
        init_share_dirname();
        chipArgs.device = "xc7k160tffg676-2";
        ctx = new Context(chipArgs);
        ctx->uarch->init(ctx);
        ctx->late_init();
        xil = reinterpret_cast<XilinxImpl *>(ctx->uarch.get());
    }

    void add_output(const std::string &pin, const std::string &iostandard)
    {
        BelId pad_bel = ctx->get_package_pin_bel(ctx->id(pin));
        ASSERT_NE(pad_bel, BelId()) << pin;
        NetInfo *net = ctx->createNet(ctx->id(pin + "_pad"));
        CellInfo *obuf = ctx->createCell(ctx->id(pin + "_obuf"), id_IOB18_OUTBUF_DCIEN);
        obuf->addOutput(id_OUT);
        obuf->connectPort(id_OUT, net);
        ctx->bindBel(xil->get_site_bel(xil->get_bel_site(pad_bel), ctx->id("IOB18.OUTBUF_DCIEN")), obuf,
                     STRENGTH_LOCKED);
        CellInfo *pad = ctx->createCell(ctx->id(pin), id_PAD);
        pad->addInout(id_PAD);
        pad->connectPort(id_PAD, net);
        pad->attrs[id_IOSTANDARD] = Property(iostandard);
        ctx->bindBel(pad_bel, pad, STRENGTH_LOCKED);
    }

    // The slow slew rows the FASM writes, without their tile
    std::string slow_rows() const
    {
        std::stringstream lines(write_fasm());
        std::string line, rows;
        while (std::getline(lines, line)) {
            const size_t iob = line.find(".IOB_Y");
            const bool is_slow_row = iob != std::string::npos && line.find("SLEW.SLOW") != std::string::npos;
            if (is_slow_row)
                rows += line.substr(iob + 1) + "\n";
        }
        return rows;
    }
};

// SSTL135 was written as SSTL135.SLEW.SLOW, which no database has, and fasm2frames stopped.
TEST_F(XilinxFasmHpSlewTest, sstl135_slow)
{
    add_output("Y13", "SSTL135");
    EXPECT_EQ(slow_rows(), "IOB_Y0.SSTL12_SSTL135.SLEW.SLOW\n");
}

// SSTL12 was written with the slow slew of LVCMOS, which is other bits.
TEST_F(XilinxFasmHpSlewTest, sstl12_slow)
{
    add_output("Y12", "SSTL12");
    EXPECT_EQ(slow_rows(), "IOB_Y1.SSTL12_SSTL135.SLEW.SLOW\n");
}

// U9 is IO_0_VRN_33, in a SING tile: it got no slow slew at all.
TEST_F(XilinxFasmHpSlewTest, sstl_slow_on_a_sing_pad)
{
    add_output("U9", "SSTL15");
    EXPECT_EQ(slow_rows(), "IOB_Y1.SSTL15.SLEW.SLOW\n");
}

// LVCMOS keeps its own.
TEST_F(XilinxFasmHpSlewTest, lvcmos18_slow)
{
    add_output("Y13", "LVCMOS18");
    EXPECT_EQ(slow_rows(), "IOB_Y0.LVCMOS12_LVCMOS15_LVCMOS18.SLEW.SLOW\n");
}

TEST_F(XilinxFasmTest, a_tile_with_nothing_bound_writes_no_outmux)
{
    // The other side of the fix: an idle tile must not gain OUTMUX features
    // just because the writer now looks at tiles without cells.
    const int tile = find_tile("CLBLL_L");
    ASSERT_GE(tile, 0);
    const std::string fasm = write_fasm();
    EXPECT_EQ(fasm.find(xil->tile_name(tile) + ".SLICEL_X0."), std::string::npos) << fasm;
}

// A delayed input on its way to the fabric doesn't pass the D inverter of its ILOGIC, and an IDDR in the same site may
// have asked for it: the route must not write ZINV_D, which turns it off.
TEST_F(XilinxFasmTest, the_delayed_route_to_the_fabric_leaves_the_d_inverter_alone)
{
    dict<PseudoPipKey, std::vector<std::string>> pp_config;
    xlnx_build_pseudo_pip_config(ctx, pp_config);
    for (std::string tile : {"LIOI3", "RIOI3", "RIOI"}) {
        PseudoPipKey key{ctx->id(tile), ctx->id("IOI_ILOGIC0_O"), ctx->id(tile.substr(0, 4) + "_ILOGIC0_DDLY")};
        ASSERT_EQ(pp_config.count(key), 1) << tile;
        EXPECT_EQ(pp_config.at(key), std::vector<std::string>{"ILOGIC_Y0.IDELMUXE3.P0"}) << tile;
    }
}

// A route-through that is in neither the writer's table nor the database is written as a plain pip line, and
// fasm2frames refuses a line it does not have: the IDELAY's IDATAIN to DATAOUT, on the way from a pad to its ILOGIC. The
// router must not be offered it. The route-through of the ILOGIC next to it, which the table knows, stays.
TEST_F(XilinxFasmTest, a_route_through_nobody_can_write_is_not_offered_to_the_router)
{
    int tile = -1;
    const int ntiles = ctx->chip_info->width * ctx->chip_info->height;
    for (int t = 0; t < ntiles && tile < 0; t++) {
        const bool is_lioi3 = IdString(chip_tile_info(ctx->chip_info, t).type_name).str(ctx) == "LIOI3";
        if (is_lioi3)
            tile = t;
    }
    ASSERT_GE(tile, 0);
    const auto &tile_data = chip_tile_info(ctx->chip_info, tile);
    auto pip_between = [&](const std::string &src, const std::string &dst) {
        for (int i = 0; i < tile_data.pips.ssize(); i++) {
            const auto &pip_data = tile_data.pips[i];
            const bool is_the_pip = IdString(tile_data.wires[pip_data.src_wire].name).str(ctx) == src &&
                                    IdString(tile_data.wires[pip_data.dst_wire].name).str(ctx) == dst;
            if (is_the_pip)
                return PipId(tile, i);
        }
        return PipId();
    };
    const PipId through_idelay = pip_between("LIOI_IDELAY0_IDATAIN", "LIOI_IDELAY0_DATAOUT");
    const PipId through_ilogic = pip_between("LIOI_ILOGIC0_D", "IOI_ILOGIC0_O");
    ASSERT_NE(through_idelay, PipId());
    ASSERT_NE(through_ilogic, PipId());
    EXPECT_FALSE(ctx->checkPipAvail(through_idelay));
    EXPECT_TRUE(ctx->checkPipAvail(through_ilogic));
}

// An LVCMOS18 output at its default 12 mA on each side of a Virtex-7. The database of the right-hand banks has no
// I12_I8 row, and fasm2frames refuses a line it does not have.
class XilinxFasmVirtex7Test : public XilinxFasmTest
{
  protected:
    void SetUp() override
    {
        init_share_dirname();
        chipArgs.device = "xc7vx485tffg1761-2";
        ctx = new Context(chipArgs);
        ctx->uarch->init(ctx);
        ctx->late_init();
        xil = reinterpret_cast<XilinxImpl *>(ctx->uarch.get());
    }

    void add_output(const std::string &pin)
    {
        BelId pad_bel = ctx->get_package_pin_bel(ctx->id(pin));
        ASSERT_NE(pad_bel, BelId()) << pin;
        NetInfo *net = ctx->createNet(ctx->id(pin + "_pad"));
        CellInfo *obuf = ctx->createCell(ctx->id(pin + "_obuf"), id_IOB18_OUTBUF_DCIEN);
        obuf->addOutput(id_O);
        obuf->connectPort(id_O, net);
        ctx->bindBel(xil->get_site_bel(xil->get_bel_site(pad_bel), ctx->id("IOB18.OUTBUF_DCIEN")), obuf,
                     STRENGTH_LOCKED);
        CellInfo *pad = ctx->createCell(ctx->id(pin), id_PAD);
        pad->addInout(id_PAD);
        pad->connectPort(id_PAD, net);
        pad->attrs[id_IOSTANDARD] = std::string("LVCMOS18");
        ctx->bindBel(pad_bel, pad, STRENGTH_LOCKED);
    }
};

// An LVCMOS18 input routed up to the D wire of its ILOGIC, and an IDDR there if asked.
class XilinxFasmVirtex7InputTest : public XilinxFasmVirtex7Test
{
  protected:
    void add_input(const std::string &pin, bool with_iddr = false, bool d_inverted = false)
    {
        BelId pad_bel = ctx->get_package_pin_bel(ctx->id(pin));
        ASSERT_NE(pad_bel, BelId()) << pin;
        NetInfo *pad_net = ctx->createNet(ctx->id(pin + "_pad"));
        NetInfo *net = ctx->createNet(ctx->id(pin + "_in"));
        CellInfo *ibuf = ctx->createCell(ctx->id(pin + "_ibuf"), id_IOB18_INBUF_DCIEN);
        ibuf->addInput(id_PAD);
        ibuf->connectPort(id_PAD, pad_net);
        ibuf->addOutput(id_OUT);
        ibuf->connectPort(id_OUT, net);
        BelId ibuf_bel = xil->get_site_bel(xil->get_bel_site(pad_bel), ctx->id("IOB18.INBUF_DCIEN"));
        ctx->bindBel(ibuf_bel, ibuf, STRENGTH_LOCKED);
        CellInfo *pad = ctx->createCell(ctx->id(pin), id_PAD);
        pad->addInout(id_PAD);
        pad->connectPort(id_PAD, pad_net);
        pad->attrs[id_IOSTANDARD] = std::string("LVCMOS18");
        ctx->bindBel(pad_bel, pad, STRENGTH_LOCKED);

        // Breadth first from the buffer to the ILOGIC's D wire, then on to its IFF
        WireId source = ctx->getBelPinWire(ibuf_bel, id_OUT), d_wire;
        BelId iff_bel;
        dict<WireId, PipId> reached_by;
        std::vector<WireId> queue{source};
        for (size_t i = 0; i < queue.size() && i < 2000 && iff_bel == BelId(); i++) {
            WireId wire = queue.at(i);
            for (PipId pip : ctx->getPipsDownhill(wire)) {
                WireId dst = ctx->getPipDstWire(pip);
                const bool seen = dst == source || reached_by.count(dst) != 0;
                if (seen)
                    continue;
                reached_by[dst] = pip;
                queue.push_back(dst);
                const std::string name = IdString(chip_wire_info(ctx->chip_info, dst).name).str(ctx);
                const bool is_d_wire = d_wire == WireId() && name.find("IOI_ILOGIC") != std::string::npos &&
                                       name.rfind("_D") == name.size() - 2;
                if (is_d_wire)
                    d_wire = dst;
                for (BelPin bp : ctx->getWireBelPins(dst)) {
                    const bool is_iff_d =
                            bp.pin == id_D && ctx->getBelType(bp.bel).str(ctx).find("_IFF") != std::string::npos;
                    if (is_iff_d)
                        iff_bel = bp.bel;
                }
            }
        }
        ASSERT_NE(d_wire, WireId()) << pin;
        ctx->bindWire(source, net, STRENGTH_LOCKED);
        std::vector<PipId> route;
        for (WireId wire = d_wire; wire != source; wire = ctx->getPipSrcWire(route.back()))
            route.push_back(reached_by.at(wire));
        for (auto it = route.rbegin(); it != route.rend(); ++it)
            ctx->bindPip(*it, net, STRENGTH_LOCKED);

        if (with_iddr) {
            ASSERT_NE(iff_bel, BelId()) << pin;
            CellInfo *iddr = ctx->createCell(ctx->id(pin + "_iddr"), id_ILOGICE3_IFF);
            iddr->addInput(id_D);
            iddr->connectPort(id_D, net);
            iddr->params[id_IS_D_INVERTED] = Property(d_inverted ? 1 : 0, 1);
            ctx->bindBel(iff_bel, iddr, STRENGTH_LOCKED);
        }
    }

    bool has_line(const std::string &fasm, const std::string &line) const
    {
        return ("\n" + fasm).find("\n" + line + "\n") != std::string::npos;
    }
};

// An input with no register got ZINV_D in the LIOI tiles only, so the fabric read the ones of the right-hand banks
// inverted. F30 and F31 are the two halves of a right-hand tile, F21 and F24 the IO_0 and IO_25 of its bank; AH35 and
// AG32 the IO_0 and IO_25 of a left-hand one.
TEST_F(XilinxFasmVirtex7InputTest, an_input_anywhere_is_not_inverted)
{
    for (const char *pin : {"F30", "F31", "F21", "F24", "AH35", "AG32"})
        add_input(pin);
    const std::string fasm = write_fasm();
    for (const char *line : {"RIOI_X311Y210.ILOGIC_Y0.ZINV_D", "RIOI_X311Y210.ILOGIC_Y1.ZINV_D",
                             "RIOI_SING_X311Y259.ILOGIC_Y1.ZINV_D", "RIOI_SING_X311Y209.ILOGIC_Y0.ZINV_D",
                             "LIOI_SING_X82Y103.ILOGIC_Y1.ZINV_D", "LIOI_SING_X82Y53.ILOGIC_Y0.ZINV_D"})
        EXPECT_TRUE(has_line(fasm, line)) << line << "\n" << fasm;
}

// ZINV_D turns the D inverter of an ILOGIC off. A left-hand IDDR got it whatever its IS_D_INVERTED said, and on IOB_Y0
// twice: IBUF_HP_BANK_GLUE is the same bit. AH28 and AF29 are the P pins of two LIOB18 tiles, AL30 the N pin of
// a third.
TEST_F(XilinxFasmVirtex7InputTest, an_iddr_gets_the_d_inversion_it_asks_for)
{
    add_input("AH28", true, true);
    add_input("AF29", true, false);
    add_input("AL30", true, true);
    const std::string fasm = write_fasm();
    for (const char *line : {"LIOI_X82Y54.ILOGIC_Y0.ZINV_D", "LIOB18_X81Y54.IOB_Y0.IBUF_HP_BANK_GLUE",
                             "LIOI_TBYTETERM_X82Y66.ILOGIC_Y1.ZINV_D"})
        EXPECT_FALSE(has_line(fasm, line)) << line << "\n" << fasm;
    for (const char *line : {"LIOI_TBYTESRC_X82Y60.ILOGIC_Y0.ZINV_D", "LIOB18_X81Y60.IOB_Y0.IBUF_HP_BANK_GLUE"})
        EXPECT_TRUE(has_line(fasm, line)) << line << "\n" << fasm;
}

TEST_F(XilinxFasmVirtex7Test, lvcmos18_at_12_ma_writes_only_rows_its_bank_has)
{
    add_output("BA22");
    add_output("AN30");
    const std::string fasm = write_fasm();
    for (const char *feature : {"RIOB18_X312Y8.IOB_Y0.LVCMOS15_LVCMOS18.DRIVE.I12_I16_I2_I4_I6_I8",
                                "LIOB18_X81Y8.IOB_Y0.LVCMOS15_LVCMOS18.DRIVE.I12_I16_I2_I4_I6_I8",
                                "LIOB18_X81Y8.IOB_Y0.LVCMOS18.DRIVE.I12_I8"})
        EXPECT_NE(fasm.find(std::string(feature) + "\n"), std::string::npos) << feature << "\n" << fasm;
    EXPECT_EQ(fasm.find("RIOB18_X312Y8.IOB_Y0.LVCMOS18.DRIVE.I12_I8"), std::string::npos) << fasm;
}

// A DSP48E1 on the first DSP bel of the device
static CellInfo *add_dsp(Context *ctx)
{
    CellInfo *dsp = ctx->createCell(ctx->id("dsp"), id_DSP48E1_DSP48E1);
    for (BelId bel : ctx->getBels()) {
        const bool is_dsp = ctx->getBelType(bel) == id_DSP48E1_DSP48E1;
        if (is_dsp) {
            ctx->bindBel(bel, dsp, STRENGTH_LOCKED);
            break;
        }
    }
    NPNR_ASSERT(dsp->bel != BelId());
    return dsp;
}

// The AREG_<n> and BREG_<n> features of the FASM, in the order it has them
static std::vector<std::string> written_input_registers(const std::string &fasm)
{
    std::vector<std::string> features;
    std::stringstream lines(fasm);
    for (std::string line; std::getline(lines, line);) {
        const std::string feature = line.substr(line.rfind('.') + 1);
        const bool is_input_register = feature.rfind("AREG_", 0) == 0 || feature.rfind("BREG_", 0) == 0;
        if (is_input_register)
            features.push_back(feature);
    }
    return features;
}

// One register on A or B, the default, wrote no feature at all. Vivado sets a bit for it.
TEST_F(XilinxFasmTest, a_dsp_with_one_input_register_writes_areg_1_and_breg_1)
{
    CellInfo *dsp = add_dsp(ctx);
    EXPECT_EQ(written_input_registers(write_fasm()), (std::vector<std::string>{"AREG_1", "BREG_1"}));
    for (int n : {0, 1, 2}) {
        dsp->params[ctx->id("AREG")] = Property(n, 32);
        dsp->params[ctx->id("BREG")] = Property(2 - n, 32);
        EXPECT_EQ(written_input_registers(write_fasm()),
                  (std::vector<std::string>{"AREG_" + std::to_string(n), "BREG_" + std::to_string(2 - n)}));
    }
}

// The Virtex-7 database has rows for 0 and 2 only.
TEST_F(XilinxFasmVirtex7Test, a_dsp_writes_only_the_input_register_rows_its_database_has)
{
    CellInfo *dsp = add_dsp(ctx);
    EXPECT_EQ(written_input_registers(write_fasm()), std::vector<std::string>{});
    dsp->params[ctx->id("AREG")] = Property(0, 32);
    dsp->params[ctx->id("BREG")] = Property(2, 32);
    EXPECT_EQ(written_input_registers(write_fasm()), (std::vector<std::string>{"AREG_0", "BREG_2"}));
}

// LVCMOS15 outputs of a Virtex-7, one pin of each kind of HP tile: at 12 mA each writes its own drive row, and at
// another strength the grouped one.
class XilinxFasmVirtex7Lvcmos15Test : public XilinxFasmTest
{
  protected:
    void SetUp() override
    {
        init_share_dirname();
        chipArgs.device = "xc7vx485tffg1761-2";
        ctx = new Context(chipArgs);
        ctx->uarch->init(ctx);
        ctx->late_init();
        xil = reinterpret_cast<XilinxImpl *>(ctx->uarch.get());
    }

    void add_lvcmos15_output(const std::string &pin, int drive)
    {
        BelId pad_bel = ctx->get_package_pin_bel(ctx->id(pin));
        ASSERT_NE(pad_bel, BelId()) << pin;
        NetInfo *net = ctx->createNet(ctx->id(pin + "_pad"));
        CellInfo *obuf = ctx->createCell(ctx->id(pin + "_obuf"), id_IOB18_OUTBUF_DCIEN);
        obuf->addOutput(id_O);
        obuf->connectPort(id_O, net);
        ctx->bindBel(xil->get_site_bel(xil->get_bel_site(pad_bel), ctx->id("IOB18.OUTBUF_DCIEN")), obuf,
                     STRENGTH_LOCKED);
        CellInfo *pad = ctx->createCell(ctx->id(pin), id_PAD);
        pad->addInout(id_PAD);
        pad->connectPort(id_PAD, net);
        pad->attrs[id_IOSTANDARD] = std::string("LVCMOS15");
        pad->attrs[id_DRIVE] = std::to_string(drive);
        ctx->bindBel(pad_bel, pad, STRENGTH_LOCKED);
    }

    static constexpr const char *grouped = "LVCMOS15_LVCMOS18.DRIVE.I12_I16_I2_I4_I6_I8\n";
};

TEST_F(XilinxFasmVirtex7Lvcmos15Test, at_12_ma_every_kind_of_tile_writes_its_own_drive_row)
{
    for (const char *pin : {"C29", "AN30", "AN20", "AR35"})
        add_lvcmos15_output(pin, 12);
    const std::string fasm = write_fasm();
    for (const char *half :
         {"RIOB18_X312Y230.IOB_Y1", "LIOB18_X81Y8.IOB_Y0", "RIOB18_SING_X312Y1.IOB_Y0", "LIOB18_SING_X81Y51.IOB_Y1"})
        EXPECT_NE(fasm.find(std::string(half) + ".LVCMOS15.DRIVE.I12\n"), std::string::npos) << half << "\n" << fasm;
    EXPECT_EQ(fasm.find(grouped), std::string::npos) << fasm;
}

TEST_F(XilinxFasmVirtex7Lvcmos15Test, at_another_strength_it_writes_the_grouped_row)
{
    add_lvcmos15_output("C29", 8);
    const std::string fasm = write_fasm();
    EXPECT_NE(fasm.find(std::string("RIOB18_X312Y230.IOB_Y1.") + grouped), std::string::npos) << fasm;
    EXPECT_EQ(fasm.find(".LVCMOS15.DRIVE.I12\n"), std::string::npos) << fasm;
}

// The VREF a bank's single-ended SSTL inputs need, on the two kinds of bank: HR (xc7a50tcsg324, HCLK_IOI3 tiles) and HP
// (xc7k160tffg676, HCLK_IOI tiles). The pads are bound to the bels pack_io gives them, and the expected values are
// those of Vivado bitstreams of the same standards.
class XilinxFasmVrefTest : public ::testing::Test
{
  protected:
    void open_device(const std::string &device)
    {
        init_share_dirname();
        chipArgs.device = device;
        ctx.reset(new Context(chipArgs));
        ctx->uarch->init(ctx.get());
        ctx->late_init();
        xil = reinterpret_cast<XilinxImpl *>(ctx->uarch.get());
    }

    // A pad on a package pin with the given standard, driven and/or read through the buffers of its site
    void add_pad(const std::string &pin, const std::string &iostandard, bool drives, bool reads)
    {
        BelId pad_bel = ctx->get_package_pin_bel(ctx->id(pin));
        ASSERT_NE(pad_bel, BelId()) << pin;
        auto site = xil->get_bel_site(pad_bel);
        BelId hp_inbuf = xil->get_site_bel(site, ctx->id("IOB18.INBUF_DCIEN"));
        const bool is_hp = hp_inbuf != BelId();
        NetInfo *net = ctx->createNet(ctx->id(pin + "_pad"));
        if (drives) {
            CellInfo *obuf = ctx->createCell(ctx->id(pin + "_obuf"), is_hp ? id_IOB18_OUTBUF_DCIEN : id_IOB33_OUTBUF);
            obuf->addOutput(id_O);
            obuf->connectPort(id_O, net);
            ctx->bindBel(xil->get_site_bel(site, ctx->id(is_hp ? "IOB18.OUTBUF_DCIEN" : "IOB33.OUTBUF")), obuf,
                         STRENGTH_LOCKED);
        }
        if (reads) {
            CellInfo *ibuf = ctx->createCell(ctx->id(pin + "_ibuf"), is_hp ? id_IOB18_INBUF_DCIEN : id_IOB33_INBUF_EN);
            ibuf->addInput(id_PAD);
            ibuf->connectPort(id_PAD, net);
            ctx->bindBel(is_hp ? hp_inbuf : xil->get_site_bel(site, ctx->id("IOB33.INBUF_EN")), ibuf, STRENGTH_LOCKED);
        }
        CellInfo *pad = ctx->createCell(ctx->id(pin), id_PAD);
        pad->addInout(id_PAD);
        pad->connectPort(id_PAD, net);
        pad->attrs[id_IOSTANDARD] = Property(iostandard);
        ctx->bindBel(pad_bel, pad, STRENGTH_LOCKED);
    }

    // The VREF lines of the FASM, in the order it has them
    std::vector<std::string> written_vrefs() const
    {
        std::stringstream fasm;
        xil->write_fasm(fasm);
        std::vector<std::string> lines;
        for (std::string line; std::getline(fasm, line);) {
            const bool is_vref = line.find(".VREF.") != std::string::npos;
            if (is_vref)
                lines.push_back(line);
        }
        std::sort(lines.begin(), lines.end());
        return lines;
    }

    ArchArgs chipArgs;
    std::unique_ptr<Context> ctx;
    XilinxImpl *xil = nullptr;
};

// IBUF_LOW_PWR FALSE was ignored on an HR pair. A15 and A16 are the P and N pins of a pair of bank 15.
TEST_F(XilinxFasmVrefTest, an_hr_pair_without_ibuf_low_pwr)
{
    open_device("xc7a50tcsg324-1");
    for (const char *pin : {"A15", "A16"})
        add_pad(pin, "LVDS_25", false, true);
    auto written = [&](const char *value) {
        for (const char *pin : {"A15", "A16"})
            ctx->cells.at(ctx->id(pin))->attrs[ctx->id("IBUF_LOW_PWR")] = std::string(value);
        std::stringstream fasm;
        xil->write_fasm(fasm);
        return fasm.str().find("LIOB33_X0Y83.DIFF.ZIBUF_LOW_PWR\n") != std::string::npos;
    };
    EXPECT_TRUE(written("FALSE"));
    EXPECT_FALSE(written("TRUE"));
}

// B13 and A11 are in bank 15, C7 in bank 35. Every bank got V_675_MV: 75 mV under the reference of a 1.5 V DDR3.
TEST_F(XilinxFasmVrefTest, an_hr_bank_gets_the_vref_of_its_standard)
{
    open_device("xc7a50tcsg324-1");
    add_pad("B13", "SSTL15", true, true);
    add_pad("A11", "SSTL15", false, true);
    add_pad("C7", "SSTL135", false, true);
    EXPECT_EQ(written_vrefs(),
              (std::vector<std::string>{"HCLK_IOI3_X113Y78.VREF.V_675_MV", "HCLK_IOI3_X1Y78.VREF.V_750_MV"}));
}

// The bits a bank has for LVDS_25 and TMDS_33 outputs were written for inputs too. A15 is in bank 15, A4 in bank 35.
TEST_F(XilinxFasmVrefTest, only_an_lvds25_or_tmds33_output_sets_the_bits_of_its_bank)
{
    const std::vector<std::string> features{"HCLK_IOI3_X1Y78.LVDS_25_IN_USE\n", "HCLK_IOI3_X1Y78.ONLY_DIFF_IN_USE\n",
                                            "HCLK_IOI3_X113Y78.TMDS_33_IN_USE\n",
                                            "HCLK_IOI3_X113Y78.ONLY_DIFF_IN_USE\n"};
    for (const bool is_output : {false, true}) {
        open_device("xc7a50tcsg324-1");
        add_pad("A15", "LVDS_25", is_output, !is_output);
        add_pad("A4", "TMDS_33", is_output, !is_output);
        std::stringstream fasm;
        xil->write_fasm(fasm);
        for (const std::string &feature : features)
            EXPECT_EQ(fasm.str().find(feature) != std::string::npos, is_output) << feature << fasm.str();
    }
}

// AF14, V8 and U2 are in banks 32, 33 and 34.
TEST_F(XilinxFasmVrefTest, an_hp_bank_gets_the_vref_of_its_standard)
{
    open_device("xc7k160tffg676-2");
    add_pad("AF14", "SSTL15", false, true);
    add_pad("V8", "SSTL135", false, true);
    add_pad("U2", "SSTL12", true, true);
    EXPECT_EQ(written_vrefs(),
              (std::vector<std::string>{"HCLK_IOI_X188Y130.VREF.V_600_MV", "HCLK_IOI_X188Y26.VREF.V_750_MV",
                                        "HCLK_IOI_X188Y78.VREF.V_675_MV"}));
}

// The receiver of a TMDS_33 pair was configured on its P half alone. A15 and A16 are a pair of bank 15.
TEST_F(XilinxFasmVrefTest, a_tmds33_input_is_configured_on_both_halves)
{
    open_device("xc7a50tcsg324-1");
    for (const char *pin : {"A15", "A16"})
        add_pad(pin, "TMDS_33", false, true);
    std::stringstream fasm;
    xil->write_fasm(fasm);
    for (const char *half : {"IOB_Y0", "IOB_Y1"})
        EXPECT_NE(fasm.str().find(std::string("LIOB33_X0Y83.") + half + ".TMDS_33.IN_DIFF\n"), std::string::npos)
                << fasm.str();
}

// An output drives its pad and a differential input compares it with the other half: neither reads VREF.
TEST_F(XilinxFasmVrefTest, outputs_and_differential_inputs_need_no_vref)
{
    open_device("xc7a50tcsg324-1");
    add_pad("B13", "SSTL15", true, false);
    // A15 is IO_L8P_T1_AD10P_15
    add_pad("A15", "DIFF_SSTL15", false, true);
    EXPECT_EQ(written_vrefs(), std::vector<std::string>{});
}

// A DDR2 data pin: the drive, slew, receiver and reference of SSTL18_II. B13 is IOB_Y0 of LIOB33_X0Y95.
TEST_F(XilinxFasmVrefTest, an_sstl18_pad_is_configured)
{
    open_device("xc7a50tcsg324-1");
    add_pad("B13", "SSTL18_II", true, true);
    ctx->cells.at(ctx->id("B13"))->attrs[id_SLEW] = std::string("FAST");
    std::stringstream out;
    xil->write_fasm(out);
    for (const char *line :
         {"LIOB33_X0Y95.IOB_Y0.LVCMOS25.DRIVE.I16\n", "LIOB33_X0Y95.IOB_Y0.HSTL_II_18_SSTL18_I_SSTL18_II.SLEW.FAST\n",
          "LIOB33_X0Y95.IOB_Y0.SSTL135_SSTL15.IN\n", "HCLK_IOI3_X1Y78.VREF.V_900_MV\n", "HCLK_IOI3_X1Y78.STEPDOWN\n"})
        EXPECT_NE(out.str().find(line), std::string::npos) << line << out.str();
}

// The inputs of the other memory standards, on an HR bank and on an HP bank.
TEST_F(XilinxFasmVrefTest, hstl_and_hsul_inputs_get_their_vref)
{
    open_device("xc7a50tcsg324-1");
    add_pad("B13", "HSTL_II", false, true);
    add_pad("C7", "HSUL_12", false, true);
    EXPECT_EQ(written_vrefs(),
              (std::vector<std::string>{"HCLK_IOI3_X113Y78.VREF.V_600_MV", "HCLK_IOI3_X1Y78.VREF.V_750_MV"}));
    open_device("xc7k160tffg676-2");
    add_pad("AF14", "SSTL18_I", false, true);
    add_pad("V8", "HSTL_I_12", false, true);
    EXPECT_EQ(written_vrefs(),
              (std::vector<std::string>{"HCLK_IOI_X188Y26.VREF.V_900_MV", "HCLK_IOI_X188Y78.VREF.V_600_MV"}));
}

// A bank has one VREF: Vivado stops on two inputs that need different ones.
TEST_F(XilinxFasmVrefTest, two_vrefs_in_one_bank_are_an_error)
{
    open_device("xc7a50tcsg324-1");
    add_pad("B13", "SSTL15", false, true);
    add_pad("A11", "SSTL135", false, true);
    std::ostringstream errors;
    log_streams.push_back(std::make_pair(&errors, LogLevel::ERROR_MSG));
    EXPECT_THROW(written_vrefs(), log_execution_error_exception);
    log_streams.pop_back();
    EXPECT_NE(errors.str().find("different reference voltages"), std::string::npos) << errors.str();
    EXPECT_NE(errors.str().find("'B13'"), std::string::npos) << errors.str();
    EXPECT_NE(errors.str().find("'A11'"), std::string::npos) << errors.str();
}

// The tristate of the pads of a Kintex-7, whose HP banks are on the right and HR banks on the left
class XilinxFasmTristateTest : public XilinxFasmTest
{
  protected:
    void SetUp() override
    {
        init_share_dirname();
        chipArgs.device = "xc7k160tffg676-2";
        ctx = new Context(chipArgs);
        ctx->uarch->init(ctx);
        ctx->late_init();
        xil = reinterpret_cast<XilinxImpl *>(ctx->uarch.get());
    }

    int tile_named(const std::string &name) const
    {
        const int ntiles = ctx->chip_info->width * ctx->chip_info->height;
        for (int tile = 0; tile < ntiles; tile++) {
            const bool is_the_tile = xil->tile_name(tile) == name;
            if (is_the_tile)
                return tile;
        }
        return -1;
    }

    // A net on the pip from the OLOGIC to the T of the pad, the only one of a tristate that comes from the fabric
    void route_tristate(int tile, int half)
    {
        ASSERT_GE(tile, 0);
        const char side = xil->tile_name(tile).front();
        WireId tq = xil->lookup_wire(tile, ctx->idf("%cIOI_OLOGIC%d_TQ", side, half));
        WireId t = xil->lookup_wire(tile, ctx->idf("%cIOI_T%d", side, half));
        NetInfo *net = ctx->createNet(ctx->idf("tristate_%d_%d", tile, half));
        ctx->bindWire(tq, net, STRENGTH_STRONG);
        for (PipId pip : ctx->getPipsDownhill(tq)) {
            const bool goes_to_the_pad = ctx->getPipDstWire(pip) == t;
            if (goes_to_the_pad)
                ctx->bindPip(pip, net, STRENGTH_STRONG);
        }
        ASSERT_EQ(ctx->getBoundWireNet(t), net);
    }
};

// ZINV_T1 was written on the HR banks only, and without it the pad drives when it should not and the other way round.
TEST_F(XilinxFasmTristateTest, a_tristate_from_the_fabric_is_not_inverted)
{
    route_tristate(tile_named("RIOI_X73Y61"), 0);
    route_tristate(tile_named("RIOI_X73Y61"), 1);
    route_tristate(tile_named("RIOI_TBYTESRC_X73Y81"), 0);
    route_tristate(tile_named("RIOI_TBYTETERM_X73Y63"), 1);
    // IO_25 and IO_0 of the bank. The only half of the top tile is its Y1.
    route_tristate(tile_named("RIOI_SING_X73Y50"), 0);
    route_tristate(tile_named("RIOI_SING_X73Y99"), 0);
    const std::string fasm = write_fasm();
    for (const char *site :
         {"RIOI_X73Y61.OLOGIC_Y0", "RIOI_X73Y61.OLOGIC_Y1", "RIOI_TBYTESRC_X73Y81.OLOGIC_Y0",
          "RIOI_TBYTETERM_X73Y63.OLOGIC_Y1", "RIOI_SING_X73Y50.OLOGIC_Y0", "RIOI_SING_X73Y99.OLOGIC_Y1"})
        EXPECT_NE(fasm.find(std::string(site) + ".ZINV_T1\n"), std::string::npos) << site << "\n" << fasm;
}

// IS_T1_INVERTED of an OSERDESE2 is ZINV_T1 left out. The HR banks had it all the same.
TEST_F(XilinxFasmTristateTest, an_oserdes_can_invert_its_t1)
{
    const std::vector<int> tiles{tile_named("RIOI_X73Y61"), tile_named("LIOI3_X0Y61")};
    int found = 0;
    for (BelId bel : ctx->getBels()) {
        const bool is_oserdes = ctx->getBelType(bel) == id_OSERDESE2_OSERDESE2;
        const bool is_in_a_tile = bel.tile == tiles.at(0) || bel.tile == tiles.at(1);
        const bool skip_bel = !is_oserdes || !is_in_a_tile;
        if (skip_bel)
            continue;
        CellInfo *cell = ctx->createCell(ctx->idf("oserdes%d", found), id_OSERDESE2_OSERDESE2);
        cell->params[ctx->id("IS_T1_INVERTED")] = Property(1, 1);
        ctx->bindBel(bel, cell, STRENGTH_LOCKED);
        found++;
    }
    ASSERT_EQ(found, 4);
    for (int tile : tiles)
        for (int half : {0, 1})
            route_tristate(tile, half);
    EXPECT_EQ(write_fasm().find("ZINV_T1"), std::string::npos) << write_fasm();
}

// The XADC's registers INIT_40..5F and its clock inversions, as the writer reads them from the parameters
class XilinxFasmXadcTest : public XilinxFasmTest
{
  protected:
    void SetUp() override
    {
        XilinxFasmTest::SetUp();
        xadc = ctx->createCell(ctx->id("xadc"), id_XADC_XADC);
        for (BelId bel : ctx->getBels()) {
            const bool is_the_xadc_site = ctx->getBelType(bel) == id_XADC_XADC;
            if (is_the_xadc_site) {
                ctx->bindBel(bel, xadc, STRENGTH_LOCKED);
                break;
            }
        }
    }

    // The INIT_40 bits the FASM sets, as a number
    int written_init_40() const
    {
        const std::string fasm = write_fasm();
        const std::string feature = xil->tile_name(xadc->bel.tile) + ".XADC.INIT_40[";
        int value = 0;
        for (int bit = 0; bit < 16; bit++) {
            const bool is_set = fasm.find(feature + std::to_string(bit) + "]") != std::string::npos;
            if (is_set)
                value |= 1 << bit;
        }
        return value;
    }

    CellInfo *xadc = nullptr;
};

TEST_F(XilinxFasmXadcTest, init_given_as_a_number_is_written)
{
    ASSERT_NE(xadc->bel, BelId());
    xadc->params[ctx->id("INIT_40")] = Property(0x9000, 16);
    EXPECT_EQ(written_init_40(), 0x9000);
    xadc->params[ctx->id("INIT_40")] = Property(0x1234, 32);
    EXPECT_EQ(written_init_40(), 0x1234);
}

// Vivado reads X and Z bits as 0, without a word; the writer stops instead of writing a value the design did not
// give.
TEST_F(XilinxFasmXadcTest, init_or_inversion_with_x_or_z_bits_is_an_error)
{
    for (const char *bits : {"1001xxxx00000000", "10010000zzzz0000"}) {
        xadc->params[ctx->id("INIT_40")] = Property::from_string(bits);
        EXPECT_THROW(write_fasm(), log_execution_error_exception) << bits;
    }
    xadc->params.erase(ctx->id("INIT_40"));
    xadc->params[ctx->id("IS_DCLK_INVERTED")] = Property::from_string("x");
    EXPECT_THROW(write_fasm(), log_execution_error_exception);
}

// yosys writes a Verilog string as it is, and Vivado binds it to this 16-bit parameter by its last two characters
// read as hex ("0123" is 16'h0023). The writer read it with std::stoll in base 0: "9000" as 9000, "0123" as octal.
TEST_F(XilinxFasmXadcTest, init_given_as_a_string_is_an_error)
{
    for (const char *text : {"9000", "0x9000", "0123", "16'h9000"}) {
        xadc->params[ctx->id("INIT_40")] = Property(std::string(text));
        EXPECT_THROW(write_fasm(), log_execution_error_exception) << text;
    }
    // a string of 0s and 1s comes with a space at the end, which marks it as a string
    xadc->params[ctx->id("INIT_40")] = Property::from_string("1010 ");
    ASSERT_TRUE(xadc->params.at(ctx->id("INIT_40")).is_string);
    EXPECT_THROW(write_fasm(), log_execution_error_exception);
}

// DIFF_TERM of a bidirectional LVDS_25 pair, which fasm2frames stopped on: Vivado writes the pair as it does without
// DIFF_TERM. A15 and A16 are the P and N pins of a pair of bank 15.
TEST_F(XilinxFasmVrefTest, diff_term_is_written_for_an_lvds25_input_and_not_for_a_bidirectional_pair)
{
    for (const bool drives : {false, true}) {
        open_device("xc7a50tcsg324-1");
        for (const char *pin : {"A15", "A16"}) {
            add_pad(pin, "LVDS_25", drives, true);
            ctx->cells.at(ctx->id(pin))->attrs[id_DIFF_TERM] = std::string("TRUE");
        }
        std::stringstream fasm;
        xil->write_fasm(fasm);
        const bool is_written = fasm.str().find("LIOB33_X0Y83.IOB_Y0.LVDS_25.DIFF_TERM\n") != std::string::npos;
        EXPECT_EQ(is_written, !drives) << fasm.str();
        // The N half never has it.
        EXPECT_EQ(fasm.str().find("LIOB33_X0Y83.IOB_Y1.LVDS_25.DIFF_TERM"), std::string::npos) << fasm.str();
    }
}

// DCI on a right-hand HP bank of a Kintex-7: pads bound to the bels pack_io gives them, an output buffer driving the
// pad and an input buffer reading it, as an IOBUF leaves them. The names are the xc7k160tffg676 sites and tiles the
// bits were measured on with Vivado: Y13 is IOB_X1Y64 (IOB_Y0 of RIOB18_X73Y63, bank 33), whose bank has its VRP on
// RIOB18_SING_X73Y50 and its VRN on RIOB18_SING_X73Y99.
class XilinxFasmDciTest : public ::testing::Test
{
  protected:
    virtual void SetUp()
    {
        init_share_dirname();
        chipArgs.device = "xc7k160tffg676-2";
        ctx = new Context(chipArgs);
        ctx->uarch->init(ctx);
        ctx->late_init();
        xil = reinterpret_cast<XilinxImpl *>(ctx->uarch.get());
    }

    virtual void TearDown() { delete ctx; }

    // A pad on a package pin with the given standard, driven and/or read through the buffers of its site
    CellInfo *add_pad(const std::string &pin, const std::string &iostandard, bool drives, bool reads)
    {
        BelId pad_bel = ctx->get_package_pin_bel(ctx->id(pin));
        EXPECT_NE(pad_bel, BelId()) << pin;
        NetInfo *net = ctx->createNet(ctx->id(pin + "_pad"));
        if (drives) {
            CellInfo *obuf = ctx->createCell(ctx->id(pin + "_obuf"), id_IOB18_OUTBUF_DCIEN);
            obuf->addOutput(id_O);
            obuf->connectPort(id_O, net);
            ctx->bindBel(xil->get_site_bel(xil->get_bel_site(pad_bel), ctx->id("IOB18.OUTBUF_DCIEN")), obuf,
                         STRENGTH_LOCKED);
        }
        if (reads) {
            CellInfo *ibuf = ctx->createCell(ctx->id(pin + "_ibuf"), id_IOB18_INBUF_DCIEN);
            ibuf->addInput(id_PAD);
            ibuf->connectPort(id_PAD, net);
            ctx->bindBel(xil->get_site_bel(xil->get_bel_site(pad_bel), ctx->id("IOB18.INBUF_DCIEN")), ibuf,
                         STRENGTH_LOCKED);
        }
        CellInfo *pad = ctx->createCell(ctx->id(pin), id_PAD);
        pad->addInout(id_PAD);
        pad->connectPort(id_PAD, net);
        pad->attrs[id_IOSTANDARD] = Property(iostandard);
        ctx->bindBel(pad_bel, pad, STRENGTH_LOCKED);
        return pad;
    }

    std::string write_fasm() const
    {
        std::stringstream out;
        xil->write_fasm(out);
        return out.str();
    }

    ArchArgs chipArgs;
    Context *ctx;
    XilinxImpl *xil;
};

// The fast slew of an LVCMOS output depends on its drive strength. One row per standard was written, with the bits that
// all its strengths have.
using XilinxFasmHpTest = XilinxFasmDciTest;
TEST_F(XilinxFasmHpTest, an_lvcmos_output_has_the_fast_slew_of_its_strength)
{
    CellInfo *pad = add_pad("Y13", "LVCMOS18", true, false);
    pad->attrs[id_SLEW] = std::string("FAST");
    EXPECT_NE(write_fasm().find("RIOB18_X73Y63.IOB_Y0.LVCMOS18_I12.SLEW.FAST\n"), std::string::npos) << write_fasm();
    pad->attrs[id_DRIVE] = std::string("8");
    EXPECT_NE(write_fasm().find("RIOB18_X73Y63.IOB_Y0.LVCMOS15_I16_LVCMOS18_I8_I16.SLEW.FAST\n"), std::string::npos)
            << write_fasm();
}

// SSTL15_T_DCI on a bidirectional pad was written as SSTL15, with a warning: the termination of a DDR3 DQ was
// missing and the bitstream built. Vivado sets three bits on the pad, two on the bank's HCLK_IOI, the bank's VRN
// and VRP pads and six bits of CFG_CENTER_MID.
TEST_F(XilinxFasmDciTest, t_dci_on_a_bidirectional_pad_writes_its_termination_its_bank_and_the_device_enable)
{
    add_pad("Y13", "SSTL15_T_DCI", true, true);
    const std::string fasm = write_fasm();
    for (const char *feature :
         {"RIOB18_X73Y63.IOB_Y0.SSTL15.DRIVE.I_FIXED", "RIOB18_X73Y63.IOB_Y0.SSTL12_SSTL135_SSTL15.T_DCI.SPLIT_TERM",
          "HCLK_IOI_X188Y78.DCI_IN_USE", "RIOB18_SING_X73Y50.IOB_Y0.VRP", "RIOB18_SING_X73Y99.IOB_Y1.VRN",
          "CFG_CENTER_MID_X61Y136.DCI_IN_USE"})
        EXPECT_NE(fasm.find(std::string(feature) + "\n"), std::string::npos) << feature << "\n" << fasm;
    EXPECT_EQ(fasm.find(".DCI.SPLIT_TERM"), std::string::npos) << fasm;
}

// A bank that drives an LVDS pair has bits of its own, which were written for LVDS_25 and TMDS_33 only. AA8 and AA7 are
// a pair of bank 33.
TEST_F(XilinxFasmDciTest, an_lvds_output_sets_the_bits_of_its_bank)
{
    for (const char *pin : {"AA8", "AA7"})
        add_pad(pin, "LVDS", true, false);
    EXPECT_NE(write_fasm().find("HCLK_IOI_X188Y78.ONLY_DIFF_IN_USE\n"), std::string::npos) << write_fasm();
}

TEST_F(XilinxFasmDciTest, an_lvds_input_sets_no_bits_of_its_bank)
{
    for (const char *pin : {"AA8", "AA7"})
        add_pad(pin, "LVDS", false, true);
    EXPECT_EQ(write_fasm().find("ONLY_DIFF_IN_USE"), std::string::npos) << write_fasm();
}

// Vivado stops on a T_DCI standard on an input or an output ([Place 30-49]): it only exists for a bidirectional port.
TEST_F(XilinxFasmDciTest, t_dci_on_an_input_is_an_error)
{
    add_pad("Y13", "SSTL15_T_DCI", false, true);
    std::ostringstream errors;
    log_streams.push_back(std::make_pair(&errors, LogLevel::ERROR_MSG));
    EXPECT_THROW(write_fasm(), log_execution_error_exception);
    log_streams.pop_back();
    EXPECT_EQ(errors.str(), "ERROR: 'Y13' is an input but has IO standard SSTL15_T_DCI, which only supports "
                            "bidirectional ports\n");
}

// IBUF_LOW_PWR FALSE was ignored on a single-ended input. Y13 is IOB_Y0 of its tile and AA7 the IOB_Y1 of another.
TEST_F(XilinxFasmDciTest, a_single_ended_input_without_ibuf_low_pwr)
{
    const IdString ibuf_low_pwr = ctx->id("IBUF_LOW_PWR");
    CellInfo *input = add_pad("Y13", "SSTL15", false, true);
    CellInfo *bidirectional = add_pad("AA7", "SSTL15", true, true);
    EXPECT_EQ(write_fasm().find("ZIBUF_LOW_PWR"), std::string::npos) << write_fasm();
    for (CellInfo *pad : {input, bidirectional})
        pad->attrs[ibuf_low_pwr] = std::string("TRUE");
    EXPECT_EQ(write_fasm().find("ZIBUF_LOW_PWR"), std::string::npos) << write_fasm();
    for (CellInfo *pad : {input, bidirectional})
        pad->attrs[ibuf_low_pwr] = std::string("FALSE");
    EXPECT_NE(write_fasm().find("RIOB18_X73Y63.IOB_Y0.ZIBUF_LOW_PWR\n"), std::string::npos) << write_fasm();
    EXPECT_NE(write_fasm().find("RIOB18_X73Y83.IOB_Y1.ZIBUF_LOW_PWR\n"), std::string::npos) << write_fasm();
}

// A class I _DCI standard terminates an input only. On an output Vivado writes it as the plain standard and sets
// nothing of DCI, not even the bank's or the device's bits.
TEST_F(XilinxFasmDciTest, dci_on_an_output_writes_no_dci)
{
    add_pad("Y13", "SSTL15_DCI", true, false);
    const std::string fasm = write_fasm();
    EXPECT_NE(fasm.find("RIOB18_X73Y63.IOB_Y0.SSTL15.DRIVE.I_FIXED\n"), std::string::npos) << fasm;
    EXPECT_EQ(fasm.find("DCI"), std::string::npos) << fasm;
    EXPECT_EQ(fasm.find("VRP"), std::string::npos) << fasm;
}

// An LVCMOS output on IO_0 (U9) or IO_25 (V12) came out as LVCMOS18 at 12 mA, whatever its standard and its strength.
TEST_F(XilinxFasmDciTest, an_lvcmos_output_on_a_sing_pad_has_its_own_drive_strength)
{
    add_pad("U9", "LVCMOS15", true, false)->attrs[id_DRIVE] = std::string("8");
    add_pad("V12", "LVCMOS12", true, false)->attrs[id_DRIVE] = std::string("2");
    const std::string fasm = write_fasm();
    EXPECT_NE(fasm.find("RIOB18_SING_X73Y99.IOB_Y1.LVCMOS15.DRIVE.I8\n"), std::string::npos) << fasm;
    EXPECT_NE(fasm.find("RIOB18_SING_X73Y50.IOB_Y0.LVCMOS12.DRIVE.I2\n"), std::string::npos) << fasm;
    EXPECT_EQ(fasm.find("I12_I16_I2_I4_I6_I8"), std::string::npos) << fasm;
}

// An HP bank has no LVCMOS12 at 12 mA, and no LVCMOS15 or LVCMOS18 over 16.
TEST_F(XilinxFasmDciTest, an_lvcmos_output_with_a_drive_strength_its_standard_does_not_have_is_an_error)
{
    CellInfo *pad = add_pad("U9", "LVCMOS12", true, false);
    pad->attrs[id_DRIVE] = std::string("12");
    EXPECT_THROW(write_fasm(), log_execution_error_exception);
    pad->attrs[id_IOSTANDARD] = std::string("LVCMOS18");
    pad->attrs[id_DRIVE] = std::string("24");
    EXPECT_THROW(write_fasm(), log_execution_error_exception);
}

// The VRN pin of a bank with DCI takes its reference resistor; a user I/O on it is an error, as in Vivado.
TEST_F(XilinxFasmDciTest, a_user_io_on_the_vrn_pin_of_a_dci_bank_is_an_error)
{
    add_pad("Y13", "SSTL15_DCI", false, true);
    // U9 is IO_0_VRN_33
    add_pad("U9", "SSTL15", false, true);
    EXPECT_THROW(write_fasm(), log_execution_error_exception);
}

// STEPDOWN says that the VCCO of a high-range bank is 1.8 V or less. B13 and A11 are in bank 15.
class XilinxFasmStepdownTest : public XilinxFasmTest
{
  protected:
    // A pad on a package pin with the given standard, driven and/or read through the buffers of its site
    CellInfo *add_pad(const std::string &pin, const std::string &iostandard, bool drives, bool reads)
    {
        BelId pad_bel = ctx->get_package_pin_bel(ctx->id(pin));
        NPNR_ASSERT(pad_bel != BelId());
        auto site = xil->get_bel_site(pad_bel);
        NetInfo *net = ctx->createNet(ctx->id(pin + "_pad"));
        if (drives) {
            CellInfo *obuf = ctx->createCell(ctx->id(pin + "_obuf"), id_IOB33_OUTBUF);
            obuf->addOutput(id_O);
            obuf->connectPort(id_O, net);
            ctx->bindBel(xil->get_site_bel(site, ctx->id("IOB33.OUTBUF")), obuf, STRENGTH_LOCKED);
        }
        if (reads) {
            CellInfo *ibuf = ctx->createCell(ctx->id(pin + "_ibuf"), id_IOB33_INBUF_EN);
            ibuf->addInput(id_PAD);
            ibuf->connectPort(id_PAD, net);
            ctx->bindBel(xil->get_site_bel(site, ctx->id("IOB33.INBUF_EN")), ibuf, STRENGTH_LOCKED);
        }
        CellInfo *pad = ctx->createCell(ctx->id(pin), id_PAD);
        pad->addInout(id_PAD);
        pad->connectPort(id_PAD, net);
        pad->attrs[id_IOSTANDARD] = iostandard;
        ctx->bindBel(pad_bel, pad, STRENGTH_LOCKED);
        return pad;
    }

    const std::string bank_15 = "HCLK_IOI3_X1Y78.STEPDOWN\n";
    const std::string b13 = "LIOB33_X0Y95.IOB_Y0.LVCMOS12_LVCMOS15_LVCMOS18_SSTL135_SSTL15.STEPDOWN\n";
    const std::string a11 = "LIOB33_X0Y91.IOB_Y1.LVCMOS12_LVCMOS15_LVCMOS18_SSTL135_SSTL15.STEPDOWN\n";
};

// An SSTL input takes any VCCO. It used to set STEPDOWN, here on a 3.3 V bank.
TEST_F(XilinxFasmStepdownTest, an_sstl_input_does_not_step_down_a_3v3_bank)
{
    add_pad("B13", "SSTL15", false, true);
    add_pad("A11", "LVCMOS33", true, false);
    const std::string fasm = write_fasm();
    EXPECT_EQ(fasm.find("STEPDOWN"), std::string::npos) << fasm;
}

// A terminated one does not: IN_TERM is a resistor to VCCO.
TEST_F(XilinxFasmStepdownTest, an_sstl_input_with_in_term_steps_its_bank_down)
{
    add_pad("B13", "SSTL15", false, true)->attrs[id_IN_TERM] = std::string("UNTUNED_SPLIT_50");
    const std::string fasm = write_fasm();
    EXPECT_NE(fasm.find(bank_15), std::string::npos) << fasm;
    EXPECT_NE(fasm.find(b13), std::string::npos) << fasm;
}

// STEPDOWN is for the whole bank: the LVCMOS15 output sets it on the SSTL15 input too.
TEST_F(XilinxFasmStepdownTest, every_pad_of_a_low_voltage_bank_is_stepped_down)
{
    add_pad("B13", "SSTL15", false, true);
    add_pad("A11", "LVCMOS15", true, false);
    const std::string fasm = write_fasm();
    EXPECT_NE(fasm.find(bank_15), std::string::npos) << fasm;
    EXPECT_NE(fasm.find(b13), std::string::npos) << fasm;
    EXPECT_NE(fasm.find(a11), std::string::npos) << fasm;
}

// A GTXE2_COMMON on an xc7k160t, with the parameters each test gives it.
class XilinxFasmKintex7GtxTest : public XilinxFasmTest
{
  protected:
    void SetUp() override
    {
        init_share_dirname();
        chipArgs.device = "xc7k160tffg676-2";
        ctx = new Context(chipArgs);
        ctx->uarch->init(ctx);
        ctx->late_init();
        xil = reinterpret_cast<XilinxImpl *>(ctx->uarch.get());
    }

    CellInfo *add_common()
    {
        CellInfo *common = ctx->createCell(ctx->id("common"), id_GTXE2_COMMON);
        for (BelId bel : ctx->getBels()) {
            const bool is_common = ctx->getBelType(bel) == id_GTXE2_COMMON;
            if (is_common) {
                ctx->bindBel(bel, common, STRENGTH_LOCKED);
                break;
            }
        }
        NPNR_ASSERT(common->bel != BelId());
        return common;
    }

    // What the FASM gives a feature of the GTXE2_COMMON: its bits, "1" for a single bit that is set, "" for no line
    std::string written(const std::string &feature) const
    {
        const std::string fasm = write_fasm(), key = ".GTXE2_COMMON." + feature;
        const size_t at = fasm.find(key);
        if (at == std::string::npos)
            return "";
        const std::string rest = fasm.substr(at + key.size(), fasm.find('\n', at) - at - key.size());
        const size_t bits_at = rest.find("'b");
        return bits_at == std::string::npos ? "1" : rest.substr(bits_at + 2);
    }
};

// The parameters an instance leaves out got a lower band QPLL_CFG and dividers of 1; Vivado writes the defaults of the
// unisim primitive.
TEST_F(XilinxFasmKintex7GtxTest, an_omitted_qpll_parameter_gets_the_default_of_the_primitive)
{
    add_common();
    EXPECT_EQ(written("QPLL_CFG[26:0]"), "000011010000000000110000001");
    EXPECT_EQ(written("QPLL_REFCLK_DIV[4:0]"), "00000");
    EXPECT_EQ(written("QPLL_FBDIV[9:0]"), "0000000000");
    EXPECT_EQ(written("QPLL_FBDIV_RATIO[0]"), "");
}

TEST_F(XilinxFasmKintex7GtxTest, a_qpll_parameter_that_is_given_is_written)
{
    CellInfo *common = add_common();
    common->params[ctx->id("QPLL_CFG")] = Property(0x06801C1, 27);
    common->params[ctx->id("QPLL_REFCLK_DIV")] = Property(1, 32);
    common->params[ctx->id("QPLL_FBDIV")] = Property(0b0101110000, 10);
    common->params[ctx->id("QPLL_FBDIV_RATIO")] = Property(1, 1);
    EXPECT_EQ(written("QPLL_CFG[26:0]"), "000011010000000000111000001");
    EXPECT_EQ(written("QPLL_REFCLK_DIV[4:0]"), "10000");
    EXPECT_EQ(written("QPLL_FBDIV[9:0]"), "0101110000");
    EXPECT_EQ(written("QPLL_FBDIV_RATIO[0]"), "1");
}

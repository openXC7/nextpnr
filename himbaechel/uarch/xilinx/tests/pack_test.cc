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

#include <cstdio>
#include <fstream>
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

class XilinxPackTest : public ::testing::Test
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

    ArchArgs chipArgs;
    Context *ctx;
    XilinxImpl *xil;
};

TEST_F(XilinxPackTest, pack_cfg_startupe2)
{
    // STARTUPE2 must pack to STARTUP_STARTUP and preplace to its single
    // dedicated site (WP6)
    CellInfo *ci = ctx->createCell(ctx->id("startup"), id_STARTUPE2);
    for (auto p : {"CLK", "GSR", "GTS", "KEYCLEARB", "PACK", "USRCCLKO", "USRCCLKTS", "USRDONEO", "USRDONETS"})
        ci->addInput(ctx->id(p));
    for (auto p : {"CFGCLK", "CFGMCLK", "EOS", "PREQ"})
        ci->addOutput(ctx->id(p));

    XC7Packer p(ctx, xil);
    p.pack_cfg();

    EXPECT_EQ(ci->type, id_STARTUP_STARTUP);
    EXPECT_NE(ci->bel, BelId());
    EXPECT_EQ(ctx->getBelType(ci->bel), id_STARTUP_STARTUP);
}

TEST_F(XilinxPackTest, pack_cfg_xadc_takes_its_site)
{
    CellInfo *ci = ctx->createCell(ctx->id("xadc"), id_XADC);
    XC7Packer p(ctx, xil);
    p.pack_cfg();
    EXPECT_EQ(ci->type, id_XADC_XADC);
    ASSERT_NE(ci->bel, BelId());
    EXPECT_EQ(ctx->getBelType(ci->bel), id_XADC_XADC);
}

TEST_F(XilinxPackTest, pack_cfg_bscane2_chain)
{
    // BSCANE2 packs to BSCAN, validates JTAG_CHAIN, and is bound to the site
    // its chain selects: USER<n> is served by BSCAN_X0Y<n-1>, so an instance
    // left on another BSCAN site answers another chain's user register (WP6).
    CellInfo *ci = ctx->createCell(ctx->id("bscan"), id_BSCANE2);
    ci->params[id_JTAG_CHAIN] = Property(2);
    XC7Packer p(ctx, xil);
    p.pack_cfg();
    EXPECT_EQ(ci->type, id_BSCAN);
    ASSERT_NE(ci->bel, BelId());
    EXPECT_EQ(xil->get_site_name(xil->get_bel_site(ci->bel)), ctx->id("BSCAN_X0Y1"));
}

TEST_F(XilinxPackTest, pack_cfg_icape2_takes_icap_x0y1)
{
    // An unplaced ICAPE2 is bound to ICAP_X0Y1, the site Vivado uses: on ICAP_X0Y0,
    // the first free site, the port does not answer (IDCODE reads 0).
    CellInfo *ci = ctx->createCell(ctx->id("icap"), id_ICAPE2);
    XC7Packer p(ctx, xil);
    p.pack_cfg();
    EXPECT_EQ(ci->type, id_ICAP_ICAP);
    ASSERT_NE(ci->bel, BelId());
    EXPECT_EQ(xil->get_site_name(xil->get_bel_site(ci->bel)), ctx->id("ICAP_X0Y1"));
}

TEST_F(XilinxPackTest, pack_cfg_icape2_pinned_to_icap_x0y0_keeps_it)
{
    // A design that pins the site keeps it.
    BelId x0y0;
    for (auto bel : ctx->getBels())
        if (ctx->getBelType(bel) == id_ICAP_ICAP && xil->get_site_name(xil->get_bel_site(bel)) == ctx->id("ICAP_X0Y0"))
            x0y0 = bel;
    ASSERT_NE(x0y0, BelId());
    CellInfo *ci = ctx->createCell(ctx->id("icap"), id_ICAPE2);
    ctx->bindBel(x0y0, ci, STRENGTH_USER);
    XC7Packer p(ctx, xil);
    p.pack_cfg();
    EXPECT_EQ(ci->bel, x0y0);
}

TEST_F(XilinxPackTest, pack_cfg_bscane2_two_chains_do_not_share_a_site)
{
    // The design that showed the bug: a JTAG clock controller on one chain
    // and a logic analyser on another.  Each instance must get the site
    // serving its own chain, not whichever BSCAN site is free first.
    CellInfo *user3 = ctx->createCell(ctx->id("user3"), id_BSCANE2);
    user3->params[id_JTAG_CHAIN] = Property(3);
    CellInfo *user1 = ctx->createCell(ctx->id("user1"), id_BSCANE2);
    user1->params[id_JTAG_CHAIN] = Property(1);

    XC7Packer p(ctx, xil);
    p.pack_cfg();

    ASSERT_NE(user3->bel, BelId());
    ASSERT_NE(user1->bel, BelId());
    EXPECT_EQ(xil->get_site_name(xil->get_bel_site(user3->bel)), ctx->id("BSCAN_X0Y2"));
    EXPECT_EQ(xil->get_site_name(xil->get_bel_site(user1->bel)), ctx->id("BSCAN_X0Y0"));
}

TEST_F(XilinxPackTest, pack_cfg_bscane2_duplicate_chain_is_an_error)
{
    // Only one instance can serve a chain -- the chain's site has one BSCAN
    // bel -- so a second instance asking for the same chain is reported
    // rather than quietly bound to another chain's site.
    CellInfo *first = ctx->createCell(ctx->id("first"), id_BSCANE2);
    first->params[id_JTAG_CHAIN] = Property(2);
    CellInfo *second = ctx->createCell(ctx->id("second"), id_BSCANE2);
    second->params[id_JTAG_CHAIN] = Property(2);

    XC7Packer p(ctx, xil);
    EXPECT_THROW(p.pack_cfg(), log_execution_error_exception);

    // Whichever instance got there first holds the site serving USER2.
    CellInfo *placed = first->bel != BelId() ? first : second;
    ASSERT_NE(placed->bel, BelId());
    EXPECT_EQ(xil->get_site_name(xil->get_bel_site(placed->bel)), ctx->id("BSCAN_X0Y1"));
}

TEST_F(XilinxPackTest, clocking_bufh_bufhce)
{
    // BUFH and BUFHCE pack to BUFHCE_BUFHCE with CE tied active (WP3.2)
    XC7Packer p(ctx, xil);
    p.pack_constants();

    CellInfo *bufh = ctx->createCell(ctx->id("bufh"), id_BUFH);
    bufh->addInput(id_I);
    bufh->addOutput(id_O);
    CellInfo *bufhce = ctx->createCell(ctx->id("bufhce"), id_BUFHCE);
    bufhce->addInput(id_I);
    bufhce->addInput(id_CE);
    bufhce->addOutput(id_O);

    p.prepare_clocking();

    EXPECT_EQ(bufh->type, id_BUFHCE_BUFHCE);
    EXPECT_EQ(bufhce->type, id_BUFHCE_BUFHCE);
    for (auto ci : {bufh, bufhce}) {
        NetInfo *ce = ci->getPort(id_CE);
        EXPECT_NE(ce, nullptr);
        EXPECT_EQ(ce->name, ctx->id("$PACKER_VCC_NET"));
    }
}

TEST_F(XilinxPackTest, pack_gt_neighbour_refclk_tied_to_constant_is_disconnected)
{
    // GTEAST/GTWESTREFCLK of a GTPE2_COMMON come from a neighbouring quad and
    // have no route from the fabric. Tied to a constant (as the Vivado wizard
    // does) they are left unconnected; driven by a real net they stay.
    XC7Packer p(ctx, xil);
    p.pack_constants();

    CellInfo *common = ctx->createCell(ctx->id("common"), id_GTPE2_COMMON);
    for (auto port : {"GTEASTREFCLK0", "GTEASTREFCLK1", "GTWESTREFCLK0", "GTWESTREFCLK1"})
        common->addInput(ctx->id(port));
    NetInfo *gnd = ctx->nets.at(ctx->id("$PACKER_GND_NET")).get();
    NetInfo *vcc = ctx->nets.at(ctx->id("$PACKER_VCC_NET")).get();
    common->connectPort(ctx->id("GTEASTREFCLK0"), gnd);
    common->connectPort(ctx->id("GTWESTREFCLK1"), vcc);

    CellInfo *driver = ctx->createCell(ctx->id("driver"), id_BUFGCTRL);
    driver->addOutput(id_O);
    NetInfo *refclk = ctx->createNet(ctx->id("neighbour_refclk"));
    driver->connectPort(id_O, refclk);
    common->connectPort(ctx->id("GTWESTREFCLK0"), refclk);

    p.pack_gt();

    EXPECT_EQ(common->getPort(ctx->id("GTEASTREFCLK0")), nullptr);
    EXPECT_EQ(common->getPort(ctx->id("GTWESTREFCLK1")), nullptr);
    EXPECT_EQ(common->getPort(ctx->id("GTWESTREFCLK0")), refclk);
    EXPECT_EQ(common->getPort(ctx->id("GTEASTREFCLK1")), nullptr);
}

// With CLKFBIN open or tied the PLL and the MMCM run on their internal feedback, which is the path from CLKFBOUT:
// CLKFBIN used to get a constant from the fabric (PLL), or nothing (MMCM), and the loop stayed open. CLKFBOUT keeps its
// net if it has one, and a CLKFBIN with a net of its own is left alone.
TEST_F(XilinxPackTest, a_pll_with_clkfbin_open_or_tied_uses_its_internal_feedback)
{
    XC7Packer p(ctx, xil);
    p.pack_constants();
    NetInfo *gnd = ctx->nets.at(ctx->id("$PACKER_GND_NET")).get();
    const IdString clkfbout = ctx->id("CLKFBOUT");
    std::vector<CellInfo *> internal;
    for (IdString type : {id_PLLE2_ADV, id_MMCME2_ADV, id_PLLE2_BASE, id_MMCME2_BASE}) {
        CellInfo *open = ctx->createCell(ctx->idf("open_%s", type.c_str(ctx)), type);
        CellInfo *tied = ctx->createCell(ctx->idf("tied_%s", type.c_str(ctx)), type);
        tied->addInput(id_CLKFBIN);
        tied->connectPort(id_CLKFBIN, gnd);
        tied->params[id_COMPENSATION] = Property("INTERNAL");
        internal.insert(internal.end(), {open, tied});
    }
    CellInfo *monitored = ctx->createCell(ctx->id("monitored"), id_PLLE2_ADV);
    NetInfo *fbout = ctx->createNet(ctx->id("fbout"));
    monitored->addOutput(clkfbout);
    monitored->connectPort(clkfbout, fbout);
    internal.push_back(monitored);
    CellInfo *external = ctx->createCell(ctx->id("external"), id_PLLE2_ADV);
    NetInfo *from_a_buffer = ctx->createNet(ctx->id("from_a_buffer"));
    external->addInput(id_CLKFBIN);
    external->connectPort(id_CLKFBIN, from_a_buffer);

    p.prepare_clocking();
    p.pack_constants();
    p.pack_plls();

    for (CellInfo *pll : internal) {
        const NetInfo *feedback = pll->getPort(id_CLKFBIN);
        ASSERT_NE(feedback, nullptr) << ctx->nameOf(pll);
        EXPECT_EQ(feedback->driver.cell, pll) << ctx->nameOf(pll);
        EXPECT_EQ(feedback->driver.port, clkfbout) << ctx->nameOf(pll);
    }
    EXPECT_EQ(monitored->getPort(id_CLKFBIN), fbout);
    EXPECT_EQ(external->getPort(id_CLKFBIN), from_a_buffer);
}

// Vivado builds it, without any feedback
TEST_F(XilinxPackTest, a_pll_with_clkfbin_open_and_another_compensation_is_an_error)
{
    CellInfo *pll = ctx->createCell(ctx->id("pll"), id_MMCME2_ADV);
    pll->params[id_COMPENSATION] = Property("ZHOLD");
    std::ostringstream errors;
    log_streams.push_back(std::make_pair(&errors, LogLevel::ERROR_MSG));
    XC7Packer p(ctx, xil);
    p.prepare_clocking();
    p.pack_constants();
    EXPECT_THROW(p.pack_plls(), log_execution_error_exception);
    log_streams.pop_back();
    EXPECT_EQ(errors.str(), "ERROR: PLL 'pll' has no clock on CLKFBIN and COMPENSATION \"ZHOLD\", so it would run "
                            "without feedback; connect CLKFBIN, or set COMPENSATION to \"INTERNAL\"\n");
}

TEST_F(XilinxPackTest, clocking_bufr)
{
    // BUFR packs to BUFR_BUFR (WP2.6)
    CellInfo *ci = ctx->createCell(ctx->id("bufr"), id_BUFR);
    ci->addInput(id_I);
    ci->addInput(id_CE);
    ci->addInput(id_CLR);
    ci->addOutput(id_O);
    XC7Packer p(ctx, xil);
    p.prepare_clocking();
    EXPECT_EQ(ci->type, id_BUFR_BUFR);
}

TEST_F(XilinxPackTest, cells_ibufgds_alias)
{
    // IBUFGDS is accepted as an alias of IBUFDS (WP3.8)
    XilinxPacker p(ctx, xil);
    CellInfo *ci = p.create_cell(id_IBUFGDS, ctx->id("ibufgds"));
    EXPECT_NE(ci, nullptr);
    EXPECT_NE(ci->ports.count(id_I), size_t(0));
    EXPECT_NE(ci->ports.count(id_IB), size_t(0));
    EXPECT_NE(ci->ports.count(id_O), size_t(0));
}

// The IBUF_LOW_PWR parameter of a buffer was ignored. The XDC wins over it, as in Vivado.
TEST_F(XilinxPackTest, a_port_takes_the_ibuf_low_pwr_of_its_buffer)
{
    const IdString ibuf_low_pwr = ctx->id("IBUF_LOW_PWR");
    for (const char *name : {"E3", "D3"}) {
        CellInfo *port = ctx->createCell(ctx->id(name), ctx->id("$nextpnr_ibuf"));
        CellInfo *buf = ctx->createCell(ctx->idf("%s_ibuf", name), id_IBUF);
        port->addOutput(id_O);
        buf->addInput(id_I);
        buf->addOutput(id_O);
        NetInfo *net = ctx->createNet(ctx->id(name));
        port->connectPort(id_O, net);
        buf->connectPort(id_I, net);
        port->attrs[id_PACKAGE_PIN] = std::string(name);
        port->attrs[id_IOSTANDARD] = std::string("SSTL15");
        buf->params[ibuf_low_pwr] = std::string("FALSE");
    }
    ctx->cells.at(ctx->id("D3"))->attrs[ibuf_low_pwr] = std::string("TRUE");
    XC7Packer p(ctx, xil);
    p.pack_constants();
    p.pack_io();
    EXPECT_EQ(str_or_default(ctx->cells.at(ctx->id("E3"))->attrs, ibuf_low_pwr, ""), "FALSE");
    EXPECT_EQ(str_or_default(ctx->cells.at(ctx->id("D3"))->attrs, ibuf_low_pwr, ""), "TRUE");
}

// An IBUFGDS on two top-level ports, clk_p and clk_n, as yosys leaves them.
static std::pair<CellInfo *, CellInfo *> create_diff_input(Context *ctx)
{
    auto top_port = [&](const char *name) {
        CellInfo *io = ctx->createCell(ctx->id(name), ctx->id("$nextpnr_ibuf"));
        io->addOutput(id_O);
        io->connectPort(id_O, ctx->createNet(ctx->id(name)));
        return io;
    };
    CellInfo *p_port = top_port("clk_p");
    CellInfo *n_port = top_port("clk_n");
    CellInfo *buf = ctx->createCell(ctx->id("ib"), id_IBUFGDS);
    buf->addInput(id_I);
    buf->addInput(id_IB);
    buf->addOutput(id_O);
    buf->connectPort(id_I, ctx->nets.at(ctx->id("clk_p")).get());
    buf->connectPort(id_IB, ctx->nets.at(ctx->id("clk_n")).get());
    return std::make_pair(p_port, n_port);
}

// An OBUF on the top-level port q, as yosys leaves it. Returns the port and the buffer.
static std::pair<CellInfo *, CellInfo *> create_output(Context *ctx)
{
    CellInfo *port = ctx->createCell(ctx->id("q"), ctx->id("$nextpnr_obuf"));
    CellInfo *buf = ctx->createCell(ctx->id("ob"), id_OBUF);
    port->addInput(id_I);
    buf->addInput(id_I);
    buf->addOutput(id_O);
    NetInfo *net = ctx->createNet(ctx->id("q"));
    buf->connectPort(id_O, net);
    port->connectPort(id_I, net);
    port->attrs[id_PACKAGE_PIN] = std::string("H5");
    return std::make_pair(port, buf);
}

// The parameters of a buffer used to be ignored: this one came out at 12 mA and slow. They are read in any case.
TEST_F(XilinxPackTest, a_port_takes_the_parameters_of_its_buffer)
{
    auto output = create_output(ctx);
    output.second->params[id_IOSTANDARD] = std::string("LVTTL");
    output.second->params[id_DRIVE] = Property(8, 32);
    output.second->params[id_SLEW] = std::string("fast");
    XC7Packer p(ctx, xil);
    p.pack_constants();
    p.pack_io();
    const CellInfo *pad = ctx->cells.at(ctx->id("q")).get();
    EXPECT_EQ(str_or_default(pad->attrs, id_IOSTANDARD, ""), "LVTTL");
    EXPECT_EQ(int_or_default(pad->attrs, id_DRIVE, 0), 8);
    EXPECT_EQ(str_or_default(pad->attrs, id_SLEW, ""), "FAST");
}

TEST_F(XilinxPackTest, the_xdc_wins_over_the_parameters_of_a_buffer)
{
    auto output = create_output(ctx);
    output.first->attrs[id_IOSTANDARD] = std::string("LVCMOS33");
    output.first->attrs[id_DRIVE] = std::string("16");
    output.first->attrs[id_SLEW] = std::string("SLOW");
    output.second->params[id_IOSTANDARD] = std::string("LVTTL");
    output.second->params[id_DRIVE] = Property(8, 32);
    output.second->params[id_SLEW] = std::string("FAST");
    XC7Packer p(ctx, xil);
    p.pack_constants();
    p.pack_io();
    const CellInfo *pad = ctx->cells.at(ctx->id("q")).get();
    EXPECT_EQ(str_or_default(pad->attrs, id_IOSTANDARD, ""), "LVCMOS33");
    EXPECT_EQ(int_or_default(pad->attrs, id_DRIVE, 0), 16);
    EXPECT_EQ(str_or_default(pad->attrs, id_SLEW, ""), "SLOW");
}

// "DEFAULT" is the library's value for a buffer that has no standard of its own.
TEST_F(XilinxPackTest, a_buffer_with_the_default_standard_gives_its_port_none)
{
    auto output = create_output(ctx);
    output.second->params[id_IOSTANDARD] = std::string("DEFAULT");
    XC7Packer p(ctx, xil);
    p.pack_constants();
    EXPECT_THROW(p.pack_io(), log_execution_error_exception);
}

// Both ports of a pair take the standard of their buffer.
TEST_F(XilinxPackTest, both_ports_of_a_pair_take_the_standard_of_their_buffer)
{
    auto ports = create_diff_input(ctx);
    ports.first->attrs[id_PACKAGE_PIN] = std::string("E3");
    ctx->cells.at(ctx->id("ib"))->params[id_IOSTANDARD] = std::string("LVDS_25");
    XC7Packer p(ctx, xil);
    p.pack_constants();
    p.pack_io();
    EXPECT_EQ(str_or_default(ctx->cells.at(ctx->id("clk_p"))->attrs, id_IOSTANDARD, ""), "LVDS_25");
    EXPECT_EQ(str_or_default(ctx->cells.at(ctx->id("clk_n"))->attrs, id_IOSTANDARD, ""), "LVDS_25");
}

// The two ports of a differential pair share one standard, and the XDC may give
// it to either of them, as Vivado takes it. Here only the N port has it: with
// the P port alone on a package pin, the N port goes on the other pin of the
// pair, and the P port takes the N port's standard (every pad needs one).
TEST_F(XilinxPackTest, diff_pair_takes_the_standard_of_the_port_without_a_pin)
{
    auto ports = create_diff_input(ctx);
    ports.first->attrs[id_PACKAGE_PIN] = std::string("E3");
    ports.second->attrs[id_IOSTANDARD] = std::string("DIFF_SSTL15");
    XC7Packer p(ctx, xil);
    p.pack_constants();
    p.pack_io();
    const CellInfo *pad_p = ctx->cells.at(ctx->id("clk_p")).get();
    const CellInfo *pad_n = ctx->cells.at(ctx->id("clk_n")).get();
    EXPECT_EQ(str_or_default(pad_n->attrs, id_PACKAGE_PIN, ""), "D3");
    EXPECT_EQ(str_or_default(pad_p->attrs, id_IOSTANDARD, ""), "DIFF_SSTL15");
    EXPECT_EQ(str_or_default(pad_n->attrs, id_IOSTANDARD, ""), "DIFF_SSTL15");
}

// The same with both ports on their pins.
TEST_F(XilinxPackTest, diff_pair_on_two_pins_takes_the_standard_of_either_port)
{
    auto ports = create_diff_input(ctx);
    ports.first->attrs[id_PACKAGE_PIN] = std::string("E3");
    ports.second->attrs[id_PACKAGE_PIN] = std::string("D3");
    ports.second->attrs[id_IOSTANDARD] = std::string("DIFF_SSTL15");
    XC7Packer p(ctx, xil);
    p.pack_constants();
    p.pack_io();
    EXPECT_EQ(str_or_default(ctx->cells.at(ctx->id("clk_p"))->attrs, id_IOSTANDARD, ""), "DIFF_SSTL15");
}

// Two different standards on the two ports are an error: decomposing the buffer
// mixed them, and Vivado keeps the one set last, which the netlist cannot say.
TEST_F(XilinxPackTest, diff_pair_with_two_standards_is_an_error)
{
    auto ports = create_diff_input(ctx);
    ports.first->attrs[id_PACKAGE_PIN] = std::string("E3");
    ports.first->attrs[id_IOSTANDARD] = std::string("DIFF_SSTL15");
    ports.second->attrs[id_IOSTANDARD] = std::string("DIFF_HSTL_I");
    XC7Packer p(ctx, xil);
    p.pack_constants();
    EXPECT_THROW(p.pack_io(), log_execution_error_exception);
}

// IBUF_LOW_PWR too: on the N port alone, it wins over the parameter of the buffer.
TEST_F(XilinxPackTest, diff_pair_takes_the_ibuf_low_pwr_of_the_n_port)
{
    const IdString ibuf_low_pwr = ctx->id("IBUF_LOW_PWR");
    auto ports = create_diff_input(ctx);
    ports.first->attrs[id_PACKAGE_PIN] = std::string("E3");
    ports.first->attrs[id_IOSTANDARD] = std::string("DIFF_SSTL15");
    ports.second->attrs[ibuf_low_pwr] = std::string("TRUE");
    ctx->cells.at(ctx->id("ib"))->params[ibuf_low_pwr] = std::string("FALSE");
    XC7Packer p(ctx, xil);
    p.pack_constants();
    p.pack_io();
    EXPECT_EQ(str_or_default(ctx->cells.at(ctx->id("clk_p"))->attrs, ibuf_low_pwr, ""), "TRUE");
    EXPECT_EQ(str_or_default(ctx->cells.at(ctx->id("clk_n"))->attrs, ibuf_low_pwr, ""), "TRUE");
}

TEST_F(XilinxPackTest, diff_pair_with_two_values_of_ibuf_low_pwr_is_an_error)
{
    const IdString ibuf_low_pwr = ctx->id("IBUF_LOW_PWR");
    auto ports = create_diff_input(ctx);
    ports.first->attrs[id_PACKAGE_PIN] = std::string("E3");
    ports.first->attrs[id_IOSTANDARD] = std::string("DIFF_SSTL15");
    ports.first->attrs[ibuf_low_pwr] = std::string("TRUE");
    ports.second->attrs[ibuf_low_pwr] = std::string("FALSE");
    XC7Packer p(ctx, xil);
    p.pack_constants();
    EXPECT_THROW(p.pack_io(), log_execution_error_exception);
}

// Helper: create an SRLC32E with the ports a real (yosys) design carries.
// An input buffer, whose output may go to a LUT.
static NetInfo *create_input(Context *ctx, bool to_fabric)
{
    CellInfo *io = ctx->createCell(ctx->id("pad"), ctx->id("$nextpnr_ibuf"));
    io->addOutput(id_O);
    io->connectPort(id_O, ctx->createNet(ctx->id("pad")));
    io->attrs[id_PACKAGE_PIN] = std::string("C17");
    io->attrs[id_IOSTANDARD] = std::string("LVCMOS33");
    CellInfo *buf = ctx->createCell(ctx->id("buf"), id_IBUF);
    buf->addInput(id_I);
    buf->addOutput(id_O);
    buf->connectPort(id_I, ctx->nets.at(ctx->id("pad")).get());
    NetInfo *d = ctx->createNet(ctx->id("d"));
    buf->connectPort(id_O, d);
    if (to_fabric) {
        CellInfo *lut = ctx->createCell(ctx->id("lut"), id_LUT1);
        lut->addInput(id_I0);
        lut->connectPort(id_I0, d);
    }
    return d;
}

// An IDDR with IS_D_INVERTED behind an input buffer, whose input may also go to a LUT.
static void create_inverted_iddr(Context *ctx, bool also_to_fabric)
{
    NetInfo *d = create_input(ctx, also_to_fabric);
    CellInfo *iddr = ctx->createCell(ctx->id("iddr"), id_IDDR);
    iddr->addInput(id_D);
    iddr->connectPort(id_D, d);
    iddr->params[id_IS_D_INVERTED] = Property(1, 1);
}

// An ISERDESE2 with IS_D_INVERTED that takes the delayed input of a pad, whose input also goes to a LUT. Its D may be
// connected too.
static void create_inverted_iserdes(Context *ctx, bool with_d)
{
    NetInfo *d = create_input(ctx, true);
    NetInfo *delayed = ctx->createNet(ctx->id("delayed"));
    CellInfo *idelay = ctx->createCell(ctx->id("idelay"), id_IDELAYE2);
    idelay->addInput(id_IDATAIN);
    idelay->connectPort(id_IDATAIN, d);
    idelay->addOutput(id_DATAOUT);
    idelay->connectPort(id_DATAOUT, delayed);
    CellInfo *iserdes = ctx->createCell(ctx->id("iserdes"), id_ISERDESE2);
    iserdes->addInput(id_DDLY);
    iserdes->connectPort(id_DDLY, delayed);
    if (with_d) {
        iserdes->addInput(id_D);
        iserdes->connectPort(id_D, d);
    }
    iserdes->params[id_IOBDELAY] = std::string("IFD");
    iserdes->params[id_IS_D_INVERTED] = Property(1, 1);
}

// The net on SR of a packed IDDR whose R goes to `reset`, or has both R and S open without one.
static NetInfo *sr_of_a_packed_iddr(Context *ctx, XilinxImpl *xil, NetInfo *reset)
{
    CellInfo *iddr = ctx->createCell(ctx->id("iddr"), id_IDDR);
    for (IdString port : {id_D, id_R, id_S})
        iddr->addInput(port);
    iddr->connectPort(id_D, create_input(ctx, false));
    iddr->connectPort(id_R, reset);
    XC7Packer p(ctx, xil);
    p.pack_constants();
    p.pack_io();
    p.pack_iologic();
    return iddr->getPort(id_SR);
}

// Nothing else drives SR there, and it reads as 1: the IDDR stayed in reset
TEST_F(XilinxPackTest, iddr_with_r_and_s_open_has_sr_tied_low)
{
    const NetInfo *sr = sr_of_a_packed_iddr(ctx, xil, nullptr);
    ASSERT_NE(sr, nullptr);
    EXPECT_EQ(sr->name, ctx->id("$PACKER_GND_NET"));
}

TEST_F(XilinxPackTest, iddr_with_r_in_use_keeps_it)
{
    NetInfo *reset = ctx->createNet(ctx->id("reset"));
    EXPECT_EQ(sr_of_a_packed_iddr(ctx, xil, reset), reset);
}

TEST_F(XilinxPackTest, iddr_with_d_inverted_whose_input_goes_to_the_fabric_is_an_error)
{
    create_inverted_iddr(ctx, true);
    std::ostringstream errors;
    log_streams.push_back(std::make_pair(&errors, LogLevel::ERROR_MSG));
    XC7Packer p(ctx, xil);
    p.pack_constants();
    p.pack_io();
    EXPECT_THROW(p.pack_iologic(), log_execution_error_exception);
    log_streams.pop_back();
    EXPECT_EQ(errors.str(), "ERROR: IDDR 'iddr' has IS_D_INVERTED, but its input also goes to 'lut': the ILOGIC cannot "
                            "invert it for one only\n");
}

TEST_F(XilinxPackTest, iddr_with_d_inverted_alone_is_accepted)
{
    create_inverted_iddr(ctx, false);
    XC7Packer p(ctx, xil);
    p.pack_constants();
    p.pack_io();
    EXPECT_NO_THROW(p.pack_iologic());
}

// The site has one set/reset pin, SR. An IDDR with S tied low and R driven stopped the packer.
TEST_F(XilinxPackTest, an_iddr_with_s_tied_low_keeps_its_r_as_the_one_set_reset)
{
    NetInfo *d = create_input(ctx, false);
    CellInfo *iddr = ctx->createCell(ctx->id("iddr"), id_IDDR);
    iddr->addInput(id_D);
    iddr->connectPort(id_D, d);
    CellInfo *gnd = ctx->createCell(ctx->id("gnd"), id_GND);
    gnd->addOutput(id_G);
    gnd->connectPort(id_G, ctx->createNet(ctx->id("low")));
    iddr->addInput(id_S);
    iddr->connectPort(id_S, gnd->getPort(id_G));
    CellInfo *lut = ctx->createCell(ctx->id("rstlut"), id_LUT1);
    lut->addOutput(id_O);
    NetInfo *rst = ctx->createNet(ctx->id("rst"));
    lut->connectPort(id_O, rst);
    iddr->addInput(id_R);
    iddr->connectPort(id_R, rst);
    XC7Packer p(ctx, xil);
    p.pack_constants();
    p.pack_io();
    p.pack_iologic();
    EXPECT_EQ(iddr->getPort(id_SR), rst);
}

TEST_F(XilinxPackTest, iserdes_with_d_inverted_and_connected_whose_input_goes_to_the_fabric_is_an_error)
{
    create_inverted_iserdes(ctx, true);
    std::ostringstream errors;
    log_streams.push_back(std::make_pair(&errors, LogLevel::ERROR_MSG));
    XC7Packer p(ctx, xil);
    p.pack_constants();
    p.pack_io();
    EXPECT_THROW(p.pack_iologic(), log_execution_error_exception);
    log_streams.pop_back();
    EXPECT_EQ(errors.str(), "ERROR: ISERDESE2 'iserdes' has IS_D_INVERTED, but its input also goes to 'lut': the "
                            "ILOGIC cannot invert it for one only\n");
}

// The delayed input does not pass the inverter.
TEST_F(XilinxPackTest, iserdes_with_d_inverted_and_not_connected_is_accepted)
{
    create_inverted_iserdes(ctx, false);
    XC7Packer p(ctx, xil);
    p.pack_constants();
    p.pack_io();
    EXPECT_NO_THROW(p.pack_iologic());
}

static CellInfo *create_output_pad(Context *ctx, const std::string &package_pin, NetInfo *o)
{
    NetInfo *pad = ctx->createNet(ctx->id("pad_" + package_pin));
    CellInfo *io = ctx->createCell(ctx->id("io_" + package_pin), ctx->id("$nextpnr_obuf"));
    io->addInput(id_I);
    io->connectPort(id_I, pad);
    io->attrs[id_PACKAGE_PIN] = package_pin;
    io->attrs[id_IOSTANDARD] = std::string("LVCMOS33");
    CellInfo *buf = ctx->createCell(ctx->id("obuf_" + package_pin), id_OBUF);
    buf->addInput(id_I);
    buf->connectPort(id_I, o);
    buf->addOutput(id_O);
    buf->connectPort(id_O, pad);
    return buf;
}

// An IDELAYE2 with DELAY_SRC "DATAIN" whose input comes from a LUT, with a constant on the unused IDATAIN.
static CellInfo *create_fabric_idelay(Context *ctx, const std::string &name)
{
    NetInfo *from = ctx->createNet(ctx->id(name + "_from"));
    CellInfo *lut = ctx->createCell(ctx->id(name + "_lut"), id_LUT1);
    lut->addOutput(id_O);
    lut->connectPort(id_O, from);
    CellInfo *idelay = ctx->createCell(ctx->id(name), id_IDELAYE2);
    idelay->params[id_DELAY_SRC] = std::string("DATAIN");
    idelay->addInput(ctx->id("DATAIN"));
    idelay->connectPort(ctx->id("DATAIN"), from);
    CellInfo *gnd = ctx->createCell(ctx->id(name + "_gnd"), id_GND);
    gnd->addOutput(id_G);
    gnd->connectPort(id_G, ctx->createNet(ctx->id(name + "_zero")));
    idelay->addInput(id_IDATAIN);
    idelay->connectPort(id_IDATAIN, gnd->getPort(id_G));
    idelay->addOutput(id_DATAOUT);
    idelay->connectPort(id_DATAOUT, ctx->createNet(ctx->id(name + "_out")));
    return idelay;
}

static void add_lut_load(Context *ctx, NetInfo *net)
{
    CellInfo *lut = ctx->createCell(ctx->id(net->name.str(ctx) + "_load"), id_LUT1);
    lut->addInput(id_I0);
    lut->connectPort(id_I0, net);
}

// The clock of an ODDR that drives a pad: the delay goes next to that pad.
TEST_F(XilinxPackTest, fabric_idelay_on_a_forwarded_clock_goes_next_to_its_pad)
{
    CellInfo *idelay = create_fabric_idelay(ctx, "idelay");
    CellInfo *oddr = ctx->createCell(ctx->id("oddr"), id_ODDR);
    oddr->addInput(id_C);
    oddr->connectPort(id_C, idelay->getPort(id_DATAOUT));
    oddr->addOutput(id_Q);
    oddr->connectPort(id_Q, ctx->createNet(ctx->id("q")));
    CellInfo *obuf = create_output_pad(ctx, "C17", oddr->getPort(id_Q));
    XC7Packer p(ctx, xil);
    p.pack_constants();
    p.pack_io();
    p.pack_iologic();
    ASSERT_NE(idelay->bel, BelId());
    ASSERT_NE(oddr->bel, BelId());
    // the IDELAY and the OLOGIC of one pad share a tile and a place in it
    EXPECT_EQ(idelay->bel.tile, oddr->bel.tile);
    EXPECT_EQ(xil->rel_site_loc(xil->get_bel_site(idelay->bel)).y, xil->rel_site_loc(xil->get_bel_site(oddr->bel)).y);
    EXPECT_EQ(idelay->getPort(id_IDATAIN), nullptr);
    EXPECT_FALSE(bool_or_default(idelay->params, id_IS_IDATAIN_INVERTED, false));
    (void)obuf;
}

// Any other load: a free pad, and in the region of a delay that a pad fixes when there is one.
TEST_F(XilinxPackTest, fabric_idelay_to_the_fabric_takes_a_free_pad_in_a_region_with_delays)
{
    NetInfo *d = create_input(ctx, false);
    CellInfo *pad_delay = ctx->createCell(ctx->id("pad_delay"), id_IDELAYE2);
    pad_delay->addInput(id_IDATAIN);
    pad_delay->connectPort(id_IDATAIN, d);
    pad_delay->addOutput(id_DATAOUT);
    pad_delay->connectPort(id_DATAOUT, ctx->createNet(ctx->id("pad_delay_out")));
    add_lut_load(ctx, pad_delay->getPort(id_DATAOUT));
    std::vector<CellInfo *> delays;
    for (const char *name : {"idelay0", "idelay1"}) {
        delays.push_back(create_fabric_idelay(ctx, name));
        add_lut_load(ctx, delays.back()->getPort(id_DATAOUT));
    }
    XC7Packer p(ctx, xil);
    p.pack_constants();
    p.pack_io();
    p.pack_iologic();
    auto region_of = [&](CellInfo *ci) {
        return xil->hclk_for_iob(ctx->getBelByNameStr(ci->attrs.at(id_X_IO_BEL).as_string()));
    };
    for (CellInfo *delay : delays) {
        ASSERT_NE(delay->bel, BelId());
        EXPECT_NE(delay->bel, pad_delay->bel);
        EXPECT_EQ(region_of(delay), region_of(pad_delay));
    }
    EXPECT_NE(delays[0]->bel, delays[1]->bel);
}

// The delay of a pad's own input keeps its site, whichever of the two the packer sees first.
TEST_F(XilinxPackTest, fabric_idelay_leaves_a_used_pad_alone)
{
    CellInfo *idelay = create_fabric_idelay(ctx, "idelay");
    add_lut_load(ctx, idelay->getPort(id_DATAOUT));
    NetInfo *d = create_input(ctx, true);
    XC7Packer p(ctx, xil);
    p.pack_constants();
    p.pack_io();
    p.pack_iologic();
    ASSERT_NE(idelay->bel, BelId());
    CellInfo *inbuf = d->driver.cell;
    ASSERT_NE(inbuf->bel, BelId());
    EXPECT_NE(idelay->attrs.at(id_X_IO_BEL).as_string(), std::string(ctx->getBelName(inbuf->bel).str(ctx)));
}

TEST_F(XilinxPackTest, fabric_idelay_into_an_iddr_with_d_inverted_is_accepted)
{
    CellInfo *idelay = create_fabric_idelay(ctx, "idelay");
    CellInfo *iddr = ctx->createCell(ctx->id("iddr"), id_IDDR);
    iddr->addInput(id_D);
    iddr->connectPort(id_D, idelay->getPort(id_DATAOUT));
    iddr->params[id_IS_D_INVERTED] = Property(1, 1);
    XC7Packer p(ctx, xil);
    p.pack_constants();
    p.pack_io();
    EXPECT_NO_THROW(p.pack_iologic());
    EXPECT_EQ(idelay->bel.tile, iddr->bel.tile);
}

TEST_F(XilinxPackTest, fabric_idelay_without_an_input_is_an_error)
{
    CellInfo *idelay = create_fabric_idelay(ctx, "idelay");
    idelay->disconnectPort(ctx->id("DATAIN"));
    std::ostringstream errors;
    log_streams.push_back(std::make_pair(&errors, LogLevel::ERROR_MSG));
    XC7Packer p(ctx, xil);
    p.pack_constants();
    p.pack_io();
    EXPECT_THROW(p.pack_iologic(), log_execution_error_exception);
    log_streams.pop_back();
    EXPECT_EQ(errors.str(), "ERROR: IDELAYE2 'idelay' has DELAY_SRC DATAIN and a disconnected DATAIN input\n");
}

static CellInfo *create_srlc32e(Context *ctx, const char *name)
{
    CellInfo *ci = ctx->createCell(ctx->id(name), id_SRLC32E);
    for (auto p : {id_A0, id_A1, id_A2, id_A3, id_A4})
        ci->addInput(p);
    ci->addInput(id_D);
    ci->addInput(id_CLK);
    ci->addInput(id_CE);
    ci->addOutput(id_Q);
    ci->addOutput(id_Q31);
    return ci;
}

TEST_F(XilinxPackTest, pack_srl_cascade_pair)
{
    // A two-deep SRLC32E chain (Q31 -> next D) must pack to SLICE_LUTX and be
    // constrained into one slice, head at D6LUT and member at C6LUT, exactly
    // like a carry chain (the MC31 cascade arc exists only inside a SLICEM).
    XC7Packer p(ctx, xil);
    p.pack_constants();

    CellInfo *srl1 = create_srlc32e(ctx, "srl1");
    CellInfo *srl2 = create_srlc32e(ctx, "srl2");
    NetInfo *q31 = ctx->createNet(ctx->id("q31net"));
    srl1->connectPort(id_Q31, q31);
    srl2->connectPort(id_D, q31);

    p.pack_srls();
    p.constrain_srl_cascades();

    EXPECT_EQ(srl1->type, id_SLICE_LUTX);
    EXPECT_EQ(srl2->type, id_SLICE_LUTX);
    EXPECT_EQ(str_or_default(srl1->attrs, id_X_ORIG_TYPE), "SRLC32E");

    EXPECT_TRUE(srl1->constr_abs_z);
    EXPECT_EQ(srl1->constr_z, (3 << 4) | BEL_6LUT);
    EXPECT_EQ(srl1->cluster, srl1->name);
    EXPECT_EQ(srl1->constr_children.size(), size_t(1));
    EXPECT_EQ(srl1->constr_children.at(0), srl2);

    EXPECT_EQ(srl2->cluster, srl1->name);
    EXPECT_TRUE(srl2->constr_abs_z);
    EXPECT_EQ(srl2->constr_z, (2 << 4) | BEL_6LUT);
}

TEST_F(XilinxPackTest, pack_srl_cascade_offslice)
{
    // A five-deep chain cannot fit in one slice: the link between the 4th and
    // 5th element leaves the slice. Q has no users, so the link moves onto Q
    // with the read address tied to 31, instead of leaving the A LUT through DOUTMUX.
    XC7Packer p(ctx, xil);
    p.pack_constants();

    CellInfo *srls[5];
    NetInfo *links[4];
    for (int i = 0; i < 5; i++) {
        srls[i] = create_srlc32e(ctx, stringf("srl%d", i + 1).c_str());
        if (i > 0)
            srls[i]->connectPort(id_D, links[i - 1]);
        if (i < 4) {
            links[i] = ctx->createNet(ctx->idf("link%d", i));
            srls[i]->connectPort(id_Q31, links[i]);
        }
    }

    p.pack_srls();
    p.constrain_srl_cascades();

    // Elements 1..4 cluster into one slice (D,C,B,A); element 5 does not.
    for (int i = 0; i < 4; i++) {
        EXPECT_EQ(srls[i]->cluster, srls[0]->name);
        EXPECT_EQ(srls[i]->constr_z, ((3 - i) << 4) | BEL_6LUT);
    }
    EXPECT_EQ(srls[4]->cluster, ClusterId());

    // The 4th element's Q31 is rewired onto Q, with the address tied to 31.
    EXPECT_EQ(srls[3]->getPort(id_MC31), nullptr);
    EXPECT_EQ(srls[3]->getPort(id_O6), links[3]);
    EXPECT_EQ(srls[4]->getPort(id_DI1), links[3]);
    for (auto a : {id_A2, id_A3, id_A4, id_A5, id_A6})
        EXPECT_EQ(srls[3]->getPort(a), ctx->nets.at(ctx->id("$PACKER_VCC_NET")).get());
}

class XilinxPackTestK325t : public ::testing::Test
{
  protected:
    virtual void SetUp()
    {
        init_share_dirname();
        chipArgs.device = "xc7k325tffg676-1";
        ctx = new Context(chipArgs);
        ctx->uarch->init(ctx);
        ctx->late_init();
        xil = reinterpret_cast<XilinxImpl *>(ctx->uarch.get());
    }

    virtual void TearDown() { delete ctx; }

    ArchArgs chipArgs;
    Context *ctx;
    XilinxImpl *xil;
};

// The IOB features of an IBUFGDS on the pair Y13/Y12 of an HP bank, packed and written
static std::string hp_diff_input_fasm(Context *ctx, XilinxImpl *xil, const std::string &iostandard,
                                      const dict<IdString, Property> &params = {})
{
    auto ports = create_diff_input(ctx);
    ctx->cells.at(ctx->id("ib"))->params = params;
    ports.first->attrs[id_PACKAGE_PIN] = std::string("Y13");
    ports.second->attrs[id_PACKAGE_PIN] = std::string("Y12");
    for (CellInfo *port : {ports.first, ports.second})
        port->attrs[id_IOSTANDARD] = iostandard;
    XC7Packer p(ctx, xil);
    p.pack_constants();
    p.pack_io();
    for (auto &cell : ctx->cells) {
        CellInfo *ci = cell.second.get();
        const bool is_pad = ci->type == id_PAD;
        if (is_pad)
            ctx->bindBel(ctx->getBelByNameStr(ci->attrs.at(id_BEL).as_string()), ci, STRENGTH_LOCKED);
    }
    for (BelId bel : ctx->getBels()) {
        for (const char *name : {"$PACKER_GND_DRV", "$PACKER_VCC_DRV"}) {
            CellInfo *drv = ctx->cells.at(ctx->id(name)).get();
            const bool bel_takes_driver = drv->bel == BelId() && ctx->getBelType(bel) == drv->type;
            if (bel_takes_driver)
                ctx->bindBel(bel, drv, STRENGTH_LOCKED);
        }
    }
    std::stringstream out;
    xil->write_fasm(out);
    return out.str();
}

// A differential input on an HP bank always got the 100 ohm termination (IBUFDS_BANK_GLUE) and the high-performance
// receiver. Vivado sets them with DIFF_TERM TRUE and IBUF_LOW_PWR FALSE. The names the Zynq-7 database does not have
// are the same bits as names it has.
TEST_F(XilinxPackTestK325t, hp_diff_input_with_the_defaults)
{
    const std::string fasm = hp_diff_input_fasm(ctx, xil, "DIFF_SSTL15");
    EXPECT_NE(fasm.find(".IOB_Y0.LVDS_SSTL12_SSTL135_SSTL15.IN_DIFF\n"), std::string::npos) << fasm;
    for (const char *feature : {"IBUFDS_BANK_GLUE", "ZIBUF_LOW_PWR", ".IOB_Y0.SSTL12_SSTL135_SSTL15.IN_DIFF",
                                ".IOB_Y0.LVCMOS12_LVCMOS15_SSTL12_SSTL135_SSTL15.IN_ONLY"})
        EXPECT_EQ(fasm.find(feature), std::string::npos) << feature << "\n" << fasm;
}

TEST_F(XilinxPackTestK325t, hp_diff_input_with_diff_term_and_high_performance)
{
    dict<IdString, Property> params;
    params[id_DIFF_TERM] = std::string("TRUE");
    params[ctx->id("IBUF_LOW_PWR")] = std::string("FALSE");
    const std::string fasm = hp_diff_input_fasm(ctx, xil, "LVDS", params);
    EXPECT_NE(fasm.find(".IOB_Y0.IBUFDS_BANK_GLUE\n"), std::string::npos) << fasm;
    EXPECT_NE(fasm.find(".DIFF.ZIBUF_LOW_PWR\n"), std::string::npos) << fasm;
}

TEST_F(XilinxPackTestK325t, pack_io_pcie_retype_preplace)
{
    // PCIE_2_1 must retype to PCIE_2_1_PCIE_2_1 in pack_io and then bind to
    // the unique PCIE hard-block site in pack_gbs (mirrors PS7 handling).
    CellInfo *ci = ctx->createCell(ctx->id("pcie"), id_PCIE_2_1);
    XC7Packer p(ctx, xil);
    p.pack_io();
    EXPECT_EQ(ci->type, id_PCIE_2_1_PCIE_2_1);
    p.pack_gbs();
    EXPECT_NE(ci->bel, BelId());
    EXPECT_EQ(ctx->getBelType(ci->bel), id_PCIE_2_1_PCIE_2_1);
}

// An IOBUF_DCIEN or IOBUFDS_DCIEN on the given package pins. Each of its inputs is on a net of the port's name, which a
// test may create first to drive it.
static void create_dcien(Context *ctx, IdString type, std::vector<std::pair<IdString, const char *>> pads)
{
    CellInfo *buf = ctx->createCell(ctx->id("buf"), type);
    for (auto &pad : pads) {
        const IdString name = ctx->id(pad.second);
        NetInfo *net = ctx->createNet(name);
        CellInfo *io = ctx->createCell(name, ctx->id("$nextpnr_iobuf"));
        io->addOutput(id_O);
        io->connectPort(id_O, net);
        io->attrs[id_PACKAGE_PIN] = std::string(pad.second);
        io->attrs[id_IOSTANDARD] = std::string(pads.size() == 2 ? "DIFF_SSTL15" : "SSTL15");
        buf->addInout(pad.first);
        buf->connectPort(pad.first, net);
    }
    for (IdString port : {id_I, id_T, id_IBUFDISABLE, id_DCITERMDISABLE}) {
        buf->addInput(port);
        auto net = ctx->nets.find(port);
        const bool has_net = net != ctx->nets.end();
        buf->connectPort(port, has_net ? net->second.get() : ctx->createNet(port));
    }
    buf->addOutput(id_O);
    buf->connectPort(id_O, ctx->createNet(ctx->id("from_pad")));
}

// Packs the I/O, binds each pad to the bel the packer gave it and each constant to one of its bels, and writes the FASM
static std::string pack_io_and_write_fasm(Context *ctx, XilinxImpl *xil)
{
    XC7Packer p(ctx, xil);
    p.pack_constants();
    p.pack_io();
    for (auto &cell : ctx->cells) {
        CellInfo *ci = cell.second.get();
        const bool is_pad = ci->type == id_PAD;
        if (is_pad)
            ctx->bindBel(ctx->getBelByNameStr(ci->attrs.at(id_BEL).as_string()), ci, STRENGTH_LOCKED);
    }
    for (BelId bel : ctx->getBels()) {
        for (const char *name : {"$PACKER_GND_DRV", "$PACKER_VCC_DRV"}) {
            CellInfo *drv = ctx->cells.at(ctx->id(name)).get();
            const bool bel_takes_driver = drv->bel == BelId() && ctx->getBelType(bel) == drv->type;
            if (bel_takes_driver)
                ctx->bindBel(bel, drv, STRENGTH_LOCKED);
        }
    }
    std::stringstream out;
    xil->write_fasm(out);
    return out.str();
}

// IOBUF_DCIEN stopped the packer with an uncaught std::out_of_range. Its disable inputs go to the two buffers of the
// site, and each sets its own feature.
TEST_F(XilinxPackTestK325t, iobuf_dcien)
{
    create_dcien(ctx, id_IOBUF_DCIEN, {{id_IO, "Y13"}});
    const std::string fasm = pack_io_and_write_fasm(ctx, xil);
    const CellInfo *obuf = ctx->nets.at(ctx->id("Y13"))->driver.cell;
    ASSERT_NE(obuf, nullptr);
    EXPECT_EQ(obuf->type, id_IOB18_OUTBUF_DCIEN);
    EXPECT_EQ(obuf->getPort(id_DCITERMDISABLE), ctx->nets.at(id_DCITERMDISABLE).get());
    const CellInfo *ibuf = ctx->nets.at(ctx->id("from_pad"))->driver.cell;
    ASSERT_NE(ibuf, nullptr);
    EXPECT_EQ(ibuf->type, id_IOB18_INBUF_DCIEN);
    EXPECT_EQ(ibuf->getPort(id_IBUFDISABLE), ctx->nets.at(id_IBUFDISABLE).get());
    EXPECT_NE(fasm.find(".IOB_Y0.DCITERMDISABLE.I\n"), std::string::npos) << fasm;
    EXPECT_NE(fasm.find(".IOB_Y0.IBUFDISABLE.I\n"), std::string::npos) << fasm;
}

// Tied low, both are the site's default: Vivado does not route them and sets no feature.
TEST_F(XilinxPackTestK325t, iobuf_dcien_tied_low)
{
    CellInfo *gnd = ctx->createCell(ctx->id("gnd"), id_GND);
    gnd->addOutput(id_Y);
    gnd->connectPort(id_Y, ctx->createNet(id_IBUFDISABLE));
    CellInfo *gnd2 = ctx->createCell(ctx->id("gnd2"), id_GND);
    gnd2->addOutput(id_Y);
    gnd2->connectPort(id_Y, ctx->createNet(id_DCITERMDISABLE));
    create_dcien(ctx, id_IOBUF_DCIEN, {{id_IO, "Y13"}});
    const std::string fasm = pack_io_and_write_fasm(ctx, xil);
    EXPECT_EQ(fasm.find("DISABLE.I\n"), std::string::npos) << fasm;
}

// The pair sets them on its two halves.
TEST_F(XilinxPackTestK325t, iobufds_dcien)
{
    create_dcien(ctx, id_IOBUFDS_DCIEN, {{id_IO, "Y13"}, {id_IOB, "Y12"}});
    const std::string fasm = pack_io_and_write_fasm(ctx, xil);
    for (const char *feature : {".IOB_Y0.DCITERMDISABLE.I\n", ".IOB_Y1.DCITERMDISABLE.I\n", ".IOB_Y0.IBUFDISABLE.I\n",
                                ".IOB_Y1.IBUFDISABLE.I\n"})
        EXPECT_NE(fasm.find(feature), std::string::npos) << feature << fasm;
}

// E3 is on an HR bank, whose sites have no DCITERMDISABLE. Vivado does not place it either.
TEST_F(XilinxPackTest, iobuf_dcien_on_an_hr_bank_is_an_error)
{
    create_dcien(ctx, id_IOBUF_DCIEN, {{id_IO, "E3"}});
    EXPECT_THROW(pack_io_and_write_fasm(ctx, xil), log_execution_error_exception);
}

// The kintex7 database does not describe the XADC site yet. preplace_unique bound nothing, and the placer stopped
// later with a message that did not say why; the packer says it now.
TEST_F(XilinxPackTestK325t, pack_cfg_xadc_without_a_site_in_the_chipdb_is_an_error)
{
    CellInfo *ci = ctx->createCell(ctx->id("xadc"), id_XADC);
    std::ostringstream errors;
    log_streams.push_back(std::make_pair(&errors, LogLevel::ERROR_MSG));
    XC7Packer p(ctx, xil);
    EXPECT_THROW(p.pack_cfg(), log_execution_error_exception);
    log_streams.pop_back();
    EXPECT_EQ(ci->bel, BelId());
    EXPECT_EQ(errors.str(),
              "ERROR: XADC 'xadc': the chipdb of xc7k325tffg676-1 has no XADC_XADC site, so it cannot be placed\n");
}

class XilinxPackTestVx485t : public ::testing::Test
{
  protected:
    virtual void SetUp()
    {
        init_share_dirname();
        chipArgs.device = "xc7vx485tffg1761-2";
        ctx = new Context(chipArgs);
        ctx->uarch->init(ctx);
        ctx->late_init();
        xil = reinterpret_cast<XilinxImpl *>(ctx->uarch.get());
    }

    virtual void TearDown() { delete ctx; }

    // A port on BA22, a pin of a RIOB18, with its buffer as yosys leaves it.
    void add_port(bool is_output, const char *drive, const char *iostandard = "LVCMOS18")
    {
        CellInfo *io = ctx->createCell(ctx->id("port"), ctx->id(is_output ? "$nextpnr_obuf" : "$nextpnr_ibuf"));
        CellInfo *buf = ctx->createCell(ctx->id("buf"), is_output ? id_OBUF : id_IBUF);
        NetInfo *net = ctx->createNet(ctx->id("port"));
        buf->addInput(id_I);
        buf->addOutput(id_O);
        if (is_output) {
            io->addInput(id_I);
            io->connectPort(id_I, net);
            buf->connectPort(id_O, net);
        } else {
            io->addOutput(id_O);
            io->connectPort(id_O, net);
            buf->connectPort(id_I, net);
        }
        io->attrs[id_PACKAGE_PIN] = std::string("BA22");
        io->attrs[id_IOSTANDARD] = std::string(iostandard);
        const bool has_drive = drive != nullptr;
        if (has_drive)
            io->attrs[id_DRIVE] = std::string(drive);
    }

    ArchArgs chipArgs;
    Context *ctx;
    XilinxImpl *xil;
};

// The drive code of LVCMOS18 on Virtex-7 is known at 12 mA only. Any other strength was built with that one.
TEST_F(XilinxPackTestVx485t, lvcmos18_output_at_another_strength_than_12_is_an_error)
{
    add_port(true, "8");
    std::ostringstream errors;
    log_streams.push_back(std::make_pair(&errors, LogLevel::ERROR_MSG));
    XC7Packer p(ctx, xil);
    p.pack_constants();
    EXPECT_THROW(p.pack_io(), log_execution_error_exception);
    log_streams.pop_back();
    EXPECT_EQ(errors.str(), "ERROR: unsupported DRIVE strength 8 for port port: LVCMOS18 on Virtex-7 is supported at "
                            "12 mA only\n");
}

TEST_F(XilinxPackTestVx485t, lvcmos18_output_at_12_is_accepted)
{
    add_port(true, "12");
    XC7Packer p(ctx, xil);
    p.pack_constants();
    EXPECT_NO_THROW(p.pack_io());
}

// An input has no drive: its DRIVE is ignored.
TEST_F(XilinxPackTestVx485t, lvcmos18_input_with_a_drive_is_accepted)
{
    add_port(false, "8");
    XC7Packer p(ctx, xil);
    p.pack_constants();
    EXPECT_NO_THROW(p.pack_io());
}

// The same for LVCMOS15, whose other strengths came out as LVCMOS18 at 12 mA.
TEST_F(XilinxPackTestVx485t, lvcmos15_output_at_another_strength_than_12_is_an_error)
{
    add_port(true, "8", "LVCMOS15");
    std::ostringstream errors;
    log_streams.push_back(std::make_pair(&errors, LogLevel::ERROR_MSG));
    XC7Packer p(ctx, xil);
    p.pack_constants();
    EXPECT_THROW(p.pack_io(), log_execution_error_exception);
    log_streams.pop_back();
    EXPECT_EQ(errors.str(), "ERROR: unsupported DRIVE strength 8 for port port: LVCMOS15 on Virtex-7 is supported at "
                            "12 mA only\n");
}

TEST_F(XilinxPackTestVx485t, lvcmos15_output_at_12_is_accepted)
{
    add_port(true, "12", "LVCMOS15");
    XC7Packer p(ctx, xil);
    p.pack_constants();
    EXPECT_NO_THROW(p.pack_io());
}

// No LVCMOS12 drive code is known there: an output was built, with or without a DRIVE, with one that is none of them.
TEST_F(XilinxPackTestVx485t, lvcmos12_output_is_an_error)
{
    add_port(true, nullptr, "LVCMOS12");
    std::ostringstream errors;
    log_streams.push_back(std::make_pair(&errors, LogLevel::ERROR_MSG));
    XC7Packer p(ctx, xil);
    p.pack_constants();
    EXPECT_THROW(p.pack_io(), log_execution_error_exception);
    log_streams.pop_back();
    EXPECT_EQ(errors.str(), "ERROR: port port: LVCMOS12 outputs are not supported on Virtex-7\n");
}

TEST_F(XilinxPackTestVx485t, lvcmos12_input_is_accepted)
{
    add_port(false, "8", "LVCMOS12");
    XC7Packer p(ctx, xil);
    p.pack_constants();
    EXPECT_NO_THROW(p.pack_io());
}

// Helper: a RAMB36E1 as yosys emits it for a single-port-width memory.
static CellInfo *create_ramb36e1(Context *ctx, const char *name, int write_width_a, int read_width_b)
{
    CellInfo *ci = ctx->createCell(ctx->id(name), id_RAMB36E1);
    for (int i = 0; i < 16; i++) {
        ci->addInput(ctx->idf("ADDRARDADDR[%d]", i));
        ci->addInput(ctx->idf("ADDRBWRADDR[%d]", i));
    }
    for (int i = 0; i < 32; i++) {
        ci->addInput(ctx->idf("DIADI[%d]", i));
        ci->addInput(ctx->idf("DIBDI[%d]", i));
        ci->addOutput(ctx->idf("DOADO[%d]", i));
        ci->addOutput(ctx->idf("DOBDO[%d]", i));
    }
    for (int i = 0; i < 4; i++) {
        ci->addInput(ctx->idf("DIPADIP[%d]", i));
        ci->addInput(ctx->idf("DIPBDIP[%d]", i));
        ci->addOutput(ctx->idf("DOPADOP[%d]", i));
        ci->addOutput(ctx->idf("DOPBDOP[%d]", i));
        ci->addInput(ctx->idf("WEA[%d]", i));
    }
    for (int i = 0; i < 8; i++)
        ci->addInput(ctx->idf("WEBWE[%d]", i));
    for (auto p : {"CLKARDCLK", "CLKBWRCLK", "ENARDEN", "ENBWREN", "REGCEAREGCE", "REGCEB", "RSTRAMARSTRAM", "RSTRAMB",
                   "RSTREGARSTREG", "RSTREGB"})
        ci->addInput(ctx->id(p));
    ci->params[ctx->id("RAM_MODE")] = Property("TDP");
    ci->params[id_WRITE_WIDTH_A] = Property(write_width_a);
    ci->params[ctx->id("READ_WIDTH_B")] = Property(read_width_b);
    return ci;
}

TEST_F(XilinxPackTest, pack_bram_ramb36_width9_parity_on_both_halves)
{
    // At width 9 a RAMB36E1 keeps the ninth bit of a word in the lower
    // RAMB18 at even addresses and in the upper one at odd addresses, and the
    // upper half reads it from DIPADIP1. Left unconnected (yosys drives only
    // DIPADIP[0]), every odd address reads its parity bit back as 0.
    CellInfo *ci = create_ramb36e1(ctx, "ram_x9", 9, 9);
    NetInfo *parity = ctx->createNet(ctx->id("parity"));
    ci->connectPort(ctx->id("DIPADIP[0]"), parity);

    XC7Packer p(ctx, xil);
    p.pack_bram();

    EXPECT_EQ(ci->type, id_RAMB36E1_RAMB36E1);
    EXPECT_EQ(ci->getPort(id_DIPADIP0), parity);
    EXPECT_EQ(ci->getPort(id_DIPADIP1), parity);
}

TEST_F(XilinxPackTest, pack_bram_ramb36_width18_parity_untouched)
{
    // At width 18 the two parity pins carry two different bits of the word.
    CellInfo *ci = create_ramb36e1(ctx, "ram_x18", 18, 18);
    NetInfo *p0 = ctx->createNet(ctx->id("p0"));
    NetInfo *p1 = ctx->createNet(ctx->id("p1"));
    ci->connectPort(ctx->id("DIPADIP[0]"), p0);
    ci->connectPort(ctx->id("DIPADIP[1]"), p1);

    XC7Packer p(ctx, xil);
    p.pack_bram();

    EXPECT_EQ(ci->getPort(id_DIPADIP0), p0);
    EXPECT_EQ(ci->getPort(id_DIPADIP1), p1);
}

// A BEL attribute may name a bel the way NEXTPNR_BEL has it in a routed JSON,
// "<site>/<bel>", where an IOB's bel has dots of its own (IOB33M.PAD). Each
// such name resolves to the bel it names: here every site bel of the first
// tile of each tile type. A bel of an alternative site type has the same name
// in the site as its primary one (CE1USED and CE1USED~ILOGICE2), so that form
// cannot tell the two apart: those names are left out.
TEST_F(XilinxPackTest, user_bel_in_site_form_resolves_to_its_bel)
{
    pool<IdString> tile_types_seen;
    std::vector<std::pair<std::string, BelId>> names;
    dict<std::string, int> uses;
    int last_tile = -1;
    bool tile_is_taken = false;
    for (auto bel : ctx->getBels()) {
        const bool new_tile = bel.tile != last_tile;
        if (new_tile) {
            last_tile = bel.tile;
            const IdString type = ctx->get_tile_type(bel.tile);
            tile_is_taken = tile_types_seen.count(type) == 0;
            tile_types_seen.insert(type);
        }
        if (!tile_is_taken)
            continue;
        const SiteIndex site = xil->get_bel_site(bel);
        const bool bel_has_a_site = site.site >= 0 && site.site < xil->tile_extra_data(site.tile)->sites.ssize();
        if (!bel_has_a_site)
            continue;
        const std::string site_form = xil->get_site_bel_name(bel).str(ctx);
        names.emplace_back(site_form, bel);
        uses[site_form]++;
    }
    std::vector<std::pair<CellInfo *, BelId>> expected;
    int dotted = 0;
    for (const auto &name : names) {
        const bool name_is_shared = uses.at(name.first) > 1;
        if (name_is_shared)
            continue;
        const bool bel_part_has_a_dot = name.first.find('.') != std::string::npos;
        if (bel_part_has_a_dot)
            dotted++;
        CellInfo *ci = ctx->createCell(ctx->idf("c%d", int(expected.size())), id_SLICE_FFX);
        ci->attrs[id_BEL] = name.first;
        expected.emplace_back(ci, name.second);
    }
    xil->resolve_user_bels();
    for (const auto &entry : expected)
        EXPECT_EQ(entry.first->attrs.at(id_BEL).as_string(), ctx->getBelName(entry.second).str(ctx))
                << xil->get_site_bel_name(entry.second).str(ctx);
    EXPECT_GT(int(expected.size()), 100);
    EXPECT_GT(dotted, 0);
}

// A coordinate with a byte over 0x7f is not a site name: the BEL is left as
// written (and the placer reports "No Bel named").
TEST_F(XilinxPackTest, user_bel_with_a_non_ascii_coordinate_is_left_as_written)
{
    const std::string name = "SLICE_X\xe9"
                             "0Y0/AFF";
    CellInfo *ci = ctx->createCell(ctx->id("ff"), id_SLICE_FFX);
    ci->attrs[id_BEL] = name;
    xil->resolve_user_bels();
    EXPECT_EQ(ci->attrs.at(id_BEL).as_string(), name);
}

// -o preplaced reads what scripts/routing_dump.py writes, NEXTPNR_BEL as the
// routed JSON has it: a site's bel is "<site>/<bel>". It is resolved like a
// BEL attribute and recorded for the check after placement.
TEST_F(XilinxPackTest, preplaced_bel_in_site_form_is_resolved)
{
    BelId ff_bel;
    BelId pad_bel;
    for (auto bel : ctx->getBels()) {
        const std::string in_site = xil->bel_name_in_site(bel).str(ctx);
        const bool first_aff = in_site == "AFF" && ff_bel == BelId();
        if (first_aff)
            ff_bel = bel;
        const bool first_pad = in_site == "IOB33M.PAD" && pad_bel == BelId();
        if (first_pad)
            pad_bel = bel;
    }
    ASSERT_NE(ff_bel, BelId());
    ASSERT_NE(pad_bel, BelId());
    const std::string path = ::testing::TempDir() + "xilinx_preplaced_test.txt";
    {
        std::ofstream out(path);
        out << "ff\t" << xil->get_site_bel_name(ff_bel).str(ctx) << "\n";
        out << "pad\t" << xil->get_site_bel_name(pad_bel).str(ctx) << "\n";
    }
    CellInfo *ff = ctx->createCell(ctx->id("ff"), id_SLICE_FFX);
    CellInfo *pad = ctx->createCell(ctx->id("pad"), id_PAD);
    ctx->args.options.insert(std::make_pair("preplaced", po::variable_value(path, false)));
    xil->apply_preplaced(false);
    std::remove(path.c_str());
    EXPECT_EQ(ff->attrs.at(id_BEL).as_string(), ctx->getBelName(ff_bel).str(ctx));
    EXPECT_EQ(pad->attrs.at(id_BEL).as_string(), ctx->getBelName(pad_bel).str(ctx));
    EXPECT_EQ(xil->user_bels.count(ff->name), 1u);
    EXPECT_EQ(xil->user_bels.count(pad->name), 1u);
}

// A LUT6_2 with a BEL and neither output used is split into no cell at all,
// which would take the BEL away unchecked: that is an error, as a BEL with
// both outputs used is.
TEST_F(XilinxPackTest, lut6_2_with_a_bel_and_no_output_is_an_error)
{
    CellInfo *ci = ctx->createCell(ctx->id("l"), id_LUT6_2);
    for (auto p : {"I0", "I1", "I2", "I3", "I4", "I5"})
        ci->addInput(ctx->id(p));
    ci->addOutput(id_O5);
    ci->addOutput(id_O6);
    ci->attrs[id_BEL] = std::string("X0Y0/SLICE_X0Y0.C6LUT");
    XC7Packer p(ctx, xil);
    EXPECT_THROW(p.split_lut6_2(), log_execution_error_exception);
}

// An open DI or S of a carry is tied low: each gets a LUT of its own that reads ground, instead of reading the X input
// or the LUT of its position, which another cell may use.
TEST_F(XilinxPackTest, open_carry_inputs_are_tied_low)
{
    XC7Packer p(ctx, xil);
    auto connect = [&](CellInfo *ci, const std::string &port, const std::string &net) {
        IdString name = ctx->id(net);
        ci->connectPort(ctx->id(port), ctx->nets.count(name) ? ctx->nets.at(name).get() : ctx->createNet(name));
    };
    // a CARRY4 with DI and S[0] open
    CellInfo *c4 = p.create_cell(id_CARRY4, ctx->id("c4"));
    connect(c4, "CYINIT", "ci");
    for (int i = 0; i < 4; i++) {
        connect(c4, stringf("O[%d]", i), stringf("o%d", i));
        if (i > 0)
            connect(c4, stringf("S[%d]", i), stringf("s%d", i));
    }
    // a MUXCY without a DI port, as yosys writes an instance that leaves DI out
    CellInfo *muxcy = ctx->createCell(ctx->id("m"), id_MUXCY);
    muxcy->addInput(id_CI);
    muxcy->addInput(id_S);
    muxcy->addOutput(id_O);
    connect(muxcy, "CI", "mci");
    connect(muxcy, "S", "ms");
    connect(muxcy, "O", "mo");

    p.pack_constants();
    p.pack_carries();

    auto reads_ground = [&](const std::string &cell, const std::string &port) {
        NetInfo *net = ctx->cells.at(ctx->id(cell))->getPort(ctx->id(port));
        if (net == nullptr || net->driver.cell == nullptr)
            return false;
        NetInfo *lut_in = net->driver.cell->getPort(id_I0);
        return lut_in != nullptr && lut_in->name == ctx->id("$PACKER_GND_NET");
    };
    const std::string packed = "c4$split$muxcy0$PACKED_CARRY4$";
    for (int i = 0; i < 4; i++)
        EXPECT_TRUE(reads_ground(packed, stringf("DI%d", i))) << "DI" << i;
    EXPECT_TRUE(reads_ground(packed, "S0"));
    EXPECT_FALSE(reads_ground(packed, "S1"));
    EXPECT_TRUE(reads_ground("m$PACKED_CARRY4$", "DI0"));
}

// An enable that a DSP48E1 leaves open takes the constant Vivado gives it: VCC for CEAD, CED and CEP, so that ADREG,
// DREG and PREG load, and GND for the others.  An enable the netlist ties low stays low.
TEST_F(XilinxPackTest, open_dsp_enables_take_the_constant_vivado_gives_them)
{
    CellInfo *open = ctx->createCell(ctx->id("open"), id_DSP48E1);
    CellInfo *tied_low = ctx->createCell(ctx->id("tied_low"), id_DSP48E1);
    CellInfo *gnd = ctx->createCell(ctx->id("gnd"), id_GND);
    gnd->addOutput(id_G);
    NetInfo *low = ctx->createNet(ctx->id("low"));
    gnd->connectPort(id_G, low);
    const std::vector<IdString> high_when_open = {id_CEAD, id_CED, id_CEP};
    for (IdString ce : high_when_open) {
        tied_low->addInput(ce);
        tied_low->connectPort(ce, low);
    }

    XC7Packer p(ctx, xil);
    p.pack_constants();
    p.pack_dsps();

    // The constant of a pin: the net it is routed from, or the list of pins tied inside the tile that names it
    auto constant = [&](CellInfo *ci, IdString pin) -> std::string {
        NetInfo *net = ci->getPort(pin);
        if (net != nullptr)
            return net->name == ctx->id("$PACKER_VCC_NET") ? "VCC" : "GND";
        const std::string name = " " + pin.str(ctx) + " ";
        for (std::string c : {"VCC", "GND"}) {
            const std::string pins = str_or_default(ci->attrs, ctx->id("DSP_" + c + "_PINS"), "") + " ";
            if (pins.find(name) != std::string::npos)
                return c;
        }
        return "none";
    };
    for (IdString ce : high_when_open) {
        EXPECT_EQ(constant(open, ce), "VCC") << ce.str(ctx);
        EXPECT_EQ(constant(tied_low, ce), "GND") << ce.str(ctx);
    }
    for (IdString ce : {id_CEA1, id_CEA2, id_CEALUMODE, id_CEB1, id_CEB2, id_CEC, id_CECARRYIN, id_CECTRL, id_CEINMODE,
                        id_CEM})
        EXPECT_EQ(constant(open, ce), "GND") << ce.str(ctx);
}

// An open CE of a shift register reads GND, as Vivado ties it. One that the netlist ties high stays high, and the open
// WE of a LUT RAM stays open: Vivado leaves it high too.
TEST_F(XilinxPackTest, an_open_ce_of_a_shift_register_is_tied_low)
{
    CellInfo *vcc = ctx->createCell(ctx->id("vcc"), id_VCC);
    vcc->addOutput(ctx->id("P"));
    NetInfo *high = ctx->createNet(ctx->id("high"));
    vcc->connectPort(ctx->id("P"), high);
    const std::vector<std::string> srls = {"SRL16E", "SRLC16E", "SRLC32E"};
    for (const std::string &type : srls) {
        ctx->createCell(ctx->id(type + "_open"), ctx->id(type));
        CellInfo *tied_high = ctx->createCell(ctx->id(type + "_high"), ctx->id(type));
        tied_high->addInput(id_CE);
        tied_high->connectPort(id_CE, high);
    }
    CellInfo *ram = ctx->createCell(ctx->id("ram"), id_RAM64X1S);
    ram->addInput(id_WE);

    XC7Packer p(ctx, xil);
    p.pack_constants();
    for (const std::string &type : srls) {
        const NetInfo *open = ctx->cells.at(ctx->id(type + "_open"))->getPort(id_CE);
        const NetInfo *tied_high = ctx->cells.at(ctx->id(type + "_high"))->getPort(id_CE);
        ASSERT_NE(open, nullptr) << type;
        ASSERT_NE(tied_high, nullptr) << type;
        EXPECT_EQ(open->name, ctx->id("$PACKER_GND_NET")) << type;
        EXPECT_EQ(tied_high->name, ctx->id("$PACKER_VCC_NET")) << type;
    }
    EXPECT_EQ(ram->getPort(id_WE), nullptr);
}

// Two chained CARRY4s, as a netlist instantiates them: c0's CO[3] drives c1's CI.
static void make_carry4_chain(Context *ctx, XC7Packer &p, int length = 2)
{
    auto connect = [&](CellInfo *ci, const std::string &port, const std::string &net) {
        IdString name = ctx->id(net);
        ci->connectPort(ctx->id(port), ctx->nets.count(name) ? ctx->nets.at(name).get() : ctx->createNet(name));
    };
    for (int c = 0; c < length; c++) {
        CellInfo *c4 = p.create_cell(id_CARRY4, ctx->idf("c%d", c));
        connect(c4, c == 0 ? "CYINIT" : "CI", c == 0 ? "cin" : stringf("co%d", c - 1));
        for (int i = 0; i < 4; i++) {
            connect(c4, stringf("S[%d]", i), stringf("s%d", 4 * c + i));
            connect(c4, stringf("DI[%d]", i), stringf("di%d", 4 * c + i));
            connect(c4, stringf("O[%d]", i), stringf("o%d", 4 * c + i));
        }
        if (c + 1 < length)
            connect(c4, "CO[3]", stringf("co%d", c));
    }
}

// A CARRY4 and the next one up, the two sites a chain of two takes
static std::pair<BelId, BelId> two_chained_carry4_bels(Context *ctx)
{
    for (auto bel : ctx->getBels()) {
        if (ctx->getBelType(bel) != id_CARRY4)
            continue;
        Loc next = ctx->getBelLocation(bel);
        next.y -= 1;
        BelId above = ctx->getBelByLocation(next);
        if (above != BelId() && ctx->getBelType(above) == id_CARRY4)
            return std::make_pair(bel, above);
    }
    return std::make_pair(BelId(), BelId());
}

// pack_carries() splits a CARRY4 and packs it again: a BEL on either CARRY4 of
// a chain places the chain's root, and a CARRY4 with a BEL keeps its name, so
// that check_user_bels() finds it after placement.
TEST_F(XilinxPackTest, carry4_bel_places_its_chain)
{
    auto bels = two_chained_carry4_bels(ctx);
    ASSERT_NE(bels.first, BelId());
    XC7Packer p(ctx, xil);
    make_carry4_chain(ctx, p);
    ctx->cells.at(ctx->id("c1"))->attrs[id_BEL] = ctx->getBelName(bels.second).str(ctx);
    xil->resolve_user_bels();
    p.pack_constants();
    p.pack_carries();
    ASSERT_EQ(ctx->cells.count(ctx->id("c1")), 1u);
    const CellInfo *c1 = ctx->cells.at(ctx->id("c1")).get();
    EXPECT_EQ(c1->type, id_CARRY4);
    EXPECT_EQ(c1->attrs.count(id_BEL), 0u);
    EXPECT_EQ(xil->user_bels.count(c1->name), 1u);
    // c0 had no BEL, so it is the packer's own CARRY4 again, at the chain's root
    ASSERT_NE(c1->cluster, ClusterId());
    const CellInfo *root = ctx->cells.at(c1->cluster).get();
    EXPECT_NE(root, c1);
    EXPECT_EQ(root->attrs.at(id_BEL).as_string(), ctx->getBelName(bels.first).str(ctx));
    // c1's offset from the root, as the placer applies it, lands on c1's own BEL
    EXPECT_EQ(c1->constr_x, 0);
    EXPECT_TRUE(c1->constr_abs_z);
    Loc c1_loc = ctx->getBelLocation(bels.first);
    c1_loc.y += c1->constr_y;
    c1_loc.z = c1->constr_z;
    EXPECT_EQ(ctx->getBelByLocation(c1_loc), bels.second);
}

// BELs on two CARRY4s of one chain that do not put them one after the other
// cannot both hold: that is an error, not a chain placed by either.
TEST_F(XilinxPackTest, carry4_bels_that_break_their_chain_are_an_error)
{
    auto bels = two_chained_carry4_bels(ctx);
    ASSERT_NE(bels.first, BelId());
    XC7Packer p(ctx, xil);
    make_carry4_chain(ctx, p);
    ctx->cells.at(ctx->id("c0"))->attrs[id_BEL] = ctx->getBelName(bels.first).str(ctx);
    ctx->cells.at(ctx->id("c1"))->attrs[id_BEL] = ctx->getBelName(bels.first).str(ctx);
    xil->resolve_user_bels();
    p.pack_constants();
    EXPECT_THROW(p.pack_carries(), log_execution_error_exception);
}

// A BEL whose chain start exists can still leave a CARRY4 in the middle of the
// chain on a row with no CARRY4 (a clock-region row): that is an error, not a
// chain the placer skips.
TEST_F(XilinxPackTest, carry4_bel_whose_chain_crosses_a_row_without_carry4_is_an_error)
{
    const int length = 26;
    // c25's offset from the root is 26 rows: one row per CARRY4, plus one skipped after 25
    const int last_offset = (length - 1) + (length - 1) / 25;
    BelId last_bel;
    for (auto bel : ctx->getBels()) {
        if (ctx->getBelType(bel) != id_CARRY4)
            continue;
        Loc root = ctx->getBelLocation(bel);
        root.y += last_offset;
        if (ctx->getBelByLocation(root) == BelId())
            continue;
        bool hole = false;
        for (int c = 1; c < length - 1; c++) {
            Loc loc = ctx->getBelLocation(bel);
            loc.y += last_offset - (c + c / 25);
            hole |= ctx->getBelByLocation(loc) == BelId();
        }
        if (hole) {
            last_bel = bel;
            break;
        }
    }
    ASSERT_NE(last_bel, BelId());
    XC7Packer p(ctx, xil);
    make_carry4_chain(ctx, p, length);
    ctx->cells.at(ctx->idf("c%d", length - 1))->attrs[id_BEL] = ctx->getBelName(last_bel).str(ctx);
    xil->resolve_user_bels();
    p.pack_constants();
    EXPECT_THROW(p.pack_carries(), log_execution_error_exception);
}

// -o carry-both-slices=1: carry chains in either slice, and on the rows where the CARRY4s are
static void carry_chains_in_both_slices(Context *ctx)
{
    ctx->args.options.insert(
            std::make_pair(std::string("carry-both-slices"), po::variable_value(boost::any(std::string("1")), false)));
}

// A CARRY4 of the first or second slice whose next two rows down have (true) or have not (false) a CARRY4
// in that slice
static BelId carry4_with_rows_below(Context *ctx, bool second_slice, bool row1, bool row2)
{
    auto carry4_at = [&](Loc loc, int dy) {
        BelId bel = ctx->getBelByLocation(Loc(loc.x, loc.y + dy, loc.z));
        return bel != BelId() && ctx->getBelType(bel) == id_CARRY4;
    };
    for (auto bel : ctx->getBels()) {
        if (ctx->getBelType(bel) != id_CARRY4)
            continue;
        Loc loc = ctx->getBelLocation(bel);
        if ((loc.z >= 64) == second_slice && carry4_at(loc, 1) == row1 && carry4_at(loc, 2) == row2)
            return bel;
    }
    return BelId();
}

static BelId bel_rows_below(Context *ctx, BelId bel, int rows)
{
    Loc loc = ctx->getBelLocation(bel);
    loc.y += rows;
    return ctx->getBelByLocation(loc);
}

// With carry chains in both slices, a BEL in a tile's second slice places the
// chain there: the root gets the second slice's CARRY4 below it.
TEST_F(XilinxPackTest, carry4_bel_in_the_second_slice_places_its_chain_there)
{
    carry_chains_in_both_slices(ctx);
    BelId bel = carry4_with_rows_below(ctx, true, true, true);
    ASSERT_NE(bel, BelId());
    XC7Packer p(ctx, xil);
    make_carry4_chain(ctx, p);
    ctx->cells.at(ctx->id("c1"))->attrs[id_BEL] = ctx->getBelName(bel).str(ctx);
    xil->resolve_user_bels();
    p.pack_constants();
    p.pack_carries();
    const CellInfo *c1 = ctx->cells.at(ctx->id("c1")).get();
    ASSERT_NE(c1->cluster, ClusterId());
    const CellInfo *root = ctx->cells.at(c1->cluster).get();
    EXPECT_EQ(root->attrs.at(id_BEL).as_string(), ctx->getBelName(bel_rows_below(ctx, bel, 1)).str(ctx));
}

// With carry chains in both slices, the chain crosses a row without logic
// (HCLK, BRKH) wherever it falls: a BEL just above such a row puts the root
// below it, two rows down.
TEST_F(XilinxPackTest, carry4_bel_above_a_row_without_logic_places_its_chain_across_it)
{
    carry_chains_in_both_slices(ctx);
    BelId bel = carry4_with_rows_below(ctx, false, false, true);
    ASSERT_NE(bel, BelId());
    XC7Packer p(ctx, xil);
    make_carry4_chain(ctx, p);
    ctx->cells.at(ctx->id("c1"))->attrs[id_BEL] = ctx->getBelName(bel).str(ctx);
    xil->resolve_user_bels();
    p.pack_constants();
    p.pack_carries();
    const CellInfo *c1 = ctx->cells.at(ctx->id("c1")).get();
    ASSERT_NE(c1->cluster, ClusterId());
    const CellInfo *root = ctx->cells.at(c1->cluster).get();
    EXPECT_EQ(root->attrs.at(id_BEL).as_string(), ctx->getBelName(bel_rows_below(ctx, bel, 2)).str(ctx));
}

// A carry chain does not cross a hard block (two or more rows without a
// CARRY4: PCIe, the configuration centre, or the end of the column): a BEL
// that would need it is an error, in both slices too.
TEST_F(XilinxPackTest, carry4_bel_whose_chain_would_cross_a_hard_block_is_an_error)
{
    carry_chains_in_both_slices(ctx);
    BelId bel = carry4_with_rows_below(ctx, false, false, false);
    ASSERT_NE(bel, BelId());
    XC7Packer p(ctx, xil);
    make_carry4_chain(ctx, p);
    ctx->cells.at(ctx->id("c1"))->attrs[id_BEL] = ctx->getBelName(bel).str(ctx);
    xil->resolve_user_bels();
    p.pack_constants();
    EXPECT_THROW(p.pack_carries(), log_execution_error_exception);
}

// With carry chains in both slices, the placer puts block 1 of a chain on the
// next CARRY4 up the column: across a row without logic, but not across a hard
// block.
TEST_F(XilinxPackTest, carry_chain_crosses_a_row_without_logic_and_not_a_hard_block)
{
    carry_chains_in_both_slices(ctx);
    CellInfo *root = ctx->createCell(ctx->id("r"), id_CARRY4);
    root->cluster = root->name;
    root->constr_abs_z = true;
    root->constr_z = BEL_CARRY4;
    CellInfo *child = ctx->createCell(ctx->id("c"), id_CARRY4);
    child->cluster = root->name;
    child->constr_x = 0;
    child->constr_y = -1;
    child->constr_abs_z = true;
    child->constr_z = BEL_CARRY4;
    root->constr_children.push_back(child);
    // the top CARRY4 of a column below a hard block, and of one below a row without logic
    BelId below_block = BelId(), below_row = BelId();
    for (auto bel : ctx->getBels()) {
        if (ctx->getBelType(bel) != id_CARRY4 || ctx->getBelLocation(bel).z != BEL_CARRY4)
            continue;
        BelId up1 = bel_rows_below(ctx, bel, -1), up2 = bel_rows_below(ctx, bel, -2);
        bool c1 = up1 != BelId() && ctx->getBelType(up1) == id_CARRY4;
        bool c2 = up2 != BelId() && ctx->getBelType(up2) == id_CARRY4;
        bool more_above = false;
        for (int dy = 3; dy < 40 && !more_above; dy++) {
            BelId up = bel_rows_below(ctx, bel, -dy);
            more_above = up != BelId() && ctx->getBelType(up) == id_CARRY4;
        }
        if (!c1 && !c2 && more_above && below_block == BelId())
            below_block = bel;
        if (!c1 && c2 && below_row == BelId())
            below_row = bel;
    }
    ASSERT_NE(below_block, BelId());
    ASSERT_NE(below_row, BelId());
    std::vector<std::pair<CellInfo *, BelId>> placement;
    ASSERT_TRUE(xil->getClusterPlacement(root->cluster, below_row, placement));
    ASSERT_EQ(placement.size(), 2u);
    EXPECT_EQ(placement.at(1).second, bel_rows_below(ctx, below_row, -2));
    placement.clear();
    EXPECT_FALSE(xil->getClusterPlacement(root->cluster, below_block, placement));
}

// With carry chains in both slices, the offset of a block from its placed
// root is the row the placer gives it, not the packer's estimate: across a
// row without logic, two rows up for block 1.
TEST_F(XilinxPackTest, carry_chain_offset_follows_the_placed_root)
{
    carry_chains_in_both_slices(ctx);
    CellInfo *root = ctx->createCell(ctx->id("r"), id_CARRY4);
    root->cluster = root->name;
    root->constr_abs_z = true;
    root->constr_z = BEL_CARRY4;
    CellInfo *child = ctx->createCell(ctx->id("c"), id_CARRY4);
    child->cluster = root->name;
    child->constr_x = 0;
    child->constr_y = -1;
    child->constr_abs_z = true;
    child->constr_z = BEL_CARRY4;
    root->constr_children.push_back(child);
    BelId below_row = BelId();
    for (auto bel : ctx->getBels()) {
        if (ctx->getBelType(bel) != id_CARRY4 || ctx->getBelLocation(bel).z != BEL_CARRY4)
            continue;
        BelId up1 = bel_rows_below(ctx, bel, -1), up2 = bel_rows_below(ctx, bel, -2);
        bool c1 = up1 != BelId() && ctx->getBelType(up1) == id_CARRY4;
        bool c2 = up2 != BelId() && ctx->getBelType(up2) == id_CARRY4;
        if (!c1 && c2) {
            below_row = bel;
            break;
        }
    }
    ASSERT_NE(below_row, BelId());
    xil->index_carry4_runs();
    EXPECT_EQ(xil->getClusterOffset(child).y, -1);
    ctx->bindBel(below_row, root, STRENGTH_STRONG);
    EXPECT_EQ(xil->getClusterOffset(child).y, -2);
}

// Non-constant DI inputs with no single-load LUT take the slice bypass pin (AX/BX/CX/DX)
// via DI_BYPASS instead of creating buffer LUT1s, except position 0 when CYINIT uses AX.
TEST_F(XilinxPackTest, carry_di_bypass_avoids_buffer_luts)
{
    XC7Packer p(ctx, xil);
    make_carry4_chain(ctx, p, 1);
    p.pack_constants();
    p.pack_carries();
    int carry4s = 0, lut1s = 0;
    const CellInfo *packed = nullptr;
    for (auto &cell : ctx->cells) {
        if (cell.second->type == id_CARRY4) {
            carry4s++;
            packed = cell.second.get();
        } else if (cell.second->type == id_LUT1) {
            lut1s++;
        }
    }
    ASSERT_EQ(carry4s, 1);
    ASSERT_NE(packed, nullptr);
    // DI[1..3] bypass (bits 1,2,3); DI[0] cannot share AX with distinct CYINIT net "cin".
    EXPECT_EQ(int_or_default(packed->params, ctx->id("DI_BYPASS"), 0), 0b1110);
    // 4 S feedthrough LUT1s + 1 DI[0] feedthrough LUT1 (3 DI buffer LUT1s saved).
    EXPECT_EQ(lut1s, 5);
}

// A LUT6 driving S[1] is kept directly in the carry slice's 6LUT while DI[1] (even if constant)
// takes the bypass pin, avoiding an illegal 6LUT+5LUT pair.
TEST_F(XilinxPackTest, carry_s_keep_preserves_lut6_with_di_bypass)
{
    XC7Packer p(ctx, xil);
    p.pack_constants();
    NetInfo *gnd = ctx->nets.at(ctx->id("$PACKER_GND_NET")).get();
    CellInfo *c4 = p.create_cell(id_CARRY4, ctx->id("c0"));
    c4->connectPort(id_CYINIT, gnd);
    CellInfo *s1_lut = ctx->createCell(ctx->id("s1_lut6"), id_LUT6);
    s1_lut->params[id_INIT] = Property(0x123456789ABCDEF0ULL, 64);
    for (int i = 0; i < 6; i++) {
        IdString ip = ctx->idf("I%d", i);
        s1_lut->addInput(ip);
        s1_lut->connectPort(ip, ctx->createNet(ctx->idf("in%d", i)));
    }
    s1_lut->addOutput(id_O);
    NetInfo *s1_net = ctx->createNet(ctx->id("s1_out"));
    s1_lut->connectPort(id_O, s1_net);
    for (int i = 0; i < 4; i++) {
        c4->connectPort(ctx->idf("S[%d]", i), i == 1 ? s1_net : ctx->createNet(ctx->idf("s%d", i)));
        c4->connectPort(ctx->idf("DI[%d]", i), i == 1 ? gnd : ctx->createNet(ctx->idf("di%d", i)));
        c4->connectPort(ctx->idf("O[%d]", i), ctx->createNet(ctx->idf("o%d", i)));
    }
    p.pack_carries();
    ASSERT_TRUE(ctx->cells.count(ctx->id("s1_lut6")));
    const CellInfo *kept = ctx->cells.at(ctx->id("s1_lut6")).get();
    EXPECT_NE(kept->cluster, ClusterId());
    EXPECT_EQ(kept->constr_z, (1 << 4) | BEL_6LUT);
    const CellInfo *root = ctx->cells.at(kept->cluster).get();
    EXPECT_EQ(root->type, id_CARRY4);
    // DI[1] (constant GND) had to take bypass because s1_lut6 occupies A6.
    EXPECT_NE(int_or_default(root->params, ctx->id("DI_BYPASS"), 0) & (1 << 1), 0);
}

// With carry-co-out, a fabric load on CO[1] does not split the chain when O[1] is unread.
TEST_F(XilinxPackTest, carry_co_out_exposes_unused_sum_position)
{
    XC7Packer p(ctx, xil);
    p.pack_constants();
    make_carry4_chain(ctx, p, 1);
    CellInfo *c0 = ctx->cells.at(ctx->id("c0")).get();
    // Disconnect O[1] so position 1's output mux is free for CO[1]
    c0->disconnectPort(ctx->id("O[1]"));
    NetInfo *co1 = ctx->createNet(ctx->id("co1_tap"));
    c0->connectPort(ctx->id("CO[1]"), co1);
    CellInfo *sink = ctx->createCell(ctx->id("tap_sink"), id_LUT1);
    sink->params[id_INIT] = Property(0b10, 2);
    sink->addInput(id_I0);
    sink->addOutput(id_O);
    sink->connectPort(id_I0, co1);
    sink->connectPort(id_O, ctx->createNet(ctx->id("tap_o")));

    p.pack_carries();
    int carry4s = 0;
    const CellInfo *packed = nullptr;
    for (auto &cell : ctx->cells) {
        if (cell.second->type == id_CARRY4) {
            carry4s++;
            packed = cell.second.get();
        }
    }
    EXPECT_EQ(carry4s, 1);
    ASSERT_NE(packed, nullptr);
    EXPECT_EQ(packed->getPort(ctx->id("CO1")), co1);
    EXPECT_EQ(co1->driver.cell, packed);
}

// assign_cell_tags() populates cout_sigs for both unbracketed (CO0..CO3) and bracketed (CO[0]..CO[3])
// CARRY4 ports, and xc7_logic_tile_valid() catches output-mux conflicts between exposed CO[1] and a 5FF.
TEST_F(XilinxPackTest, carry_co_out_populated_in_tags_and_catches_outmux_conflict)
{
    XC7Packer p(ctx, xil);
    p.pack_constants();
    make_carry4_chain(ctx, p, 1);
    CellInfo *c0 = ctx->cells.at(ctx->id("c0")).get();
    c0->disconnectPort(ctx->id("O[1]"));
    NetInfo *co1 = ctx->createNet(ctx->id("co1_tap"));
    c0->connectPort(ctx->id("CO[1]"), co1);
    CellInfo *sink = ctx->createCell(ctx->id("tap_sink"), id_LUT1);
    sink->params[id_INIT] = Property(0b10, 2);
    sink->addInput(id_I0);
    sink->addOutput(id_O);
    sink->connectPort(id_I0, co1);
    sink->connectPort(id_O, ctx->createNet(ctx->id("tap_o")));

    p.pack_carries();
    CellInfo *packed = nullptr;
    for (auto &cell : ctx->cells)
        if (cell.second->type == id_CARRY4)
            packed = cell.second.get();
    ASSERT_NE(packed, nullptr);

    // Add a 5FF whose Q is used (claims position 1's OUTMUX) and a raw bracketed CARRY4 for tag check
    CellInfo *ff5 = ctx->createCell(ctx->id("conflict_ff5"), id_SLICE_FFX);
    ff5->addInput(id_CK);
    ff5->addInput(id_D);
    ff5->addOutput(id_Q);
    ff5->connectPort(id_CK, ctx->createNet(ctx->id("clk")));
    ff5->connectPort(id_D, ctx->createNet(ctx->id("ff5_d")));
    NetInfo *ff5_q = ctx->createNet(ctx->id("ff5_q"));
    ff5->connectPort(id_Q, ff5_q);
    CellInfo *ff5_sink = ctx->createCell(ctx->id("ff5_sink"), id_LUT1);
    ff5_sink->addInput(id_I0);
    ff5_sink->connectPort(id_I0, ff5_q);

    CellInfo *raw_c4 = p.create_cell(id_CARRY4, ctx->id("raw_bracketed_c4"));
    NetInfo *raw_co1 = ctx->createNet(ctx->id("raw_co1"));
    raw_c4->connectPort(ctx->id("CO[1]"), raw_co1);

    ctx->assignArchInfo();
    xil->assign_cell_tags();
    xil->cell_tags_set = true;

    EXPECT_EQ(xil->get_tags(packed)->carry.cout_sigs[1], co1);
    EXPECT_EQ(xil->get_tags(raw_c4)->carry.cout_sigs[1], raw_co1);

    // Find a logic tile CARRY4 bel and its same-slice position-1 5FF bel
    BelId c4_bel, ff5_bel;
    for (BelId bel : ctx->getBels()) {
        if (ctx->getBelType(bel) == id_CARRY4 && xil->is_logic_tile(bel)) {
            Loc l = ctx->getBelLocation(bel);
            int half = (l.z >> 4) >= 4 ? 1 : 0;
            Loc fl(l.x, l.y, ((half * 4 + 1) << 4) | BEL_FF2);
            BelId cand = ctx->getBelByLocation(fl);
            if (cand != BelId()) {
                c4_bel = bel;
                ff5_bel = cand;
                break;
            }
        }
    }
    ASSERT_NE(c4_bel, BelId());
    ASSERT_NE(ff5_bel, BelId());

    ctx->bindBel(c4_bel, packed, STRENGTH_WEAK);
    EXPECT_TRUE(ctx->isBelLocationValid(c4_bel));
    ctx->bindBel(ff5_bel, ff5, STRENGTH_WEAK);
    EXPECT_FALSE(ctx->isBelLocationValid(c4_bel));
}

// When a constrained site user in a BEL-pinned carry slice already requires the X input for a
// different net, pack_carries() falls back to a DI feedthrough LUT instead of DI_BYPASS.
TEST_F(XilinxPackTest, carry_di_bypass_falls_back_when_x_pin_is_constrained)
{
    XC7Packer p(ctx, xil);
    p.pack_constants();
    make_carry4_chain(ctx, p, 1);

    BelId c4_bel, ff1_bel;
    for (BelId bel : ctx->getBels()) {
        if (ctx->getBelType(bel) == id_CARRY4 && xil->is_logic_tile(bel)) {
            Loc l = ctx->getBelLocation(bel);
            int half = (l.z >> 4) >= 4 ? 1 : 0;
            Loc fl(l.x, l.y, ((half * 4 + 1) << 4) | BEL_FF);
            BelId cand = ctx->getBelByLocation(fl);
            if (cand != BelId()) {
                c4_bel = bel;
                ff1_bel = cand;
                break;
            }
        }
    }
    ASSERT_NE(c4_bel, BelId());
    ASSERT_NE(ff1_bel, BelId());

    CellInfo *c0 = ctx->cells.at(ctx->id("c0")).get();
    c0->attrs[id_BEL] = ctx->getBelName(c4_bel).str(ctx);

    // Constrained indirect FF at position 1 using BX for a different net than DI[1]
    CellInfo *ff = ctx->createCell(ctx->id("pinned_ff1"), id_FDRE);
    ff->addInput(id_C);
    ff->addInput(id_CE);
    ff->addInput(id_D);
    ff->addInput(id_R);
    ff->addOutput(id_Q);
    ff->connectPort(id_D, ctx->createNet(ctx->id("other_x_net")));
    ff->attrs[id_BEL] = ctx->getBelName(ff1_bel).str(ctx);

    p.pack_carries();
    ASSERT_TRUE(ctx->cells.count(ctx->id("c0")));
    const CellInfo *packed = ctx->cells.at(ctx->id("c0")).get();
    int bypass_mask = int_or_default(packed->params, ctx->id("DI_BYPASS"), 0);
    // Position 1 must NOT use DI_BYPASS because pinned_ff1 occupies BX; positions 2 and 3 still bypass.
    EXPECT_EQ(bypass_mask & (1 << 1), 0);
    EXPECT_NE(bypass_mask & (1 << 2), 0);
    EXPECT_NE(bypass_mask & (1 << 3), 0);
}

// When a constrained site user occupies position 1's output mux in a BEL-pinned carry slice,
// pack_carries() retains the dummy feed-out stage instead of exposing CO[1] directly.
TEST_F(XilinxPackTest, carry_co_out_falls_back_to_feedout_when_outmux_is_constrained)
{
    XC7Packer p(ctx, xil);
    p.pack_constants();

    BelId c4_bel, ff5_bel;
    for (BelId bel : ctx->getBels()) {
        if (ctx->getBelType(bel) == id_CARRY4 && xil->is_logic_tile(bel)) {
            Loc l = ctx->getBelLocation(bel);
            int half = (l.z >> 4) >= 4 ? 1 : 0;
            Loc fl(l.x, l.y, ((half * 4 + 1) << 4) | BEL_FF2);
            BelId cand = ctx->getBelByLocation(fl);
            if (cand != BelId()) {
                c4_bel = bel;
                ff5_bel = cand;
                break;
            }
        }
    }
    ASSERT_NE(c4_bel, BelId());
    ASSERT_NE(ff5_bel, BelId());

    // Build a 2-bit carry chain ending at position 1 with O[1] unused and CO[1] driving a fabric LUT
    NetInfo *cin = ctx->createNet(ctx->id("cin"));
    NetInfo *co0 = ctx->createNet(ctx->id("co0"));
    NetInfo *co1 = ctx->createNet(ctx->id("co1_fabric"));
    CellInfo *c4 = p.create_cell(id_CARRY4, ctx->id("c_pinned"));
    c4->attrs[id_BEL] = ctx->getBelName(c4_bel).str(ctx);
    c4->connectPort(id_CYINIT, cin);
    for (int i = 0; i < 4; i++) {
        c4->connectPort(ctx->idf("S[%d]", i), ctx->createNet(ctx->idf("s%d", i)));
        c4->connectPort(ctx->idf("DI[%d]", i), ctx->createNet(ctx->idf("di%d", i)));
    }
    c4->connectPort(ctx->id("O[0]"), ctx->createNet(ctx->id("o0")));
    c4->connectPort(ctx->id("CO[0]"), co0);
    c4->connectPort(ctx->id("CO[1]"), co1);

    CellInfo *sink = ctx->createCell(ctx->id("co1_sink"), id_LUT1);
    sink->params[id_INIT] = Property(0b10, 2);
    sink->addInput(id_I0);
    sink->addOutput(id_O);
    sink->connectPort(id_I0, co1);
    sink->connectPort(id_O, ctx->createNet(ctx->id("sink_o")));

    // Constrained 5FF at position 1 whose Q is used -> occupies position 1's OUTMUX
    CellInfo *ff5 = ctx->createCell(ctx->id("pinned_ff5"), id_FDRE);
    ff5->addInput(id_C);
    ff5->addInput(id_CE);
    ff5->addInput(id_D);
    ff5->addInput(id_R);
    ff5->addOutput(id_Q);
    NetInfo *ff5_q = ctx->createNet(ctx->id("pinned_ff5_q"));
    ff5->connectPort(id_Q, ff5_q);
    ff5->attrs[id_BEL] = ctx->getBelName(ff5_bel).str(ctx);
    CellInfo *ff5_sink = ctx->createCell(ctx->id("ff5_sink"), id_LUT1);
    ff5_sink->addInput(id_I0);
    ff5_sink->connectPort(id_I0, ff5_q);

    p.pack_carries();
    ASSERT_TRUE(ctx->cells.count(ctx->id("c_pinned")));
    const CellInfo *packed = ctx->cells.at(ctx->id("c_pinned")).get();
    // Because position 1's OUTMUX is occupied by pinned_ff5, CO1 must NOT be exposed directly;
    // the chain must split and feed co1_fabric out through a dummy feed-out stage (O2).
    EXPECT_EQ(packed->getPort(ctx->id("CO1")), nullptr);
    EXPECT_EQ(packed->getPort(ctx->id("O2")), co1);
}

// When both O[k] and CO[k] of a mid-chain carry bit have external fabric loads,
// the external CO[k] tap is recomputed via LUT3 (CO = S ? ~O : DI) so the carry
// spine stays unbroken in a single CARRY4 chain.
TEST_F(XilinxPackTest, carry_mid_chain_co_tap_recomputed_keeps_chain_unbroken)
{
    XC7Packer p(ctx, xil);
    p.pack_constants();
    make_carry4_chain(ctx, p, 2);
    CellInfo *c0 = ctx->cells.at(ctx->id("c0")).get();
    // Attach an external fabric reader to O[1] (so O[1] is used) AND to CO[1]
    NetInfo *o1 = c0->getPort(ctx->id("O[1]"));
    ASSERT_NE(o1, nullptr);
    CellInfo *sum_sink = ctx->createCell(ctx->id("sum1_sink"), id_LUT1);
    sum_sink->params[id_INIT] = Property(0b10, 2);
    sum_sink->addInput(id_I0);
    sum_sink->addOutput(id_O);
    sum_sink->connectPort(id_I0, o1);
    sum_sink->connectPort(id_O, ctx->createNet(ctx->id("sum1_o")));

    NetInfo *co1 = ctx->createNet(ctx->id("co1_mid_tap"));
    c0->connectPort(ctx->id("CO[1]"), co1);
    CellInfo *co_sink = ctx->createCell(ctx->id("co1_sink"), id_LUT1);
    co_sink->params[id_INIT] = Property(0b10, 2);
    co_sink->addInput(id_I0);
    co_sink->addOutput(id_O);
    co_sink->connectPort(id_I0, co1);
    co_sink->connectPort(id_O, ctx->createNet(ctx->id("co1_o")));

    p.pack_carries();

    // Must remain a single unbroken 2-CARRY4 chain (same cluster)
    std::vector<CellInfo *> c4s;
    for (auto &cell : ctx->cells)
        if (cell.second->type == id_CARRY4)
            c4s.push_back(cell.second.get());
    ASSERT_EQ(c4s.size(), 2u);
    EXPECT_NE(c4s[0]->cluster, ClusterId());
    EXPECT_EQ(c4s[0]->cluster, c4s[1]->cluster);

    // External CO[1] sink is now driven by a LUT3 computing S ? ~O : DI (INIT = 0b01110010)
    NetInfo *tap_net = co_sink->getPort(id_I0);
    ASSERT_NE(tap_net, nullptr);
    ASSERT_NE(tap_net->driver.cell, nullptr);
    EXPECT_EQ(tap_net->driver.cell->type, id_LUT3);
    const int64_t init = tap_net->driver.cell->params.at(id_INIT).as_int64();
    EXPECT_EQ(init, 0b01110010);
    // Verify all 8 truth-table combinations for I0=S, I1=O (sum), I2=DI => CO = S ? ~O : DI
    for (int di = 0; di <= 1; ++di) {
        for (int sum = 0; sum <= 1; ++sum) {
            for (int s = 0; s <= 1; ++s) {
                int idx = (di << 2) | (sum << 1) | s;
                int expected = s ? (1 - sum) : di;
                EXPECT_EQ((init >> idx) & 1, expected) << "di=" << di << " sum=" << sum << " s=" << s;
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Replication of a flip-flop whose sinks the placement spread apart (replicate.cc)

class XilinxReplicateTest : public XilinxPackTest
{
  protected:
    // A flip-flop whose Q drives the given net: a fabric source
    NetInfo *source_net(const char *name)
    {
        CellInfo *src = ctx->createCell(ctx->idf("%s_src", name), id_FDRE);
        for (auto p : {id_C, id_CE, id_D, id_R})
            src->addInput(p);
        src->addOutput(id_Q);
        NetInfo *net = ctx->createNet(ctx->id(name));
        src->connectPort(id_Q, net);
        return net;
    }
    // A packed flip-flop fed by a fabric net
    CellInfo *packed_ff(const char *name, NetInfo *d)
    {
        CellInfo *ff = ctx->createCell(ctx->id(name), id_SLICE_FFX);
        for (auto p : {id_D, id_CK, id_CE, id_SR})
            ff->addInput(p);
        ff->addOutput(id_Q);
        ff->attrs[id_X_ORIG_TYPE] = Property("FDRE");
        ff->connectPort(id_D, d);
        ff->connectPort(id_CK, clk);
        ff->connectPort(id_Q, ctx->createNet(ctx->idf("%s_q", name)));
        return ff;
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
    void setup_nets()
    {
        clk = ctx->createNet(ctx->id("clk"));
        n1 = source_net("n1");
    }
    NetInfo *clk = nullptr, *n1 = nullptr;
};

TEST_F(XilinxReplicateTest, spread_flip_flop_is_split_towards_its_far_sinks)
{
    setup_nets();
    // the flip-flop, flagged as a merge of three
    CellInfo *ff = packed_ff("ff", n1);
    ff->attrs[ctx->id("MERGED_EQUIV")] = Property("ffb;ffc");
    NetInfo *q = ff->getPort(id_Q);
    // eight LUT sinks: four beside the flip-flop, four 120 tiles away
    BelId home = logic_bel("SLICE_X0Y0.AFF");
    ASSERT_NE(home, BelId());
    Loc hl = ctx->getBelLocation(home);
    std::vector<CellInfo *> sinks;
    for (int i = 0; i < 8; i++) {
        CellInfo *lut = ctx->createCell(ctx->idf("sink%d", i), id_SLICE_LUTX);
        lut->addInput(id_A1);
        lut->addOutput(id_O6);
        lut->connectPort(id_A1, q);
        lut->connectPort(id_O6, ctx->createNet(ctx->idf("sink%d_o", i)));
        sinks.push_back(lut);
    }
    ctx->assignArchInfo();
    xil->assign_cell_tags();
    xil->cell_tags_set = true;
    ctx->bindBel(home, ff, STRENGTH_WEAK);
    // a free LUT bel in a logic tile at or after (x, y)
    auto lut_bel_near = [&](int x, int y) {
        for (int dy = 0; dy < 40; dy++)
            for (int dx = 0; dx < 40; dx++) {
                for (BelId bel : ctx->getBelsByTile(x + dx, y + dy)) {
                    if (ctx->getBelType(bel) == id_SLICE_LUTX && ctx->checkBelAvail(bel) && xil->is_logic_tile(bel))
                        return bel;
                }
            }
        return BelId();
    };
    // the far group as far right as this (small) die allows
    const int far_x = std::min(hl.x + 120, ctx->getGridDimX() - 45);
    ASSERT_GT(far_x, hl.x + 40);
    for (int i = 0; i < 8; i++) {
        BelId b = lut_bel_near(i < 4 ? hl.x : far_x, hl.y + 2 * i);
        ASSERT_NE(b, BelId()) << i;
        ctx->bindBel(b, sinks[i], STRENGTH_WEAK);
    }

    ctx->args.options.insert(
            std::make_pair(std::string("replicate"), po::variable_value(boost::any(std::string("on")), false)));
    xil->replicate_merged_ffs();

    CellInfo *copy = ctx->cells.count(ctx->id("ff$dup1")) ? ctx->cells.at(ctx->id("ff$dup1")).get() : nullptr;
    ASSERT_NE(copy, nullptr);
    EXPECT_EQ(copy->type, id_SLICE_FFX);
    EXPECT_EQ(copy->getPort(id_D), n1);
    EXPECT_EQ(copy->getPort(id_CK), clk);
    EXPECT_EQ(copy->attrs.count(ctx->id("MERGED_EQUIV")), size_t(0));
    ASSERT_NE(copy->bel, BelId());
    Loc cl = ctx->getBelLocation(copy->bel);
    EXPECT_GT(cl.x, (hl.x + far_x) / 2); // placed by the far group
    // the far sinks read the copy, the near ones the original
    int far_on_copy = 0, near_on_orig = 0;
    for (int i = 0; i < 8; i++) {
        NetInfo *d = sinks[i]->getPort(id_A1);
        if (i >= 4 && d == copy->getPort(id_Q))
            far_on_copy++;
        if (i < 4 && d == q)
            near_on_orig++;
    }
    EXPECT_EQ(far_on_copy, 4);
    EXPECT_EQ(near_on_orig, 4);
    EXPECT_TRUE(ctx->isBelLocationValid(copy->bel));
}

// A port q of the standard and direction (I input, O output, B bidirectional) on a package pin, with its buffer as
// yosys leaves it.
static void create_port(Context *ctx, const char *pin, const char *iostandard, char direction)
{
    const char *port_type = direction == 'I' ? "$nextpnr_ibuf" : direction == 'O' ? "$nextpnr_obuf" : "$nextpnr_iobuf";
    const IdString buf_type = direction == 'I' ? id_IBUF : direction == 'O' ? id_OBUF : id_IOBUF;
    const IdString pad_port = direction == 'I' ? id_I : direction == 'O' ? id_O : id_IO;
    CellInfo *port = ctx->createCell(ctx->id("q"), ctx->id(port_type));
    CellInfo *buf = ctx->createCell(ctx->id("buf"), buf_type);
    NetInfo *net = ctx->createNet(ctx->id("q"));
    if (direction != 'O') {
        port->addOutput(id_O);
        port->connectPort(id_O, net);
    }
    if (direction != 'I')
        port->addInput(id_I);
    if (direction == 'O')
        port->connectPort(id_I, net);
    buf->addInput(id_I);
    buf->addInput(id_T);
    buf->addOutput(id_O);
    if (direction == 'B')
        buf->addInout(id_IO);
    buf->connectPort(pad_port, net);
    port->attrs[id_PACKAGE_PIN] = std::string(pin);
    port->attrs[id_IOSTANDARD] = std::string(iostandard);
}

// What packing that port says: nothing, or the error.
static std::string pack_port(const char *device, const char *pin, const char *iostandard, char direction)
{
    init_share_dirname();
    ArchArgs args;
    args.device = device;
    Context ctx(args);
    ctx.uarch->init(&ctx);
    ctx.late_init();
    create_port(&ctx, pin, iostandard, direction);
    std::ostringstream errors;
    log_streams.push_back(std::make_pair(&errors, LogLevel::ERROR_MSG));
    XC7Packer p(&ctx, reinterpret_cast<XilinxImpl *>(ctx.uarch.get()));
    p.pack_constants();
    try {
        p.pack_io();
    } catch (log_execution_error_exception &) {
    }
    log_streams.pop_back();
    return errors.str();
}

// B13 is on a high-range bank. These were built without a drive or an input buffer, and nothing said so.
TEST(XilinxIoStandardTest, a_standard_a_high_range_bank_cannot_write_is_an_error)
{
    const char *hr = "xc7a50tcsg324-1";
    EXPECT_EQ(pack_port(hr, "B13", "PCI33_3", 'O'),
              "ERROR: unsupported IO standard PCI33_3 for port q, an output on a high range bank\n");
    EXPECT_EQ(pack_port(hr, "B13", "HSTL_I_12", 'I'),
              "ERROR: unsupported IO standard HSTL_I_12 for port q, an input on a high range bank\n");
    EXPECT_EQ(pack_port(hr, "B13", "SSTL18_I", 'B'),
              "ERROR: unsupported IO standard SSTL18_I for port q, bidirectional on a high range bank\n");
    EXPECT_EQ(pack_port(hr, "B13", "LVCMOS17", 'I'),
              "ERROR: unsupported IO standard LVCMOS17 for port q, an input on a high range bank\n");
    EXPECT_EQ(pack_port(hr, "B13", "SSTL18_I", 'O'), "");
    EXPECT_EQ(pack_port(hr, "B13", "SSTL18_II", 'B'), "");
    EXPECT_EQ(pack_port(hr, "B13", "lvcmos33", 'B'), "");
}

// U2 is on a high-performance bank.
TEST(XilinxIoStandardTest, a_standard_a_high_performance_bank_cannot_write_is_an_error)
{
    const char *hp = "xc7k160tffg676-2";
    EXPECT_EQ(pack_port(hp, "U2", "HSTL_I", 'O'),
              "ERROR: unsupported IO standard HSTL_I for port q, an output on a high performance bank\n");
    EXPECT_EQ(pack_port(hp, "U2", "SSTL18_II", 'B'),
              "ERROR: unsupported IO standard SSTL18_II for port q, bidirectional on a high performance bank\n");
    EXPECT_EQ(pack_port(hp, "U2", "LVDCI_18", 'O'),
              "ERROR: unsupported IO standard LVDCI_18 for port q, an output on a high performance bank\n");
    EXPECT_EQ(pack_port(hp, "U2", "HSTL_I", 'I'), "");
    EXPECT_EQ(pack_port(hp, "U2", "SSTL15_T_DCI", 'B'), "");
}

// An IDELAYCTRL serves the I/ODELAYs of its IODELAY_GROUP, and one with another REFCLK serves another group. The
// two groups each get a copy in every clock region that holds a delay of theirs.
class XilinxK325tIdelayctrlTest : public XilinxPackTestK325t
{
  protected:
    // The input buffer bels of two different clock regions
    void pick_io_bels()
    {
        for (BelId bel : ctx->getBels()) {
            if (ctx->getBelType(bel) != id_IOB33_INBUF_EN)
                continue;
            SiteIndex site = pack().get_ioctrl_site(bel);
            bool is_new = true;
            for (BelId seen : io_bels)
                is_new = is_new && !(pack().get_ioctrl_site(seen) == site);
            if (is_new)
                io_bels.push_back(bel);
            if (io_bels.size() == 2)
                break;
        }
        ASSERT_EQ(io_bels.size(), 2u);
        for (BelId bel : ctx->getBels())
            if (ctx->getBelType(bel) == id_IDELAYE2_IDELAYE2)
                delay_bels.push_back(bel);
        ASSERT_GE(delay_bels.size(), 4u);
    }

    XC7Packer &pack()
    {
        if (!packer)
            packer = std::make_unique<XC7Packer>(ctx, xil);
        return *packer;
    }

    CellInfo *make_ctrl(const std::string &name, const std::string &refclk, const char *group)
    {
        CellInfo *ci = ctx->createCell(ctx->id(name), id_IDELAYCTRL);
        ci->addInput(id_REFCLK);
        ci->addInput(id_RST);
        ci->addOutput(id_RDY);
        NetInfo *net = ctx->nets.count(ctx->id(refclk)) ? ctx->nets.at(ctx->id(refclk)).get()
                                                         : ctx->createNet(ctx->id(refclk));
        ci->connectPort(id_REFCLK, net);
        if (group != nullptr)
            ci->attrs[ctx->id("IODELAY_GROUP")] = std::string(group);
        return ci;
    }

    CellInfo *make_delay(const std::string &name, BelId io_bel, BelId delay_bel, const char *group)
    {
        CellInfo *ci = ctx->createCell(ctx->id(name), id_IDELAYE2_IDELAYE2);
        ci->attrs[id_X_IO_BEL] = ctx->getBelName(io_bel).str(ctx);
        if (group != nullptr)
            ci->attrs[ctx->id("IODELAY_GROUP")] = std::string(group);
        ctx->bindBel(delay_bel, ci, STRENGTH_LOCKED);
        return ci;
    }

    // The REFCLK net of the IDELAYCTRL that ended up in the clock region of io_bel
    NetInfo *refclk_serving(BelId io_bel)
    {
        BelId idelayctrl_bel = xil->get_site_bel(pack().get_ioctrl_site(io_bel), id_IDELAYCTRL);
        CellInfo *ci = ctx->getBoundBelCell(idelayctrl_bel);
        return ci == nullptr ? nullptr : ci->getPort(id_REFCLK);
    }

    std::vector<BelId> io_bels, delay_bels;
    std::unique_ptr<XC7Packer> packer;
};

TEST_F(XilinxK325tIdelayctrlTest, groups_with_different_refclks_each_serve_their_own_delays)
{
    pick_io_bels();
    make_ctrl("ctrl_ddr", "refclk_ddr", "ddr");
    make_ctrl("ctrl_eth", "refclk_eth", nullptr);
    make_delay("dly_ddr", io_bels[0], delay_bels[0], "ddr");
    make_delay("dly_eth", io_bels[1], delay_bels[1], nullptr);

    pack().pack_idelayctrl();

    EXPECT_EQ(refclk_serving(io_bels[0]), ctx->nets.at(ctx->id("refclk_ddr")).get());
    EXPECT_EQ(refclk_serving(io_bels[1]), ctx->nets.at(ctx->id("refclk_eth")).get());
}

TEST_F(XilinxK325tIdelayctrlTest, one_group_keeps_a_copy_in_every_region_with_a_delay)
{
    pick_io_bels();
    make_ctrl("ctrl_a", "refclk_a", "g");
    make_ctrl("ctrl_b", "refclk_a", "g");
    make_delay("dly_0", io_bels[0], delay_bels[0], "g");
    make_delay("dly_1", io_bels[1], delay_bels[1], "g");

    pack().pack_idelayctrl();

    EXPECT_EQ(refclk_serving(io_bels[0]), ctx->nets.at(ctx->id("refclk_a")).get());
    EXPECT_EQ(refclk_serving(io_bels[1]), ctx->nets.at(ctx->id("refclk_a")).get());
}

TEST_F(XilinxK325tIdelayctrlTest, two_refclks_in_one_group_are_an_error)
{
    pick_io_bels();
    make_ctrl("ctrl_a", "refclk_a", "g");
    make_ctrl("ctrl_b", "refclk_b", "g");
    make_delay("dly_0", io_bels[0], delay_bels[0], "g");
    EXPECT_THROW(pack().pack_idelayctrl(), log_execution_error_exception);
}

TEST_F(XilinxK325tIdelayctrlTest, two_refclks_without_a_group_are_an_error)
{
    pick_io_bels();
    make_ctrl("ctrl_a", "refclk_a", nullptr);
    make_ctrl("ctrl_b", "refclk_b", nullptr);
    make_delay("dly_0", io_bels[0], delay_bels[0], nullptr);
    EXPECT_THROW(pack().pack_idelayctrl(), log_execution_error_exception);
}

TEST_F(XilinxK325tIdelayctrlTest, two_groups_in_one_clock_region_are_an_error)
{
    pick_io_bels();
    make_ctrl("ctrl_a", "refclk_a", "a");
    make_ctrl("ctrl_b", "refclk_b", "b");
    make_delay("dly_a", io_bels[0], delay_bels[0], "a");
    make_delay("dly_b", io_bels[0], delay_bels[1], "b");
    EXPECT_THROW(pack().pack_idelayctrl(), log_execution_error_exception);
}

TEST_F(XilinxK325tIdelayctrlTest, two_groups_with_one_refclk_share_a_clock_region)
{
    pick_io_bels();
    make_ctrl("ctrl_a", "refclk", "a");
    make_ctrl("ctrl_none", "refclk", nullptr);
    make_delay("dly_a", io_bels[0], delay_bels[0], "a");
    make_delay("dly_none", io_bels[0], delay_bels[1], nullptr);
    make_delay("dly_none_2", io_bels[1], delay_bels[2], nullptr);

    pack().pack_idelayctrl();

    EXPECT_EQ(refclk_serving(io_bels[0]), ctx->nets.at(ctx->id("refclk")).get());
    EXPECT_EQ(refclk_serving(io_bels[1]), ctx->nets.at(ctx->id("refclk")).get());
}

TEST_F(XilinxK325tIdelayctrlTest, a_lone_idelayctrl_does_not_serve_a_delay_of_another_group)
{
    pick_io_bels();
    make_ctrl("ctrl", "refclk", "a");
    make_delay("dly", io_bels[0], delay_bels[0], "b");
    EXPECT_THROW(pack().pack_idelayctrl(), log_execution_error_exception);
}

TEST_F(XilinxK325tIdelayctrlTest, a_lone_idelayctrl_serves_a_delay_without_a_group)
{
    pick_io_bels();
    make_ctrl("ctrl", "refclk", "a");
    make_delay("dly", io_bels[0], delay_bels[0], nullptr);

    pack().pack_idelayctrl();

    EXPECT_EQ(refclk_serving(io_bels[0]), ctx->nets.at(ctx->id("refclk")).get());
}

TEST_F(XilinxK325tIdelayctrlTest, a_lone_idelayctrl_without_a_group_serves_a_delay_of_a_group)
{
    pick_io_bels();
    make_ctrl("ctrl", "refclk", nullptr);
    make_delay("dly", io_bels[0], delay_bels[0], "b");

    pack().pack_idelayctrl();

    EXPECT_EQ(refclk_serving(io_bels[0]), ctx->nets.at(ctx->id("refclk")).get());
}

TEST_F(XilinxK325tIdelayctrlTest, a_delay_of_a_group_nothing_serves_is_an_error)
{
    pick_io_bels();
    make_ctrl("ctrl_a", "refclk_a", "a");
    make_ctrl("ctrl_b", "refclk_b", "b");
    make_delay("dly", io_bels[0], delay_bels[0], "c");
    EXPECT_THROW(pack().pack_idelayctrl(), log_execution_error_exception);
}

// The kintex7 site types came without BUFR and BUFMRCE, so a chipdb of the family had no bel for either.
TEST_F(XilinxPackTestK325t, has_bufr_and_bufmrce_bels)
{
    int bufrs = 0, bufmrces = 0;
    for (BelId bel : ctx->getBels()) {
        bufrs += ctx->getBelType(bel) == id_BUFR_BUFR;
        bufmrces += ctx->getBelType(bel) == id_BUFMRCE;
    }
    EXPECT_EQ(bufrs, 40);
    EXPECT_EQ(bufmrces, 20);
}

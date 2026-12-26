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
#include <vector>
#include "command.h"
#include "gtest/gtest.h"
#include "nextpnr.h"
#include "uarch/xilinx/pack.h"
#include "uarch/xilinx/xilinx.h"

#define HIMBAECHEL_CONSTIDS "uarch/xilinx/constids.inc"
#include "himbaechel_constids.h"

USING_NEXTPNR_NAMESPACE

// A clock used on its falling edge. The chipdb stores every sequential arc of a slice flip-flop, a LUT-RAM and a
// block RAM as rising; the cell keeps the inversion in a parameter (IS_C_INVERTED, IS_WCLK_INVERTED,
// IS_CLKARDCLK_INVERTED, IS_CLKBWRCLK_INVERTED), which the packer sets from an FD*_1 or from an inverter in
// front of the clock port. The timing analyser gives a path between opposite edges half a period, so the arcs
// of such a cell have to say falling.
class XilinxClockEdgeTest : public ::testing::Test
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

    // The timing index and the cell tags, as after packing.
    void assign_timing()
    {
        ctx->assignArchInfo();
        xil->assign_cell_tags();
    }

    // The edges of the sequential arcs of a port on the clock port of that exact name. The two halves of a RAMB36
    // have clock ports of their own (CLKARDCLKL and CLKARDCLKU, CLKBWRCLKL and CLKBWRCLKU), each with its own
    // arcs. Empty when the port has none.
    std::vector<ClockEdge> edges(const CellInfo *cell, IdString port, IdString clock)
    {
        std::vector<ClockEdge> found;
        int count = 0;
        ctx->getPortTimingClass(cell, port, count);
        for (int i = 0; i < count; i++) {
            const TimingClockingInfo info = ctx->getPortClockingInfo(cell, port, i);
            const bool on_this_clock = info.clock_port == clock;
            if (on_this_clock)
                found.push_back(info.edge);
        }
        return found;
    }

    // Every arc of the port on that clock has the edge, and there is at least one.
    void expect_edge(const CellInfo *cell, const char *port, const char *clock, ClockEdge edge)
    {
        const std::vector<ClockEdge> found = edges(cell, ctx->id(port), ctx->id(clock));
        EXPECT_FALSE(found.empty()) << ctx->nameOf(cell) << "." << port << " has no arc on " << clock;
        for (ClockEdge e : found)
            EXPECT_EQ(e, edge) << ctx->nameOf(cell) << "." << port << " on " << clock;
    }

    // Every arc of the cell on that clock, whatever its port, has the edge, and there is at least one: a half of a
    // RAMB36 whose arcs are missing or on the other edge fails here.
    void expect_clock_edge(const CellInfo *cell, const char *clock, ClockEdge edge)
    {
        int arcs = 0;
        for (const auto &port : cell->ports) {
            for (ClockEdge e : edges(cell, port.first, ctx->id(clock))) {
                EXPECT_EQ(e, edge) << ctx->nameOf(cell) << "." << port.first.c_str(ctx) << " on " << clock;
                arcs++;
            }
        }
        EXPECT_GT(arcs, 0) << ctx->nameOf(cell) << " has no arc on " << clock;
    }

    CellInfo *packed_ff(const char *name, bool clock_inverted)
    {
        CellInfo *ff = ctx->createCell(ctx->id(name), id_SLICE_FFX);
        for (IdString p : {id_D, id_CK, id_CE, id_SR})
            ff->addInput(p);
        ff->addOutput(id_Q);
        ff->params[id_IS_C_INVERTED] = Property(clock_inverted ? 1 : 0, 1);
        return ff;
    }

    CellInfo *packed_lutram(const char *name, bool clock_inverted)
    {
        CellInfo *lut = ctx->createCell(ctx->id(name), id_SLICE_LUTX);
        for (const char *p :
             {"A1", "A2", "A3", "A4", "A5", "A6", "WA1", "WA2", "WA3", "WA4", "WA5", "WA6", "DI1", "CLK", "WE"})
            lut->addInput(ctx->id(p));
        lut->addOutput(id_O6);
        lut->attrs[id_X_LUT_AS_DRAM] = Property(1, 1);
        lut->params[id_IS_WCLK_INVERTED] = Property(clock_inverted ? 1 : 0, 1);
        return lut;
    }

    // A packed true-dual-port block RAM, WRITE_FIRST on both ports: of type RAMB18E1_RAMB18E1 (ports CLKARDCLK,
    // CLKBWRCLK) or RAMB36E1_RAMB36E1 (ports CLKARDCLKL/U, CLKBWRCLKL/U). On a RAMB36 the data ports are timed on
    // the lower half's clock, and the write enables of the upper half (WEAU0, WEBWEU0) on the upper half's.
    CellInfo *packed_bram(const char *name, bool ramb36, bool a_inverted, bool b_inverted)
    {
        CellInfo *ram = ctx->createCell(ctx->id(name), ramb36 ? id_RAMB36E1_RAMB36E1 : id_RAMB18E1_RAMB18E1);
        const std::vector<std::string> clocks =
                ramb36 ? std::vector<std::string>{"CLKARDCLKL", "CLKARDCLKU", "CLKBWRCLKL", "CLKBWRCLKU"}
                       : std::vector<std::string>{"CLKARDCLK", "CLKBWRCLK"};
        for (const std::string &c : clocks)
            ram->addInput(ctx->id(c));
        for (const char *p : {"DIADI0", "DIBDI0"})
            ram->addInput(ctx->id(p));
        const std::vector<std::string> write_enables =
                ramb36 ? std::vector<std::string>{"WEAL0", "WEAU0", "WEBWEL0", "WEBWEU0"}
                       : std::vector<std::string>{"WEA0", "WEBWE0"};
        for (const std::string &p : write_enables)
            ram->addInput(ctx->id(p));
        for (const char *p : {"DOADO0", "DOBDO0"})
            ram->addOutput(ctx->id(p));
        const int width = ramb36 ? 36 : 18;
        for (const char *p : {"READ_WIDTH_A", "READ_WIDTH_B", "WRITE_WIDTH_A", "WRITE_WIDTH_B"})
            ram->params[ctx->id(p)] = Property(width);
        ram->params[ctx->id("WRITE_MODE_A")] = Property("WRITE_FIRST");
        ram->params[ctx->id("WRITE_MODE_B")] = Property("WRITE_FIRST");
        ram->params[ctx->id("IS_CLKARDCLK_INVERTED")] = Property(a_inverted ? 1 : 0, 1);
        ram->params[ctx->id("IS_CLKBWRCLK_INVERTED")] = Property(b_inverted ? 1 : 0, 1);
        return ram;
    }

    // An inverter as yosys leaves it, from clk to a net of its own.
    CellInfo *inverter(const char *name, NetInfo *in, NetInfo *out)
    {
        CellInfo *inv = ctx->createCell(ctx->id(name), id_INV);
        inv->addInput(id_I);
        inv->addOutput(id_O);
        inv->connectPort(id_I, in);
        inv->connectPort(id_O, out);
        return inv;
    }

    // A RAMB18E1 as yosys emits it for a 1024 x 16 memory with both ports on one clock.
    CellInfo *yosys_ramb18(const char *name)
    {
        CellInfo *ram = ctx->createCell(ctx->id(name), id_RAMB18E1);
        for (int i = 0; i < 14; i++) {
            ram->addInput(ctx->idf("ADDRARDADDR[%d]", i));
            ram->addInput(ctx->idf("ADDRBWRADDR[%d]", i));
        }
        for (int i = 0; i < 16; i++) {
            ram->addInput(ctx->idf("DIADI[%d]", i));
            ram->addInput(ctx->idf("DIBDI[%d]", i));
            ram->addOutput(ctx->idf("DOADO[%d]", i));
            ram->addOutput(ctx->idf("DOBDO[%d]", i));
        }
        for (int i = 0; i < 2; i++) {
            ram->addInput(ctx->idf("DIPADIP[%d]", i));
            ram->addInput(ctx->idf("DIPBDIP[%d]", i));
            ram->addOutput(ctx->idf("DOPADOP[%d]", i));
            ram->addOutput(ctx->idf("DOPBDOP[%d]", i));
            ram->addInput(ctx->idf("WEA[%d]", i));
        }
        for (int i = 0; i < 4; i++)
            ram->addInput(ctx->idf("WEBWE[%d]", i));
        for (const char *p : {"CLKARDCLK", "CLKBWRCLK", "ENARDEN", "ENBWREN", "REGCEAREGCE", "REGCEB", "RSTRAMARSTRAM",
                              "RSTRAMB", "RSTREGARSTREG", "RSTREGB"})
            ram->addInput(ctx->id(p));
        ram->params[ctx->id("RAM_MODE")] = Property("TDP");
        for (const char *p : {"READ_WIDTH_A", "READ_WIDTH_B", "WRITE_WIDTH_A", "WRITE_WIDTH_B"})
            ram->params[ctx->id(p)] = Property(18);
        return ram;
    }

    // A RAMB36E1 with the ports yosys gives it, in true dual port mode and 36 bits wide on both ports.
    CellInfo *yosys_ramb36(const char *name)
    {
        CellInfo *ram = ctx->createCell(ctx->id(name), id_RAMB36E1);
        for (int i = 0; i < 16; i++) {
            ram->addInput(ctx->idf("ADDRARDADDR[%d]", i));
            ram->addInput(ctx->idf("ADDRBWRADDR[%d]", i));
        }
        for (int i = 0; i < 32; i++) {
            ram->addInput(ctx->idf("DIADI[%d]", i));
            ram->addInput(ctx->idf("DIBDI[%d]", i));
            ram->addOutput(ctx->idf("DOADO[%d]", i));
            ram->addOutput(ctx->idf("DOBDO[%d]", i));
        }
        for (int i = 0; i < 4; i++) {
            ram->addInput(ctx->idf("DIPADIP[%d]", i));
            ram->addInput(ctx->idf("DIPBDIP[%d]", i));
            ram->addOutput(ctx->idf("DOPADOP[%d]", i));
            ram->addOutput(ctx->idf("DOPBDOP[%d]", i));
            ram->addInput(ctx->idf("WEA[%d]", i));
        }
        for (int i = 0; i < 8; i++)
            ram->addInput(ctx->idf("WEBWE[%d]", i));
        for (const char *p : {"CLKARDCLK", "CLKBWRCLK", "ENARDEN", "ENBWREN", "REGCEAREGCE", "REGCEB", "RSTRAMARSTRAM",
                              "RSTRAMB", "RSTREGARSTREG", "RSTREGB"})
            ram->addInput(ctx->id(p));
        ram->params[ctx->id("RAM_MODE")] = Property("TDP");
        for (const char *p : {"READ_WIDTH_A", "READ_WIDTH_B", "WRITE_WIDTH_A", "WRITE_WIDTH_B"})
            ram->params[ctx->id(p)] = Property(36);
        return ram;
    }

    ArchArgs chipArgs;
    Context *ctx;
    XilinxImpl *xil;
};

TEST_F(XilinxClockEdgeTest, a_flip_flop_with_is_c_inverted_is_timed_on_the_falling_edge)
{
    CellInfo *rise = packed_ff("rise", false);
    CellInfo *fall = packed_ff("fall", true);
    assign_timing();
    for (const char *port : {"D", "CE", "SR", "Q"}) {
        expect_edge(rise, port, "CK", RISING_EDGE);
        expect_edge(fall, port, "CK", FALLING_EDGE);
    }
}

TEST_F(XilinxClockEdgeTest, a_lut_ram_with_is_wclk_inverted_is_timed_on_the_falling_edge)
{
    CellInfo *rise = packed_lutram("rise", false);
    CellInfo *fall = packed_lutram("fall", true);
    assign_timing();
    // the write (data, address, enable) and the clock to out of the memory
    for (const char *port : {"DI1", "WA1", "WE", "O6"}) {
        expect_edge(rise, port, "CLK", RISING_EDGE);
        expect_edge(fall, port, "CLK", FALLING_EDGE);
    }
}

TEST_F(XilinxClockEdgeTest, ramb36_registered_b_changes_only_b_clock_to_output)
{
    CellInfo *plain = yosys_ramb36("plain");
    CellInfo *registered = yosys_ramb36("registered");
    auto clock = [&](const char *name) {
        NetInfo *net = ctx->createNet(ctx->id(name));
        CellInfo *buf = ctx->createCell(ctx->idf("buf_%s", name), id_BUFG);
        buf->addInput(id_I);
        buf->addOutput(id_O);
        buf->connectPort(id_O, net);
        return net;
    };
    NetInfo *a = clock("a");
    NetInfo *b = clock("b");
    for (CellInfo *ram : {plain, registered}) {
        for (const char *p : {"READ_WIDTH_A", "READ_WIDTH_B", "WRITE_WIDTH_A", "WRITE_WIDTH_B"})
            ram->params[ctx->id(p)] = Property(18);
        ram->params[ctx->id("WRITE_MODE_A")] = Property("READ_FIRST");
        ram->params[ctx->id("WRITE_MODE_B")] = Property("READ_FIRST");
        ram->params[id_DOB_REG] = Property(ram == registered ? 1 : 0, 1);
        ram->connectPort(id_CLKARDCLK, a);
        ram->connectPort(id_CLKBWRCLK, b);
    }
    XC7Packer p(ctx, xil);
    p.pack_constants();
    p.pack_bram();
    assign_timing();
    for (const char *pin : {"DOBDO0", "DOPBDOP0", "DOADO0", "DOPADOP0"}) {
        const bool port_b = std::string(pin) == "DOBDO0" || std::string(pin) == "DOPBDOP0";
        const auto port = ctx->id(pin);
        for (CellInfo *ram : {plain, registered}) {
            int clocks = 0;
            ASSERT_EQ(ctx->getPortTimingClass(ram, port, clocks), TMG_REGISTER_OUTPUT);
            ASSERT_EQ(clocks, 1);
            expect_edge(ram, pin, port_b ? "CLKBWRCLKL" : "CLKARDCLKL", RISING_EDGE);
        }
        const auto baseline = ctx->getPortClockingInfo(plain, port, 0).clockToQ.maxDelay();
        const auto actual = ctx->getPortClockingInfo(registered, port, 0).clockToQ.maxDelay();
        if (port_b) {
            EXPECT_GT(actual, 0);
            EXPECT_LT(actual, baseline);
        } else {
            EXPECT_EQ(actual, baseline);
        }
    }
}

TEST_F(XilinxClockEdgeTest, a_block_ram_takes_the_edge_of_each_port_clock)
{
    // A port and the clock port it is timed on, by its exact name, and whether that is port B's clock. On a
    // RAMB36 each of the four clock ports has a port of its own here.
    struct Arc
    {
        const char *port;
        const char *clock;
        bool port_b;
    };
    const std::vector<Arc> ramb18_arcs = {{"DIADI0", "CLKARDCLK", false}, {"WEA0", "CLKARDCLK", false},
                                          {"DOADO0", "CLKARDCLK", false}, {"DIBDI0", "CLKBWRCLK", true},
                                          {"WEBWE0", "CLKBWRCLK", true},  {"DOBDO0", "CLKBWRCLK", true}};
    const std::vector<Arc> ramb36_arcs = {{"DIADI0", "CLKARDCLKL", false}, {"WEAL0", "CLKARDCLKL", false},
                                          {"DOADO0", "CLKARDCLKL", false}, {"WEAU0", "CLKARDCLKU", false},
                                          {"DIBDI0", "CLKBWRCLKL", true},  {"WEBWEL0", "CLKBWRCLKL", true},
                                          {"DOBDO0", "CLKBWRCLKL", true},  {"WEBWEU0", "CLKBWRCLKU", true}};
    for (bool ramb36 : {false, true}) {
        CellInfo *none = packed_bram(ramb36 ? "ram36_none" : "ram18_none", ramb36, false, false);
        CellInfo *a = packed_bram(ramb36 ? "ram36_a" : "ram18_a", ramb36, true, false);
        CellInfo *b = packed_bram(ramb36 ? "ram36_b" : "ram18_b", ramb36, false, true);
        CellInfo *both = packed_bram(ramb36 ? "ram36_both" : "ram18_both", ramb36, true, true);
        assign_timing();
        for (CellInfo *ram : {none, a, b, both}) {
            const bool a_inverted = ram == a || ram == both;
            const bool b_inverted = ram == b || ram == both;
            for (const Arc &arc : ramb36 ? ramb36_arcs : ramb18_arcs) {
                const bool inverted = arc.port_b ? b_inverted : a_inverted;
                expect_edge(ram, arc.port, arc.clock, inverted ? FALLING_EDGE : RISING_EDGE);
            }
        }
    }
}

TEST_F(XilinxClockEdgeTest, an_inverter_on_the_clocks_of_a_block_ram_is_folded_and_the_ram_timed_on_the_falling_edge)
{
    NetInfo *clk = ctx->createNet(ctx->id("clk"));
    NetInfo *clk_n = ctx->createNet(ctx->id("clk_n"));
    inverter("inv", clk, clk_n);
    CellInfo *ram = yosys_ramb18("ram");
    ram->connectPort(id_CLKARDCLK, clk_n);
    ram->connectPort(id_CLKBWRCLK, clk_n);

    XC7Packer p(ctx, xil);
    p.pack_constants();
    p.pack_inverters();
    // the inverter had no other load: it is gone, and the RAM takes clk with both port clocks inverted
    EXPECT_EQ(ctx->cells.count(ctx->id("inv")), size_t(0));
    EXPECT_EQ(ram->getPort(id_CLKARDCLK), clk);
    EXPECT_EQ(ram->getPort(id_CLKBWRCLK), clk);
    EXPECT_EQ(int_or_default(ram->params, ctx->id("IS_CLKARDCLK_INVERTED"), 0), 1);
    EXPECT_EQ(int_or_default(ram->params, ctx->id("IS_CLKBWRCLK_INVERTED"), 0), 1);

    p.pack_bram();
    ASSERT_EQ(ram->type, id_RAMB18E1_RAMB18E1);
    assign_timing();
    for (const char *port : {"DIADI0", "DOADO0"})
        expect_edge(ram, port, "CLKARDCLK", FALLING_EDGE);
    for (const char *port : {"DIBDI0", "DOBDO0"})
        expect_edge(ram, port, "CLKBWRCLK", FALLING_EDGE);
}

TEST_F(XilinxClockEdgeTest, an_inverter_on_a_port_clock_of_a_ramb36_is_folded_and_both_halves_timed_on_its_edge)
{
    // ram_a has an inverter in front of CLKARDCLK and port B on clk, ram_b the other way round. A clock buffer
    // drives clk: pack_constants ties a clock port on a net with no driver to a constant.
    NetInfo *clk = ctx->createNet(ctx->id("clk"));
    CellInfo *bufg = ctx->createCell(ctx->id("bufg"), id_BUFG);
    bufg->addInput(id_I);
    bufg->addOutput(id_O);
    bufg->connectPort(id_O, clk);
    NetInfo *clk_na = ctx->createNet(ctx->id("clk_na"));
    NetInfo *clk_nb = ctx->createNet(ctx->id("clk_nb"));
    inverter("inv_a", clk, clk_na);
    inverter("inv_b", clk, clk_nb);
    CellInfo *ram_a = yosys_ramb36("ram_a");
    ram_a->connectPort(id_CLKARDCLK, clk_na);
    ram_a->connectPort(id_CLKBWRCLK, clk);
    CellInfo *ram_b = yosys_ramb36("ram_b");
    ram_b->connectPort(id_CLKARDCLK, clk);
    ram_b->connectPort(id_CLKBWRCLK, clk_nb);

    XC7Packer p(ctx, xil);
    p.pack_constants();
    p.pack_inverters();
    // neither inverter had another load: both are gone
    EXPECT_EQ(ctx->cells.count(ctx->id("inv_a")), size_t(0));
    EXPECT_EQ(ctx->cells.count(ctx->id("inv_b")), size_t(0));

    p.pack_bram();
    for (CellInfo *ram : {ram_a, ram_b}) {
        ASSERT_EQ(ram->type, id_RAMB36E1_RAMB36E1);
        // both halves take clk, and the packed cell keeps the inversion of the port that had the inverter
        for (const char *port : {"CLKARDCLKL", "CLKARDCLKU", "CLKBWRCLKL", "CLKBWRCLKU"})
            EXPECT_EQ(ram->getPort(ctx->id(port)), clk) << ctx->nameOf(ram) << "." << port;
        const bool a_inverted = ram == ram_a;
        EXPECT_EQ(int_or_default(ram->params, ctx->id("IS_CLKARDCLK_INVERTED"), 0), a_inverted ? 1 : 0);
        EXPECT_EQ(int_or_default(ram->params, ctx->id("IS_CLKBWRCLK_INVERTED"), 0), a_inverted ? 0 : 1);
    }
    assign_timing();
    for (CellInfo *ram : {ram_a, ram_b}) {
        const bool a_inverted = ram == ram_a;
        const ClockEdge edge_a = a_inverted ? FALLING_EDGE : RISING_EDGE;
        const ClockEdge edge_b = a_inverted ? RISING_EDGE : FALLING_EDGE;
        expect_clock_edge(ram, "CLKARDCLKL", edge_a);
        expect_clock_edge(ram, "CLKARDCLKU", edge_a);
        expect_clock_edge(ram, "CLKBWRCLKL", edge_b);
        expect_clock_edge(ram, "CLKBWRCLKU", edge_b);
    }
}

TEST_F(XilinxClockEdgeTest, an_inverter_with_other_loads_stays_and_the_block_ram_is_still_timed_on_the_falling_edge)
{
    NetInfo *clk = ctx->createNet(ctx->id("clk"));
    NetInfo *clk_n = ctx->createNet(ctx->id("clk_n"));
    inverter("inv", clk, clk_n);
    CellInfo *ram = yosys_ramb18("ram");
    ram->connectPort(id_CLKARDCLK, clk_n);
    // a flip-flop data input also reads the inverted clock
    CellInfo *ff = ctx->createCell(ctx->id("ff"), id_FDRE);
    for (IdString p : {id_C, id_D, id_CE, id_R})
        ff->addInput(p);
    ff->addOutput(id_Q);
    ff->connectPort(id_D, clk_n);

    XC7Packer p(ctx, xil);
    p.pack_constants();
    p.pack_inverters();
    // the inverter keeps its other load, as a LUT1
    ASSERT_EQ(ctx->cells.count(ctx->id("inv")), size_t(1));
    EXPECT_EQ(ctx->cells.at(ctx->id("inv"))->type, id_LUT1);
    EXPECT_EQ(ff->getPort(id_D), clk_n);
    EXPECT_EQ(ram->getPort(id_CLKARDCLK), clk);
    EXPECT_EQ(int_or_default(ram->params, ctx->id("IS_CLKARDCLK_INVERTED"), 0), 1);

    p.pack_bram();
    assign_timing();
    expect_edge(ram, "DOADO0", "CLKARDCLK", FALLING_EDGE);
}

TEST_F(XilinxClockEdgeTest, an_inverter_on_a_lut_ram_write_clock_is_folded_and_the_lut_ram_timed_on_the_falling_edge)
{
    NetInfo *clk = ctx->createNet(ctx->id("clk"));
    NetInfo *clk_n = ctx->createNet(ctx->id("clk_n"));
    inverter("inv", clk, clk_n);
    // a RAM32M, as yosys emits a 32 x 8 memory
    CellInfo *ram = ctx->createCell(ctx->id("ram"), id_RAM32M);
    for (char port = 'A'; port <= 'D'; port++) {
        for (int i = 0; i < 5; i++)
            ram->addInput(ctx->idf("ADDR%c[%d]", port, i));
        for (int i = 0; i < 2; i++) {
            ram->addInput(ctx->idf("DI%c[%d]", port, i));
            ram->addOutput(ctx->idf("DO%c[%d]", port, i));
            ram->connectPort(ctx->idf("DO%c[%d]", port, i), ctx->createNet(ctx->idf("do_%c%d", port, i)));
        }
    }
    ram->addInput(id_WE);
    ram->addInput(id_WCLK);
    ram->connectPort(id_WE, ctx->createNet(ctx->id("we")));
    ram->connectPort(id_WCLK, clk_n);

    XC7Packer p(ctx, xil);
    p.pack_constants();
    p.pack_inverters();
    EXPECT_EQ(ctx->cells.count(ctx->id("inv")), size_t(0));
    EXPECT_EQ(ram->getPort(id_WCLK), clk);
    EXPECT_EQ(int_or_default(ram->params, id_IS_WCLK_INVERTED, 0), 1);

    p.pack_dram();
    std::vector<CellInfo *> luts;
    for (auto &cell : ctx->cells) {
        CellInfo *ci = cell.second.get();
        const bool is_lut_ram = ci->type == id_SLICE_LUTX && ci->attrs.count(id_X_LUT_AS_DRAM);
        if (is_lut_ram)
            luts.push_back(ci);
    }
    ASSERT_EQ(luts.size(), size_t(8));
    assign_timing();
    int read_on_o6 = 0;
    for (CellInfo *lut : luts) {
        EXPECT_EQ(lut->getPort(id_CLK), clk);
        EXPECT_EQ(int_or_default(lut->params, id_IS_WCLK_INVERTED, 0), 1);
        // the write, and the clock to out of the LUTs that read on O6
        expect_edge(lut, "WE", "CLK", FALLING_EDGE);
        const bool reads_on_o6 = lut->getPort(id_O6) != nullptr;
        if (reads_on_o6) {
            expect_edge(lut, "O6", "CLK", FALLING_EDGE);
            read_on_o6++;
        }
    }
    EXPECT_GT(read_on_o6, 0);
}

TEST_F(XilinxClockEdgeTest, an_fdre_1_is_packed_with_is_c_inverted_and_timed_on_the_falling_edge)
{
    NetInfo *clk = ctx->createNet(ctx->id("clk"));
    NetInfo *clk_n = ctx->createNet(ctx->id("clk_n"));
    CellInfo *fall = ctx->createCell(ctx->id("fall"), id_FDRE_1);
    // an inverter in front of an FDRE_1 is the rising edge again
    CellInfo *rise = ctx->createCell(ctx->id("rise"), id_FDRE_1);
    for (CellInfo *ff : {fall, rise}) {
        for (IdString p : {id_C, id_D, id_CE, id_R})
            ff->addInput(p);
        ff->addOutput(id_Q);
    }
    fall->connectPort(id_C, clk);
    inverter("inv", clk, clk_n);
    rise->connectPort(id_C, clk_n);

    XC7Packer p(ctx, xil);
    p.pack_constants();
    p.pack_inverters();
    EXPECT_EQ(rise->type, id_FDRE);
    EXPECT_EQ(rise->getPort(id_C), clk);
    EXPECT_EQ(ctx->cells.count(ctx->id("inv")), size_t(0));
    p.pack_ffs();
    ASSERT_EQ(fall->type, id_SLICE_FFX);
    ASSERT_EQ(rise->type, id_SLICE_FFX);
    EXPECT_EQ(int_or_default(fall->params, id_IS_C_INVERTED, 0), 1);
    EXPECT_EQ(int_or_default(rise->params, id_IS_C_INVERTED, 0), 0);
    EXPECT_EQ(fall->getPort(id_CK), clk);
    EXPECT_EQ(rise->getPort(id_CK), clk);
    assign_timing();
    for (const char *port : {"D", "Q"}) {
        expect_edge(fall, port, "CK", FALLING_EDGE);
        expect_edge(rise, port, "CK", RISING_EDGE);
    }
}

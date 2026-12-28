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
#include "timing.h"
#include "uarch/xilinx/pack.h"
#include "uarch/xilinx/xilinx.h"
#define HIMBAECHEL_CONSTIDS "uarch/xilinx/constids.inc"
#include "himbaechel_constids.h"
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

USING_NEXTPNR_NAMESPACE

static int process_id()
{
#ifdef _WIN32
    return _getpid();
#else
    return getpid();
#endif
}

// create_clock in the XDC reader, on a Context of the xc7a50t with a net clk to constrain
class XilinxXdcTest : public ::testing::Test
{
  protected:
    virtual void SetUp()
    {
        init_share_dirname();
        chipArgs.device = "xc7a50tcsg324-1";
        ctx = new Context(chipArgs);
        ctx->uarch->init(ctx);
        ctx->late_init();
        clk = ctx->createNet(ctx->id("clk"));
    }

    virtual void TearDown()
    {
        std::remove(filename.c_str());
        delete ctx;
    }

    // Reads the constraints from a file, as -o xdc= does
    void parse(const std::string &constraints)
    {
        {
            std::ofstream out(filename);
            out << constraints;
        }
        static_cast<XilinxImpl *>(ctx->uarch.get())->parse_xdc(filename);
    }

    ArchArgs chipArgs;
    Context *ctx;
    NetInfo *clk;
    // one file per process: a test binary of another build may run at the same time
    const std::string filename = ::testing::TempDir() + "nextpnr_xdc_test_" + std::to_string(process_id()) + ".xdc";
};

// A negative period was applied to the net, and the timing analysis overflowed on N-1 periods of a multicycle path
TEST_F(XilinxXdcTest, a_negative_clock_period_is_an_error)
{
    EXPECT_THROW(parse("create_clock -period -10.000 [get_nets clk]\n"), log_execution_error_exception);
    EXPECT_EQ(clk->clkconstr.get(), nullptr);
}

TEST_F(XilinxXdcTest, a_clock_period_of_zero_is_an_error)
{
    EXPECT_THROW(parse("create_clock -period 0 [get_nets clk]\n"), log_execution_error_exception);
    EXPECT_EQ(clk->clkconstr.get(), nullptr);
}

// std::stod reads "nan" and "inf" as numbers, and converting either to a delay was undefined
TEST_F(XilinxXdcTest, a_clock_period_of_nan_is_an_error)
{
    EXPECT_THROW(parse("create_clock -period nan [get_nets clk]\n"), log_execution_error_exception);
    EXPECT_EQ(clk->clkconstr.get(), nullptr);
}

TEST_F(XilinxXdcTest, an_infinite_clock_period_is_an_error)
{
    EXPECT_THROW(parse("create_clock -period inf [get_nets clk]\n"), log_execution_error_exception);
    EXPECT_EQ(clk->clkconstr.get(), nullptr);
}

TEST_F(XilinxXdcTest, a_positive_clock_period_constrains_the_net)
{
    parse("create_clock -period 10.000 [get_nets clk]\n");
    ASSERT_NE(clk->clkconstr.get(), nullptr);
    EXPECT_EQ(clk->clkconstr->period.minDelay(), 10000);
    EXPECT_EQ(clk->clkconstr->high.minDelay(), 5000);
    EXPECT_EQ(clk->clkconstr->low.minDelay(), 5000);
}

// A backslash at the end of a line continues the command on the next line, as Tcl and Vivado read it. Each line was
// a command of its own: the first one took the backslash as its target. A message names the line a command starts on.
TEST_F(XilinxXdcTest, a_backslash_continues_the_command_on_the_next_line)
{
    CellInfo *a = ctx->createCell(ctx->id("a"), ctx->id("$nextpnr_ibuf"));
    std::ostringstream warnings;
    log_streams.push_back(std::make_pair(&warnings, LogLevel::WARNING_MSG));
    EXPECT_NO_THROW(parse("create_clock -period 10.000 \\\n"
                          "    [get_nets clk]\n"
                          "set_property -dict {PACKAGE_PIN E3 \\\r\n"
                          "    IOSTANDARD LVCMOS33} \\\r\n"
                          "    [get_ports a]\n"
                          "\n"
                          "no_such_command \\\n"
                          "    x\n"));
    log_streams.pop_back();
    ASSERT_NE(clk->clkconstr.get(), nullptr);
    EXPECT_EQ(clk->clkconstr->period.minDelay(), 10000);
    EXPECT_EQ(a->attrs.at(ctx->id("PACKAGE_PIN")).as_string(), "E3");
    EXPECT_EQ(a->attrs.at(ctx->id("IOSTANDARD")).as_string(), "LVCMOS33");
    EXPECT_NE(warnings.str().find("ignoring unsupported XDC command 'no_such_command' (on line 7)"), std::string::npos)
            << warnings.str();
}

TEST_F(XilinxXdcTest, a_backslash_on_the_last_line_ends_the_command)
{
    EXPECT_NO_THROW(parse("create_clock -period 8.000 [get_nets clk] \\\n"));
    ASSERT_NE(clk->clkconstr.get(), nullptr);
    EXPECT_EQ(clk->clkconstr->period.minDelay(), 8000);
}

// A backslash at the end of a comment makes the next line comment too, also after a ';' and on a continued command:
// Vivado does not apply it. The reader cut the comment first, never saw the backslash, and took the next line for a
// command.
TEST_F(XilinxXdcTest, a_comment_that_ends_in_a_backslash_goes_on_to_the_next_line)
{
    NetInfo *clk2 = ctx->createNet(ctx->id("clk2"));
    NetInfo *clk3 = ctx->createNet(ctx->id("clk3"));
    std::ostringstream warnings;
    log_streams.push_back(std::make_pair(&warnings, LogLevel::WARNING_MSG));
    bool threw = false;
    try {
        parse("# 100 MHz \\\n"
              "create_clock -period 5.000 [get_nets clk]\n"
              "create_clock -period 8.000 \\\n"
              "    [get_nets clk2] ;# 125 MHz \\\r\n"
              "create_clock -period 6.000 [get_nets clk]\r\n"
              "create_clock -period 10.000 [get_nets clk3]\n"
              "no_such_command\n");
    } catch (const log_execution_error_exception &) {
        threw = true;
    }
    log_streams.pop_back();
    EXPECT_FALSE(threw) << warnings.str();
    EXPECT_EQ(clk->clkconstr.get(), nullptr);
    ASSERT_NE(clk2->clkconstr.get(), nullptr);
    EXPECT_EQ(clk2->clkconstr->period.minDelay(), 8000);
    ASSERT_NE(clk3->clkconstr.get(), nullptr);
    EXPECT_EQ(clk3->clkconstr->period.minDelay(), 10000);
    EXPECT_NE(warnings.str().find("ignoring unsupported XDC command 'no_such_command' (on line 7)"), std::string::npos)
            << warnings.str();
}

// A backslash before a # escapes it. The reader cuts the line at that #, and the backslash it left at the end of the
// line joined the next command to this one. Vivado reads the two lines as two commands.
TEST_F(XilinxXdcTest, an_escaped_hash_does_not_continue_the_line)
{
    ctx->createCell(ctx->id("a"), ctx->id("$nextpnr_ibuf"));
    std::ostringstream warnings;
    log_streams.push_back(std::make_pair(&warnings, LogLevel::WARNING_MSG));
    bool threw = false;
    try {
        parse("set_property IOSTANDARD LVCMOS33 [get_ports a\\#1]\n"
              "create_clock -period 10.000 [get_nets clk]\n");
    } catch (const log_execution_error_exception &) {
        threw = true;
    }
    log_streams.pop_back();
    EXPECT_FALSE(threw) << warnings.str();
    ASSERT_NE(clk->clkconstr.get(), nullptr);
    EXPECT_EQ(clk->clkconstr->period.minDelay(), 10000);
}

// Vivado takes any backslash at the end of a line as a continuation, also where Tcl reads an escaped backslash (the
// second of two) or a backslash (the last character of the file): the line after "set dir C:\\boards\\" is part of
// that command, the line after a comment that ends that way is comment, and the last command is read without its
// backslash.
TEST_F(XilinxXdcTest, any_backslash_at_the_end_of_a_line_continues_it_as_in_vivado)
{
    NetInfo *clk2 = ctx->createNet(ctx->id("clk2"));
    NetInfo *clk3 = ctx->createNet(ctx->id("clk3"));
    std::ostringstream warnings;
    log_streams.push_back(std::make_pair(&warnings, LogLevel::WARNING_MSG));
    bool threw = false;
    try {
        parse("set dir C:\\\\boards\\\\\n"
              "create_clock -period 5.000 [get_nets clk2]\n"
              "# in C:\\\\boards\\\\\n"
              "create_clock -period 6.000 [get_nets clk3]\n"
              "create_clock -period 10.000 [get_nets clk] \\");
    } catch (const log_execution_error_exception &) {
        threw = true;
    }
    log_streams.pop_back();
    EXPECT_FALSE(threw) << warnings.str();
    EXPECT_EQ(clk2->clkconstr.get(), nullptr);
    EXPECT_EQ(clk3->clkconstr.get(), nullptr);
    ASSERT_NE(clk->clkconstr.get(), nullptr);
    EXPECT_EQ(clk->clkconstr->period.minDelay(), 10000);
}

// The backslash, the newline and the spaces and tabs that start the next line are one space, also inside braces, as
// Tcl and Vivado read them. The reader kept the indentation: a value split over two lines was another value than on
// one line.
TEST_F(XilinxXdcTest, a_continued_line_loses_its_indentation)
{
    CellInfo *lut = ctx->createCell(ctx->id("lut"), ctx->id("LUT2"));
    parse("set_property LOCK_PINS {I0:A6\\\n"
          "    \tI1:A5} [get_cells lut]\n");
    EXPECT_EQ(lut->attrs.at(ctx->id("LOCK_PINS")).as_string(), "I0:A6 I1:A5");
}

// Vivado's PULLUP/PULLDOWN/KEEPER TRUE on a port: the pull resistor the bitstream writer reads
// from PULLTYPE. Without it, an open-drain bus with no external pull-up (I2C) floated.
TEST_F(XilinxXdcTest, pullup_true_selects_the_pull_up)
{
    CellInfo *sda = ctx->createCell(ctx->id("sda"), ctx->id("$nextpnr_iobuf"));
    parse("set_property PULLUP TRUE [get_ports sda]\n");
    ASSERT_EQ(sda->attrs.count(ctx->id("PULLTYPE")), 1U);
    EXPECT_EQ(sda->attrs.at(ctx->id("PULLTYPE")).as_string(), "PULLUP");
}

TEST_F(XilinxXdcTest, pulldown_and_keeper_in_a_dict_select_their_pull)
{
    CellInfo *a = ctx->createCell(ctx->id("a"), ctx->id("$nextpnr_ibuf"));
    CellInfo *b = ctx->createCell(ctx->id("b"), ctx->id("$nextpnr_ibuf"));
    parse("set_property -dict {PULLDOWN true IOSTANDARD LVCMOS33} [get_ports a]\n"
          "set_property KEEPER 1 [get_ports b]\n");
    EXPECT_EQ(a->attrs.at(ctx->id("PULLTYPE")).as_string(), "PULLDOWN");
    EXPECT_EQ(a->attrs.at(ctx->id("IOSTANDARD")).as_string(), "LVCMOS33");
    EXPECT_EQ(b->attrs.at(ctx->id("PULLTYPE")).as_string(), "KEEPER");
}

TEST_F(XilinxXdcTest, pullup_false_leaves_no_pull)
{
    CellInfo *sda = ctx->createCell(ctx->id("sda"), ctx->id("$nextpnr_iobuf"));
    parse("set_property PULLUP FALSE [get_ports sda]\n");
    EXPECT_EQ(sda->attrs.count(ctx->id("PULLTYPE")), 0U);
}

TEST_F(XilinxXdcTest, pullup_true_and_pulltype_pullup_agree)
{
    CellInfo *sda = ctx->createCell(ctx->id("sda"), ctx->id("$nextpnr_iobuf"));
    parse("set_property PULLUP TRUE [get_ports sda]\n"
          "set_property PULLTYPE PULLUP [get_ports sda]\n");
    EXPECT_EQ(sda->attrs.at(ctx->id("PULLTYPE")).as_string(), "PULLUP");
}

TEST_F(XilinxXdcTest, two_different_pulls_are_an_error)
{
    ctx->createCell(ctx->id("sda"), ctx->id("$nextpnr_iobuf"));
    EXPECT_THROW(parse("set_property PULLTYPE PULLDOWN [get_ports sda]\n"
                       "set_property PULLUP TRUE [get_ports sda]\n"),
                 log_execution_error_exception);
}

TEST_F(XilinxXdcTest, lowercase_pulltype_conflicts_with_pullup_true)
{
    CellInfo *sda = ctx->createCell(ctx->id("sda"), ctx->id("$nextpnr_iobuf"));
    EXPECT_THROW(parse("set_property pulltype PULLDOWN [get_ports sda]\n"
                       "set_property PULLUP TRUE [get_ports sda]\n"),
                 log_execution_error_exception);
    ASSERT_EQ(sda->attrs.count(ctx->id("PULLTYPE")), 1U);
    EXPECT_EQ(sda->attrs.at(ctx->id("PULLTYPE")).as_string(), "PULLDOWN");
}

TEST_F(XilinxXdcTest, quoted_and_braced_pulltype_agree_with_pullup_true)
{
    CellInfo *a = ctx->createCell(ctx->id("a"), ctx->id("$nextpnr_iobuf"));
    CellInfo *b = ctx->createCell(ctx->id("b"), ctx->id("$nextpnr_iobuf"));
    parse("set_property PULLUP TRUE [get_ports a]\n"
          "set_property PULLTYPE \"pullup\" [get_ports a]\n"
          "set_property pulltype {PULLUP} [get_ports b]\n"
          "set_property PULLUP TRUE [get_ports b]\n");
    EXPECT_EQ(a->attrs.at(ctx->id("PULLTYPE")).as_string(), "PULLUP");
    EXPECT_EQ(b->attrs.at(ctx->id("PULLTYPE")).as_string(), "PULLUP");
}

TEST_F(XilinxXdcTest, conflicting_pulltype_does_not_overwrite_existing_pull)
{
    CellInfo *sda = ctx->createCell(ctx->id("sda"), ctx->id("$nextpnr_iobuf"));
    EXPECT_THROW(parse("set_property PULLUP TRUE [get_ports sda]\n"
                       "set_property PULLTYPE PULLDOWN [get_ports sda]\n"),
                 log_execution_error_exception);
    ASSERT_EQ(sda->attrs.count(ctx->id("PULLTYPE")), 1U);
    EXPECT_EQ(sda->attrs.at(ctx->id("PULLTYPE")).as_string(), "PULLUP");
}

// Vivado reads {TRUE}, "TRUE" and TRUE as one value. A value that kept its braces or quotes read as another
// one: DIFF_TERM {TRUE} as false, so the pair had no termination; PACKAGE_PIN "E3" as a package pin named "E3".
TEST_F(XilinxXdcTest, braced_quoted_and_bare_values_are_the_same_value)
{
    const std::vector<std::string> ports = {"braced", "quoted", "bare", "in_a_dict"};
    for (const std::string &port : ports)
        ctx->createCell(ctx->id(port), ctx->id("$nextpnr_ibuf"));
    parse("set_property DIFF_TERM {TRUE} [get_ports braced]\n"
          "set_property IOSTANDARD {LVDS_25} [get_ports braced]\n"
          "set_property PACKAGE_PIN {E3} [get_ports braced]\n"
          "set_property DIFF_TERM \"TRUE\" [get_ports quoted]\n"
          "set_property IOSTANDARD \"LVDS_25\" [get_ports quoted]\n"
          "set_property PACKAGE_PIN \"E3\" [get_ports quoted]\n"
          "set_property DIFF_TERM TRUE [get_ports bare]\n"
          "set_property IOSTANDARD LVDS_25 [get_ports bare]\n"
          "set_property PACKAGE_PIN E3 [get_ports bare]\n"
          "set_property -dict {DIFF_TERM {TRUE} IOSTANDARD \"LVDS_25\" PACKAGE_PIN E3} [get_ports in_a_dict]\n");
    for (const std::string &port : ports) {
        const CellInfo *cell = ctx->cells.at(ctx->id(port)).get();
        EXPECT_EQ(cell->attrs.at(ctx->id("DIFF_TERM")).as_string(), "TRUE") << port;
        EXPECT_EQ(cell->attrs.at(ctx->id("IOSTANDARD")).as_string(), "LVDS_25") << port;
        EXPECT_EQ(cell->attrs.at(ctx->id("PACKAGE_PIN")).as_string(), "E3") << port;
        EXPECT_EQ(cell->attrs.at(ctx->id("LOC")).as_string(), "E3") << port;
    }
}

// A value in braces is one word, spaces and all: LOCK_PINS takes a list. In a -dict it was split at the spaces,
// and the dictionary had an odd number of words.
TEST_F(XilinxXdcTest, a_braced_value_with_spaces_is_kept_whole)
{
    CellInfo *a = ctx->createCell(ctx->id("lut_a"), ctx->id("LUT2"));
    CellInfo *b = ctx->createCell(ctx->id("lut_b"), ctx->id("LUT2"));
    parse("set_property LOCK_PINS {I0:A6 I1:A5} [get_cells lut_a]\n"
          "set_property -dict {LOCK_PINS {I0:A6 I1:A5}} [get_cells lut_b]\n");
    EXPECT_EQ(a->attrs.at(ctx->id("LOCK_PINS")).as_string(), "I0:A6 I1:A5");
    EXPECT_EQ(b->attrs.at(ctx->id("LOCK_PINS")).as_string(), "I0:A6 I1:A5");
}

// A value in quotes is one word too, as Vivado reads it. The line was split at the spaces before the quotes were
// stripped, and the first half ended in an unbalanced quote.
TEST_F(XilinxXdcTest, a_quoted_value_with_spaces_is_kept_whole)
{
    CellInfo *quoted = ctx->createCell(ctx->id("lut_quoted"), ctx->id("LUT2"));
    CellInfo *braced = ctx->createCell(ctx->id("lut_braced"), ctx->id("LUT2"));
    parse("set_property LOCK_PINS \"I0:A6 I1:A5\" [get_cells lut_quoted]\n"
          "set_property LOCK_PINS {I0:A6 I1:A5} [get_cells lut_braced]\n");
    EXPECT_EQ(quoted->attrs.at(ctx->id("LOCK_PINS")).as_string(), "I0:A6 I1:A5");
    EXPECT_EQ(braced->attrs.at(ctx->id("LOCK_PINS")).as_string(), "I0:A6 I1:A5");
}

TEST_F(XilinxXdcTest, a_quoted_dict_is_read_as_its_braced_form)
{
    CellInfo *quoted = ctx->createCell(ctx->id("quoted"), ctx->id("$nextpnr_ibuf"));
    CellInfo *braced = ctx->createCell(ctx->id("braced"), ctx->id("$nextpnr_ibuf"));
    CellInfo *lut_quoted = ctx->createCell(ctx->id("lut_quoted"), ctx->id("LUT2"));
    CellInfo *lut_braced = ctx->createCell(ctx->id("lut_braced"), ctx->id("LUT2"));
    parse("set_property -dict \"IOSTANDARD LVDS_25 DIFF_TERM TRUE\" [get_ports quoted]\n"
          "set_property -dict {IOSTANDARD LVDS_25 DIFF_TERM TRUE} [get_ports braced]\n"
          "set_property -dict \"LOCK_PINS {I0:A6 I1:A5}\" [get_cells lut_quoted]\n"
          "set_property -dict {LOCK_PINS {I0:A6 I1:A5}} [get_cells lut_braced]\n");
    for (const CellInfo *cell : {quoted, braced}) {
        EXPECT_EQ(cell->attrs.at(ctx->id("IOSTANDARD")).as_string(), "LVDS_25") << cell->name.c_str(ctx);
        EXPECT_EQ(cell->attrs.at(ctx->id("DIFF_TERM")).as_string(), "TRUE") << cell->name.c_str(ctx);
    }
    EXPECT_EQ(lut_quoted->attrs.at(ctx->id("LOCK_PINS")).as_string(), "I0:A6 I1:A5");
    EXPECT_EQ(lut_braced->attrs.at(ctx->id("LOCK_PINS")).as_string(), "I0:A6 I1:A5");
}

TEST_F(XilinxXdcTest, a_value_with_an_unbalanced_quote_is_an_error)
{
    CellInfo *p = ctx->createCell(ctx->id("p"), ctx->id("$nextpnr_ibuf"));
    EXPECT_THROW(parse("set_property IOSTANDARD \"LVDS_25 [get_ports p]\n"), log_execution_error_exception);
    EXPECT_EQ(p->attrs.count(ctx->id("IOSTANDARD")), 0U);
}

// A DCI cascade lets a bank use the VRN and VRP resistors of another bank; nextpnr calibrates every bank against its
// own pins, so it stops instead of building a bitstream whose slave banks reference floating pins.
TEST_F(XilinxXdcTest, dci_cascade_is_an_error_that_says_so)
{
    std::ostringstream errors;
    log_streams.push_back(std::make_pair(&errors, LogLevel::ERROR_MSG));
    EXPECT_THROW(parse("set_property DCI_CASCADE {32 34} [get_iobanks 33]\n"), log_execution_error_exception);
    log_streams.pop_back();
    EXPECT_EQ(errors.str(), "ERROR: DCI_CASCADE isn't supported: each bank with DCI standards uses its own VRN and VRP "
                            "pins (on line 1)\n");
}

// The same constraint in lowercase, or inside a -dict with other properties, stops with the same message, not with
// the one about get_iobanks targets.
TEST_F(XilinxXdcTest, dci_cascade_in_lowercase_or_in_a_dict_is_an_error)
{
    for (const std::string constraint :
         {"set_property dci_cascade {32 34} [get_iobanks 33]\n",
          "set_property -dict {INTERNAL_VREF 0.75 DCI_CASCADE {32 34}} [get_iobanks 33]\n"}) {
        std::ostringstream errors;
        log_streams.push_back(std::make_pair(&errors, LogLevel::ERROR_MSG));
        EXPECT_THROW(parse(constraint), log_execution_error_exception);
        log_streams.pop_back();
        EXPECT_EQ(errors.str(), "ERROR: DCI_CASCADE isn't supported: each bank with DCI standards uses its own VRN "
                                "and VRP pins (on line 1)\n")
                << constraint;
    }
}

// ---------------------------------------------------------------------------
// set_clock_groups and set_false_path between clocks: what the reader keeps for apply_clock_exceptions()

class XilinxClockExceptionXdcTest : public XilinxXdcTest
{
  protected:
    const std::vector<XilinxImpl::XdcFalseClockPath> &paths()
    {
        return static_cast<XilinxImpl *>(ctx->uarch.get())->xdc_false_clock_paths;
    }
    std::vector<IdString> nets(std::initializer_list<const char *> names)
    {
        std::vector<IdString> ids;
        for (const char *n : names)
            ids.push_back(ctx->id(n));
        return ids;
    }
    void add_clk2() { clk2 = ctx->createNet(ctx->id("clk2")); }
    NetInfo *clk2 = nullptr;
};

TEST_F(XilinxClockExceptionXdcTest, two_groups_exclude_each_other_both_ways)
{
    add_clk2();
    parse("set_clock_groups -asynchronous -group [get_clocks -of [get_nets clk]] -group [get_clocks -of "
          "[get_nets clk2]]\n");
    ASSERT_EQ(paths().size(), size_t(2));
    EXPECT_EQ(paths().at(0).from.nets, nets({"clk"}));
    EXPECT_EQ(paths().at(0).to.nets, nets({"clk2"}));
    EXPECT_EQ(paths().at(1).from.nets, nets({"clk2"}));
    EXPECT_EQ(paths().at(1).to.nets, nets({"clk"}));
    for (const auto &p : paths()) {
        EXPECT_TRUE(p.between_groups);
        EXPECT_FALSE(p.from.complement);
        EXPECT_FALSE(p.to.complement);
        EXPECT_EQ(p.line, 1);
    }
}

// Vivado: with one group, the clocks of the group are asynchronous to every other clock
TEST_F(XilinxClockExceptionXdcTest, one_group_is_asynchronous_to_every_other_clock)
{
    parse("set_clock_groups -group [get_clocks clk] -asynchronous\n");
    ASSERT_EQ(paths().size(), size_t(2));
    EXPECT_EQ(paths().at(0).from.nets, nets({"clk"}));
    EXPECT_FALSE(paths().at(0).from.complement);
    EXPECT_TRUE(paths().at(0).to.complement);
    EXPECT_TRUE(paths().at(1).from.complement);
    EXPECT_FALSE(paths().at(1).to.complement);
}

// The exclusive kinds are not timed either; -name is a label
TEST_F(XilinxClockExceptionXdcTest, exclusive_groups_are_taken_as_asynchronous_ones)
{
    add_clk2();
    parse("set_clock_groups -name excl -physically_exclusive -group clk -group clk2\n"
          "set_clock_groups -logically_exclusive -group {clk} -group {clk2}\n");
    EXPECT_EQ(paths().size(), size_t(4));
}

// get_clocks finds a clock by its create_clock -name, and by the name of a net (a clock without -name is named
// after its source, a generated clock after the net it drives)
TEST_F(XilinxClockExceptionXdcTest, get_clocks_finds_a_clock_by_name)
{
    add_clk2();
    parse("create_clock -period 10.000 -name sys [get_nets clk]\n"
          "set_false_path -from [get_clocks sys] -to [get_clocks clk2]\n");
    ASSERT_NE(clk->clkconstr.get(), nullptr);
    ASSERT_EQ(paths().size(), size_t(1));
    EXPECT_EQ(paths().at(0).from.nets, nets({"clk"}));
    EXPECT_EQ(paths().at(0).to.nets, nets({"clk2"}));
    EXPECT_FALSE(paths().at(0).between_groups);
    EXPECT_EQ(paths().at(0).line, 2);
}

TEST_F(XilinxClockExceptionXdcTest, a_side_set_false_path_leaves_out_is_every_clock)
{
    parse("set_false_path -to [get_clocks -of_objects [get_ports clk]]\n"
          "set_false_path -quiet -from [get_clocks]\n");
    ASSERT_EQ(paths().size(), size_t(2));
    EXPECT_TRUE(paths().at(0).from.complement);
    EXPECT_EQ(paths().at(0).to.nets, nets({"clk"}));
    EXPECT_TRUE(paths().at(1).from.complement); // [get_clocks]: every clock
    EXPECT_TRUE(paths().at(1).to.complement);
}

TEST_F(XilinxClockExceptionXdcTest, include_generated_clocks_is_kept)
{
    add_clk2();
    parse("set_clock_groups -asynchronous -group [get_clocks -include_generated_clocks clk] -group [get_clocks clk2]\n");
    ASSERT_EQ(paths().size(), size_t(2));
    EXPECT_TRUE(paths().at(0).from.with_generated);
    EXPECT_FALSE(paths().at(0).to.with_generated);
}

// A form the reader does not take is skipped whole with a warning naming the line: its paths stay timed. Never an
// error: a design that builds today keeps building.
TEST_F(XilinxClockExceptionXdcTest, forms_it_does_not_take_are_warnings_and_stay_timed)
{
    add_clk2();
    const std::vector<std::pair<std::string, std::string>> cases = {
            {"set_false_path -to [get_cells -hierarchical -filter {mr_ff == TRUE}]\n", "get_cells"},
            {"set_false_path -to [get_pins -filter {REF_PIN_NAME == PRE} -of_objects [get_cells x]]\n", "get_pins"},
            {"set_false_path -from [get_clocks clk] -through [get_nets n] -to [get_clocks clk2]\n", "-through"},
            {"set_false_path -setup -from [get_clocks clk] -to [get_clocks clk2]\n", "-setup"},
            {"set_false_path -hold -from [get_clocks clk] -to [get_clocks clk2]\n", "-hold"},
            {"set_clock_groups -group [get_clocks clk] -group [get_clocks clk2]\n", "-asynchronous"},
            {"set_clock_groups -asynchronous\n", "without -group"},
            {"set_clock_groups -asynchronous -group [get_clocks -of [get_pins pll/CLKOUT0]] -group clk2\n",
             "get_pins"},
            {"set_clock_groups -asynchronous -group [get_clocks clk*] -group clk2\n", "wildcard"},
            {"set_false_path\n", "without -from or -to"},
    };
    for (const auto &c : cases) {
        std::ostringstream warnings;
        log_streams.push_back(std::make_pair(&warnings, LogLevel::WARNING_MSG));
        EXPECT_NO_THROW(parse(c.first)) << c.first;
        log_streams.pop_back();
        EXPECT_NE(warnings.str().find("(on line 1)"), std::string::npos) << c.first << warnings.str();
        EXPECT_NE(warnings.str().find(c.second), std::string::npos) << c.first << warnings.str();
        EXPECT_EQ(paths().size(), size_t(0)) << c.first;
    }
}

// The timing analysis times no path that starts or ends at a top-level port: nothing to exclude, and no warning
TEST_F(XilinxClockExceptionXdcTest, a_false_path_to_a_port_excludes_nothing)
{
    std::ostringstream warnings;
    log_streams.push_back(std::make_pair(&warnings, LogLevel::WARNING_MSG));
    parse("set_false_path -to [get_ports clk]\nset_false_path -from [get_ports clk] -to [get_clocks clk]\n");
    log_streams.pop_back();
    EXPECT_EQ(warnings.str(), "");
    EXPECT_EQ(paths().size(), size_t(0));
}

// Names the design does not have are looked up without being interned: a new IdString renumbers every later one,
// and the placement and routing of the design move with them
TEST_F(XilinxClockExceptionXdcTest, names_the_design_lacks_make_no_idstring)
{
    const size_t before = ctx->idstring_str_to_idx->size();
    parse("set_clock_groups -asynchronous -group [get_clocks -of [get_nets no_such_net_0454]] -group [get_clocks "
          "no_such_clock_0454]\n"
          "set_false_path -to [get_cells -hierarchical no_such_cell_0454]\n");
    EXPECT_EQ(ctx->idstring_str_to_idx->size(), before);
    EXPECT_EQ(ctx->idstring_str_to_idx->count("no_such_net_0454"), size_t(0));
}

// ---------------------------------------------------------------------------
// The exceptions in the timing analysis: packed flip-flops in one slice, a path each way between clk and clk2

class XilinxClockExceptionTimingTest : public XilinxClockExceptionXdcTest
{
  protected:
    CellInfo *ff(const char *name, const char *bel, NetInfo *clock, NetInfo *d)
    {
        CellInfo *ci = ctx->createCell(ctx->id(name), id_SLICE_FFX);
        for (auto p : {id_D, id_CK, id_CE, id_SR})
            ci->addInput(p);
        ci->addOutput(id_Q);
        ci->attrs[id_X_ORIG_TYPE] = Property("FDRE");
        ci->connectPort(id_CK, clock);
        if (d != nullptr)
            ci->connectPort(id_D, d);
        ci->connectPort(id_Q, ctx->createNet(ctx->idf("%s_q", name)));
        placement.push_back(std::make_pair(ci, std::string(bel)));
        return ci;
    }
    // a (clk) -> b (clk2) -> c (clk) -> d (clk)
    void build()
    {
        add_clk2();
        a = ff("a", "SLICE_X0Y0.AFF", clk, nullptr);
        b = ff("b", "SLICE_X0Y0.BFF", clk2, a->getPort(id_Q));
        c = ff("c", "SLICE_X0Y0.CFF", clk, b->getPort(id_Q));
        d = ff("d", "SLICE_X0Y0.DFF", clk, c->getPort(id_Q));
    }
    // as the flow does after packing, then the analysis the placer and the routers read
    void apply_and_time()
    {
        XilinxImpl *xil = static_cast<XilinxImpl *>(ctx->uarch.get());
        ctx->assignArchInfo();
        xil->assign_cell_tags();
        xil->cell_tags_set = true;
        for (auto &p : placement) {
            BelId found;
            for (BelId bel : ctx->getBels())
                if (xil->is_logic_tile(bel) && ctx->getBelName(bel)[1] == ctx->id(p.second))
                    found = bel;
            ASSERT_NE(found, BelId()) << p.second;
            ctx->bindBel(found, p.first, STRENGTH_WEAK);
        }
        xil->apply_clock_exceptions();
        ctx->settings[ctx->id("target_freq")] = std::to_string(100e6); // as the command line sets it
        tmg = std::unique_ptr<TimingAnalyser>(new TimingAnalyser(ctx));
        tmg->setup();
    }
    float crit(CellInfo *ci) { return tmg->get_criticality(CellPortKey(ci->name, id_D)); }
    std::vector<std::pair<CellInfo *, std::string>> placement;
    std::unique_ptr<TimingAnalyser> tmg;
    CellInfo *a = nullptr, *b = nullptr, *c = nullptr, *d = nullptr;
};

// Without an exception each crossing is the worst path of its pair of clocks, as critical as any
TEST_F(XilinxClockExceptionTimingTest, without_an_exception_a_crossing_is_timed)
{
    build();
    apply_and_time();
    EXPECT_FLOAT_EQ(crit(b), 1.0f);
    EXPECT_FLOAT_EQ(crit(c), 1.0f);
    EXPECT_FLOAT_EQ(crit(d), 1.0f);
    EXPECT_EQ(ctx->idstring_str_to_idx->count("NEXTPNR_FALSE_PATH_FROM"), size_t(0));
}

TEST_F(XilinxClockExceptionTimingTest, asynchronous_groups_take_both_crossings_out_of_the_timing)
{
    build();
    parse("set_clock_groups -asynchronous -group [get_clocks -of [get_nets clk]] -group [get_clocks -of "
          "[get_nets clk2]]\n");
    apply_and_time();
    EXPECT_FLOAT_EQ(crit(b), 0.0f);
    EXPECT_FLOAT_EQ(crit(c), 0.0f);
    EXPECT_FLOAT_EQ(crit(d), 1.0f); // clk to clk stays timed
    EXPECT_EQ(clk2->attrs.at(ctx->id("NEXTPNR_FALSE_PATH_FROM")).as_string(), "clk");
    EXPECT_EQ(clk->attrs.at(ctx->id("NEXTPNR_FALSE_PATH_FROM")).as_string(), "clk2");
}

TEST_F(XilinxClockExceptionTimingTest, set_false_path_between_clocks_is_one_way)
{
    build();
    parse("set_false_path -from [get_clocks clk] -to [get_clocks clk2]\n");
    apply_and_time();
    EXPECT_FLOAT_EQ(crit(b), 0.0f); // clk -> clk2
    EXPECT_FLOAT_EQ(crit(c), 1.0f); // clk2 -> clk
    EXPECT_FLOAT_EQ(crit(d), 1.0f);
}

// One group alone: its clocks against every other, never against themselves
TEST_F(XilinxClockExceptionTimingTest, one_group_keeps_its_own_paths)
{
    build();
    parse("set_clock_groups -asynchronous -group [get_clocks clk]\n");
    apply_and_time();
    EXPECT_FLOAT_EQ(crit(b), 0.0f);
    EXPECT_FLOAT_EQ(crit(c), 0.0f);
    EXPECT_FLOAT_EQ(crit(d), 1.0f);
}

// Vivado: one group of every clock leaves no other clock, and every path stays timed. Taking the clocks outside the
// group as every clock again excluded every crossing.
TEST_F(XilinxClockExceptionTimingTest, one_group_of_every_clock_excludes_nothing)
{
    build();
    std::ostringstream warnings;
    log_streams.push_back(std::make_pair(&warnings, LogLevel::WARNING_MSG));
    parse("set_clock_groups -asynchronous -group [get_clocks]\n"
          "set_clock_groups -asynchronous -group [get_clocks -include_generated_clocks]\n");
    log_streams.pop_back();
    EXPECT_EQ(paths().size(), size_t(0));
    EXPECT_NE(warnings.str().find("one group of every clock"), std::string::npos) << warnings.str();
    EXPECT_NE(warnings.str().find("(on line 1)"), std::string::npos) << warnings.str();
    EXPECT_NE(warnings.str().find("(on line 2)"), std::string::npos) << warnings.str();
    apply_and_time();
    EXPECT_FLOAT_EQ(crit(b), 1.0f);
    EXPECT_FLOAT_EQ(crit(c), 1.0f);
    EXPECT_FLOAT_EQ(crit(d), 1.0f);
    EXPECT_EQ(ctx->idstring_str_to_idx->count("NEXTPNR_FALSE_PATH_FROM"), size_t(0));
}

// One group whose selector finds no clock (a misspelled name, a net the design lacks) is an empty group: no clock in
// it, nothing excluded, and a warning naming the line, as Vivado
TEST_F(XilinxClockExceptionTimingTest, one_group_that_finds_no_clock_excludes_nothing)
{
    build();
    std::ostringstream warnings;
    log_streams.push_back(std::make_pair(&warnings, LogLevel::WARNING_MSG));
    parse("set_clock_groups -asynchronous -group [get_clocks clk_misspelled]\n"
          "set_clock_groups -asynchronous -group [get_clocks -of [get_nets no_such_net]]\n");
    apply_and_time();
    log_streams.pop_back();
    EXPECT_NE(warnings.str().find("no clock named 'clk_misspelled' (on line 1)"), std::string::npos) << warnings.str();
    EXPECT_NE(warnings.str().find("matches no launch clock"), std::string::npos) << warnings.str();
    EXPECT_NE(warnings.str().find("(on line 2)"), std::string::npos) << warnings.str();
    EXPECT_FLOAT_EQ(crit(b), 1.0f);
    EXPECT_FLOAT_EQ(crit(c), 1.0f);
    EXPECT_FLOAT_EQ(crit(d), 1.0f);
    EXPECT_EQ(ctx->idstring_str_to_idx->count("NEXTPNR_FALSE_PATH_FROM"), size_t(0));
}

// A BUFGMUX output carries both its clocks, and Vivado times each pair of clocks on its own: with clk and clk2 in two
// groups, the paths between clk and the mux's clock stay timed (clk to clk), while clk to clk2 is left out
TEST_F(XilinxClockExceptionTimingTest, a_net_with_two_clocks_stays_timed_against_one_of_them)
{
    build();
    NetInfo *mclk = ctx->createNet(ctx->id("mclk"));
    CellInfo *mux = ctx->createCell(ctx->id("mux"), id_BUFGCTRL);
    for (auto p : {id_I0, id_I1})
        mux->addInput(p);
    mux->addOutput(id_O);
    mux->connectPort(id_I0, clk);
    mux->connectPort(id_I1, clk2);
    mux->connectPort(id_O, mclk);
    for (BelId bel : ctx->getBels()) {
        const bool is_a_free_bufgctrl = ctx->getBelType(bel) == id_BUFGCTRL && mux->bel == BelId();
        if (is_a_free_bufgctrl)
            ctx->bindBel(bel, mux, STRENGTH_WEAK);
    }
    ASSERT_NE(mux->bel, BelId());
    CellInfo *e = ff("e", "SLICE_X1Y0.AFF", mclk, a->getPort(id_Q)); // clk -> mclk
    CellInfo *f = ff("f", "SLICE_X1Y0.BFF", clk, e->getPort(id_Q));  // mclk -> clk
    parse("set_clock_groups -asynchronous -group [get_clocks clk] -group [get_clocks clk2]\n");
    apply_and_time();
    EXPECT_EQ(mclk->attrs.count(ctx->id("NEXTPNR_FALSE_PATH_FROM")), size_t(0));
    EXPECT_EQ(clk->attrs.at(ctx->id("NEXTPNR_FALSE_PATH_FROM")).as_string(), "clk2");
    EXPECT_EQ(clk2->attrs.at(ctx->id("NEXTPNR_FALSE_PATH_FROM")).as_string(), "clk");
    EXPECT_FLOAT_EQ(crit(b), 0.0f); // clk -> clk2
    EXPECT_FLOAT_EQ(crit(c), 0.0f); // clk2 -> clk
    EXPECT_FLOAT_EQ(crit(e), 1.0f); // clk -> mclk
    EXPECT_FLOAT_EQ(crit(f), 1.0f); // mclk -> clk
}

// An exception whose clocks clock no register excludes nothing, and leaves no attribute
TEST_F(XilinxClockExceptionTimingTest, an_exception_on_no_register_clock_excludes_nothing)
{
    build();
    ctx->createNet(ctx->id("unused_clk"));
    parse("set_clock_groups -asynchronous -group [get_clocks -of [get_nets unused_clk]] -group [get_clocks clk]\n");
    apply_and_time();
    EXPECT_FLOAT_EQ(crit(b), 1.0f);
    EXPECT_FLOAT_EQ(crit(c), 1.0f);
    EXPECT_EQ(ctx->idstring_str_to_idx->count("NEXTPNR_FALSE_PATH_FROM"), size_t(0));
}

// ---------------------------------------------------------------------------
// set_clock_uncertainty: the uncertainty of the capture clock takes from the time a path has

class XilinxClockUncertaintyTest : public XilinxClockExceptionTimingTest
{
  protected:
    delay_t setup_slack(CellInfo *ci) { return tmg->get_setup_slack(CellPortKey(ci->name, id_D)); }
    // the analysis again, on the design as the constraints left it
    void time_again()
    {
        tmg = std::unique_ptr<TimingAnalyser>(new TimingAnalyser(ctx));
        tmg->setup();
    }
    int64_t attr_ps(NetInfo *net, const char *name)
    {
        auto found = net->attrs.find(ctx->id(name));
        return found == net->attrs.end() ? -1 : found->second.as_int64();
    }
};

TEST_F(XilinxClockUncertaintyTest, a_setup_uncertainty_takes_its_value_from_the_setup_slack)
{
    build();
    apply_and_time();
    const delay_t before_d = setup_slack(d);
    const delay_t before_b = setup_slack(b);
    parse("set_clock_uncertainty -setup 0.500 [get_nets clk]\n");
    time_again();
    EXPECT_EQ(before_d - setup_slack(d), ctx->getDelayFromNS(0.5)); // clk to clk
    EXPECT_EQ(before_b, setup_slack(b));                              // clk to clk2, captured on clk2
    EXPECT_EQ(attr_ps(clk, "NEXTPNR_CLK_UNCERTAINTY_SETUP"), 500);
    EXPECT_EQ(attr_ps(clk, "NEXTPNR_CLK_UNCERTAINTY_HOLD"), -1);
}

TEST_F(XilinxClockUncertaintyTest, without_setup_or_hold_it_is_both)
{
    parse("set_clock_uncertainty 0.250 [get_nets clk]\n");
    EXPECT_EQ(attr_ps(clk, "NEXTPNR_CLK_UNCERTAINTY_SETUP"), 250);
    EXPECT_EQ(attr_ps(clk, "NEXTPNR_CLK_UNCERTAINTY_HOLD"), 250);
}

TEST_F(XilinxClockUncertaintyTest, a_hold_uncertainty_leaves_the_setup_slack)
{
    build();
    apply_and_time();
    const delay_t before = setup_slack(d);
    parse("set_clock_uncertainty -hold 0.300 [get_nets clk]\n");
    time_again();
    EXPECT_EQ(before, setup_slack(d));
    EXPECT_EQ(attr_ps(clk, "NEXTPNR_CLK_UNCERTAINTY_HOLD"), 300);
    EXPECT_EQ(attr_ps(clk, "NEXTPNR_CLK_UNCERTAINTY_SETUP"), -1);
}

TEST_F(XilinxClockUncertaintyTest, a_clock_named_by_get_clocks_takes_it)
{
    parse("create_clock -name sys -period 10.000 [get_nets clk]\n"
          "set_clock_uncertainty -setup 0.100 [get_clocks sys]\n");
    EXPECT_EQ(attr_ps(clk, "NEXTPNR_CLK_UNCERTAINTY_SETUP"), 100);
}

// The inter-clock form is not read: a warning, and the paths stay as they were
TEST_F(XilinxClockUncertaintyTest, the_inter_clock_form_is_a_warning)
{
    add_clk2();
    std::ostringstream warnings;
    log_streams.push_back(std::make_pair(&warnings, LogLevel::WARNING_MSG));
    parse("set_clock_uncertainty -from [get_clocks clk] -to [get_clocks clk2] 0.400\n");
    log_streams.pop_back();
    EXPECT_NE(warnings.str().find("set_clock_uncertainty"), std::string::npos) << warnings.str();
    EXPECT_NE(warnings.str().find("(on line 1)"), std::string::npos) << warnings.str();
    EXPECT_EQ(attr_ps(clk, "NEXTPNR_CLK_UNCERTAINTY_SETUP"), -1);
    EXPECT_EQ(attr_ps(clk2, "NEXTPNR_CLK_UNCERTAINTY_SETUP"), -1);
    EXPECT_EQ(attr_ps(clk, "NEXTPNR_CLK_UNCERTAINTY_HOLD"), -1);
    EXPECT_EQ(attr_ps(clk2, "NEXTPNR_CLK_UNCERTAINTY_HOLD"), -1);
}

TEST_F(XilinxClockUncertaintyTest, a_value_that_is_not_a_non_negative_number_is_an_error)
{
    EXPECT_THROW(parse("set_clock_uncertainty -setup -0.100 [get_nets clk]\n"), log_execution_error_exception);
    EXPECT_THROW(parse("set_clock_uncertainty -setup nan [get_nets clk]\n"), log_execution_error_exception);
    EXPECT_THROW(parse("set_clock_uncertainty -setup abc [get_nets clk]\n"), log_execution_error_exception);
    EXPECT_THROW(parse("set_clock_uncertainty -setup [get_nets clk]\n"), log_execution_error_exception);
}

// The generic SDC reader, which --sdc runs, takes the same command
TEST_F(XilinxClockUncertaintyTest, the_sdc_reader_takes_it_too)
{
    std::istringstream sdc("set_clock_uncertainty -setup 0.350 [get_nets clk]\n"
                           "set_clock_uncertainty -hold 0.050 [get_nets clk]\n");
    ctx->read_sdc(sdc);
    EXPECT_EQ(attr_ps(clk, "NEXTPNR_CLK_UNCERTAINTY_SETUP"), 350);
    EXPECT_EQ(attr_ps(clk, "NEXTPNR_CLK_UNCERTAINTY_HOLD"), 50);
}

TEST_F(XilinxClockUncertaintyTest, the_sdc_reader_refuses_a_value_that_is_not_a_non_negative_number)
{
    std::istringstream negative("set_clock_uncertainty -0.1 [get_nets clk]\n");
    EXPECT_THROW(ctx->read_sdc(negative), log_execution_error_exception);
    std::istringstream word("set_clock_uncertainty abc [get_nets clk]\n");
    EXPECT_THROW(ctx->read_sdc(word), log_execution_error_exception);
}

// A clock that passes through a buffer is the same clock to Vivado: the uncertainty of the clock on the port is the
// one of the flip-flops behind a BUFG. A divided BUFR makes a clock of its own, which has no uncertainty.
TEST_F(XilinxClockUncertaintyTest, a_buffer_passes_the_uncertainty_of_its_clock_on)
{
    NetInfo *gclk = ctx->createNet(ctx->id("gclk"));
    NetInfo *rclk = ctx->createNet(ctx->id("rclk"));
    CellInfo *bufg = ctx->createCell(ctx->id("bufg"), id_BUFGCTRL);
    for (auto p : {id_I0, id_I1})
        bufg->addInput(p);
    bufg->addOutput(id_O);
    bufg->connectPort(id_I0, clk);
    bufg->connectPort(id_O, gclk);
    CellInfo *bufr = ctx->createCell(ctx->id("bufr"), id_BUFR_BUFR);
    bufr->addInput(id_I);
    bufr->addOutput(id_O);
    bufr->params[ctx->id("BUFR_DIVIDE")] = Property("2");
    bufr->connectPort(id_I, clk);
    bufr->connectPort(id_O, rclk);
    parse("create_clock -period 10.000 [get_nets clk]\n"
          "set_clock_uncertainty -setup 0.300 [get_nets clk]\n");
    ctx->settings[ctx->id("target_freq")] = std::to_string(100e6);
    XC7Packer packer(ctx, static_cast<XilinxImpl *>(ctx->uarch.get()));
    packer.generate_constraints();
    EXPECT_EQ(attr_ps(gclk, "NEXTPNR_CLK_UNCERTAINTY_SETUP"), 300);
    EXPECT_EQ(attr_ps(gclk, "NEXTPNR_CLK_UNCERTAINTY_HOLD"), -1);
    EXPECT_EQ(attr_ps(rclk, "NEXTPNR_CLK_UNCERTAINTY_SETUP"), -1);
}

TEST_F(XilinxClockUncertaintyTest, get_clocks_without_a_name_takes_every_clock)
{
    add_clk2();
    parse("create_clock -period 10.000 [get_nets clk]\n"
          "create_clock -period 8.000 [get_nets clk2]\n"
          "set_clock_uncertainty -setup 0.200 [get_clocks]\n");
    EXPECT_EQ(attr_ps(clk, "NEXTPNR_CLK_UNCERTAINTY_SETUP"), 200);
    EXPECT_EQ(attr_ps(clk2, "NEXTPNR_CLK_UNCERTAINTY_SETUP"), 200);
}

TEST_F(XilinxClockUncertaintyTest, a_value_too_large_for_the_analysis_is_an_error)
{
    EXPECT_THROW(parse("set_clock_uncertainty -setup 1e12 [get_nets clk]\n"), log_execution_error_exception);
    std::istringstream sdc("set_clock_uncertainty -setup 1e12 [get_nets clk]\n");
    EXPECT_THROW(ctx->read_sdc(sdc), log_execution_error_exception);
}

// The forms the generic reader does not take are a warning there too, as in the XDC reader: the paths stay as they were
TEST_F(XilinxClockUncertaintyTest, the_sdc_reader_warns_on_the_inter_clock_forms)
{
    add_clk2();
    std::ostringstream warnings;
    log_streams.push_back(std::make_pair(&warnings, LogLevel::WARNING_MSG));
    std::istringstream sdc("set_clock_uncertainty 0.400 -from [get_nets clk] -to [get_nets clk2]\n"
                           "set_clock_uncertainty -rise 0.400 [get_nets clk]\n");
    ctx->read_sdc(sdc);
    log_streams.pop_back();
    EXPECT_NE(warnings.str().find("set_clock_uncertainty"), std::string::npos) << warnings.str();
    EXPECT_NE(warnings.str().find("(line 2)"), std::string::npos) << warnings.str();
    for (NetInfo *net : {clk, clk2})
        for (const char *attr : {"NEXTPNR_CLK_UNCERTAINTY_SETUP", "NEXTPNR_CLK_UNCERTAINTY_HOLD"})
            EXPECT_EQ(attr_ps(net, attr), -1) << net->name.c_str(ctx) << " " << attr;
}

// A port with no net has no clock: nothing is written, and the reader goes on
TEST_F(XilinxClockUncertaintyTest, the_sdc_reader_skips_a_port_without_a_net)
{
    PortInfo unconnected;
    unconnected.name = ctx->id("lonely");
    unconnected.net = nullptr;
    unconnected.type = PORT_IN;
    ctx->ports[unconnected.name] = unconnected;
    std::ostringstream warnings;
    log_streams.push_back(std::make_pair(&warnings, LogLevel::WARNING_MSG));
    std::istringstream sdc("set_clock_uncertainty -setup 0.100 [get_ports lonely] [get_nets clk]\n");
    ctx->read_sdc(sdc);
    log_streams.pop_back();
    EXPECT_NE(warnings.str().find("lonely"), std::string::npos) << warnings.str();
    EXPECT_EQ(attr_ps(clk, "NEXTPNR_CLK_UNCERTAINTY_SETUP"), 100);
}

TEST_F(XilinxClockUncertaintyTest, the_sdc_reader_wants_a_clock)
{
    std::istringstream bare("set_clock_uncertainty -setup 0.100 ;\n");
    EXPECT_THROW(ctx->read_sdc(bare), log_execution_error_exception);
    std::ostringstream warnings;
    log_streams.push_back(std::make_pair(&warnings, LogLevel::WARNING_MSG));
    std::istringstream nothing("set_clock_uncertainty -setup 0.100 [get_nets no_such_net]\n");
    ctx->read_sdc(nothing);
    log_streams.pop_back();
    EXPECT_NE(warnings.str().find("set_clock_uncertainty"), std::string::npos) << warnings.str();
}

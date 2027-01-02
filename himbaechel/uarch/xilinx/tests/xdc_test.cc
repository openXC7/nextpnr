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
// The net attribute untimed_clock: a clock that has no frequency on purpose (a ring oscillator, say) is left out of
// the warning about clocks with no constraint, and one line names those clocks

class XilinxUntimedClockTest : public XilinxXdcTest
{
  protected:
    virtual void SetUp()
    {
        XilinxXdcTest::SetUp();
        ctx->settings[ctx->id("target_freq")] = std::to_string(12e6); // as the command line sets it
        log_streams.push_back(std::make_pair(&said, LogLevel::INFO_MSG));
    }
    virtual void TearDown()
    {
        log_streams.pop_back();
        XilinxXdcTest::TearDown();
    }
    NetInfo *net(const char *name) { return ctx->createNet(ctx->id(name)); }
    void mark(NetInfo *ni, const Property &value = Property(1)) { ni->attrs[ctx->id("untimed_clock")] = value; }
    // a flip-flop on a clock, as it is when the constraints are derived
    void ff(const char *name, NetInfo *clock)
    {
        CellInfo *ci = ctx->createCell(ctx->id(name), id_FDRE);
        ci->addInput(id_C);
        ci->connectPort(id_C, clock);
    }
    // a BUFG as prepare_clocking() leaves it, with its second input connected or not; it drives a new net
    NetInfo *bufgctrl(const char *name, NetInfo *i0, NetInfo *i1 = nullptr)
    {
        CellInfo *ci = ctx->createCell(ctx->id(name), id_BUFGCTRL);
        ci->addInput(id_I0);
        ci->addInput(id_I1);
        ci->addOutput(id_O);
        ci->connectPort(id_I0, i0);
        if (i1 != nullptr)
            ci->connectPort(id_I1, i1);
        NetInfo *out = net((std::string(name) + "_o").c_str());
        ci->connectPort(id_O, out);
        return out;
    }
    void derive() { XilinxPacker(ctx, static_cast<XilinxImpl *>(ctx->uarch.get())).generate_constraints(); }
    bool warns_about(const char *name)
    {
        return said.str().find(stringf("Clock net '%s' has no timing constraint", name)) != std::string::npos;
    }
    bool names_as_untimed(const char *names)
    {
        const std::string line = stringf("Clock nets marked untimed_clock, not constrained on purpose and timed at "
                                         "the default 12.00 MHz: %s\n",
                                         names);
        return said.str().find(line) != std::string::npos;
    }
    bool names_any_as_untimed() { return said.str().find("marked untimed_clock") != std::string::npos; }
    std::ostringstream said;
};

TEST_F(XilinxUntimedClockTest, a_marked_clock_is_named_and_not_warned_about)
{
    mark(clk);
    ff("a", clk);
    ff("b", clk);
    derive();
    EXPECT_FALSE(warns_about("clk"));
    EXPECT_TRUE(names_as_untimed("clk"));
    EXPECT_EQ(clk->clkconstr.get(), nullptr);
}

TEST_F(XilinxUntimedClockTest, a_clock_with_no_mark_keeps_its_warning)
{
    ff("a", clk);
    derive();
    EXPECT_TRUE(warns_about("clk"));
    EXPECT_FALSE(names_any_as_untimed());
}

// An explicit create_clock wins: the clock is timed at its frequency, and the mark does nothing
TEST_F(XilinxUntimedClockTest, a_marked_clock_with_a_constraint_is_a_constrained_clock)
{
    mark(clk);
    ff("a", clk);
    parse("create_clock -period 10.000 [get_nets clk]\n");
    derive();
    ASSERT_NE(clk->clkconstr.get(), nullptr);
    EXPECT_EQ(clk->clkconstr->period.minDelay(), 10000);
    EXPECT_FALSE(warns_about("clk"));
    EXPECT_FALSE(names_any_as_untimed());
}

TEST_F(XilinxUntimedClockTest, a_mark_of_zero_or_false_is_no_mark)
{
    NetInfo *other = net("other");
    mark(clk, Property(0));
    mark(other, Property("false"));
    ff("a", clk);
    ff("b", other);
    derive();
    EXPECT_TRUE(warns_about("clk"));
    EXPECT_TRUE(warns_about("other"));
    EXPECT_FALSE(names_any_as_untimed());
}

TEST_F(XilinxUntimedClockTest, a_mark_written_as_text_is_true_or_false)
{
    mark(clk, Property("TRUE"));
    ff("a", clk);
    derive();
    EXPECT_FALSE(warns_about("clk"));
    EXPECT_TRUE(names_as_untimed("clk"));
}

TEST_F(XilinxUntimedClockTest, a_mark_with_another_text_is_an_error_that_names_the_net)
{
    mark(clk, Property("maybe"));
    ff("a", clk);
    EXPECT_THROW(derive(), log_execution_error_exception);
    EXPECT_NE(said.str().find("Net 'clk': the attribute untimed_clock is 'maybe'"), std::string::npos);
}

// The bits of a vector are a net each, and each one carries the attribute of the vector
TEST_F(XilinxUntimedClockTest, every_marked_clock_is_named_in_one_line_in_order)
{
    NetInfo *ring2 = net("ring[2]"), *ring0 = net("ring[0]"), *ring1 = net("ring[1]");
    for (NetInfo *ni : {ring2, ring0, ring1})
        mark(ni);
    ff("a", ring2);
    ff("b", ring0);
    ff("c", ring1);
    ff("d", clk);
    derive();
    EXPECT_TRUE(names_as_untimed("ring[0], ring[1], ring[2]"));
    EXPECT_FALSE(warns_about("ring[0]"));
    EXPECT_FALSE(warns_about("ring[1]"));
    EXPECT_FALSE(warns_about("ring[2]"));
    EXPECT_TRUE(warns_about("clk"));
}

// A marked net that clocks nothing is not a clock: the line names none
TEST_F(XilinxUntimedClockTest, a_marked_net_that_clocks_no_flip_flop_is_not_named)
{
    mark(clk);
    derive();
    EXPECT_FALSE(names_any_as_untimed());
}

// With a BUFG written in the design, yosys leaves the attribute on its input: the mark goes through the buffer
TEST_F(XilinxUntimedClockTest, the_mark_goes_through_a_clock_buffer)
{
    mark(clk);
    NetInfo *buffered = bufgctrl("bufg", clk);
    CellInfo *bufh = ctx->createCell(ctx->id("bufh"), id_BUFHCE_BUFHCE);
    bufh->addInput(id_I);
    bufh->addOutput(id_O);
    bufh->connectPort(id_I, buffered);
    NetInfo *twice = net("bufh_o");
    bufh->connectPort(id_O, twice);
    ff("a", buffered);
    ff("b", twice);
    derive();
    EXPECT_FALSE(warns_about("bufg_o"));
    EXPECT_FALSE(warns_about("bufh_o"));
    EXPECT_TRUE(names_as_untimed("bufg_o, bufh_o"));
}

TEST_F(XilinxUntimedClockTest, a_buffer_of_two_marked_clocks_is_untimed)
{
    NetInfo *other = net("other");
    mark(clk);
    mark(other);
    ff("a", bufgctrl("mux", clk, other));
    derive();
    EXPECT_FALSE(warns_about("mux_o"));
    EXPECT_TRUE(names_as_untimed("mux_o"));
}

// The other input is a clock that was forgotten: the warning stays
TEST_F(XilinxUntimedClockTest, a_buffer_of_a_marked_clock_and_one_with_no_mark_keeps_its_warning)
{
    NetInfo *forgotten = net("forgotten");
    mark(clk);
    ff("a", bufgctrl("mux", clk, forgotten));
    ff("b", bufgctrl("mux2", forgotten, clk));
    derive();
    EXPECT_TRUE(warns_about("mux_o"));
    EXPECT_TRUE(warns_about("mux2_o"));
    EXPECT_FALSE(names_any_as_untimed());
}

// The mark does not go through a PLL: its outputs have the frequency the PLL gives them, or a warning
TEST_F(XilinxUntimedClockTest, the_mark_stops_at_a_pll)
{
    mark(clk);
    CellInfo *pll = ctx->createCell(ctx->id("pll"), id_PLLE2_ADV_PLLE2_ADV);
    pll->addInput(id_CLKIN1);
    pll->addOutput(ctx->id("CLKOUT0"));
    pll->connectPort(id_CLKIN1, clk);
    NetInfo *out = net("pll_o");
    pll->connectPort(ctx->id("CLKOUT0"), out);
    ff("a", out);
    derive();
    EXPECT_TRUE(warns_about("pll_o"));
    EXPECT_FALSE(names_any_as_untimed());
}

// A design without the attribute keeps its IdString table: a new IdString renumbers every later one, and the
// placement and routing of the design move with them
TEST_F(XilinxUntimedClockTest, a_design_without_the_attribute_makes_no_idstring)
{
    ff("a", bufgctrl("bufg", clk));
    const size_t before = ctx->idstring_str_to_idx->size();
    derive();
    EXPECT_EQ(ctx->idstring_str_to_idx->size(), before);
    EXPECT_EQ(ctx->idstring_str_to_idx->count("untimed_clock"), size_t(0));
    EXPECT_TRUE(warns_about("bufg_o"));
}

// ---------------------------------------------------------------------------
// The clock of a BUFGCTRL with two clocks (a BUFGMUX): the output is timed at the faster one

class XilinxClockMuxTest : public XilinxUntimedClockTest
{
  protected:
    void SetUp() override
    {
        XilinxUntimedClockTest::SetUp();
        fast = net("fast");
        slow = net("slow");
    }
    void constrain_both()
    {
        parse("create_clock -period 8.000 [get_nets fast]\ncreate_clock -period 40.000 [get_nets slow]\n");
    }
    // a PLL that makes a clock of twice the frequency
    void double_the_clock(NetInfo *in, NetInfo *out, const std::string &name = "pll")
    {
        NetInfo *feedback = net((name + "_feedback").c_str());
        CellInfo *pll = ctx->createCell(ctx->id(name), id_PLLE2_ADV_PLLE2_ADV);
        pll->addInput(id_CLKIN1);
        pll->addInput(id_CLKFBIN);
        pll->addOutput(ctx->id("CLKFBOUT"));
        pll->addOutput(ctx->id("CLKOUT0"));
        pll->connectPort(id_CLKIN1, in);
        pll->connectPort(ctx->id("CLKFBOUT"), feedback);
        pll->connectPort(id_CLKFBIN, feedback);
        pll->connectPort(ctx->id("CLKOUT0"), out);
        pll->params[id_CLKFBOUT_MULT] = Property(40);
        pll->params[ctx->id("CLKOUT0_DIVIDE")] = Property(20);
    }
    // ties a control input of a BUFGCTRL as pack_constants() does; `inverted` is the inverter of its site
    void tie(const char *cell, IdString port, bool high, IdString inverted_param = IdString(), bool inverted = false)
    {
        const IdString name = ctx->id(high ? "$PACKER_VCC_NET" : "$PACKER_GND_NET");
        const bool is_missing = !ctx->nets.count(name);
        if (is_missing)
            ctx->createNet(name)->constant_value = high ? id_VCC : id_GND;
        CellInfo *ci = ctx->cells.at(ctx->id(cell)).get();
        ci->addInput(port);
        ci->connectPort(port, ctx->nets.at(name).get());
        if (inverted)
            ci->params[inverted_param] = Property(1);
    }
    delay_t period(const NetInfo *ni) { return ni->clkconstr ? ni->clkconstr->period.minDelay() : 0; }
    bool warns_about_input(const char *name)
    {
        return said.str().find(stringf("Clock net '%s' on input", name)) != std::string::npos;
    }
    NetInfo *fast = nullptr, *slow = nullptr;
};

TEST_F(XilinxClockMuxTest, the_output_takes_the_faster_clock_on_either_input)
{
    NetInfo *a = bufgctrl("a", fast, slow), *b = bufgctrl("b", slow, fast);
    constrain_both();
    derive();
    EXPECT_EQ(period(a), 8000);
    EXPECT_EQ(period(b), 8000);
    EXPECT_FALSE(warns_about_input("fast"));
    EXPECT_FALSE(warns_about_input("slow"));
}

// The faster clock arrives later than the slower one, through more buffers: what was derived from the slower one
// follows
TEST_F(XilinxClockMuxTest, a_faster_clock_that_arrives_later_reaches_what_the_output_drives)
{
    NetInfo *late = bufgctrl("late2", bufgctrl("late1", bufgctrl("late0", fast)));
    NetInfo *mux = bufgctrl("mux", slow, late);
    NetInfo *after = bufgctrl("after", mux);
    constrain_both();
    derive();
    EXPECT_EQ(period(mux), 8000);
    EXPECT_EQ(period(after), 8000);
}

TEST_F(XilinxClockMuxTest, a_constraint_on_the_output_wins)
{
    NetInfo *mux = bufgctrl("mux", slow, fast);
    constrain_both();
    parse("create_clock -period 20.000 [get_nets mux_o]\n");
    derive();
    EXPECT_EQ(period(mux), 20000);
}

// The clock on I1 is made from the output: it must not shorten the period of the output again and again
TEST_F(XilinxClockMuxTest, a_clock_made_from_the_output_does_not_come_back)
{
    NetInfo *doubled = net("doubled");
    NetInfo *mux = bufgctrl("mux", slow, doubled);
    double_the_clock(mux, doubled);
    constrain_both();
    derive();
    EXPECT_EQ(period(mux), 40000);
    EXPECT_EQ(period(doubled), 20000);
}

// The same loop, but a second mux adds a clock of its own to it. That one counts, also when the clock made from the
// output is the shorter of the two at the second mux
TEST_F(XilinxClockMuxTest, a_clock_that_joins_the_loop_counts)
{
    std::vector<NetInfo *> muxes, doubled_nets;
    for (int other_period : {8000, 30000}) {
        const std::string n = std::to_string(other_period);
        NetInfo *other = net(("other" + n).c_str()), *doubled = net(("doubled" + n).c_str());
        CellInfo *second = ctx->createCell(ctx->id("second" + n), id_BUFGCTRL);
        NetInfo *joined = net(("joined" + n).c_str());
        second->addInput(id_I0);
        second->addInput(id_I1);
        second->addOutput(id_O);
        second->connectPort(id_I0, doubled);
        second->connectPort(id_I1, other);
        second->connectPort(id_O, joined);
        NetInfo *mux = bufgctrl(("mux" + n).c_str(), slow, joined);
        double_the_clock(mux, doubled, "pll" + n);
        parse(stringf("create_clock -period %d.000 [get_nets other%d]\n", other_period / 1000, other_period));
        muxes.push_back(mux);
        doubled_nets.push_back(doubled);
    }
    constrain_both();
    derive();
    EXPECT_EQ(period(muxes.at(0)), 8000);
    EXPECT_EQ(period(doubled_nets.at(0)), 4000);
    EXPECT_EQ(period(muxes.at(1)), 30000);
    EXPECT_EQ(period(doubled_nets.at(1)), 15000);
}

TEST_F(XilinxClockMuxTest, a_slightly_faster_clock_counts)
{
    NetInfo *mux = bufgctrl("mux", net("a"), net("b"));
    parse("create_clock -period 8.000 [get_nets a]\ncreate_clock -period 7.995 [get_nets b]\n");
    derive();
    EXPECT_EQ(period(mux), 7995);
}

TEST_F(XilinxClockMuxTest, an_input_with_no_constraint_is_named)
{
    NetInfo *forgotten = net("forgotten");
    NetInfo *mux = bufgctrl("mux", fast, forgotten);
    constrain_both();
    derive();
    EXPECT_EQ(period(mux), 8000);
    EXPECT_TRUE(warns_about_input("forgotten"));
    EXPECT_FALSE(warns_about_input("fast"));
}

TEST_F(XilinxClockMuxTest, a_plain_bufg_and_an_input_marked_untimed_clock_give_no_warning)
{
    NetInfo *ring = net("ring");
    mark(ring);
    bufgctrl("bufg", fast);
    bufgctrl("mux", fast, ring);
    constrain_both();
    derive();
    EXPECT_FALSE(warns_about_input("ring"));
    EXPECT_FALSE(warns_about_input("fast"));
}

// The constraint on the output says what to time it at, as for a BUFG
TEST_F(XilinxClockMuxTest, a_constraint_on_the_output_and_a_constant_input_give_no_warning)
{
    NetInfo *forgotten = net("forgotten"), *constant = net("constant");
    constant->constant_value = id_GND;
    bufgctrl("mux", fast, forgotten);
    bufgctrl("tied", fast, constant);
    constrain_both();
    parse("create_clock -period 20.000 [get_nets mux_o]\n");
    derive();
    EXPECT_FALSE(warns_about_input("forgotten"));
    EXPECT_FALSE(warns_about_input("constant"));
}

// A BUFGMUX with its select tied passes one clock: the other one does not count, and needs no constraint
TEST_F(XilinxClockMuxTest, a_clock_that_never_comes_out_does_not_count)
{
    NetInfo *forgotten = net("forgotten");
    NetInfo *low_ce = bufgctrl("low_ce", slow, fast), *low_s = bufgctrl("low_s", slow, fast);
    NetInfo *inverted = bufgctrl("inverted", fast, slow), *high = bufgctrl("high", slow, fast);
    NetInfo *other = bufgctrl("other", slow, forgotten);
    tie("low_ce", id_CE1, false);
    tie("low_s", id_S1, true, id_IS_S1_INVERTED, true);
    tie("inverted", id_CE0, true, id_IS_CE0_INVERTED, true);
    tie("high", id_CE1, true);
    tie("high", id_S1, false, id_IS_S1_INVERTED, true);
    tie("other", id_CE1, false);
    constrain_both();
    derive();
    EXPECT_EQ(period(low_ce), 40000);
    EXPECT_EQ(period(low_s), 40000);
    EXPECT_EQ(period(inverted), 40000);
    EXPECT_EQ(period(high), 8000);
    EXPECT_EQ(period(other), 40000);
    EXPECT_FALSE(warns_about_input("forgotten"));
}

// Each BUFGCTRL takes both inputs from the one before: 2^30 ways from the first to the last
TEST_F(XilinxClockMuxTest, many_muxes_in_a_loop_take_no_time)
{
    NetInfo *doubled = net("doubled"), *last = doubled;
    for (int i = 0; i < 30; i++)
        last = bufgctrl(("mux" + std::to_string(i)).c_str(), last, last);
    NetInfo *first = bufgctrl("first", slow, last);
    double_the_clock(first, doubled);
    constrain_both();
    derive();
    EXPECT_EQ(period(first), 40000);
    EXPECT_EQ(period(last), 20000);
}

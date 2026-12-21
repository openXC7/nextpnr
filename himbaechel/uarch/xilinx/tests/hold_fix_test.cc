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

#include "command.h"
#include "gtest/gtest.h"
#include "log.h"
#include "nextpnr.h"
#include "uarch/xilinx/xilinx.h"

USING_NEXTPNR_NAMESPACE

// What decides the run once hold-fix has changed the design: the hold
// violations left in the timing result, on a Context of the xc7a50t.
class XilinxHoldFixTest : public ::testing::Test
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
        had_nonfatal_error = false;
    }

    virtual void TearDown()
    {
        had_nonfatal_error = false;
        delete ctx;
    }

    // A hold violation as the timing analysis reports one: its segment
    // delays sum to its slack, and its last segment is the hold time of the
    // flop input it ends at.
    void add_hold_violation(const char *cell, const char *port, double slack_ns)
    {
        CriticalPath path;
        CriticalPath::Segment route;
        route.type = CriticalPath::Segment::Type::ROUTING;
        route.delay = ctx->getDelayFromNS(slack_ns + 0.1);
        route.from = std::make_pair(ctx->id("src"), ctx->id("Q"));
        route.to = std::make_pair(ctx->id(cell), ctx->id(port));
        path.segments.push_back(route);
        CriticalPath::Segment hold;
        hold.type = CriticalPath::Segment::Type::HOLD;
        hold.delay = -ctx->getDelayFromNS(0.1);
        hold.from = route.to;
        hold.to = route.to;
        path.segments.push_back(hold);
        ctx->timing_result.min_delay_violations.push_back(path);
    }

    ArchArgs chipArgs;
    Context *ctx;
    XilinxImpl *xil;
};

// A hold violation the fix could not close fails the run, as it does when
// hold-fix is not used.
TEST_F(XilinxHoldFixTest, a_hold_violation_left_fails_the_run)
{
    add_hold_violation("ff1", "D", -0.25);
    add_hold_violation("ff2", "D", -1.5);
    xil->report_hold_left();
    EXPECT_TRUE(had_nonfatal_error);
}

// With --timing-allow-fail it is a warning, as after routing.
TEST_F(XilinxHoldFixTest, a_hold_violation_left_with_timing_allow_fail_only_warns)
{
    ctx->settings[ctx->id("timing/allowFail")] = true;
    add_hold_violation("ff1", "D", -0.25);
    xil->report_hold_left();
    EXPECT_FALSE(had_nonfatal_error);
}

// A fix that closed every violation passes.
TEST_F(XilinxHoldFixTest, no_hold_violation_left_passes)
{
    xil->report_hold_left();
    EXPECT_FALSE(had_nonfatal_error);
}

// postRoute judges what hold-fix left on the result of its own last timing
// analysis, which comes after hold-fix's.
TEST_F(XilinxHoldFixTest, post_route_judges_the_hold_left_after_hold_fix)
{
    add_hold_violation("ff1", "D", -0.25);
    xil->hold_left_to_judge = true;
    xil->postRoute();
    EXPECT_TRUE(had_nonfatal_error);
}

// Without hold-fix the report after routing keeps the verdict: postRoute
// adds none.
TEST_F(XilinxHoldFixTest, post_route_without_hold_fix_adds_no_verdict)
{
    add_hold_violation("ff1", "D", -0.25);
    xil->postRoute();
    EXPECT_FALSE(had_nonfatal_error);
}

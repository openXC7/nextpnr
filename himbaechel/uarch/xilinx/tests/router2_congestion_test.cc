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

#include <limits>
#include <memory>
#include <boost/lexical_cast.hpp>
#include "command.h"
#include "gtest/gtest.h"
#include "log.h"
#include "router2.h"

USING_NEXTPNR_NAMESPACE

TEST(Router2CongestionTest, legacy_mode_hard_restarts_after_max_stalled_iters)
{
    Router2CongestionSchedule s(0.5f, 2.0f, 10, false);
    EXPECT_EQ(s.update(100), Router2CongestionSchedule::GROW);
    EXPECT_FLOAT_EQ(s.curr_weight, 2.5f);
    for (int i = 0; i < 9; i++) {
        EXPECT_EQ(s.update(100), Router2CongestionSchedule::GROW);
    }
    EXPECT_FLOAT_EQ(s.curr_weight, 20.5f);
    EXPECT_EQ(s.update(100), Router2CongestionSchedule::HARD_RESTART);
    EXPECT_FLOAT_EQ(s.curr_weight, 0.5f);
    EXPECT_EQ(s.stalled_iters, 0);
}

TEST(Router2CongestionTest, soft_restart_decays_clamps_and_escalates_to_hard_restart)
{
    Router2CongestionSchedule s(0.5f, 2.0f, 3, true);
    EXPECT_EQ(s.update(50), Router2CongestionSchedule::GROW); // w=2.5
    EXPECT_EQ(s.update(50), Router2CongestionSchedule::GROW); // w=4.5, stall=1
    EXPECT_EQ(s.update(50), Router2CongestionSchedule::GROW); // w=6.5, stall=2
    EXPECT_EQ(s.update(50), Router2CongestionSchedule::SOFT_RESTART);
    EXPECT_FLOAT_EQ(s.curr_weight, 1.625f);
    EXPECT_EQ(s.soft_restarts_without_global_improvement, 1);

    // Second cycle without beating global best (50) -> second soft restart
    EXPECT_EQ(s.update(60), Router2CongestionSchedule::GROW);
    EXPECT_EQ(s.update(60), Router2CongestionSchedule::GROW);
    EXPECT_EQ(s.update(60), Router2CongestionSchedule::GROW);
    EXPECT_EQ(s.update(60), Router2CongestionSchedule::SOFT_RESTART);
    EXPECT_EQ(s.soft_restarts_without_global_improvement, 2);

    // Third cycle without beating global best -> escalates to HARD_RESTART
    EXPECT_EQ(s.update(60), Router2CongestionSchedule::GROW);
    EXPECT_EQ(s.update(60), Router2CongestionSchedule::GROW);
    EXPECT_EQ(s.update(60), Router2CongestionSchedule::GROW);
    EXPECT_EQ(s.update(60), Router2CongestionSchedule::HARD_RESTART);
    EXPECT_FLOAT_EQ(s.curr_weight, 0.5f);
    EXPECT_EQ(s.soft_restarts_without_global_improvement, 0);
}

TEST(Router2CongestionTest, soft_restart_doubles_patience_for_low_overuse_and_resets_on_global_best)
{
    Router2CongestionSchedule s(0.5f, 2.0f, 3, true);
    EXPECT_EQ(s.update(12), Router2CongestionSchedule::GROW);
    // Low overuse (<=16) tolerates 2*3 = 6 stalled iterations before soft restart.
    for (int i = 0; i < 5; i++) {
        EXPECT_EQ(s.update(12), Router2CongestionSchedule::GROW);
    }
    EXPECT_EQ(s.update(12), Router2CongestionSchedule::SOFT_RESTART);
    EXPECT_EQ(s.soft_restarts_without_global_improvement, 1);

    // Beating global best resets the escalation counter.
    EXPECT_EQ(s.update(8), Router2CongestionSchedule::GROW);
    EXPECT_EQ(s.soft_restarts_without_global_improvement, 0);

    // reset_hard restores init_weight and clears counters cleanly.
    s.reset_hard();
    EXPECT_FLOAT_EQ(s.curr_weight, 0.5f);
    EXPECT_EQ(s.stalled_iters, 0);
    EXPECT_EQ(s.soft_restarts_without_global_improvement, 0);
}

TEST(Router2CongestionTest, soft_restart_large_stall_iters_does_not_overflow)
{
    Router2CongestionSchedule s(0.5f, 2.0f, std::numeric_limits<int>::max(), true);
    for (int i = 0; i < 8; i++) {
        EXPECT_EQ(s.update(4), Router2CongestionSchedule::GROW);
    }
    EXPECT_EQ(s.soft_restarts_without_global_improvement, 0);
}

TEST(Router2CongestionTest, router2_cfg_registers_and_validates_settings)
{
    auto saved_streams = log_streams;
    bool saved_nonfatal = had_nonfatal_error;
    had_nonfatal_error = false;
    init_share_dirname();
    ArchArgs args;
    args.device = "xc7a50tcsg324-1";
    std::unique_ptr<Context> ctx(new Context(args));

    // Router2Cfg must leave both keys in ctx->settings with defaults for --router2-set.
    Router2Cfg defaults(ctx.get());
    EXPECT_FALSE(defaults.soft_restart);
    EXPECT_EQ(defaults.max_stalled_iters, 10);
    ASSERT_NE(ctx->settings.find(ctx->id("router2/softRestart")), ctx->settings.end());
    ASSERT_NE(ctx->settings.find(ctx->id("router2/stallIters")), ctx->settings.end());
    EXPECT_EQ(ctx->settings.at(ctx->id("router2/softRestart")).as_string(), "0");
    EXPECT_EQ(ctx->settings.at(ctx->id("router2/stallIters")).as_string(), "10");

    // String "1"/"0", boolean Property(true), and valid integer values parse cleanly.
    ctx->settings[ctx->id("router2/softRestart")] = std::string("1");
    ctx->settings[ctx->id("router2/stallIters")] = std::string("15");
    Router2Cfg custom(ctx.get());
    EXPECT_TRUE(custom.soft_restart);
    EXPECT_EQ(custom.max_stalled_iters, 15);

    ctx->settings[ctx->id("router2/softRestart")] = Property(true);
    EXPECT_TRUE(Router2Cfg(ctx.get()).soft_restart);
    ctx->settings[ctx->id("router2/softRestart")] = std::string("0");
    EXPECT_FALSE(Router2Cfg(ctx.get()).soft_restart);

    // Invalid string values throw boost::bad_lexical_cast so --router2-set catches them.
    ctx->settings[ctx->id("router2/softRestart")] = std::string("true");
    EXPECT_THROW(Router2Cfg(ctx.get()), boost::bad_lexical_cast);
    ctx->settings[ctx->id("router2/softRestart")] = std::string("0");
    ctx->settings[ctx->id("router2/stallIters")] = std::string("abc");
    EXPECT_THROW(Router2Cfg(ctx.get()), boost::bad_lexical_cast);

    // Values below 1 are rejected via log_error().
    ctx->settings[ctx->id("router2/stallIters")] = std::string("0");
    EXPECT_THROW(Router2Cfg(ctx.get()), log_execution_error_exception);

    log_streams = saved_streams;
    had_nonfatal_error = saved_nonfatal;
}

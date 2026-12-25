/*
 *  nextpnr -- Next Generation Place and Route
 *
 *  Unit tests for post-placement timing optimisation passes on Xilinx 7-series:
 *    - collapse_critical_luts() (exact composition, disjunctive bypass, CE unfolding)
 *    - timing_move()
 *    - replicate_critical_drivers() (including CARRY4-clustered S-LUT replication)
 *    - refine_sparse_bels() (timing-driven BRAM pairwise swap)
 *
 *  Permission to use, copy, modify, and/or distribute this software for any
 *  purpose with or without fee is hereby granted, provided that the above
 *  copyright notice and this permission notice appear in all copies.
 */

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "command.h"
#include "gtest/gtest.h"
#include "log.h"
#include "nextpnr.h"
#include "timing.h"
#include "uarch/xilinx/xilinx.h"

#define HIMBAECHEL_CONSTIDS "uarch/xilinx/constids.inc"
#include "himbaechel_constids.h"

USING_NEXTPNR_NAMESPACE

namespace {

class XilinxTimingOptPassTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        init_share_dirname();
        chipArgs.device = "xc7a50tcsg324-1";
        ctx = new Context(chipArgs);
        ctx->uarch->init(ctx);
        ctx->late_init();
        xil = reinterpret_cast<XilinxImpl *>(ctx->uarch.get());
        ctx->settings[ctx->id("timing_driven")] = true;
        ctx->settings[ctx->id("auto_freq")] = false;
        ctx->settings[ctx->id("target_freq")] = 200e6f;
        ctx->settings[ctx->id("slack_redist_iter")] = 0;
        clk = ctx->createNet(ctx->id("clk"));
        vcc = ctx->createNet(ctx->id("$PACKER_VCC_NET"));
        gnd = ctx->createNet(ctx->id("$PACKER_GND_NET"));
        vcc->constant_value = id_VCC;
        gnd->constant_value = id_GND;
        // Build a BUFG driving clk so TimingAnalyser recognises clk as a clock domain
        CellInfo *bufg = ctx->createCell(ctx->id("clk_bufg"), id_BUFGCTRL);
        bufg->addInput(id_I0);
        bufg->addOutput(id_O);
        bufg->connectPort(id_O, clk);
        for (BelId b : ctx->getBels()) {
            if (ctx->getBelType(b) == id_BUFGCTRL && ctx->checkBelAvail(b)) {
                ctx->bindBel(b, bufg, STRENGTH_FIXED);
                break;
            }
        }
        ctx->addClock(clk->name, 200.0f);
    }

    void TearDown() override { delete ctx; }

    CellInfo *make_ff(const std::string &name, NetInfo *d, NetInfo *q_net = nullptr, NetInfo *ce = nullptr)
    {
        CellInfo *ff = ctx->createCell(ctx->id(name), id_SLICE_FFX);
        ff->addInput(id_CK);
        ff->addInput(id_D);
        ff->addInput(id_CE);
        ff->addInput(id_SR);
        ff->addOutput(id_Q);
        ff->attrs[id_X_ORIG_TYPE] = std::string("FDRE");
        ff->connectPort(id_CK, clk);
        if (d)
            ff->connectPort(id_D, d);
        ff->connectPort(id_CE, ce ? ce : vcc);
        ff->connectPort(id_SR, gnd);
        ff->connectPort(id_Q, q_net ? q_net : ctx->createNet(ctx->idf("%s_q", name.c_str())));
        return ff;
    }

    CellInfo *make_lut(const std::string &name, const std::vector<NetInfo *> &ins, NetInfo *out, uint64_t init)
    {
        static const IdString pins[6] = {id_A1, id_A2, id_A3, id_A4, id_A5, id_A6};
        CellInfo *lut = ctx->createCell(ctx->id(name), id_SLICE_LUTX);
        lut->addOutput(id_O6);
        lut->attrs[id_X_ORIG_PORT_O6] = std::string("O");
        lut->connectPort(id_O6, out);
        for (size_t i = 0; i < ins.size(); i++) {
            lut->addInput(pins[i]);
            lut->connectPort(pins[i], ins[i]);
            lut->attrs[ctx->idf("X_ORIG_PORT_A%zu", i + 1)] = stringf("I%zu", i);
        }
        lut->attrs[id_X_ORIG_TYPE] = stringf("LUT%zu", ins.size());
        lut->params[id_INIT] = Property(init, 1 << ins.size());
        return lut;
    }

    BelId find_free_bel_near(int x0, int y0, IdString type, int want_subz = -1)
    {
        const int gx = ctx->getGridDimX(), gy = ctx->getGridDimY();
        for (int r = 0; r <= std::max(gx, gy); r++) {
            for (int dx = -r; dx <= r; dx++) {
                for (int dy = -r; dy <= r; dy++) {
                    if (std::max(std::abs(dx), std::abs(dy)) != r)
                        continue;
                    int x = x0 + dx, y = y0 + dy;
                    if (x < 0 || y < 0 || x >= gx || y >= gy)
                        continue;
                    for (BelId b : ctx->getBelsByTile(x, y)) {
                        if (ctx->getBelType(b) != type || !ctx->checkBelAvail(b))
                            continue;
                        if (want_subz >= 0 && (ctx->getBelLocation(b).z & 0xF) != want_subz)
                            continue;
                        if (type.in(id_SLICE_LUTX, id_SLICE_FFX, id_CARRY4) && !xil->is_logic_tile(b))
                            continue;
                        return b;
                    }
                }
            }
        }
        return BelId();
    }

    void finalize_placement()
    {
        ctx->assignArchInfo();
        xil->assign_cell_tags();
        xil->cell_tags_set = true;
        for (auto &cell : ctx->cells)
            if (cell.second->bel != BelId())
                xil->notifyBelChange(cell.second->bel, cell.second.get());
    }

    // Evaluate a combinational SLICE_LUTX cone given primary input net values.
    int eval_net(NetInfo *net, const std::map<NetInfo *, int> &env) const
    {
        auto it = env.find(net);
        if (it != env.end())
            return it->second;
        if (net == gnd)
            return 0;
        if (net == vcc)
            return 1;
        CellInfo *drv = net->driver.cell;
        EXPECT_NE(drv, nullptr);
        if (!drv || drv->type != id_SLICE_LUTX)
            return 0;
        static const IdString pins[6] = {id_A1, id_A2, id_A3, id_A4, id_A5, id_A6};
        int idx = 0;
        int n_in = 0;
        for (int k = 0; k < 6; k++) {
            NetInfo *pn = drv->getPort(pins[k]);
            if (pn != nullptr) {
                if (eval_net(pn, env))
                    idx |= (1 << n_in);
                n_in++;
            }
        }
        uint64_t init = drv->params.at(id_INIT).as_int64();
        return int((init >> idx) & 1u);
    }

    void expect_all_bels_valid() const
    {
        for (auto &cell : ctx->cells) {
            if (cell.second->bel != BelId()) {
                EXPECT_TRUE(ctx->isBelLocationValid(cell.second->bel)) << ctx->nameOf(cell.second.get());
            }
        }
    }

    ArchArgs chipArgs;
    Context *ctx = nullptr;
    XilinxImpl *xil = nullptr;
    NetInfo *clk = nullptr, *vcc = nullptr, *gnd = nullptr;
};

// Two serial critical LUT3s (5 distinct inputs) collapse into one LUT5 with identical truth table.
TEST_F(XilinxTimingOptPassTest, lut_collapse_exact_composition)
{
    const int gx = ctx->getGridDimX(), gy = ctx->getGridDimY();
    std::vector<NetInfo *> ins;
    std::vector<CellInfo *> src_ffs;
    for (int i = 0; i < 5; i++) {
        CellInfo *ff = make_ff(stringf("src%d", i), gnd);
        src_ffs.push_back(ff);
        ins.push_back(ff->getPort(id_Q));
    }
    // lut_a = (in0 & in1) ^ in2  (truth table on {in0, in1, in2}: 0x6A? Check: bit m = ((m&1)&(m>>1&1)) ^ ((m>>2)&1))
    uint64_t tt_a = 0;
    for (int m = 0; m < 8; m++)
        if ((((m & 1) & ((m >> 1) & 1)) ^ ((m >> 2) & 1)) & 1)
            tt_a |= (1ULL << m);
    // lut_b = pa ? in3 : ~in4
    uint64_t tt_b = 0;
    for (int m = 0; m < 8; m++) {
        int pa = m & 1, i3 = (m >> 1) & 1, i4 = (m >> 2) & 1;
        if (pa ? i3 : !i4)
            tt_b |= (1ULL << m);
    }
    NetInfo *net_a = ctx->createNet(ctx->id("net_a"));
    NetInfo *net_b = ctx->createNet(ctx->id("net_b"));
    CellInfo *lut_a = make_lut("lut_a", {ins[0], ins[1], ins[2]}, net_a, tt_a);
    CellInfo *lut_b = make_lut("lut_b", {net_a, ins[3], ins[4]}, net_b, tt_b);
    CellInfo *dst_ff = make_ff("dst_ff", net_b);

    // Place with wide horizontal span so slack is deeply negative at 200 MHz
    for (int i = 0; i < 5; i++)
        ctx->bindBel(find_free_bel_near(4, 10 + i * 2, id_SLICE_FFX, BEL_FF), src_ffs[i], STRENGTH_WEAK);
    ctx->bindBel(find_free_bel_near(gx / 2, gy - 10, id_SLICE_LUTX, BEL_6LUT), lut_a, STRENGTH_WEAK);
    ctx->bindBel(find_free_bel_near(gx - 6, 10, id_SLICE_LUTX, BEL_6LUT), lut_b, STRENGTH_WEAK);
    ctx->bindBel(find_free_bel_near(gx - 6, gy - 10, id_SLICE_FFX, BEL_FF), dst_ff, STRENGTH_WEAK);
    finalize_placement();

    // Capture exact reference truth table over all 32 input assignments
    std::vector<int> ref(32);
    for (int m = 0; m < 32; m++) {
        std::map<NetInfo *, int> env;
        for (int i = 0; i < 5; i++)
            env[ins[i]] = (m >> i) & 1;
        ref[m] = eval_net(net_b, env);
    }

    int merged = xil->collapse_critical_luts(4, 64);
    EXPECT_GT(merged, 0);
    EXPECT_FALSE(ctx->cells.count(ctx->id("lut_a")));
    expect_all_bels_valid();

    for (int m = 0; m < 32; m++) {
        std::map<NetInfo *, int> env;
        for (int i = 0; i < 5; i++)
            env[ins[i]] = (m >> i) & 1;
        EXPECT_EQ(eval_net(net_b, env), ref[m]) << "mismatch at vector " << m;
    }
}

// Disjunctive bypass pulls a late-arriving input of LUT_A directly into LUT_B when
// combined inputs exceed 6 (7 total inputs).
TEST_F(XilinxTimingOptPassTest, lut_collapse_disjunctive_bypass)
{
    const int gx = ctx->getGridDimX(), gy = ctx->getGridDimY();
    std::vector<NetInfo *> ins;
    std::vector<CellInfo *> src_ffs;
    for (int i = 0; i < 7; i++) {
        CellInfo *ff = make_ff(stringf("bp_src%d", i), gnd);
        src_ffs.push_back(ff);
        ins.push_back(ff->getPort(id_Q));
    }
    // lut_a(in0, in1, in2, in3) = in3 | (in0 & in1 & ~in2), where in3 is late
    uint64_t tt_a = 0;
    for (int m = 0; m < 16; m++)
        if (((m >> 3) & 1) || ((m & 1) && ((m >> 1) & 1) && !((m >> 2) & 1)))
            tt_a |= (1ULL << m);
    // lut_b(pa, in4, in5, in6) = pa ^ (in4 & in5) ^ in6
    uint64_t tt_b = 0;
    for (int m = 0; m < 16; m++)
        if (((m & 1) ^ (((m >> 1) & 1) & ((m >> 2) & 1)) ^ ((m >> 3) & 1)) & 1)
            tt_b |= (1ULL << m);

    NetInfo *net_a = ctx->createNet(ctx->id("bp_a"));
    NetInfo *net_b = ctx->createNet(ctx->id("bp_b"));
    CellInfo *lut_a = make_lut("bp_lut_a", {ins[0], ins[1], ins[2], ins[3]}, net_a, tt_a);
    CellInfo *lut_b = make_lut("bp_lut_b", {net_a, ins[4], ins[5], ins[6]}, net_b, tt_b);
    CellInfo *dst_ff = make_ff("bp_dst_ff", net_b);

    // Place in0..in2, in4..in6 near lut_a/lut_b; place in3 (late!) far across the chip
    for (int i = 0; i < 7; i++) {
        int fx = (i == 3) ? 4 : (gx - 12);
        int fy = (i == 3) ? (gy - 8) : (12 + i * 2);
        ctx->bindBel(find_free_bel_near(fx, fy, id_SLICE_FFX, BEL_FF), src_ffs[i], STRENGTH_WEAK);
    }
    ctx->bindBel(find_free_bel_near(gx - 8, 16, id_SLICE_LUTX, BEL_6LUT), lut_a, STRENGTH_WEAK);
    ctx->bindBel(find_free_bel_near(gx - 6, gy - 12, id_SLICE_LUTX, BEL_6LUT), lut_b, STRENGTH_WEAK);
    ctx->bindBel(find_free_bel_near(gx - 6, gy - 10, id_SLICE_FFX, BEL_FF), dst_ff, STRENGTH_WEAK);
    finalize_placement();

    std::vector<int> ref(128);
    for (int m = 0; m < 128; m++) {
        std::map<NetInfo *, int> env;
        for (int i = 0; i < 7; i++)
            env[ins[i]] = (m >> i) & 1;
        ref[m] = eval_net(net_b, env);
    }

    int changed = xil->collapse_critical_luts(4, 64);
    EXPECT_GT(changed, 0);
    expect_all_bels_valid();

    for (int m = 0; m < 128; m++) {
        std::map<NetInfo *, int> env;
        for (int i = 0; i < 7; i++)
            env[ins[i]] = (m >> i) & 1;
        EXPECT_EQ(eval_net(net_b, env), ref[m]) << "mismatch at vector " << m;
    }
}

// Critical FF with unused hardware CE driven by LUT(Q, CE_sig, x0, x1) = CE_sig ? (x0 ^ x1) : Q
// unfolds CE_sig onto the hardware CE pin and shrinks the driving LUT.
TEST_F(XilinxTimingOptPassTest, lut_collapse_ce_unfolding)
{
    const int gx = ctx->getGridDimX(), gy = ctx->getGridDimY();
    CellInfo *ff_x0 = make_ff("ce_x0", gnd);
    CellInfo *ff_x1 = make_ff("ce_x1", gnd);
    CellInfo *ff_ce = make_ff("ce_sig_ff", gnd);
    NetInfo *q_net = ctx->createNet(ctx->id("target_q"));
    NetInfo *d_net = ctx->createNet(ctx->id("target_d"));
    CellInfo *target_ff = make_ff("target_ff", d_net, q_net, vcc);
    // LUT4(Q, CE, x0, x1) = CE ? (x0 ^ x1) : Q
    uint64_t tt = 0;
    for (int m = 0; m < 16; m++) {
        int q = m & 1, ce = (m >> 1) & 1, x0 = (m >> 2) & 1, x1 = (m >> 3) & 1;
        if (ce ? (x0 ^ x1) : q)
            tt |= (1ULL << m);
    }
    CellInfo *d_lut = make_lut("target_dlut", {q_net, ff_ce->getPort(id_Q), ff_x0->getPort(id_Q), ff_x1->getPort(id_Q)},
                               d_net, tt);

    ctx->bindBel(find_free_bel_near(4, 10, id_SLICE_FFX, BEL_FF), ff_x0, STRENGTH_WEAK);
    ctx->bindBel(find_free_bel_near(4, 14, id_SLICE_FFX, BEL_FF), ff_x1, STRENGTH_WEAK);
    ctx->bindBel(find_free_bel_near(gx - 8, gy - 12, id_SLICE_FFX, BEL_FF), ff_ce, STRENGTH_WEAK);
    ctx->bindBel(find_free_bel_near(gx - 6, gy - 10, id_SLICE_LUTX, BEL_6LUT), d_lut, STRENGTH_WEAK);
    ctx->bindBel(find_free_bel_near(gx - 6, gy - 8, id_SLICE_FFX, BEL_FF), target_ff, STRENGTH_WEAK);
    finalize_placement();

    xil->collapse_critical_luts(2, 64);

    EXPECT_EQ(target_ff->getPort(id_CE), ff_ce->getPort(id_Q));
    EXPECT_EQ(d_lut->attrs.at(id_X_ORIG_TYPE).as_string(), "LUT2");
    expect_all_bels_valid();
    // Verify reduced LUT2 computes x0 ^ x1
    for (int x0 = 0; x0 <= 1; x0++) {
        for (int x1 = 0; x1 <= 1; x1++) {
            std::map<NetInfo *, int> env = {{ff_x0->getPort(id_Q), x0}, {ff_x1->getPort(id_Q), x1}};
            EXPECT_EQ(eval_net(d_net, env), x0 ^ x1);
        }
    }
}

// timing_move pulls a detoured critical LUT closer to its driver and sink.
TEST_F(XilinxTimingOptPassTest, timing_move_reduces_critical_detour)
{
    const int gx = ctx->getGridDimX(), gy = ctx->getGridDimY();
    CellInfo *src_ff = make_ff("tm_src", gnd);
    NetInfo *lut_out = ctx->createNet(ctx->id("tm_out"));
    CellInfo *lut = make_lut("tm_lut", {src_ff->getPort(id_Q)}, lut_out, 0b10);
    CellInfo *dst_ff = make_ff("tm_dst", lut_out);

    ctx->bindBel(find_free_bel_near(gx - 8, 12, id_SLICE_FFX, BEL_FF), src_ff, STRENGTH_FIXED);
    ctx->bindBel(find_free_bel_near(gx - 8, 14, id_SLICE_FFX, BEL_FF), dst_ff, STRENGTH_FIXED);
    // Strand lut far away so the path fails 200 MHz
    BelId far_bel = find_free_bel_near(4, gy - 10, id_SLICE_LUTX, BEL_6LUT);
    ctx->bindBel(far_bel, lut, STRENGTH_WEAK);
    finalize_placement();

    const Loc before = ctx->getBelLocation(lut->bel);
    const Loc src_loc = ctx->getBelLocation(src_ff->bel);
    const int dist_before = std::abs(before.x - src_loc.x) + std::abs(before.y - src_loc.y);

    xil->timing_move();

    const Loc after = ctx->getBelLocation(lut->bel);
    const int dist_after = std::abs(after.x - src_loc.x) + std::abs(after.y - src_loc.y);
    EXPECT_LT(dist_after, dist_before);
    expect_all_bels_valid();
}

// Replicating a high-fanout CARRY4-clustered S-LUT keeps the original inside its CARRY4
// cluster while moving distant fabric sinks onto a standalone copy, with all tiles legal.
TEST_F(XilinxTimingOptPassTest, replicate_critical_carry_s_lut_keeps_cluster_legal)
{
    const int gx = ctx->getGridDimX(), gy = ctx->getGridDimY();
    CellInfo *src_ff = make_ff("rc_src", gnd);
    NetInfo *s0_net = ctx->createNet(ctx->id("rc_s0"));
    CellInfo *s0_lut = make_lut("rc_s0_lut", {src_ff->getPort(id_Q)}, s0_net, 0b10);
    CellInfo *c4 = ctx->createCell(ctx->id("rc_c4"), id_CARRY4);
    c4->addInput(id_CYINIT);
    c4->addInput(id_S0);
    c4->addInput(id_DI0);
    c4->addOutput(id_O0);
    c4->connectPort(id_CYINIT, gnd);
    c4->connectPort(id_S0, s0_net);
    c4->connectPort(id_DI0, gnd);
    NetInfo *o0_net = ctx->createNet(ctx->id("rc_o0"));
    c4->connectPort(id_O0, o0_net);
    CellInfo *o0_ff = make_ff("rc_o0_ff", o0_net);

    // Cluster s0_lut with c4 just as pack_carries() does
    c4->cluster = c4->name;
    c4->constr_abs_z = true;
    c4->constr_z = BEL_CARRY4;
    s0_lut->cluster = c4->name;
    s0_lut->constr_x = 0;
    s0_lut->constr_y = 0;
    s0_lut->constr_abs_z = true;
    s0_lut->constr_z = BEL_6LUT;
    c4->constr_children.push_back(s0_lut);

    BelId c4_bel = find_free_bel_near(6, 12, id_CARRY4);
    ASSERT_NE(c4_bel, BelId());
    Loc c4_loc = ctx->getBelLocation(c4_bel);
    Loc lut_loc(c4_loc.x, c4_loc.y, (c4_loc.z & ~0x3F) | BEL_6LUT);
    BelId lut_bel = ctx->getBelByLocation(lut_loc);
    ASSERT_NE(lut_bel, BelId());
    ctx->bindBel(c4_bel, c4, STRENGTH_STRONG);
    ctx->bindBel(lut_bel, s0_lut, STRENGTH_STRONG);
    ctx->bindBel(find_free_bel_near(gx / 2, gy / 2, id_SLICE_FFX, BEL_FF), src_ff, STRENGTH_FIXED);
    ctx->bindBel(find_free_bel_near(c4_loc.x, c4_loc.y + 2, id_SLICE_FFX, BEL_FF), o0_ff, STRENGTH_FIXED);

    // Create 24 far FF sinks driven by s0_net across two spatially separated clusters
    std::vector<CellInfo *> far_ffs;
    for (int i = 0; i < 24; i++) {
        CellInfo *ff = make_ff(stringf("rc_far%d", i), s0_net);
        const int fx = (i < 12) ? (gx - 6) : (gx - 6);
        const int fy = (i < 12) ? (10 + (i / 4) * 2) : (gy - 10 - ((i - 12) / 4) * 2);
        BelId fb = find_free_bel_near(fx, fy, id_SLICE_FFX, BEL_FF);
        ASSERT_NE(fb, BelId());
        ctx->bindBel(fb, ff, STRENGTH_FIXED);
        far_ffs.push_back(ff);
    }
    finalize_placement();

    int split = xil->replicate_critical_drivers();
    EXPECT_GT(split, 0);
    // Original S-LUT remains intact in CARRY4 cluster and still drives CARRY4.S0
    EXPECT_EQ(s0_lut->bel, lut_bel);
    EXPECT_EQ(c4->getPort(id_S0), s0_net);
    // At least some far sinks moved onto a standalone copy
    int on_copy = 0;
    for (CellInfo *ff : far_ffs)
        if (ff->getPort(id_D) != s0_net)
            on_copy++;
    EXPECT_GT(on_copy, 0);
    expect_all_bels_valid();
}

// Timing-driven sparse refinement swaps two placed RAMB36E1s when each is closer
// to the other's critical readers.
TEST_F(XilinxTimingOptPassTest, sparse_refine_swaps_crossed_brams)
{
    std::vector<BelId> brams;
    for (BelId b : ctx->getBels())
        if (ctx->getBelType(b) == id_RAMB36E1_RAMB36E1 && ctx->checkBelAvail(b))
            brams.push_back(b);
    ASSERT_GE(brams.size(), 2u);
    std::sort(brams.begin(), brams.end(), [&](BelId a, BelId b) {
        Loc la = ctx->getBelLocation(a), lb = ctx->getBelLocation(b);
        return (la.x + la.y) < (lb.x + lb.y);
    });
    BelId b_lo = brams.front(), b_hi = brams.back();
    Loc l_lo = ctx->getBelLocation(b_lo), l_hi = ctx->getBelLocation(b_hi);

    auto make_bram = [&](const std::string &name, NetInfo *&dout) {
        CellInfo *r = ctx->createCell(ctx->id(name), id_RAMB36E1_RAMB36E1);
        const IdString id_doado0 = ctx->id("DOADO0");
        for (const char *cp : {"CLKARDCLKL", "CLKARDCLKU", "CLKBWRCLKL", "CLKBWRCLKU"}) {
            IdString id_cp = ctx->id(cp);
            r->addInput(id_cp);
            r->connectPort(id_cp, clk);
        }
        r->addOutput(id_doado0);
        dout = ctx->createNet(ctx->idf("%s_do", name.c_str()));
        r->connectPort(id_doado0, dout);
        return r;
    };
    NetInfo *do0 = nullptr, *do1 = nullptr;
    CellInfo *bram0 = make_bram("sr_bram0", do0);
    CellInfo *bram1 = make_bram("sr_bram1", do1);
    // Place bram0 at b_lo but its reader FF near b_hi; bram1 at b_hi with its reader FF near b_lo
    ctx->bindBel(b_lo, bram0, STRENGTH_WEAK);
    ctx->bindBel(b_hi, bram1, STRENGTH_WEAK);
    CellInfo *ff0 = make_ff("sr_ff0", do0);
    CellInfo *ff1 = make_ff("sr_ff1", do1);
    ctx->bindBel(find_free_bel_near(l_hi.x, l_hi.y, id_SLICE_FFX, BEL_FF), ff0, STRENGTH_WEAK);
    ctx->bindBel(find_free_bel_near(l_lo.x, l_lo.y, id_SLICE_FFX, BEL_FF), ff1, STRENGTH_WEAK);
    // Occupy all remaining RAMB36E1 sites with fixed dummy cells so only a pairwise swap can improve timing
    int dummy_i = 0;
    for (BelId b : brams) {
        if (b == b_lo || b == b_hi)
            continue;
        CellInfo *dum = ctx->createCell(ctx->idf("sr_dum%d", dummy_i++), id_RAMB36E1_RAMB36E1);
        ctx->bindBel(b, dum, STRENGTH_FIXED);
    }
    finalize_placement();

    xil->refine_sparse_bels(1500);

    EXPECT_EQ(bram0->bel, b_hi);
    EXPECT_EQ(bram1->bel, b_lo);
    expect_all_bels_valid();
}

} // namespace

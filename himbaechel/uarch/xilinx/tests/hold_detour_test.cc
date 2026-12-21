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
#include <map>
#include <queue>
#include <vector>
#include "command.h"
#include "gtest/gtest.h"
#include "nextpnr.h"
#include "uarch/xilinx/extra_data.h"
#include "uarch/xilinx/xilinx.h"

#define HIMBAECHEL_CONSTIDS "uarch/xilinx/constids.inc"
#include "himbaechel_constids.h"

USING_NEXTPNR_NAMESPACE

// A short arc from a flop to the write address of the LUT RAMs of a SLICEM, which hold-fix lengthens with a routing
// detour. In a SLICEM the write address of all four LUTs comes from the D LUT's pins: one wire carries the WA3 of the four
// LUTs and the D LUT's A3, so a detour of that wire delays all five ports. Around a block of LUT RAMs the wire where the
// net branches off to that one often has no other exit free.
class XilinxHoldDetourTest : public ::testing::Test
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
        build_the_arc();
    }

    virtual void TearDown() { delete ctx; }

    // The 6LUT bel of position `pos` (0 = A ... 3 = D) of the SLICEM in tile (x, y), if the tile has one.
    BelId slicem_lut(int x, int y, int pos) const
    {
        for (BelId bel : ctx->getBelsByTile(x, y)) {
            const bool is_lut = ctx->getBelType(bel) == id_SLICE_LUTX;
            if (!is_lut)
                continue;
            const Loc l = ctx->getBelLocation(bel);
            const bool is_6lut_of_pos = (l.z & 0xF) == BEL_6LUT && ((l.z >> 4) & 3) == pos;
            const bool takes_a_write_address = ctx->getBelPinWire(bel, id_WA3) != WireId();
            const bool is_the_bel = is_6lut_of_pos && takes_a_write_address;
            if (is_the_bel)
                return bel;
        }
        return BelId();
    }

    BelId first_ff(int x, int y) const
    {
        for (BelId bel : ctx->getBelsByTile(x, y)) {
            const bool is_ff = ctx->getBelType(bel) == id_SLICE_FFX;
            if (is_ff)
                return bel;
        }
        return BelId();
    }

    delay_t step(PipId pip) const
    {
        return ctx->getPipDelay(pip).maxDelay() + ctx->getWireDelay(ctx->getPipDstWire(pip)).maxDelay();
    }

    // The shortest route from the net's routing tree to `sink`, over free wires near the arc, bound to the net.
    bool route_to(WireId sink)
    {
        const int x0 = std::min(src_loc.x, ram_loc.x) - 3, x1 = std::max(src_loc.x, ram_loc.x) + 3;
        const int y0 = std::min(src_loc.y, ram_loc.y) - 3, y1 = std::max(src_loc.y, ram_loc.y) + 3;
        dict<WireId, delay_t> dist;
        dict<WireId, PipId> via;
        typedef std::pair<delay_t, WireId> QE;
        std::priority_queue<QE, std::vector<QE>, std::greater<QE>> pq;
        for (auto &w : net->wires) {
            dist[w.first] = 0;
            pq.push({0, w.first});
        }
        while (!pq.empty()) {
            const QE e = pq.top();
            pq.pop();
            const bool stale = e.first > dist.at(e.second);
            if (stale)
                continue;
            const bool reached = e.second == sink;
            if (reached)
                break;
            for (PipId p : ctx->getPipsDownhill(e.second)) {
                const WireId n = ctx->getPipDstWire(p);
                const BoundingBox bb = ctx->getRouteBoundingBox(n, n);
                const int x = (bb.x0 + bb.x1) / 2, y = (bb.y0 + bb.y1) / 2;
                const bool in_box = x >= x0 && x <= x1 && y >= y0 && y <= y1;
                const bool free_wire = ctx->getBoundWireNet(n) == nullptr && ctx->checkPipAvailForNet(p, net);
                const bool candidate = in_box && free_wire;
                if (!candidate)
                    continue;
                const delay_t nd = e.first + step(p);
                const bool shorter = !dist.count(n) || nd < dist.at(n);
                if (shorter) {
                    dist[n] = nd;
                    via[n] = p;
                    pq.push({nd, n});
                }
            }
        }
        const bool sink_reached = dist.count(sink) != 0;
        if (!sink_reached)
            return false;
        std::vector<PipId> path;
        for (WireId w = sink; !net->wires.count(w); w = ctx->getPipSrcWire(via.at(w)))
            path.push_back(via.at(w));
        for (int i = int(path.size()) - 1; i >= 0; i--)
            ctx->bindPip(path[i], net, STRENGTH_WEAK);
        return true;
    }

    // A flop in a slice tile a few columns from a SLICEM, driving the WA3 of its four LUT RAMs and the D LUT's A3.
    void build_the_arc()
    {
        const int cx = ctx->getGridDimX() / 2, cy = ctx->getGridDimY() / 2;
        BelId ram_bels[4];
        BelId ff_bel;
        for (int d = 0; d < 30 && ff_bel == BelId(); d++) {
            for (int dx = -d; dx <= d && ff_bel == BelId(); dx++) {
                const int x = cx + dx, y = cy + d - std::abs(dx);
                bool slicem = true;
                for (int pos = 0; pos < 4; pos++) {
                    ram_bels[pos] = slicem_lut(x, y, pos);
                    slicem = slicem && ram_bels[pos] != BelId();
                }
                const bool tile_has_a_slicem = slicem;
                if (!tile_has_a_slicem)
                    continue;
                for (int ox = 3; ox <= 6 && ff_bel == BelId(); ox++)
                    ff_bel = first_ff(x - ox, y);
            }
        }
        ASSERT_NE(ff_bel, BelId());
        src_loc = ctx->getBelLocation(ff_bel);
        ram_loc = ctx->getBelLocation(ram_bels[0]);

        net = ctx->createNet(ctx->id("waddr3"));
        CellInfo *ff = ctx->createCell(ctx->id("ff"), id_SLICE_FFX);
        ff->addOutput(id_Q);
        ff->connectPort(id_Q, net);
        const char *names[4] = {"ram_a", "ram_b", "ram_c", "ram_d"};
        for (int pos = 0; pos < 4; pos++) {
            CellInfo *ram = ctx->createCell(ctx->id(names[pos]), id_SLICE_LUTX);
            ram->attrs[id_X_LUT_AS_DRAM] = std::string("1");
            ram->addInput(id_WA3);
            ram->connectPort(id_WA3, net);
            const bool reads_its_own_address = pos == 3;
            if (reads_its_own_address) {
                ram->addInput(id_A3);
                ram->connectPort(id_A3, net);
            }
            rams[pos] = ram;
        }
        ctx->assignArchInfo();
        xil->assign_cell_tags();
        ctx->bindBel(ff_bel, ff, STRENGTH_STRONG);
        for (int pos = 0; pos < 4; pos++)
            ctx->bindBel(ram_bels[pos], rams[pos], STRENGTH_STRONG);

        ctx->bindWire(ctx->getNetinfoSourceWire(net), net, STRENGTH_WEAK);
        for (auto &usr : net->users)
            ASSERT_TRUE(route_to(ctx->getNetinfoSinkWire(net, usr, 0)));
    }

    // The delay of the route from the net's source to `usr`, as hold-fix counts it.
    delay_t route_delay(const PortRef &usr) const
    {
        delay_t d = 0;
        WireId w = ctx->getNetinfoSinkWire(net, usr, 0);
        for (int guard = 0; guard < 10000; guard++) {
            const auto it = net->wires.find(w);
            const bool reached_the_source = it == net->wires.end() || it->second.pip == PipId();
            if (reached_the_source)
                return d;
            d += step(it->second.pip);
            w = ctx->getPipSrcWire(it->second.pip);
        }
        return -1;
    }

    // The routing is one tree from the source: every wire bound to the net is driven by a pip from a wire of the net,
    // every port is reached, and no wire hangs off it unused.
    bool net_is_a_tree() const
    {
        const WireId source = ctx->getNetinfoSourceWire(net);
        pool<WireId> used;
        for (auto &usr : net->users) {
            WireId w = ctx->getNetinfoSinkWire(net, usr, 0);
            for (int guard = 0; w != source; guard++) {
                const bool lost = guard > 10000 || !net->wires.count(w) || net->wires.at(w).pip == PipId();
                if (lost)
                    return false;
                used.insert(w);
                w = ctx->getPipSrcWire(net->wires.at(w).pip);
            }
            used.insert(w);
        }
        for (auto &w : net->wires) {
            const bool bound_elsewhere = ctx->getBoundWireNet(w.first) != net;
            const bool hangs_unused = !used.count(w.first);
            const bool bad_wire = bound_elsewhere || hangs_unused;
            if (bad_wire)
                return false;
        }
        return true;
    }

    // The arc to the four WA3 becomes a branch of the net with no other exit free: the A LUT's A1 joins the net, routed
    // from its tree; the wire where its route leaves the route to the WA3 is the branch, and every other wire that
    // branch reaches is taken by another net. Returns the A1, or a PortRef with no cell if it could not be routed.
    PortRef leave_the_branch_no_exit()
    {
        PortRef other;
        rams[0]->addInput(id_A1);
        rams[0]->connectPort(id_A1, net);
        ctx->assignArchInfo();
        xil->assign_cell_tags();
        const bool routed = route_to(ctx->getNetinfoSinkWire(net, port(rams[0], id_A1), 0));
        if (!routed)
            return other;
        other = port(rams[0], id_A1);
        dict<WireId, int> children;
        for (auto &w : net->wires) {
            const bool has_a_pip = w.second.pip != PipId();
            if (has_a_pip)
                children[ctx->getPipSrcWire(w.second.pip)]++;
        }
        WireId branch = ctx->getNetinfoSinkWire(net, port(rams[0], id_WA3), 0);
        for (int guard = 0; guard < 1000; guard++) {
            const bool is_the_branch = children.count(branch) != 0 && children.at(branch) > 1;
            const bool reached_the_source = net->wires.at(branch).pip == PipId();
            const bool stop = is_the_branch || reached_the_source;
            if (stop)
                break;
            branch = ctx->getPipSrcWire(net->wires.at(branch).pip);
        }
        NetInfo *block = ctx->createNet(ctx->id("block"));
        for (PipId p : ctx->getPipsDownhill(branch)) {
            const WireId d = ctx->getPipDstWire(p);
            const bool exit_is_free = ctx->getBoundWireNet(d) == nullptr;
            if (exit_is_free)
                ctx->bindWire(d, block, STRENGTH_STRONG);
        }
        return other;
    }

    std::map<std::pair<int, int>, std::pair<PipId, int>> routing() const
    {
        std::map<std::pair<int, int>, std::pair<PipId, int>> r;
        for (auto &w : net->wires)
            r[std::make_pair(w.first.tile, w.first.index)] = std::make_pair(w.second.pip, int(w.second.strength));
        return r;
    }

    PortRef port(CellInfo *cell, IdString name) const
    {
        PortRef pr;
        pr.cell = cell;
        pr.port = name;
        return pr;
    }

    ArchArgs chipArgs;
    Context *ctx;
    XilinxImpl *xil;
    NetInfo *net = nullptr;
    CellInfo *rams[4] = {nullptr, nullptr, nullptr, nullptr};
    Loc src_loc, ram_loc;
};

// The wire the net branches at, above the arc to the four WA3, has no exit left: the detour leaves the net's tree
// elsewhere. All five ports get the delay asked for, and little more; the net stays one tree, the A1 in it (its delay
// moves a little: a pip's delay depends on the load of the wire it leaves, and that load changes).
TEST_F(XilinxHoldDetourTest, a_short_arc_to_a_lut_ram_write_address_gets_a_detour_when_its_branch_has_no_exit_left)
{
    std::vector<PortRef> ports;
    for (int pos = 0; pos < 4; pos++)
        ports.push_back(port(rams[pos], id_WA3));
    ports.push_back(port(rams[3], id_A3));
    const PortRef other = leave_the_branch_no_exit();
    ASSERT_NE(other.cell, nullptr);

    std::vector<delay_t> before;
    for (auto &p : ports)
        before.push_back(route_delay(p));
    const delay_t extra = ctx->getDelayFromNS(0.1), overshoot = ctx->getDelayFromNS(0.5);

    ASSERT_TRUE(xil->detour_hold_arc(net, ports[0], extra, overshoot));
    for (size_t i = 0; i < ports.size(); i++) {
        const delay_t after = route_delay(ports[i]);
        EXPECT_GE(after, before[i] + extra);
        EXPECT_LE(after, before[i] + extra + overshoot);
    }
    EXPECT_TRUE(net_is_a_tree());
}

// A detour that cannot be found leaves the routing exactly as it was.
TEST_F(XilinxHoldDetourTest, a_detour_that_cannot_be_found_leaves_the_routing_as_it_was)
{
    const auto before = routing();
    const delay_t extra = ctx->getDelayFromNS(20.0), overshoot = ctx->getDelayFromNS(0.5);
    EXPECT_FALSE(xil->detour_hold_arc(net, port(rams[0], id_WA3), extra, overshoot));
    EXPECT_EQ(routing(), before);
    EXPECT_TRUE(net_is_a_tree());
}

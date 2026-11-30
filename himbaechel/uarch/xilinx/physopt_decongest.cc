/*
 *  nextpnr -- Next Generation Place and Route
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

// An initial routing of the whole design, and a placement change where it overflows.
//
//   -o route-probe=<iterations>[,<rounds>]     (8 iterations, 1 round, when given without a value)
//
// The router negotiates most of its overuse away in its first few iterations and then spends
// a hundred more on a few hundred wires that stay contested: places where the LUTs of a few
// tiles want more of the wires around them than there are.  No route cures that; moving a LUT
// does.  So, before the router proper: route everything for a few iterations (router2_probe,
// which binds nothing), take the wires still used by more than one net, and move free-standing
// LUTs that sit beside them to free LUT sites a few tiles away where nothing is contested --
// the site that lengthens the LUT's nets least.  The router then starts from nothing on the
// changed placement.  This is the pair Vivado's router logs as "Initial Routing" and
// "Incr Placement Change".
//
// Only LUTs that stand alone are moved: no cluster (carry, MUXF, a packed flip-flop), no
// 5LUT sharing the position's pins at either end, since fixup_placement() has already given
// such pairs their pin assignment.  Flip-flops stay, as the clocks are already routed to them.

#include "log.h"
#include "nextpnr.h"
#include "router2.h"
#include "timing.h"
#include "util.h"
#include "xilinx.h"

#define GEN_INIT_CONSTIDS
#define HIMBAECHEL_CONSTIDS "uarch/xilinx/constids.inc"
#include "himbaechel_constids.h"

NEXTPNR_NAMESPACE_BEGIN

namespace {
constexpr int NEAR = 2;         // a LUT this close (tiles) to a contested wire is a candidate
constexpr int RADIUS = 8;       // how far a LUT may go
constexpr int MAX_GROWTH = 10;  // tiles of half-perimeter its nets may grow by
constexpr int MAX_NET_USERS = 64;
} // namespace

void XilinxImpl::relieve_overflow(const Router2Cfg &cfg)
{
    // once, before the first routing: later router runs (hold repair) start from a routed design
    if (!ctx->args.options.count("route-probe") || route_probe_done)
        return;
    route_probe_done = true;
    int iters = 8, rounds = 1;
    {
        std::string v = ctx->args.options.at("route-probe").as<std::string>();
        if (!v.empty())
            iters = std::max(1, std::atoi(v.c_str()));
        auto comma = v.find(',');
        if (comma != std::string::npos)
            rounds = std::max(1, std::atoi(v.c_str() + comma + 1));
    }

    auto partner5 = [&](BelId lut6) {
        Loc l = ctx->getBelLocation(lut6);
        l.z = (l.z & ~0xF) | BEL_5LUT;
        return ctx->getBelByLocation(l);
    };
    auto movable = [&](const CellInfo *ci) {
        if (ci->type != id_SLICE_LUTX || ci->bel == BelId() || ci->belStrength > STRENGTH_STRONG)
            return false;
        if (ci->cluster != ClusterId() || !ci->constr_children.empty())
            return false;
        if (ci->attrs.count(id_X_LUT_AS_SRL) || ci->attrs.count(id_X_LUT_AS_DRAM))
            return false;
        if ((ctx->getBelLocation(ci->bel).z & 0xF) != BEL_6LUT)
            return false;
        BelId p5 = partner5(ci->bel);
        if (p5 != BelId() && ctx->getBoundBelCell(p5) != nullptr)
            return false;
        for (auto &p : ci->ports)
            if (p.second.type == PORT_OUT && p.first != id_O6 && p.second.net != nullptr)
                return false;
        return true;
    };
    // half-perimeter of the cell's nets, with the cell at `at`
    auto wirelen = [&](const CellInfo *ci, Loc at) {
        int total = 0;
        for (auto &p : ci->ports) {
            const NetInfo *net = p.second.net;
            if (net == nullptr || net->driver.cell == nullptr || int(net->users.entries()) > MAX_NET_USERS)
                continue;
            int x0 = at.x, x1 = at.x, y0 = at.y, y1 = at.y;
            auto add = [&](const CellInfo *c) {
                if (c == ci || c->bel == BelId())
                    return;
                Loc l = ctx->getBelLocation(c->bel);
                x0 = std::min(x0, l.x);
                x1 = std::max(x1, l.x);
                y0 = std::min(y0, l.y);
                y1 = std::max(y1, l.y);
            };
            add(net->driver.cell);
            for (auto &usr : net->users)
                add(usr.cell);
            total += (x1 - x0) + (y1 - y0);
        }
        return total;
    };

    for (int round = 1; round <= rounds; round++) {
        Router2Overflow ov;
        router2_probe(ctx, cfg, iters, ov);
        if (ov.wires.empty()) {
            log_info("route-probe: round %d: no wire is contested within %d iterations\n", round, iters);
            break;
        }
        dict<std::pair<int, int>, int> hot;
        for (auto &w : ov.wires)
            ++hot[std::make_pair(w.x, w.y)];
        auto pressure = [&](int x, int y, int r) {
            int n = 0;
            for (int dy = -r; dy <= r; dy++)
                for (int dx = -r; dx <= r; dx++) {
                    auto f = hot.find(std::make_pair(x + dx, y + dy));
                    if (f != hot.end())
                        n += f->second;
                }
            return n;
        };

        // the LUTs beside contested wires, by how many of them each touches
        dict<IdString, int> score;
        for (auto &w : ov.wires) {
            pool<IdString> seen;
            auto consider = [&](CellInfo *c) {
                if (c == nullptr || c->bel == BelId() || seen.count(c->name))
                    return;
                Loc l = ctx->getBelLocation(c->bel);
                if (std::abs(l.x - w.x) > NEAR || std::abs(l.y - w.y) > NEAR)
                    return;
                seen.insert(c->name);
                if (movable(c))
                    ++score[c->name];
            };
            for (NetInfo *net : w.nets) {
                consider(net->driver.cell);
                if (int(net->users.entries()) <= MAX_NET_USERS)
                    for (auto &usr : net->users)
                        consider(usr.cell);
            }
        }
        std::vector<std::pair<int, IdString>> order;
        for (auto &s : score)
            order.emplace_back(-s.second, s.first);
        std::sort(order.begin(), order.end(), [&](const std::pair<int, IdString> &a, const std::pair<int, IdString> &b) {
            return a.first != b.first ? a.first < b.first : a.second.str(ctx) < b.second.str(ctx);
        });

        // cells on the worst paths stay where the placer and the move pass put them
        TimingAnalyser tmg(ctx);
        tmg.setup();
        tmg.run();
        delay_t wns = std::numeric_limits<delay_t>::max();
        dict<IdString, delay_t> cell_slack;
        for (auto &o : order) {
            CellInfo *ci = ctx->cells.at(o.second).get();
            delay_t arrival, slack;
            if (tmg.get_arrival_slack(CellPortKey(ci->name, id_O6), arrival, slack))
                cell_slack[ci->name] = slack;
        }
        for (auto &cell : ctx->cells)
            for (auto &p : cell.second->ports) {
                delay_t arrival, slack;
                if (p.second.net != nullptr && tmg.get_arrival_slack(CellPortKey(cell.first, p.first), arrival, slack))
                    wns = std::min(wns, slack);
            }
        const delay_t keep_below = wns == std::numeric_limits<delay_t>::max() ? wns : wns + delay_t(1000);

        dict<std::pair<int, int>, int> moved_near; // moves made out of each tile's neighbourhood
        int moves = 0, grown = 0, critical = 0, nowhere = 0;
        for (auto &o : order) {
            CellInfo *ci = ctx->cells.at(o.second).get();
            auto fs = cell_slack.find(ci->name);
            if (fs != cell_slack.end() && fs->second < keep_below) {
                ++critical;
                continue;
            }
            BelId old_bel = ci->bel;
            Loc old = ctx->getBelLocation(old_bel);
            int already = 0;
            for (int dy = -NEAR; dy <= NEAR; dy++)
                for (int dx = -NEAR; dx <= NEAR; dx++) {
                    auto f = moved_near.find(std::make_pair(old.x + dx, old.y + dy));
                    if (f != moved_near.end())
                        already += f->second;
                }
            if (already * 2 >= pressure(old.x, old.y, NEAR) + 1)
                continue; // this neighbourhood has given up its share
            const int base = wirelen(ci, old);
            BelId best;
            int best_cost = std::numeric_limits<int>::max(), best_growth = 0;
            for (int dy = -RADIUS; dy <= RADIUS; dy++)
                for (int dx = -RADIUS; dx <= RADIUS; dx++) {
                    int x = old.x + dx, y = old.y + dy;
                    if (x < 0 || y < 0 || x >= ctx->getGridDimX() || y >= ctx->getGridDimY())
                        continue;
                    if (std::abs(dx) <= NEAR && std::abs(dy) <= NEAR)
                        continue;
                    if (pressure(x, y, NEAR) > 0)
                        continue;
                    int used = 0;
                    BelId free_bel;
                    for (int e = 0; e < 8; e++) {
                        BelId b6 = ctx->getBelByLocation(Loc(x, y, (e << 4) | BEL_6LUT));
                        if (b6 == BelId() || !ctx->isValidBelForCellType(ci->type, b6))
                            break; // not a logic tile: z means something else there
                        BelId b5 = ctx->getBelByLocation(Loc(x, y, (e << 4) | BEL_5LUT));
                        bool free6 = ctx->getBoundBelCell(b6) == nullptr && ctx->checkBelAvail(b6);
                        bool free5 = b5 == BelId() || ctx->getBoundBelCell(b5) == nullptr;
                        if (free6 && free5) {
                            if (free_bel == BelId())
                                free_bel = b6;
                        } else {
                            ++used;
                        }
                    }
                    if (free_bel == BelId() || used > 5)
                        continue;
                    int growth = wirelen(ci, Loc(x, y, 0)) - base;
                    if (growth > MAX_GROWTH)
                        continue;
                    int cost = growth * 2 + used;
                    if (cost < best_cost) {
                        best_cost = cost;
                        best = free_bel;
                        best_growth = growth;
                    }
                }
            if (best == BelId()) {
                ++nowhere;
                continue;
            }
            ctx->unbindBel(old_bel);
            ctx->bindBel(best, ci, STRENGTH_WEAK);
            if (!ctx->isBelLocationValid(best) || !ctx->isBelLocationValid(old_bel)) {
                ctx->unbindBel(best);
                ctx->bindBel(old_bel, ci, STRENGTH_WEAK);
                ++nowhere;
                continue;
            }
            ++moves;
            grown += best_growth;
            ++moved_near[std::make_pair(old.x, old.y)];
        }
        log_info("route-probe: round %d: %d contested wires in %d tiles; %d LUTs beside them, %d moved (their nets "
                 "%+d tiles longer in all), %d kept for timing, %d with nowhere to go\n",
                 round, int(ov.wires.size()), int(hot.size()), int(order.size()), moves, grown, critical, nowhere);
        if (moves == 0)
            break;
    }
}

NEXTPNR_NAMESPACE_END

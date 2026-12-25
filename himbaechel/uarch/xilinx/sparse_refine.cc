/*
 *  nextpnr -- Next Generation Place and Route
 *
 *  Post-placement refinement of the cells on sparse bel types: DSP48E1 and
 *  block RAM (RAMB36E1, RAMB18E1).
 *
 *  Their bels sit in a few columns five rows apart, so the analytical placer's
 *  spreading, which pushes the dense logic a tile at a time, moves a DSP or
 *  BRAM a column at a time; the annealer afterwards proposes moves within a
 *  shrinking radius that rarely reaches the next free site.
 *
 *  Each movable cell (worst slack first when timing-driven) is offered every
 *  free bel of its type and moves to the legal site that best improves its
 *  timing slack (for failing cells) and criticality-weighted half-perimeter
 *  wirelength (without introducing new timing violations).  Passes repeat
 *  while anything moves.  Cells a user pinned or that belong to a cascade
 *  cluster stay.
 *
 *  Permission to use, copy, modify, and/or distribute this software for any
 *  purpose with or without fee is hereby granted, provided that the above
 *  copyright notice and this permission notice appear in all copies.
 */

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <vector>

#include "log.h"
#include "nextpnr.h"
#include "timing.h"
#include "xilinx.h"

#define HIMBAECHEL_CONSTIDS "uarch/xilinx/constids.inc"
#include "himbaechel_constids.h"

NEXTPNR_NAMESPACE_BEGIN

namespace {

constexpr delay_t NO_TIME = std::numeric_limits<delay_t>::max();

struct Box
{
    int x0 = std::numeric_limits<int>::max(), y0 = std::numeric_limits<int>::max();
    int x1 = std::numeric_limits<int>::min(), y1 = std::numeric_limits<int>::min();
    bool empty() const { return x0 > x1; }
    void add(int x, int y)
    {
        x0 = std::min(x0, x);
        x1 = std::max(x1, x);
        y0 = std::min(y0, y);
        y1 = std::max(y1, y);
    }
    // Isotropic grid distance matching measured 7-series delay (~19 ps/tile in both X and Y)
    int64_t hpwl() const { return empty() ? 0 : int64_t(x1 - x0) + (y1 - y0); }
};

struct TimedInArc
{
    IdString pin;
    Loc src_loc;
    IdString src_pin;
    delay_t src_arrival = 0;
    delay_t required = NO_TIME;
};

struct TimedOutArc
{
    IdString pin;
    Loc dst_loc;
    IdString dst_pin;
    delay_t src_arrival = 0;
    delay_t dst_required = NO_TIME;
    delay_t fo_penalty = 0;
};

} // namespace

void XilinxImpl::refine_sparse_bels(delay_t target_slack)
{
    const bool tmdriv = ctx->setting<bool>("timing_driven");
    // Default on when timing-driven; -o sparse-refine=off (or 0) disables it.
    const std::string opt = ctx->args.options.count("sparse-refine")
                                    ? ctx->args.options.at("sparse-refine").as<std::string>()
                                    : (tmdriv ? "on" : "off");
    if (opt == "off" || opt == "0")
        return;
    if (opt != "on" && opt != "1")
        log_error("-o sparse-refine=%s: expected on, 1, off or 0\n", opt.c_str());

    const int max_passes = 8;
    const int big_net = 2000; // a clock or reset: moving one pin changes nothing worth the time

    pool<IdString> sparse_types;
    sparse_types.insert(id_DSP48E1_DSP48E1);
    sparse_types.insert(id_RAMB36E1_RAMB36E1);
    sparse_types.insert(id_RAMB18E1_RAMB18E1);

    // The movable cells, and the free bels of each type
    std::vector<CellInfo *> cells;
    std::map<IdString, std::vector<BelId>> free_bels;
    for (auto &cell : ctx->cells) {
        CellInfo *ci = cell.second.get();
        if (!sparse_types.count(ci->type) || ci->bel == BelId())
            continue;
        const bool pinned_or_in_a_cascade = ci->belStrength > STRENGTH_STRONG || ci->cluster != ClusterId();
        if (pinned_or_in_a_cascade)
            continue;
        cells.push_back(ci);
    }
    if (cells.empty())
        return;
    std::sort(cells.begin(), cells.end(), [](CellInfo *a, CellInfo *b) { return a->name < b->name; });
    for (auto bel : ctx->getBels()) {
        IdString type = ctx->getBelType(bel);
        if (sparse_types.count(type) && ctx->checkBelAvail(bel))
            free_bels[type].push_back(bel);
    }

    // The box of a net's pins other than the given cell's, over placed cells
    auto others_box = [&](NetInfo *net, CellInfo *except) {
        Box b;
        auto add = [&](CellInfo *c) {
            if (c == nullptr || c == except || c->bel == BelId())
                return;
            Loc l = ctx->getBelLocation(c->bel);
            b.add(l.x, l.y);
        };
        add(net->driver.cell);
        for (auto &usr : net->users)
            add(usr.cell);
        return b;
    };

    std::unique_ptr<TimingAnalyser> tmg;
    if (tmdriv) {
        tmg = std::make_unique<TimingAnalyser>(ctx);
        tmg->setup_only = true;
        tmg->with_clock_skew = false; // clocks are not routed yet; avoid fake fabric BUFG delay skew
        tmg->setup();
    }

    // Calibrated additive fanout-RC penalty for BRAM outputs (e.g. high-fanout instruction-memory
    // bits vs low-fanout data-memory bits): ensures high-fanout BRAMs claim the inner columns
    // nearest to logic without distorting low-fanout BRAMs or DSPs.
    auto bram_fo_penalty = [&](const CellInfo *c, size_t fo) -> delay_t {
        if (fo <= 2 || !c->type.in(id_RAMB36E1_RAMB36E1, id_RAMB18E1_RAMB18E1))
            return 0;
        return delay_t(25.0 * (std::sqrt(double(fo)) - 1.0));
    };

    auto cell_worst_slack = [&](const CellInfo *ci) -> delay_t {
        if (!tmg)
            return NO_TIME;
        delay_t worst = NO_TIME;
        for (const auto &port : ci->ports) {
            NetInfo *net = port.second.net;
            if (net == nullptr)
                continue;
            delay_t a, s;
            if (tmg->get_arrival_slack(CellPortKey(ci->name, port.first), a, s)) {
                delay_t pen = (port.second.type == PORT_OUT && int(net->users.entries()) <= big_net)
                                      ? bram_fo_penalty(ci, net->users.entries())
                                      : 0;
                worst = std::min(worst, s - pen);
            }
        }
        return worst;
    };

    auto global_wns = [&]() -> delay_t {
        if (!tmg)
            return NO_TIME;
        delay_t worst = NO_TIME;
        for (auto &cell : ctx->cells) {
            delay_t a, s;
            for (auto &p : cell.second->ports) {
                NetInfo *net = p.second.net;
                if (p.second.type == PORT_IN && net != nullptr &&
                    tmg->get_arrival_slack(CellPortKey(cell.first, p.first), a, s)) {
                    delay_t pen = (net->driver.cell != nullptr && int(net->users.entries()) <= big_net)
                                          ? bram_fo_penalty(net->driver.cell, net->users.entries())
                                          : 0;
                    worst = std::min(worst, s - pen);
                }
            }
        }
        return worst;
    };

    delay_t best_global_wns = global_wns();
    dict<IdString, BelId> best_bels;
    dict<IdString, PlaceStrength> orig_strengths;
    for (CellInfo *ci : cells) {
        best_bels[ci->name] = ci->bel;
        orig_strengths[ci->name] = ci->belStrength;
    }

    int moved_total = 0;
    int64_t gain_total = 0;
    pool<IdString> moved_cells;
    for (int pass = 0; pass < max_passes; pass++) {
        if (tmg && pass > 0) {
            tmg->run();
            delay_t cur_wns = global_wns();
            if (cur_wns >= best_global_wns) {
                best_global_wns = cur_wns;
                for (CellInfo *ci : cells)
                    best_bels[ci->name] = ci->bel;
            }
        }

        // Order worst-slack cells first so critical BRAMs/DSPs get first pick of prime sites.
        if (tmg) {
            dict<IdString, delay_t> slacks;
            for (CellInfo *ci : cells)
                slacks[ci->name] = cell_worst_slack(ci);
            std::stable_sort(cells.begin(), cells.end(), [&](CellInfo *a, CellInfo *b) {
                delay_t sa = slacks.at(a->name), sb = slacks.at(b->name);
                return sa != sb ? sa < sb : a->name < b->name;
            });
        }

        int moved = 0;
        for (CellInfo *ci : cells) {
            // Each distinct net once, with the box of everything else on it and its timing weight.
            struct WeightedBox
            {
                Box box;
                double weight = 1.0;
            };
            std::vector<WeightedBox> boxes;
            std::vector<TimedInArc> in_arcs;
            std::vector<TimedOutArc> out_arcs;
            pool<IdString> seen;

            for (auto &port : ci->ports) {
                NetInfo *net = port.second.net;
                if (net == nullptr)
                    continue;
                if (tmg) {
                    delay_t a = 0, s = 0;
                    if (port.second.type == PORT_IN) {
                        CellInfo *d = net->driver.cell;
                        if (d != nullptr && d != ci && d->bel != BelId() &&
                            tmg->get_arrival_slack(CellPortKey(d->name, net->driver.port), a, s)) {
                            delay_t in_a = 0, in_s = 0;
                            if (tmg->get_arrival_slack(CellPortKey(ci->name, port.first), in_a, in_s)) {
                                TimedInArc ia;
                                ia.pin = port.first;
                                ia.src_loc = ctx->getBelLocation(d->bel);
                                ia.src_pin = net->driver.port;
                                ia.src_arrival = a;
                                ia.required = in_a + in_s;
                                in_arcs.push_back(ia);
                            }
                        }
                    } else if (port.second.type == PORT_OUT && net->users.entries() <= big_net) {
                        if (tmg->get_arrival_slack(CellPortKey(ci->name, port.first), a, s)) {
                            for (const auto &usr : net->users) {
                                if (usr.cell == nullptr || usr.cell == ci || usr.cell->bel == BelId())
                                    continue;
                                delay_t ua = 0, us = 0;
                                if (tmg->get_arrival_slack(CellPortKey(usr.cell->name, usr.port), ua, us)) {
                                    TimedOutArc oa;
                                    oa.pin = port.first;
                                    oa.dst_loc = ctx->getBelLocation(usr.cell->bel);
                                    oa.dst_pin = usr.port;
                                    oa.src_arrival = a;
                                    oa.dst_required = ua + us;
                                    oa.fo_penalty = bram_fo_penalty(ci, net->users.entries());
                                    out_arcs.push_back(oa);
                                }
                            }
                        }
                    }
                }
                if (seen.count(net->name) || net->users.entries() > big_net)
                    continue;
                seen.insert(net->name);
                double w = 1.0;
                if (tmg) {
                    float max_crit = 0.0f;
                    for (const auto &usr : net->users)
                        max_crit = std::max(max_crit, tmg->get_criticality(CellPortKey(usr)));
                    w = 1.0 + 10.0 * double(max_crit) * double(max_crit);
                }
                boxes.push_back(WeightedBox{others_box(net, ci), w});
            }

            auto hpwl_at = [&](Loc l) -> int64_t {
                int64_t c = 0;
                for (auto wb : boxes) {
                    wb.box.add(l.x, l.y);
                    c += wb.box.hpwl();
                }
                return c;
            };
            auto weighted_hpwl_at = [&](Loc l) -> double {
                double c = 0.0;
                for (auto wb : boxes) {
                    wb.box.add(l.x, l.y);
                    c += wb.weight * double(wb.box.hpwl());
                }
                return c;
            };
            auto slack_at = [&](Loc l) -> delay_t {
                if (!tmg || (in_arcs.empty() && out_arcs.empty()))
                    return NO_TIME;
                delay_t worst = NO_TIME;
                for (const auto &ia : in_arcs) {
                    delay_t d = predictDelay(ia.src_loc, ia.src_pin, l, ia.pin);
                    worst = std::min(worst, ia.required - (ia.src_arrival + d));
                }
                for (const auto &oa : out_arcs) {
                    delay_t d = predictDelay(l, oa.pin, oa.dst_loc, oa.dst_pin) + oa.fo_penalty;
                    worst = std::min(worst, oa.dst_required - (oa.src_arrival + d));
                }
                return worst;
            };

            Loc here = ctx->getBelLocation(ci->bel);
            const int64_t raw_here = hpwl_at(here);
            const double wcost_here = weighted_hpwl_at(here);
            const delay_t slack_here = slack_at(here);
            // Aim for target_slack post-place margin on BRAMs/DSPs to absorb routing + RC overhead,
            // and never let an HPWL-driven move erode a passing BRAM/DSP below target_slack.
            const delay_t SPARSE_TARGET_SLACK = target_slack;
            const bool need_timing = (slack_here != NO_TIME && slack_here < SPARSE_TARGET_SLACK);

            struct Cand
            {
                delay_t eff_slack; // min(slack, SPARSE_TARGET_SLACK), higher is better
                double wcost;
                int64_t raw_hpwl;
                BelId bel;
            };
            auto &candidates = free_bels[ci->type];
            const Region *region = ci->region;
            std::vector<Cand> better;
            for (BelId bel : candidates) {
                if (region != nullptr && region->constr_bels && !region->bels.count(bel))
                    continue;
                Loc l = ctx->getBelLocation(bel);
                const delay_t sc = slack_at(l);
                const double wc = weighted_hpwl_at(l);
                if (need_timing) {
                    const delay_t eff_here = std::min<delay_t>(slack_here, SPARSE_TARGET_SLACK);
                    const delay_t eff_cand = std::min<delay_t>(sc, SPARSE_TARGET_SLACK);
                    if (eff_cand > eff_here + 20 || (eff_cand >= eff_here && wc < wcost_here - 1e-6))
                        better.push_back(Cand{eff_cand, wc, hpwl_at(l), bel});
                } else {
                    if (sc != NO_TIME && sc < SPARSE_TARGET_SLACK)
                        continue;
                    if (wc < wcost_here - 1e-6)
                        better.push_back(Cand{SPARSE_TARGET_SLACK, wc, hpwl_at(l), bel});
                }
            }
            std::stable_sort(better.begin(), better.end(), [](const Cand &a, const Cand &b) {
                if (a.eff_slack != b.eff_slack)
                    return a.eff_slack > b.eff_slack;
                return a.wcost < b.wcost;
            });

            BelId old = ci->bel, best;
            int64_t best_raw = raw_here;
            const PlaceStrength orig_str = ci->belStrength;
            for (auto &cand : better) {
                ctx->unbindBel(ci->bel);
                ctx->bindBel(cand.bel, ci, orig_str);
                if (ctx->isBelLocationValid(cand.bel)) {
                    best = cand.bel;
                    best_raw = cand.raw_hpwl;
                    break;
                }
            }
            if (best != BelId()) {
                candidates.erase(std::find(candidates.begin(), candidates.end(), best));
                candidates.push_back(old);
                moved++;
                moved_cells.insert(ci->name);
                gain_total += raw_here - best_raw;
                old = best;
                here = ctx->getBelLocation(old);
            } else if (ci->bel != old) {
                ctx->unbindBel(ci->bel);
                ctx->bindBel(old, ci, orig_str);
            }
            // If this cell is still below SPARSE_TARGET_SLACK (+1.50 ns) — even after a small
            // free-site improvement within a suboptimal column — try swapping with another movable
            // cell of the same type to raise min(slack_a, slack_b).
            const delay_t cur_slack_here = slack_at(here);
            if (tmg && cur_slack_here != NO_TIME && cur_slack_here < SPARSE_TARGET_SLACK) {
                CellInfo *best_other = nullptr;
                delay_t best_pair_min = cur_slack_here + 30;
                for (CellInfo *other : cells) {
                    if (other == ci || other->type != ci->type || other->bel == BelId())
                        continue;
                    if (region != nullptr && region->constr_bels && !region->bels.count(other->bel))
                        continue;
                    if (other->region != nullptr && other->region->constr_bels && !other->region->bels.count(old))
                        continue;
                    const Loc oloc = ctx->getBelLocation(other->bel);
                    const delay_t ci_at_o = slack_at(oloc);
                    if (ci_at_o <= best_pair_min)
                        continue;
                    // Compute other's slack if moved to `here`
                    delay_t o_at_h = NO_TIME;
                    for (auto &op : other->ports) {
                        NetInfo *onet = op.second.net;
                        if (onet == nullptr)
                            continue;
                        delay_t oa = 0, os = 0;
                        if (op.second.type == PORT_IN) {
                            CellInfo *od = onet->driver.cell;
                            if (od == nullptr || od == other || od->bel == BelId())
                                continue;
                            if (!tmg->get_arrival_slack(CellPortKey(od->name, onet->driver.port), oa, os))
                                continue;
                            delay_t ia = 0, is = 0;
                            if (!tmg->get_arrival_slack(CellPortKey(other->name, op.first), ia, is))
                                continue;
                            Loc odloc = (od == ci) ? oloc : ctx->getBelLocation(od->bel);
                            delay_t d = predictDelay(odloc, onet->driver.port, here, op.first);
                            o_at_h = std::min(o_at_h, (ia + is) - (oa + d));
                        } else if (op.second.type == PORT_OUT && onet->users.entries() <= big_net) {
                            if (!tmg->get_arrival_slack(CellPortKey(other->name, op.first), oa, os))
                                continue;
                            for (const auto &ousr : onet->users) {
                                if (ousr.cell == nullptr || ousr.cell == other || ousr.cell->bel == BelId())
                                    continue;
                                delay_t ua = 0, us = 0;
                                if (!tmg->get_arrival_slack(CellPortKey(ousr.cell->name, ousr.port), ua, us))
                                    continue;
                                Loc uloc = (ousr.cell == ci) ? oloc : ctx->getBelLocation(ousr.cell->bel);
                                delay_t d = predictDelay(here, op.first, uloc, ousr.port) +
                                            bram_fo_penalty(other, onet->users.entries());
                                o_at_h = std::min(o_at_h, (ua + us) - (oa + d));
                            }
                        }
                    }
                    if (o_at_h == NO_TIME)
                        continue;
                    const delay_t pair_min = std::min(ci_at_o, o_at_h);
                    if (pair_min > best_pair_min) {
                        best_pair_min = pair_min;
                        best_other = other;
                    }
                }
                if (best_other != nullptr) {
                    const BelId obel = best_other->bel;
                    const PlaceStrength ostr = best_other->belStrength;
                    ctx->unbindBel(old);
                    ctx->unbindBel(obel);
                    ctx->bindBel(obel, ci, orig_str);
                    ctx->bindBel(old, best_other, ostr);
                    if (ctx->isBelLocationValid(obel) && ctx->isBelLocationValid(old)) {
                        moved++;
                        moved_cells.insert(ci->name);
                        moved_cells.insert(best_other->name);
                        // Refresh timing immediately after a BRAM/DSP swap so subsequent swaps
                        // never act on stale arrival/required times.
                        tmg->run();
                    } else {
                        ctx->unbindBel(obel);
                        ctx->unbindBel(old);
                        ctx->bindBel(old, ci, orig_str);
                        ctx->bindBel(obel, best_other, ostr);
                    }
                }
            }
        }
        moved_total += moved;
        if (ctx->verbose)
            log_info("    sparse-refine pass %d: %d cells moved\n", pass, moved);
        if (moved == 0)
            break;
    }
    if (tmg && moved_total > 0) {
        tmg->run();
        delay_t final_wns = global_wns();
        if (final_wns < best_global_wns - 10) {
            for (CellInfo *ci : cells)
                if (ci->bel != BelId())
                    ctx->unbindBel(ci->bel);
            for (CellInfo *ci : cells)
                ctx->bindBel(best_bels.at(ci->name), ci, orig_strengths.at(ci->name));
            if (ctx->verbose)
                log_info("    sparse-refine: restored best WNS placement (%.3f ns vs %.3f ns)\n",
                         ctx->getDelayNS(best_global_wns), ctx->getDelayNS(final_wns));
        }
    }
    log_info("sparse-refine: %zu of %zu DSP/BRAM cells moved (%d moves), wirelength delta %lld\n", moved_cells.size(),
             cells.size(), moved_total, (long long)gain_total);
}

NEXTPNR_NAMESPACE_END

/*
 *  nextpnr -- Next Generation Place and Route
 *
 *  Post-placement timing-driven critical-path cell and cluster mover (-o timing-move).
 *
 *  HeAP and simulated annealing balance total wirelength against timing weights,
 *  which can still leave cells on critical paths far from their predecessors and
 *  successors (vertical/horizontal detours of 30-60 tiles).  When post-place WNS
 *  is negative, this pass iteratively relocates critical units:
 *    - standalone plain SLICE_LUTX (both BEL_6LUT and BEL_5LUT)
 *    - standalone SLICE_FFX (both BEL_FF and BEL_FF2)
 *    - 2-cell LUTFF clusters (both (BEL_6LUT, BEL_FF) and (BEL_5LUT, BEL_FF2))
 *    - SELMUX2_1 (MUXF7 / MUXF8) clusters
 *    - co-located critical standalone LUT chains (2-4 LUTs sharing a tile, moved
 *      together to escape the intra-slice 0 ps -> fabric ~360 ps cliff)
 *  toward the slack-maximising midpoint of their critical driver and sink while
 *  respecting all slice legality and region constraints.
 *
 *  Permission to use, copy, modify, and/or distribute this software for any
 *  purpose with or without fee is hereby granted, provided that the above
 *  copyright notice and this permission notice appear in all copies.
 */

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <vector>

#include "log.h"
#include "nextpnr.h"
#include "timing.h"
#include "util.h"
#include "xilinx.h"

#define HIMBAECHEL_CONSTIDS "uarch/xilinx/constids.inc"
#include "himbaechel_constids.h"

NEXTPNR_NAMESPACE_BEGIN

namespace {

constexpr int MAX_PINS = 400;
constexpr int MAX_LOCK_FANOUT = 64;
constexpr int LEGAL_TILE_TRIES = 32;
constexpr delay_t MIN_GAIN = 20; // ps
constexpr delay_t TARGET_SLACK = 1600; // ps: aim for +1.6 ns post-place margin to absorb routing + RC overhead
constexpr int MAX_UNITS_PER_ROUND = 512;
constexpr int STALL_ROUNDS = 4;
constexpr int MAX_UNIT_CELLS = 64;
constexpr int MAX_COMOVE_LUTS = 4;
constexpr delay_t NO_TIME = std::numeric_limits<delay_t>::max();

struct Unit
{
    CellInfo *cells[MAX_UNIT_CELLS] = {};
    int n = 0;
    bool is_cluster = false;
    bool is_lut_only = false;
    bool is_lutff = false;
    bool lut_needs_a6 = false;
    delay_t slack = NO_TIME;
};

struct InPin
{
    int cell = 0;
    IdString pin;
    Loc src_loc;
    IdString src_pin;
    delay_t src_arrival = 0;
    delay_t comb_delay = 0;
    delay_t required = NO_TIME;
};

struct OutPin
{
    int cell = 0;
    IdString pin;
    Loc dst_loc;
    IdString dst_pin;
    delay_t src_arrival = NO_TIME;
    delay_t dst_required = NO_TIME;
};

} // namespace

void XilinxImpl::timing_move()
{
    const bool tmdriv = ctx->setting<bool>("timing_driven");
    std::string opt = ctx->args.options.count("timing-move") ? ctx->args.options.at("timing-move").as<std::string>()
                                                             : (tmdriv ? "on" : "off");
    if (opt == "off" || opt == "0")
        return;

    int radius = (ctx->cells.size() > 25000) ? 18 : 24;
    int rounds = (ctx->cells.size() > 150000) ? 12 : ((ctx->cells.size() > 25000) ? 20 : 30);
    if (opt != "on" && opt != "1") {
        radius = std::max(1, std::atoi(opt.c_str()));
        auto comma = opt.find(',');
        if (comma != std::string::npos)
            rounds = std::max(1, std::atoi(opt.c_str() + comma + 1));
    }
    double margin_ns = 1.0;
    if (ctx->args.options.count("timing-move-margin"))
        margin_ns = std::atof(ctx->args.options.at("timing-move-margin").as<std::string>().c_str());

    auto free_standing = [&](const CellInfo *ci) {
        return ci->bel != BelId() && ci->belStrength <= STRENGTH_STRONG && ci->cluster == ClusterId() &&
               ci->constr_children.empty();
    };
    auto plain_lut = [&](const CellInfo *ci) {
        if (ci->type != id_SLICE_LUTX || ci->bel == BelId() || ci->belStrength > STRENGTH_STRONG)
            return false;
        if (ci->attrs.count(id_X_LUT_AS_SRL) || ci->attrs.count(id_X_LUT_AS_DRAM))
            return false;
        const int z = ctx->getBelLocation(ci->bel).z & 0xF;
        if (z != BEL_6LUT && z != BEL_5LUT)
            return false;
        for (auto &p : ci->ports)
            if (p.second.type == PORT_OUT && p.first != id_O6 && p.second.net != nullptr)
                return false;
        return true;
    };
    // Matching FF site for a LUT BEL: BEL_6LUT -> BEL_FF, BEL_5LUT -> BEL_FF2.
    auto paired_ff_site = [&](BelId lut_bel) {
        Loc l = ctx->getBelLocation(lut_bel);
        const int lz = l.z & 0xF;
        if (lz == BEL_6LUT)
            l.z = (l.z & ~0xF) | BEL_FF;
        else if (lz == BEL_5LUT)
            l.z = (l.z & ~0xF) | BEL_FF2;
        else
            return BelId();
        return ctx->getBelByLocation(l);
    };

    auto unit_of = [&](CellInfo *ci, Unit &u) -> bool {
        u = Unit();
        if (ci->type == id_SLICE_LUTX) {
            if (!plain_lut(ci))
                return false;
            if (free_standing(ci)) {
                u.cells[0] = ci;
                u.n = 1;
                u.is_lut_only = true;
                u.lut_needs_a6 = (ci->getPort(id_A6) != nullptr);
                return true;
            }
            // 2-cell LUTFF cluster: root LUT + child FF in either (6LUT, FF) or (5LUT, FF2)
            if (ci->cluster != ci->name || ci->constr_children.size() != 1)
                return false;
            CellInfo *ff = ci->constr_children.front();
            if (ff->type != id_SLICE_FFX || ff->bel == BelId() || ff->belStrength > STRENGTH_STRONG ||
                !ff->constr_children.empty() || ff->bel != paired_ff_site(ci->bel))
                return false;
            u.cells[0] = ci;
            u.cells[1] = ff;
            u.n = 2;
            u.is_cluster = true;
            u.is_lutff = true;
            u.lut_needs_a6 = (ci->getPort(id_A6) != nullptr);
            return true;
        }
        if (ci->type == id_SLICE_FFX && free_standing(ci)) {
            u.cells[0] = ci;
            u.n = 1;
            return true;
        }
        if (ci->type == id_SELMUX2_1 && ci->cluster == ci->name && ci->bel != BelId() &&
            ci->belStrength <= STRENGTH_STRONG && !ci->constr_children.empty() &&
            int(ci->constr_children.size()) + 1 <= MAX_UNIT_CELLS) {
            u.cells[0] = ci;
            u.n = 1;
            for (CellInfo *ch : ci->constr_children) {
                if (ch->bel == BelId() || ch->belStrength > STRENGTH_STRONG)
                    return false;
                if (!ch->type.in(id_SLICE_LUTX, id_SELMUX2_1, id_SLICE_FFX))
                    return false;
                u.cells[u.n++] = ch;
            }
            u.is_cluster = true;
            return true;
        }
        if (ci->type == id_CARRY4 && ci->cluster == ci->name && ci->bel != BelId() &&
            ci->belStrength <= STRENGTH_STRONG && int(ci->constr_children.size()) + 1 <= MAX_UNIT_CELLS) {
            u.cells[0] = ci;
            u.n = 1;
            for (CellInfo *ch : ci->constr_children) {
                if (ch->bel == BelId() || ch->belStrength > STRENGTH_STRONG)
                    return false;
                if (!ch->type.in(id_CARRY4, id_SLICE_LUTX, id_SLICE_FFX))
                    return false;
                u.cells[u.n++] = ch;
            }
            u.is_cluster = true;
            return true;
        }
        return false;
    };

    TimingAnalyser tmg(ctx);
    tmg.setup_only = true;
    tmg.with_clock_skew = false; // clocks are not routed yet; avoid fake fabric BUFG delay skew
    tmg.setup();

    auto times = [&](const CellInfo *ci, IdString port, delay_t &arrival, delay_t &required) -> bool {
        delay_t s;
        if (!tmg.get_arrival_slack(CellPortKey(ci->name, port), arrival, s))
            return false;
        required = arrival + s;
        return true;
    };

    auto slack_metrics = [&](delay_t &out_wns, int64_t &out_tns) {
        delay_t worst = NO_TIME;
        int64_t tns = 0;
        for (auto &cell : ctx->cells) {
            delay_t a, s;
            for (auto &p : cell.second->ports)
                if (p.second.type == PORT_IN && p.second.net != nullptr &&
                    tmg.get_arrival_slack(CellPortKey(cell.first, p.first), a, s)) {
                    worst = std::min(worst, s);
                    if (s < TARGET_SLACK)
                        tns += int64_t(s - TARGET_SLACK);
                }
        }
        out_wns = worst;
        out_tns = tns;
    };

    delay_t initial_wns = NO_TIME;
    int64_t initial_tns = 0;
    slack_metrics(initial_wns, initial_tns);
    if (initial_wns == NO_TIME || initial_wns >= TARGET_SLACK) {
        if (initial_wns != NO_TIME)
            log_info("timing-move: placement already meets timing with margin (WNS +%.3f ns), skipping\n",
                     ctx->getDelayNS(initial_wns));
        return;
    }

    dict<IdString, BelId> best_place;
    dict<IdString, PlaceStrength> orig_strength;
    pool<IdString> ever_moved;
    pool<IdString> stuck_units;
    delay_t best_wns = -NO_TIME;
    delay_t peak_wns = -NO_TIME;
    int64_t best_tns = std::numeric_limits<int64_t>::min();
    int stall = 0, total_moves = 0, total_swaps = 0, total_comoves = 0;

    const int grid_x = ctx->getGridDimX();
    const int grid_y = ctx->getGridDimY();
    const int max_tile_luts_before = (ctx->cells.size() > 25000) ? 4 : 8;
    const delay_t min_gain = (ctx->cells.size() > 25000) ? 60 : MIN_GAIN;

    // Precompute per-tile BEL type presence and live LUT occupancy for O(1) inner-loop screening.
    std::vector<uint8_t> tile_mask(size_t(grid_x) * size_t(grid_y), 0);
    std::vector<int16_t> tile_used_luts(size_t(grid_x) * size_t(grid_y), 0);
    std::vector<int16_t> tile_free_luts(size_t(grid_x) * size_t(grid_y), 0);
    for (int x = 0; x < grid_x; x++) {
        for (int y = 0; y < grid_y; y++) {
            uint8_t m = 0;
            int16_t used = 0, avail = 0;
            for (BelId b : ctx->getBelsByTile(x, y)) {
                IdString bt = ctx->getBelType(b);
                if (bt == id_SLICE_LUTX) {
                    m |= 1;
                    if (ctx->checkBelAvail(b))
                        avail++;
                    else
                        used++;
                } else if (bt == id_SLICE_FFX) {
                    m |= 2;
                } else if (bt == id_SELMUX2_1) {
                    m |= 4;
                } else if (bt == id_CARRY4) {
                    m |= 8;
                }
            }
            const size_t tidx = size_t(x) * size_t(grid_y) + size_t(y);
            tile_mask[tidx] = m;
            tile_used_luts[tidx] = used;
            tile_free_luts[tidx] = avail;
        }
    }
    auto adjust_tile_lut = [&](int x, int y, int delta_used) {
        const size_t tidx = size_t(x) * size_t(grid_y) + size_t(y);
        tile_used_luts[tidx] += int16_t(delta_used);
        tile_free_luts[tidx] -= int16_t(delta_used);
    };

    for (int round = 0;; round++) {
        if (round > 0)
            tmg.run();
        delay_t wns = NO_TIME;
        int64_t tns = 0;
        slack_metrics(wns, tns);
        peak_wns = std::max(peak_wns, wns);
        const bool improved = (wns > best_wns) || (wns == best_wns && tns > best_tns + 200) ||
                              (peak_wns >= 0 && wns >= peak_wns - 25 && tns > best_tns + 1000);
        if (improved) {
            best_wns = wns;
            best_tns = tns;
            stall = 0;
            best_place.clear();
            for (IdString name : ever_moved)
                best_place[name] = ctx->cells.at(name)->bel;
        } else {
            stall++;
        }
        if (wns >= TARGET_SLACK || round >= rounds || stall >= STALL_ROUNDS)
            break;

        const delay_t threshold =
                std::min<delay_t>(TARGET_SLACK, std::max<delay_t>(wns + delay_t(margin_ns * 1000.0), delay_t(1000)));

        std::vector<Unit> units;
        dict<IdString, delay_t> cell_slack;
        for (auto &cell : ctx->cells) {
            CellInfo *ci = cell.second.get();
            Unit u;
            if (!unit_of(ci, u))
                continue;
            for (int k = 0; k < u.n; k++) {
                for (auto &p : u.cells[k]->ports) {
                    delay_t a, s;
                    if (p.second.net != nullptr && p.first != id_CK &&
                        tmg.get_arrival_slack(CellPortKey(u.cells[k]->name, p.first), a, s))
                        u.slack = std::min(u.slack, s);
                }
            }
            if (u.is_lut_only || (u.n == 1 && ci->type == id_SLICE_FFX)) {
                cell_slack[ci->name] = u.slack;
            } else if (u.is_lutff) {
                cell_slack[u.cells[0]->name] = u.slack;
                cell_slack[u.cells[1]->name] = u.slack;
            }
            if (u.slack <= threshold && !stuck_units.count(ci->name))
                units.push_back(u);
        }
        // Prioritize CARRY4 / SELMUX2_1 anchors slightly over equal-slack standalone LUTs so
        // critical carry chains move to the midpoint before adjacent LUTs jump away toward them.
        std::sort(units.begin(), units.end(), [](const Unit &a, const Unit &b) {
            const delay_t ka = a.slack - (a.cells[0]->type.in(id_CARRY4, id_SELMUX2_1) ? 150 : 0);
            const delay_t kb = b.slack - (b.cells[0]->type.in(id_CARRY4, id_SELMUX2_1) ? 150 : 0);
            return ka != kb ? ka < kb : a.slack < b.slack;
        });
        if (int(units.size()) > MAX_UNITS_PER_ROUND)
            units.resize(MAX_UNITS_PER_ROUND);

        pool<IdString> held;
        int moves = 0, swaps = 0, comoves = 0;

        auto mark_moved = [&](CellInfo *c, BelId old_bel, PlaceStrength str) {
            held.insert(c->name);
            stuck_units.erase(c->name);
            if (c->type == id_SLICE_LUTX && old_bel != BelId() && c->bel != BelId()) {
                Loc ol = ctx->getBelLocation(old_bel);
                Loc nl = ctx->getBelLocation(c->bel);
                if (ol.x != nl.x || ol.y != nl.y) {
                    adjust_tile_lut(ol.x, ol.y, -1);
                    adjust_tile_lut(nl.x, nl.y, +1);
                }
            }
            if (ever_moved.insert(c->name).second) {
                orig_strength[c->name] = str;
                if (!best_place.count(c->name))
                    best_place[c->name] = old_bel;
            }
            for (auto &p : c->ports) {
                NetInfo *net = p.second.net;
                if (net == nullptr || p.first == id_CK)
                    continue;
                if (net->driver.cell != nullptr) {
                    held.insert(net->driver.cell->name);
                    stuck_units.erase(net->driver.cell->name);
                    if (net->driver.cell->cluster != ClusterId())
                        stuck_units.erase(net->driver.cell->cluster);
                }
                if (int(net->users.entries()) <= MAX_LOCK_FANOUT)
                    for (auto &usr : net->users)
                        if (usr.cell != nullptr) {
                            held.insert(usr.cell->name);
                            stuck_units.erase(usr.cell->name);
                            if (usr.cell->cluster != ClusterId())
                                stuck_units.erase(usr.cell->cluster);
                        }
            }
        };

        // Helper: try moving a standalone unit or cluster
        for (auto &u : units) {
            bool is_held = false;
            for (int k = 0; k < u.n; k++)
                is_held |= held.count(u.cells[k]->name) > 0;
            if (is_held)
                continue;

            auto index_in_unit = [&](const CellInfo *c) -> int {
                for (int k = 0; k < u.n; k++)
                    if (u.cells[k] == c)
                        return k;
                return -1;
            };

            std::vector<InPin> ins;
            std::vector<OutPin> outs;
            const bool is_single_lut = u.is_lut_only;
            const bool is_lutff = u.is_lutff;
            const bool is_selmux = (u.cells[0]->type == id_SELMUX2_1);
            const bool is_carry = (u.cells[0]->type == id_CARRY4);
            delay_t selmux_out_req = NO_TIME;
            if (is_selmux) {
                delay_t oa = 0, orq = NO_TIME;
                if (times(u.cells[0], id_OUT, oa, orq))
                    selmux_out_req = orq;
            }
            bool movable = true;

            for (int k = 0; k < u.n && movable; k++) {
                CellInfo *c = u.cells[k];
                for (auto &p : c->ports) {
                    NetInfo *net = p.second.net;
                    if (net == nullptr || p.first == id_CK)
                        continue;
                    if (p.second.type == PORT_IN) {
                        CellInfo *d = net->driver.cell;
                        if (d == nullptr || d->bel == BelId())
                            continue;
                        if (index_in_unit(d) >= 0)
                            continue;
                        InPin ip;
                        ip.cell = k;
                        ip.pin = p.first;
                        ip.src_loc = ctx->getBelLocation(d->bel);
                        ip.src_pin = net->driver.port;
                        delay_t src_req;
                        if (!times(d, net->driver.port, ip.src_arrival, src_req))
                            continue;
                        if ((is_single_lut || is_lutff) && k == 0) {
                            DelayQuad dq;
                            if (ctx->getCellDelay(c, p.first, id_O6, dq))
                                ip.comb_delay = dq.maxDelay();
                            ip.required = NO_TIME;
                        } else {
                            delay_t a;
                            if (!times(c, p.first, a, ip.required))
                                continue;
                            if (is_selmux && selmux_out_req != NO_TIME)
                                ip.comb_delay = std::max<delay_t>(0, selmux_out_req - ip.required);
                        }
                        ins.push_back(ip);
                    } else if (p.second.type == PORT_OUT) {
                        delay_t out_arrival = NO_TIME, out_req = NO_TIME;
                        const bool is_lut0 = (is_single_lut || is_lutff) && k == 0;
                        if (!is_lut0 && !times(c, p.first, out_arrival, out_req))
                            continue;
                        for (auto &usr : net->users) {
                            if (usr.cell == nullptr || usr.cell->bel == BelId())
                                continue;
                            const int dst_idx = index_in_unit(usr.cell);
                            if (dst_idx >= 0) {
                                if (((is_lutff && k == 0 && dst_idx == 1) ||
                                     (is_carry && c->type != id_SLICE_FFX && usr.cell->type == id_SLICE_FFX &&
                                      usr.port == id_D))) {
                                    delay_t a, r;
                                    if (times(usr.cell, usr.port, a, r)) {
                                        OutPin op;
                                        op.cell = k;
                                        op.pin = p.first;
                                        op.dst_loc = ctx->getBelLocation(usr.cell->bel);
                                        op.dst_pin = usr.port;
                                        op.dst_required = r;
                                        op.src_arrival = -1; // internal same-slice -> FF (0 ps)
                                        outs.push_back(op);
                                    }
                                }
                                continue;
                            }
                            delay_t a, dst_req;
                            if (!times(usr.cell, usr.port, a, dst_req))
                                continue;
                            OutPin op;
                            op.cell = k;
                            op.pin = p.first;
                            op.dst_loc = ctx->getBelLocation(usr.cell->bel);
                            op.dst_pin = usr.port;
                            op.src_arrival = is_lut0 ? NO_TIME : out_arrival;
                            op.dst_required = dst_req;
                            outs.push_back(op);
                            if (int(ins.size() + outs.size()) > MAX_PINS) {
                                movable = false;
                                break;
                            }
                        }
                    }
                    if (int(ins.size() + outs.size()) > MAX_PINS) {
                        movable = false;
                        break;
                    }
                }
            }
            if (!movable || (ins.empty() && outs.empty()))
                continue;

            BelId here[MAX_UNIT_CELLS];
            Loc here_locs[MAX_UNIT_CELLS];
            PlaceStrength strengths[MAX_UNIT_CELLS];
            for (int k = 0; k < u.n; k++) {
                here[k] = u.cells[k]->bel;
                here_locs[k] = ctx->getBelLocation(here[k]);
                strengths[k] = u.cells[k]->belStrength;
            }

            std::vector<delay_t> carry_old_in_d, carry_old_in_s, carry_old_out_d, carry_old_out_s;
            if (is_carry) {
                carry_old_in_d.resize(ins.size());
                carry_old_in_s.resize(ins.size());
                for (size_t ii = 0; ii < ins.size(); ii++) {
                    const auto &ip = ins[ii];
                    carry_old_in_d[ii] = predictDelay(ip.src_loc, ip.src_pin, here_locs[ip.cell], ip.pin);
                    carry_old_in_s[ii] = ip.required - (ip.src_arrival + carry_old_in_d[ii]);
                }
                carry_old_out_d.resize(outs.size());
                carry_old_out_s.resize(outs.size());
                for (size_t oi = 0; oi < outs.size(); oi++) {
                    const auto &op = outs[oi];
                    if (op.src_arrival == -1) {
                        delay_t oa = 0, orq = 0;
                        carry_old_out_d[oi] = 0;
                        carry_old_out_s[oi] = times(u.cells[op.cell], op.pin, oa, orq) ? (op.dst_required - oa) : NO_TIME;
                    } else {
                        carry_old_out_d[oi] = predictDelay(here_locs[op.cell], op.pin, op.dst_loc, op.dst_pin);
                        carry_old_out_s[oi] = op.dst_required - (op.src_arrival + carry_old_out_d[oi]);
                    }
                }
            }

            auto slack_at_locs = [&](const Loc locs[], const InPin **worst_in_out,
                                     const OutPin **worst_out_out) -> delay_t {
                delay_t worst = NO_TIME;
                const InPin *win = nullptr;
                const OutPin *wout = nullptr;

                if (is_single_lut || is_lutff) {
                    delay_t lut_arr = std::numeric_limits<delay_t>::min();
                    const InPin *lut_win = nullptr;
                    for (const auto &ip : ins) {
                        if (ip.cell == 0) {
                            const delay_t d = predictDelay(ip.src_loc, ip.src_pin, locs[0], ip.pin);
                            const delay_t a = ip.src_arrival + d + ip.comb_delay;
                            if (a > lut_arr) {
                                lut_arr = a;
                                lut_win = &ip;
                            }
                        } else {
                            const delay_t d = predictDelay(ip.src_loc, ip.src_pin, locs[ip.cell], ip.pin);
                            const delay_t s = ip.required - (ip.src_arrival + d);
                            if (s < worst) {
                                worst = s;
                                win = &ip;
                            }
                        }
                    }
                    delay_t lut_req = NO_TIME;
                    const OutPin *lut_wout = nullptr;
                    for (const auto &op : outs) {
                        if (op.cell == 0) {
                            const delay_t d = (op.src_arrival == -1)
                                                      ? 0
                                                      : predictDelay(locs[0], op.pin, op.dst_loc, op.dst_pin);
                            const delay_t r = op.dst_required - d;
                            if (r < lut_req) {
                                lut_req = r;
                                lut_wout = &op;
                            }
                        } else {
                            const delay_t d = predictDelay(locs[op.cell], op.pin, op.dst_loc, op.dst_pin);
                            const delay_t s = op.dst_required - (op.src_arrival + d);
                            if (s < worst) {
                                worst = s;
                                wout = &op;
                            }
                        }
                    }
                    if (lut_win != nullptr && lut_wout != nullptr) {
                        const delay_t lut_s = lut_req - lut_arr;
                        if (lut_s < worst) {
                            worst = lut_s;
                            win = lut_win;
                            wout = lut_wout;
                        }
                    }
                } else if (is_selmux && selmux_out_req != NO_TIME) {
                    delay_t mux_arr = std::numeric_limits<delay_t>::min();
                    const InPin *mux_win = nullptr;
                    for (const auto &ip : ins) {
                        const delay_t d = predictDelay(ip.src_loc, ip.src_pin, locs[ip.cell], ip.pin);
                        const delay_t a = ip.src_arrival + d + ip.comb_delay;
                        if (a > mux_arr) {
                            mux_arr = a;
                            mux_win = &ip;
                        }
                    }
                    delay_t mux_req = NO_TIME;
                    const OutPin *mux_wout = nullptr;
                    for (const auto &op : outs) {
                        const delay_t d = predictDelay(locs[op.cell], op.pin, op.dst_loc, op.dst_pin);
                        if (op.cell == 0) {
                            const delay_t r = op.dst_required - d;
                            if (r < mux_req) {
                                mux_req = r;
                                mux_wout = &op;
                            }
                        } else {
                            const delay_t s = op.dst_required - (op.src_arrival + d);
                            if (s < worst) {
                                worst = s;
                                wout = &op;
                            }
                        }
                    }
                    if (mux_win != nullptr && mux_wout != nullptr) {
                        const delay_t mux_s = mux_req - mux_arr;
                        if (mux_s < worst) {
                            worst = mux_s;
                            win = mux_win;
                            wout = mux_wout;
                        }
                    }
                } else if (is_carry) {
                    delay_t worst_in_s = NO_TIME, worst_out_s = NO_TIME;
                    std::vector<delay_t> in_dlt(ins.size(), 0), out_dlt(outs.size(), 0);
                    for (size_t ii = 0; ii < ins.size(); ii++) {
                        const auto &ip = ins[ii];
                        const delay_t d = predictDelay(ip.src_loc, ip.src_pin, locs[ip.cell], ip.pin);
                        in_dlt[ii] = d - carry_old_in_d[ii];
                        const delay_t s = carry_old_in_s[ii] - in_dlt[ii];
                        if (s < worst_in_s) {
                            worst_in_s = s;
                            win = &ip;
                        }
                        if (u.cells[ip.cell]->type == id_SLICE_FFX && s < worst)
                            worst = s;
                    }
                    for (size_t oi = 0; oi < outs.size(); oi++) {
                        const auto &op = outs[oi];
                        if (op.src_arrival == -1) {
                            out_dlt[oi] = 0;
                            continue;
                        }
                        const delay_t d = predictDelay(locs[op.cell], op.pin, op.dst_loc, op.dst_pin);
                        out_dlt[oi] = d - carry_old_out_d[oi];
                        const delay_t s = carry_old_out_s[oi] - out_dlt[oi];
                        if (s < worst_out_s) {
                            worst_out_s = s;
                            wout = &op;
                        }
                        if (u.cells[op.cell]->type == id_SLICE_FFX && s < worst)
                            worst = s;
                    }
                    bool any_comb_pair = false;
                    for (size_t ii = 0; ii < ins.size(); ii++) {
                        if (u.cells[ins[ii].cell]->type == id_SLICE_FFX)
                            continue;
                        for (size_t oi = 0; oi < outs.size(); oi++) {
                            if (u.cells[outs[oi].cell]->type == id_SLICE_FFX)
                                continue;
                            if (carry_old_out_s[oi] == NO_TIME)
                                continue;
                            any_comb_pair = true;
                            const delay_t pair_s =
                                    std::max(carry_old_in_s[ii], carry_old_out_s[oi]) - (in_dlt[ii] + out_dlt[oi]);
                            if (pair_s < worst)
                                worst = pair_s;
                        }
                    }
                    if (!any_comb_pair)
                        worst = std::min(worst, std::min(worst_in_s, worst_out_s));
                } else {
                    for (const auto &ip : ins) {
                        const delay_t d = predictDelay(ip.src_loc, ip.src_pin, locs[ip.cell], ip.pin);
                        const delay_t s = ip.required - (ip.src_arrival + d);
                        if (s < worst) {
                            worst = s;
                            win = &ip;
                        }
                    }
                    for (const auto &op : outs) {
                        const delay_t d = predictDelay(locs[op.cell], op.pin, op.dst_loc, op.dst_pin);
                        const delay_t s = op.dst_required - (op.src_arrival + d);
                        if (s < worst) {
                            worst = s;
                            wout = &op;
                        }
                    }
                }

                if (worst_in_out)
                    *worst_in_out = win;
                if (worst_out_out)
                    *worst_out_out = wout;
                return worst;
            };

            const InPin *worst_in = nullptr;
            const OutPin *worst_out = nullptr;
            const delay_t now = slack_at_locs(here_locs, &worst_in, &worst_out);
            if (now == NO_TIME)
                continue;

            struct Centre
            {
                int x, y, r;
            };
            std::vector<Centre> centres;
            centres.push_back({here_locs[0].x, here_locs[0].y, std::min(radius, 8)});
            {
                int sx = 0, sy = 0, cnt = 0;
                if (worst_in != nullptr) {
                    sx += worst_in->src_loc.x;
                    sy += worst_in->src_loc.y;
                    cnt++;
                    centres.push_back({worst_in->src_loc.x, worst_in->src_loc.y, std::min(radius, 6)});
                }
                if (worst_out != nullptr && worst_out->src_arrival != -1) {
                    sx += worst_out->dst_loc.x;
                    sy += worst_out->dst_loc.y;
                    cnt++;
                    centres.push_back({worst_out->dst_loc.x, worst_out->dst_loc.y, std::min(radius, 6)});
                }
                if (cnt > 0)
                    centres.push_back({sx / cnt, sy / cnt, radius});
            }

            const IdString want = u.cells[0]->type;
            const uint8_t want_bit =
                    (want == id_SLICE_LUTX) ? 1 : (want == id_SLICE_FFX ? 2 : (want == id_SELMUX2_1 ? 4 : 8));
            struct TileCand
            {
                delay_t slack;
                int x, y;
                bool has_free;
            };
            std::vector<TileCand> ranked_tiles;
            std::vector<TileCand> swap_tiles;
            pool<uint64_t> seen_tiles;

            for (const auto &c : centres) {
                const int x0 = std::max(0, c.x - c.r), x1 = std::min(grid_x - 1, c.x + c.r);
                const int y0 = std::max(0, c.y - c.r), y1 = std::min(grid_y - 1, c.y + c.r);
                for (int x = x0; x <= x1; x++) {
                    for (int y = y0; y <= y1; y++) {
                        const size_t tidx = size_t(x) * size_t(grid_y) + size_t(y);
                        if (!(tile_mask[tidx] & want_bit))
                            continue;
                        const uint64_t tkey = (uint64_t(x) << 16) | uint64_t(y);
                        if (!seen_tiles.insert(tkey).second)
                            continue;
                        // Keep CLB switchboxes routable: avoid over-packing target tiles with LUTs
                        // (especially on dense designs where filling 7-8 LUTs/CLB chokes INT routing),
                        // while allowing the tightest critical units (within 250 ps of WNS) up to 6 LUTs.
                        const bool same_as_here = (x == here_locs[0].x && y == here_locs[0].y);
                        const int eff_max_luts =
                                (u.slack < wns + 250) ? std::max(max_tile_luts_before, 6) : max_tile_luts_before;
                        const bool tile_crowded =
                                (is_single_lut || is_lutff) && !same_as_here &&
                                (tile_used_luts[tidx] > eff_max_luts);
                        if (tile_crowded && !is_single_lut)
                            continue;
                        if ((is_single_lut || is_lutff) && !is_single_lut && tile_free_luts[tidx] == 0)
                            continue;
                        // Screen at tile granularity using both slice halves if same_as_endpoint
                        const bool same_as_endpoint =
                                (worst_in != nullptr && worst_in->src_loc.x == x && worst_in->src_loc.y == y) ||
                                (worst_out != nullptr && worst_out->src_arrival != -1 && worst_out->dst_loc.x == x &&
                                 worst_out->dst_loc.y == y);
                        delay_t best_ts = std::numeric_limits<delay_t>::min();
                        if (same_as_endpoint && !is_carry) {
                            for (int half = 0; half < 2; half++) {
                                Loc pl[MAX_UNIT_CELLS];
                                for (int k = 0; k < u.n; k++)
                                    pl[k] = Loc(x, y, half << 6);
                                best_ts = std::max(best_ts, slack_at_locs(pl, nullptr, nullptr));
                            }
                        } else {
                            Loc pl[MAX_UNIT_CELLS];
                            for (int k = 0; k < u.n; k++) {
                                if (is_carry) {
                                    const int kx = std::max(0, std::min(grid_x - 1, x + (here_locs[k].x - here_locs[0].x)));
                                    const int ky = std::max(0, std::min(grid_y - 1, y + (here_locs[k].y - here_locs[0].y)));
                                    pl[k] = Loc(kx, ky, here_locs[k].z);
                                } else {
                                    pl[k] = Loc(x, y, here_locs[k].z);
                                }
                            }
                            best_ts = slack_at_locs(pl, nullptr, nullptr);
                        }
                        if (best_ts <= now + min_gain)
                            continue;

                        bool any_free = false;
                        bool any_evict = false;
                        if (!tile_crowded) {
                            for (BelId b : ctx->getBelsByTile(x, y)) {
                                if (ctx->getBelType(b) != want)
                                    continue;
                                if (!u.cells[0]->testRegion(b))
                                    continue;
                                if (!ctx->checkBelAvail(b) && !(is_selmux || is_carry))
                                    continue;
                                if (is_lutff) {
                                    BelId fb = paired_ff_site(b);
                                    if (fb == BelId() || !ctx->checkBelAvail(fb) || !u.cells[1]->testRegion(fb))
                                        continue;
                                    if (u.lut_needs_a6 && (ctx->getBelLocation(b).z & 0xF) != BEL_6LUT)
                                        continue;
                                } else if (is_single_lut) {
                                    const int bz = ctx->getBelLocation(b).z & 0xF;
                                    if (bz != BEL_6LUT && (u.lut_needs_a6 || bz != BEL_5LUT))
                                        continue;
                                } else if (is_selmux || is_carry) {
                                    std::vector<std::pair<CellInfo *, BelId>> probe;
                                    if (!ctx->getClusterPlacement(u.cells[0]->cluster, b, probe) ||
                                        int(probe.size()) != u.n)
                                        continue;
                                    bool all_avail = true;
                                    bool evict_ok = true;
                                    int n_evict = 0;
                                    auto evictable_occ = [&](CellInfo *occ) -> bool {
                                        if (occ == nullptr || held.count(occ->name))
                                            return false;
                                        auto sit = cell_slack.find(occ->name);
                                        if (sit == cell_slack.end() ||
                                            sit->second < std::max<delay_t>(u.slack + 600, 500))
                                            return false;
                                        if (free_standing(occ) && (plain_lut(occ) || occ->type == id_SLICE_FFX))
                                            return true;
                                        // Also allow evicting non-critical 2-cell LUTFF clusters as a pair
                                        if (occ->cluster != ClusterId() && ctx->cells.count(occ->cluster)) {
                                            CellInfo *rt = ctx->cells.at(occ->cluster).get();
                                            Unit ou;
                                            if (rt->type == id_SLICE_LUTX && unit_of(rt, ou) && ou.is_lutff &&
                                                !held.count(ou.cells[0]->name) && !held.count(ou.cells[1]->name))
                                                return true;
                                        }
                                        return false;
                                    };
                                    for (const auto &e : probe) {
                                        if (e.second == BelId() || !e.first->testRegion(e.second)) {
                                            all_avail = false;
                                            evict_ok = false;
                                            break;
                                        }
                                        if (!ctx->checkBelAvail(e.second)) {
                                            CellInfo *occ = ctx->getBoundBelCell(e.second);
                                            if (occ == nullptr || index_in_unit(occ) < 0) {
                                                all_avail = false;
                                                if (!evictable_occ(occ) || ++n_evict > 16) {
                                                    evict_ok = false;
                                                    break;
                                                }
                                            }
                                        }
                                    }
                                    if (all_avail) {
                                        any_free = true;
                                        break;
                                    }
                                    if (evict_ok && n_evict > 0)
                                        any_evict = true;
                                    continue;
                                }
                                any_free = true;
                                break;
                            }
                        }
                        if (any_free)
                            ranked_tiles.push_back(TileCand{best_ts, x, y, true});
                        else if (is_single_lut || ((is_selmux || is_carry) && any_evict))
                            swap_tiles.push_back(TileCand{best_ts, x, y, false});
                    }
                }
            }

            bool moved = false;
            if (!ranked_tiles.empty()) {
                std::sort(ranked_tiles.begin(), ranked_tiles.end(),
                          [](const TileCand &a, const TileCand &b) { return a.slack > b.slack; });

                for (int k = 0; k < u.n; k++)
                    ctx->unbindBel(here[k]);

                bool vacated_ok = true;
                for (int k = 0; k < u.n && vacated_ok; k++)
                    vacated_ok &= ctx->isBelLocationValid(here[k]);

                if (vacated_ok) {
                    const int max_t = std::min<int>(int(ranked_tiles.size()), LEGAL_TILE_TRIES);
                    for (int t = 0; t < max_t && !moved; t++) {
                        const int tx = ranked_tiles[t].x, ty = ranked_tiles[t].y;
                        // Try all free matching BELs in the tile, preferring BEL_6LUT over BEL_5LUT
                        std::vector<BelId> tile_bels;
                        for (BelId b : ctx->getBelsByTile(tx, ty)) {
                            if (ctx->getBelType(b) != want || !ctx->checkBelAvail(b) || !u.cells[0]->testRegion(b))
                                continue;
                            if (is_single_lut || is_lutff) {
                                const int bz = ctx->getBelLocation(b).z & 0xF;
                                if (bz != BEL_6LUT && (u.lut_needs_a6 || bz != BEL_5LUT))
                                    continue;
                            }
                            tile_bels.push_back(b);
                        }
                        std::stable_sort(tile_bels.begin(), tile_bels.end(), [&](BelId a, BelId b) {
                            return (ctx->getBelLocation(a).z & 0xF) < (ctx->getBelLocation(b).z & 0xF);
                        });

                        for (BelId b : tile_bels) {
                            std::vector<std::pair<CellInfo *, BelId>> target;
                            if (u.n == 1) {
                                target.emplace_back(u.cells[0], b);
                            } else if (is_lutff) {
                                BelId fb = paired_ff_site(b);
                                if (fb == BelId() || !ctx->checkBelAvail(fb) || !u.cells[1]->testRegion(fb))
                                    continue;
                                target.emplace_back(u.cells[0], b);
                                target.emplace_back(u.cells[1], fb);
                            } else {
                                if (!ctx->getClusterPlacement(u.cells[0]->cluster, b, target) ||
                                    int(target.size()) != u.n)
                                    continue;
                                bool ok_cp = true;
                                for (const auto &e : target)
                                    ok_cp &= (e.second != BelId()) && ctx->checkBelAvail(e.second) &&
                                             e.first->testRegion(e.second);
                                if (!ok_cp)
                                    continue;
                            }
                            // Exact check using each cell's actual candidate BEL location
                            Loc cand_locs[MAX_UNIT_CELLS];
                            for (const auto &e : target) {
                                const int idx = index_in_unit(e.first);
                                if (idx >= 0)
                                    cand_locs[idx] = ctx->getBelLocation(e.second);
                            }
                            if (slack_at_locs(cand_locs, nullptr, nullptr) <= now + min_gain)
                                continue;
                            for (size_t k = 0; k < target.size(); k++) {
                                int idx = index_in_unit(target[k].first);
                                ctx->bindBel(target[k].second, target[k].first,
                                             idx >= 0 ? strengths[idx] : STRENGTH_WEAK);
                            }
                            bool legal = true;
                            for (const auto &e : target)
                                legal &= ctx->isBelLocationValid(e.second);
                            if (legal) {
                                moved = true;
                                break;
                            }
                            for (const auto &e : target)
                                ctx->unbindBel(e.second);
                        }
                    }
                }

                if (!moved) {
                    for (int k = 0; k < u.n; k++)
                        ctx->bindBel(here[k], u.cells[k], strengths[k]);
                }
            }

            // Swap fallback for standalone LUTs on high-utilisation tiles
            if (!moved && is_single_lut && !swap_tiles.empty()) {
                std::sort(swap_tiles.begin(), swap_tiles.end(),
                          [](const TileCand &a, const TileCand &b) { return a.slack > b.slack; });
                const int tries = std::min<int>(int(swap_tiles.size()), 6);
                CellInfo *ci = u.cells[0];
                for (int t = 0; t < tries && !moved; t++) {
                    for (BelId b : ctx->getBelsByTile(swap_tiles[t].x, swap_tiles[t].y)) {
                        if (ctx->getBelType(b) != id_SLICE_LUTX)
                            continue;
                        CellInfo *vic = ctx->getBoundBelCell(b);
                        if (vic == nullptr || vic == ci || held.count(vic->name) || !plain_lut(vic) ||
                            !free_standing(vic))
                            continue;
                        auto sit = cell_slack.find(vic->name);
                        if (sit == cell_slack.end() || sit->second < threshold + 500)
                            continue;
                        if (!ci->testRegion(b) || !vic->testRegion(here[0]))
                            continue;
                        const int bz = ctx->getBelLocation(b).z & 0xF;
                        if (u.lut_needs_a6 && bz != BEL_6LUT)
                            continue;
                        const int hz = here_locs[0].z & 0xF;
                        if (vic->getPort(id_A6) != nullptr && hz != BEL_6LUT)
                            continue;
                        const PlaceStrength vic_str = vic->belStrength;
                        ctx->unbindBel(here[0]);
                        ctx->unbindBel(b);
                        ctx->bindBel(b, ci, strengths[0]);
                        ctx->bindBel(here[0], vic, vic_str);
                        if (ctx->isBelLocationValid(b) && ctx->isBelLocationValid(here[0])) {
                            moved = true;
                            swaps++;
                            mark_moved(vic, b, vic_str);
                            break;
                        }
                        ctx->unbindBel(b);
                        ctx->unbindBel(here[0]);
                        ctx->bindBel(here[0], ci, strengths[0]);
                        ctx->bindBel(b, vic, vic_str);
                    }
                }
            }

            // Eviction-move fallback for CARRY4 / SELMUX2_1 clusters in dense regions:
            // relocate up to 16 non-critical standalone LUT/FF or 2-cell LUTFF occupants into
            // vacated or nearby free BELs so stuck carry chains can move toward their critical endpoints.
            if (!moved && (is_carry || is_selmux) && !swap_tiles.empty()) {
                std::sort(swap_tiles.begin(), swap_tiles.end(),
                          [](const TileCand &a, const TileCand &b) { return a.slack > b.slack; });
                const int tries = std::min<int>(int(swap_tiles.size()), 12);
                for (int t = 0; t < tries && !moved; t++) {
                    const int tx = swap_tiles[t].x, ty = swap_tiles[t].y;
                    for (BelId b : ctx->getBelsByTile(tx, ty)) {
                        if (ctx->getBelType(b) != want || !u.cells[0]->testRegion(b))
                            continue;
                        std::vector<std::pair<CellInfo *, BelId>> target;
                        if (!ctx->getClusterPlacement(u.cells[0]->cluster, b, target) || int(target.size()) != u.n)
                            continue;
                        struct EvictRec
                        {
                            CellInfo *cell = nullptr;
                            CellInfo *ff_child = nullptr; // non-null for 2-cell LUTFF pair
                            BelId old_bel;
                            BelId old_ff_bel;
                            PlaceStrength old_str = STRENGTH_WEAK;
                            PlaceStrength old_ff_str = STRENGTH_WEAK;
                            BelId new_bel;
                            BelId new_ff_bel;
                        };
                        std::vector<EvictRec> evicted;
                        pool<IdString> ev_seen;
                        bool ok_ev = true;
                        Loc cand_locs[MAX_UNIT_CELLS];
                        for (const auto &e : target) {
                            if (e.second == BelId() || !e.first->testRegion(e.second)) {
                                ok_ev = false;
                                break;
                            }
                            const int idx = index_in_unit(e.first);
                            if (idx >= 0)
                                cand_locs[idx] = ctx->getBelLocation(e.second);
                            if (!ctx->checkBelAvail(e.second)) {
                                CellInfo *occ = ctx->getBoundBelCell(e.second);
                                if (occ == nullptr) {
                                    ok_ev = false;
                                    break;
                                }
                                if (index_in_unit(occ) >= 0)
                                    continue;
                                if (held.count(occ->name)) {
                                    ok_ev = false;
                                    break;
                                }
                                auto sit = cell_slack.find(occ->name);
                                if (sit == cell_slack.end() || sit->second < std::max<delay_t>(u.slack + 600, 500)) {
                                    ok_ev = false;
                                    break;
                                }
                                if (free_standing(occ) && (plain_lut(occ) || occ->type == id_SLICE_FFX)) {
                                    if (ev_seen.insert(occ->name).second)
                                        evicted.push_back(EvictRec{occ, nullptr, occ->bel, BelId(), occ->belStrength,
                                                                   STRENGTH_WEAK, BelId(), BelId()});
                                } else if (occ->cluster != ClusterId() && ctx->cells.count(occ->cluster)) {
                                    CellInfo *rt = ctx->cells.at(occ->cluster).get();
                                    Unit ou;
                                    if (rt->type == id_SLICE_LUTX && unit_of(rt, ou) && ou.is_lutff &&
                                        !held.count(ou.cells[0]->name) && !held.count(ou.cells[1]->name)) {
                                        if (ev_seen.insert(ou.cells[0]->name).second) {
                                            ev_seen.insert(ou.cells[1]->name);
                                            evicted.push_back(EvictRec{ou.cells[0], ou.cells[1], ou.cells[0]->bel,
                                                                       ou.cells[1]->bel, ou.cells[0]->belStrength,
                                                                       ou.cells[1]->belStrength, BelId(), BelId()});
                                        }
                                    } else {
                                        ok_ev = false;
                                        break;
                                    }
                                } else {
                                    ok_ev = false;
                                    break;
                                }
                            }
                        }
                        if (!ok_ev || evicted.empty() || evicted.size() > 16)
                            continue;
                        if (slack_at_locs(cand_locs, nullptr, nullptr) <= now + min_gain)
                            continue;

                        // Unbind u and all evicted cells/pairs, bind u at target, then re-home evicted occupants
                        for (int k = 0; k < u.n; k++)
                            ctx->unbindBel(here[k]);
                        for (const auto &ev : evicted) {
                            ctx->unbindBel(ev.old_bel);
                            if (ev.ff_child != nullptr)
                                ctx->unbindBel(ev.old_ff_bel);
                        }

                        for (const auto &e : target) {
                            const int idx = index_in_unit(e.first);
                            ctx->bindBel(e.second, e.first, idx >= 0 ? strengths[idx] : STRENGTH_WEAK);
                        }
                        bool cluster_legal = true;
                        for (const auto &e : target)
                            cluster_legal &= ctx->isBelLocationValid(e.second);
                        for (int k = 0; k < u.n && cluster_legal; k++)
                            cluster_legal &= ctx->isBelLocationValid(here[k]);

                        bool all_rehomed = cluster_legal;
                        for (size_t ei = 0; ei < evicted.size() && all_rehomed; ei++) {
                            auto &ev = evicted[ei];
                            const bool ev_lut = (ev.cell->type == id_SLICE_LUTX);
                            const bool ev_a6 = ev_lut && (ev.cell->getPort(id_A6) != nullptr);
                            const Loc ol = ctx->getBelLocation(ev.old_bel);
                            BelId nb, nfb;
                            auto try_tile_for_ev = [&](int ex, int ey) -> bool {
                                for (BelId cb : ctx->getBelsByTile(ex, ey)) {
                                    if (ctx->getBelType(cb) != ev.cell->type || !ctx->checkBelAvail(cb) ||
                                        !ev.cell->testRegion(cb))
                                        continue;
                                    if (ev_lut) {
                                        const int bz = ctx->getBelLocation(cb).z & 0xF;
                                        if (bz != BEL_6LUT && (ev_a6 || bz != BEL_5LUT))
                                            continue;
                                    }
                                    if (ev.ff_child != nullptr) {
                                        BelId fb = paired_ff_site(cb);
                                        if (fb == BelId() || !ctx->checkBelAvail(fb) || !ev.ff_child->testRegion(fb))
                                            continue;
                                        ctx->bindBel(cb, ev.cell, ev.old_str);
                                        ctx->bindBel(fb, ev.ff_child, ev.old_ff_str);
                                        if (ctx->isBelLocationValid(cb) && ctx->isBelLocationValid(fb)) {
                                            nb = cb;
                                            nfb = fb;
                                            return true;
                                        }
                                        ctx->unbindBel(fb);
                                        ctx->unbindBel(cb);
                                    } else {
                                        ctx->bindBel(cb, ev.cell, ev.old_str);
                                        if (ctx->isBelLocationValid(cb)) {
                                            nb = cb;
                                            return true;
                                        }
                                        ctx->unbindBel(cb);
                                    }
                                }
                                return false;
                            };
                            for (int k = 0; k < u.n && nb == BelId(); k++)
                                try_tile_for_ev(here_locs[k].x, here_locs[k].y);
                            for (int r = 0; r <= 6 && nb == BelId(); r++) {
                                for (int dx = -r; dx <= r && nb == BelId(); dx++) {
                                    for (int dy = -r; dy <= r && nb == BelId(); dy++) {
                                        if (std::max(std::abs(dx), std::abs(dy)) != r)
                                            continue;
                                        int ex = ol.x + dx, ey = ol.y + dy;
                                        if (ex < 0 || ey < 0 || ex >= grid_x || ey >= grid_y)
                                            continue;
                                        try_tile_for_ev(ex, ey);
                                    }
                                }
                            }
                            if (nb == BelId())
                                all_rehomed = false;
                            else {
                                ev.new_bel = nb;
                                ev.new_ff_bel = nfb;
                            }
                        }
                        if (all_rehomed) {
                            for (const auto &e : target)
                                all_rehomed &= ctx->isBelLocationValid(e.second);
                            for (const auto &ev : evicted) {
                                all_rehomed &= ctx->isBelLocationValid(ev.new_bel);
                                if (ev.ff_child != nullptr)
                                    all_rehomed &= ctx->isBelLocationValid(ev.new_ff_bel);
                            }
                        }
                        if (all_rehomed) {
                            moved = true;
                            swaps++;
                            for (const auto &ev : evicted) {
                                mark_moved(ev.cell, ev.old_bel, ev.old_str);
                                if (ev.ff_child != nullptr)
                                    mark_moved(ev.ff_child, ev.old_ff_bel, ev.old_ff_str);
                            }
                            break;
                        }
                        // Exact atomic rollback
                        for (const auto &ev : evicted) {
                            if (ev.new_ff_bel != BelId())
                                ctx->unbindBel(ev.new_ff_bel);
                            if (ev.new_bel != BelId())
                                ctx->unbindBel(ev.new_bel);
                        }
                        for (const auto &e : target)
                            ctx->unbindBel(e.second);
                        for (int k = 0; k < u.n; k++)
                            ctx->bindBel(here[k], u.cells[k], strengths[k]);
                        for (const auto &ev : evicted) {
                            ctx->bindBel(ev.old_bel, ev.cell, ev.old_str);
                            if (ev.ff_child != nullptr)
                                ctx->bindBel(ev.old_ff_bel, ev.ff_child, ev.old_ff_str);
                        }
                    }
                }
            }

            if (moved) {
                moves++;
                for (int k = 0; k < u.n; k++)
                    mark_moved(u.cells[k], here[k], strengths[k]);
                continue;
            }

            // Co-move fallback for co-located critical standalone LUT chains:
            // When 2..4 connected critical standalone LUTs sit in the same tile, moving one alone
            // breaks the 0 ps intra-slice hop (+360 ps cliff) and is rejected. Move the connected
            // same-tile critical group together to a single target tile at their external midpoint.
            if (!is_single_lut) {
                stuck_units.insert(u.cells[0]->name);
                continue;
            }
            const int hx = here_locs[0].x, hy = here_locs[0].y;
            std::vector<CellInfo *> group;
            pool<IdString> in_group;
            bool skipped_held = false;
            group.push_back(u.cells[0]);
            in_group.insert(u.cells[0]->name);
            for (size_t qi = 0; qi < group.size() && int(group.size()) < MAX_COMOVE_LUTS; qi++) {
                CellInfo *cur = group[qi];
                auto maybe_add = [&](CellInfo *nb) {
                    if (nb == nullptr || int(group.size()) >= MAX_COMOVE_LUTS)
                        return;
                    if (in_group.count(nb->name))
                        return;
                    if (!plain_lut(nb) || !free_standing(nb))
                        return;
                    Loc nl = ctx->getBelLocation(nb->bel);
                    if (nl.x != hx || nl.y != hy)
                        return;
                    auto sit = cell_slack.find(nb->name);
                    if (sit == cell_slack.end() || sit->second > threshold)
                        return;
                    if (held.count(nb->name)) {
                        skipped_held = true;
                        return;
                    }
                    in_group.insert(nb->name);
                    group.push_back(nb);
                };
                for (auto &p : cur->ports) {
                    NetInfo *net = p.second.net;
                    if (net == nullptr)
                        continue;
                    if (p.second.type == PORT_IN) {
                        maybe_add(net->driver.cell);
                    } else if (p.second.type == PORT_OUT && net->users.entries() <= 16) {
                        for (auto &usr : net->users)
                            maybe_add(usr.cell);
                    }
                }
            }
            if (group.size() < 2) {
                if (!skipped_held)
                    stuck_units.insert(u.cells[0]->name);
                continue;
            }

            // Collect external inputs and external outputs of the whole co-move group
            std::vector<InPin> g_ins;
            std::vector<OutPin> g_outs;
            bool g_ok = true;
            for (size_t k = 0; k < group.size() && g_ok; k++) {
                CellInfo *c = group[k];
                for (auto &p : c->ports) {
                    NetInfo *net = p.second.net;
                    if (net == nullptr)
                        continue;
                    if (p.second.type == PORT_IN) {
                        CellInfo *d = net->driver.cell;
                        if (d == nullptr || d->bel == BelId() || in_group.count(d->name))
                            continue;
                        delay_t sa, sr, ca, cr;
                        if (!times(d, net->driver.port, sa, sr) || !times(c, p.first, ca, cr))
                            continue;
                        InPin ip;
                        ip.cell = int(k);
                        ip.pin = p.first;
                        ip.src_loc = ctx->getBelLocation(d->bel);
                        ip.src_pin = net->driver.port;
                        ip.src_arrival = sa;
                        ip.required = cr;
                        g_ins.push_back(ip);
                    } else if (p.second.type == PORT_OUT) {
                        delay_t oa, orq;
                        if (!times(c, p.first, oa, orq))
                            continue;
                        for (auto &usr : net->users) {
                            if (usr.cell == nullptr || usr.cell->bel == BelId() || in_group.count(usr.cell->name))
                                continue;
                            delay_t ua, ur;
                            if (!times(usr.cell, usr.port, ua, ur))
                                continue;
                            OutPin op;
                            op.cell = int(k);
                            op.pin = p.first;
                            op.dst_loc = ctx->getBelLocation(usr.cell->bel);
                            op.dst_pin = usr.port;
                            op.src_arrival = oa;
                            op.dst_required = ur;
                            g_outs.push_back(op);
                            if (int(g_ins.size() + g_outs.size()) > MAX_PINS) {
                                g_ok = false;
                                break;
                            }
                        }
                    }
                }
            }
            if (!g_ok || g_ins.empty() || g_outs.empty()) {
                stuck_units.insert(u.cells[0]->name);
                continue;
            }

            // Evaluate group slack at tile (tx, ty): internal hops stay unchanged when
            // co-located into a single tile (tx, ty). By STA monotonicity, any combinational
            // path ip -> op through the group has old_slack >= max(old_in_s[ip], old_out_s[op]),
            // so its new slack is >= max(old_in_s[ip], old_out_s[op]) - (in_delta + out_delta).
            std::vector<Loc> g_old_locs(group.size());
            for (size_t k = 0; k < group.size(); k++)
                g_old_locs[k] = ctx->getBelLocation(group[k]->bel);
            std::vector<delay_t> g_old_in_d(g_ins.size()), g_old_in_s(g_ins.size());
            std::vector<delay_t> g_old_out_d(g_outs.size()), g_old_out_s(g_outs.size());
            for (size_t ii = 0; ii < g_ins.size(); ii++) {
                const auto &ip = g_ins[ii];
                g_old_in_d[ii] = predictDelay(ip.src_loc, ip.src_pin, g_old_locs[ip.cell], ip.pin);
                g_old_in_s[ii] = ip.required - (ip.src_arrival + g_old_in_d[ii]);
            }
            for (size_t oi = 0; oi < g_outs.size(); oi++) {
                const auto &op = g_outs[oi];
                g_old_out_d[oi] = predictDelay(g_old_locs[op.cell], op.pin, op.dst_loc, op.dst_pin);
                g_old_out_s[oi] = op.dst_required - (op.src_arrival + g_old_out_d[oi]);
            }
            std::vector<delay_t> in_deltas(g_ins.size()), out_deltas(g_outs.size());
            auto group_slack_at = [&](int tx, int ty, const InPin **gwin, const OutPin **gwout) -> delay_t {
                Loc tloc(tx, ty, 0);
                delay_t worst_in_s = NO_TIME, worst_out_s = NO_TIME;
                const InPin *win = nullptr;
                const OutPin *wout = nullptr;
                for (size_t ii = 0; ii < g_ins.size(); ii++) {
                    const auto &ip = g_ins[ii];
                    const delay_t new_d = predictDelay(ip.src_loc, ip.src_pin, tloc, ip.pin);
                    in_deltas[ii] = new_d - g_old_in_d[ii];
                    const delay_t s = g_old_in_s[ii] - in_deltas[ii];
                    if (s < worst_in_s) {
                        worst_in_s = s;
                        win = &ip;
                    }
                }
                for (size_t oi = 0; oi < g_outs.size(); oi++) {
                    const auto &op = g_outs[oi];
                    const delay_t new_d = predictDelay(tloc, op.pin, op.dst_loc, op.dst_pin);
                    out_deltas[oi] = new_d - g_old_out_d[oi];
                    const delay_t s = g_old_out_s[oi] - out_deltas[oi];
                    if (s < worst_out_s) {
                        worst_out_s = s;
                        wout = &op;
                    }
                }
                if (gwin)
                    *gwin = win;
                if (gwout)
                    *gwout = wout;
                delay_t s = NO_TIME;
                for (size_t ii = 0; ii < g_ins.size(); ii++) {
                    const delay_t ois = g_old_in_s[ii];
                    const delay_t id = in_deltas[ii];
                    for (size_t oi = 0; oi < g_outs.size(); oi++) {
                        const delay_t pair_s = std::max(ois, g_old_out_s[oi]) - (id + out_deltas[oi]);
                        if (pair_s < s)
                            s = pair_s;
                    }
                }
                return s;
            };

            const InPin *gwin = nullptr;
            const OutPin *gwout = nullptr;
            const delay_t g_now = group_slack_at(hx, hy, &gwin, &gwout);
            if (gwin == nullptr || gwout == nullptr)
                continue;

            int mx = (gwin->src_loc.x + gwout->dst_loc.x) / 2;
            int my = (gwin->src_loc.y + gwout->dst_loc.y) / 2;
            std::vector<TileCand> g_tiles;
            pool<uint64_t> seen_gtiles;
            const std::pair<int, int> g_centres[2] = {{mx, my}, {hx, hy}};
            for (const auto &gc : g_centres) {
                const int x0 = std::max(0, gc.first - radius), x1 = std::min(grid_x - 1, gc.first + radius);
                const int y0 = std::max(0, gc.second - radius), y1 = std::min(grid_y - 1, gc.second + radius);
                for (int x = x0; x <= x1; x++) {
                    for (int y = y0; y <= y1; y++) {
                        if (x == hx && y == hy)
                            continue;
                        const uint64_t tkey = (uint64_t(x) << 16) | uint64_t(y);
                        if (!seen_gtiles.insert(tkey).second)
                            continue;
                        const size_t tidx = size_t(x) * size_t(grid_y) + size_t(y);
                        if (!(tile_mask[tidx] & 1) || tile_free_luts[tidx] < int(group.size()) ||
                            tile_used_luts[tidx] + int(group.size()) > max_tile_luts_before + 1)
                            continue;
                        const delay_t gs = group_slack_at(x, y, nullptr, nullptr);
                        if (gs <= g_now + min_gain)
                            continue;
                        g_tiles.push_back(TileCand{gs, x, y, true});
                    }
                }
            }
            if (g_tiles.empty()) {
                if (!skipped_held)
                    stuck_units.insert(u.cells[0]->name);
                continue;
            }
            std::sort(g_tiles.begin(), g_tiles.end(),
                      [](const TileCand &a, const TileCand &b) { return a.slack > b.slack; });

            std::vector<BelId> g_here(group.size());
            std::vector<PlaceStrength> g_str(group.size());
            for (size_t k = 0; k < group.size(); k++) {
                g_here[k] = group[k]->bel;
                g_str[k] = group[k]->belStrength;
                ctx->unbindBel(g_here[k]);
            }
            bool g_vac_ok = true;
            for (size_t k = 0; k < group.size() && g_vac_ok; k++)
                g_vac_ok = ctx->isBelLocationValid(g_here[k]);
            bool g_moved = false;
            if (g_vac_ok) {
                const int max_t = std::min<int>(int(g_tiles.size()), LEGAL_TILE_TRIES);
                for (int t = 0; t < max_t && !g_moved; t++) {
                    std::vector<BelId> avail_bels;
                    for (BelId b : ctx->getBelsByTile(g_tiles[t].x, g_tiles[t].y))
                        if (ctx->getBelType(b) == id_SLICE_LUTX && ctx->checkBelAvail(b))
                            avail_bels.push_back(b);
                    // Prefer 6LUTs first so every member gets an unobstructed slot
                    std::stable_sort(avail_bels.begin(), avail_bels.end(), [&](BelId a, BelId b) {
                        return (ctx->getBelLocation(a).z & 0xF) < (ctx->getBelLocation(b).z & 0xF);
                    });
                    std::vector<BelId> chosen;
                    for (size_t k = 0; k < group.size(); k++) {
                        bool needs_a6 = group[k]->getPort(id_A6) != nullptr;
                        BelId pick;
                        for (BelId b : avail_bels) {
                            if (!ctx->checkBelAvail(b) || !group[k]->testRegion(b))
                                continue;
                            if (needs_a6 && (ctx->getBelLocation(b).z & 0xF) != BEL_6LUT)
                                continue;
                            ctx->bindBel(b, group[k], g_str[k]);
                            if (ctx->isBelLocationValid(b)) {
                                pick = b;
                                break;
                            }
                            ctx->unbindBel(b);
                        }
                        if (pick == BelId())
                            break;
                        chosen.push_back(pick);
                    }
                    if (chosen.size() == group.size()) {
                        g_moved = true;
                        break;
                    }
                    for (BelId b : chosen)
                        ctx->unbindBel(b);
                }
            }
            if (!g_moved) {
                for (size_t k = 0; k < group.size(); k++)
                    ctx->bindBel(g_here[k], group[k], g_str[k]);
                stuck_units.insert(u.cells[0]->name);
                continue;
            }
            comoves++;
            moves += int(group.size());
            for (size_t k = 0; k < group.size(); k++)
                mark_moved(group[k], g_here[k], g_str[k]);
        }

        total_moves += moves;
        total_swaps += swaps;
        total_comoves += comoves;
        if (ctx->verbose)
            log_info("    timing-move round %d: WNS %.3f ns, %d moves (%d swaps, %d co-moves)\n", round,
                     ctx->getDelayNS(wns), moves, swaps, comoves);
        if (moves == 0)
            break;
    }

    if (!best_place.empty()) {
        tmg.run();
        delay_t final_wns = NO_TIME;
        int64_t final_tns = 0;
        slack_metrics(final_wns, final_tns);
        if (final_wns < best_wns || (final_wns == best_wns && final_tns < best_tns)) {
            for (auto &kv : best_place) {
                CellInfo *c = ctx->cells.at(kv.first).get();
                if (c->bel != BelId())
                    ctx->unbindBel(c->bel);
            }
            for (auto &kv : best_place) {
                CellInfo *c = ctx->cells.at(kv.first).get();
                ctx->bindBel(kv.second, c, orig_strength.count(kv.first) ? orig_strength.at(kv.first) : STRENGTH_WEAK);
            }
        }
    }

    log_info("timing-move: %d moves (%d swaps, %d co-moves), WNS %.3f ns -> %.3f ns\n", total_moves, total_swaps,
             total_comoves, ctx->getDelayNS(initial_wns), ctx->getDelayNS(best_wns));
}

NEXTPNR_NAMESPACE_END

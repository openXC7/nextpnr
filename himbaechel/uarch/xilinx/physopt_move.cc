/*
 *  nextpnr -- Next Generation Place and Route
 *
 *  Timing-driven moves of the cells of critical paths in the placed design (-o physopt-move).
 *
 *  The analytical placer minimises wire length with timing as a weight on nets; what it leaves is a placement in which
 *  a critical path's cells can be far from one another, each sitting well for its other connections: successive LUTs
 *  of the worst path 30 to 50 tiles apart, back and forth across the device.  This pass takes each critical cell in
 *  turn and puts it where its own worst slack is greatest, everything it connects to staying where it is.
 *
 *  A round:
 *    1. Time the design with the placement's predicted delays.  A cell is critical when its slack is within a margin
 *       of the worst.
 *    2. For a critical cell, every pin gives a constraint that depends on where the cell is: an input, the arrival at
 *       its driver plus the predicted delay from there; an output, the time required at each reader less the predicted
 *       delay to it.  The slack of the cell at a site is the worst of these, with all its pins counted, so a move that
 *       helps the critical pin by ruining another is not taken for an improvement.
 *    3. The free sites around the cell and around the middle of its worst input's driver and its worst reader are
 *       tried, best first, until one is legal; the cell moves if its slack there is better.
 *    4. The times of a moved cell's neighbours are stale, so they wait for the next round.
 *  Rounds repeat until the worst slack stops improving; the placement with the best worst slack is the one kept.
 *
 *  What moves: a LUT or a flip-flop bound to nothing else, and a LUT with the one flip-flop it feeds in the same
 *  slice position, as a pair.  Carry chains, wide muxes, LUT5/LUT6 pairs, memories and everything else stay.
 *
 *  Permission to use, copy, modify, and/or distribute this software for any
 *  purpose with or without fee is hereby granted, provided that the above
 *  copyright notice and this permission notice appear in all copies.
 */

#include <algorithm>

#include "log.h"
#include "nextpnr.h"
#include "timing.h"
#include "util.h"

#include "extra_data.h"
#include "xilinx.h"

#define HIMBAECHEL_CONSTIDS "uarch/xilinx/constids.inc"
#include "himbaechel_constids.h"

NEXTPNR_NAMESPACE_BEGIN

namespace {

constexpr int MAX_PINS = 400;          // a cell with more connections than this stays (a high-fanout driver)
constexpr int MAX_LOCK_FANOUT = 64;    // readers of a net wider than this are not held back for a round
constexpr int LEGAL_TRIES = 12;        // sites tried, best first, before a cell is left where it is
constexpr delay_t MIN_GAIN = 20;       // ps: less than this is not worth a move
constexpr int STALL_ROUNDS = 4;        // rounds without a better worst slack before stopping
const delay_t NO_TIME = std::numeric_limits<delay_t>::max();

// What moves together: one cell, or a LUT and the flip-flop beside it.
struct Unit
{
    CellInfo *cells[2] = {nullptr, nullptr};
    int n = 0;
    delay_t slack = NO_TIME;
};

// A connection of a unit that reaches outside it (or between its two cells), prepared once per unit.
struct InPin
{
    int cell;          // which cell of the unit has the pin
    IdString pin;
    BelId src_bel;     // BelId() when the driver is the unit's other cell
    int src_cell = -1;
    IdString src_pin;
    delay_t src_arrival;
    delay_t required;  // at the pin, for a register input; NO_TIME for a combinational input
};
struct OutPin
{
    int cell;
    IdString pin;
    BelId dst_bel;
    int dst_cell = -1;
    IdString dst_pin;
    delay_t required;
    delay_t arrival;   // at the output, for a register output; NO_TIME for a combinational output
};

} // namespace

void XilinxImpl::physopt_move()
{
    if (!ctx->args.options.count("physopt-move"))
        return;
    int rounds = 40, radius = 5;
    {
        const std::string v = ctx->args.options.at("physopt-move").as<std::string>();
        if (!v.empty())
            rounds = std::max(1, std::atoi(v.c_str()));
        auto comma = v.find(',');
        if (comma != std::string::npos)
            radius = std::max(1, std::atoi(v.c_str() + comma + 1));
    }
    double margin_ns = 1.0;
    if (ctx->args.options.count("physopt-margin"))
        margin_ns = std::atof(ctx->args.options.at("physopt-margin").as<std::string>().c_str());
    const bool verbose = getenv("PHYSOPT_VERBOSE") != nullptr;

    auto free_standing = [&](const CellInfo *ci) {
        return ci->bel != BelId() && ci->belStrength <= STRENGTH_STRONG && ci->cluster == ClusterId() &&
               ci->constr_children.empty();
    };
    auto plain_lut = [&](const CellInfo *ci) {
        if (ci->type != id_SLICE_LUTX || ci->bel == BelId() || ci->belStrength > STRENGTH_STRONG)
            return false;
        if (ci->attrs.count(id_X_LUT_AS_SRL) || ci->attrs.count(id_X_LUT_AS_DRAM))
            return false;
        if ((ctx->getBelLocation(ci->bel).z & 0xF) != BEL_6LUT)
            return false;
        for (auto &p : ci->ports)
            if (p.second.type == PORT_OUT && p.first != id_O6 && p.second.net != nullptr)
                return false;
        return true;
    };
    // the flip-flop site beside a LUT site
    auto ff_site = [&](BelId lut_bel) {
        Loc l = ctx->getBelLocation(lut_bel);
        l.z = (l.z & ~0xF) | BEL_FF;
        return ctx->getBelByLocation(l);
    };
    auto unit_of = [&](CellInfo *ci, Unit &u) {
        u = Unit();
        if (ci->type == id_SLICE_LUTX) {
            if (!plain_lut(ci))
                return false;
            if (free_standing(ci)) {
                u.cells[0] = ci;
                u.n = 1;
                return true;
            }
            // a LUT whose cluster is itself and the flip-flop it feeds, in the same slice position
            if (ci->cluster != ci->name || ci->constr_children.size() != 1)
                return false;
            CellInfo *ff = ci->constr_children.front();
            if (ff->type != id_SLICE_FFX || ff->bel == BelId() || ff->belStrength > STRENGTH_STRONG ||
                !ff->constr_children.empty() || ff->bel != ff_site(ci->bel))
                return false;
            u.cells[0] = ci;
            u.cells[1] = ff;
            u.n = 2;
            return true;
        }
        if (ci->type == id_SLICE_FFX && free_standing(ci)) {
            u.cells[0] = ci;
            u.n = 1;
            return true;
        }
        return false;
    };

    TimingAnalyser tmg(ctx);
    tmg.setup_only = true;
    tmg.with_clock_skew = true;
    tmg.setup();
    auto times = [&](const CellInfo *ci, IdString port, delay_t &arrival, delay_t &required) {
        delay_t s;
        if (!tmg.get_arrival_slack(CellPortKey(ci->name, port), arrival, s))
            return false;
        required = arrival + s;
        return true;
    };
    auto worst_slack = [&]() {
        delay_t worst = NO_TIME;
        for (auto &cell : ctx->cells) {
            delay_t a, s;
            for (auto &p : cell.second->ports)
                if (p.second.type == PORT_IN && p.second.net != nullptr &&
                    tmg.get_arrival_slack(CellPortKey(cell.first, p.first), a, s))
                    worst = std::min(worst, s);
        }
        return worst;
    };

    dict<IdString, BelId> best_place; // where every cell this pass has moved was, at the best worst slack so far
    pool<IdString> ever_moved;
    delay_t best_wns = -NO_TIME, first_wns = 0;
    int stall = 0, total_moves = 0;
    for (int round = 0;; round++) {
        if (round > 0)
            tmg.run();
        const delay_t wns = worst_slack();
        if (round == 0)
            first_wns = wns;
        if (wns > best_wns) {
            best_wns = wns;
            stall = 0;
            best_place.clear();
            for (IdString name : ever_moved)
                best_place[name] = ctx->cells.at(name)->bel;
        } else {
            stall++;
        }
        if (round >= rounds || stall >= STALL_ROUNDS)
            break;
        const delay_t threshold = wns + delay_t(margin_ns * 1000);

        // 1. the critical units, worst first
        std::vector<Unit> units;
        for (auto &cell : ctx->cells) {
            CellInfo *ci = cell.second.get();
            Unit u;
            if (!unit_of(ci, u))
                continue;
            for (int k = 0; k < u.n; k++)
                for (auto &p : u.cells[k]->ports) {
                    delay_t a, s;
                    if (p.second.net != nullptr && p.first != id_CK &&
                        tmg.get_arrival_slack(CellPortKey(u.cells[k]->name, p.first), a, s))
                        u.slack = std::min(u.slack, s);
                }
            if (u.slack <= threshold)
                units.push_back(u);
        }
        std::sort(units.begin(), units.end(), [](const Unit &a, const Unit &b) { return a.slack < b.slack; });

        pool<IdString> held; // moved this round, or beside something that was
        int moves = 0;
        for (auto &u : units) {
            if (held.count(u.cells[0]->name) || (u.n == 2 && held.count(u.cells[1]->name)))
                continue;
            auto index_in_unit = [&](const CellInfo *c) {
                for (int k = 0; k < u.n; k++)
                    if (u.cells[k] == c)
                        return k;
                return -1;
            };
            // 2. the unit's connections
            std::vector<InPin> ins;
            std::vector<OutPin> outs;
            delay_t comb_delay[2] = {0, 0};
            bool is_comb[2] = {false, false};
            bool movable = true;
            for (int k = 0; k < u.n && movable; k++) {
                CellInfo *c = u.cells[k];
                is_comb[k] = c->type == id_SLICE_LUTX;
                for (auto &p : c->ports) {
                    NetInfo *net = p.second.net;
                    if (net == nullptr || p.first == id_CK)
                        continue;
                    if (p.second.type == PORT_IN) {
                        CellInfo *d = net->driver.cell;
                        if (d == nullptr || d->bel == BelId())
                            continue;
                        InPin ip;
                        ip.cell = k;
                        ip.pin = p.first;
                        ip.src_cell = index_in_unit(d);
                        ip.src_bel = d->bel;
                        ip.src_pin = net->driver.port;
                        delay_t req;
                        if (!times(d, net->driver.port, ip.src_arrival, req))
                            continue; // an untimed input (a constant, an asynchronous signal)
                        ip.required = NO_TIME;
                        if (is_comb[k]) {
                            DelayQuad dq;
                            if (ctx->getCellDelay(c, p.first, id_O6, dq))
                                comb_delay[k] = std::max(comb_delay[k], dq.maxDelay());
                        } else {
                            if (ip.src_cell >= 0)
                                continue; // fed by the unit's own LUT: counted at that LUT's output
                            delay_t a;
                            if (!times(c, p.first, a, ip.required))
                                continue;
                        }
                        ins.push_back(ip);
                    } else if (p.second.type == PORT_OUT) {
                        delay_t out_arrival = NO_TIME, out_required;
                        if (!is_comb[k] && !times(c, p.first, out_arrival, out_required))
                            continue;
                        for (auto &usr : net->users) {
                            if (usr.cell->bel == BelId())
                                continue;
                            OutPin op;
                            op.cell = k;
                            op.pin = p.first;
                            op.dst_cell = index_in_unit(usr.cell);
                            op.dst_bel = usr.cell->bel;
                            op.dst_pin = usr.port;
                            op.arrival = out_arrival;
                            delay_t a;
                            if (!times(usr.cell, usr.port, a, op.required))
                                continue;
                            outs.push_back(op);
                        }
                    }
                    if (int(ins.size() + outs.size()) > MAX_PINS) {
                        movable = false;
                        break;
                    }
                }
            }
            if (!movable || ins.empty() || outs.empty())
                continue;

            // the slack of the unit with its cells at the given sites, and which pins set it
            auto slack_at = [&](const BelId bels[2], const InPin **worst_in, const OutPin **worst_out) {
                delay_t latest[2] = {-NO_TIME, -NO_TIME}, earliest[2] = {NO_TIME, NO_TIME};
                delay_t slack = NO_TIME;
                const InPin *late_pin[2] = {nullptr, nullptr};
                const OutPin *early_pin[2] = {nullptr, nullptr};
                for (auto &ip : ins) {
                    const BelId from = ip.src_cell >= 0 ? bels[ip.src_cell] : ip.src_bel;
                    const delay_t t = ip.src_arrival + ctx->predictDelay(ctx->getBelLocation(from), ip.src_pin, ctx->getBelLocation(bels[ip.cell]), ip.pin);
                    if (ip.required != NO_TIME) {
                        if (ip.required - t < slack) {
                            slack = ip.required - t;
                            if (worst_in) {
                                *worst_in = &ip;
                                if (worst_out)
                                    *worst_out = nullptr;
                            }
                        }
                    } else if (t > latest[ip.cell]) {
                        latest[ip.cell] = t;
                        late_pin[ip.cell] = &ip;
                    }
                }
                for (auto &op : outs) {
                    const BelId to = op.dst_cell >= 0 ? bels[op.dst_cell] : op.dst_bel;
                    const delay_t need = op.required - ctx->predictDelay(ctx->getBelLocation(bels[op.cell]), op.pin, ctx->getBelLocation(to), op.dst_pin);
                    if (op.arrival != NO_TIME) {
                        if (need - op.arrival < slack) {
                            slack = need - op.arrival;
                            if (worst_out) {
                                *worst_out = &op;
                                if (worst_in)
                                    *worst_in = nullptr;
                            }
                        }
                    } else if (need < earliest[op.cell]) {
                        earliest[op.cell] = need;
                        early_pin[op.cell] = &op;
                    }
                }
                for (int k = 0; k < u.n; k++) {
                    if (!is_comb[k] || latest[k] == -NO_TIME || earliest[k] == NO_TIME)
                        continue;
                    const delay_t s = earliest[k] - comb_delay[k] - latest[k];
                    if (s < slack) {
                        slack = s;
                        if (worst_in)
                            *worst_in = late_pin[k];
                        if (worst_out)
                            *worst_out = early_pin[k];
                    }
                }
                return slack;
            };

            const BelId here[2] = {u.cells[0]->bel, u.n == 2 ? u.cells[1]->bel : BelId()};
            const InPin *worst_in = nullptr;
            const OutPin *worst_out = nullptr;
            const delay_t now = slack_at(here, &worst_in, &worst_out);
            if (now == NO_TIME)
                continue;

            // 3. the sites to try: around the unit, and around the middle of what holds it back
            std::vector<std::pair<int, int>> centres;
            Loc at = ctx->getBelLocation(here[0]);
            centres.push_back({at.x, at.y});
            {
                int sx = 0, sy = 0, n = 0;
                if (worst_in != nullptr && worst_in->src_cell < 0) {
                    Loc l = ctx->getBelLocation(worst_in->src_bel);
                    sx += l.x, sy += l.y, n++;
                }
                if (worst_out != nullptr && worst_out->dst_cell < 0) {
                    Loc l = ctx->getBelLocation(worst_out->dst_bel);
                    sx += l.x, sy += l.y, n++;
                }
                if (n > 0)
                    centres.push_back({sx / n, sy / n});
            }
            const IdString want = u.cells[0]->type;
            std::vector<std::pair<delay_t, BelId>> ranked;
            pool<std::pair<int, int>> seen_tiles;
            for (auto &centre : centres)
                for (int x = centre.first - radius; x <= centre.first + radius; x++)
                    for (int y = centre.second - radius; y <= centre.second + radius; y++) {
                        if (x < 0 || y < 0 || x >= ctx->getGridDimX() || y >= ctx->getGridDimY() ||
                            !seen_tiles.insert({x, y}).second)
                            continue;
                        for (BelId b : ctx->getBelsByTile(x, y)) {
                            if (ctx->getBelType(b) != want || !ctx->checkBelAvail(b))
                                continue;
                            BelId there[2] = {b, BelId()};
                            if (want == id_SLICE_LUTX) {
                                if ((ctx->getBelLocation(b).z & 0xF) != BEL_6LUT)
                                    continue;
                                if (u.n == 2) {
                                    there[1] = ff_site(b);
                                    if (there[1] == BelId() || !ctx->checkBelAvail(there[1]))
                                        continue;
                                }
                            }
                            const delay_t s = slack_at(there, nullptr, nullptr);
                            if (s > now + MIN_GAIN)
                                ranked.push_back({s, b});
                        }
                    }
            if (ranked.empty())
                continue;
            std::sort(ranked.begin(), ranked.end(),
                      [](const std::pair<delay_t, BelId> &a, const std::pair<delay_t, BelId> &b) {
                          return a.first > b.first;
                      });
            const PlaceStrength strength[2] = {u.cells[0]->belStrength,
                                               u.n == 2 ? u.cells[1]->belStrength : STRENGTH_WEAK};
            for (int k = 0; k < u.n; k++)
                ctx->unbindBel(here[k]);
            bool moved = false;
            for (int t = 0; t < int(ranked.size()) && t < LEGAL_TRIES && !moved; t++) {
                const BelId there[2] = {ranked[t].second, u.n == 2 ? ff_site(ranked[t].second) : BelId()};
                bool legal = true;
                for (int k = 0; k < u.n; k++)
                    ctx->bindBel(there[k], u.cells[k], strength[k]);
                for (int k = 0; k < u.n; k++)
                    legal &= ctx->isBelLocationValid(there[k]);
                if (legal) {
                    moved = true;
                    break;
                }
                for (int k = 0; k < u.n; k++)
                    ctx->unbindBel(there[k]);
            }
            if (!moved) {
                for (int k = 0; k < u.n; k++)
                    ctx->bindBel(here[k], u.cells[k], strength[k]);
                continue;
            }
            // 4. the unit and what it connects to have stale times now
            moves++;
            for (int k = 0; k < u.n; k++) {
                CellInfo *c = u.cells[k];
                held.insert(c->name);
                if (ever_moved.insert(c->name).second && !best_place.count(c->name))
                    best_place[c->name] = here[k];
                for (auto &p : c->ports) {
                    NetInfo *net = p.second.net;
                    if (net == nullptr || p.first == id_CK)
                        continue;
                    if (net->driver.cell != nullptr)
                        held.insert(net->driver.cell->name);
                    if (int(net->users.entries()) <= MAX_LOCK_FANOUT)
                        for (auto &usr : net->users)
                            held.insert(usr.cell->name);
                }
            }
        }
        total_moves += moves;
        if (verbose || round == 0)
            log_info("physopt-move: round %d: worst slack %.3f ns, %d critical cells (slack below %.3f ns), %d moved\n",
                     round + 1, ctx->getDelayNS(wns), int(units.size()), ctx->getDelayNS(threshold), moves);
        if (moves == 0)
            break;
    }

    // back to the placement that had the best worst slack
    int restored = 0;
    std::vector<std::pair<CellInfo *, BelId>> back;
    for (auto &bp : best_place) {
        CellInfo *c = ctx->cells.at(bp.first).get();
        if (c->bel != bp.second)
            back.push_back({c, bp.second});
    }
    std::vector<PlaceStrength> strengths;
    for (auto &b : back) {
        strengths.push_back(b.first->belStrength);
        ctx->unbindBel(b.first->bel);
    }
    for (size_t i = 0; i < back.size(); i++) {
        ctx->bindBel(back[i].second, back[i].first, strengths[i]);
        restored++;
    }
    for (auto &b : back)
        if (!ctx->isBelLocationValid(b.second))
            log_error("physopt-move: '%s' is not legal back at the site it was moved from\n", ctx->nameOf(b.first));
    tmg.run();
    log_info("physopt-move: %d moves; worst slack %.3f -> %.3f ns by the placement's predicted delays%s\n", total_moves,
             ctx->getDelayNS(first_wns), ctx->getDelayNS(worst_slack()),
             restored ? stringf(" (%d cells put back where the best placement had them)", restored).c_str() : "");
}

NEXTPNR_NAMESPACE_END

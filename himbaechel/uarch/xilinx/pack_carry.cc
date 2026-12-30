/*
 *  nextpnr -- Next Generation Place and Route
 *
 *  Copyright (C) 2019-2023  Myrtle Shah <gatecat@ds0.me>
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
#include <boost/optional.hpp>
#include <iterator>
#include <queue>
#include <unordered_set>
#include "chain_utils.h"
#include "design_utils.h"
#include "extra_data.h"
#include "log.h"
#include "nextpnr.h"
#include "pack.h"
#include "pins.h"

#define HIMBAECHEL_CONSTIDS "uarch/xilinx/constids.inc"
#include "himbaechel_constids.h"

NEXTPNR_NAMESPACE_BEGIN

// Whether the sum of the position whose carry-out is `carry` is read by anything.
static bool sum_used_beside(NetInfo *carry)
{
    CellInfo *muxcy = carry->driver.cell;
    if (muxcy == nullptr || muxcy->type != id_MUXCY)
        return false;
    NetInfo *s = muxcy->getPort(id_S), *ci = muxcy->getPort(id_CI);
    if (s == nullptr)
        return false;
    for (auto &usr : s->users) {
        if (usr.cell->type == id_XORCY && usr.port == id_LI && usr.cell->getPort(id_CI) == ci) {
            NetInfo *o = usr.cell->getPort(id_O);
            return o != nullptr && !o->users.empty();
        }
    }
    return false;
}

bool XC7Packer::has_illegal_fanout(NetInfo *carry)
{
    // Without carry_co_out, a carry net can only feed the next MUXCY/XORCY in the chain.
    if (!carry_co_out && carry->users.entries() > 2)
        return true;
    CellInfo *muxcy = nullptr, *xorcy = nullptr;
    for (auto &usr : carry->users) {
        if (usr.cell->type == id_MUXCY) {
            if (muxcy != nullptr)
                return true;
            else if (usr.port != id_CI)
                return true;
            else
                muxcy = usr.cell;
        } else if (usr.cell->type == id_XORCY) {
            if (xorcy != nullptr)
                return true;
            else if (usr.port != id_CI)
                return true;
            else
                xorcy = usr.cell;
        } else if (!carry_co_out) {
            return true;
        } else if (sum_used_beside(carry)) {
            // Both O[z] and CO[z] would need the position's single output mux.
            return true;
        }
    }
    if (muxcy && xorcy) {
        NetInfo *muxcy_s = muxcy->getPort(id_S);
        NetInfo *xorcy_li = xorcy->getPort(id_LI);
        if (muxcy_s != xorcy_li)
            return true;
    }
    return false;
}

void XilinxPacker::split_carry4s()
{
    std::vector<CellInfo *> carry4s;
    for (auto &cell : ctx->cells) {
        CellInfo *ci = cell.second.get();
        if (ci->type != id_CARRY4)
            continue;
        carry4s.push_back(ci);
    }
    for (CellInfo *ci : carry4s) {
        NetInfo *cin = ci->getPort(id_CI);
        if (cin == nullptr || cin->name == ctx->id("$PACKER_GND_NET")) {
            cin = ci->getPort(id_CYINIT);
        }
        ci->disconnectPort(id_CI);
        ci->disconnectPort(id_CYINIT);

        for (int i = 0; i < 4; i++) {
            CellInfo *xorcy = create_cell(id_XORCY, ctx->idf("%s$split$xorcy%d", ci->name.c_str(ctx), i));
            CellInfo *muxcy = create_cell(id_MUXCY, ctx->idf("%s$split$muxcy%d", ci->name.c_str(ctx), i));
            muxcy->connectPort(id_CI, cin);
            xorcy->connectPort(id_CI, cin);
            ci->movePortTo(ctx->idf("DI[%d]", i), muxcy, id_DI);
            muxcy->connectPort(id_S, ci->getPort(ctx->id("S[" + std::to_string(i) + "]")));
            ci->movePortTo(ctx->idf("S[%d]", i), xorcy, id_LI);
            ci->movePortTo(ctx->idf("O[%d]", i), xorcy, id_O);
            NetInfo *co = ci->getPort(ctx->idf("CO[%d]", i));
            ci->disconnectPort(ctx->idf("CO[%d]", i));
            if (!co)
                co = create_internal_net(ci->name, stringf("$split$co%d", i), false);
            muxcy->connectPort(id_O, co);
            cin = co;
            const bool carry4_has_a_bel = i == 0 && ci->attrs.count(id_BEL);
            if (carry4_has_a_bel)
                placed_carry4_of_muxcy[muxcy->name] = std::make_pair(ci->name, ci->attrs.at(id_BEL).as_string());
        }
        packed_cells.insert(ci->name);
    }
    flush_cells();
}

// An open carry input does not read a constant: DI reads the slice's X input and S the LUT of its position, whichever
// cell uses them. yosys ties the open inputs of a CARRY4 low but leaves those of a MUXCY open, so tie them low here,
// before pack_carries() adds MUXCYs of its own, which have no DI.
void XC7Packer::tie_open_carry_inputs()
{
    NetInfo *gnd = ctx->nets.at(ctx->id("$PACKER_GND_NET")).get();
    int tied = 0;
    auto tie_if_open = [&](CellInfo *ci, IdString port) {
        const bool port_has_a_net = ci->getPort(port) != nullptr;
        if (port_has_a_net)
            return;
        const bool port_is_missing = !ci->ports.count(port);
        if (port_is_missing)
            ci->addInput(port);
        ci->connectPort(port, gnd);
        ++tied;
    };
    for (auto &cell : ctx->cells) {
        CellInfo *ci = cell.second.get();
        const bool is_muxcy = ci->type == id_MUXCY;
        const bool is_xorcy = ci->type == id_XORCY;
        if (is_muxcy) {
            tie_if_open(ci, id_DI);
            tie_if_open(ci, id_S);
        } else if (is_xorcy) {
            tie_if_open(ci, id_LI);
        }
    }
    const bool any_tied = tied > 0;
    if (any_tied)
        log_info("   Tied %d open MUXCY and XORCY inputs to ground.\n", tied);
}

// A BEL on a CARRY4 of a chain places the whole chain: the placer binds a
// cluster around its root, so the root gets the BEL that puts each placed
// CARRY4 where its own BEL says, and the placed CARRY4s must agree on it.
// With carry chains in both slices the placer puts the chain in its root's
// slice and CARRY4 k on the k-th CARRY4 up the column from the root
// (XilinxImpl::getClusterPlacement()): the root is found the same way, down
// from the BEL; otherwise it is the first slice, at the fixed offsets.
void XC7Packer::place_chain_by_carry4_bels(const std::vector<CellInfo *> &carry4s,
                                           const std::vector<std::pair<int, std::string>> &placed_carry4s)
{
    const bool no_carry4_has_a_bel = placed_carry4s.empty();
    if (no_carry4_has_a_bel)
        return;
    const bool chain_follows_the_carry4s = uarch->carry_chains_in_both_slices();
    // The CARRY4 `blocks` CARRY4s up (or down) the column from `bel`, BelId() past the column's end
    auto carry4_along = [&](BelId bel, int blocks, bool up) {
        for (int i = 0; i < blocks && bel != BelId(); i++)
            bel = uarch->carry4_next(bel, up);
        return bel;
    };
    // The root's CARRY4 for CARRY4 `k` of the chain at `bel`
    auto root_bel_below = [&](BelId bel, const CellInfo *c4, int k) {
        Loc loc = ctx->getBelLocation(bel);
        const bool along_the_carry4s = uarch->carry_chains_in_both_slices();
        if (along_the_carry4s) {
            loc.z = BEL_CARRY4 + ((loc.z >> 4) >= 4 ? (4 << 4) : 0);
            return carry4_along(ctx->getBelByLocation(loc), k, false);
        }
        loc.y -= c4->constr_y;
        loc.z = BEL_CARRY4;
        return ctx->getBelByLocation(loc);
    };
    CellInfo *root = carry4s.front();
    // The BEL as the design wrote it, for messages
    auto design_bel = [&](const CellInfo *c4, const std::string &bel) {
        auto user_bel = uarch->user_bels.find(c4->name);
        return user_bel == uarch->user_bels.end() ? bel : user_bel->second.first;
    };
    BelId root_bel;
    const CellInfo *root_set_by = nullptr;
    std::string root_set_by_bel;
    for (const auto &placed : placed_carry4s) {
        const CellInfo *c4 = carry4s.at(placed.first);
        BelId bel = ctx->getBelByNameStr(placed.second);
        const bool bel_exists = bel != BelId();
        if (!bel_exists)
            log_error("No Bel named '%s' located for this chip (processing BEL attribute on '%s')\n",
                      placed.second.c_str(), c4->name.c_str(ctx));
        BelId wanted_root_bel = root_bel_below(bel, c4, placed.first);
        const bool no_carry4s_below = chain_follows_the_carry4s && wanted_root_bel == BelId();
        if (no_carry4s_below)
            log_error("CARRY4 '%s' has BEL '%s', but the column has no %d CARRY4(s) below it, in its slice, for the "
                      "start of its chain\n",
                      c4->name.c_str(ctx), design_bel(c4, placed.second).c_str(), placed.first);
        const bool chain_fits_below_the_bel = wanted_root_bel != BelId();
        if (!chain_fits_below_the_bel)
            log_error("CARRY4 '%s' has BEL '%s', but there is no CARRY4 for the start of its chain %d row(s) "
                      "below it\n",
                      c4->name.c_str(ctx), design_bel(c4, placed.second).c_str(), -c4->constr_y);
        const bool bels_disagree = root_set_by != nullptr && wanted_root_bel != root_bel;
        if (bels_disagree)
            log_error("CARRY4s '%s' and '%s' are in one carry chain, but their BELs '%s' and '%s' do not place "
                      "them one after the other\n",
                      root_set_by->name.c_str(ctx), c4->name.c_str(ctx),
                      design_bel(root_set_by, root_set_by_bel).c_str(), design_bel(c4, placed.second).c_str());
        root_bel = wanted_root_bel;
        root_set_by = c4;
        root_set_by_bel = placed.second;
    }
    // Every CARRY4 of the chain needs a CARRY4 site where the placer will put
    // it (at its fixed offset from the root, or the next CARRY4 up the column);
    // the placer cannot place the chain otherwise.
    Loc root_loc = ctx->getBelLocation(root_bel);
    const bool chain_runs_off_its_column =
            chain_follows_the_carry4s && carry4_along(root_bel, int(carry4s.size()) - 1, true) == BelId();
    if (chain_runs_off_its_column)
        log_error("CARRY4 '%s' has BEL '%s', but its chain of %d CARRY4s would then run past the end of its column "
                  "of CARRY4s\n",
                  root_set_by->name.c_str(ctx), design_bel(root_set_by, root_set_by_bel).c_str(), int(carry4s.size()));
    const bool offsets_are_fixed = !chain_follows_the_carry4s;
    for (size_t i = 0; offsets_are_fixed && i < carry4s.size(); i++) {
        Loc loc = root_loc;
        loc.y += carry4s.at(i)->constr_y;
        loc.z = BEL_CARRY4;
        const bool carry4_site_at_offset = ctx->getBelByLocation(loc) != BelId();
        if (!carry4_site_at_offset)
            log_error("CARRY4 '%s' has BEL '%s', but its chain of %d CARRY4s would then need a CARRY4 on a row "
                      "with none, %d row(s) above the chain's start (for CARRY4 %d of the chain)\n",
                      root_set_by->name.c_str(ctx), design_bel(root_set_by, root_set_by_bel).c_str(),
                      int(carry4s.size()), -carry4s.at(i)->constr_y, int(i));
    }
    // The placer binds the root, and the cluster around it, by the root's BEL.
    root->attrs[id_BEL] = ctx->getBelName(root_bel).str(ctx);
}

void XC7Packer::pack_carries()
{
    log_info("Packing carries..\n");
    auto opt_enabled = [&](const char *name, bool def_val) {
        if (!ctx->args.options.count(name))
            return def_val;
        const std::string &v = ctx->args.options.at(name).as<std::string>();
        if (v == "on" || v == "1")
            return true;
        if (v == "off" || v == "0")
            return false;
        log_error("-o %s=%s: expected on, 1, off or 0\n", name, v.c_str());
    };
    const bool di_bypass_allowed = opt_enabled("carry-di-bypass", true);
    const bool s_keep = opt_enabled("carry-s-keep", true);
    carry_co_out = opt_enabled("carry-co-out", true);
    const IdString gnd_net = ctx->id("$PACKER_GND_NET"), vcc_net = ctx->id("$PACKER_VCC_NET");

    split_carry4s();
    tie_open_carry_inputs();

    // Index BEL-pinned slice users so carry packing avoids X-input and OUTMUX conflicts
    // on constrained carry slices and falls back to feedthrough LUTs / feed-out stages.
    dict<Loc, std::vector<CellInfo *>> pinned_x_cells;
    dict<Loc, std::vector<CellInfo *>> pinned_local_drivers;
    pool<Loc> pinned_outmux_locs;
    for (auto &cell : ctx->cells) {
        CellInfo *ci = cell.second.get();
        if (ci->type == id_CARRY4 || ci->type == id_MUXCY || ci->type == id_XORCY)
            continue;
        if (!ci->attrs.count(id_BEL))
            continue;
        BelId bel = ctx->getBelByNameStr(ci->attrs.at(id_BEL).as_string());
        if (bel == BelId() || !uarch->is_logic_tile(bel))
            continue;
        Loc loc = ctx->getBelLocation(bel);
        int eighth = loc.z >> 4;
        int btype = loc.z & 0xF;
        Loc pos(loc.x, loc.y, eighth);
        if (btype == BEL_FF || btype == BEL_FF2) {
            pinned_x_cells[pos].push_back(ci);
            if (btype == BEL_FF2) {
                NetInfo *q = ci->getPort(id_Q);
                if (q != nullptr && !q->users.empty())
                    pinned_outmux_locs.insert(pos);
            }
        } else if (btype == BEL_F7MUX) {
            pinned_x_cells[pos].push_back(ci);
            pinned_local_drivers[pos].push_back(ci);
            NetInfo *out = ci->getPort(id_O);
            if (!out)
                out = ci->getPort(id_OUT);
            if (out != nullptr && !out->users.empty())
                pinned_outmux_locs.insert(pos);
        } else if (btype == BEL_F8MUX) {
            Loc f8_pos(loc.x, loc.y, eighth + 1);
            pinned_x_cells[f8_pos].push_back(ci);
            pinned_local_drivers[f8_pos].push_back(ci);
            NetInfo *out = ci->getPort(id_O);
            if (!out)
                out = ci->getPort(id_OUT);
            if (out != nullptr && !out->users.empty())
                pinned_outmux_locs.insert(f8_pos);
        } else if (btype == BEL_5LUT || btype == BEL_6LUT) {
            pinned_local_drivers[pos].push_back(ci);
            std::string tname = ci->type.str(ctx);
            bool is_mem_or_srl = tname.find("RAM") != std::string::npos || tname.find("SRL") != std::string::npos;
            if (is_mem_or_srl)
                pinned_x_cells[pos].push_back(ci);
            auto has_fabric_o5_user = [&](NetInfo *net) -> bool {
                if (net == nullptr)
                    return false;
                for (const auto &usr : net->users) {
                    CellInfo *uc = usr.cell;
                    if (uc == nullptr)
                        continue;
                    if (uc->type == id_CARRY4 || uc->type == id_MUXCY || uc->type == id_XORCY)
                        continue;
                    if (uc->attrs.count(id_BEL)) {
                        BelId ubel = ctx->getBelByNameStr(uc->attrs.at(id_BEL).as_string());
                        if (ubel != BelId() && uarch->is_logic_tile(ubel)) {
                            Loc uloc = ctx->getBelLocation(ubel);
                            int ubtype = uloc.z & 0xF;
                            if ((ubtype == BEL_FF || ubtype == BEL_FF2) &&
                                Loc(uloc.x, uloc.y, uloc.z >> 4) == pos)
                                continue;
                        }
                    }
                    return true;
                }
                return false;
            };
            if (btype == BEL_5LUT && !is_mem_or_srl) {
                NetInfo *o = ci->getPort(id_O);
                if (!o)
                    o = ci->getPort(id_O5);
                if (!o)
                    o = ci->getPort(id_O6);
                if (has_fabric_o5_user(o))
                    pinned_outmux_locs.insert(pos);
            } else if (btype == BEL_6LUT && ci->type == id_LUT6_2) {
                NetInfo *o5 = ci->getPort(id_O5);
                if (has_fabric_o5_user(o5))
                    pinned_outmux_locs.insert(pos);
            }
        }
    }

    auto carry4_bel_at_offset = [&](BelId ref_bel, int ref_block, int target_block) -> BelId {
        if (ref_bel == BelId())
            return BelId();
        if (target_block == ref_block)
            return ref_bel;
        if (uarch->carry_chains_in_both_slices()) {
            BelId bel = ref_bel;
            int delta = target_block - ref_block;
            bool up = delta > 0;
            for (int k = 0; k < std::abs(delta) && bel != BelId(); k++)
                bel = uarch->carry4_next(bel, up);
            return bel;
        }
        auto constr_y_of = [](int b) { return -(b + b / 25); };
        Loc loc = ctx->getBelLocation(ref_bel);
        loc.y += constr_y_of(target_block) - constr_y_of(ref_block);
        loc.z = BEL_CARRY4;
        return ctx->getBelByLocation(loc);
    };

    auto resolve_group_ref_bel = [&](const CarryGroup &grp, BelId &ref_bel, int &ref_block) {
        ref_bel = BelId();
        ref_block = 0;
        for (int i = 0; i < int(grp.muxcys.size()); i += 4) {
            auto fnd = placed_carry4_of_muxcy.find(grp.muxcys.at(i)->name);
            if (fnd == placed_carry4_of_muxcy.end())
                continue;
            BelId bel = ctx->getBelByNameStr(fnd->second.second);
            if (bel != BelId()) {
                ref_bel = bel;
                ref_block = i / 4;
                return;
            }
        }
    };

    auto is_pos_outmux_occupied = [&](BelId c4_bel, int z) -> bool {
        if (c4_bel == BelId())
            return false;
        Loc loc = ctx->getBelLocation(c4_bel);
        int half = (loc.z >> 4) >= 4 ? 1 : 0;
        return pinned_outmux_locs.count(Loc(loc.x, loc.y, half * 4 + z)) != 0;
    };

    auto is_pos_x_conflicting = [&](BelId c4_bel, int z, NetInfo *di_net, NetInfo *o_net, NetInfo *co_net) -> bool {
        if (c4_bel == BelId())
            return false;
        Loc loc = ctx->getBelLocation(c4_bel);
        int half = (loc.z >> 4) >= 4 ? 1 : 0;
        Loc pos(loc.x, loc.y, half * 4 + z);
        auto fnd = pinned_x_cells.find(pos);
        if (fnd == pinned_x_cells.end())
            return false;
        auto local_fnd = pinned_local_drivers.find(pos);
        for (CellInfo *pc : fnd->second) {
            BelId pbel = ctx->getBelByNameStr(pc->attrs.at(id_BEL).as_string());
            int btype = ctx->getBelLocation(pbel).z & 0xF;
            if (btype == BEL_FF || btype == BEL_FF2) {
                NetInfo *d = pc->getPort(id_D);
                if (d == nullptr || d == di_net)
                    continue;
                if (btype == BEL_FF && (d == o_net || d == co_net))
                    continue;
                bool locally_driven = false;
                if (d->driver.cell != nullptr && local_fnd != pinned_local_drivers.end()) {
                    for (CellInfo *drv : local_fnd->second) {
                        if (drv != d->driver.cell)
                            continue;
                        int dbtype = ctx->getBelLocation(ctx->getBelByNameStr(drv->attrs.at(id_BEL).as_string())).z &
                                     0xF;
                        if (btype == BEL_FF || dbtype == BEL_5LUT) {
                            locally_driven = true;
                            break;
                        }
                    }
                }
                if (!locally_driven)
                    return true;
            } else if (btype == BEL_F7MUX || btype == BEL_F8MUX) {
                NetInfo *sel = pc->getPort(id_S);
                if (!sel)
                    sel = pc->getPort(id_S0);
                if (sel != nullptr && sel != di_net)
                    return true;
            } else {
                // Pinned SLICEM memory/SRL LUT uses X input
                return true;
            }
        }
        return false;
    };

    // When a mid-chain carry-out CO[k] has external fabric readers AND its paired sum O[k] is also
    // used, both would contend for the subslice's single [A-D]MUX output pin, forcing the chain to
    // shatter across multiple CARRY4s via fabric CYINIT hops.  Using the exact CARRY4 identity
    //   O[k] = S[k] ^ CI[k]  =>  CI[k] = O[k] ^ S[k]  =>  CO[k] = S[k] ? ~O[k] : DI[k],
    // recompute the external CO[k] tap in a single LUT2/LUT3 so the dedicated carry spine stays unbroken.
    if (carry_co_out) {
        std::vector<CellInfo *> all_muxcys;
        for (auto &cell : ctx->cells)
            if (cell.second->type == id_MUXCY)
                all_muxcys.push_back(cell.second.get());
        int co_recomputed = 0;
        for (CellInfo *muxcy : all_muxcys) {
            NetInfo *co = muxcy->getPort(id_O);
            if (co == nullptr || co->users.entries() <= 1)
                continue;
            CellInfo *next_muxcy = nullptr, *next_xorcy = nullptr;
            bool bad_cont = false;
            std::vector<PortRef> ext_users;
            for (const auto &usr : co->users) {
                if (usr.cell->type == id_MUXCY && usr.port == id_CI) {
                    if (next_muxcy != nullptr)
                        bad_cont = true;
                    next_muxcy = usr.cell;
                } else if (usr.cell->type == id_XORCY && usr.port == id_CI) {
                    if (next_xorcy != nullptr)
                        bad_cont = true;
                    next_xorcy = usr.cell;
                } else {
                    ext_users.push_back(usr);
                }
            }
            if (bad_cont || ext_users.empty() || (next_muxcy == nullptr && next_xorcy == nullptr))
                continue;
            if (next_muxcy && next_xorcy && next_muxcy->getPort(id_S) != next_xorcy->getPort(id_LI))
                continue;
            NetInfo *s = muxcy->getPort(id_S), *di = muxcy->getPort(id_DI), *ci = muxcy->getPort(id_CI);
            if (s == nullptr || di == nullptr)
                continue;
            // Find paired XORCY whose sum O is used
            NetInfo *sum = nullptr;
            for (const auto &usr : s->users) {
                if (usr.cell->type == id_XORCY && usr.port == id_LI && usr.cell->getPort(id_CI) == ci) {
                    NetInfo *o = usr.cell->getPort(id_O);
                    if (o != nullptr && !o->users.empty()) {
                        sum = o;
                        break;
                    }
                }
            }
            if (sum == nullptr)
                continue;
            // Build replacement net for external CO users
            NetInfo *co_ext = nullptr;
            if (s->name == gnd_net) {
                co_ext = di;
            } else {
                std::string suffix = "$co_lut";
                std::string net_name = muxcy->name.str(ctx) + "$intnet$" + suffix;
                std::string lut_name = muxcy->name.str(ctx) + suffix;
                int uniq = 0;
                while (ctx->nets.count(ctx->id(net_name)) || ctx->cells.count(ctx->id(lut_name))) {
                    ++uniq;
                    suffix = "$co_lut$" + std::to_string(uniq);
                    net_name = muxcy->name.str(ctx) + "$intnet$" + suffix;
                    lut_name = muxcy->name.str(ctx) + suffix;
                }
                co_ext = ctx->createNet(ctx->id(net_name));
                if (s->name == vcc_net) {
                    create_lut(lut_name, {sum}, co_ext, Property(0b01, 2)); // ~sum
                } else if (di->name == gnd_net || di == s) {
                    create_lut(lut_name, {s, sum}, co_ext, Property(0b0010, 4)); // S & ~sum
                } else if (di->name == vcc_net) {
                    create_lut(lut_name, {s, sum}, co_ext, Property(0b0111, 4)); // ~S | ~sum
                } else {
                    create_lut(lut_name, {s, sum, di}, co_ext, Property(0b01110010, 8)); // S ? ~sum : DI
                }
            }
            for (const auto &usr : ext_users) {
                usr.cell->disconnectPort(usr.port);
                usr.cell->connectPort(usr.port, co_ext);
            }
            ++co_recomputed;
        }
        if (co_recomputed > 0)
            log_info("   Recomputed %d mid-chain carry taps via LUT to keep carry chains unbroken.\n", co_recomputed);
    }

    std::vector<CellInfo *> root_muxcys;
    // Find MUXCYs
    for (auto &cell : ctx->cells) {
        CellInfo *ci = cell.second.get();
        if (ci->type != id_MUXCY)
            continue;
        NetInfo *ci_net = ci->getPort(id_CI);
        if (!ci_net || !ci_net->driver.cell || ci_net->driver.cell->type != id_MUXCY || has_illegal_fanout(ci_net)) {
            root_muxcys.push_back(ci);
        }
    }

    // Create chains from root MUXCYs
    pool<IdString> processed_muxcys;
    std::vector<CarryGroup> groups;
    int muxcy_count = 0, xorcy_count = 0;
    for (size_t ri = 0; ri < root_muxcys.size(); ri++) {
        CellInfo *root = root_muxcys.at(ri);
        CarryGroup group;

        CellInfo *muxcy = root;
        NetInfo *mux_ci = nullptr;
        while (true) {

            group.muxcys.push_back(muxcy);
            ++muxcy_count;
            mux_ci = muxcy->getPort(id_CI);
            NetInfo *mux_s = muxcy->getPort(id_S);
            group.xorcys.push_back(nullptr);
            if (mux_s != nullptr) {
                for (auto &user : mux_s->users) {
                    if (user.cell->type == id_XORCY && user.port == id_LI) {
                        CellInfo *xorcy = user.cell;
                        NetInfo *xor_ci = xorcy->getPort(id_CI);
                        if (xor_ci == mux_ci) {
                            group.xorcys.back() = xorcy;
                            ++xorcy_count;
                            break;
                        }
                    }
                }
            }

            mux_ci = muxcy->getPort(id_O);
            if (mux_ci == nullptr)
                break;
            if (has_illegal_fanout(mux_ci))
                break;
            muxcy = nullptr;
            for (auto &user : mux_ci->users) {
                if (user.cell->type == id_MUXCY) {
                    muxcy = user.cell;
                    break;
                }
            }
            if (muxcy == nullptr)
                break;
        }
        // If a mid-chain CO[0..3] has an external load at a position whose output mux is already
        // occupied by a constrained slice user, split the chain here so the tap feeds out cleanly
        // via a dummy feed-out stage instead of failing xc7_logic_tile_valid().
        if (carry_co_out && !pinned_outmux_locs.empty()) {
            BelId split_ref_bel;
            int split_ref_block = 0;
            resolve_group_ref_bel(group, split_ref_bel, split_ref_block);
            if (split_ref_bel != BelId()) {
                for (int i = 0; i + 1 < int(group.muxcys.size()); i++) {
                    int z = i % 4;
                    NetInfo *co = group.muxcys.at(i)->getPort(id_O);
                    if (co == nullptr)
                        continue;
                    CellInfo *next_m = group.muxcys.at(i + 1);
                    CellInfo *next_x = group.xorcys.at(i + 1);
                    bool has_ext = false;
                    for (auto &usr : co->users) {
                        if ((usr.cell == next_m && usr.port == id_CI) || (usr.cell == next_x && usr.port == id_CI))
                            continue;
                        has_ext = true;
                        break;
                    }
                    if (!has_ext)
                        continue;
                    BelId c4_bel = carry4_bel_at_offset(split_ref_bel, split_ref_block, i / 4);
                    if (is_pos_outmux_occupied(c4_bel, z)) {
                        for (int j = i + 1; j < int(group.muxcys.size()); j++) {
                            --muxcy_count;
                            if (group.xorcys.at(j) != nullptr)
                                --xorcy_count;
                        }
                        root_muxcys.push_back(next_m);
                        group.muxcys.resize(i + 1);
                        group.xorcys.resize(i + 1);
                        mux_ci = co;
                        break;
                    }
                }
            }
        }
        if (mux_ci != nullptr) {
            if (mux_ci->users.entries() == 1 && (*mux_ci->users.begin()).cell->type == id_XORCY &&
                (*mux_ci->users.begin()).port == id_CI) {
                // Trailing XORCY at end, can pack into chain.
                CellInfo *xorcy = (*mux_ci->users.begin()).cell;
                CellInfo *dummy_muxcy = create_cell(id_MUXCY, ctx->idf("%s$legal_muxcy$", xorcy->name.c_str(ctx)));
                dummy_muxcy->connectPort(id_CI, mux_ci);
                dummy_muxcy->connectPort(id_S, xorcy->getPort(id_LI));
                group.muxcys.push_back(dummy_muxcy);
                group.xorcys.push_back(xorcy);
            } else if (mux_ci->users.entries() > 0) {
                CellInfo *last_xorcy = group.xorcys.back();
                NetInfo *last_sum = last_xorcy ? last_xorcy->getPort(id_O) : nullptr;
                const bool last_sum_used = last_sum != nullptr && !last_sum->users.empty();
                BelId grp_ref_bel;
                int grp_ref_block = 0;
                resolve_group_ref_bel(group, grp_ref_bel, grp_ref_block);
                const int last_idx = int(group.muxcys.size()) - 1;
                BelId last_c4_bel = carry4_bel_at_offset(grp_ref_bel, grp_ref_block, last_idx / 4);
                const bool last_outmux_occupied = is_pos_outmux_occupied(last_c4_bel, last_idx % 4);
                // With carry_co_out, if the last position's sum O[z] is unused and its output mux is not
                // already occupied by a constrained slice user, the carry net can leave directly through
                // CARRY4 CO[z] without a dummy feed-out stage.
                if (!carry_co_out || last_sum_used || last_outmux_occupied) {
                    // Users other than a MUXCY
                    // Feed out with a zero-driving LUT and a XORCY
                    // (creating a zero-driver using Vcc and an inverter for now...)
                    CellInfo *zero_lut =
                            create_lut(mux_ci->name.str(ctx) + "$feed$zero",
                                       {ctx->nets.at(ctx->id("$PACKER_VCC_NET")).get()}, nullptr, Property(1));
                    CellInfo *feed_xorcy = create_cell(id_XORCY, ctx->id(mux_ci->name.str(ctx) + "$feed$xor"));
                    CellInfo *dummy_muxcy = create_cell(id_MUXCY, ctx->id(mux_ci->name.str(ctx) + "$feed$muxcy"));

                    CellInfo *last_muxcy = mux_ci->driver.cell;

                    last_muxcy->disconnectPort(id_O);

                    zero_lut->connectPorts(id_O, feed_xorcy, id_LI);
                    zero_lut->connectPorts(id_O, dummy_muxcy, id_S);
                    last_muxcy->connectPorts(id_O, feed_xorcy, id_CI);
                    last_muxcy->connectPorts(id_O, dummy_muxcy, id_CI);

                    feed_xorcy->connectPort(id_O, mux_ci);

                    group.muxcys.push_back(dummy_muxcy);
                    group.xorcys.push_back(feed_xorcy);
                }
            }
        }

        groups.push_back(group);
    }
    flush_cells();

    log_info("   Grouped %d MUXCYs and %d XORCYs into %d chains.\n", muxcy_count, xorcy_count, int(root_muxcys.size()));

    // N.B. LUT6 is not a valid type here, as CARRY requires dual outputs
    pool<IdString> lut_types{id_LUT1, id_LUT2, id_LUT3, id_LUT4, id_LUT5};

    pool<IdString> folded_nets, exposed_nets;
    int moved = 0, duplicated = 0, bypassed = 0, s_kept = 0, co_exposed = 0;

    for (auto &grp : groups) {
        std::vector<CellInfo *> carry4s;
        // (index in carry4s, BEL) of each CARRY4 the netlist placed
        std::vector<std::pair<int, std::string>> placed_carry4s;
        BelId grp_ref_bel;
        int grp_ref_block = 0;
        resolve_group_ref_bel(grp, grp_ref_bel, grp_ref_block);
        for (int i = 0; i < int(grp.muxcys.size()); i++) {
            int z = i % 4;
            BelId cur_c4_bel = carry4_bel_at_offset(grp_ref_bel, grp_ref_block, i / 4);
            CellInfo *muxcy = grp.muxcys.at(i), *xorcy = grp.xorcys.at(i);
            auto placed = placed_carry4_of_muxcy.find(muxcy->name);
            const bool muxcy_starts_a_placed_carry4 = placed != placed_carry4_of_muxcy.end();
            const bool placed_carry4_starts_partway = muxcy_starts_a_placed_carry4 && z != 0;
            if (placed_carry4_starts_partway)
                log_error("CARRY4 '%s' has BEL '%s', but its carry chain starts %d position(s) into a CARRY4, "
                          "so it cannot be packed back on its own\n",
                          placed->second.first.c_str(ctx),
                          uarch->user_bels.count(placed->second.first)
                                  ? uarch->user_bels.at(placed->second.first).first.c_str()
                                  : placed->second.second.c_str(),
                          z);
            const bool starts_a_packed_carry4 = z == 0;
            const bool rebuilds_a_placed_carry4 = starts_a_packed_carry4 && muxcy_starts_a_placed_carry4;
            if (rebuilds_a_placed_carry4) {
                // The netlist's own CARRY4, rebuilt: it keeps the name and the BEL,
                // and check_user_bels() checks it under that name.
                carry4s.push_back(create_cell(id_CARRY4, placed->second.first));
                placed_carry4s.emplace_back(i / 4, placed->second.second);
            } else if (starts_a_packed_carry4) {
                carry4s.push_back(create_cell(id_CARRY4, ctx->idf("%s$PACKED_CARRY4$", muxcy->name.c_str(ctx))));
            }
            CellInfo *c4 = carry4s.back();
            CellInfo *root = carry4s.front();
            if (i == 0) {
                // Constrain initial CARRY4, forcing it to the CARRY4 of a logic tile
                c4->cluster = c4->name;
                c4->constr_abs_z = true;
                c4->constr_z = BEL_CARRY4;
            } else if (z == 0) {
                // Constrain relative to the root carry4
                c4->cluster = root->name;
                root->constr_children.push_back(c4);
                c4->constr_x = 0;
                // Looks no CARRY4 on the tile of which grid_y is a multiple of 26. Skip them
                c4->constr_y = -(i / 4 + i / (4 * 25));
                c4->constr_abs_z = true;
                c4->constr_z = BEL_CARRY4;
            }
            // Fold CI->CO connections into the CARRY4, except for those external ones every 8 units
            if (z == 0 && i == 0) {
                muxcy->movePortTo(id_CI, c4, id_CYINIT);
            } else if (z == 0 && i > 0) {
                muxcy->movePortTo(id_CI, c4, id_CI);
            } else {
                NetInfo *muxcy_ci = muxcy->getPort(id_CI);
                if (muxcy_ci)
                    folded_nets.insert(muxcy_ci->name);
                muxcy->disconnectPort(id_CI);
            }
            if (z == 3) {
                muxcy->movePortTo(id_O, c4, ctx->id("CO[3]"));
                NetInfo *co3 = c4->getPort(ctx->id("CO[3]"));
                if (co3)
                    exposed_nets.insert(co3->name);
            } else {
                NetInfo *muxcy_o = muxcy->getPort(id_O);
                CellInfo *next_muxcy = (i + 1 < int(grp.muxcys.size())) ? grp.muxcys.at(i + 1) : nullptr;
                CellInfo *next_xorcy = (i + 1 < int(grp.xorcys.size())) ? grp.xorcys.at(i + 1) : nullptr;
                bool has_external_load = false;
                const bool sum_used =
                        (xorcy != nullptr && xorcy->getPort(id_O) != nullptr && !xorcy->getPort(id_O)->users.empty());
                if (carry_co_out && !sum_used && muxcy_o != nullptr) {
                    for (auto &usr : muxcy_o->users) {
                        if ((usr.cell == next_muxcy && usr.port == id_CI) ||
                            (usr.cell == next_xorcy && usr.port == id_CI))
                            continue;
                        has_external_load = true;
                        break;
                    }
                }
                if (has_external_load) {
                    muxcy->movePortTo(id_O, c4, ctx->idf("CO[%d]", z));
                    exposed_nets.insert(muxcy_o->name);
                    ++co_exposed;
                } else {
                    if (muxcy_o)
                        folded_nets.insert(muxcy_o->name);
                    muxcy->disconnectPort(id_O);
                }
            }
            // Replace connections into the MUXCY with external CARRY4 ports
            muxcy->movePortTo(id_S, c4, ctx->idf("S[%d]", z));
            muxcy->movePortTo(id_DI, c4, ctx->idf("DI[%d]", z));
            packed_cells.insert(muxcy->name);
            // Fold MUXCY->XORCY into the CARRY4, if there is a XORCY
            if (xorcy) {
                // Replace XORCY output with external CARRY4 output
                xorcy->movePortTo(id_O, c4, ctx->idf("O[%d]", z));
                // Disconnect internal XORCY connectivity
                xorcy->disconnectPort(id_CI);
                xorcy->disconnectPort(id_LI);
                xorcy->disconnectPort(id_DI);
                packed_cells.insert(xorcy->name);
            }
            // Check legality of LUTs driving CARRY4, making them legal if they aren't already
            NetInfo *c4_s = c4->getPort(ctx->idf("S[%d]", z));
            NetInfo *c4_di = c4->getPort(ctx->idf("DI[%d]", z));
            // Keep track of the total LUT input count; cannot exceed five or the LUTs cannot be packed together
            pool<IdString> unique_lut_inputs;
            int s_inputs = 0;
            // Check that S and DI are validy and unqiuely driven by LUTs
            CellInfo *s_lut = nullptr, *di_lut = nullptr;
            // A LUT that drives S and other loads is moved into the carry site when it
            // is free, or duplicated there when it is already clustered (see below)
            CellInfo *s_dup_source = nullptr;
            pool<IdString> s_dup_inputs;
            if (c4_s) {
                const bool s_driven_by_lut =
                        c4_s->driver.cell != nullptr &&
                        (lut_types.count(c4_s->driver.cell->type) || (s_keep && c4_s->driver.cell->type == id_LUT6));
                const bool s_is_only_load = c4_s->users.entries() == 1;
                if (s_driven_by_lut && s_is_only_load) {
                    s_lut = c4_s->driver.cell;
                    for (int j = 0; j < 6; j++) {
                        NetInfo *ix = s_lut->getPort(ctx->idf("I%d", j));
                        if (ix) {
                            unique_lut_inputs.insert(ix->name);
                            s_inputs++;
                        }
                    }
                } else if (s_driven_by_lut) {
                    s_dup_source = c4_s->driver.cell;
                    for (int j = 0; j < 6; j++) {
                        NetInfo *ix = s_dup_source->getPort(ctx->idf("I%d", j));
                        if (ix)
                            s_dup_inputs.insert(ix->name);
                    }
                }
            }
            if (c4_di) {
                if (c4_di->users.entries() == 1 && c4_di->driver.cell != nullptr &&
                    lut_types.count(c4_di->driver.cell->type)) {
                    di_lut = c4_di->driver.cell;
                    for (int j = 0; j < 5; j++) {
                        NetInfo *ix = di_lut->getPort(ctx->idf("I%d", j));
                        if (ix) {
                            unique_lut_inputs.insert(ix->name);
                        }
                    }
                }
            }
            // A DI with no LUT beside the S LUT takes the bypass pin unless it is a constant (LUT INIT),
            // position 0's bypass pin carries CYINIT, or a constrained cell in this slice already requires
            // the X input for a different net: then it consumes no LUT input in the budget.
            const bool di_is_constant = c4_di != nullptr && (c4_di->name == gnd_net || c4_di->name == vcc_net);
            NetInfo *cyinit = (z == 0) ? c4->getPort(id_CYINIT) : nullptr;
            const bool bypass_pin_is_cyinit = cyinit != nullptr && cyinit != c4_di;
            const bool bypass_pin_blocked =
                    bypass_pin_is_cyinit ||
                    is_pos_x_conflicting(cur_c4_bel, z, c4_di, c4->getPort(ctx->idf("O[%d]", z)),
                                         c4->getPort(ctx->idf("CO[%d]", z)));
            const bool di_takes_bypass =
                    c4_di != nullptr && di_bypass_allowed && !di_is_constant && !bypass_pin_blocked;
            const bool di_can_bypass_any = c4_di == nullptr || (di_bypass_allowed && !bypass_pin_blocked);
            bool di_forced_bypass = false;
            if (s_dup_source) {
                pool<IdString> shared_inputs = unique_lut_inputs;
                for (IdString ix : s_dup_inputs)
                    shared_inputs.insert(ix);
                const int shared_input_count =
                        int(shared_inputs.size()) + ((c4_di && !di_lut && !di_takes_bypass) ? 1 : 0);
                bool duplicate_fits = shared_input_count <= 5 && s_dup_source->type != id_LUT6;
                if (!duplicate_fits && s_keep && di_lut == nullptr && di_can_bypass_any &&
                    int(s_dup_inputs.size()) <= 6) {
                    duplicate_fits = true;
                    if (c4_di != nullptr)
                        di_forced_bypass = true;
                    ++s_kept;
                }
                const bool source_is_free = s_dup_source->cluster == ClusterId();
                if (duplicate_fits && source_is_free) {
                    s_lut = s_dup_source;
                    s_inputs = int(s_dup_inputs.size());
                    unique_lut_inputs = shared_inputs;
                    ++moved;
                } else if (duplicate_fits) {
                    CellInfo *dup = ctx->createCell(ctx->idf("%s$S_DUP%d", s_dup_source->name.c_str(ctx), ++autoidx),
                                                    s_dup_source->type);
                    NetInfo *dup_out = ctx->createNet(ctx->idf("%s$S_DUP%d", c4_s->name.c_str(ctx), ++autoidx));
                    for (int j = 0; j < 6; j++) {
                        IdString ip = ctx->idf("I%d", j);
                        const bool source_has_input = s_dup_source->ports.count(ip);
                        if (!source_has_input)
                            continue;
                        dup->addInput(ip);
                        dup->connectPort(ip, s_dup_source->getPort(ip));
                    }
                    dup->addOutput(id_O);
                    dup->connectPort(id_O, dup_out);
                    dup->params = s_dup_source->params;
                    c4->disconnectPort(ctx->idf("S[%d]", z));
                    c4->connectPort(ctx->idf("S[%d]", z), dup_out);
                    s_lut = dup;
                    s_inputs = int(s_dup_inputs.size());
                    unique_lut_inputs = shared_inputs;
                    ++duplicated;
                }
            }
            int lut_inp_count = int(unique_lut_inputs.size());
            if (!s_lut)
                ++lut_inp_count; // for feedthrough
            if (c4_di && !di_lut && !di_takes_bypass && !di_forced_bypass)
                ++lut_inp_count; // for feedthrough
            const bool s_needs_a6 = s_lut != nullptr && s_lut->type == id_LUT6;
            const bool di_uses_5lut = di_lut != nullptr || (c4_di != nullptr && !di_takes_bypass && !di_forced_bypass);
            if (lut_inp_count > 5 || (s_needs_a6 && di_uses_5lut)) {
                if (s_keep && s_lut != nullptr && s_inputs <= 6 && di_can_bypass_any) {
                    // Keep the S LUT (even LUT5/LUT6) and route DI via the bypass pin
                    di_lut = nullptr;
                    if (c4_di != nullptr)
                        di_forced_bypass = true;
                    ++s_kept;
                } else {
                    // Must use feedthrough (or bypass pin) for at least one LUT
                    di_lut = nullptr;
                    if (s_needs_a6 || (s_inputs > 4 && !di_takes_bypass))
                        s_lut = nullptr;
                }
            }
            // If LUTs are nullptr, that means we need a feedthrough lut (or bypass pin for DI)
            if (!s_lut && c4_s) {
                PortRef pr;
                pr.cell = c4;
                pr.port = ctx->idf("S[%d]", z);
                auto s_feed = feed_through_lut(c4_s, {pr});
                s_lut = s_feed;
            }
            if (!di_lut && c4_di) {
                if (di_takes_bypass || di_forced_bypass) {
                    const IdString id_di_bypass = ctx->id("DI_BYPASS");
                    int mask = int_or_default(c4->params, id_di_bypass, 0) | (1 << z);
                    c4->params[id_di_bypass] = Property(mask, 4);
                    ++bypassed;
                } else {
                    PortRef pr;
                    pr.cell = c4;
                    pr.port = ctx->idf("DI[%d]", z);
                    auto di_feed = feed_through_lut(c4_di, {pr});
                    di_lut = di_feed;
                }
            }
            // Constrain LUTs relative to root CARRY4
            if (s_lut) {
                root->constr_children.push_back(s_lut);
                s_lut->cluster = root->name;
                s_lut->constr_x = 0;
                s_lut->constr_y = -(i / 4 + i / (4 * 25));
                s_lut->constr_abs_z = true;
                s_lut->constr_z = (z << 4 | BEL_6LUT);
            }
            if (di_lut) {
                root->constr_children.push_back(di_lut);
                di_lut->cluster = root->name;
                di_lut->constr_x = 0;
                di_lut->constr_y = -(i / 4 + i / (4 * 25));
                di_lut->constr_abs_z = true;
                di_lut->constr_z = (z << 4 | BEL_5LUT);
            }
        }
        place_chain_by_carry4_bels(carry4s, placed_carry4s);
    }
    flush_cells();
    if (moved > 0)
        log_info("   Moved %d shared LUTs driving carry S inputs into the carry site.\n", moved);
    if (duplicated > 0)
        log_info("   Duplicated %d shared LUTs driving carry S inputs.\n", duplicated);
    if (s_kept > 0)
        log_info("   Kept %d LUT5/LUT6 drivers of carry S inputs using DI bypass.\n", s_kept);
    if (bypassed > 0)
        log_info("   Routed %d carry DI inputs via slice bypass pins instead of buffer LUTs.\n", bypassed);
    if (co_exposed > 0)
        log_info("   Exposed %d carry CO outputs directly to fabric loads.\n", co_exposed);

    for (auto net : folded_nets)
        if (!exposed_nets.count(net))
            ctx->nets.erase(net);

    // XORCYs and MUXCYs not part of any chain (and therefore not packed into a CARRY4) must now be blasted
    // to boring soft logic (LUT2 or LUT3 - these will become SLICE_LUTXs later in the flow.)
    int remaining_muxcy = 0, remaining_xorcy = 0;
    for (auto &cell : ctx->cells) {
        if (cell.second->type == id_MUXCY)
            ++remaining_muxcy;
        else if (cell.second->type == id_XORCY)
            ++remaining_xorcy;
    }
    dict<IdString, XFormRule> softlogic_rules;
    softlogic_rules[id_MUXCY].new_type = id_LUT3;
    softlogic_rules[id_MUXCY].port_xform[id_DI] = id_I0;
    softlogic_rules[id_MUXCY].port_xform[id_CI] = id_I1;
    softlogic_rules[id_MUXCY].port_xform[id_S] = id_I2;
    // DI 1010 1010
    // CI 1100 1100
    //  S 1111 0000
    //  O 1100 1010
    softlogic_rules[id_MUXCY].set_params.emplace_back(id_INIT, Property(0xCA));

    softlogic_rules[id_XORCY].new_type = id_LUT2;
    softlogic_rules[id_XORCY].port_xform[id_CI] = id_I0;
    softlogic_rules[id_XORCY].port_xform[id_LI] = id_I1;
    // CI 1100
    // LI 1010
    //  O 0110
    softlogic_rules[id_XORCY].set_params.emplace_back(id_INIT, Property(0x6));

    generic_xform(softlogic_rules, false);
    log_info("   Blasted %d non-chain MUXCYs and %d non-chain XORCYs to soft logic\n", remaining_muxcy,
             remaining_xorcy);

    // Finally, use generic_xform to remove the [] from bus ports; and set up the logical-physical mapping for
    // RapidWright
    dict<IdString, XFormRule> c4_rules;
    c4_rules[id_CARRY4].new_type = id_CARRY4;
    c4_rules[id_CARRY4].port_xform[id_CI] = id_CIN;

    for (auto &cell : ctx->cells) {
        CellInfo *ci = cell.second.get();
        if (ci->type != id_CARRY4)
            continue;
        xform_cell(c4_rules, ci);
    }
}

NEXTPNR_NAMESPACE_END
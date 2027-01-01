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

bool XC7Packer::has_illegal_fanout(NetInfo *carry)
{
    // FIXME: sometimes we can feed out of the chain
    if (carry->users.entries() > 2)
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
        } else {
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
    split_carry4s();
    tie_open_carry_inputs();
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
    for (auto root : root_muxcys) {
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
                // Users other than a MUXCY
                // Feed out with a zero-driving LUT and a XORCY
                // (creating a zero-driver using Vcc and an inverter for now...)
                CellInfo *zero_lut = create_lut(mux_ci->name.str(ctx) + "$feed$zero",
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

        groups.push_back(group);
    }
    flush_cells();

    log_info("   Grouped %d MUXCYs and %d XORCYs into %d chains.\n", muxcy_count, xorcy_count, int(root_muxcys.size()));

    // N.B. LUT6 is not a valid type here, as CARRY requires dual outputs
    pool<IdString> lut_types{id_LUT1, id_LUT2, id_LUT3, id_LUT4, id_LUT5};

    pool<IdString> folded_nets;
    int moved = 0, duplicated = 0, bypassed = 0, di_shared = 0;
    // A DI input's mux has two legs: the position's O5, or the AX/BX/CX/DX
    // bypass pin straight from the fabric.  A net that is not a LUT output
    // fitting beside the S LUT used to get a buffer LUT in the 5LUT (9,000
    // of them on a 4-lane miner, each spending the position's 5LUT and a
    // LUT input); Vivado routes it to the bypass pin.  The bypass pin is
    // shared with the flip-flop's own bypass and the F7/F8 select, which
    // the legality model already arbitrates through x_sigs, so the choice is
    // recorded on the CARRY4 for the tag builder.  On by default on this
    // branch, to measure it in every CI job; -o carry-di-bypass=off restores
    // the buffers.
    const bool di_bypass_allowed = !(ctx->args.options.count("carry-di-bypass") &&
                                     ctx->args.options.at("carry-di-bypass").as<std::string>() == "off");
    const IdString gnd_net = ctx->id("$PACKER_GND_NET"), vcc_net = ctx->id("$PACKER_VCC_NET");

    for (auto &grp : groups) {
        std::vector<CellInfo *> carry4s;
        // (index in carry4s, BEL) of each CARRY4 the netlist placed
        std::vector<std::pair<int, std::string>> placed_carry4s;
        for (int i = 0; i < int(grp.muxcys.size()); i++) {
            int z = i % 4;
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
            } else {
                NetInfo *muxcy_o = muxcy->getPort(id_O);
                if (muxcy_o)
                    folded_nets.insert(muxcy_o->name);
                muxcy->disconnectPort(id_O);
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
                const bool s_driven_by_lut = c4_s->driver.cell != nullptr && lut_types.count(c4_s->driver.cell->type);
                const bool s_is_only_load = c4_s->users.entries() == 1;
                if (s_driven_by_lut && s_is_only_load) {
                    s_lut = c4_s->driver.cell;
                    for (int j = 0; j < 5; j++) {
                        NetInfo *ix = s_lut->getPort(ctx->idf("I%d", j));
                        if (ix) {
                            unique_lut_inputs.insert(ix->name);
                            s_inputs++;
                        }
                    }
                } else if (s_driven_by_lut) {
                    s_dup_source = c4_s->driver.cell;
                    for (int j = 0; j < 5; j++) {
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
            // A DI with no LUT beside the S LUT takes the bypass pin unless it is a constant (a LUT INIT, see
            // below), position 0's bypass pin carries CYINIT, or the net is on a pin of the S LUT (see di_on_s_pin):
            // then it needs no LUT input in the budget, and the S LUT keeps the 6LUT whatever its input count.
            // Decided before the S LUT's move or duplicate below, whose budget it is part of.
            const bool di_is_constant = c4_di != nullptr && (c4_di->name == gnd_net || c4_di->name == vcc_net);
            NetInfo *cyinit = (z == 0) ? c4->getPort(id_CYINIT) : nullptr;
            const bool bypass_pin_is_cyinit = cyinit != nullptr && cyinit != c4_di;
            const bool di_bypass_eligible = c4_di != nullptr && di_bypass_allowed && !di_is_constant && !bypass_pin_is_cyinit;
            if (s_dup_source) {
                // On a 7-series slice the O6 of the LUT in position z drives the CARRY4 S
                // input, the flip-flop D mux (AFFMUX) and the slice output pin at once.
                // The single-load check above is a packer simplification, not a silicon
                // limit: the LUT can sit in the carry site and its other loads leave
                // through O6. abc9, always on in synth_xilinx since yosys 0.69, makes
                // that sharing common: a counter's bit-0 inverter drives S[0] and the
                // bit-0 flip-flop. Move the LUT in when it is not clustered yet. If an
                // earlier S already absorbed it, duplicate instead: the copy drives only
                // this S and the original keeps its other loads. Either replaces the
                // route-through, and only when the inputs fit beside the DI LUT or its
                // feed-through, inside the same 5-input budget.
                pool<IdString> shared_inputs = unique_lut_inputs;
                for (IdString ix : s_dup_inputs)
                    shared_inputs.insert(ix);
                // The DI costs a pin of its own only as a feed-through on a net the pair doesn't read already: a
                // DI on one of the shared S LUT's pins passes through on it, and one that takes the bypass pin
                // needs none (Sourcery on #406: counting a pin for either turned a five-input shared S LUT into a
                // feed-through)
                const bool di_on_shared_pin = c4_di != nullptr && shared_inputs.count(c4_di->name);
                const bool di_needs_pin = !di_lut && !di_on_shared_pin && !di_bypass_eligible;
                const int shared_input_count = int(shared_inputs.size()) + (di_needs_pin ? 1 : 0);
                const bool duplicate_fits = shared_input_count <= 5;
                const bool source_is_free = s_dup_source->cluster == ClusterId();
                if (duplicate_fits && source_is_free) {
                    s_lut = s_dup_source;
                    s_inputs = int(s_dup_inputs.size());
                    unique_lut_inputs = shared_inputs;
                    ++moved;
                } else if (duplicate_fits) {
                    // Named after the carry and the S input it feeds (at most one
                    // duplicate each), not a counter over the design: a block
                    // instantiated many times from one mapped netlist then gets the
                    // same names in every instance, which placing it by template
                    // relies on.
                    CellInfo *dup = ctx->createCell(ctx->idf("%s$S%d_DUP", c4->name.c_str(ctx), z), s_dup_source->type);
                    NetInfo *dup_out = ctx->createNet(ctx->idf("%s$S%d_DUP_O", c4->name.c_str(ctx), z));
                    for (int j = 0; j < 5; j++) {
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
            // A DI net that is already an input of the S LUT passes through the 5LUT on that same pin
            // (fixup_placement gives a net on both LUTs one pin): the buffer costs no pin and no route.  The
            // bypass pin would cost both -- one more sink on the net, and the X pin the position's flip-flops
            // need for a fabric-fed D -- to free a 5LUT that can only take a LUT reading the S LUT's own pins.
            // That is most DIs of an adder (DI is one operand, S = a ^ b), and it is where the bypass made
            // a nearly full part unroutable (sonata-linux, openXC7/nextpnr#404).  Vivado packs it the same way.
            const bool di_has_no_lut = !di_lut;
            const bool di_on_s_pin = di_has_no_lut && c4_di != nullptr && s_lut != nullptr &&
                                     unique_lut_inputs.count(c4_di->name);
            const bool di_takes_bypass = di_bypass_eligible && !di_on_s_pin;
            int lut_inp_count = int(unique_lut_inputs.size());
            if (!s_lut)
                ++lut_inp_count; // for feedthrough
            if (di_has_no_lut) {
                const bool di_needs_own_pin = !di_takes_bypass && !di_on_s_pin;
                if (di_needs_own_pin)
                    ++lut_inp_count; // for feedthrough
            }
            if (lut_inp_count > 5) {
                // Must use feedthrough (or the bypass pin) for at least one LUT
                di_lut = nullptr;
                const bool s_needs_feedthrough = s_inputs > 4 && !di_takes_bypass;
                if (s_needs_feedthrough)
                    s_lut = nullptr;
            }
            // If LUTs are nullptr, that means we need a feedthrough lut
            if (!s_lut && c4_s) {
                PortRef pr;
                pr.cell = c4;
                pr.port = ctx->idf("S[%d]", z);
                auto s_feed = feed_through_lut(c4_s, {pr});
                s_lut = s_feed;
            }
            if (!di_lut && c4_di) {
                // A constant keeps its LUT: the bit is a LUT INIT, not a route.
                // Position 0's bypass pin carries CYINIT when there is one --
                // a constant too, since PRECYINIT's hard 0/1 legs are only
                // usable while position A's LUTs are free, which the S LUT
                // rules out, so the router brings the constant in on AX.
                if (di_takes_bypass) {
                    // named here, when first used: not a constid, which would renumber every IdString after it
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
                    if (di_on_s_pin && s_lut != nullptr)
                        ++di_shared;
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
    const bool some_di_bypassed = bypassed > 0;
    if (some_di_bypassed)
        log_info("   %d carry DI inputs take the bypass pin instead of a buffer LUT.\n", bypassed);
    if (di_bypass_allowed && di_shared > 0)
        log_info("   %d carry DI inputs pass through the 5LUT on a pin the S LUT already has.\n", di_shared);

    for (auto net : folded_nets)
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
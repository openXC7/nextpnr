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
#include <fstream>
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
    // With carry_co_out the fabric loads of a carry net leave through the CARRY4's CO pin (the position's output
    // mux), as Vivado does, so only two chain loads of the wrong kind break the chain
    if (carry->users.entries() > 2 && !carry_co_out)
        return true;
    CellInfo *muxcy = nullptr, *xorcy = nullptr;
    for (auto &usr : carry->users) {
        // the carry-in of another chain, through its CYINIT: a fabric load (pack_carries leaves it on CO)
        if (usr.cell->attrs.count(ctx->id("X_CARRY_CYINIT_ROOT")))
            continue;
        // with carry_co_out a carry's load on another stage's DI, S or LI is a fabric load (out by the CO pin)
        const bool chain_port = usr.port == id_CI;
        if (usr.cell->type == id_MUXCY && (chain_port || !carry_co_out)) {
            if (muxcy != nullptr)
                return true;
            else if (!chain_port)
                return true;
            else
                muxcy = usr.cell;
        } else if (usr.cell->type == id_XORCY && (chain_port || !carry_co_out)) {
            if (xorcy != nullptr)
                return true;
            else if (!chain_port)
                return true;
            else
                xorcy = usr.cell;
        } else if (!carry_co_out) {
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
    // -o carry-di-ref=<file>: each carry stage's DI source in a reference (Vivado's site mux ACY0..DCY0),
    // "<carry4>\t<stage>\t<X|O5>" (match.py's .carrydi); pack_carries follows it instead of choosing
    dict<IdString, std::string> di_ref;
    if (ctx->args.options.count("carry-di-ref")) {
        std::ifstream in(ctx->args.options.at("carry-di-ref").as<std::string>());
        if (!in)
            log_error("cannot read carry-di-ref file\n");
        std::string line;
        while (std::getline(in, line)) {
            auto t1 = line.find('\t'), t2 = line.find('\t', t1 + 1);
            if (t1 == std::string::npos || t2 == std::string::npos)
                continue;
            std::string &r = di_ref[ctx->id(line.substr(0, t1))];
            if (r.empty())
                r = "----";
            int stage = std::stoi(line.substr(t1 + 1, t2 - t1 - 1));
            if (stage >= 0 && stage < 4)
                r[stage] = line.substr(t2 + 1) == "O5" ? '5' : 'X';
        }
    }
    std::vector<CellInfo *> carry4s;
    for (auto &cell : ctx->cells) {
        CellInfo *ci = cell.second.get();
        if (ci->type != id_CARRY4)
            continue;
        carry4s.push_back(ci);
    }
    // With a reference placement (-o preplaced), a stage above a CARRY4's highest used output (O[k] or CO[k] read)
    // whose 6LUT the reference gives to another cell is left open (S and DI), as Vivado leaves it: nothing reads the
    // stage, and the constants a netlist ties it to would otherwise want that LUT.  (Elsewhere Vivado ties an unused
    // stage as the netlist does, so it stays tied.)
    const bool open_unused_stages = ctx->args.options.count("preplaced") > 0;
    pool<std::string> lut_bels_taken;
    if (open_unused_stages)
        for (auto &cell : ctx->cells) {
            auto fb = cell.second->attrs.find(id_BEL);
            if (fb != cell.second->attrs.end() && cell.second->type.str(ctx).substr(0, 3) == "LUT")
                lut_bels_taken.insert(fb->second.as_string());
        }
    int stages_opened = 0;
    for (CellInfo *ci : carry4s) {
        int top_used = 3;
        if (open_unused_stages) {
            auto read = [&](IdString port) {
                const NetInfo *n = ci->getPort(port);
                return n != nullptr && n->users.entries() > 0;
            };
            top_used = -1;
            for (int i = 0; i < 4; i++)
                if (read(ctx->idf("O[%d]", i)) || read(ctx->idf("CO[%d]", i)))
                    top_used = i;
        }
        NetInfo *cin = ci->getPort(id_CI);
        // A carry-in on CYINIT enters by the AX pin, from the fabric: the CARRY4 starts a chain of its own even
        // when that net is another carry's CO3 (Vivado routes it out and back in), so it is no chain link
        bool from_cyinit = false;
        if (cin == nullptr || cin->name == ctx->id("$PACKER_GND_NET")) {
            cin = ci->getPort(id_CYINIT);
            from_cyinit = cin != nullptr && cin->driver.cell != nullptr && cin->driver.cell->type == id_CARRY4;
        }
        ci->disconnectPort(id_CI);
        ci->disconnectPort(id_CYINIT);

        for (int i = 0; i < 4; i++) {
            CellInfo *xorcy = create_cell(id_XORCY, ctx->idf("%s$split$xorcy%d", ci->name.c_str(ctx), i));
            CellInfo *muxcy = create_cell(id_MUXCY, ctx->idf("%s$split$muxcy%d", ci->name.c_str(ctx), i));
            // a reference placement of the CARRY4 (-o preplaced, before packing): "<site>.<letter>" of this stage,
            // which tells pack_carries which LUT Vivado put in the stage's S position
            if (ci->attrs.count(id_BEL)) {
                std::string b = ci->attrs.at(id_BEL).as_string();
                auto dot = b.rfind('.');
                if (dot != std::string::npos)
                    muxcy->attrs[ctx->id("X_CARRY_REF")] = b.substr(0, dot) + "." + std::string(1, char('A' + i)) + "6LUT";
            }
            auto fnd_di = di_ref.find(ci->name);
            if (fnd_di != di_ref.end() && fnd_di->second[i] != '-')
                muxcy->attrs[ctx->id("X_CARRY_DI_REF")] = std::string(1, fnd_di->second[i]);
            muxcy->connectPort(id_CI, cin);
            xorcy->connectPort(id_CI, cin);
            if (i == 0 && from_cyinit) {
                muxcy->attrs[ctx->id("X_CARRY_CYINIT_ROOT")] = Property(1);
                xorcy->attrs[ctx->id("X_CARRY_CYINIT_ROOT")] = Property(1);
            }
            auto fref = muxcy->attrs.find(ctx->id("X_CARRY_REF"));
            const bool lut_given_away = fref != muxcy->attrs.end() && lut_bels_taken.count(fref->second.as_string());
            if (i > top_used && lut_given_away) {
                // nothing reads this stage: S and DI stay open (tie_open_carry_inputs leaves them; a constant DI would
                // take the 5LUT beside the reference's cell) and it has no sum, so no XORCY
                ci->disconnectPort(ctx->idf("S[%d]", i));
                ci->disconnectPort(ctx->idf("DI[%d]", i));
                ci->disconnectPort(ctx->idf("O[%d]", i));
                muxcy->attrs[ctx->id("X_CARRY_STAGE_UNUSED")] = Property(1);
                xorcy->disconnectPort(id_CI);
                packed_cells.insert(xorcy->name);
                ++stages_opened;
            }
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
    if (stages_opened > 0)
        log_info("   %d carry stages above their CARRY4's last used output, whose LUT the reference gives to another "
                 "cell, left open.\n",
                 stages_opened);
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
        const bool stage_unused = ci->attrs.count(ctx->id("X_CARRY_STAGE_UNUSED")) > 0;
        const bool is_muxcy = ci->type == id_MUXCY;
        const bool is_xorcy = ci->type == id_XORCY;
        if (is_muxcy) {
            if (!stage_unused) {
                tie_if_open(ci, id_DI);
                tie_if_open(ci, id_S);
            }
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
    {
        auto on = [&](const char *n) {
            return ctx->args.options.count(n) && ctx->args.options.at(n).as<std::string>() != "0" &&
                   ctx->args.options.at(n).as<std::string>() != "off";
        };
        carry_co_out = on("carry-co-out") || (on("preplaced-share") && !ctx->args.options.count("carry-co-out"));
    }
    // -o ff-routethru-ref: the positions where the reference passes the top sum through the DFF (mux input XOR),
    // the carry-out leaving on DMUX: there the chain ends on the CO pin even with its last sum used, as in the
    // reference, instead of a feed-out stage of its own (which would want the slice above)
    pool<std::string> sum_passed_at;
    if (ctx->args.options.count("ff-routethru-ref") && !ctx->cells.empty()) {
        std::ifstream rin(ctx->args.options.at("ff-routethru-ref").as<std::string>());
        const CellInfo *any = ctx->cells.begin()->second.get();
        std::string rl;
        while (std::getline(rin, rl)) {
            auto tab = rl.find('\t');
            if (tab == std::string::npos || rl.substr(tab + 1) != "XOR")
                continue;
            sum_passed_at.insert(uarch->bel_name_from_site_form(any, rl.substr(0, tab), false));
        }
    }
    auto sum_passed_here = [&](const CellInfo *last_muxcy) {
        auto f = last_muxcy->attrs.find(ctx->id("X_CARRY_REF"));
        if (f == last_muxcy->attrs.end())
            return false;
        std::string ref = f->second.as_string(); // "<site>.D6LUT"
        if (ref.size() < 5 || ref.compare(ref.size() - 4, 4, "6LUT") != 0)
            return false;
        return sum_passed_at.count(ref.substr(0, ref.size() - 4) + "FF") > 0;
    };
    int co_exposed = 0;
    pool<IdString> exposed_nets;
    split_carry4s();
    tie_open_carry_inputs();
    std::vector<CellInfo *> root_muxcys;
    // Find MUXCYs
    for (auto &cell : ctx->cells) {
        CellInfo *ci = cell.second.get();
        if (ci->type != id_MUXCY)
            continue;
        NetInfo *ci_net = ci->getPort(id_CI);
        if (!ci_net || !ci_net->driver.cell || ci_net->driver.cell->type != id_MUXCY || has_illegal_fanout(ci_net) ||
            ci->attrs.count(ctx->id("X_CARRY_CYINIT_ROOT"))) {
            root_muxcys.push_back(ci);
        }
    }

    // Create chains from root MUXCYs
    pool<IdString> processed_muxcys, xorcys_taken;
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
                // The XORCY split from the same CARRY4 first: carries that share their S nets and a constant
                // carry-in (a comparator built twice, say) have XORCYs that match by S and CI alike, and taking
                // another chain's left this chain's own sum unmatched, blasted into a LUT outside the chain.
                const std::string mname = muxcy->name.str(ctx);
                const auto split_at = mname.rfind("$split$muxcy");
                IdString own_xor = split_at == std::string::npos
                                           ? IdString()
                                           : ctx->id(mname.substr(0, split_at) + "$split$xorcy" +
                                                     mname.substr(split_at + std::string("$split$muxcy").size()));
                CellInfo *match = nullptr;
                for (auto &user : mux_s->users) {
                    if (user.cell->type != id_XORCY || user.port != id_LI || user.cell->getPort(id_CI) != mux_ci ||
                        xorcys_taken.count(user.cell->name))
                        continue;
                    if (user.cell->name == own_xor) {
                        match = user.cell;
                        break;
                    }
                    if (match == nullptr)
                        match = user.cell;
                }
                if (match != nullptr) {
                    group.xorcys.back() = match;
                    xorcys_taken.insert(match->name);
                    ++xorcy_count;
                }
            }

            mux_ci = muxcy->getPort(id_O);
            if (mux_ci == nullptr)
                break;
            if (has_illegal_fanout(mux_ci))
                break;
            muxcy = nullptr;
            for (auto &user : mux_ci->users) {
                if (user.cell->type == id_MUXCY && user.port == id_CI &&
                    !user.cell->attrs.count(ctx->id("X_CARRY_CYINIT_ROOT"))) { // the chain, not a fabric load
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
            } else if (mux_ci->users.entries() > 0 && carry_co_out &&
                       (group.xorcys.back() == nullptr || group.xorcys.back()->getPort(id_O) == nullptr ||
                        group.xorcys.back()->getPort(id_O)->users.empty() ||
                        (int(group.muxcys.size()) % 4 == 0 && sum_passed_here(group.muxcys.back()))) &&
                       (int(group.muxcys.size()) % 4 == 0 ||
                        [&]() {
                            // a loop, not std::any_of: indexed_store's iterator has no iterator_category, which
                            // GCC 13's std::any_of needs
                            for (auto &usr : mux_ci->users)
                                if (!((usr.cell->type == id_MUXCY || usr.cell->type == id_XORCY) && usr.port == id_CI) ||
                                    usr.cell->attrs.count(ctx->id("X_CARRY_CYINIT_ROOT")))
                                    return true;
                            return false;
                        }())) {
                // the chain's carry-out leaves through the last position's CO pin: its output mux is free, the
                // position's sum is unused (otherwise both would need it, and the feed-out stage stays)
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
    int moved = 0, duplicated = 0, bypassed = 0, di_ref_followed = 0;
    // A DI input's mux has two legs: the position's O5, or the AX/BX/CX/DX
    // bypass pin straight from the fabric.  A net that is not a LUT output
    // fitting beside the S LUT used to get a buffer LUT in the 5LUT (9,000
    // of them on a 4-lane miner, each spending the position's 5LUT and a
    // LUT input); Vivado routes it to the bypass pin.  The bypass pin is
    // shared with the flip-flop's own bypass and the F7/F8 select, which
    // the legality model already arbitrates through x_sigs, so the choice is
    // recorded on the CARRY4 for the tag builder.  -o carry-di-bypass=off
    // restores the buffers.
    const bool di_bypass_allowed = !(ctx->args.options.count("carry-di-bypass") &&
                                     ctx->args.options.at("carry-di-bypass").as<std::string>() == "off");
    const IdString gnd_net = ctx->id("$PACKER_GND_NET"), vcc_net = ctx->id("$PACKER_VCC_NET");
    // Vivado leaves the bypass pin to the position's flip-flop when the DI
    // net is already on a pin of the S LUT (or is the S net itself): the 5LUT
    // then passes it, or repeats the S function, at no cost in pins.  A
    // placement taken from Vivado needs the same choice, or every such slice
    // with a flip-flop fed from AX..DX is illegal.
    auto opt_on = [&](const char *name) {
        return ctx->args.options.count(name) && ctx->args.options.at(name).as<std::string>() != "0" &&
               ctx->args.options.at(name).as<std::string>() != "off";
    };
    const bool di_share = opt_on("carry-di-share") || opt_on("preplaced-share");
    // -o carry-s-keep (on with preplaced-share): a LUT driving S keeps its place in the carry position even with
    // six inputs, the DI then taking the bypass pin (a constant too), as Vivado packs it; without it such an S
    // LUT is replaced by a feed-through whenever the DI needs the 5LUT.
    const bool s_keep = opt_on("carry-s-keep") ||
                        (opt_on("preplaced-share") && !ctx->args.options.count("carry-s-keep"));
    int s_kept = 0;
    const bool cyinit_const = opt_on("carry-cyinit-const") ||
                              (opt_on("preplaced-share") && !ctx->args.options.count("carry-cyinit-const"));
    int cyinit_consts = 0, ref_elsewhere = 0, di_ref_here = 0;
    int di_shared = 0, di_repeated = 0;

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
                // -o carry-cyinit-const (on with preplaced-share): a constant carry-in is PRECYINIT's own 0 or 1
                // (FASM PRECYINIT.C0/C1), not a route to the AX pin, which stays free for the position's FF
                NetInfo *cyi = c4->getPort(id_CYINIT);
                const bool cyinit_is_constant = cyi != nullptr && (cyi->name == gnd_net || cyi->name == vcc_net);
                if (cyinit_const && cyinit_is_constant) {
                    c4->params[ctx->id("CYINIT_CONST")] = Property(cyi->name == vcc_net ? 1 : 0, 1);
                    c4->disconnectPort(id_CYINIT);
                    ++cyinit_consts;
                }
            } else if (z == 0 && i > 0) {
                muxcy->movePortTo(id_CI, c4, id_CI);
            } else {
                NetInfo *muxcy_ci = muxcy->getPort(id_CI);
                if (muxcy_ci && !exposed_nets.count(muxcy_ci->name))
                    folded_nets.insert(muxcy_ci->name);
                muxcy->disconnectPort(id_CI);
            }
            NetInfo *muxcy_o_net = muxcy->getPort(id_O);
            bool o_has_fabric_load = false;
            if (carry_co_out && muxcy_o_net != nullptr)
                for (auto &usr : muxcy_o_net->users)
                    o_has_fabric_load |= !((usr.cell->type == id_MUXCY || usr.cell->type == id_XORCY) && usr.port == id_CI);
            if (z == 3) {
                muxcy->movePortTo(id_O, c4, ctx->id("CO[3]"));
            } else if (o_has_fabric_load) {
                exposed_nets.insert(muxcy_o_net->name);
                muxcy->movePortTo(id_O, c4, ctx->idf("CO[%d]", z));
                ++co_exposed;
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
            // All six LUT inputs count.  Counting I0..I4 only let a six-input
            // S LUT read as five, so a five-input DI LUT sharing those five
            // was packed beside it; but a LUT using A6 leaves no 5LUT in its
            // position (the 5LUT needs A6 held high), so the cluster was
            // illegal in every slice and the placer gave up (YosysHQ #1816).
            pool<IdString> unique_lut_inputs;
            // The input nets in pin order, duplicates kept: the slice model
            // counts pins, and a net on two pins of one LUT is two pins.
            std::vector<NetInfo *> s_nets, s_dup_nets, di_nets;
            int s_inputs = 0, di_inputs = 0;
            // Check that S and DI are validy and unqiuely driven by LUTs
            CellInfo *s_lut = nullptr, *di_lut = nullptr;
            // A LUT that drives S and other loads is moved into the carry site when it
            // is free, or duplicated there when it is already clustered (see below)
            CellInfo *s_dup_source = nullptr;
            pool<IdString> s_dup_inputs;
            if (c4_s) {
                // a LUT6 too under carry-s-keep: it fills the position's pins, so the DI goes to the bypass pin
                const bool s_driven_by_lut =
                        c4_s->driver.cell != nullptr &&
                        (lut_types.count(c4_s->driver.cell->type) || (s_keep && c4_s->driver.cell->type == id_LUT6));
                const bool s_is_only_load = c4_s->users.entries() == 1;
                // A reference placement that put the single-load S LUT somewhere other than this stage's 6LUT
                // (Vivado then feeds S through the stage's LUT): the LUT stays where it was put, and the stage gets
                // a feed-through, as Vivado's route-through.
                bool s_ref_elsewhere = false;
                if (s_driven_by_lut && s_is_only_load) {
                    auto fh = muxcy->attrs.find(ctx->id("X_CARRY_REF"));
                    auto fl = c4_s->driver.cell->attrs.find(id_BEL);
                    s_ref_elsewhere = fh != muxcy->attrs.end() && fl != c4_s->driver.cell->attrs.end() &&
                                      fl->second.as_string() != fh->second.as_string();
                    if (s_ref_elsewhere)
                        ++ref_elsewhere;
                }
                // A reference placement that put an S LUT with other loads in this stage's 6LUT (Vivado's O6 feeds
                // S and leaves by the position's output pin for the rest): it comes into the carry as it is there.
                bool s_ref_here = false;
                if (s_driven_by_lut && !s_is_only_load) {
                    const CellInfo *drv = c4_s->driver.cell;
                    auto fh = muxcy->attrs.find(ctx->id("X_CARRY_REF"));
                    auto fl = drv->attrs.find(id_BEL);
                    s_ref_here = fh != muxcy->attrs.end() && fl != drv->attrs.end() &&
                                 fl->second.as_string() == fh->second.as_string() && drv->cluster == ClusterId() &&
                                 !drv->constr_abs_z;
                }
                if (s_driven_by_lut && (s_is_only_load || s_ref_here) && !s_ref_elsewhere) {
                    s_lut = c4_s->driver.cell;
                    for (int j = 0; j < 6; j++) {
                        NetInfo *ix = s_lut->getPort(ctx->idf("I%d", j));
                        if (ix) {
                            unique_lut_inputs.insert(ix->name);
                            s_nets.push_back(ix);
                            s_inputs++;
                        }
                    }
                } else if (s_driven_by_lut) {
                    s_dup_source = c4_s->driver.cell;
                    for (int j = 0; j < 6; j++) {
                        NetInfo *ix = s_dup_source->getPort(ctx->idf("I%d", j));
                        if (ix) {
                            s_dup_inputs.insert(ix->name);
                            s_dup_nets.push_back(ix);
                        }
                    }
                }
            }
            CellInfo *di_lut_found = nullptr;
            // the reference's DI source for this stage (-o carry-di-ref): 'X' the bypass pin, so no LUT of the DI
            // comes into the stage's 5LUT
            auto fnd_stage_di_ref = muxcy->attrs.find(ctx->id("X_CARRY_DI_REF"));
            const char stage_di_ref =
                    fnd_stage_di_ref == muxcy->attrs.end() ? 0 : fnd_stage_di_ref->second.as_string()[0];
            if (c4_di && stage_di_ref != 'X') {
                if (c4_di->users.entries() == 1 && c4_di->driver.cell != nullptr &&
                    lut_types.count(c4_di->driver.cell->type)) {
                    di_lut = c4_di->driver.cell;
                    di_lut_found = di_lut;
                    for (int j = 0; j < 6; j++) {
                        NetInfo *ix = di_lut->getPort(ctx->idf("I%d", j));
                        if (ix) {
                            unique_lut_inputs.insert(ix->name);
                            di_nets.push_back(ix);
                            di_inputs++;
                        }
                    }
                }
            }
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
                const int shared_input_count = int(shared_inputs.size()) + (di_lut ? 0 : 1);
                bool duplicate_fits = shared_input_count <= 5;
                // with s_keep the DI can leave the 5LUT for the bypass pin, and the S LUT may use all six pins
                NetInfo *cyinit_here = (z == 0) ? c4->getPort(id_CYINIT) : nullptr;
                const bool di_may_bypass = c4_di == nullptr ||
                                           (di_bypass_allowed && (cyinit_here == nullptr || cyinit_here == c4_di));
                if (!duplicate_fits && s_keep && di_may_bypass && int(s_dup_inputs.size()) <= 6) {
                    // the DI (its LUT, if any, stays where it is) takes the bypass pin
                    duplicate_fits = true;
                    if (di_lut != nullptr) {
                        di_lut = nullptr;
                        unique_lut_inputs.clear();
                        di_nets.clear();
                        di_inputs = 0;
                    }
                    ++s_kept;
                }
                bool source_is_free = s_dup_source->cluster == ClusterId();
                // the reference put the S LUT in another carry's position: leave it free for that one
                auto ref_of = [&](const CellInfo *c, IdString a) {
                    auto f = c->attrs.find(a);
                    return f == c->attrs.end() ? std::string() : f->second.as_string();
                };
                const std::string here = ref_of(muxcy, ctx->id("X_CARRY_REF"));
                const std::string lut_ref = ref_of(s_dup_source, id_BEL);
                const bool ref_puts_lut_elsewhere = !here.empty() && !lut_ref.empty() && lut_ref != here;
                if (source_is_free && ref_puts_lut_elsewhere) {
                    source_is_free = false;
                    ++ref_elsewhere;
                }
                if (duplicate_fits && source_is_free) {
                    s_lut = s_dup_source;
                    s_inputs = int(s_dup_inputs.size());
                    s_nets = s_dup_nets;
                    unique_lut_inputs = shared_inputs;
                    ++moved;
                } else if (duplicate_fits && !ref_puts_lut_elsewhere) {
                    // A reference placement with the S LUT elsewhere fed S through this stage's LUT as a
                    // route-through: no copy then, the feed-through below (a one-input LUT) leaves the 5LUT free,
                    // which the reference may use (a flip-flop's D passed through it, say).
                    // Named after the carry and the S input it feeds (at most one
                    // duplicate each), not a counter over the design: a block
                    // instantiated many times from one mapped netlist then gets the
                    // same names in every instance, which placing it by template
                    // relies on.
                    CellInfo *dup = ctx->createCell(ctx->idf("%s$S%d_DUP", c4->name.c_str(ctx), z), s_dup_source->type);
                    NetInfo *dup_out = ctx->createNet(ctx->idf("%s$S%d_DUP_O", c4->name.c_str(ctx), z));
                    for (int j = 0; j < 6; j++) { // all six: with carry-s-keep the copy may use I5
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
                    s_nets = s_dup_nets;
                    unique_lut_inputs = shared_inputs;
                    ++duplicated;
                }
            }
            int lut_inp_count = int(unique_lut_inputs.size());
            if (!s_lut)
                ++lut_inp_count; // for feedthrough
            // a constant's feed-through is a LUT with no pins (INIT 00 or 11): no input to count
            const bool di_is_constant = c4_di != nullptr && (c4_di->name == ctx->id("$PACKER_GND_NET") ||
                                                             c4_di->name == ctx->id("$PACKER_VCC_NET"));
            if (!di_lut && stage_di_ref != 'X' && !di_is_constant)
                ++lut_inp_count; // for feedthrough
            NetInfo *cyinit_z = (z == 0) ? c4->getPort(id_CYINIT) : nullptr;
            const bool di_can_bypass =
                    c4_di == nullptr || (di_bypass_allowed && (cyinit_z == nullptr || cyinit_z == c4_di));
            if (lut_inp_count > 5 && s_keep && s_lut != nullptr && s_inputs <= 6 && di_can_bypass) {
                // keep the S LUT; the DI takes the bypass pin
                di_lut = nullptr;
                ++s_kept;
            } else if (lut_inp_count > 5) {
                // Must use feedthrough for at least one LUT
                di_lut = nullptr;
                if (s_inputs > 4)
                    s_lut = nullptr;
            }
            // What ends up in the position has to pass the slice model
            // (xc7_logic_tile_valid), which counts pins: a 6LUT and a 5LUT
            // share A1..A5, so their pins beyond five must carry the same
            // nets, pair by pair, and a six-input 6LUT leaves no 5LUT at all
            // (it uses A6).  An S feed-through is a one-input LUT whose pin
            // carries the S net, and counts like any other.
            auto pins_fit = [](const std::vector<NetInfo *> &a, const std::vector<NetInfo *> &b) {
                // distinct nets over both LUTs (pairs of equal nets over-count a net on two pins)
                std::vector<NetInfo *> u;
                for (const auto *v : {&a, &b})
                    for (NetInfo *x : *v)
                        if (std::find(u.begin(), u.end(), x) == u.end())
                            u.push_back(x);
                return u.size() <= 5;
            };
            if (di_lut != nullptr) {
                std::vector<NetInfo *> s_side;
                if (s_lut != nullptr)
                    s_side = s_nets;
                else if (c4_s != nullptr)
                    s_side.push_back(c4_s);
                const bool six_input_s = s_lut != nullptr && s_inputs >= 6;
                if (six_input_s || !pins_fit(s_side, di_nets))
                    di_lut = nullptr; // DI takes the bypass pin or a feed-through of its own
            }
            if (ctx->verbose)
                log_info("    carry %s position %d: S %s (%d inputs), DI %s (%d inputs), %d unique; S %s, DI %s\n",
                         ctx->nameOf(c4), z, c4_s ? ctx->nameOf(c4_s) : "-", s_inputs, c4_di ? ctx->nameOf(c4_di) : "-",
                         di_inputs, lut_inp_count, s_lut ? "LUT kept" : (c4_s ? "feed-through" : "unused"),
                         di_lut ? "LUT kept" : (c4_di ? "bypass or feed-through" : "unused"));
            // A reference placement with the DI LUT in this position's 5LUT feeds DI from O5 (the DI mux), not
            // through the bypass pin: keep the LUT here when its pins fit beside the S side, or its output would
            // have to leave the slice through the output mux and come back on the X pin.
            if (di_lut == nullptr && di_lut_found != nullptr && di_lut_found->cluster == ClusterId()) {
                auto fh = muxcy->attrs.find(ctx->id("X_CARRY_REF"));
                auto fl = di_lut_found->attrs.find(id_BEL);
                if (fh != muxcy->attrs.end() && fl != di_lut_found->attrs.end()) {
                    std::string here5 = fh->second.as_string();
                    if (here5.size() > 4 && here5.compare(here5.size() - 4, 4, "6LUT") == 0) {
                        here5[here5.size() - 4] = '5';
                        std::vector<NetInfo *> s_side, di_side;
                        if (s_lut != nullptr)
                            s_side = s_nets;
                        else if (c4_s != nullptr)
                            s_side.push_back(c4_s);
                        for (int j = 0; j < 6; j++)
                            if (NetInfo *ix = di_lut_found->getPort(ctx->idf("I%d", j)))
                                di_side.push_back(ix);
                        const bool s_uses_a6 = s_lut != nullptr && s_inputs >= 6;
                        if (fl->second.as_string() == here5 && !s_uses_a6 && pins_fit(s_side, di_side)) {
                            di_lut = di_lut_found;
                            ++di_ref_here;
                        }
                    }
                }
            }
            const bool s_lut_is_real = s_lut != nullptr;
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
                const bool di_is_constant = c4_di->name == gnd_net || c4_di->name == vcc_net;
                NetInfo *cyinit = (z == 0) ? c4->getPort(id_CYINIT) : nullptr;
                const bool bypass_pin_is_cyinit = cyinit != nullptr && cyinit != c4_di;
                bool di_on_s_pin = false;
                if (s_lut_is_real && s_inputs <= 5)
                    for (NetInfo *sn : s_nets)
                        di_on_s_pin |= (sn == c4_di);
                const bool di_is_s = c4_di == c4_s;
                // the reference's own choice, when there is one: 'X' the bypass pin, '5' the 5LUT
                auto fnd_di_ref = muxcy->attrs.find(ctx->id("X_CARRY_DI_REF"));
                const char di_ref = fnd_di_ref == muxcy->attrs.end() ? 0 : fnd_di_ref->second.as_string()[0];
                if (di_ref == 'X' && !bypass_pin_is_cyinit) {
                    int mask = int_or_default(c4->params, ctx->id("DI_BYPASS"), 0) | (1 << z);
                    c4->params[ctx->id("DI_BYPASS")] = Property(mask, 4);
                    ++bypassed;
                    ++di_ref_followed;
                } else if (di_share && !di_is_constant && di_is_s && s_lut_is_real && s_inputs <= 5) {
                    // The 5LUT repeats the S function on the same pins
                    CellInfo *dup = ctx->createCell(ctx->idf("%s$DI%d_DUP", c4->name.c_str(ctx), z), s_lut->type);
                    NetInfo *dup_out = ctx->createNet(ctx->idf("%s$DI%d_DUP_O", c4->name.c_str(ctx), z));
                    for (int j = 0; j < 5; j++) {
                        IdString ip = ctx->idf("I%d", j);
                        if (!s_lut->ports.count(ip))
                            continue;
                        dup->addInput(ip);
                        dup->connectPort(ip, s_lut->getPort(ip));
                    }
                    dup->addOutput(id_O);
                    dup->connectPort(id_O, dup_out);
                    dup->params = s_lut->params;
                    c4->disconnectPort(ctx->idf("DI[%d]", z));
                    c4->connectPort(ctx->idf("DI[%d]", z), dup_out);
                    di_lut = dup;
                    ++di_repeated;
                } else if (di_share && !di_is_constant && (di_on_s_pin || (di_is_s && !s_lut_is_real))) {
                    PortRef pr;
                    pr.cell = c4;
                    pr.port = ctx->idf("DI[%d]", z);
                    di_lut = feed_through_lut(c4_di, {pr});
                    ++di_shared;
                } else if (di_bypass_allowed && !bypass_pin_is_cyinit && di_ref != '5' &&
                           (!di_is_constant || (s_keep && s_lut_is_real && s_inputs >= 6))) {
                    // (the reference feeds the DI through the stage's 5LUT ('5'): the feed-through below, as it has)
                    int mask = int_or_default(c4->params, ctx->id("DI_BYPASS"), 0) | (1 << z);
                    c4->params[ctx->id("DI_BYPASS")] = Property(mask, 4);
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
    if (ref_elsewhere)
        log_info("   %d S LUTs left where the reference placement puts them (the carry stage takes a feed-through).\n", ref_elsewhere);
    if (cyinit_consts)
        log_info("   carry-cyinit-const: %d chains start from PRECYINIT's constant.\n", cyinit_consts);
    if (di_ref_here)
        log_info("   %d carry DI LUTs kept in the 5LUT where the reference placement has them.\n", di_ref_here);
    if (s_kept)
        log_info("   carry-s-keep: %d S LUTs kept in their position with the DI on the bypass pin.\n", s_kept);
    if (di_shared + di_repeated > 0)
        log_info("   %d carry DI inputs pass through the 5LUT on a pin the S LUT already has, %d repeat the S LUT.\n",
                 di_shared, di_repeated);
    if (bypassed > 0)
        log_info("   %d carry DI inputs take the bypass pin instead of a buffer LUT.\n", bypassed);
    if (di_ref_followed > 0)
        log_info("   carry-di-ref: %d carry DI inputs on the bypass pin as the reference has them.\n", di_ref_followed);

    if (co_exposed)
        log_info("   carry-co-out: %d carry outputs leave through a CO pin.\n", co_exposed);
    for (auto net : folded_nets)
        if (!exposed_nets.count(net))
            ctx->nets.erase(net);

    // XORCYs and MUXCYs not part of any chain (and therefore not packed into a CARRY4) must now be blasted
    // to boring soft logic (LUT2 or LUT3 - these will become SLICE_LUTXs later in the flow.)
    // A leftover MUXCY or XORCY whose output nothing reads (a sum a comparator ignores) is dead logic: removed,
    // not blasted into a LUT that the placer then has to put somewhere
    int dead_carry_cells = 0;
    {
        std::vector<IdString> dead;
        for (auto &cell : ctx->cells) {
            CellInfo *ci = cell.second.get();
            if (ci->type != id_MUXCY && ci->type != id_XORCY)
                continue;
            NetInfo *o = ci->getPort(id_O);
            if (o == nullptr || o->users.empty())
                dead.push_back(cell.first);
        }
        for (IdString n : dead) {
            CellInfo *ci = ctx->cells.at(n).get();
            std::vector<IdString> ports;
            for (auto &p : ci->ports)
                ports.push_back(p.first);
            for (IdString p : ports)
                ci->disconnectPort(p);
            ctx->cells.erase(n);
            ++dead_carry_cells;
        }
    }
    if (dead_carry_cells)
        log_info("   Removed %d unread non-chain MUXCYs/XORCYs\n", dead_carry_cells);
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
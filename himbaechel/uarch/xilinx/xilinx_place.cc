/*
 *  nextpnr -- Next Generation Place and Route
 *
 *  Copyright (C) 2019-2023  gatecat <gatecat@ds0.me>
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

#include <cctype>
#include <set>
#include <fstream>
#include <boost/algorithm/string.hpp>
#include <regex>

#include "extra_data.h"
#include "himbaechel_api.h"
#include "log.h"
#include "nextpnr.h"
#include "util.h"

#include "xilinx.h"

#define HIMBAECHEL_CONSTIDS "uarch/xilinx/constids.inc"
#include "himbaechel_constids.h"

NEXTPNR_NAMESPACE_BEGIN

extern const char *placer_invalid_reason; // common/place/placer_heap.cc: why a placement was refused


// #define DEBUG_VALIDITY
#ifdef DEBUG_VALIDITY
#define DBG() log_info("invalid: %s %d\n", __FILE__, __LINE__)
#else // the failing rule is recorded by line in last_invalid_line instead
#define DBG()
#endif

bool XilinxImpl::xc7_logic_tile_valid(IdString tile_type, const LogicTileStatus &lts) const
{
    bool is_slicem = (tile_type == id_CLBLM_L) || (tile_type == id_CLBLM_R);
    bool tile_is_memory = false;
    if (lts.cells[(3 << 4) | BEL_6LUT] != nullptr && get_tags(lts.cells[(3 << 4) | BEL_6LUT])->lut.is_memory)
        tile_is_memory = true;
    bool small_memory = false;
    if (lts.cells[(3 << 4) | BEL_5LUT] != nullptr && get_tags(lts.cells[(3 << 4) | BEL_5LUT])->lut.is_memory)
        small_memory = true;
    NetInfo *wclk = nullptr;
    // polarity of the write clock: the half-slice clock inverter is shared with the flipflops
    bool wclk_inv = false;

    // SLICEM-only guard, run UNCONDITIONALLY (not behind the per-eight dirty
    // cache in the loop below).  A distributed-RAM / SRL LUT (is_memory /
    // is_srl) is legal only in a SLICEM.  The dirty-gated loop leaves this
    // unchecked whenever a tile is validated while clean, so the placer /
    // legaliser can strand a memory/SRL LUT in a SLICEL -- surfacing much
    // later as an unroutable "Pin 'DI1'/'WE' of bel ... has no associated
    // wire".  A cheap O(16) scan here closes that hole for both the 6LUT
    // and 5LUT bels.  (Port of nextpnr-xilinx arch_place.cc.)
    //  Whether a position is in a SLICEM is a question about its slice, not its tile: a CLBLM tile has one SLICEM, its
    // first slice (eighths 0-3), and one SLICEL, its second (eighths 4-7).  Asked of the tile, the guard let an SRL or
    // a LUT-RAM onto a 5LUT of a CLBLM's SLICEL (the 6LUT has its own "upper half" rule below; the 5LUT had none), and
    // the router then found no wire for its CLK pin.
    for (int i = 0; i < 8; i++) {
        const bool in_slicem = is_slicem && i < 4;
        if (in_slicem)
            continue;
        auto l6 = get_tags(lts.cells[(i << 4) | BEL_6LUT]);
        auto l5 = get_tags(lts.cells[(i << 4) | BEL_5LUT]);
        bool l6_needs_slicem = l6 != nullptr && (l6->lut.is_memory || l6->lut.is_srl);
        bool l5_needs_slicem = l5 != nullptr && (l5->lut.is_memory || l5->lut.is_srl);
        if (l6_needs_slicem || l5_needs_slicem)
            return (last_invalid_line = __LINE__, last_invalid_reason = "memory/SRL LUT in a SLICEL", false);
    }
    // An SRL's pins are named for the LUT it was packed for: one the reference puts in a 5LUT gives Q on O5 and takes
    // D on DI1 with no A6 (pack_dram), one for a 6LUT gives Q on O6.  Neither may move to the other size: a 6LUT has
    // no O5 pin for it ("No wire found for port O5"), a 5LUT no O6.  Run unconditionally, as the SLICEM guard is.
    for (int i = 0; i < 8; i++) {
        const CellInfo *c6 = lts.cells[(i << 4) | BEL_6LUT];
        const CellInfo *c5 = lts.cells[(i << 4) | BEL_5LUT];
        auto t6 = get_tags(c6);
        auto t5 = get_tags(c5);
        if (t6 != nullptr && t6->lut.is_srl && c6->getPort(id_O5) != nullptr && c6->getPort(id_O6) == nullptr)
            return (last_invalid_line = __LINE__, last_invalid_reason = "5LUT-shaped SRL on a 6LUT", false);
        if (t5 != nullptr && t5->lut.is_srl && c5->getPort(id_O6) != nullptr)
            return (last_invalid_line = __LINE__, last_invalid_reason = "6LUT-shaped SRL on a 5LUT", false);
    }
    // A 5LUT bel has neither an A6 input nor a second output; a cell there
    // must not use either.  Enforce UNCONDITIONALLY -- the dirty-gated loop
    // below caches past this, letting the legaliser strand a 6-input LUT on
    // a 5LUT ("No wire found for port A6/O6").  Memory/SRL LUTs are exempt:
    // they legitimately draw many ports (address + DI + WE) and the SLICEM
    // guard above already constrains them.  Reject only what the 5LUT bel
    // PHYSICALLY cannot provide: a 6th input or a second output.  A single-
    // output cell whose port happens to be NAMED O6 is NOT invalid here:
    // that is the documented pre-fixup state of every carry DI feed-through
    // (pack_carry constrains them to the 5LUT bel with the output still
    // called O6, and fixup_placement() renames it to O5 after placement).
    //  (Port of nextpnr-xilinx arch_place.cc.)
    for (int i = 0; i < 8; i++) {
        CellInfo *l5c = lts.cells[(i << 4) | BEL_5LUT];
        if (l5c == nullptr)
            continue;
        auto l5 = get_tags(l5c);
        if (l5 == nullptr)
            continue;
        bool is_memory_or_srl = l5->lut.is_memory || l5->lut.is_srl;
        if (is_memory_or_srl)
            continue;
        bool needs_a6_or_second_output =
                l5->lut.input_count > 5 || l5->lut.output_count == 2 || l5c->getPort(id_A6) != nullptr;
        if (needs_a6_or_second_output)
            return (last_invalid_line = __LINE__, last_invalid_reason = "cell on 5LUT needs A6 or two outputs", false);
    }
    // Per-position site-exit (OUTMUX) budget, run UNCONDITIONALLY.  Each
    // letter position has exactly ONE selectable output pin ([A-D]MUX: O5,
    // XOR = carry O, CY = carry CO, A5Q, ...) besides the dedicated O6 pin
    // and the FF's Q.  The packer/legaliser could co-locate a 5LUT with
    // fabric consumers, a carry whose O feeds an off-position FF (or
    // fabric), and more -- each needing that one pin.  The router then
    // inherits an unroutable site: "Failed to route arc ... CARRY4_O3 to
    // AFFMUX_OUT".  Reject any position with more than one OUTMUX claimant
    // so the legaliser keeps searching instead.
    //  (Port of nextpnr-xilinx arch_place.cc.)
    for (int h = 0; h < 2; h++) {
        CellInfo *cy = lts.cells[(h << 6) | BEL_CARRY4];
        auto cy_tags = get_tags(cy);
        for (int k = 0; k < 4; k++) {
            int eighth = h * 4 + k;
            CellInfo *l6c = lts.cells[(eighth << 4) | BEL_6LUT];
            CellInfo *l5c = lts.cells[(eighth << 4) | BEL_5LUT];
            CellInfo *ff1c = lts.cells[(eighth << 4) | BEL_FF];
            CellInfo *ff2c = lts.cells[(eighth << 4) | BEL_FF2];
            auto l5_tags = get_tags(l5c);
            auto ff1_tags = get_tags(ff1c), ff2_tags = get_tags(ff2c);
            // in-position sinks that do NOT need the OUTMUX
            auto is_local_sink = [&](const PortRef &usr, NetInfo *net) {
                bool feeds_main_ff = ff1c != nullptr && usr.cell == ff1c && ff1_tags->ff.d == net; // via xFFMUX
                bool feeds_5ff = ff2c != nullptr && usr.cell == ff2c && ff2_tags->ff.d == net;     // via xFF5MUX
                bool feeds_carry = cy != nullptr && usr.cell == cy;                                 // S/DI/CIN
                bool feeds_lut_in_position = (l6c != nullptr && usr.cell == l6c) ||
                                             (l5c != nullptr && usr.cell == l5c); // routethru cases
                return feeds_main_ff || feeds_5ff || feeds_carry || feeds_lut_in_position;
            };
            auto has_external_user = [&](NetInfo *net) {
                if (net == nullptr)
                    return false;
                for (auto &usr : net->users)
                    if (!is_local_sink(usr, net))
                        return true;
                return false;
            };
            int claims = 0;
            // O5 of a used 5LUT (O6 has its own pin; DI feed-throughs and
            // in-position FF feeds are local)
            bool is_plain_5lut = l5c != nullptr && l5_tags != nullptr && !l5_tags->lut.only_drives_carry &&
                                 !l5_tags->lut.is_memory && !l5_tags->lut.is_srl;
            bool o5_leaves_position = is_plain_5lut && has_external_user(l5_tags->lut.output_sigs[0]);
            if (o5_leaves_position)
                claims++;
            bool has_carry = cy != nullptr && cy_tags != nullptr;
            if (has_carry) {
                // carry sum O_k beyond the in-position FF
                if (has_external_user(cy_tags->carry.out_sigs[k]))
                    claims++;
                // carry CO_k beyond the chain continuation
                NetInfo *co = cy_tags->carry.cout_sigs[k];
                if (co != nullptr) { // an unused CO claims nothing
                    for (auto &usr : co->users) {
                        // the chain continuation (k==3) uses the dedicated COUT
                        const bool is_chain_continuation =
                                usr.cell != nullptr && usr.cell->type == id_CARRY4 && usr.port == id_CIN;
                        if (is_chain_continuation)
                            continue;
                        if (is_local_sink(usr, co))
                            continue;
                        claims++;
                        break;
                    }
                }
            }
            // a wide mux's output leaves the slice by an output mux as well: F7AMUX's by AMUX (position A), F8MUX's
            // by BMUX, F7BMUX's by CMUX (and the same in the second slice).  Uncounted, a 5LUT's O5 could be given
            // the same position (a 5LUT feeding an F7 select must leave by its OUTMUX and come back on CX): found
            // as "Failed to route arc ... C5LUT_O5 to ... CX" once slice logic was clustered.
            {
                CellInfo *wide = nullptr;
                if (k == 0 || k == 2)
                    wide = lts.cells[(eighth << 4) | BEL_F7MUX];
                else if (k == 1)
                    wide = lts.cells[((eighth - 1) << 4) | BEL_F8MUX];
                auto wide_tags = get_tags(wide);
                if (wide_tags != nullptr && has_external_user(wide_tags->mux.out))
                    claims++;
            }
            // 5FF Q has no dedicated pin: fabric consumers go through OUTMUX
            if (ff2c != nullptr) {
                NetInfo *q2 = ff2c->getPort(id_Q);
                bool ff5_q_is_used = q2 != nullptr && !q2->users.empty();
                if (ff5_q_is_used)
                    claims++;
            }
            bool outmux_oversubscribed = claims > 1;
            if (outmux_oversubscribed) {
                DBG();
                return (last_invalid_line = __LINE__, last_invalid_reason = "position output mux (OUTMUX) claimed twice", false);
            }
        }
    }

    // Check eight-tiles (mostly LUT-related validity)
    for (int i = 0; i < 8; i++) {
        if (lts.eights[i].dirty) {
            lts.eights[i].dirty = false;
            lts.eights[i].valid = false;

            auto lut6 = get_tags(lts.cells[(i << 4) | BEL_6LUT]);
            auto lut5 = get_tags(lts.cells[(i << 4) | BEL_5LUT]);

            // Check 6LUT
            if (lut6) {
                if (!is_slicem && (lut6->lut.is_memory || lut6->lut.is_srl)) {
                    DBG();
                    return (last_invalid_line = __LINE__, last_invalid_reason = "memory/SRL 6LUT in a SLICEL", false);
                } // Memory and SRLs only valid in SLICEMs
                if (lut6->lut.is_srl && (i >= 4)) {
                    DBG();
                    return (last_invalid_line = __LINE__, last_invalid_reason = "SRL in upper half", false);
                }
                if (lut6->lut.is_memory || lut6->lut.is_srl) {
                    if (wclk == nullptr) {
                        wclk = lut6->lut.wclk;
                        wclk_inv = lut6->lut.wclk_inv;
                    } else {
                        const bool wclk_differs = lut6->lut.wclk != wclk;
                        const bool wclk_polarity_differs = lut6->lut.wclk_inv != wclk_inv;
                        if (wclk_differs || wclk_polarity_differs) {
                            DBG();
                            return (last_invalid_line = __LINE__, last_invalid_reason = "LUTRAM write clock differs within slice", false);
                        }
                    }
                }
                if (lut5) {
                    // Can't mix memory and non-memory
                    if (lut6->lut.is_memory != lut5->lut.is_memory || lut6->lut.is_srl != lut5->lut.is_srl) {
                        DBG();
                        return (last_invalid_line = __LINE__, last_invalid_reason = "memory and logic LUT share a position", false);
                    }
                    // SRL16E pairs are exempt from the input/output sharing
                    // checks below: their address pins are constant-tied and
                    // shared by construction (Vivado packs two SRL16Es per
                    // slot routinely).  (Port of nextpnr-xilinx.)
                    bool srl_pair = lut6->lut.is_srl && lut5->lut.is_srl;
                    // If all 6 inputs or 2 outputs are used, 5LUT can't also be present
                    bool lut6_uses_whole_lut = lut6->lut.input_count == 6 || lut6->lut.output_count == 2;
                    bool lut6_excludes_lut5 = !srl_pair && lut6_uses_whole_lut;
                    if (lut6_excludes_lut5) {
                        DBG();
                        return (last_invalid_line = __LINE__, last_invalid_reason = "6LUT uses 6 inputs or 2 outputs, 5LUT occupied", false);
                    }
                    // The pair shares A1-A5 (A6 is tied high), so together they may read at most
                    // 5 distinct nets: fixup_placement gives each one a pin.  Counted as distinct
                    // nets, not as matching pin pairs, which a net on two pins of one LUT counts
                    // twice (a 6-net pair then passed here and failed connectPort there).
                    const bool must_share_inputs = !srl_pair && (lut6->lut.input_count + lut5->lut.input_count) > 5;
                    if (must_share_inputs) {
                        std::set<const NetInfo *> nets;
                        for (int j = 0; j < lut6->lut.input_count; j++) {
                            const bool pin_has_net = lut6->lut.input_sigs[j] != nullptr;
                            if (pin_has_net)
                                nets.insert(lut6->lut.input_sigs[j]);
                        }
                        for (int k = 0; k < lut5->lut.input_count; k++) {
                            const bool pin_has_net = lut5->lut.input_sigs[k] != nullptr;
                            if (pin_has_net)
                                nets.insert(lut5->lut.input_sigs[k]);
                        }
                        const bool more_than_five_nets = nets.size() > 5;
                        if (more_than_five_nets) {
                            DBG();
                            return (last_invalid_line = __LINE__, last_invalid_reason = "6LUT+5LUT need more than 5 distinct inputs", false);
                        }
                    }
                }
            }
            if (lut5 != nullptr) {
                if (!is_slicem && (lut5->lut.is_memory || lut5->lut.is_srl)) {
                    DBG();
                    return (last_invalid_line = __LINE__, last_invalid_reason = "memory/SRL 5LUT in a SLICEL", false); // Memory and SRLs only valid in SLICEMs
                }
                if (lut5->lut.is_srl) {
                    if (wclk == nullptr) {
                        wclk = lut5->lut.wclk;
                        wclk_inv = lut5->lut.wclk_inv;
                    } else {
                        const bool wclk_differs = lut5->lut.wclk != wclk;
                        const bool wclk_polarity_differs = lut5->lut.wclk_inv != wclk_inv;
                        if (wclk_differs || wclk_polarity_differs) {
                            DBG();
                            return (last_invalid_line = __LINE__, last_invalid_reason = "SRL write clock differs (5LUT)", false);
                        }
                    }
                }
                // 5LUT can use at most 5 inputs and 1 output
                if (lut5->lut.input_count > 5 || lut5->lut.output_count == 2) {
                    DBG();
                    return (last_invalid_line = __LINE__, last_invalid_reason = "5LUT with more than 5 inputs or 2 outputs", false); // Memory and SRLs only valid in SLICEMs
                }
            }

            // Check (over)usage ofX inputs
            NetInfo *x_net = nullptr;
            if (lut6) {
                x_net = lut6->lut.di2_net;
            }

            CellInfo *mux_cell = nullptr;
            // Eights A, C, E, G: F7MUX uses X input
            if (i == 0 || i == 2 || i == 4 || i == 6)
                mux_cell = lts.cells[i << 4 | BEL_F7MUX];
            // Eights B, F: F8MUX uses X input
            if (i == 1 || i == 5)
                mux_cell = lts.cells[(i - 1) << 4 | BEL_F8MUX];
            auto mux = get_tags(mux_cell);
            if (mux) {
                if (!x_net)
                    x_net = mux->mux.sel;
                else if (x_net != mux->mux.sel) {
                    DBG();
                    return (last_invalid_line = __LINE__, last_invalid_reason = "X pin: F7/F8 select vs other use", false); // conflict between existing X use and mux select
                }
            }

            CellInfo *out_fmux_cell = nullptr;
            // Subslices A, C: F7MUX connects to F7F8 out
            if (i == 0 || i == 2 || i == 4 || i == 6)
                out_fmux_cell = lts.cells[(i << 4) | BEL_F7MUX];
            // Subslices B: F8MUX connects to F7F8 out
            if (i == 1 || i == 5)
                out_fmux_cell = lts.cells[(i - 1) << 4 | BEL_F8MUX];

            auto carry4 = get_tags(lts.cells[((i / 4) << 6) | BEL_CARRY4]);

            if (carry4 != nullptr && carry4->carry.x_sigs[i % 4] != nullptr) {
                if (x_net == nullptr)
                    x_net = carry4->carry.x_sigs[i % 4];
                else if (x_net != carry4->carry.x_sigs[i % 4]) {
                    DBG();
                    return (last_invalid_line = __LINE__, last_invalid_reason = "X pin: carry CYINIT/DI bypass vs other use", false);
                }
            }

            // FF1 might use X, if it isn't driven directly
            CellInfo *ff1_cell = lts.cells[i << 4 | BEL_FF];
            auto ff1 = get_tags(ff1_cell);
            bool ff1_uses_x = false, ff1_indirect = false;
            if (ff1 != nullptr && ff1->ff.d != nullptr && ff1->ff.d->driver.cell != nullptr) {
                auto &drv = ff1->ff.d->driver;
                CellInfo *carry4_cell = lts.cells[((i / 4) << 6) | BEL_CARRY4];
                // Direct feed shapes reach the main FF without the X pin:
                // LUT O6/O5, F7/F8 mux out, or THIS position's CARRY4 O/CO via
                // the XOR/CY xFFMUX paths.  The position check matters: an FF
                // fed by another position's carry output must NOT pass as
                // "direct" here, because position A's FFMUX cannot see O3.
                bool driven_by_this_slice_carry = carry4 && drv.cell == carry4_cell;
                bool driven_by_own_position_carry =
                        driven_by_this_slice_carry &&
                        (carry4->carry.out_sigs[i % 4] == ff1->ff.d || carry4->carry.cout_sigs[i % 4] == ff1->ff.d);
                bool ff1_fed_directly = (drv.cell == lts.cells[(i << 4) | BEL_6LUT] && drv.port != id_MC31) ||
                                        drv.cell == lts.cells[(i << 4) | BEL_5LUT] || drv.cell == out_fmux_cell ||
                                        driven_by_own_position_carry;
                if (ff1_fed_directly) {
                    // Direct, OK
                } else {
                    // With the direct feeds excluded, a carry driver can only
                    // be ANOTHER position's output of this very slice's carry.
                    // There is no realizable path: this position's xFFMUX sees
                    // only its own O/CO, and the X input comes from the fabric
                    // -- whose source would be this same site, an exit-and-
                    // reenter the router does not model for intra-site arcs
                    // ("Failed to route arc ... CARRY4_O2 to AFFMUX_OUT").
                    // Flat reject; the FF is placeable in any OTHER slice via
                    // a normal fabric route.  (Port of nextpnr-xilinx.)
                    // A chipdb with LUT route-through pips into the FF mux has the path Vivado uses: the carry
                    // output leaves by its own position's xMUX and comes back on a LUT pin of this position, through
                    // the idle LUT to the xFFMUX (or on the X pin) -- an indirect feed like any other from the fabric.
                    if (driven_by_this_slice_carry && !ff_routethru_pips) {
                        DBG();
                        return (last_invalid_line = __LINE__, last_invalid_reason = "main FF fed by another position's carry output", false);
                    }
                    // Indirect: the X input, or the position's idle LUT as a
                    // route-through (see below)
                    ff1_indirect = true;
                }
            }

            // FF2 might use X, if it isn't driven directly
            auto ff2 = get_tags(lts.cells[i << 4 | BEL_FF2]);
            bool ff2_indirect = false;
            if (ff2 != nullptr && ff2->ff.d != nullptr && ff2->ff.d->driver.cell != nullptr) {
                auto &drv = ff2->ff.d->driver;
                CellInfo *carry4_cell = lts.cells[((i / 4) << 6) | BEL_CARRY4];
                // The 5FF's only X-free feed is its own position's O5
                bool driven_by_this_slice_carry = carry4 && drv.cell == carry4_cell;
                if (drv.cell == lts.cells[(i << 4) | BEL_5LUT]) {
                    // Direct, OK
                } else {
                    // The 5FF's D mux sees only O5 and the X bypass -- a carry
                    // output can NEVER reach it directly, at any position, and
                    // via X it would need the same exit-and-reenter the router
                    // does not model.  Flat reject (same class as the main-FF
                    // case above).  (Port of nextpnr-xilinx.)
                    // As for the main FF: with LUT route-through pips into the FF mux the chipdb is the one
                    // Vivado's import uses, and the carry output reaches X by its own position's xMUX and the
                    // fabric, the way Vivado routes it
                    if (driven_by_this_slice_carry && !ff_routethru_pips) {
                        DBG();
                        return (last_invalid_line = __LINE__, last_invalid_reason = "5FF fed by carry output", false);
                    }
                    ff2_indirect = true;
                }
            }

            // The bypass pin and the route-through.  A fabric signal reaches
            // the 5FF only through the X pin.  The main FF can take X too,
            // or, when the position's two LUT bels are idle, come in through
            // the 6LUT programmed as a buffer (the router's LUT route-through
            // pip, which the FASM writer turns into an INIT): that is how
            // Vivado packs two fabric-fed flip-flops into one position.
            // Position A of the lower slice has no route-through (its LUT
            // serves the ground driver, see is_pip_unavail).
            const bool route_through_available = ff_routethru_pips && lut6 == nullptr && lut5 == nullptr && i != 0;
            // -o ff-o5-pass: with the X pin taken, a flip-flop -- the main FF or the 5FF -- can still take a
            // fabric signal through the position's idle 5LUT as a buffer (O5 -> xFFMUX or x5FFMUX), the 6LUT
            // keeping its function on at most five inputs with the signal on one of them -- how Vivado packs
            // such a position.  One 5LUT, one buffer.  fixup_placement() makes the buffer a LUT1 cell on the
            // 5LUT bel (insert_ff_o5_passes).
            bool o5_pass_taken = false;
            auto o5_pass_available = [&](const NetInfo *d) {
                if (!ff_o5_pass || lut5 != nullptr || o5_pass_taken)
                    return false;
                if (lut6 == nullptr)
                    return true;
                if (lut6->lut.is_memory || lut6->lut.is_srl || lut6->lut.output_count > 1)
                    return false;
                // a constant D is a 5LUT with no pin (INIT 00 or 11), beside a 6LUT on any five inputs
                const bool d_is_constant = d != nullptr && (d->name == ctx->id("$PACKER_GND_NET") ||
                                                            d->name == ctx->id("$PACKER_VCC_NET"));
                if (d_is_constant)
                    return lut6->lut.input_count <= 5;
                bool reads_d = false;
                for (int k = 0; k < lut6->lut.input_count; k++)
                    reads_d |= lut6->lut.input_sigs[k] == d;
                return lut6->lut.input_count + (reads_d ? 0 : 1) <= 5;
            };
            // The reference's own pass (-o lut-routethru-ref, X_LUT_PASS_BEL): the flip-flop's D through an idle LUT
            // of this position, as Vivado routes it -- in position A of the lower slice too, where the router may
            // not route through the LUT (the ground driver's) but a pass cell, which insert_ff_o5_passes makes,
            // simply takes the LUT, and the ground driver with it (is_pip_unavail).
            auto ref_pass_here = [&](const CellInfo *ff, int lut_bel) {
                if (ff == nullptr || (lut_bel == BEL_6LUT ? lut6 : lut5) != nullptr)
                    return false;
                auto a = ff->attrs.find(ctx->id("X_LUT_PASS_BEL"));
                if (a == ff->attrs.end())
                    return false;
                BelId want = ctx->getBelByNameStr(a->second.as_string());
                if (want == BelId() || ff->bel == BelId())
                    return false;
                Loc lw = ctx->getBelLocation(want), lf = ctx->getBelLocation(ff->bel);
                return lw.x == lf.x && lw.y == lf.y && (lw.z >> 4) == i && (lw.z & 0xF) == lut_bel;
            };
            if (ff2_indirect) {
                if (x_net == nullptr)
                    x_net = ff2->ff.d;
                else if (x_net != ff2->ff.d && !ref_pass_here(lts.cells[i << 4 | BEL_FF2], BEL_5LUT)) {
                    if (!o5_pass_available(ff2->ff.d)) {
                        DBG();
                        return (last_invalid_line = __LINE__, last_invalid_reason = "X pin: 5FF fed from fabric vs other use", false);
                    }
                    o5_pass_taken = true;
                    if (o5_pass_record)
                        o5_pass_wanted.push_back(lts.cells[i << 4 | BEL_FF2]);
                }
            }
            if (ff1_indirect) {
                if (x_net == nullptr || x_net == ff1->ff.d) {
                    x_net = ff1->ff.d;
                    ff1_uses_x = true;
                } else if (!route_through_available && !ref_pass_here(lts.cells[i << 4 | BEL_FF], BEL_6LUT) &&
                           !ref_pass_here(lts.cells[i << 4 | BEL_FF], BEL_5LUT)) {
                    // the 6LUT as the buffer when the 5LUT is in use and the 6LUT idle (O6 -> xFFMUX): a LUT1 beside
                    // the 5LUT, the pair on at most five inputs, A6 high -- as Vivado routes through the 6LUT then
                    auto o6_pass_available = [&](const NetInfo *d) {
                        if (!ff_o5_pass || lut6 != nullptr || lut5 == nullptr || o5_pass_taken)
                            return false;
                        if (lut5->lut.is_memory || lut5->lut.is_srl || lut5->lut.output_count > 1)
                            return false;
                        bool reads_d = false;
                        for (int k = 0; k < lut5->lut.input_count; k++)
                            reads_d |= lut5->lut.input_sigs[k] == d;
                        return lut5->lut.input_count + (reads_d ? 0 : 1) <= 5;
                    };
                    if (!o5_pass_available(ff1->ff.d) && !o6_pass_available(ff1->ff.d)) {
                        DBG();
                        static std::string why;
                        auto nm = [&](const CellInfo *c) { return c ? c->name.str(ctx) : std::string("-"); };
                        auto nn = [&](const NetInfo *n) { return n ? n->name.str(ctx) : std::string("-"); };
                        why = stringf("main FF fed from fabric, X pin taken, no LUT route-through/5LUT pass (position %d: "
                                      "X=%s FF D=%s FF=%s 6LUT=%s 5LUT=%s)", i, nn(x_net).c_str(), nn(ff1->ff.d).c_str(),
                                      nm(lts.cells[i << 4 | BEL_FF]).c_str(), nm(lut6 ? lts.cells[i << 4 | BEL_6LUT] : nullptr).c_str(),
                                      nm(lut5 ? lts.cells[i << 4 | BEL_5LUT] : nullptr).c_str());
                        return (last_invalid_line = __LINE__, last_invalid_reason = why.c_str(), false);
                    }
                    o5_pass_taken = true;
                    if (o5_pass_record)
                        o5_pass_wanted.push_back(lts.cells[i << 4 | BEL_FF]);
                }
            }

            // Legalisation fix (xc7): when the main FF (BEL_FF) takes its D
            // from the X bypass (indirect) AND the column's secondary "5" FF
            // (BEL_FF2) is also placed, the router fails to bind the main FF's
            // input MUX (xFFMUX) from X -- it silently leaves the main FF's D
            // floating (observed via physical sim: the bypass-fed AFF's D = X,
            // corrupting an LFSR).  Forbid that co-pack so the placer
            // separates the two FFs.  (Port of nextpnr-xilinx.)
            // -o ff-x-share-5ff=on drops the rule (Vivado packs exactly this: AFF from AX beside A5FF from O5), to find
            // whether the router and the FASM writer now get it right (judged by Vivado's route status of the result).
            bool bypass_fed_ff_shares_with_5ff = ff1_uses_x && ff2 != nullptr && !ff_x_share_5ff;
            if (bypass_fed_ff_shares_with_5ff) {
                DBG();
                return (last_invalid_line = __LINE__, last_invalid_reason = "main FF on X with 5FF in same position", false);
            }

            // collision with top address bits
            if (tile_is_memory && !small_memory) {
                auto top_lut = get_tags(lts.cells[(3 << 4) | BEL_6LUT]);
                // a write-address bit the top LUTRAM does not have (a 32-deep RAM has neither WA6 nor WA7)
                // leaves its X pin to other uses
                if (top_lut) {
                    if ((i == 2) && top_lut->lut.address_msb[0] != nullptr && x_net != top_lut->lut.address_msb[0]) {
                        DBG();
                        return (last_invalid_line = __LINE__, last_invalid_reason = "LUTRAM address MSB vs X use (C)", false);
                    }
                    if ((i == 1) && top_lut->lut.address_msb[1] != nullptr && x_net != top_lut->lut.address_msb[1]) {
                        DBG();
                        return (last_invalid_line = __LINE__, last_invalid_reason = "LUTRAM address MSB vs X use (B)", false);
                    }
                }
            }

            bool mux_output_used = false;
            NetInfo *out5 = nullptr;
            if (lut6 != nullptr && lut6->lut.output_count == 2)
                out5 = lut6->lut.output_sigs[1];
            else if (lut5 != nullptr && !lut5->lut.only_drives_carry)
                out5 = lut5->lut.output_sigs[0];
            if (out5 != nullptr && !out5->users.empty() && (out5->users.entries() > 1 ||
                                    ((ff1 == nullptr || out5 != ff1->ff.d) && (ff2 == nullptr || out5 != ff2->ff.d)))) {
                mux_output_used = true;
            }

            if (carry4 != nullptr && carry4->carry.out_sigs[i % 4] != nullptr) {
                NetInfo *o = carry4->carry.out_sigs[i % 4];
                if (!o->users.empty() && (o->users.entries() > 1 || (ff1 == nullptr || o != ff1->ff.d))) { // an unused sum claims nothing
                    if (mux_output_used) {
                        DBG();
                        return (last_invalid_line = __LINE__, last_invalid_reason = "OUTMUX: carry O plus other user", false); // Memory and SRLs only valid in SLICEMs
                    }
                    mux_output_used = true;
                }
            }
            // A carry CO with fabric (or other) consumers also claims the
            // subslice's single output mux.  This check stops the placer from
            // co-locating a CARRY4 CO and a 5FF into an unroutable slot.
            // CO3 leaves on the dedicated COUT->CIN spine, so only its
            // non-CIN users count; CO0..CO2 can only reach the fabric
            // through the output mux at all.  (Port of nextpnr-xilinx.)
            bool carry_co_is_used = carry4 != nullptr && carry4->carry.cout_sigs[i % 4] != nullptr;
            if (carry_co_is_used) {
                NetInfo *co = carry4->carry.cout_sigs[i % 4];
                bool co_uses_mux = false;
                bool co_is_chain_output = (i % 4) == 3;
                // the position's main FF takes CO through its own D mux (the CY input), no output mux needed
                CellInfo *ff_here = lts.cells[i << 4 | BEL_FF];
                auto is_own_ff = [&](const PortRef &usr) {
                    return ff_here != nullptr && usr.cell == ff_here && ff1 != nullptr && ff1->ff.d == co;
                };
                if (co_is_chain_output) {
                    for (auto &usr : co->users)
                        if (usr.port != id_CIN && !is_own_ff(usr))
                            co_uses_mux = true;
                } else {
                    for (auto &usr : co->users)
                        if (!is_own_ff(usr))
                            co_uses_mux = true;
                }
                if (co_uses_mux) {
                    if (mux_output_used) {
                        DBG();
                        return (last_invalid_line = __LINE__, last_invalid_reason = "OUTMUX: carry CO plus other user", false);
                    }
                    mux_output_used = true;
                }
            }
            if (out_fmux_cell != nullptr) {
                auto out_fmux = get_tags(out_fmux_cell);
                NetInfo *f7f8 = out_fmux->mux.out;
                // the loads that leave the position: not its own FF, and not the F8 an F7 feeds in this slice
                int f7f8_outside = 0;
                if (f7f8 != nullptr)
                    for (auto &usr : f7f8->users) {
                        const bool own_ff = ff1 != nullptr && usr.cell == lts.cells[i << 4 | BEL_FF] && f7f8 == ff1->ff.d;
                        const bool f8_in_slice = usr.cell->type == out_fmux_cell->type && usr.port != id_S &&
                                                 usr.cell->bel != BelId() && usr.cell->bel.tile == out_fmux_cell->bel.tile;
                        if (!own_ff && !f8_in_slice)
                            ++f7f8_outside;
                    }
                if (f7f8_outside > 0) {
                    if (mux_output_used) {
                        DBG();
                        return (last_invalid_line = __LINE__, last_invalid_reason = "OUTMUX: F7/F8 out plus other user", false); // Memory and SRLs only valid in SLICEMs
                    }
                    mux_output_used = true;
                }
            }
            if (ff2 != nullptr) {
                if (mux_output_used) {
                    DBG();
                    return (last_invalid_line = __LINE__, last_invalid_reason = "OUTMUX: 5FF Q plus other user", false); // Memory and SRLs only valid in SLICEMs
                }
                mux_output_used = true;
            }

            lts.eights[i].valid = true;
        } else if (!lts.eights[i].valid) {
            DBG();
            return (last_invalid_line = __LINE__, last_invalid_reason = "cached invalid (eighth)", false);
        }
    }
    // Check half-tiles
    for (int i = 0; i < 2; i++) {
        if (lts.halfs[i].dirty) {
            lts.halfs[i].valid = false;
            bool found_ff[2] = {false, false};
            if (i == 0 && wclk == nullptr) {
                // Need to check wclk too
                for (int z = 4 * i; z < 4 * (i + 1); z++) {
                    for (int k = 0; k < 2; k++) {
                        auto lut = get_tags(lts.cells[z << 4 | (BEL_6LUT + k)]);
                        if (!lut)
                            continue;
                        if (!lut->lut.is_memory && !lut->lut.is_srl)
                            continue;
                        if (lut->lut.wclk != nullptr) {
                            wclk = lut->lut.wclk;
                            wclk_inv = lut->lut.wclk_inv;
                            break;
                        }
                    }
                }
            }
            // The WEMUX driving the SRL/DRAM WE pin is shared across the
            // bottom half of a SLICEM, so all memory/SRL cells in that half
            // must agree on the WE net.  Without this check, two SRLs/DRAMs
            // from independent write-enable domains can both be placed into
            // the same SLICEM half and then fail routing on
            // SITEWIRE/SLICE_*/WEMUX_OUT.  (Port of nextpnr-xilinx ccfae5ae,
            // from gatecat/nextpnr-xilinx#98.)
            if (i == 0) {
                NetInfo *we = nullptr;
                for (int z = 4 * i; z < 4 * (i + 1); z++) {
                    for (int k = 0; k < 2; k++) {
                        auto lut = get_tags(lts.cells[z << 4 | (BEL_6LUT + k)]);
                        bool lut_is_absent = lut == nullptr;
                        if (lut_is_absent)
                            continue;
                        bool lut_is_not_memory_or_srl = !lut->lut.is_memory && !lut->lut.is_srl;
                        if (lut_is_not_memory_or_srl)
                            continue;
                        bool lut_has_no_we = lut->lut.we == nullptr;
                        if (lut_has_no_we)
                            continue;
                        bool we_not_yet_recorded = we == nullptr;
                        bool we_disagrees_with_recorded = we != lut->lut.we;
                        if (we_not_yet_recorded) {
                            we = lut->lut.we;
                        } else if (we_disagrees_with_recorded) {
                            DBG();
                            return (last_invalid_line = __LINE__, last_invalid_reason = "LUTRAM WE differs within slice", false);
                        }
                    }
                }
            }
            NetInfo *clk = nullptr, *sr = nullptr, *ce = nullptr;
            bool clkinv = false, srinv = false, islatch = false, ffsync = false;
            for (int z = 4 * i; z < 4 * (i + 1); z++) {
                for (int k = 0; k < 2; k++) {
                    auto ff = get_tags(lts.cells[z << 4 | (BEL_FF + k)]);
                    if (ff == nullptr)
                        continue;
                    if (ff->ff.is_latch && k == 1) {
                        DBG();
                        return (last_invalid_line = __LINE__, last_invalid_reason = "latch in 5FF", false);
                    }
                    if (found_ff[0] || found_ff[1]) {
                        if (ff->ff.clk != clk) {
                            DBG();
                            return (last_invalid_line = __LINE__, last_invalid_reason = "FF control set: CLK differs in slice half", false);
                        }
                        if (ff->ff.sr != sr) {
                            DBG();
                            return (last_invalid_line = __LINE__, last_invalid_reason = "FF control set: SR differs in slice half", false);
                        }
                        if (ff->ff.ce != ce) {
                            DBG();
                            return (last_invalid_line = __LINE__, last_invalid_reason = "FF control set: CE differs in slice half", false);
                        }
                        if (ff->ff.is_clkinv != clkinv) {
                            DBG();
                            return (last_invalid_line = __LINE__, last_invalid_reason = "FF clock inversion differs", false);
                        }
                        if (ff->ff.is_srinv != srinv) {
                            DBG();
                            return (last_invalid_line = __LINE__, last_invalid_reason = "FF SR inversion differs", false);
                        }
                        if (ff->ff.is_latch != islatch) {
                            DBG();
                            return (last_invalid_line = __LINE__, last_invalid_reason = "FF latch/flop mix in half", false);
                        }
                        if (ff->ff.ffsync != ffsync) {
                            DBG();
                            return (last_invalid_line = __LINE__, last_invalid_reason = "FF sync/async mix in half", false);
                        }
                    } else {
                        clk = ff->ff.clk;
                        const bool ff_in_the_memory_half = i == 0 && wclk != nullptr;
                        const bool ff_clock_is_not_wclk = clk != wclk;
                        const bool ff_polarity_is_not_wclk = ff->ff.is_clkinv != wclk_inv;
                        if (ff_in_the_memory_half && (ff_clock_is_not_wclk || ff_polarity_is_not_wclk)) {
                            DBG();
                            return (last_invalid_line = __LINE__, last_invalid_reason = "FF clock vs LUTRAM write clock", false);
                        }
                        sr = ff->ff.sr;
                        ce = ff->ff.ce;
                        clkinv = ff->ff.is_clkinv;
                        srinv = ff->ff.is_srinv;
                        islatch = ff->ff.is_latch;
                        ffsync = ff->ff.ffsync;
                    }
                    found_ff[k] = true;
                }
            }
            lts.halfs[i].valid = true;
        } else if (!lts.halfs[i].valid) {
            DBG();
            return (last_invalid_line = __LINE__, last_invalid_reason = "cached invalid (half)", false);
        }
    }
    return true;
}

// Validity is decided for the whole tile, so the bel a check stops at can be an empty one.  Name the
// cells instead: those without any one of which the tile would be legal, or all of them when no single
// cell is to blame.
void XilinxImpl::explain_invalid_logic_tile(BelId bel) const
{
    // Validity is per tile and the caller asks per bel: say it once per tile.
    const bool tile_already_explained = explained_tiles.count(bel.tile) != 0;
    if (tile_already_explained)
        return;
    explained_tiles.insert(bel.tile);
    const LogicTileStatus &lts = *tile_status.at(bel.tile).lts;
    std::vector<CellInfo *> cells, culprits;
    for (CellInfo *ci : lts.cells) {
        const bool slot_is_used = ci != nullptr;
        if (slot_is_used)
            cells.push_back(ci);
    }
    for (CellInfo *ci : cells) {
        LogicTileStatus without = lts;
        for (auto &slot : without.cells) {
            const bool slot_holds_this_cell = slot == ci;
            if (slot_holds_this_cell)
                slot = nullptr;
        }
        for (auto &eight : without.eights)
            eight.dirty = true;
        for (auto &half : without.halfs)
            half.dirty = true;
        const bool tile_is_legal_without_it = xc7_logic_tile_valid(bel_tile_type(bel), without);
        if (tile_is_legal_without_it)
            culprits.push_back(ci);
    }
    {
        LogicTileStatus again = lts;
        for (auto &eight : again.eights)
            eight.dirty = true;
        for (auto &half : again.halfs)
            half.dirty = true;
        last_invalid_line = 0;
        last_invalid_reason = "?";
        xc7_logic_tile_valid(bel_tile_type(bel), again);
    }
    const int rule_line = last_invalid_line;
    const char *rule_reason = last_invalid_reason;
    const bool no_single_cell_is_to_blame = culprits.empty();
    if (no_single_cell_is_to_blame)
        culprits = cells;
    std::string names;
    for (CellInfo *ci : culprits)
        names += stringf("%s'%s' (%s)", names.empty() ? "" : ", ", ctx->nameOf(ci), ctx->nameOfBel(ci->bel));
    // Under --force the placer goes on after a failed check and only warns; a
    // nonfatal error here would still make the run exit with 1.
    const bool the_run_goes_on = ctx->force;
    if (getenv("NPNR_EXPLAIN_DROPS")) {
        // diagnostics of an imported placement: the rule (xilinx_place.cc line) and the cells to blame
        std::string detail;
        for (CellInfo *ci : culprits)
            detail += stringf("\t%s\t%s\t%s\t%s", ctx->nameOf(ci), ctx->nameOfBel(ci->bel), ci->type.c_str(ctx),
                              ci->cluster != ClusterId() ? ci->cluster.c_str(ctx) : "-");
        log_info("invalid-tile\t%s\t%s (line %d)\t%s%s\n", ctx->getBelName(bel)[0].c_str(ctx), rule_reason, rule_line,
                 no_single_cell_is_to_blame ? "no-single-culprit" : "culprits", detail.c_str());
    } else if (the_run_goes_on)
        log_warning("illegal placement in logic tile %s: %s\n", ctx->getBelName(bel)[0].c_str(ctx), names.c_str());
    else
        log_nonfatal_error("illegal placement in logic tile %s: %s\n", ctx->getBelName(bel)[0].c_str(ctx),
                           names.c_str());
}

bool XilinxImpl::isBelLocationValid(BelId bel, bool explain_invalid) const
{
    if (prw_active) {
        // a window cell outside the window, or any other cell inside it
        const CellInfo *ci = ctx->getBoundBelCell(bel);
        const bool bel_is_in_the_window = prw_tile[bel.tile] != 0;
        if (ci != nullptr && bel_is_in_the_window != pr_window_cell(ci))
            return false;
    }
    const bool tile_is_closed_to_new_cells = !frozen_tiles.empty() && frozen_tiles.count(bel.tile) != 0;
    if (tile_is_closed_to_new_cells) {
        // a cell that would be new in a closed tile: the design did not pin it there
        auto would_be_a_new_cell = [&](CellInfo *ci) { return ci != nullptr && ci->attrs.count(id_BEL) == 0; };
        const bool bel_is_in_a_logic_tile = is_logic_tile(bel);
        const bool bel_is_in_a_bram_tile = is_bram_tile(bel);
        if (bel_is_in_a_logic_tile) {
            const bool the_logic_tile_has_a_status = tile_status.at(bel.tile).lts != nullptr;
            if (the_logic_tile_has_a_status) {
                for (CellInfo *ci : tile_status.at(bel.tile).lts->cells) {
                    const bool this_would_be_a_new_cell = would_be_a_new_cell(ci);
                    if (this_would_be_a_new_cell)
                        return false;
                }
            }
        } else if (bel_is_in_a_bram_tile) {
            const bool the_bram_tile_has_a_status = tile_status.at(bel.tile).bts != nullptr;
            if (the_bram_tile_has_a_status) {
                for (CellInfo *ci : tile_status.at(bel.tile).bts->cells) {
                    const bool this_would_be_a_new_cell = would_be_a_new_cell(ci);
                    if (this_would_be_a_new_cell)
                        return false;
                }
            }
        }
    }
    if (is_logic_tile(bel)) {
        if (!tile_status.at(bel.tile).lts)
            return true;
        const bool tile_is_valid = xc7_logic_tile_valid(bel_tile_type(bel), *tile_status.at(bel.tile).lts);
        if (!tile_is_valid && preplaced_why) {
            // the cached verdicts carry no reason: ask again from scratch
            LogicTileStatus again = *tile_status.at(bel.tile).lts;
            for (auto &eight : again.eights)
                eight.dirty = true;
            for (auto &half : again.halfs)
                half.dirty = true;
            last_invalid_reason = "?";
            xc7_logic_tile_valid(bel_tile_type(bel), again);
            placer_invalid_reason = last_invalid_reason;
        }
        const bool explain_the_illegal_tile = !tile_is_valid && explain_invalid;
        if (explain_the_illegal_tile)
            explain_invalid_logic_tile(bel);
        return tile_is_valid;
    } else if (is_bram_tile(bel)) {
        const auto &bts = tile_status.at(bel.tile).bts;
        if (!bts)
            return true;
        auto onehot = [&](CellInfo *a, CellInfo *b, CellInfo *c) {
            return (((a != nullptr) ? 1 : 0) + ((b != nullptr) ? 1 : 0) + ((c != nullptr) ? 1 : 0)) <= 1;
        };
        // Only one type of BRAM cell at any given location
        if (!onehot(bts->cells[BEL_RAMFIFO36], bts->cells[BEL_RAM36], bts->cells[BEL_FIFO36])) {
            DBG();
            return false;
        }
        if (!onehot(bts->cells[BEL_RAMFIFO18_L], bts->cells[BEL_RAM18_L], bts->cells[BEL_FIFO18_L])) {
            DBG();
            return false;
        }
        // 18-bit BRAMs cannot be used whilst 36-bit is used
        if (bts->cells[BEL_RAMFIFO36] || bts->cells[BEL_RAM36] || bts->cells[BEL_FIFO36]) {
            for (int i = 4; i < 12; i++)
                if (bts->cells[i]) {
                    DBG();
                    return false;
                }
        }
    }
    return true;
}

// The bel a RAMB36E1 cascade continues on from `bel`: the chipdb wires its
// CASCADEOUTA (site wire -> tile wire -> the next BRAM tile's CASCADEINA ->
// site wire) to the CASCADEINA of exactly one other RAMB36, in the BRAM tile
// above; BelId() at the top of a column.
BelId XilinxImpl::bram_cascade_next(BelId bel) const
{
    IdString cascade_in = ctx->id("CASCADEINA");
    std::vector<WireId> frontier{ctx->getBelPinWire(bel, ctx->id("CASCADEOUTA"))}, next;
    for (int hop = 0; hop < 3; hop++) {
        next.clear();
        for (WireId wire : frontier) {
            const bool no_wire = wire == WireId();
            if (no_wire)
                continue;
            for (PipId pip : ctx->getPipsDownhill(wire))
                next.push_back(ctx->getPipDstWire(pip));
        }
        for (WireId wire : next) {
            for (auto bp : ctx->getWireBelPins(wire)) {
                const bool is_next_cascade_input =
                        bp.pin == cascade_in && bp.bel != bel && ctx->getBelType(bp.bel) == id_RAMB36E1_RAMB36E1;
                if (is_next_cascade_input)
                    return bp.bel;
            }
        }
        frontier.swap(next);
    }
    return BelId();
}

bool XilinxImpl::getClusterPlacement(ClusterId cluster, BelId root_bel,
                                     std::vector<std::pair<CellInfo *, BelId>> &placement) const
{
    CellInfo *root = getClusterRootCell(cluster);
    const bool is_a_bram_cascade = root->type == id_RAMB36E1_RAMB36E1;
    // A carry chain's positions are written for the first slice of a logic tile.  The second slice
    // has the same carry column, sixty-four z positions up; Vivado uses both.
    const bool is_a_carry_chain = carry_chains_in_both_slices() && root->type == id_CARRY4 && root->constr_abs_z;
    if (is_a_carry_chain) {
        Loc root_loc = ctx->getBelLocation(root_bel);
        const int second = (root_loc.z >> 4) >= 4 ? (4 << 4) : 0;
        {
            static const bool dbg = getenv("NPNR_CARRY_DBG") != nullptr;
            placement.clear();
            root_loc.z = root->constr_z + second;
            root_bel = ctx->getBelByLocation(root_loc);
            const bool root_has_no_carry_bel = root_bel == BelId() || !ctx->isValidBelForCellType(root->type, root_bel);
            if (root_has_no_carry_bel)
                return false;
            placement.emplace_back(root, root_bel);
            // The packer writes block k of a chain at row -(k + k/25): one row skipped every 25 blocks, a
            // guess at where the rows without logic fall.  Where they really fall depends on the root's
            // row, so block k goes to the k-th CARRY4 up the column from the root (carry4_next()).
            std::vector<BelId> carry4_of_block{root_bel};
            auto row_for = [&](int constr_y) {
                const int dy = -constr_y, k = dy - dy / 26;
                while (int(carry4_of_block.size()) <= k) {
                    const BelId below = carry4_of_block.back();
                    carry4_of_block.push_back(below == BelId() ? BelId() : carry4_next(below, true));
                }
                const bool block_has_a_carry4 = carry4_of_block.at(k) != BelId();
                return block_has_a_carry4 ? ctx->getBelLocation(carry4_of_block.at(k)).y : -1;
            };
            for (CellInfo *child : root->constr_children) {
                Loc loc;
                loc.x = root_loc.x + child->constr_x;
                loc.y = child->constr_y <= 0 ? row_for(child->constr_y) : root_loc.y + child->constr_y;
                const bool block_has_no_row = loc.y < 0;
                if (block_has_no_row)
                    return false;
                loc.z = child->constr_abs_z ? child->constr_z + second : root_loc.z + child->constr_z;
                BelId bel = ctx->getBelByLocation(loc);
                const bool child_has_no_bel = bel == BelId() || !ctx->isValidBelForCellType(child->type, bel);
                if (child_has_no_bel) {
                    const bool explain = dbg;
                    if (explain)
                        log_info("carry chain %s at %s: %s %s (offset %d,%d z %d%s) has no bel at %d,%d,%d%s\n",
                                 ctx->nameOf(root), ctx->nameOfBel(root_bel), child->type.c_str(ctx), ctx->nameOf(child),
                                 child->constr_x, child->constr_y, child->constr_z, child->constr_abs_z ? " abs" : "",
                                 loc.x, loc.y, loc.z, bel == BelId() ? "" : " of its type");
                    return false;
                }
                placement.emplace_back(child, bel);
            }
            return true;
        }
    }
    // -o slice-cluster: the group's units sit at positions 0, 1, ... from the root, all in the root's slice (a CLB
    // tile's eighths 0-3 or 4-7), and the root on the bel of its own kind (a LUT on a 6LUT, a flip-flop on an FF)
    if (slice_cluster_roots.count(root->name)) {
        const Loc rl = ctx->getBelLocation(root_bel);
        const int root_kind = root->type == id_SLICE_FFX ? int(BEL_FF) : int(BEL_6LUT);
        if ((rl.z & 0xF) != root_kind)
            return false;
        if (!HimbaechelAPI::getClusterPlacement(cluster, root_bel, placement))
            return false;
        const int slice = (rl.z >> 4) >> 2;
        for (auto &p : placement) {
            const Loc l = ctx->getBelLocation(p.second);
            if (l.x != rl.x || l.y != rl.y || ((l.z >> 4) >> 2) != slice)
                return false;
        }
        return true;
    }
    if (!is_a_bram_cascade)
        return HimbaechelAPI::getClusterPlacement(cluster, root_bel, placement);
    const bool root_bel_fits = ctx->isValidBelForCellType(root->type, root_bel);
    if (!root_bel_fits)
        return false;
    placement.clear();
    placement.emplace_back(root, root_bel);
    BelId bel = root_bel;
    for (CellInfo *child : root->constr_children) {
        bel = bram_cascade_next(bel);
        const bool the_column_continues = bel != BelId();
        if (!the_column_continues)
            return false;
        placement.emplace_back(child, bel);
    }
    return true;
}

// -o carry-both-slices=1, or a placement given from outside (-o preplaced): a carry chain may sit in
// either slice of a logic tile, and crosses the rows without logic where they fall.  Off by default:
// on one trial the placer's own result was worse with the choice (60.85 against 68.23 MHz), for
// reasons not yet found.
bool XilinxImpl::carry_chains_in_both_slices() const
{
    const auto &options = ctx->args.options;
    const bool option_is_on = options.count("carry-both-slices") &&
                              options.at("carry-both-slices").as<std::string>() != "0" &&
                              options.at("carry-both-slices").as<std::string>() != "off";
    return options.count("preplaced") || option_is_on;
}

// The CARRY4 a carry chain goes on to from `bel` (up), or comes from (down), in the same column and
// slice: the next row, or the row after it when the next one has no logic (an HCLK or BRKH row, which
// the carry crosses).  A longer run of rows without a CARRY4 is a hard block (PCIe, the configuration
// centre) that the carry does not cross: BelId().  On every die of the chipdbs this is where the CO3 ->
// CIN wire of each CARRY4 leads.
BelId XilinxImpl::carry4_next(BelId bel, bool up) const
{
    const Loc loc = ctx->getBelLocation(bel);
    const int step = up ? -1 : 1;
    for (int rows = 1; rows <= 2; rows++) {
        const int y = loc.y + rows * step;
        const bool row_is_on_the_grid = y >= 0 && y < ctx->getGridDimY();
        if (!row_is_on_the_grid)
            return BelId();
        // A tile of the same type has the bel at the same index: no search through the tile's bels, which
        // the legaliser would otherwise pay for on every step up every chain it tries (getClusterPlacement()).
        BelId next(tile_by_xy(ctx->chip_info, loc.x, y), bel.index);
        const bool tile_has_the_bel_at_its_index =
                next.index < chip_tile_info(ctx->chip_info, next.tile).bels.ssize() &&
                chip_bel_info(ctx->chip_info, next).z == loc.z;
        if (!tile_has_the_bel_at_its_index)
            next = ctx->getBelByLocation(Loc(loc.x, y, loc.z));
        const bool row_has_a_carry4 = next != BelId() && ctx->isValidBelForCellType(id_CARRY4, next);
        if (row_has_a_carry4)
            return next;
    }
    return BelId();
}

// The runs of CARRY4s up each column and slice that a carry chain can take, one after another
// (carry4_next()): each CARRY4 site's run and place in it, from the bottom, and the row of each place.
void XilinxImpl::index_carry4_runs()
{
    carry4_run_of.clear();
    carry4_run_rows.clear();
    for (BelId bel : ctx->getBels()) {
        const bool starts_a_run = ctx->isValidBelForCellType(id_CARRY4, bel) && carry4_next(bel, false) == BelId();
        if (!starts_a_run)
            continue;
        std::vector<int> rows;
        for (BelId next = bel; next != BelId(); next = carry4_next(next, true)) {
            carry4_run_of[next] = std::make_pair(int(carry4_run_rows.size()), int(rows.size()));
            rows.push_back(ctx->getBelLocation(next).y);
        }
        carry4_run_rows.push_back(std::move(rows));
    }
}

// constr_y of a cascade block is only an estimate (5 rows per link; 6 across
// a clock-region or BRKH row).  Once the root is placed, the offset is the
// real one along the chipdb wires -- placer1 checks a child against this
// offset, and with the estimate it rejected a legal pair 6 rows apart.
// So is constr_y of a carry chain's block in both slices: once the root is
// placed, the block's row is the one getClusterPlacement() gives it.
Loc XilinxImpl::getClusterOffset(const CellInfo *cell) const
{
    CellInfo *root = getClusterRootCell(cell->cluster);
    const bool in_a_bram_cascade = root->type == id_RAMB36E1_RAMB36E1 && root != cell;
    const bool root_is_placed = root->bel != BelId();
    // The runs of CARRY4s exist only with carry chains in both slices (index_carry4_runs()); the placers ask
    // this for every member of a cluster, over and over, so it is a lookup
    const bool in_a_carry_chain = root->type == id_CARRY4 && root->constr_abs_z && root != cell && cell->constr_y <= 0;
    const bool rows_follow_the_carry4s = in_a_carry_chain && root_is_placed && !carry4_run_of.empty();
    if (rows_follow_the_carry4s) {
        const int dy = -cell->constr_y, k = dy - dy / 26;
        auto run = carry4_run_of.find(root->bel);
        const bool run_reaches_the_block = run != carry4_run_of.end() &&
                                           run->second.second + k < int(carry4_run_rows.at(run->second.first).size());
        if (run_reaches_the_block) {
            const std::vector<int> &rows = carry4_run_rows.at(run->second.first);
            return Loc(cell->constr_x, rows.at(run->second.second + k) - rows.at(run->second.second), 0);
        }
    }
    const bool offset_follows_the_chipdb = in_a_bram_cascade && root_is_placed;
    if (!offset_follows_the_chipdb)
        return HimbaechelAPI::getClusterOffset(cell);
    Loc root_loc = ctx->getBelLocation(root->bel);
    BelId bel = root->bel;
    for (CellInfo *child : root->constr_children) {
        bel = bram_cascade_next(bel);
        const bool the_column_ends = bel == BelId();
        if (the_column_ends)
            break;
        const bool reached_this_block = child == cell;
        if (reached_this_block) {
            Loc loc = ctx->getBelLocation(bel);
            return Loc(loc.x - root_loc.x, loc.y - root_loc.y, 0);
        }
    }
    return HimbaechelAPI::getClusterOffset(cell);
}

// The flip-flops whose tile is legal only with a buffer in the position's 5LUT (see o5_pass_available in
// xc7_logic_tile_valid): each gets a LUT1 there, between its D net and its D pin.
// -o lut-routethru-ref=<file>: "<cell>\t<port>\t<site>/<bel>\t<pin>", the LUT route-throughs of the reference.
// A flip-flop's (port D): X_LUT_PASS_BEL and X_LUT_PIN_REF on the flip-flop, for insert_ff_o5_passes. A carry
// input's (S[k], DI[k]): X_LUT_PIN_REF on the feed-through LUT the packer made for it ("<net>$LUT$<carry>$<port>"),
// for fit_packer_lut_pins.
void XilinxImpl::read_lut_routethru_ref()
{
    if (lut_routethru_ref_read || !ctx->args.options.count("lut-routethru-ref"))
        return;
    lut_routethru_ref_read = true;
    std::string path = ctx->args.options.at("lut-routethru-ref").as<std::string>();
    std::ifstream in(path);
    if (!in)
        log_error("cannot read lut-routethru-ref file '%s'\n", path.c_str());
    // the feed-through LUTs by "<carry>$<port>"
    dict<std::string, CellInfo *> feed_through;
    for (auto &cell : ctx->cells) {
        const std::string n = cell.first.str(ctx);
        auto k = n.find("$LUT$");
        if (k != std::string::npos && cell.second->type == id_SLICE_LUTX)
            feed_through[n.substr(k + 5)] = cell.second.get();
    }
    int ffs = 0, carries = 0, missing = 0;
    std::string line;
    while (std::getline(in, line)) {
        std::vector<std::string> f;
        boost::split(f, line, boost::is_any_of("\t"));
        if (f.size() < 4 || f[3].size() != 2 || f[3][0] != 'A')
            continue;
        if (f[1] == "D") {
            auto it = ctx->cells.find(ctx->id(f[0]));
            if (it == ctx->cells.end() || it->second->type != id_SLICE_FFX) {
                missing++;
                continue;
            }
            std::string bel = bel_name_from_site_form(it->second.get(), f[2], false);
            if (bel.empty() || ctx->getBelByNameStr(bel) == BelId()) {
                missing++;
                continue;
            }
            it->second->attrs[ctx->id("X_LUT_PASS_BEL")] = bel;
            it->second->attrs[ctx->id("X_LUT_PIN_REF")] = f[3];
            ffs++;
        } else {
            auto it = feed_through.find(f[0] + "$" + f[1]);
            if (it == feed_through.end()) {
                missing++; // the packer kept a LUT of the netlist there, or fed the input otherwise
                continue;
            }
            it->second->attrs[ctx->id("X_LUT_PIN_REF")] = f[3];
            carries++;
        }
    }
    if (ffs + carries == 0 && missing > 0) {
        // read before packing (the first apply_preplaced): nothing is a slice cell yet, so read it again later
        lut_routethru_ref_read = false;
        return;
    }
    log_info("lut-routethru-ref: %d flip-flop passes and %d carry or MUXF7 feed-throughs as the reference has them, %d not "
             "in this design\n",
             ffs, carries, missing);
}

void XilinxImpl::insert_ff_o5_passes()
{
    read_lut_routethru_ref();
    struct Pass
    {
        CellInfo *ff;
        BelId bel;
        IdString pin;
    };
    std::vector<Pass> passes;
    pool<IdString> passed;
    const IdString ports[6] = {id_A1, id_A2, id_A3, id_A4, id_A5, id_A6};
    // A pass the reference has: the flip-flop's D through the LUT bel and pin Vivado used, when that bel is free and in
    // the flip-flop's position, and the pair still fits (five pins between a 5LUT and a 6LUT, A6 high)
    int ref_made = 0, ref_skipped = 0;
    for (auto &cell : ctx->cells) {
        CellInfo *ff = cell.second.get();
        if (ff->type != id_SLICE_FFX || ff->bel == BelId())
            continue;
        auto fb = ff->attrs.find(ctx->id("X_LUT_PASS_BEL"));
        if (fb == ff->attrs.end())
            continue;
        NetInfo *d = ff->getPort(id_D);
        BelId lb = ctx->getBelByNameStr(fb->second.as_string());
        IdString pin = ctx->id(ff->attrs.at(ctx->id("X_LUT_PIN_REF")).as_string());
        if (d == nullptr || lb == BelId() || ctx->getBoundBelCell(lb) != nullptr) {
            ref_skipped++;
            continue;
        }
        Loc lf = ctx->getBelLocation(ff->bel), ll = ctx->getBelLocation(lb);
        const bool same_position = lf.x == ll.x && lf.y == ll.y && (lf.z >> 4) == (ll.z >> 4);
        const bool on_5lut = (ll.z & 0xF) == BEL_5LUT;
        const bool main_ff = (lf.z & 0xF) == BEL_FF;
        // the driver already in the position (the LUT pair, the carry, an F7/F8) feeds it directly; a flip-flop there
        // (the 5FF beside the main FF) does not: its Q reaches the FF mux only through the fabric or a LUT
        // A carry's output is its stage's (O<k>, CO<k>): only stage k feeds position k directly; another stage's comes
        // out on its own position's xMUX and back through the fabric, as Vivado routes it.
        auto driver_position = [&]() {
            int pos = ctx->getBelLocation(d->driver.cell->bel).z >> 4;
            if (d->driver.cell->type == id_CARRY4) {
                const std::string port = d->driver.port.str(ctx);
                // O0..O3 / CO0..CO3, or O[k] / CO[k]
                for (auto it = port.rbegin(); it != port.rend(); ++it)
                    if (std::isdigit((unsigned char)*it)) {
                        pos += *it - '0';
                        break;
                    }
            }
            return pos;
        };
        const bool driven_here = d->driver.cell != nullptr && d->driver.cell->bel != BelId() &&
                                 d->driver.cell->type != id_SLICE_FFX &&
                                 d->driver.cell->bel.tile == ff->bel.tile && driver_position() == (lf.z >> 4);
        CellInfo *other = ctx->getBoundBelCell(
                ctx->getBelByLocation(Loc(ll.x, ll.y, (ll.z & ~0xF) | (on_5lut ? BEL_6LUT : BEL_5LUT))));
        bool fits = same_position && !driven_here && (on_5lut || main_ff) && !(on_5lut && pin == id_A6);
        if (fits && other != nullptr) {
            auto ot = get_tags(other);
            std::set<NetInfo *> nets;
            for (int k = 0; k < ot->lut.input_count; k++)
                if (ot->lut.input_sigs[k] != nullptr &&
                    ot->lut.input_sigs[k]->name != ctx->id("$PACKER_VCC_NET"))
                    nets.insert(ot->lut.input_sigs[k]);
            nets.insert(d);
            fits = !ot->lut.is_memory && !ot->lut.is_srl && ot->lut.output_count <= 1 && int(nets.size()) <= 5 &&
                   pin != id_A6;
        }
        if (!fits) {
            ref_skipped++;
            continue;
        }
        passes.push_back({ff, lb, pin});
        passed.insert(ff->name);
        ref_made++;
    }
    if (ff_o5_pass) {
        o5_pass_wanted.clear();
        o5_pass_record = true;
        for (int t = 0; t < int(tile_status.size()); t++) {
            auto &ts = tile_status.at(t);
            if (!ts.lts)
                continue;
            for (auto &e : ts.lts->eights)
                e.dirty = true;
            BelId probe;
            probe.tile = t;
            probe.index = 0;
            xc7_logic_tile_valid(bel_tile_type(probe), *ts.lts);
        }
        o5_pass_record = false;
        for (CellInfo *ff : o5_pass_wanted) {
            if (passed.count(ff->name))
                continue;
            Loc l = ctx->getBelLocation(ff->bel);
            BelId l5bel = ctx->getBelByLocation(Loc(l.x, l.y, (l.z & ~0xF) | BEL_5LUT));
            BelId l6bel = ctx->getBelByLocation(Loc(l.x, l.y, (l.z & ~0xF) | BEL_6LUT));
            const bool main_ff = (l.z & 0xF) == BEL_FF;
            const bool l5_free = l5bel != BelId() && ctx->getBoundBelCell(l5bel) == nullptr;
            const bool l6_free = main_ff && l6bel != BelId() && ctx->getBoundBelCell(l6bel) == nullptr;
            bool claimed5 = false, claimed6 = false;
            for (auto &p : passes) {
                claimed5 |= p.bel == l5bel;
                claimed6 |= p.bel == l6bel;
            }
            // the 5LUT, or with it in use the main FF's 6LUT (O6 -> xFFMUX)
            BelId b = (l5_free && !claimed5) ? l5bel : (l6_free && !claimed6) ? l6bel : BelId();
            if (b == BelId())
                continue;
            passes.push_back({ff, b, id_A1});
            passed.insert(ff->name);
        }
    }
    int made = 0;
    std::vector<std::pair<IdString, BelId>> to_bind;
    for (auto &p : passes) {
        CellInfo *ff = p.ff;
        NetInfo *d = ff->getPort(id_D);
        IdString nn = ctx->idf("%s$o5pass", ff->name.c_str(ctx));
        NetInfo *out = ctx->createNet(nn);
        CellInfo *buf = ctx->createCell(nn, id_SLICE_LUTX);
        const bool d_is_constant =
                d != nullptr && (d->name == ctx->id("$PACKER_GND_NET") || d->name == ctx->id("$PACKER_VCC_NET"));
        buf->addOutput(id_O6);
        buf->attrs[id_X_ORIG_TYPE] = std::string("LUT1");
        buf->attrs[ctx->id("X_ORIG_PORT_O6")] = std::string("O");
        ff->disconnectPort(id_D);
        if (d_is_constant) {
            // no pin: the LUT's every bit the constant
            buf->params[id_INIT] = Property(d->name == ctx->id("$PACKER_VCC_NET") ? 3 : 0, 2);
        } else {
            buf->addInput(p.pin);
            buf->params[id_INIT] = Property(2, 2);
            buf->attrs[ctx->idf("X_ORIG_PORT_%s", p.pin.c_str(ctx))] = std::string("I0");
            buf->connectPort(p.pin, d);
            if (ff->attrs.count(ctx->id("X_LUT_PIN_REF")))
                buf->attrs[ctx->id("X_LUT_PIN_REF")] = p.pin.str(ctx);
        }
        buf->connectPort(id_O6, out);
        ff->connectPort(id_D, out);
        to_bind.emplace_back(nn, p.bel);
        ++made;
    }
    (void)ports;
    if (made) {
        ctx->assignArchInfo(); // the new cells' flat indices, which their tags are found by
        assign_cell_tags();
        for (auto &tb : to_bind)
            ctx->bindBel(tb.second, ctx->cells.at(tb.first).get(), STRENGTH_LOCKED);
    }
    log_info("ff-o5-pass: %d flip-flops fed through their position's 5LUT or 6LUT (%d as the reference has them, %d "
             "of its passes not taken)\n",
             made, ref_made, ref_skipped);
}

void XilinxImpl::fixup_placement()
{
    log_info("Running post-placement legalisation...\n");
    insert_ff_o5_passes();
    for (auto &ts : tile_status) {
        if (!ts.lts)
            continue;
        auto &lt = *(ts.lts);
        for (int z = 0; z < 8; z++) {
            // Fixup LUT connectivity - applies whenever a LUT5 is used
            CellInfo *lut5 = lt.cells[z << 4 | BEL_5LUT];
            if (!lut5)
                continue;
            auto l5_tags = get_tags(lut5);
            dict<IdString, std::vector<int>> lut5Inputs, lut6Inputs;
            for (int i = 0; i < l5_tags->lut.input_count; i++)
                if (l5_tags->lut.input_sigs[i])
                    lut5Inputs[l5_tags->lut.input_sigs[i]->name].push_back(i);
            CellInfo *lut6 = lt.cells[z << 4 | BEL_6LUT];
            if (lut6) {
                auto l6_tags = get_tags(lut6);
                for (int i = 0; i < l6_tags->lut.input_count; i++)
                    if (l6_tags->lut.input_sigs[i])
                        lut6Inputs[l6_tags->lut.input_sigs[i]->name].push_back(i);
            }
            if (l5_tags->lut.is_memory || l5_tags->lut.is_srl) {
                if (lut6) {
                    if (!lut6->ports.count(id_A6)) {
                        lut6->addInput(id_A6);
                    }
                    // A6 high for the fractured LUT; a 6LUT SRL16 has it so already
                    NetInfo *vcc = ctx->nets.at(ctx->id("$PACKER_VCC_NET")).get();
                    NetInfo *a6 = lut6->getPort(id_A6);
                    if (a6 != nullptr && a6 != vcc)
                        log_error("LUT '%s' in the 6LUT beside the LUT-RAM/SRL '%s' uses A6, which must be high\n",
                                  ctx->nameOf(lut6), ctx->nameOf(lut5));
                    if (a6 == nullptr)
                        lut6->connectPort(id_A6, vcc);
                }
                continue;
            }
            std::set<IdString> uniqueInputs;
            for (auto i5 : lut5Inputs)
                uniqueInputs.insert(i5.first);
            for (auto i6 : lut6Inputs)
                uniqueInputs.insert(i6.first);
            if (uniqueInputs.size() > 5) {
                std::string l;
                for (auto i : uniqueInputs)
                    l += " " + i.str(ctx);
                log_warning("fixup: %s (5LUT) and %s (6LUT) need %d pins:%s\n", ctx->nameOf(lut5),
                            lut6 ? ctx->nameOf(lut6) : "-", int(uniqueInputs.size()), l.c_str());
            }
            // Disconnect LUT inputs, and re-connect them to not overlap
            IdString ports[6] = {id_A1, id_A2, id_A3, id_A4, id_A5, id_A6};
            for (auto p : ports) {
                lut5->disconnectPort(p);
                lut5->attrs.erase(ctx->idf("X_ORIG_PORT_%s", p.c_str(ctx)));
                if (lut6) {
                    lut6->attrs.erase(ctx->idf("X_ORIG_PORT_%s", p.c_str(ctx)));
                    lut6->disconnectPort(p);
                }
            }
            int index = 0;
            for (auto i : uniqueInputs) {
                if (lut5Inputs.count(i)) {
                    if (!lut5->ports.count(ports[index])) {
                        lut5->ports[ports[index]].name = ports[index];
                        lut5->ports[ports[index]].type = PORT_IN;
                    }
                    lut5->connectPort(ports[index], ctx->nets.at(i).get());
                    lut5->attrs[ctx->idf("X_ORIG_PORT_%s", ports[index].c_str(ctx))] = std::string("");
                    bool first = true;
                    for (auto inp : lut5Inputs[i]) {
                        lut5->attrs[ctx->idf("X_ORIG_PORT_%s", ports[index].c_str(ctx))].str +=
                                (first ? "I" : " I") + std::to_string(inp);
                        first = false;
                    }
                }
                if (lut6 && lut6Inputs.count(i)) {
                    if (!lut6->ports.count(ports[index])) {
                        lut6->ports[ports[index]].name = ports[index];
                        lut6->ports[ports[index]].type = PORT_IN;
                    }
                    lut6->connectPort(ports[index], ctx->nets.at(i).get());

                    lut6->attrs[ctx->idf("X_ORIG_PORT_%s", ports[index].c_str(ctx))] = std::string("");
                    bool first = true;
                    for (auto inp : lut6Inputs[i]) {
                        lut6->attrs[ctx->idf("X_ORIG_PORT_%s", ports[index].c_str(ctx))].str +=
                                (first ? "I" : " I") + std::to_string(inp);
                        first = false;
                    }
                }
                ++index;
            }
            lut5->renamePort(id_O6, id_O5);
            lut5->attrs.erase(id_X_ORIG_PORT_O6);
            lut5->attrs[id_X_ORIG_PORT_O5] = std::string("O");

            if (lut6) {
                if (!lut6->ports.count(id_A6)) {
                    lut6->addInput(id_A6);
                }
                lut6->connectPort(id_A6, ctx->nets.at(ctx->id("$PACKER_VCC_NET")).get());
            }
        }
    }
    for (auto &cell : ctx->cells) {
        CellInfo *ci = cell.second.get();
        if (ci->type == id_PS7_PS7) {
            log_info("Tieing unused PS7 inputs to constants...\n");
            for (IdString pname : ctx->getBelPins(ci->bel)) {
                if (ci->ports.count(pname) && ci->ports.at(pname).net != nullptr &&
                    ci->ports.at(pname).net->driver.cell != nullptr)
                    continue;
                if (ctx->getBelPinType(ci->bel, pname) != PORT_IN)
                    continue;
                std::string name = pname.str(ctx);
                if (name.find("_PAD_") != std::string::npos)
                    continue;
                if (boost::starts_with(name, "TEST") || boost::starts_with(name, "DEBUGSELECT") ||
                    boost::starts_with(name, "MIO") || boost::starts_with(name, "DDR"))
                    continue;
                bool constval = false;
                ci->ports[pname].name = pname;
                ci->ports[pname].type = PORT_IN;
                if (ci->ports[pname].net != nullptr) {
                    ci->disconnectPort(pname);
                    ci->attrs.erase(ctx->idf("X_ORIG_PORT_", name.c_str()));
                }
                ci->connectPort(pname,
                                ctx->nets.at(constval ? ctx->id("$PACKER_VCC_NET") : ctx->id("$PACKER_GND_NET")).get());
            }
        }
    }
}

void XilinxImpl::fixup_routing()
{
    log_info("Running post-routing legalisation...\n");
    /*
     * Convert LUT permutation into correct physical connections (i.e. effectively eliminating the permutation pips),
     * then specifying the permutation as a new physical-to-logical mapping using X_ORIG_PORT. This keeps RapidWright
     * and Vivado happy, preserving the original logical netlist
     */
    dict<int, std::vector<int>> used_perm_pips; // tile -> [extra_data] for LUT perm pips

    for (auto &net : ctx->nets) {
        NetInfo *ni = net.second.get();
        for (auto &wire : ni->wires) {
            PipId pip = wire.second.pip;
            if (pip == PipId())
                continue;
            auto &pd = chip_pip_info(ctx->chip_info, pip);
            if (pd.flags != PIP_LUT_PERMUTATION)
                continue;
            const auto &extra_data = *reinterpret_cast<const XlnxPipExtraDataPOD *>(pd.extra_data.get());
            used_perm_pips[pip.tile].push_back(extra_data.pip_config);
        }
    }

    for (size_t ti = 0; ti < tile_status.size(); ti++) {
        if (!used_perm_pips.count(int(ti)))
            continue;
        auto &ts = tile_status.at(ti);
        if (!ts.lts)
            continue;

        auto &lt = *ts.lts;
        for (int z = 0; z < 8; z++) {
            CellInfo *lut5 = lt.cells[z << 4 | BEL_5LUT];
            CellInfo *lut6 = lt.cells[z << 4 | BEL_6LUT];
            if (lut5 == nullptr && lut6 == nullptr)
                continue;
            auto &pp = used_perm_pips.at(ti);
            // from -> to
            dict<IdString, std::vector<IdString>> new_connections;
            IdString ports[6] = {id_A1, id_A2, id_A3, id_A4, id_A5, id_A6};
            for (auto pip : pp) {
                if (((pip >> 8) & 0xF) != z)
                    continue;
                new_connections[ports[(pip >> 4) & 0xF]].push_back(ports[pip & 0xF]);
            }
            dict<IdString, NetInfo *> orig_nets, orig_nets_l6, orig_nets_l5;
            dict<IdString, std::string> orig_ports_l6, orig_ports_l5;
            for (int i = 0; i < 6; i++) {
                NetInfo *l6net = lut6 ? lut6->getPort(ports[i]) : nullptr;
                NetInfo *l5net = lut5 ? lut5->getPort(ports[i]) : nullptr;
                orig_nets[ports[i]] = (l6net ? l6net : l5net);
                orig_nets_l6[ports[i]] = l6net;
                orig_nets_l5[ports[i]] = l5net;
                if (lut6)
                    orig_ports_l6[ports[i]] =
                            str_or_default(lut6->attrs, ctx->idf("X_ORIG_PORT_%s", ports[i].c_str(ctx)));
                if (lut5)
                    orig_ports_l5[ports[i]] =
                            str_or_default(lut5->attrs, ctx->idf("X_ORIG_PORT_%s", ports[i].c_str(ctx)));
            }
            for (auto &nc : new_connections) {
                if (lut6)
                    lut6->disconnectPort(nc.first);
                if (lut5)
                    lut5->disconnectPort(nc.first);
                for (auto &dst : nc.second) {
                    if (lut6)
                        lut6->disconnectPort(dst);
                    if (lut5)
                        lut5->disconnectPort(dst);
                }
            }
            for (int i = 0; i < 6; i++) {
                if (lut6)
                    lut6->attrs.erase(ctx->idf("X_ORIG_PORT_%s", ports[i].c_str(ctx)));
                if (lut5)
                    lut5->attrs.erase(ctx->idf("X_ORIG_PORT_%s", ports[i].c_str(ctx)));
            }
            for (int i = 0; i < 6; i++) {
                auto p = ports[i];
                if (!new_connections.count(p) || new_connections.at(p).empty())
                    continue;
                // only on a LUT that read the pin: the pair shares its physical pins, but a pin its partner alone
                // reads is no input of this LUT (a false timing arc, a loop through a constant feed-through)
                if (lut6 && orig_nets_l6[new_connections.at(p).front()] != nullptr) {
                    if (!lut6->ports.count(p)) {
                        lut6->addInput(p);
                    }
                    lut6->connectPort(p, orig_nets[new_connections.at(p).front()]);
                    lut6->attrs[ctx->idf("X_ORIG_PORT_%s", p.c_str(ctx))] = std::string("");
                    auto &orig_attr = lut6->attrs[ctx->idf("X_ORIG_PORT_%s", p.c_str(ctx))].str;
                    // the logical inputs of every pin permuted onto this one; a pin this LUT does not read (its
                    // partner's) has none, and must not leave an empty name in the list
                    for (auto &nc : new_connections.at(p)) {
                        const std::string &name = orig_ports_l6[nc];
                        if (name.empty())
                            continue;
                        orig_attr += (orig_attr.empty() ? "" : " ") + name;
                    }
                    if (orig_attr.empty())
                        lut6->attrs.erase(ctx->idf("X_ORIG_PORT_%s", p.c_str(ctx)));
                }
                if (lut5 && orig_nets_l5[new_connections.at(p).front()] != nullptr) {
                    if (!lut5->ports.count(p)) {
                        lut5->addInput(p);
                    }
                    lut5->connectPort(p, orig_nets[new_connections.at(p).front()]);
                    lut5->attrs[ctx->idf("X_ORIG_PORT_%s", p.c_str(ctx))] = std::string("");
                    auto &orig_attr = lut5->attrs[ctx->idf("X_ORIG_PORT_%s", p.c_str(ctx))].str;
                    // the logical inputs of every pin permuted onto this one; a pin this LUT does not read (its
                    // partner's) has none, and must not leave an empty name in the list
                    for (auto &nc : new_connections.at(p)) {
                        const std::string &name = orig_ports_l5[nc];
                        if (name.empty())
                            continue;
                        orig_attr += (orig_attr.empty() ? "" : " ") + name;
                    }
                    if (orig_attr.empty())
                        lut5->attrs.erase(ctx->idf("X_ORIG_PORT_%s", p.c_str(ctx)));
                }
            }
        }
    }

    /*
     * Keep each net's route consistent with the remapping above. A used permutation pip runs from physical pin j's tile wire
     * to logical pin i's site wire; the LUT port is now physical pin j, so the route must end at j's site wire, or
     * Context::getNetinfoRouteDelay cannot walk from the sink back to the source and STA and the SDF fall back to
     * predictArcDelay (an estimate) for every permuted LUT input. Replace each non-identity permutation pip with the identity
     * pip from the same tile wire: same physical pin, so the same timing class, and FASM writes no permutation pips.
     * Unbind all first: two nets can swap pins, and each new end is the other's old one.
     */
    {
        std::vector<std::pair<NetInfo *, std::pair<PipId, PlaceStrength>>> swaps;
        for (auto &net : ctx->nets) {
            NetInfo *ni = net.second.get();
            for (auto &wire : ni->wires) {
                PipId pip = wire.second.pip;
                const bool no_pip = pip == PipId();
                if (no_pip)
                    continue;
                auto &pd = chip_pip_info(ctx->chip_info, pip);
                const bool not_permutation = pd.flags != PIP_LUT_PERMUTATION;
                if (not_permutation)
                    continue;
                int cfg = reinterpret_cast<const XlnxPipExtraDataPOD *>(pd.extra_data.get())->pip_config;
                const bool already_identity = ((cfg >> 4) & 0xF) == (cfg & 0xF);
                if (already_identity)
                    continue;
                swaps.push_back({ni, {pip, wire.second.strength}});
            }
        }
        int unmatched = 0;
        struct Rebind
        {
            NetInfo *net;
            PipId old_pip, new_pip;
            PlaceStrength strength;
        };
        std::vector<Rebind> binds;
        for (auto &s : swaps) {
            PipId pip = s.second.first;
            int cfg = reinterpret_cast<const XlnxPipExtraDataPOD *>(chip_pip_info(ctx->chip_info, pip).extra_data.get())
                              ->pip_config;
            PipId ident;
            for (PipId p : ctx->getPipsDownhill(ctx->getPipSrcWire(pip))) {
                auto &qd = chip_pip_info(ctx->chip_info, p);
                const bool not_permutation = qd.flags != PIP_LUT_PERMUTATION;
                if (not_permutation)
                    continue;
                int qc = reinterpret_cast<const XlnxPipExtraDataPOD *>(qd.extra_data.get())->pip_config;
                const bool is_identity_of_same_pin = (qc >> 8) == (cfg >> 8) &&
                                                     ((qc >> 4) & 0xF) == ((cfg >> 4) & 0xF) &&
                                                     (qc & 0xF) == ((cfg >> 4) & 0xF);
                if (is_identity_of_same_pin) {
                    ident = p;
                    break;
                }
            }
            const bool no_identity = ident == PipId();
            if (no_identity) {
                unmatched++;
                continue;
            }
            binds.push_back({s.first, pip, ident, s.second.second});
        }
        for (auto &b : binds) // all old ends free before any new one is taken
            ctx->unbindPip(b.old_pip);
        // One physical pin can feed several logical pins of the same LUTs (a net on two inputs): its permutation pips then share
        // one identity pip, which the net may also hold already (one of the logical pins was the physical one). Bind it once.
        int shared = 0, conflict = 0;
        for (auto &b : binds) {
            NetInfo *pn = ctx->getBoundPipNet(b.new_pip);
            const bool net_holds_it_already = pn == b.net;
            if (net_holds_it_already) {
                shared++;
                continue;
            }
            NetInfo *wn = ctx->getBoundWireNet(ctx->getPipDstWire(b.new_pip));
            const bool held_by_another_net = pn != nullptr || wn != nullptr;
            if (held_by_another_net) {
                conflict++;
                log_warning("permuted LUT input of net '%s': identity pip %s is held by net '%s', not re-bound\n",
                            b.net->name.c_str(ctx), ctx->nameOfPip(b.new_pip), (pn ? pn : wn)->name.c_str(ctx));
                // The old pip was unbound above; put it back so the input keeps a route (timed as an estimate, as
                // before this block), unless an identity pip bound earlier in this loop took its wire.
                const bool old_end_is_free = ctx->getBoundPipNet(b.old_pip) == nullptr &&
                                             ctx->getBoundWireNet(ctx->getPipDstWire(b.old_pip)) == nullptr;
                if (old_end_is_free)
                    ctx->bindPip(b.old_pip, b.net, b.strength);
                continue;
            }
            ctx->bindPip(b.new_pip, b.net, b.strength);
        }
        // Every swapped input was moved to its physical pin above, re-bound or not, so the timing is analysed again
        // after this whenever there was one: an input left on its old pip is timed as an estimate from here on.
        lut_perm_remapped = int(swaps.size());
        log_info("    %d permuted LUT inputs re-bound to the identity pip of their physical pin (%d without one, %d sharing "
                 "one, %d held by another net)\n",
                 int(binds.size()), unmatched, shared, conflict);
    }

    /*
     * Legalise route through OSERDESE3s
     */
    for (auto &cell : ctx->cells) {
        CellInfo *ci = cell.second.get();
        if (ci->type == id_OSERDESE3) {
            if (ci->getPort(id_T_OUT) != nullptr)
                continue;
            ci->params[id_OSERDES_T_BYPASS] = std::string("TRUE");
        }
    }
}

NEXTPNR_NAMESPACE_END

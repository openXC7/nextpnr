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

// A 6-LUT and a main flip-flop have a slice pin of their own. A 5-LUT, a 5FF, an F7 or F8 mux and the carry's sum and
// carry bits leave by their position's output mux (AMUX to DMUX), and the A LUT's shift-out by position D's, which
// costs up to 0.2 ns more on an artix7 -1. The router pays it on the OUTMUX pip; this is the same figure, read from the
// same pip, for the placer's estimate.

#include "extra_data.h"
#include "xilinx.h"

#define HIMBAECHEL_CONSTIDS "uarch/xilinx/constids.inc"
#include "himbaechel_constids.h"

NEXTPNR_NAMESPACE_BEGIN

namespace {
// The bels that leave by the output mux, in the order of om_delay's columns
enum OutputMuxSource
{
    OM_5LUT,
    OM_5FF,
    OM_F7,
    OM_F8,
    OM_SUM,
    OM_CARRY,
    OM_SHIFT_OUT,
    OM_COUNT
};

bool ends_with(const std::string &s, const char *suffix)
{
    const std::string tail(suffix);
    return s.size() >= tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0;
}
} // namespace

// Which position's (0 to 7, A to D of each slice) output mux a bel pin leaves by, and as what; -1 for one with its own
// pin
int XilinxImpl::output_mux_index(int z, IdString pin) const
{
    static const IdString sums[4] = {id_O0, id_O1, id_O2, id_O3};
    static const IdString carries[4] = {id_CO0, id_CO1, id_CO2, id_CO3};
    const int position = z >> 4;
    switch (z & 0xF) {
    case BEL_6LUT: {
        // MC31 of the B, C and D LUTs only feeds the shift register below, inside the slice
        const bool is_the_a_luts_shift_out = pin == id_MC31 && position % 4 == 0;
        return is_the_a_luts_shift_out ? (position + 3) * OM_COUNT + OM_SHIFT_OUT : -1;
    }
    case BEL_5LUT:
        return position * OM_COUNT + OM_5LUT;
    case BEL_FF2:
        return position * OM_COUNT + OM_5FF;
    case BEL_F7MUX:
        return position * OM_COUNT + OM_F7;
    case BEL_F8MUX: // numbered with position A, leaves by BMUX
        return (position + 1) * OM_COUNT + OM_F8;
    case BEL_CARRY4:
        for (int i = 0; i < 4; i++) {
            const bool is_sum = pin == sums[i];
            if (is_sum)
                return (position + i) * OM_COUNT + OM_SUM;
            const bool is_carry = pin == carries[i];
            if (is_carry)
                return (position + i) * OM_COUNT + OM_CARRY;
        }
        return -1;
    default:
        return -1;
    }
}

// The delay of the site pip out of a bel pin whose bel's name ends like this (OUTMUX, or the 6-LUT's AUSED); -1 without
// one
delay_t XilinxImpl::site_exit_delay(BelId bel, IdString pin, const char *exit) const
{
    const WireId wire = ctx->getBelPinWire(bel, pin);
    const bool has_no_wire = wire == WireId();
    if (has_no_wire)
        return -1;
    for (PipId pip : ctx->getPipsDownhill(wire)) {
        const auto &data = chip_pip_info(ctx->chip_info, pip);
        const bool is_site_pip = PipClass(data.flags) == PipClass::PIP_SITE_INTERNAL;
        if (!is_site_pip)
            continue;
        const auto &extra = *reinterpret_cast<const XlnxPipExtraDataPOD *>(data.extra_data.get());
        const bool is_the_exit = ends_with(IdString(extra.bel_name).str(ctx), exit);
        if (is_the_exit)
            return ctx->getPipDelay(pip).maxDelay();
    }
    return -1;
}

// Fill om_delay from the chipdb: per tile type with slices, position and source, what the output mux adds to the way
// out of a 6-LUT.
void XilinxImpl::init_output_mux_delays()
{
    om_delay.clear();
    om_delay.resize(ctx->chip_info->tile_types.ssize());
    for (int tile = 0; tile < ctx->chip_info->tile_insts.ssize(); tile++) {
        std::vector<delay_t> &delays = om_delay.at(ctx->chip_info->tile_insts[tile].type);
        const int bel_count = chip_tile_info(ctx->chip_info, tile).bels.ssize();
        const bool nothing_to_read = !delays.empty() || bel_count == 0 || !is_logic_tile(BelId(tile, 0));
        if (nothing_to_read)
            continue;
        delays.assign(8 * OM_COUNT, 0);
        Loc a6lut(0, 0, BEL_6LUT);
        tile_xy(ctx->chip_info, tile, a6lut.x, a6lut.y);
        const delay_t own_pin = std::max<delay_t>(0, site_exit_delay(ctx->getBelByLocation(a6lut), id_O6, "USED"));
        for (int i = 0; i < bel_count; i++) {
            const BelId bel(tile, i);
            const int z = ctx->getBelLocation(bel).z;
            for (IdString pin : ctx->getBelPins(bel)) {
                const int index = output_mux_index(z, pin);
                const bool leaves_by_the_mux = index != -1 && ctx->getBelPinType(bel, pin) == PORT_OUT;
                if (leaves_by_the_mux)
                    delays.at(index) = std::max<delay_t>(0, site_exit_delay(bel, pin, "OUTMUX") - own_pin);
            }
        }
    }
}

// What a connection pays at its driver for leaving by the output mux: nothing from a bel with its own pin, nor inside
// the slice, where a flip-flop takes its position's outputs, the carry its 5-LUTs and the F8 mux its F7s.
delay_t XilinxImpl::output_mux_delay(Loc src_loc, IdString src_pin, Loc dst_loc, IdString dst_pin) const
{
    const int index = output_mux_index(src_loc.z, src_pin);
    const bool nothing_to_add = index == -1 || om_delay.empty();
    if (nothing_to_add)
        return 0;
    const std::vector<delay_t> &delays =
            om_delay.at(ctx->chip_info->tile_insts[tile_by_xy(ctx->chip_info, src_loc.x, src_loc.y)].type);
    const bool not_a_slice = delays.empty();
    if (not_a_slice)
        return 0;
    const bool same_slice = src_loc.x == dst_loc.x && src_loc.y == dst_loc.y && (src_loc.z >> 6) == (dst_loc.z >> 6);
    if (same_slice) {
        const int source = index % OM_COUNT, dst_bel = dst_loc.z & 0xF;
        const bool own_position_d = dst_pin == id_D && (dst_loc.z >> 4) == index / OM_COUNT;
        const bool into_ff = own_position_d && dst_bel == BEL_FF && source != OM_5FF;
        const bool into_5ff = own_position_d && dst_bel == BEL_FF2 && source == OM_5LUT;
        const bool into_carry = dst_bel == BEL_CARRY4 && source == OM_5LUT;
        const bool into_f8 = dst_bel == BEL_F8MUX && source == OM_F7;
        const bool stays_inside = into_ff || into_5ff || into_carry || into_f8;
        if (stays_inside)
            return 0;
    }
    return delays.at(index);
}

NEXTPNR_NAMESPACE_END

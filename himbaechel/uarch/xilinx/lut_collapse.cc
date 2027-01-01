/*
 *  nextpnr -- Next Generation Place and Route
 *
 *  Post-placement timing-driven critical-path LUT collapsing (-o lut-collapse).
 *
 *  Synthesis maps logic before placement and often leaves chains of small LUTs
 *  (LUT2/LUT3/LUT4/LUT5) on shared prefix trees or control cones where adjacent
 *  stages have <= 6 distinct inputs in union.  When post-place WNS is negative,
 *  this pass absorbs a critical predecessor LUT_A directly into its critical
 *  successor LUT_B via exact 64-bit truth-table composition whenever the union
 *  of distinct inputs fits in a single 6-input LUT (<= 6 nets) and the collapse
 *  strictly improves predicted arrival time while keeping every affected slice
 *  legal.  If LUT_A has other fanout, it remains intact for those readers; if
 *  LUT_A becomes unused and free-standing, it is removed.
 *
 *  Permission to use, copy, modify, and/or distribute this software for any
 *  purpose with or without fee is hereby granted, provided that the above
 *  copyright notice and this permission notice appear in all copies.
 */

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <limits>
#include <sstream>
#include <string>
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

constexpr delay_t NO_TIME = std::numeric_limits<delay_t>::max();
constexpr delay_t TARGET_SLACK_PS = 2600; // collapse critical & deep tiny-LUT chains (covers RC/fanout gap)
constexpr delay_t GENERAL_SLACK_PS = 1800; // general <= 6-input LUT collapses
constexpr delay_t BYPASS_SLACK_PS = 1500;  // disjunctive late-signal bypass on critical cones
constexpr delay_t SHANNON_SLACK_PS = 500;  // 2-stage Shannon bypass (3-4 helper LUTs) on failing/tight cones
constexpr delay_t SHANNON_LIGHT_SLACK_PS = 750; // 2-stage Shannon bypass (<= 2 helper LUTs) covering RC gap
constexpr delay_t MIN_GAIN_PS = 120;     // require at least 120 ps arrival reduction
constexpr delay_t BYPASS_MIN_GAIN_PS = 150; // require >= 150 ps apples-to-apples gain for new-LUT bypass
constexpr delay_t SHANNON_MIN_GAIN_PS = 200; // require >= 200 ps gain for 2-stage Shannon bypass
constexpr delay_t LUT_TO_LUT_MIN_PS = 350;  // realistic same-tile LUT->LUT switchbox turnaround
constexpr int MAX_COLLAPSES_PER_ROUND = 384;
constexpr int MAX_BYPASS_NEW_LUTS = 64;
constexpr int RELOC_RADIUS = 3;
constexpr int BYPASS_PLACE_RADIUS = 6;

struct LutFn
{
    int n_in = 0;
    NetInfo *inputs[6] = {};
    uint64_t tt = 0; // bit m = output when inputs[k] == ((m >> k) & 1)
};

// Extract the exact Boolean function of a plain SLICE_LUTX as a function of its connected A1..A6 nets.
bool extract_lut_fn(Context *ctx, CellInfo *ci, LutFn &fn)
{
    if (ci == nullptr || ci->type != id_SLICE_LUTX)
        return false;
    if (ci->attrs.count(id_X_LUT_AS_SRL) || ci->attrs.count(id_X_LUT_AS_DRAM))
        return false;
    // Must be a single-output O6 LUT
    NetInfo *o6 = ci->getPort(id_O6);
    if (o6 == nullptr)
        return false;
    for (const auto &p : ci->ports)
        if (p.second.type == PORT_OUT && p.first != id_O6 && p.second.net != nullptr)
            return false;

    std::string orig_type = str_or_default(ci->attrs, id_X_ORIG_TYPE, "");
    if (orig_type.size() != 4 || orig_type.compare(0, 3, "LUT") != 0 || orig_type[3] < '1' || orig_type[3] > '6')
        return false;
    const int log_n = orig_type[3] - '0';
    const int init_len = 1 << log_n;
    Property init = get_or_default(ci->params, id_INIT, Property()).extract(0, init_len);

    static const IdString phys_pins[6] = {id_A1, id_A2, id_A3, id_A4, id_A5, id_A6};
    fn = LutFn();
    uint8_t phys_log_mask[6] = {};
    uint8_t covered_log_bits = 0;

    for (int k = 0; k < 6; k++) {
        NetInfo *net = ci->getPort(phys_pins[k]);
        const IdString attr_id = ctx->idf("X_ORIG_PORT_A%d", k + 1);
        auto ait = ci->attrs.find(attr_id);
        if (net == nullptr) {
            if (ait != ci->attrs.end() && !ait->second.as_string().empty())
                return false;
            continue;
        }
        if (ait == ci->attrs.end())
            return false;
        std::string orig = ait->second.as_string();
        std::istringstream iss(orig);
        std::string tok;
        uint8_t mask = 0;
        while (iss >> tok) {
            if (tok.size() != 2 || tok[0] != 'I' || tok[1] < '0' || tok[1] >= ('0' + log_n))
                return false;
            mask |= uint8_t(1u << (tok[1] - '0'));
        }
        if (mask == 0)
            return false;
        // Deduplicate if two physical pins somehow carry the same net
        int slot = -1;
        for (int j = 0; j < fn.n_in; j++)
            if (fn.inputs[j] == net) {
                slot = j;
                break;
            }
        if (slot < 0) {
            if (fn.n_in >= 6)
                return false;
            slot = fn.n_in++;
            fn.inputs[slot] = net;
        }
        phys_log_mask[slot] |= mask;
        covered_log_bits |= mask;
    }
    if (fn.n_in == 0 || covered_log_bits != uint8_t((1u << log_n) - 1))
        return false;

    const int n_rows = 1 << fn.n_in;
    fn.tt = 0;
    for (int m = 0; m < n_rows; m++) {
        int log_idx = 0;
        for (int s = 0; s < fn.n_in; s++)
            if ((m >> s) & 1)
                log_idx |= phys_log_mask[s];
        if (init.str.at(log_idx) == Property::S1)
            fn.tt |= (uint64_t(1) << m);
    }
    return true;
}

// Compose fn_a (driving net_a) into fn_b. Returns false if the reduced union exceeds 6 inputs
// or collapses to a constant (0 inputs).
bool compose_luts(const LutFn &fn_a, const NetInfo *net_a, const LutFn &fn_b, LutFn &out)
{
    NetInfo *u[12] = {};
    int nu = 0;
    auto find_or_add = [&](NetInfo *n) -> int {
        for (int i = 0; i < nu; i++)
            if (u[i] == n)
                return i;
        u[nu] = n;
        return nu++;
    };

    int b_map[6] = {};
    bool found_a = false;
    for (int i = 0; i < fn_b.n_in; i++) {
        if (fn_b.inputs[i] == net_a) {
            b_map[i] = -1;
            found_a = true;
        } else {
            b_map[i] = find_or_add(fn_b.inputs[i]);
        }
    }
    if (!found_a)
        return false;

    int a_map[6] = {};
    for (int i = 0; i < fn_a.n_in; i++)
        a_map[i] = find_or_add(fn_a.inputs[i]);

    if (nu > 6 || nu == 0)
        return false;

    const int n_rows = 1 << nu;
    uint64_t tt = 0;
    for (int m = 0; m < n_rows; m++) {
        int a_idx = 0;
        for (int i = 0; i < fn_a.n_in; i++)
            if ((m >> a_map[i]) & 1)
                a_idx |= (1 << i);
        const int a_val = int((fn_a.tt >> a_idx) & 1u);

        int b_idx = 0;
        for (int i = 0; i < fn_b.n_in; i++) {
            const int bit = (b_map[i] < 0) ? a_val : ((m >> b_map[i]) & 1);
            if (bit)
                b_idx |= (1 << i);
        }
        if ((fn_b.tt >> b_idx) & 1u)
            tt |= (uint64_t(1) << m);
    }

    // Eliminate any support variables that became redundant after composition
    int keep_idx[6] = {};
    int nk = 0;
    for (int v = 0; v < nu; v++) {
        bool depends = false;
        const int step = 1 << v;
        for (int m = 0; m < n_rows; m++) {
            if (m & step)
                continue;
            if (((tt >> m) & 1u) != ((tt >> (m | step)) & 1u)) {
                depends = true;
                break;
            }
        }
        if (depends)
            keep_idx[nk++] = v;
    }
    if (nk == 0 || nk > 6)
        return false;

    out = LutFn();
    out.n_in = nk;
    for (int i = 0; i < nk; i++)
        out.inputs[i] = u[keep_idx[i]];
    const int k_rows = 1 << nk;
    for (int km = 0; km < k_rows; km++) {
        int full_m = 0;
        for (int i = 0; i < nk; i++)
            if ((km >> i) & 1)
                full_m |= (1 << keep_idx[i]);
        if ((tt >> full_m) & 1u)
            out.tt |= (uint64_t(1) << km);
    }
    return true;
}

// Exact Ashenhurst/Curtis 1-variable disjunctive decomposition of fn_a around input index late_idx:
// checks if fn_a(x, rest) == op(x, R(rest)) for some 2-input op and remainder function R(rest).
// If so, writes R(rest) into fn_r (reduced to active support) and returns c0, c1 such that
// fn_a(x, r_val) == (((r_val ? c1 : c0) >> x) & 1).
bool decompose_late_input(const LutFn &fn_a, int late_idx, LutFn &fn_r, int &c0_out, int &c1_out)
{
    if (fn_a.n_in < 2 || fn_a.n_in > 6 || late_idx < 0 || late_idx >= fn_a.n_in)
        return false;
    int rest_idx[5] = {};
    int nr = 0;
    for (int i = 0; i < fn_a.n_in; i++)
        if (i != late_idx)
            rest_idx[nr++] = i;
    const int n_rest_rows = 1 << nr;
    uint8_t codes[32] = {};
    uint8_t mask = 0;
    for (int rm = 0; rm < n_rest_rows; rm++) {
        int base_m = 0;
        for (int j = 0; j < nr; j++)
            if ((rm >> j) & 1)
                base_m |= (1 << rest_idx[j]);
        const int f0 = int((fn_a.tt >> base_m) & 1u);
        const int f1 = int((fn_a.tt >> (base_m | (1 << late_idx))) & 1u);
        const uint8_t code = uint8_t(f0 | (f1 << 1));
        codes[rm] = code;
        mask |= uint8_t(1u << code);
    }
    // Need exactly 2 distinct (f0, f1) pairs, and at least one pair must depend on x (not {00, 11})
    int pop = 0;
    int c0 = -1, c1 = -1;
    for (int b = 0; b < 4; b++) {
        if (mask & (1u << b)) {
            if (c0 < 0)
                c0 = b;
            else
                c1 = b;
            pop++;
        }
    }
    if (pop != 2 || (c0 == 0 && c1 == 3))
        return false;

    uint64_t r_tt = 0;
    for (int rm = 0; rm < n_rest_rows; rm++)
        if (codes[rm] == c1)
            r_tt |= (uint64_t(1) << rm);

    // Reduce any redundant support variables from R(rest)
    int keep[5] = {};
    int nk = 0;
    for (int v = 0; v < nr; v++) {
        bool dep = false;
        const int step = 1 << v;
        for (int rm = 0; rm < n_rest_rows; rm++) {
            if (rm & step)
                continue;
            if (((r_tt >> rm) & 1u) != ((r_tt >> (rm | step)) & 1u)) {
                dep = true;
                break;
            }
        }
        if (dep)
            keep[nk++] = v;
    }
    if (nk == 0 || nk > 5)
        return false;

    fn_r = LutFn();
    fn_r.n_in = nk;
    for (int i = 0; i < nk; i++)
        fn_r.inputs[i] = fn_a.inputs[rest_idx[keep[i]]];
    const int k_rows = 1 << nk;
    for (int km = 0; km < k_rows; km++) {
        int full_rm = 0;
        for (int i = 0; i < nk; i++)
            if ((km >> i) & 1)
                full_rm |= (1 << keep[i]);
        if ((r_tt >> full_rm) & 1u)
            fn_r.tt |= (uint64_t(1) << km);
    }
    c0_out = c0;
    c1_out = c1;
    return true;
}

// Compose op(late_net, r_net) into fn_b in place of net_a.
bool compose_bypass(const LutFn &fn_b, const NetInfo *net_a, NetInfo *late_net, NetInfo *r_net, int c0, int c1,
                    LutFn &out)
{
    NetInfo *u[8] = {};
    int nu = 0;
    auto find_or_add = [&](NetInfo *n) -> int {
        for (int i = 0; i < nu; i++)
            if (u[i] == n)
                return i;
        u[nu] = n;
        return nu++;
    };
    int b_map[6] = {};
    bool found_a = false;
    for (int i = 0; i < fn_b.n_in; i++) {
        if (fn_b.inputs[i] == net_a) {
            b_map[i] = -1;
            found_a = true;
        } else {
            b_map[i] = find_or_add(fn_b.inputs[i]);
        }
    }
    if (!found_a)
        return false;
    const int x_pos = find_or_add(late_net);
    const int r_pos = find_or_add(r_net);
    if (nu == 0 || nu > 6)
        return false;

    const int n_rows = 1 << nu;
    uint64_t tt = 0;
    for (int m = 0; m < n_rows; m++) {
        const int x_val = (m >> x_pos) & 1;
        const int r_val = (m >> r_pos) & 1;
        const int a_val = ((r_val ? c1 : c0) >> x_val) & 1;
        int b_idx = 0;
        for (int i = 0; i < fn_b.n_in; i++) {
            const int bit = (b_map[i] < 0) ? a_val : ((m >> b_map[i]) & 1);
            if (bit)
                b_idx |= (1 << i);
        }
        if ((fn_b.tt >> b_idx) & 1u)
            tt |= (uint64_t(1) << m);
    }

    int keep_idx[6] = {};
    int nk = 0;
    for (int v = 0; v < nu; v++) {
        bool dep = false;
        const int step = 1 << v;
        for (int m = 0; m < n_rows; m++) {
            if (m & step)
                continue;
            if (((tt >> m) & 1u) != ((tt >> (m | step)) & 1u)) {
                dep = true;
                break;
            }
        }
        if (dep)
            keep_idx[nk++] = v;
    }
    if (nk == 0 || nk > 6)
        return false;

    out = LutFn();
    out.n_in = nk;
    for (int i = 0; i < nk; i++)
        out.inputs[i] = u[keep_idx[i]];
    const int k_rows = 1 << nk;
    for (int km = 0; km < k_rows; km++) {
        int full_m = 0;
        for (int i = 0; i < nk; i++)
            if ((km >> i) & 1)
                full_m |= (1 << keep_idx[i]);
        if ((tt >> full_m) & 1u)
            out.tt |= (uint64_t(1) << km);
    }
    return true;
}

// Eliminate redundant support variables from a LutFn. If the function is constant 0 or 1,
// sets const_val to 0 or 1 and fn.n_in = 0; otherwise sets const_val = -1.
void reduce_lut_fn(LutFn &fn, int &const_val)
{
    const int n_rows = 1 << fn.n_in;
    int keep[6] = {};
    int nk = 0;
    for (int v = 0; v < fn.n_in; v++) {
        bool dep = false;
        const int step = 1 << v;
        for (int m = 0; m < n_rows; m++) {
            if (m & step)
                continue;
            if (((fn.tt >> m) & 1u) != ((fn.tt >> (m | step)) & 1u)) {
                dep = true;
                break;
            }
        }
        if (dep)
            keep[nk++] = v;
    }
    if (nk == 0) {
        const_val = int(fn.tt & 1u);
        fn = LutFn();
        fn.tt = uint64_t(const_val);
        return;
    }
    const_val = -1;
    if (nk == fn.n_in)
        return;
    LutFn out;
    out.n_in = nk;
    for (int i = 0; i < nk; i++)
        out.inputs[i] = fn.inputs[keep[i]];
    const int k_rows = 1 << nk;
    for (int km = 0; km < k_rows; km++) {
        int full_m = 0;
        for (int i = 0; i < nk; i++)
            if ((km >> i) & 1)
                full_m |= (1 << keep[i]);
        if ((fn.tt >> full_m) & 1u)
            out.tt |= (uint64_t(1) << km);
    }
    fn = out;
}

// Exact cofactor of fn with var_net fixed to val (0 or 1), reduced to active support.
void cofactor_lut(const LutFn &fn, const NetInfo *var_net, int val, LutFn &out, int &const_val)
{
    int vi = -1;
    for (int i = 0; i < fn.n_in; i++) {
        if (fn.inputs[i] == var_net) {
            vi = i;
            break;
        }
    }
    if (vi < 0) {
        out = fn;
        reduce_lut_fn(out, const_val);
        return;
    }
    out = LutFn();
    int map_old[6] = {};
    for (int i = 0; i < fn.n_in; i++) {
        if (i == vi)
            continue;
        map_old[out.n_in] = i;
        out.inputs[out.n_in++] = fn.inputs[i];
    }
    const int n_rows = 1 << out.n_in;
    for (int m = 0; m < n_rows; m++) {
        int old_m = val ? (1 << vi) : 0;
        for (int j = 0; j < out.n_in; j++)
            if ((m >> j) & 1)
                old_m |= (1 << map_old[j]);
        if ((fn.tt >> old_m) & 1u)
            out.tt |= (uint64_t(1) << m);
    }
    reduce_lut_fn(out, const_val);
}

// Replace old_net with new_net in fn (deduplicating if new_net already appears), reduced to active support.
void replace_lut_input(const LutFn &fn, const NetInfo *old_net, NetInfo *new_net, LutFn &out, int &const_val)
{
    NetInfo *u[6] = {};
    int nu = 0;
    auto find_or_add = [&](NetInfo *n) -> int {
        for (int i = 0; i < nu; i++)
            if (u[i] == n)
                return i;
        u[nu] = n;
        return nu++;
    };
    int map[6] = {};
    for (int i = 0; i < fn.n_in; i++)
        map[i] = find_or_add((fn.inputs[i] == old_net) ? new_net : fn.inputs[i]);
    out = LutFn();
    out.n_in = nu;
    for (int i = 0; i < nu; i++)
        out.inputs[i] = u[i];
    const int n_rows = 1 << nu;
    for (int m = 0; m < n_rows; m++) {
        int old_m = 0;
        for (int i = 0; i < fn.n_in; i++)
            if ((m >> map[i]) & 1)
                old_m |= (1 << i);
        if ((fn.tt >> old_m) & 1u)
            out.tt |= (uint64_t(1) << m);
    }
    reduce_lut_fn(out, const_val);
}

// Build exact 2:1 mux sel ? val1 : val0 where each branch is either a constant (c >= 0) or a NetInfo*.
void build_mux_fn(NetInfo *sel, NetInfo *n0, int c0, NetInfo *n1, int c1, LutFn &out, int &const_val)
{
    NetInfo *u[3] = {};
    int nu = 0;
    auto find_or_add = [&](NetInfo *n) -> int {
        for (int i = 0; i < nu; i++)
            if (u[i] == n)
                return i;
        u[nu] = n;
        return nu++;
    };
    const int p_sel = find_or_add(sel);
    const int p0 = (c0 >= 0) ? -1 : find_or_add(n0);
    const int p1 = (c1 >= 0) ? -1 : find_or_add(n1);
    out = LutFn();
    out.n_in = nu;
    for (int i = 0; i < nu; i++)
        out.inputs[i] = u[i];
    const int n_rows = 1 << nu;
    for (int m = 0; m < n_rows; m++) {
        const int s = (m >> p_sel) & 1;
        const int v = s ? ((p1 < 0) ? c1 : ((m >> p1) & 1)) : ((p0 < 0) ? c0 : ((m >> p0) & 1));
        if (v)
            out.tt |= (uint64_t(1) << m);
    }
    reduce_lut_fn(out, const_val);
}

} // namespace

int XilinxImpl::collapse_critical_luts(int max_rounds, int max_dup_merges)
{
    const bool tmdriv = ctx->setting<bool>("timing_driven");
    const std::string opt = ctx->args.options.count("lut-collapse")
                                    ? ctx->args.options.at("lut-collapse").as<std::string>()
                                    : (tmdriv ? "on" : "off");
    if (opt == "off" || opt == "0")
        return 0;
    if (opt != "on" && opt != "1")
        log_error("-o lut-collapse=%s: expected on, 1, off or 0\n", opt.c_str());

    static const IdString phys_pins[6] = {id_A1, id_A2, id_A3, id_A4, id_A5, id_A6};
    const int grid_x = ctx->getGridDimX();
    const int grid_y = ctx->getGridDimY();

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

    auto update_lut_tag = [&](CellInfo *ci) {
        auto &ct = cell_tags.at(ci->flat_index);
        ct.lut.input_count = 0;
        for (int k = 0; k < 6; k++) {
            NetInfo *pn = ci->getPort(phys_pins[k]);
            if (pn != nullptr)
                ct.lut.input_sigs[ct.lut.input_count++] = pn;
        }
        for (int k = ct.lut.input_count; k < 6; k++)
            ct.lut.input_sigs[k] = nullptr;
    };

    auto init_new_lut_tag = [&](CellInfo *ci) {
        ci->flat_index = int(cell_tags.size());
        if (ctx->speed_grade && ci->timing_index == -1)
            ci->timing_index = ctx->get_cell_timing_idx(ci->type);
        cell_tags.emplace_back();
        auto &ct = cell_tags.at(ci->flat_index);
        ct.lut.output_count = 0;
        for (IdString o : {id_O6, id_O5}) {
            NetInfo *pn = ci->getPort(o);
            if (pn != nullptr)
                ct.lut.output_sigs[ct.lut.output_count++] = pn;
        }
        for (int i = ct.lut.output_count; i < 2; i++)
            ct.lut.output_sigs[i] = nullptr;
        ct.lut.di1_net = nullptr;
        ct.lut.di2_net = nullptr;
        ct.lut.wclk = nullptr;
        ct.lut.wclk_inv = false;
        ct.lut.we = nullptr;
        ct.lut.memory_group = 0;
        ct.lut.is_srl = false;
        ct.lut.is_memory = false;
        ct.lut.only_drives_carry = false;
        for (int i = 0; i < 3; i++)
            ct.lut.address_msb[i] = nullptr;
        update_lut_tag(ci);
    };

    auto erase_new_lut = [&](CellInfo *lut_r, NetInfo *net_r) {
        if (lut_r->bel != BelId())
            ctx->unbindBel(lut_r->bel);
        std::vector<CellInfo *> rdrvs;
        for (int k = 0; k < 6; k++) {
            NetInfo *pn = lut_r->getPort(phys_pins[k]);
            if (pn != nullptr) {
                CellInfo *drv = pn->driver.cell;
                if (drv != nullptr && drv->bel != BelId() && is_logic_tile(drv->bel))
                    rdrvs.push_back(drv);
                lut_r->disconnectPort(phys_pins[k]);
            }
        }
        lut_r->disconnectPort(id_O6);
        for (CellInfo *drv : rdrvs)
            notifyBelChange(drv->bel, drv);
        const int r_idx = lut_r->flat_index;
        IdString rname = lut_r->name, nrname = net_r->name;
        ctx->net_aliases.erase(nrname);
        ctx->nets.erase(nrname);
        ctx->cells.erase(rname);
        if (r_idx == int(cell_tags.size()) - 1) {
            cell_tags.pop_back();
        } else {
            ctx->assignArchInfo();
            assign_cell_tags();
        }
    };

    auto apply_lut_fn = [&](CellInfo *ci, const LutFn &fn) {
        for (int k = 0; k < 6; k++) {
            if (ci->ports.count(phys_pins[k]))
                ci->disconnectPort(phys_pins[k]);
            ci->attrs.erase(ctx->idf("X_ORIG_PORT_A%d", k + 1));
        }
        for (int k = 0; k < fn.n_in; k++) {
            if (!ci->ports.count(phys_pins[k]))
                ci->addInput(phys_pins[k]);
            ci->connectPort(phys_pins[k], fn.inputs[k]);
            ci->attrs[ctx->idf("X_ORIG_PORT_A%d", k + 1)] = stringf("I%d", k);
        }
        for (int k = fn.n_in; k < 6; k++)
            ci->ports.erase(phys_pins[k]);
        ci->attrs[id_X_ORIG_TYPE] = stringf("LUT%d", fn.n_in);
        ci->params[id_INIT] = Property(fn.tt, 1 << fn.n_in);
        update_lut_tag(ci);
    };

    auto realistic_delay = [&](const CellInfo *drv, Loc dloc, IdString dpin, Loc sloc, IdString spin) -> delay_t {
        delay_t d = predictDelay(dloc, dpin, sloc, spin);
        if (drv != nullptr && drv->type == id_SLICE_LUTX && d < LUT_TO_LUT_MIN_PS)
            d = LUT_TO_LUT_MIN_PS;
        return d;
    };

    int total_collapsed = 0;
    int total_dup_merges = 0;
    int total_lut2_dup_merges = 0;
    int total_bypassed = 0;
    int total_bypass_new_luts = 0;
    int total_disj_new_luts = 0;
    int total_shannon_new_luts = 0;
    int total_lut_cells = 0, total_lut6_bels = 0;
    for (const auto &cell : ctx->cells)
        if (cell.second->type == id_SLICE_LUTX)
            total_lut_cells++;
    for (BelId b : ctx->getBels()) {
        if (ctx->getBelType(b) == id_SLICE_LUTX && (ctx->getBelLocation(b).z & 0xF) == BEL_6LUT)
            total_lut6_bels++;
    }
    const int true_free_luts = std::max(0, total_lut6_bels - total_lut_cells);
    const int max_disj_new = std::min(std::max(128, int(ctx->cells.size() / 200)), true_free_luts / 32);
    const int max_shannon_new = std::min(std::max(512, int(ctx->cells.size() / 35)), true_free_luts / 24);
    int total_removed = 0;
    int total_ce_unfolded = 0;
    int bp_uid = 0;
    delay_t initial_wns = NO_TIME, final_wns = NO_TIME, prev_wns = -NO_TIME;

    // Pre-pass: unfold critical FF CE muxes (e.g. post-abc9 xilinx_dffopt folding CE+Q into a new
    // LUT on top of a critical D path) back onto the SLICE_FFX's unused hardware CE pin.
    // Exact hardware equivalence for FDCE/FDPE/FDRE/FDSE: when CE=0, hold Q; when CE=1, load f1.
    // Shrinking LUT(Q, CE, ...) -> LUT(...) drops 2 inputs immediately so round 0 can absorb the
    // upstream LUT (or delete the LUT entirely if f1 is a wire).
    {
        TimingAnalyser tmg_ce(ctx);
        tmg_ce.setup_only = true;
        tmg_ce.with_clock_skew = false;
        tmg_ce.setup();

        const IdString id_vcc = ctx->id("$PACKER_VCC_NET");
        const IdString id_gnd = ctx->id("$PACKER_GND_NET");
        std::vector<std::pair<delay_t, CellInfo *>> ff_cands;
        for (auto &cell : ctx->cells) {
            CellInfo *ff = cell.second.get();
            if (ff->type != id_SLICE_FFX || ff->bel == BelId() || ff->belStrength > STRENGTH_STRONG)
                continue;
            if (ff->attrs.count(id_X_FF_AS_LATCH) || !ff->constr_children.empty())
                continue;
            NetInfo *ce = ff->getPort(id_CE);
            if (ce != nullptr && ce->name != id_vcc)
                continue; // hardware CE already in use
            NetInfo *q = ff->getPort(id_Q);
            NetInfo *d_net = ff->getPort(id_D);
            if (q == nullptr || d_net == nullptr || d_net->users.entries() != 1)
                continue;
            CellInfo *lut = d_net->driver.cell;
            if (lut == nullptr || lut->type != id_SLICE_LUTX || d_net->driver.port != id_O6 || lut->bel == BelId() ||
                lut->belStrength > STRENGTH_STRONG)
                continue;
            // Allow only standalone FF/LUT or a 2-cell LUTFF cluster (lut, ff)
            const bool is_lutff = (lut->cluster == lut->name && lut->constr_children.size() == 1 &&
                                   lut->constr_children.front() == ff && ff->cluster == lut->name);
            if (!is_lutff && (ff->cluster != ClusterId() || lut->cluster != ClusterId() || !lut->constr_children.empty()))
                continue;
            delay_t da = 0, ds = 0;
            if (!tmg_ce.get_arrival_slack(CellPortKey(ff->name, id_D), da, ds))
                continue;
            if (ds >= 1400)
                continue;
            ff_cands.emplace_back(ds, ff);
        }
        std::sort(ff_cands.begin(), ff_cands.end(), [](const auto &a, const auto &b) {
            return a.first != b.first ? a.first < b.first : a.second->name < b.second->name;
        });

        std::vector<IdString> dead_ce_luts;
        std::vector<IdString> dead_ce_nets;
        for (const auto &entry : ff_cands) {
            if (total_ce_unfolded >= 128)
                break;
            CellInfo *ff = entry.second;
            NetInfo *q = ff->getPort(id_Q);
            NetInfo *d_net = ff->getPort(id_D);
            if (q == nullptr || d_net == nullptr || d_net->users.entries() != 1)
                continue;
            CellInfo *lut = d_net->driver.cell;
            LutFn fn;
            if (!extract_lut_fn(ctx, lut, fn) || fn.n_in < 3)
                continue;
            bool has_q = false;
            for (int i = 0; i < fn.n_in; i++)
                if (fn.inputs[i] == q)
                    has_q = true;
            if (!has_q)
                continue;

            delay_t d_arr = 0, d_slk = 0;
            if (!tmg_ce.get_arrival_slack(CellPortKey(ff->name, id_D), d_arr, d_slk))
                continue;
            const delay_t d_req = d_arr + d_slk;
            const Loc ff_loc = ctx->getBelLocation(ff->bel);

            NetInfo *best_ce = nullptr;
            LutFn best_f1;
            int best_f1_const = -1;
            int best_drop = 0;
            for (int i = 0; i < fn.n_in; i++) {
                NetInfo *cand = fn.inputs[i];
                if (cand == q || cand->name == id_vcc || cand->name == id_gnd)
                    continue;
                if (cand->driver.cell == nullptr || cand->driver.cell->bel == BelId())
                    continue;
                LutFn f0, f1;
                int c0 = -1, c1 = -1;
                cofactor_lut(fn, cand, 0, f0, c0);
                if (c0 >= 0 || f0.n_in != 1 || f0.inputs[0] != q || f0.tt != 2)
                    continue; // when cand==0, output must hold Q exactly
                cofactor_lut(fn, cand, 1, f1, c1);
                if (c1 >= 0 || f1.n_in == 0 || f1.n_in >= fn.n_in)
                    continue; // must strictly shrink LUT (prefer eliminating both CE and Q, also accept compound CE)
                const int drop = fn.n_in - f1.n_in;
                if (drop <= best_drop)
                    continue;
                // Ensure cand arrives early enough for FF.CE not to become critical
                delay_t ca = 0, cs = 0;
                if (!tmg_ce.get_arrival_slack(CellPortKey(cand->driver.cell->name, cand->driver.port), ca, cs))
                    continue;
                const delay_t ce_arr = ca + predictDelay(ctx->getBelLocation(cand->driver.cell->bel), cand->driver.port,
                                                         ff_loc, id_CE);
                if (ce_arr > d_req - 300)
                    continue;
                best_ce = cand;
                best_f1 = f1;
                best_f1_const = c1;
                best_drop = drop;
                if (best_drop >= 2)
                    break;
            }
            if (best_ce == nullptr || best_f1_const >= 0)
                continue;

            const bool is_lutff = (lut->cluster == lut->name && lut->constr_children.size() == 1 &&
                                   lut->constr_children.front() == ff && ff->cluster == lut->name);
            const bool direct_wire = (best_f1.n_in == 1 && best_f1.tt == 2);

            // Save state for exact rollback
            const bool had_ce_port = ff->ports.count(id_CE) > 0;
            NetInfo *old_ce = ff->getPort(id_CE);
            const BelId old_ff_bel = ff->bel, old_lut_bel = lut->bel;
            const PlaceStrength old_ff_str = ff->belStrength, old_lut_str = lut->belStrength;
            const auto old_lut_params = lut->params;
            const auto old_lut_attrs = lut->attrs;
            std::vector<std::pair<IdString, NetInfo *>> old_lut_in;
            for (int k = 0; k < 6; k++)
                if (lut->ports.count(phys_pins[k]))
                    old_lut_in.emplace_back(phys_pins[k], lut->getPort(phys_pins[k]));

            if (!had_ce_port)
                ff->addInput(id_CE);
            else if (old_ce != nullptr)
                ff->disconnectPort(id_CE);
            ff->connectPort(id_CE, best_ce);
            cell_tags.at(ff->flat_index).ff.ce = best_ce;

            if (direct_wire) {
                ff->disconnectPort(id_D);
                ff->connectPort(id_D, best_f1.inputs[0]);
                cell_tags.at(ff->flat_index).ff.d = best_f1.inputs[0];
            } else {
                apply_lut_fn(lut, best_f1);
                notifyBelChange(lut->bel, lut);
            }
            notifyBelChange(ff->bel, ff);

            bool ok = ctx->isBelLocationValid(ff->bel) && (direct_wire || ctx->isBelLocationValid(lut->bel));
            if (!ok) {
                // New CE may disagree with other FFs in ff's half-slice: relocate ff (or LUTFF) nearby.
                ctx->unbindBel(old_ff_bel);
                if (is_lutff && !direct_wire)
                    ctx->unbindBel(old_lut_bel);
                if (ctx->isBelLocationValid(old_ff_bel)) {
                    for (int rad = 0; rad <= 6 && !ok; rad++) {
                        for (int dx = -rad; dx <= rad && !ok; dx++) {
                            for (int dy = -rad; dy <= rad && !ok; dy++) {
                                if (std::max(std::abs(dx), std::abs(dy)) != rad)
                                    continue;
                                int x = ff_loc.x + dx, y = ff_loc.y + dy;
                                if (x < 0 || y < 0 || x >= grid_x || y >= grid_y)
                                    continue;
                                if (is_lutff && !direct_wire) {
                                    for (BelId lb : ctx->getBelsByTile(x, y)) {
                                        if (ctx->getBelType(lb) != id_SLICE_LUTX || !ctx->checkBelAvail(lb) ||
                                            !lut->testRegion(lb))
                                            continue;
                                        BelId fb = paired_ff_site(lb);
                                        if (fb == BelId() || !ctx->checkBelAvail(fb) || !ff->testRegion(fb))
                                            continue;
                                        ctx->bindBel(lb, lut, old_lut_str);
                                        ctx->bindBel(fb, ff, old_ff_str);
                                        if (ctx->isBelLocationValid(lb) && ctx->isBelLocationValid(fb)) {
                                            ok = true;
                                            break;
                                        }
                                        ctx->unbindBel(fb);
                                        ctx->unbindBel(lb);
                                    }
                                } else {
                                    for (BelId fb : ctx->getBelsByTile(x, y)) {
                                        if (ctx->getBelType(fb) != id_SLICE_FFX || !ctx->checkBelAvail(fb) ||
                                            !ff->testRegion(fb))
                                            continue;
                                        if ((ctx->getBelLocation(fb).z & 0xF) != BEL_FF)
                                            continue;
                                        ctx->bindBel(fb, ff, old_ff_str);
                                        if (ctx->isBelLocationValid(fb) &&
                                            (direct_wire || ctx->isBelLocationValid(lut->bel))) {
                                            ok = true;
                                            break;
                                        }
                                        ctx->unbindBel(fb);
                                    }
                                }
                            }
                        }
                    }
                }
                if (!ok) {
                    ctx->bindBel(old_ff_bel, ff, old_ff_str);
                    if (is_lutff && !direct_wire)
                        ctx->bindBel(old_lut_bel, lut, old_lut_str);
                }
            }
            // Verify direct_wire's driver slice is still valid (in case it was a 5LUT/carry)
            if (ok && direct_wire) {
                CellInfo *wdrv = best_f1.inputs[0]->driver.cell;
                if (wdrv != nullptr && wdrv->bel != BelId() && is_logic_tile(wdrv->bel)) {
                    notifyBelChange(wdrv->bel, wdrv);
                    if (!ctx->isBelLocationValid(wdrv->bel)) {
                        if (ff->bel != old_ff_bel) {
                            ctx->unbindBel(ff->bel);
                            ctx->bindBel(old_ff_bel, ff, old_ff_str);
                        }
                        ok = false;
                    }
                }
            }
            if (!ok) {
                ff->disconnectPort(id_CE);
                if (old_ce != nullptr)
                    ff->connectPort(id_CE, old_ce);
                else if (!had_ce_port)
                    ff->ports.erase(id_CE);
                cell_tags.at(ff->flat_index).ff.ce = old_ce;
                if (direct_wire) {
                    ff->disconnectPort(id_D);
                    ff->connectPort(id_D, d_net);
                    cell_tags.at(ff->flat_index).ff.d = d_net;
                } else {
                    for (int k = 0; k < 6; k++)
                        if (lut->ports.count(phys_pins[k]))
                            lut->disconnectPort(phys_pins[k]);
                    for (int k = 0; k < 6; k++)
                        lut->ports.erase(phys_pins[k]);
                    for (const auto &op : old_lut_in) {
                        lut->addInput(op.first);
                        if (op.second != nullptr)
                            lut->connectPort(op.first, op.second);
                    }
                    lut->params = old_lut_params;
                    lut->attrs = old_lut_attrs;
                    update_lut_tag(lut);
                    notifyBelChange(lut->bel, lut);
                }
                notifyBelChange(ff->bel, ff);
                if (direct_wire) {
                    CellInfo *wdrv = best_f1.inputs[0]->driver.cell;
                    if (wdrv != nullptr && wdrv->bel != BelId() && is_logic_tile(wdrv->bel))
                        notifyBelChange(wdrv->bel, wdrv);
                }
                continue;
            }
            if (direct_wire) {
                if (is_lutff) {
                    lut->cluster = ClusterId();
                    lut->constr_children.clear();
                    ff->cluster = ClusterId();
                    ff->constr_x = ff->constr_y = ff->constr_z = 0;
                    ff->constr_abs_z = false;
                }
                dead_ce_luts.push_back(lut->name);
                dead_ce_nets.push_back(d_net->name);
            }
            total_ce_unfolded++;
        }
        for (IdString cname : dead_ce_luts) {
            CellInfo *ci = ctx->cells.at(cname).get();
            if (ci->bel != BelId())
                ctx->unbindBel(ci->bel);
            std::vector<IdString> pdisc;
            for (auto &p : ci->ports)
                if (p.second.net != nullptr)
                    pdisc.push_back(p.first);
            for (IdString p : pdisc)
                ci->disconnectPort(p);
            ctx->cells.erase(cname);
        }
        for (IdString nname : dead_ce_nets) {
            if (ctx->nets.count(nname) && ctx->nets.at(nname)->users.empty() &&
                ctx->nets.at(nname)->driver.cell == nullptr) {
                ctx->net_aliases.erase(nname);
                ctx->nets.erase(nname);
            }
        }
        if (total_ce_unfolded > 0) {
            total_removed += int(dead_ce_luts.size());
            ctx->assignArchInfo();
            assign_cell_tags();
        }
    }

    for (int round = 0; round < max_rounds; round++) {
        TimingAnalyser tmg(ctx);
        tmg.setup_only = true;
        tmg.with_clock_skew = false; // clocks are not routed yet; avoid fake fabric BUFG delay skew
        tmg.setup();

        delay_t wns = NO_TIME;
        for (auto &cell : ctx->cells) {
            delay_t a, s;
            for (auto &p : cell.second->ports)
                if (p.second.type == PORT_IN && p.second.net != nullptr &&
                    tmg.get_arrival_slack(CellPortKey(cell.first, p.first), a, s))
                    wns = std::min(wns, s);
        }
        if (round == 0)
            initial_wns = wns;
        final_wns = wns;
        if (wns == NO_TIME || wns >= TARGET_SLACK_PS)
            break;

        const delay_t general_thresh =
                std::min<delay_t>(GENERAL_SLACK_PS, std::max<delay_t>(wns + 1200, delay_t(1600)));
        const delay_t tiny_thresh = TARGET_SLACK_PS;
        // When LUT_A has fanout > 1 it cannot be removed, so collapsing duplicates LUT_A's inputs
        // onto LUT_B and increases pin density; keep a fixed margin above zero (to cover the
        // uncongested predictDelay gap) while capping total duplicating merges to prevent bloat.
        const delay_t dup_general_thresh = 1300;
        const delay_t dup_tiny_thresh = 1600;
        const delay_t dup_lut23_thresh = 2500;
        const delay_t bypass_thresh = BYPASS_SLACK_PS;

        // Compute combinational LUT depth for each SLICE_LUTX so deep serial LUT chains (whose real
        // routed switchbox+RC delay exceeds uncongested predictDelay by ~180 ps per extra stage) are
        // prioritized alongside wide-routing paths.
        dict<IdString, int> lut_depth;
        pool<IdString> depth_visiting;
        std::function<int(const CellInfo *)> get_lut_depth = [&](const CellInfo *ci) -> int {
            if (ci == nullptr)
                return 0;
            if (ci->type == id_CARRY4)
                return 2; // count carry-chain outputs so post-CARRY4 LUT chains get depth priority
            if (ci->type != id_SLICE_LUTX)
                return 0;
            auto it = lut_depth.find(ci->name);
            if (it != lut_depth.end())
                return it->second;
            if (!depth_visiting.insert(ci->name).second)
                return 1;
            int mx = 0;
            for (int k = 0; k < 6; k++) {
                const NetInfo *pn = ci->getPort(phys_pins[k]);
                if (pn != nullptr && pn->driver.cell != nullptr)
                    mx = std::max(mx, get_lut_depth(pn->driver.cell));
            }
            depth_visiting.erase(ci->name);
            lut_depth[ci->name] = mx + 1;
            return mx + 1;
        };
        for (auto &cell : ctx->cells)
            if (cell.second->type == id_SLICE_LUTX && cell.second->bel != BelId())
                get_lut_depth(cell.second.get());

        auto depth_of = [&](const CellInfo *c) -> int {
            if (c == nullptr)
                return 0;
            auto it = lut_depth.find(c->name);
            if (it != lut_depth.end())
                return it->second;
            return (c->type == id_CARRY4) ? 2 : 0;
        };
        auto depth_adj = [&](const CellInfo *c) -> delay_t { return delay_t(std::max(0, depth_of(c) - 1) * 140); };

        // Find critical LUT_B cells eligible to absorb or bypass their most critical predecessor LUT_A.
        struct Cand
        {
            delay_t slack;
            CellInfo *lut_b;
        };
        std::vector<Cand> cands;
        for (auto &cell : ctx->cells) {
            CellInfo *ci = cell.second.get();
            if (ci->type != id_SLICE_LUTX || ci->bel == BelId() || ci->belStrength > STRENGTH_STRONG)
                continue;
            // Allow standalone LUTs and 2-cell LUTFF cluster roots (do not touch CARRY4/MUXF7/SRL/DRAM clusters)
            if (ci->cluster != ClusterId()) {
                if (ci->cluster != ci->name || ci->constr_children.size() != 1)
                    continue;
                CellInfo *ch = ci->constr_children.front();
                if (ch->type != id_SLICE_FFX || ch->bel == BelId() || ch->belStrength > STRENGTH_STRONG ||
                    ch->bel != paired_ff_site(ci->bel))
                    continue;
            }
            delay_t oa, os;
            if (!tmg.get_arrival_slack(CellPortKey(ci->name, id_O6), oa, os))
                continue;
            const int d = lut_depth.count(ci->name) ? lut_depth.at(ci->name) : 1;
            const NetInfo *o6n = ci->getPort(id_O6);
            const int fo = (o6n != nullptr) ? int(o6n->users.entries()) : 1;
            const delay_t fo_pen = (fo >= 16 && os < 2200)
                                           ? std::min<delay_t>(450, delay_t(35.0 * (std::sqrt(double(fo)) - 1.0)))
                                           : 0;
            const delay_t adj_os = os - delay_t(std::max(0, d - 2) * 180) - fo_pen;
            if (adj_os > tiny_thresh)
                continue;
            cands.push_back(Cand{adj_os, ci});
        }
        std::sort(cands.begin(), cands.end(), [](const Cand &a, const Cand &b) {
            return a.slack != b.slack ? a.slack < b.slack : a.lut_b->name < b.lut_b->name;
        });

        pool<IdString> touched;
        int collapsed = 0;
        int round_added_luts = 0;
        const int max_collapses_per_round = std::max(MAX_COLLAPSES_PER_ROUND, int(ctx->cells.size() / 90));

        for (const auto &cd : cands) {
            if (collapsed >= max_collapses_per_round)
                break;
            CellInfo *lut_b = cd.lut_b;
            if (touched.count(lut_b->name))
                continue;

            LutFn fn_b;
            if (!extract_lut_fn(ctx, lut_b, fn_b))
                continue;

            const Loc loc_b = ctx->getBelLocation(lut_b->bel);

            // Rank LUT_B's inputs by depth-adjusted latest arrival time at LUT_B so deep
            // serial LUT cones are prioritized over shallower sibling cones of similar predictDelay.
            struct PinArr
            {
                delay_t arr;
                delay_t rank_arr;
                NetInfo *net;
                IdString pin;
            };
            std::vector<PinArr> pin_arrs;
            delay_t b_curr_rank_arr = std::numeric_limits<delay_t>::min();
            for (int k = 0; k < 6; k++) {
                NetInfo *net = lut_b->getPort(phys_pins[k]);
                if (net == nullptr || net->driver.cell == nullptr || net->driver.cell->bel == BelId())
                    continue;
                delay_t da, ds;
                if (!tmg.get_arrival_slack(CellPortKey(net->driver.cell->name, net->driver.port), da, ds))
                    continue;
                delay_t d = predictDelay(ctx->getBelLocation(net->driver.cell->bel), net->driver.port, loc_b,
                                         phys_pins[k]);
                delay_t arr = da + d;
                delay_t rank_arr = arr + delay_t(std::max(0, depth_of(net->driver.cell) - 1) * 120);
                b_curr_rank_arr = std::max(b_curr_rank_arr, rank_arr);
                pin_arrs.push_back(PinArr{arr, rank_arr, net, phys_pins[k]});
            }
            if (pin_arrs.empty())
                continue;
            std::sort(pin_arrs.begin(), pin_arrs.end(),
                      [](const PinArr &x, const PinArr &y) { return x.rank_arr > y.rank_arr; });

            // Try absorbing the latest-arriving predecessor LUT_A
            const delay_t arr_win = (fn_b.n_in <= 3) ? 400 : 250;
            for (const auto &pa : pin_arrs) {
                if (pa.rank_arr < b_curr_rank_arr - arr_win)
                    break; // only collapse genuinely limiting inputs
                CellInfo *lut_a = pa.net->driver.cell;
                if (lut_a == nullptr || lut_a == lut_b || lut_a->type != id_SLICE_LUTX ||
                    pa.net->driver.port != id_O6 || touched.count(lut_a->name))
                    continue;

                LutFn fn_a;
                if (!extract_lut_fn(ctx, lut_a, fn_a))
                    continue;

                // Fanout-1 collapses remove LUT_A (net pin reduction), so allow up to tiny_thresh/general_thresh.
                // Tiny LUT2/LUT3 predecessors add at most 1-2 pins even when fo>1, allowing deep ripple-LUT2
                // chains to collapse all the way into LUT6s despite uncongested predictDelay optimism.
                const bool is_lut2_tiny = (fn_a.n_in <= 2 && fn_b.n_in <= 5);
                const bool is_lut23_pred = (fn_a.n_in <= 3);
                const bool is_tiny_pair = is_lut23_pred || (fn_a.n_in <= 4 && fn_b.n_in <= 4);
                const bool is_fo1 = (pa.net->users.entries() == 1);
                if (!is_fo1) {
                    if (is_lut2_tiny) {
                        if (total_lut2_dup_merges >= 2000 && total_dup_merges >= max_dup_merges)
                            continue;
                    } else if (total_dup_merges >= max_dup_merges) {
                        continue;
                    }
                }
                const delay_t eff_thresh = is_fo1 ? (is_tiny_pair ? tiny_thresh : general_thresh)
                                                  : (is_lut23_pred ? dup_lut23_thresh
                                                                   : (is_tiny_pair ? dup_tiny_thresh : dup_general_thresh));
                if (cd.slack > eff_thresh)
                    continue;

                delay_t da_a = 0, ds_a = 0;
                const bool have_da_a = tmg.get_arrival_slack(CellPortKey(lut_a->name, id_O6), da_a, ds_a);
                const delay_t pa_real =
                        have_da_a ? (da_a + realistic_delay(lut_a, ctx->getBelLocation(lut_a->bel), id_O6, loc_b, pa.pin))
                                  : pa.arr;

                LutFn merged;
                if (!compose_luts(fn_a, pa.net, fn_b, merged)) {
                    // Full absorption exceeded 6 inputs. Identify the latest-arriving input of LUT_A
                    // and try (1) 1-variable disjunctive bypass (if LUT_B has a free pin), or
                    // (2) exact 2-stage Shannon bypass B_new = X ? B(E_B, A(E_A, 1)) : B(E_B, A(E_A, 0))
                    // on truly critical/failing serial LUT chains (works even when LUT_B is a LUT6 or
                    // LUT_A has 3-4 cofactors, such as priority encoders).
                    if (fn_a.n_in < 2 || cd.slack > bypass_thresh)
                        continue;
                    const Loc loc_a = ctx->getBelLocation(lut_a->bel);
                    struct InArrA
                    {
                        delay_t arr;
                        delay_t rank_arr;
                        int idx;
                        bool is_lut_drv;
                    };
                    std::vector<InArrA> a_ins;
                    for (int i = 0; i < fn_a.n_in; i++) {
                        CellInfo *d = fn_a.inputs[i]->driver.cell;
                        if (d == nullptr || d->bel == BelId())
                            continue;
                        delay_t da, ds;
                        if (!tmg.get_arrival_slack(CellPortKey(d->name, fn_a.inputs[i]->driver.port), da, ds))
                            continue;
                        delay_t a_in = da + realistic_delay(d, ctx->getBelLocation(d->bel), fn_a.inputs[i]->driver.port,
                                                            loc_a, phys_pins[i]);
                        delay_t r_in = a_in + delay_t(std::max(0, depth_of(d) - 1) * 120);
                        a_ins.push_back(InArrA{a_in, r_in, i, d->type == id_SLICE_LUTX});
                    }
                    if (a_ins.empty())
                        continue;
                    std::sort(a_ins.begin(), a_ins.end(),
                              [](const InArrA &x, const InArrA &y) { return x.rank_arr > y.rank_arr; });
                    const delay_t late_rank_at_a = a_ins.front().rank_arr;
                    int late_idx = a_ins.front().idx;
                    LutFn fn_r;
                    int c0 = 0, c1 = 0;
                    bool can_disj_bypass = false;
                    if (fn_b.n_in <= 5) {
                        // Try disjunctive decomposition on all limiting inputs of LUT_A (within 250 ps,
                        // or 450 ps for upstream LUT drivers) so an exact AND/OR/XOR bypass is never
                        // masked by a slightly later sibling BRAM/FF pin in predictDelay().
                        for (const auto &ai : a_ins) {
                            const delay_t win = ai.is_lut_drv ? 450 : 250;
                            if (ai.rank_arr < late_rank_at_a - win)
                                continue;
                            if (fn_a.inputs[ai.idx] == pa.net)
                                continue;
                            if (decompose_late_input(fn_a, ai.idx, fn_r, c0, c1)) {
                                late_idx = ai.idx;
                                can_disj_bypass = true;
                                break;
                            }
                        }
                    }
                    NetInfo *late_net = fn_a.inputs[late_idx];
                    if (late_net == pa.net)
                        continue;
                    if (!can_disj_bypass) {
                        // Exact 2-stage Shannon bypass on failing / tight serial cones:
                        //   B(E_B, A(E_A, X)) == X ? B(E_B, A(E_A, 1)) : B(E_B, A(E_A, 0))
                        if (cd.slack > SHANNON_LIGHT_SLACK_PS || fn_b.n_in < 2 ||
                            total_shannon_new_luts >= max_shannon_new)
                            continue;
                        CellInfo *ld = late_net->driver.cell;
                        delay_t x_da = 0, x_ds = 0;
                        if (ld == nullptr || ld->bel == BelId() ||
                            !tmg.get_arrival_slack(CellPortKey(ld->name, late_net->driver.port), x_da, x_ds))
                            continue;
                        const int d_lut_a = depth_of(lut_a);
                        const delay_t pa_real_d = pa_real + depth_adj(lut_a);
                        const delay_t x_arr_at_b =
                                x_da + depth_adj(ld) +
                                realistic_delay(ld, ctx->getBelLocation(ld->bel), late_net->driver.port, loc_b, id_A1);
                        if (x_arr_at_b > pa_real_d - SHANNON_MIN_GAIN_PS)
                            continue;

                        struct BranchPlan
                        {
                            int const_val = -1;
                            NetInfo *wire = nullptr;
                            bool need_a = false;
                            LutFn fn_a_br;
                            bool need_b = false;
                            LutFn fn_b_br;
                        };
                        BranchPlan plans[2];
                        int need_luts = 0;
                        for (int br = 0; br < 2; br++) {
                            LutFn fa_br, fb_sub, fb_br;
                            int ac = -1, bsc = -1, bc = -1;
                            cofactor_lut(fn_a, late_net, br, fa_br, ac);
                            cofactor_lut(fn_b, late_net, br, fb_sub, bsc);
                            if (bsc >= 0) {
                                plans[br].const_val = bsc;
                            } else if (ac >= 0) {
                                cofactor_lut(fb_sub, pa.net, ac, fb_br, bc);
                                if (bc >= 0) {
                                    plans[br].const_val = bc;
                                } else if (fb_br.n_in == 1 && fb_br.tt == 2) {
                                    plans[br].wire = fb_br.inputs[0];
                                } else {
                                    plans[br].need_b = true;
                                    plans[br].fn_b_br = fb_br;
                                    need_luts++;
                                }
                            } else if (fa_br.n_in == 1 && fa_br.tt == 2) {
                                replace_lut_input(fb_sub, pa.net, fa_br.inputs[0], fb_br, bc);
                                if (bc >= 0) {
                                    plans[br].const_val = bc;
                                } else if (fb_br.n_in == 1 && fb_br.tt == 2) {
                                    plans[br].wire = fb_br.inputs[0];
                                } else {
                                    plans[br].need_b = true;
                                    plans[br].fn_b_br = fb_br;
                                    need_luts++;
                                }
                            } else if (compose_luts(fa_br, pa.net, fb_sub, fb_br)) {
                                if (fb_br.n_in == 1 && fb_br.tt == 2) {
                                    plans[br].wire = fb_br.inputs[0];
                                } else {
                                    plans[br].need_b = true;
                                    plans[br].fn_b_br = fb_br;
                                    need_luts++;
                                }
                            } else {
                                plans[br].need_a = true;
                                plans[br].fn_a_br = fa_br;
                                plans[br].need_b = true;
                                plans[br].fn_b_br = fb_sub;
                                need_luts += 2;
                            }
                        }
                        if (total_shannon_new_luts + need_luts > max_shannon_new)
                            continue;
                        if (need_luts > 2 && cd.slack > SHANNON_SLACK_PS)
                            continue;
                        // Never push a sibling input of fn_b whose LUT depth is >= lut_a's depth
                        // behind a newly inserted fn_b_br helper LUT (that strictly increases depth!).
                        bool deepens_sibling = false;
                        for (int br = 0; br < 2 && !deepens_sibling; br++) {
                            if (!plans[br].need_b)
                                continue;
                            for (int i = 0; i < plans[br].fn_b_br.n_in; i++) {
                                const NetInfo *sn = plans[br].fn_b_br.inputs[i];
                                if (sn == pa.net)
                                    continue;
                                if (sn->driver.cell != nullptr && depth_of(sn->driver.cell) >= d_lut_a) {
                                    deepens_sibling = true;
                                    break;
                                }
                            }
                        }
                        if (deepens_sibling)
                            continue;

                        // Estimate realistic depth-adjusted arrival of every branch at loc_b BEFORE creating cells
                        auto est_fn_arr = [&](const LutFn &fn, Loc at_loc, const NetInfo *skip_net) -> delay_t {
                            delay_t mx = std::numeric_limits<delay_t>::min();
                            for (int i = 0; i < fn.n_in; i++) {
                                if (fn.inputs[i] == skip_net)
                                    continue;
                                CellInfo *d = fn.inputs[i]->driver.cell;
                                if (d == nullptr || d->bel == BelId())
                                    continue;
                                delay_t da, ds;
                                if (!tmg.get_arrival_slack(CellPortKey(d->name, fn.inputs[i]->driver.port), da, ds))
                                    continue;
                                mx = std::max(mx, da + depth_adj(d) +
                                                          realistic_delay(d, ctx->getBelLocation(d->bel),
                                                                          fn.inputs[i]->driver.port, at_loc,
                                                                          phys_pins[i]));
                            }
                            return mx;
                        };
                        delay_t shannon_est = x_arr_at_b;
                        bool est_ok = true;
                        for (int br = 0; br < 2 && est_ok; br++) {
                            if (plans[br].const_val >= 0)
                                continue;
                            if (plans[br].wire != nullptr) {
                                CellInfo *wd = plans[br].wire->driver.cell;
                                delay_t da = 0, ds = 0;
                                if (wd == nullptr || wd->bel == BelId() ||
                                    !tmg.get_arrival_slack(CellPortKey(wd->name, plans[br].wire->driver.port), da, ds)) {
                                    est_ok = false;
                                    break;
                                }
                                shannon_est = std::max(shannon_est,
                                                       da + depth_adj(wd) +
                                                               realistic_delay(wd, ctx->getBelLocation(wd->bel),
                                                                               plans[br].wire->driver.port, loc_b,
                                                                               id_A2));
                            } else if (plans[br].need_a) {
                                delay_t aa = est_fn_arr(plans[br].fn_a_br, loc_b, nullptr);
                                if (aa == std::numeric_limits<delay_t>::min()) {
                                    est_ok = false;
                                    break;
                                }
                                delay_t ba = aa + 50 + 140 + LUT_TO_LUT_MIN_PS;
                                delay_t other_b = est_fn_arr(plans[br].fn_b_br, loc_b, pa.net);
                                if (other_b != std::numeric_limits<delay_t>::min())
                                    ba = std::max(ba, other_b);
                                shannon_est = std::max(shannon_est, ba + 50 + 140 + LUT_TO_LUT_MIN_PS);
                            } else {
                                delay_t ba = est_fn_arr(plans[br].fn_b_br, loc_b, nullptr);
                                if (ba == std::numeric_limits<delay_t>::min()) {
                                    est_ok = false;
                                    break;
                                }
                                shannon_est = std::max(shannon_est, ba + 50 + 140 + LUT_TO_LUT_MIN_PS);
                            }
                        }
                        if (!est_ok || shannon_est > pa_real_d - SHANNON_MIN_GAIN_PS)
                            continue;

                        // Create & place helper LUTs (with exact reverse-order rollback on failure)
                        std::vector<std::pair<CellInfo *, NetInfo *>> created;
                        auto rollback_created = [&]() {
                            for (int ci = int(created.size()) - 1; ci >= 0; ci--)
                                erase_new_lut(created[ci].first, created[ci].second);
                            created.clear();
                        };
                        const bool cap_sh_density = (ctx->cells.size() > 25000);
                        auto create_helper = [&](const LutFn &fn, const NetInfo *a_net_override, delay_t a_out_arr,
                                                 Loc a_loc, NetInfo *&out_net, Loc &placed_loc,
                                                 delay_t &out_arr) -> bool {
                            do
                                bp_uid++;
                            while (ctx->cells.count(ctx->idf("%s$sh%d", lut_b->name.c_str(ctx), bp_uid)) ||
                                   ctx->nets.count(ctx->idf("%s$sh%d$O", lut_b->name.c_str(ctx), bp_uid)) ||
                                   ctx->net_aliases.count(ctx->idf("%s$sh%d$O", lut_b->name.c_str(ctx), bp_uid)));
                            CellInfo *hl = ctx->createCell(ctx->idf("%s$sh%d", lut_b->name.c_str(ctx), bp_uid),
                                                           id_SLICE_LUTX);
                            hl->region = lut_b->region;
                            hl->addOutput(id_O6);
                            hl->attrs[id_X_ORIG_PORT_O6] = std::string("O");
                            NetInfo *hn = ctx->createNet(ctx->idf("%s$sh%d$O", lut_b->name.c_str(ctx), bp_uid));
                            hl->connectPort(id_O6, hn);
                            for (int k = 0; k < fn.n_in; k++) {
                                hl->addInput(phys_pins[k]);
                                hl->connectPort(phys_pins[k], fn.inputs[k]);
                                hl->attrs[ctx->idf("X_ORIG_PORT_A%d", k + 1)] = stringf("I%d", k);
                            }
                            hl->attrs[id_X_ORIG_TYPE] = stringf("LUT%d", fn.n_in);
                            hl->params[id_INIT] = Property(fn.tt, 1 << fn.n_in);
                            init_new_lut_tag(hl);
                            created.emplace_back(hl, hn);

                            for (int k = 0; k < fn.n_in; k++) {
                                CellInfo *drv = fn.inputs[k]->driver.cell;
                                if (drv != nullptr && drv->bel != BelId() && is_logic_tile(drv->bel)) {
                                    notifyBelChange(drv->bel, drv);
                                    if (!ctx->isBelLocationValid(drv->bel))
                                        return false;
                                }
                            }
                            // Center search at midpoint of latest input driver and loc_b, and pick the
                            // best-timing legal site within the nearest valid radius (avoiding directional bounces).
                            Loc worst_in_loc = loc_b;
                            delay_t wi_arr = std::numeric_limits<delay_t>::min();
                            for (int k = 0; k < fn.n_in; k++) {
                                if (fn.inputs[k] == a_net_override) {
                                    delay_t a = a_out_arr + std::max<delay_t>(LUT_TO_LUT_MIN_PS,
                                                                              predictDelay(a_loc, id_O6, loc_b,
                                                                                           phys_pins[k]));
                                    if (a > wi_arr) {
                                        wi_arr = a;
                                        worst_in_loc = a_loc;
                                    }
                                    continue;
                                }
                                CellInfo *d = fn.inputs[k]->driver.cell;
                                if (d == nullptr || d->bel == BelId())
                                    continue;
                                delay_t da, ds;
                                if (!tmg.get_arrival_slack(CellPortKey(d->name, fn.inputs[k]->driver.port), da, ds))
                                    continue;
                                Loc dl = ctx->getBelLocation(d->bel);
                                delay_t a = da + realistic_delay(d, dl, fn.inputs[k]->driver.port, loc_b, phys_pins[k]);
                                if (a > wi_arr) {
                                    wi_arr = a;
                                    worst_in_loc = dl;
                                }
                            }
                            const Loc search_center((worst_in_loc.x + loc_b.x) / 2, (worst_in_loc.y + loc_b.y) / 2, 0);
                            auto eval_site_arr = [&](Loc cand_loc, delay_t &o_arr) -> delay_t {
                                delay_t mx = std::numeric_limits<delay_t>::min();
                                for (int k = 0; k < fn.n_in; k++) {
                                    if (fn.inputs[k] == a_net_override) {
                                        delay_t d = std::max<delay_t>(LUT_TO_LUT_MIN_PS,
                                                                      predictDelay(a_loc, id_O6, cand_loc,
                                                                                   phys_pins[k]));
                                        mx = std::max(mx, a_out_arr + d);
                                        continue;
                                    }
                                    CellInfo *d = fn.inputs[k]->driver.cell;
                                    if (d == nullptr || d->bel == BelId())
                                        continue;
                                    delay_t da, ds;
                                    if (!tmg.get_arrival_slack(CellPortKey(d->name, fn.inputs[k]->driver.port), da, ds))
                                        continue;
                                    mx = std::max(mx, da + realistic_delay(d, ctx->getBelLocation(d->bel),
                                                                           fn.inputs[k]->driver.port, cand_loc,
                                                                           phys_pins[k]));
                                }
                                if (mx == std::numeric_limits<delay_t>::min())
                                    return NO_TIME;
                                o_arr = mx + 50;
                                return o_arr + std::max<delay_t>(LUT_TO_LUT_MIN_PS,
                                                                 predictDelay(cand_loc, id_O6, loc_b, id_A2));
                            };
                            BelId hbel;
                            delay_t best_total_arr = NO_TIME;
                            delay_t best_out_arr = 0;
                            for (int rad = 0; rad <= BYPASS_PLACE_RADIUS && hbel == BelId(); rad++) {
                                for (int dx = -rad; dx <= rad; dx++) {
                                    for (int dy = -rad; dy <= rad; dy++) {
                                        if (std::max(std::abs(dx), std::abs(dy)) != rad)
                                            continue;
                                        int x = search_center.x + dx, y = search_center.y + dy;
                                        if (x < 0 || y < 0 || x >= grid_x || y >= grid_y)
                                            continue;
                                        if (cap_sh_density) {
                                            int used_luts = 0;
                                            for (BelId b : ctx->getBelsByTile(x, y))
                                                if (ctx->getBelType(b) == id_SLICE_LUTX && !ctx->checkBelAvail(b))
                                                    used_luts++;
                                            if (used_luts >= 5)
                                                continue;
                                        }
                                        delay_t tile_o_arr = 0;
                                        const delay_t tile_tot = eval_site_arr(Loc(x, y, 0), tile_o_arr);
                                        if (tile_tot >= best_total_arr)
                                            continue;
                                        for (BelId b : ctx->getBelsByTile(x, y)) {
                                            if (ctx->getBelType(b) != id_SLICE_LUTX || !ctx->checkBelAvail(b) ||
                                                !hl->testRegion(b) || (ctx->getBelLocation(b).z & 0xF) != BEL_6LUT)
                                                continue;
                                            ctx->bindBel(b, hl, STRENGTH_WEAK);
                                            bool leg = ctx->isBelLocationValid(b);
                                            ctx->unbindBel(b);
                                            if (leg) {
                                                hbel = b;
                                                best_total_arr = tile_tot;
                                                best_out_arr = tile_o_arr;
                                                break;
                                            }
                                        }
                                    }
                                }
                            }
                            if (hbel == BelId())
                                return false;
                            ctx->bindBel(hbel, hl, STRENGTH_WEAK);
                            placed_loc = ctx->getBelLocation(hbel);
                            out_arr = best_out_arr;
                            out_net = hn;
                            return true;
                        };

                        NetInfo *br_net[2] = {nullptr, nullptr};
                        int br_const[2] = {-1, -1};
                        bool sh_ok = true;
                        for (int br = 0; br < 2 && sh_ok; br++) {
                            if (plans[br].const_val >= 0) {
                                br_const[br] = plans[br].const_val;
                            } else if (plans[br].wire != nullptr) {
                                br_net[br] = plans[br].wire;
                            } else {
                                NetInfo *a_net = nullptr;
                                Loc a_loc = loc_b;
                                delay_t a_out_arr = 0;
                                LutFn b_fn = plans[br].fn_b_br;
                                if (plans[br].need_a) {
                                    if (!create_helper(plans[br].fn_a_br, nullptr, 0, loc_b, a_net, a_loc, a_out_arr)) {
                                        sh_ok = false;
                                        break;
                                    }
                                    int bc2 = -1;
                                    replace_lut_input(plans[br].fn_b_br, pa.net, a_net, b_fn, bc2);
                                    if (bc2 >= 0) {
                                        erase_new_lut(created.back().first, created.back().second);
                                        created.pop_back();
                                        br_const[br] = bc2;
                                        continue;
                                    }
                                }
                                NetInfo *b_net = nullptr;
                                Loc b_loc = loc_b;
                                delay_t b_out_arr = 0;
                                if (!create_helper(b_fn, a_net, a_out_arr, a_loc, b_net, b_loc, b_out_arr)) {
                                    sh_ok = false;
                                    break;
                                }
                                delay_t actual_at_b =
                                        b_out_arr +
                                        std::max<delay_t>(LUT_TO_LUT_MIN_PS, predictDelay(b_loc, id_O6, loc_b, id_A2));
                                if (actual_at_b > pa_real - BYPASS_MIN_GAIN_PS) {
                                    sh_ok = false;
                                    break;
                                }
                                br_net[br] = b_net;
                            }
                        }
                        LutFn fn_mux;
                        int mux_const = -1;
                        if (sh_ok) {
                            build_mux_fn(late_net, br_net[0], br_const[0], br_net[1], br_const[1], fn_mux, mux_const);
                            if (mux_const >= 0 || fn_mux.n_in == 0)
                                sh_ok = false;
                        }
                        if (!sh_ok) {
                            rollback_created();
                            continue;
                        }

                        // Save LUT_B for exact rollback
                        const auto old_params_b = lut_b->params;
                        const auto old_attrs_b = lut_b->attrs;
                        std::vector<std::pair<IdString, NetInfo *>> old_in_b;
                        for (int k = 0; k < 6; k++)
                            if (lut_b->ports.count(phys_pins[k]))
                                old_in_b.emplace_back(phys_pins[k], lut_b->getPort(phys_pins[k]));
                        const BelId old_bel_b = lut_b->bel;
                        const PlaceStrength old_str_b = lut_b->belStrength;
                        CellInfo *ff_child = (lut_b->cluster == lut_b->name && lut_b->constr_children.size() == 1)
                                                     ? lut_b->constr_children.front()
                                                     : nullptr;
                        const BelId old_bel_ff = ff_child ? ff_child->bel : BelId();
                        const PlaceStrength old_str_ff = ff_child ? ff_child->belStrength : STRENGTH_WEAK;

                        apply_lut_fn(lut_b, fn_mux);
                        notifyBelChange(lut_b->bel, lut_b);

                        bool mux_legal = true;
                        CellInfo *late_drv = late_net->driver.cell;
                        if (late_drv != nullptr && late_drv->bel != BelId() && is_logic_tile(late_drv->bel)) {
                            notifyBelChange(late_drv->bel, late_drv);
                            mux_legal = ctx->isBelLocationValid(late_drv->bel);
                        }
                        if (mux_legal) {
                            mux_legal = ctx->isBelLocationValid(lut_b->bel);
                            if (!mux_legal) {
                                ctx->unbindBel(old_bel_b);
                                if (ff_child)
                                    ctx->unbindBel(old_bel_ff);
                                if (ctx->isBelLocationValid(old_bel_b)) {
                                    const int max_rad = ff_child ? 6 : RELOC_RADIUS;
                                    for (int rad = 0; rad <= max_rad && !mux_legal; rad++) {
                                        for (int dx = -rad; dx <= rad && !mux_legal; dx++) {
                                            for (int dy = -rad; dy <= rad && !mux_legal; dy++) {
                                                if (std::max(std::abs(dx), std::abs(dy)) != rad)
                                                    continue;
                                                int x = loc_b.x + dx, y = loc_b.y + dy;
                                                if (x < 0 || y < 0 || x >= grid_x || y >= grid_y)
                                                    continue;
                                                for (BelId b : ctx->getBelsByTile(x, y)) {
                                                    if (ctx->getBelType(b) != id_SLICE_LUTX || !ctx->checkBelAvail(b) ||
                                                        !lut_b->testRegion(b))
                                                        continue;
                                                    const int bz = ctx->getBelLocation(b).z & 0xF;
                                                    if (bz != BEL_6LUT && bz != BEL_5LUT)
                                                        continue;
                                                    BelId fb;
                                                    if (ff_child) {
                                                        fb = paired_ff_site(b);
                                                        if (fb == BelId() || !ctx->checkBelAvail(fb) ||
                                                            !ff_child->testRegion(fb))
                                                            continue;
                                                    }
                                                    ctx->bindBel(b, lut_b, old_str_b);
                                                    if (ff_child)
                                                        ctx->bindBel(fb, ff_child, old_str_ff);
                                                    if (ctx->isBelLocationValid(b)) {
                                                        mux_legal = true;
                                                        break;
                                                    }
                                                    if (ff_child)
                                                        ctx->unbindBel(fb);
                                                    ctx->unbindBel(b);
                                                }
                                            }
                                        }
                                    }
                                }
                                if (!mux_legal) {
                                    ctx->bindBel(old_bel_b, lut_b, old_str_b);
                                    if (ff_child)
                                        ctx->bindBel(old_bel_ff, ff_child, old_str_ff);
                                }
                            }
                        }

                        if (!mux_legal) {
                            for (int k = 0; k < 6; k++)
                                if (lut_b->ports.count(phys_pins[k]))
                                    lut_b->disconnectPort(phys_pins[k]);
                            for (int k = 0; k < 6; k++)
                                lut_b->ports.erase(phys_pins[k]);
                            for (const auto &op : old_in_b) {
                                lut_b->addInput(op.first);
                                if (op.second != nullptr)
                                    lut_b->connectPort(op.first, op.second);
                            }
                            lut_b->params = old_params_b;
                            lut_b->attrs = old_attrs_b;
                            update_lut_tag(lut_b);
                            notifyBelChange(lut_b->bel, lut_b);
                            rollback_created();
                            if (late_drv != nullptr && late_drv->bel != BelId() && is_logic_tile(late_drv->bel))
                                notifyBelChange(late_drv->bel, late_drv);
                            continue;
                        }

                        // 2-stage Shannon bypass succeeded!
                        touched.insert(lut_b->name);
                        touched.insert(lut_a->name);
                        for (const auto &pr : created)
                            touched.insert(pr.first->name);
                        total_bypass_new_luts += int(created.size());
                        total_shannon_new_luts += int(created.size());
                        round_added_luts += int(created.size());
                        total_bypassed++;
                        collapsed++;
                        break;
                    }

                    const bool can_rewrite_a = (pa.net->users.entries() == 1 && lut_a->cluster == ClusterId() &&
                                                lut_a->constr_children.empty() && lut_a->belStrength <= STRENGTH_STRONG);
                    if (!can_rewrite_a && total_disj_new_luts >= max_disj_new)
                        continue;

                    // Place LUT_R near the midpoint of its latest input driver and loc_b when creating a new LUT_R
                    Loc loc_r_est = loc_a;
                    if (!can_rewrite_a) {
                        Loc worst_r_drv = loc_b;
                        delay_t wr_arr = std::numeric_limits<delay_t>::min();
                        for (int i = 0; i < fn_r.n_in; i++) {
                            CellInfo *d = fn_r.inputs[i]->driver.cell;
                            if (d == nullptr || d->bel == BelId())
                                continue;
                            delay_t da, ds;
                            if (!tmg.get_arrival_slack(CellPortKey(d->name, fn_r.inputs[i]->driver.port), da, ds))
                                continue;
                            Loc dl = ctx->getBelLocation(d->bel);
                            delay_t a_est = da + realistic_delay(d, dl, fn_r.inputs[i]->driver.port, loc_b, phys_pins[i]);
                            if (a_est > wr_arr) {
                                wr_arr = a_est;
                                worst_r_drv = dl;
                            }
                        }
                        loc_r_est = Loc((worst_r_drv.x + loc_b.x) / 2, (worst_r_drv.y + loc_b.y) / 2, 0);
                    }
                    delay_t r_arr = std::numeric_limits<delay_t>::min();
                    for (int i = 0; i < fn_r.n_in; i++) {
                        CellInfo *d = fn_r.inputs[i]->driver.cell;
                        if (d == nullptr || d->bel == BelId())
                            continue;
                        delay_t da, ds;
                        if (!tmg.get_arrival_slack(CellPortKey(d->name, fn_r.inputs[i]->driver.port), da, ds))
                            continue;
                        r_arr = std::max(r_arr, da + realistic_delay(d, ctx->getBelLocation(d->bel),
                                                                     fn_r.inputs[i]->driver.port, loc_r_est,
                                                                     phys_pins[i]));
                    }
                    if (r_arr == std::numeric_limits<delay_t>::min())
                        continue;
                    r_arr += 50; // LUT_R comb delay
                    const delay_t r_at_b =
                            r_arr + std::max<delay_t>(LUT_TO_LUT_MIN_PS, predictDelay(loc_r_est, id_O6, loc_b, id_A1));
                    delay_t late_at_b = std::numeric_limits<delay_t>::min();
                    {
                        CellInfo *ld = late_net->driver.cell;
                        delay_t da, ds;
                        if (ld != nullptr && ld->bel != BelId() &&
                            tmg.get_arrival_slack(CellPortKey(ld->name, late_net->driver.port), da, ds))
                            late_at_b = da + realistic_delay(ld, ctx->getBelLocation(ld->bel), late_net->driver.port,
                                                             loc_b, id_A6);
                    }
                    const delay_t bp_branch_arr = std::max(r_at_b, late_at_b);
                    // Apples-to-apples comparison against pa_real:
                    // For 0-cost in-place rewrite (can_rewrite_a), accept whenever late_net strictly
                    // improves by >= MIN_GAIN_PS and remaining LUT_A inputs don't worsen (so tied sibling
                    // inputs in LUT_A don't block shrinking LUT_A and pulling late_net directly into LUT_B).
                    const bool bp_gain_ok =
                            can_rewrite_a
                                    ? (late_at_b != std::numeric_limits<delay_t>::min() &&
                                       late_at_b <= pa_real - MIN_GAIN_PS && r_at_b <= pa_real + 20)
                                    : (bp_branch_arr <= pa_real - BYPASS_MIN_GAIN_PS);
                    if (!bp_gain_ok) {
                        if (ctx->verbose && cd.slack < 0)
                            log_info("    lut-bypass skip %s <- %s: bp_branch=%.3f vs pa_real=%.3f (r_arr=%.3f)\n",
                                     ctx->nameOf(lut_b), ctx->nameOf(lut_a), ctx->getDelayNS(bp_branch_arr),
                                     ctx->getDelayNS(pa_real), ctx->getDelayNS(r_arr));
                        continue;
                    }

                    // Execute bypass: either rewrite LUT_A in-place (0 extra LUTs) or create standalone LUT_R
                    CellInfo *lut_r = nullptr;
                    NetInfo *net_r = nullptr;
                    if (can_rewrite_a) {
                        net_r = pa.net;
                    } else {
                        do
                            bp_uid++;
                        while (ctx->cells.count(ctx->idf("%s$bp%d", lut_b->name.c_str(ctx), bp_uid)) ||
                               ctx->nets.count(ctx->idf("%s$bp%d$O", lut_b->name.c_str(ctx), bp_uid)) ||
                               ctx->net_aliases.count(ctx->idf("%s$bp%d$O", lut_b->name.c_str(ctx), bp_uid)));
                        lut_r = ctx->createCell(ctx->idf("%s$bp%d", lut_b->name.c_str(ctx), bp_uid), id_SLICE_LUTX);
                        lut_r->region = lut_b->region;
                        lut_r->addOutput(id_O6);
                        lut_r->attrs[id_X_ORIG_PORT_O6] = std::string("O");
                        net_r = ctx->createNet(ctx->idf("%s$bp%d$O", lut_b->name.c_str(ctx), bp_uid));
                        lut_r->connectPort(id_O6, net_r);
                        for (int k = 0; k < fn_r.n_in; k++) {
                            lut_r->addInput(phys_pins[k]);
                            lut_r->connectPort(phys_pins[k], fn_r.inputs[k]);
                            lut_r->attrs[ctx->idf("X_ORIG_PORT_A%d", k + 1)] = stringf("I%d", k);
                        }
                        lut_r->attrs[id_X_ORIG_TYPE] = stringf("LUT%d", fn_r.n_in);
                        lut_r->params[id_INIT] = Property(fn_r.tt, 1 << fn_r.n_in);
                        init_new_lut_tag(lut_r);

                        // Check LUT_R input drivers stay legal and find a legal site near loc_b
                        bool r_ok = true;
                        for (int k = 0; k < fn_r.n_in; k++) {
                            CellInfo *drv = fn_r.inputs[k]->driver.cell;
                            if (drv != nullptr && drv->bel != BelId() && is_logic_tile(drv->bel)) {
                                notifyBelChange(drv->bel, drv);
                                if (!ctx->isBelLocationValid(drv->bel)) {
                                    r_ok = false;
                                    break;
                                }
                            }
                        }
                        BelId r_bel;
                        const bool cap_bp_density = (ctx->cells.size() > 25000);
                        for (int rad = 0; r_ok && rad <= BYPASS_PLACE_RADIUS && r_bel == BelId(); rad++) {
                            for (int dx = -rad; dx <= rad && r_bel == BelId(); dx++) {
                                for (int dy = -rad; dy <= rad && r_bel == BelId(); dy++) {
                                    if (std::max(std::abs(dx), std::abs(dy)) != rad)
                                        continue;
                                    int x = loc_r_est.x + dx, y = loc_r_est.y + dy;
                                    if (x < 0 || y < 0 || x >= grid_x || y >= grid_y)
                                        continue;
                                    if (cap_bp_density) {
                                        int used_luts = 0;
                                        for (BelId b : ctx->getBelsByTile(x, y))
                                            if (ctx->getBelType(b) == id_SLICE_LUTX && !ctx->checkBelAvail(b))
                                                used_luts++;
                                        if (used_luts >= 5)
                                            continue;
                                    }
                                    for (BelId b : ctx->getBelsByTile(x, y)) {
                                        if (ctx->getBelType(b) != id_SLICE_LUTX || !ctx->checkBelAvail(b) ||
                                            !lut_r->testRegion(b))
                                            continue;
                                        if ((ctx->getBelLocation(b).z & 0xF) != BEL_6LUT)
                                            continue;
                                        ctx->bindBel(b, lut_r, STRENGTH_WEAK);
                                        if (ctx->isBelLocationValid(b)) {
                                            r_bel = b;
                                            break;
                                        }
                                        ctx->unbindBel(b);
                                    }
                                }
                            }
                        }
                        if (r_bel == BelId()) {
                            erase_new_lut(lut_r, net_r);
                            continue;
                        }
                        // Re-verify actual placed LUT_R timing so a displaced r_bel never regresses WNS
                        const Loc actual_loc_r = ctx->getBelLocation(r_bel);
                        delay_t actual_r_arr = std::numeric_limits<delay_t>::min();
                        for (int i = 0; i < fn_r.n_in; i++) {
                            CellInfo *d = fn_r.inputs[i]->driver.cell;
                            if (d == nullptr || d->bel == BelId())
                                continue;
                            delay_t da, ds;
                            if (!tmg.get_arrival_slack(CellPortKey(d->name, fn_r.inputs[i]->driver.port), da, ds))
                                continue;
                            actual_r_arr = std::max(actual_r_arr,
                                                    da + predictDelay(ctx->getBelLocation(d->bel),
                                                                      fn_r.inputs[i]->driver.port, actual_loc_r,
                                                                      phys_pins[i]));
                        }
                        const delay_t actual_bp_arr =
                                actual_r_arr + 50 +
                                std::max<delay_t>(LUT_TO_LUT_MIN_PS, predictDelay(actual_loc_r, id_O6, loc_b, id_A1));
                        if (actual_r_arr == std::numeric_limits<delay_t>::min() ||
                            actual_bp_arr > pa_real - BYPASS_MIN_GAIN_PS) {
                            erase_new_lut(lut_r, net_r);
                            continue;
                        }
                    }

                    LutFn fn_b_new;
                    if (!compose_bypass(fn_b, pa.net, late_net, net_r, c0, c1, fn_b_new)) {
                        if (lut_r != nullptr)
                            erase_new_lut(lut_r, net_r);
                        continue;
                    }

                    // Save LUT_B (and LUT_A if rewritten in-place) for exact rollback
                    const auto old_params_b = lut_b->params;
                    const auto old_attrs_b = lut_b->attrs;
                    std::vector<std::pair<IdString, NetInfo *>> old_in_b;
                    for (int k = 0; k < 6; k++)
                        if (lut_b->ports.count(phys_pins[k]))
                            old_in_b.emplace_back(phys_pins[k], lut_b->getPort(phys_pins[k]));
                    const BelId old_bel_b = lut_b->bel;
                    const PlaceStrength old_str_b = lut_b->belStrength;
                    CellInfo *ff_child = (lut_b->cluster == lut_b->name && lut_b->constr_children.size() == 1)
                                                 ? lut_b->constr_children.front()
                                                 : nullptr;
                    const BelId old_bel_ff = ff_child ? ff_child->bel : BelId();
                    const PlaceStrength old_str_ff = ff_child ? ff_child->belStrength : STRENGTH_WEAK;

                    const auto old_params_a = can_rewrite_a ? lut_a->params : decltype(lut_a->params){};
                    const auto old_attrs_a = can_rewrite_a ? lut_a->attrs : decltype(lut_a->attrs){};
                    std::vector<std::pair<IdString, NetInfo *>> old_in_a;
                    if (can_rewrite_a) {
                        for (int k = 0; k < 6; k++)
                            if (lut_a->ports.count(phys_pins[k]))
                                old_in_a.emplace_back(phys_pins[k], lut_a->getPort(phys_pins[k]));
                        apply_lut_fn(lut_a, fn_r);
                        notifyBelChange(lut_a->bel, lut_a);
                    }
                    apply_lut_fn(lut_b, fn_b_new);
                    notifyBelChange(lut_b->bel, lut_b);

                    CellInfo *late_drv = late_net->driver.cell;
                    bool bp_legal = true;
                    if (late_drv != nullptr && late_drv->bel != BelId() && is_logic_tile(late_drv->bel)) {
                        notifyBelChange(late_drv->bel, late_drv);
                        bp_legal = ctx->isBelLocationValid(late_drv->bel);
                    }
                    if (bp_legal && can_rewrite_a)
                        bp_legal = ctx->isBelLocationValid(lut_a->bel);
                    if (bp_legal) {
                        const bool needs_6 = (fn_b_new.n_in == 6);
                        const bool on_5 = (ctx->getBelLocation(lut_b->bel).z & 0xF) == BEL_5LUT;
                        if (needs_6 && on_5)
                            bp_legal = false;
                        else
                            bp_legal = ctx->isBelLocationValid(lut_b->bel);
                        if (!bp_legal) {
                            ctx->unbindBel(old_bel_b);
                            if (ff_child)
                                ctx->unbindBel(old_bel_ff);
                            if (ctx->isBelLocationValid(old_bel_b)) {
                                const int max_rad = (ff_child && on_5) ? 6 : RELOC_RADIUS;
                                for (int rad = 0; rad <= max_rad && !bp_legal; rad++) {
                                    for (int dx = -rad; dx <= rad && !bp_legal; dx++) {
                                        for (int dy = -rad; dy <= rad && !bp_legal; dy++) {
                                            if (std::max(std::abs(dx), std::abs(dy)) != rad)
                                                continue;
                                            int x = loc_b.x + dx, y = loc_b.y + dy;
                                            if (x < 0 || y < 0 || x >= grid_x || y >= grid_y)
                                                continue;
                                            for (BelId b : ctx->getBelsByTile(x, y)) {
                                                if (ctx->getBelType(b) != id_SLICE_LUTX || !ctx->checkBelAvail(b) ||
                                                    !lut_b->testRegion(b))
                                                    continue;
                                                const int bz = ctx->getBelLocation(b).z & 0xF;
                                                if (bz != BEL_6LUT && (needs_6 || bz != BEL_5LUT))
                                                    continue;
                                                BelId fb;
                                                if (ff_child) {
                                                    fb = paired_ff_site(b);
                                                    if (fb == BelId() || !ctx->checkBelAvail(fb) ||
                                                        !ff_child->testRegion(fb))
                                                        continue;
                                                }
                                                ctx->bindBel(b, lut_b, old_str_b);
                                                if (ff_child)
                                                    ctx->bindBel(fb, ff_child, old_str_ff);
                                                if (ctx->isBelLocationValid(b) &&
                                                    (!can_rewrite_a || ctx->isBelLocationValid(lut_a->bel))) {
                                                    bp_legal = true;
                                                    break;
                                                }
                                                if (ff_child)
                                                    ctx->unbindBel(fb);
                                                ctx->unbindBel(b);
                                            }
                                        }
                                    }
                                }
                            }
                            if (!bp_legal) {
                                ctx->bindBel(old_bel_b, lut_b, old_str_b);
                                if (ff_child)
                                    ctx->bindBel(old_bel_ff, ff_child, old_str_ff);
                            }
                        }
                    }

                    if (!bp_legal) {
                        for (int k = 0; k < 6; k++)
                            if (lut_b->ports.count(phys_pins[k]))
                                lut_b->disconnectPort(phys_pins[k]);
                        for (int k = 0; k < 6; k++)
                            lut_b->ports.erase(phys_pins[k]);
                        for (const auto &op : old_in_b) {
                            lut_b->addInput(op.first);
                            if (op.second != nullptr)
                                lut_b->connectPort(op.first, op.second);
                        }
                        lut_b->params = old_params_b;
                        lut_b->attrs = old_attrs_b;
                        update_lut_tag(lut_b);
                        notifyBelChange(lut_b->bel, lut_b);
                        if (can_rewrite_a) {
                            for (int k = 0; k < 6; k++)
                                if (lut_a->ports.count(phys_pins[k]))
                                    lut_a->disconnectPort(phys_pins[k]);
                            for (int k = 0; k < 6; k++)
                                lut_a->ports.erase(phys_pins[k]);
                            for (const auto &op : old_in_a) {
                                lut_a->addInput(op.first);
                                if (op.second != nullptr)
                                    lut_a->connectPort(op.first, op.second);
                            }
                            lut_a->params = old_params_a;
                            lut_a->attrs = old_attrs_a;
                            update_lut_tag(lut_a);
                            notifyBelChange(lut_a->bel, lut_a);
                        }
                        if (lut_r != nullptr)
                            erase_new_lut(lut_r, net_r);
                        if (late_drv != nullptr && late_drv->bel != BelId() && is_logic_tile(late_drv->bel))
                            notifyBelChange(late_drv->bel, late_drv);
                        continue;
                    }

                    // Bypass succeeded!
                    touched.insert(lut_b->name);
                    touched.insert(lut_a->name);
                    if (lut_r != nullptr) {
                        touched.insert(lut_r->name);
                        total_bypass_new_luts++;
                        total_disj_new_luts++;
                        round_added_luts++;
                    }
                    total_bypassed++;
                    collapsed++;
                    break;
                }

                // Evaluate predicted arrival of the substituted LUT_A inputs at loc_b:
                // accept whenever the absorbed LUT_A branch itself improves by >= MIN_GAIN_PS
                // (even if a sibling input of LUT_B is currently tied with pa.arr!).
                pool<IdString> fn_a_nets;
                for (int i = 0; i < fn_a.n_in; i++)
                    fn_a_nets.insert(fn_a.inputs[i]->name);
                delay_t branch_arr = std::numeric_limits<delay_t>::min();
                for (int i = 0; i < merged.n_in; i++) {
                    if (!fn_a_nets.count(merged.inputs[i]->name))
                        continue;
                    CellInfo *drv = merged.inputs[i]->driver.cell;
                    if (drv == nullptr || drv->bel == BelId())
                        continue;
                    delay_t da, ds;
                    if (!tmg.get_arrival_slack(CellPortKey(drv->name, merged.inputs[i]->driver.port), da, ds))
                        continue;
                    delay_t d = realistic_delay(drv, ctx->getBelLocation(drv->bel), merged.inputs[i]->driver.port,
                                                loc_b, phys_pins[i]);
                    branch_arr = std::max(branch_arr, da + d);
                }
                if (branch_arr == std::numeric_limits<delay_t>::min() || branch_arr > pa_real - MIN_GAIN_PS)
                    continue;

                // Save LUT_B state for exact rollback if slice legality fails
                const auto old_params = lut_b->params;
                const auto old_attrs = lut_b->attrs;
                std::vector<std::pair<IdString, NetInfo *>> old_in_ports;
                for (int k = 0; k < 6; k++)
                    if (lut_b->ports.count(phys_pins[k]))
                        old_in_ports.emplace_back(phys_pins[k], lut_b->getPort(phys_pins[k]));
                const BelId old_bel_b = lut_b->bel;
                const PlaceStrength old_str_b = lut_b->belStrength;
                CellInfo *ff_child = (lut_b->cluster == lut_b->name && lut_b->constr_children.size() == 1)
                                             ? lut_b->constr_children.front()
                                             : nullptr;
                const BelId old_bel_ff = ff_child ? ff_child->bel : BelId();
                const PlaceStrength old_str_ff = ff_child ? ff_child->belStrength : STRENGTH_WEAK;

                // Track newly added input nets so we verify their drivers' slices too
                pool<IdString> old_net_set;
                for (const auto &op : old_in_ports)
                    if (op.second != nullptr)
                        old_net_set.insert(op.second->name);
                std::vector<CellInfo *> new_drivers;
                for (int i = 0; i < merged.n_in; i++) {
                    if (!old_net_set.count(merged.inputs[i]->name)) {
                        CellInfo *drv = merged.inputs[i]->driver.cell;
                        if (drv != nullptr && drv->bel != BelId() && is_logic_tile(drv->bel))
                            new_drivers.push_back(drv);
                    }
                }

                apply_lut_fn(lut_b, merged);
                notifyBelChange(lut_b->bel, lut_b);

                auto check_drivers_legal = [&]() {
                    for (CellInfo *drv : new_drivers) {
                        notifyBelChange(drv->bel, drv);
                        if (!ctx->isBelLocationValid(drv->bel))
                            return false;
                    }
                    return true;
                };

                bool legal = check_drivers_legal();
                if (legal) {
                    const bool needs_6lut = (merged.n_in == 6);
                    const bool on_5lut = (ctx->getBelLocation(lut_b->bel).z & 0xF) == BEL_5LUT;
                    if (needs_6lut && on_5lut)
                        legal = false;
                    else
                        legal = ctx->isBelLocationValid(lut_b->bel);

                    // If LUT_B no longer fits in its current site (e.g. grew to 6 inputs on a 5LUT or
                    // shared a subslice with a partner LUT), relocate it to a nearby free 6LUT site.
                    if (!legal) {
                        ctx->unbindBel(old_bel_b);
                        if (ff_child)
                            ctx->unbindBel(old_bel_ff);
                        bool vac_ok = ctx->isBelLocationValid(old_bel_b);
                        if (vac_ok) {
                            const int max_rad = (ff_child && on_5lut) ? 6 : RELOC_RADIUS;
                            for (int r = 0; r <= max_rad && !legal; r++) {
                                for (int dx = -r; dx <= r && !legal; dx++) {
                                    for (int dy = -r; dy <= r && !legal; dy++) {
                                        if (std::max(std::abs(dx), std::abs(dy)) != r)
                                            continue;
                                        int x = loc_b.x + dx, y = loc_b.y + dy;
                                        if (x < 0 || y < 0 || x >= grid_x || y >= grid_y)
                                            continue;
                                        for (BelId b : ctx->getBelsByTile(x, y)) {
                                            if (ctx->getBelType(b) != id_SLICE_LUTX || !ctx->checkBelAvail(b))
                                                continue;
                                            if (!lut_b->testRegion(b))
                                                continue;
                                            const int bz = ctx->getBelLocation(b).z & 0xF;
                                            if (bz != BEL_6LUT && (needs_6lut || bz != BEL_5LUT))
                                                continue;
                                            BelId fb;
                                            if (ff_child) {
                                                fb = paired_ff_site(b);
                                                if (fb == BelId() || !ctx->checkBelAvail(fb) ||
                                                    !ff_child->testRegion(fb))
                                                    continue;
                                            }
                                            ctx->bindBel(b, lut_b, old_str_b);
                                            if (ff_child)
                                                ctx->bindBel(fb, ff_child, old_str_ff);
                                            if (ctx->isBelLocationValid(b) && check_drivers_legal()) {
                                                legal = true;
                                                break;
                                            }
                                            if (ff_child)
                                                ctx->unbindBel(fb);
                                            ctx->unbindBel(b);
                                        }
                                    }
                                }
                            }
                        }
                        if (!legal) {
                            ctx->bindBel(old_bel_b, lut_b, old_str_b);
                            if (ff_child)
                                ctx->bindBel(old_bel_ff, ff_child, old_str_ff);
                        }
                    }
                }

                if (!legal) {
                    // Exact rollback
                    for (int k = 0; k < 6; k++)
                        if (lut_b->ports.count(phys_pins[k]))
                            lut_b->disconnectPort(phys_pins[k]);
                    for (int k = 0; k < 6; k++)
                        lut_b->ports.erase(phys_pins[k]);
                    for (const auto &op : old_in_ports) {
                        lut_b->addInput(op.first);
                        if (op.second != nullptr)
                            lut_b->connectPort(op.first, op.second);
                    }
                    lut_b->params = old_params;
                    lut_b->attrs = old_attrs;
                    update_lut_tag(lut_b);
                    notifyBelChange(lut_b->bel, lut_b);
                    for (CellInfo *drv : new_drivers)
                        notifyBelChange(drv->bel, drv);
                    continue;
                }

                // Success!
                touched.insert(lut_b->name);
                touched.insert(lut_a->name);
                if (!is_fo1) {
                    if (is_lut2_tiny && total_lut2_dup_merges < 2000)
                        total_lut2_dup_merges++;
                    else
                        total_dup_merges++;
                }
                collapsed++;
                break;
            }
        }

        // Sweep any free-standing LUT_A cells that became completely unused (0 users on O6)
        std::vector<IdString> dead_cells;
        std::vector<IdString> dead_nets;
        for (auto &cell : ctx->cells) {
            CellInfo *ci = cell.second.get();
            if (ci->type != id_SLICE_LUTX || ci->cluster != ClusterId() || !ci->constr_children.empty() ||
                ci->belStrength > STRENGTH_STRONG)
                continue;
            if (ci->attrs.count(id_X_LUT_AS_SRL) || ci->attrs.count(id_X_LUT_AS_DRAM))
                continue;
            NetInfo *o6 = ci->getPort(id_O6);
            if (o6 == nullptr || !o6->users.empty())
                continue;
            bool other_out = false;
            for (const auto &p : ci->ports)
                if (p.second.type == PORT_OUT && p.first != id_O6 && p.second.net != nullptr &&
                    !p.second.net->users.empty())
                    other_out = true;
            if (other_out)
                continue;
            if (touched.count(ci->name)) {
                dead_cells.push_back(ci->name);
                dead_nets.push_back(o6->name);
            }
        }
        for (IdString cname : dead_cells) {
            CellInfo *ci = ctx->cells.at(cname).get();
            if (ci->bel != BelId())
                ctx->unbindBel(ci->bel);
            std::vector<IdString> ports_to_disc;
            for (auto &p : ci->ports)
                if (p.second.net != nullptr)
                    ports_to_disc.push_back(p.first);
            for (IdString p : ports_to_disc)
                ci->disconnectPort(p);
            ctx->cells.erase(cname);
        }
        for (IdString nname : dead_nets) {
            if (ctx->nets.count(nname) && ctx->nets.at(nname)->users.empty() &&
                ctx->nets.at(nname)->driver.cell == nullptr) {
                ctx->net_aliases.erase(nname);
                ctx->nets.erase(nname);
            }
        }
        if (!dead_cells.empty())
            total_removed += int(dead_cells.size());
        if (collapsed > 0 || !dead_cells.empty()) {
            ctx->assignArchInfo();
            assign_cell_tags();
        }

        total_collapsed += collapsed;
        if (ctx->verbose)
            log_info("    lut-collapse round %d: WNS %.3f ns, %d collapsed (%zu dead LUTs removed)\n", round,
                     ctx->getDelayNS(wns), collapsed, dead_cells.size());
        if (collapsed == 0)
            break;
        if (ctx->cells.size() > 25000 && round >= 2 && wns >= 200 && wns <= prev_wns && collapsed < 32)
            break;
        prev_wns = wns;
    }

    if (total_collapsed > 0 || total_ce_unfolded > 0) {
        ctx->assignArchInfo();
        assign_cell_tags();
        log_info("lut-collapse: %d critical LUT merges (%d late-signal bypasses, %d CE unfolds, +%d/-%d LUTs), WNS %.3f ns -> %.3f ns\n",
                 total_collapsed, total_bypassed, total_ce_unfolded, total_bypass_new_luts, total_removed,
                 ctx->getDelayNS(initial_wns), ctx->getDelayNS(final_wns));
    }
    return total_collapsed + total_ce_unfolded;
}

NEXTPNR_NAMESPACE_END

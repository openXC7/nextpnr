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

// -o slice-cluster: connectivity-driven clustering of slice logic (a prototype).
//
// nextpnr has no packing step that decides which cells share a slice: the placer's legaliser fills slices with
// whatever lands nearby.  Vivado packs by connectivity, and keeps markedly more connections inside a slice (on the
// designs measured, nextpnr's packing leaves 11-12% more connections crossing a site boundary, almost all of them into
// LUT inputs).  This step groups slice logic before placement, in the manner of VPR's AAPack:
//
//   units     a LUT with the flip-flops already paired with it (pack_lutffs), a lone LUT, or a lone flip-flop
//   affinity  for every net of at most slice-cluster-fanout loads, each pair of units it joins gains 1/(units-1)
//   growth    a seed (the unit with the most affinity left) takes, one at a time, the unit it is most attracted to,
//             up to four (the four positions of a slice), if every flip-flop in the group has the same control set
//             (a slice has one clock, enable and reset) and the attraction is at least slice-cluster-min-gain
//
// A group becomes one cluster: unit k at position k of a slice, the flip-flops beside their LUTs as before.  Such a
// cluster may only be placed on the four positions of one slice (getClusterPlacement).  Shift registers, LUT-RAM,
// carry chains, wide muxes and anything with a BEL attribute are left as they are.

#include "pack.h"

#include <algorithm>
#include <queue>

#define HIMBAECHEL_CONSTIDS "uarch/xilinx/constids.inc"
#include "himbaechel_constids.h"

NEXTPNR_NAMESPACE_BEGIN

namespace {
struct ControlSet
{
    const NetInfo *clk = nullptr, *ce = nullptr, *sr = nullptr;
    bool clkinv = false, srinv = false, latch = false, sync = false;
    bool operator==(const ControlSet &o) const
    {
        return clk == o.clk && ce == o.ce && sr == o.sr && clkinv == o.clkinv && srinv == o.srinv &&
               latch == o.latch && sync == o.sync;
    }
};

ControlSet control_set(const CellInfo *ff)
{
    ControlSet c;
    c.clk = ff->getPort(id_CK);
    c.ce = ff->getPort(id_CE);
    c.sr = ff->getPort(id_SR);
    c.clkinv = int_or_default(ff->params, id_IS_C_INVERTED, 0) == 1;
    c.srinv = bool_or_default(ff->params, id_IS_R_INVERTED, false) ||
              bool_or_default(ff->params, id_IS_S_INVERTED, false) ||
              bool_or_default(ff->params, id_IS_CLR_INVERTED, false) ||
              bool_or_default(ff->params, id_IS_PRE_INVERTED, false);
    c.latch = ff->attrs.count(id_X_FF_AS_LATCH) != 0;
    c.sync = ff->attrs.count(id_X_FFSYNC) != 0;
    return c;
}
} // namespace

void XilinxPacker::pack_slice_clusters()
{
    auto &opts = ctx->args.options;
    if (!opts.count("slice-cluster"))
        return;
    const int fanout_cap = opts.count("slice-cluster-fanout") ? std::stoi(opts.at("slice-cluster-fanout").as<std::string>()) : 16;
    const double min_gain =
            opts.count("slice-cluster-min-gain") ? std::stod(opts.at("slice-cluster-min-gain").as<std::string>()) : 0.5;
    const int max_units = opts.count("slice-cluster-size") ? std::stoi(opts.at("slice-cluster-size").as<std::string>()) : 4;

    // ---- units ----
    struct Unit
    {
        CellInfo *root;
        std::vector<CellInfo *> cells; // root first
        bool has_ff = false;
        ControlSet ctrl;
        int cluster = -1;
    };
    std::vector<Unit> units;
    dict<IdString, int> unit_of;
    auto plain_lut = [&](const CellInfo *ci) {
        return ci->type == id_SLICE_LUTX && !bool_or_default(ci->attrs, id_X_LUT_AS_SRL) &&
               !bool_or_default(ci->attrs, id_X_LUT_AS_DRAM) && !ci->attrs.count(id_BEL);
    };
    for (auto &cell : ctx->cells) {
        CellInfo *ci = cell.second.get();
        Unit u;
        u.root = ci;
        u.cells.push_back(ci);
        if (plain_lut(ci)) {
            const bool own_cluster = ci->cluster == ci->name;
            if (ci->cluster != ClusterId() && !own_cluster)
                continue; // a member of something else (a carry chain, a mux tree)
            bool only_ffs = true;
            for (CellInfo *ch : ci->constr_children) {
                const bool beside = ch->type == id_SLICE_FFX && ch->constr_x == 0 && ch->constr_y == 0 &&
                                    !ch->constr_abs_z && !ch->attrs.count(id_BEL) &&
                                    (ch->constr_z == BEL_FF - BEL_6LUT || ch->constr_z == BEL_FF2 - BEL_6LUT);
                if (!beside)
                    only_ffs = false;
            }
            if (!only_ffs || ci->constr_abs_z)
                continue;
            for (CellInfo *ch : ci->constr_children) {
                u.cells.push_back(ch);
                ControlSet c = control_set(ch);
                if (u.has_ff && !(c == u.ctrl))
                    only_ffs = false;
                u.ctrl = c;
                u.has_ff = true;
            }
            if (!only_ffs)
                continue;
        } else if (ci->type == id_SLICE_FFX) {
            if (ci->cluster != ClusterId() || ci->attrs.count(id_BEL))
                continue;
            u.has_ff = true;
            u.ctrl = control_set(ci);
        } else {
            continue;
        }
        for (CellInfo *c : u.cells)
            unit_of[c->name] = int(units.size());
        units.push_back(std::move(u));
    }

    // ---- affinity ----
    std::vector<dict<int, double>> adj(units.size());
    const IdString vcc = ctx->id("$PACKER_VCC_NET"), gnd = ctx->id("$PACKER_GND_NET");
    int nets_used = 0;
    for (auto &net : ctx->nets) {
        NetInfo *ni = net.second.get();
        if (ni->name == vcc || ni->name == gnd || ni->driver.cell == nullptr)
            continue;
        if (int(ni->users.entries()) > fanout_cap)
            continue;
        std::vector<int> touched;
        auto add = [&](const CellInfo *c, IdString port) {
            if (c == nullptr || port == id_CK || port == id_CLK)
                return;
            auto f = unit_of.find(c->name);
            if (f != unit_of.end())
                touched.push_back(f->second);
        };
        add(ni->driver.cell, ni->driver.port);
        for (auto &usr : ni->users)
            add(usr.cell, usr.port);
        std::sort(touched.begin(), touched.end());
        touched.erase(std::unique(touched.begin(), touched.end()), touched.end());
        if (touched.size() < 2)
            continue;
        const double w = 1.0 / double(touched.size() - 1);
        for (size_t i = 0; i < touched.size(); i++)
            for (size_t j = i + 1; j < touched.size(); j++) {
                adj[touched[i]][touched[j]] += w;
                adj[touched[j]][touched[i]] += w;
            }
        nets_used++;
    }

    // ---- growth ----
    std::vector<int> order(units.size());
    std::vector<double> degree(units.size(), 0);
    for (size_t i = 0; i < units.size(); i++) {
        order[i] = int(i);
        for (auto &e : adj[i])
            degree[i] += e.second;
    }
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return degree[a] > degree[b]; });
    std::vector<std::vector<int>> groups;
    for (int seed : order) {
        if (units[seed].cluster != -1 || adj[seed].empty())
            continue;
        std::vector<int> g{seed};
        units[seed].cluster = int(groups.size());
        bool has_ff = units[seed].has_ff;
        ControlSet ctrl = units[seed].ctrl;
        dict<int, double> gain;
        auto absorb = [&](int u) {
            for (auto &e : adj[u])
                if (units[e.first].cluster == -1)
                    gain[e.first] += e.second;
            gain.erase(u);
        };
        absorb(seed);
        while (int(g.size()) < max_units) {
            int best = -1;
            double best_gain = min_gain - 1e-9;
            for (auto &e : gain) {
                const Unit &c = units[e.first];
                if (c.cluster != -1)
                    continue;
                if (has_ff && c.has_ff && !(c.ctrl == ctrl))
                    continue;
                if (e.second > best_gain || (e.second == best_gain && best != -1 && e.first < best)) {
                    best = e.first;
                    best_gain = e.second;
                }
            }
            if (best == -1)
                break;
            g.push_back(best);
            units[best].cluster = units[seed].cluster;
            if (!has_ff && units[best].has_ff) {
                has_ff = true;
                ctrl = units[best].ctrl;
            }
            absorb(best);
        }
        if (g.size() < 2) {
            units[seed].cluster = -1;
            continue;
        }
        groups.push_back(std::move(g));
    }

    // ---- clusters ----
    int clustered_units = 0, clustered_cells = 0;
    auto base_z = [](const CellInfo *c) { return c->type == id_SLICE_FFX ? int(BEL_FF) : int(BEL_6LUT); };
    for (auto &g : groups) {
        // the root is a LUT-led unit if there is one: a lone flip-flop's position keeps its LUT free
        std::stable_partition(g.begin(), g.end(), [&](int u) { return units[u].root->type == id_SLICE_LUTX; });
        CellInfo *root = units[g.front()].root;
        const int root_base = base_z(root);
        std::vector<CellInfo *> children;
        for (int k = 0; k < int(g.size()); k++) {
            Unit &u = units[g[k]];
            const int unit_base = base_z(u.root);
            for (CellInfo *c : u.cells) {
                const int within = (c == u.root) ? 0 : c->constr_z; // the flip-flop beside its LUT
                if (c != root) {
                    c->cluster = root->name;
                    c->constr_x = 0;
                    c->constr_y = 0;
                    c->constr_abs_z = false;
                    c->constr_z = 16 * k + unit_base + within - root_base;
                    children.push_back(c);
                }
                if (c != root)
                    c->constr_children.clear();
                clustered_cells++;
            }
            clustered_units++;
        }
        root->cluster = root->name;
        root->constr_abs_z = false;
        root->constr_children = children;
        uarch->slice_cluster_roots.insert(root->name);
    }
    log_info("slice-cluster: %d units (%d nets of at most %d loads), %d clusters of %d units and %d cells "
             "(mean %.2f units)\n",
             int(units.size()), nets_used, fanout_cap, int(groups.size()), clustered_units, clustered_cells,
             groups.empty() ? 0.0 : double(clustered_units) / groups.size());
}

NEXTPNR_NAMESPACE_END

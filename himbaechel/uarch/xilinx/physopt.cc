/*
 *  nextpnr -- Next Generation Place and Route
 *
 *  Re-mapping the logic of critical paths in the placed design (-o physopt).
 *
 *  The synthesis maps logic to LUTs before anything is placed, for delays it has to guess: every net costs the same,
 *  or costs by its fanout.  After placement the arrival time of every signal is known, and the same logic can be
 *  covered again so that the signals that really are late pass through the fewest LUTs, at the cost of the ones with
 *  time to spare.  Vivado calls this phys_opt (and does more under that name); this is the first piece of it here.
 *
 *  A round:
 *    1. Time the placed design.  The LUTs whose outputs have slack within a margin of the worst are the critical
 *       ones; those that feed one another form windows.  A LUT feeding only LUTs of a window joins it, so the mapper
 *       has that logic to rearrange as well.  Only free-standing LUTs are taken: one bound to a flip-flop, a carry
 *       chain, a wide mux or a LUT5/LUT6 pair by a cluster stays, as the boundary of a window.
 *    2. A window is a network of truth tables with inputs (nets from outside, each with the arrival time at the
 *       window's pins) and outputs (nets read outside, each with the time by which it is required).  ABC maps it
 *       again for those times (physopt_abc.cc), a LUT costing its own delay plus the window's average net.
 *    3. The new cover is taken only if it is the same function -- ABC proves its cover equivalent to the window
 *       (a SAT miter), and both are simulated here on random inputs, which checks the BLIF round trip -- and its
 *       worst slack, by the same delay model applied to both, is better by a useful amount.
 *    4. The old LUTs leave, the new ones are made as the packer would make them, and each takes the site, among
 *       those freed and the free ones around them, where its own slack by the predicted delays is best.
 *  Routing has not happened yet, so nothing is ripped up; the router sees the new netlist.
 *
 *  Permission to use, copy, modify, and/or distribute this software for any
 *  purpose with or without fee is hereby granted, provided that the above
 *  copyright notice and this permission notice appear in all copies.
 */

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <queue>
#include <random>
#include <sstream>

#include "log.h"
#include "nextpnr.h"
#include "timing.h"
#include "util.h"

#include "extra_data.h"
#include "physopt_abc.h"
#include "xilinx.h"

#define HIMBAECHEL_CONSTIDS "uarch/xilinx/constids.inc"
#include "himbaechel_constids.h"

NEXTPNR_NAMESPACE_BEGIN

namespace {

constexpr int MAX_WINDOW_LUTS = 400;
constexpr int MIN_WINDOW_LUTS = 2;
constexpr int NEIGHBOUR_TILES = 2;    // free LUT sites this far from a freed one are offered to the new LUTs
constexpr int FALLBACK_RADIUS = 24;   // and if those run out, any free site this far from the window's centre
constexpr double UNTIMED_REQUIRED_NS = 1e6;

// One LUT of a network: a truth table over its inputs, which are indices into the network's signals.
struct Node
{
    std::vector<int> ins;
    uint64_t tt = 0;
    int out = -1;
};

// A network of LUTs.  Signals 0..n_in-1 are the inputs; every node drives one further signal.
struct Network
{
    int n_in = 0;
    std::vector<Node> nodes;      // in topological order
    std::vector<int> outs;        // signals that leave
    int n_signals() const { return n_in + int(nodes.size()); }
};

uint64_t eval_node(const Node &n, const std::vector<uint64_t> &v)
{
    uint64_t r = 0;
    const int k = int(n.ins.size());
    for (int m = 0; m < (1 << k); m++) {
        if (!((n.tt >> m) & 1))
            continue;
        uint64_t t = ~uint64_t(0);
        for (int i = 0; i < k; i++)
            t &= ((m >> i) & 1) ? v[n.ins[i]] : ~v[n.ins[i]];
        r |= t;
    }
    return r;
}

// The outputs of a network for 64 input vectors at once.
std::vector<uint64_t> simulate(const Network &net, const std::vector<uint64_t> &inputs)
{
    std::vector<uint64_t> v(net.n_signals());
    std::copy(inputs.begin(), inputs.end(), v.begin());
    for (auto &n : net.nodes)
        v[n.out] = eval_node(n, v);
    std::vector<uint64_t> r;
    for (int o : net.outs)
        r.push_back(v[o]);
    return r;
}

// The latest arrival at each signal when every LUT costs `lut_delay`, and the worst slack at the outputs.
double model_slack(const Network &net, const std::vector<double> &arrival, const std::vector<double> &required,
                   double lut_delay, int *depth = nullptr)
{
    std::vector<double> t(net.n_signals(), 0);
    std::vector<int> d(net.n_signals(), 0);
    std::copy(arrival.begin(), arrival.end(), t.begin());
    int deepest = 0;
    for (auto &n : net.nodes) {
        double a = -1e9;
        int lv = 0;
        for (int i : n.ins) {
            a = std::max(a, t[i]);
            lv = std::max(lv, d[i]);
        }
        if (n.ins.empty())
            a = -1e9;
        t[n.out] = a + lut_delay;
        d[n.out] = lv + 1;
        deepest = std::max(deepest, lv + 1);
    }
    double slack = 1e9;
    for (size_t i = 0; i < net.outs.size(); i++)
        slack = std::min(slack, required[i] - t[net.outs[i]]);
    if (depth)
        *depth = deepest;
    return slack;
}

// Read the BLIF that ABC wrote: inputs i<n>, outputs o<n> in the order given to it, nodes in between.
bool read_blif(const std::string &path, int n_in, int n_out, Network &net, std::string &error)
{
    std::ifstream f(path);
    if (!f) {
        error = "cannot read " + path;
        return false;
    }
    std::vector<std::string> lines;
    {
        std::string line, joined;
        while (std::getline(f, line)) {
            if (!line.empty() && line.back() == '\\') {
                joined += line.substr(0, line.size() - 1) + " ";
                continue;
            }
            lines.push_back(joined + line);
            joined.clear();
        }
    }
    struct Raw
    {
        std::vector<std::string> ins;
        std::string out;
        std::vector<std::pair<std::string, char>> cover;
    };
    std::vector<Raw> raws;
    for (auto &l : lines) {
        std::istringstream is(l);
        std::string w;
        if (!(is >> w))
            continue;
        if (w == ".names") {
            Raw r;
            std::vector<std::string> names;
            while (is >> w)
                names.push_back(w);
            if (names.empty()) {
                error = "a .names line without a signal";
                return false;
            }
            r.out = names.back();
            names.pop_back();
            r.ins = names;
            raws.push_back(r);
        } else if (w[0] != '.' && w[0] != '#' && !raws.empty()) {
            Raw &r = raws.back();
            std::string v;
            if (r.ins.empty())
                r.cover.push_back({"", w[0]});
            else if (is >> v)
                r.cover.push_back({w, v[0]});
        } else if (w == ".latch" || w == ".subckt" || w == ".gate") {
            error = "unexpected " + w + " in the mapped network";
            return false;
        }
    }
    dict<std::string, int> signal;
    for (int i = 0; i < n_in; i++)
        signal["i" + std::to_string(i)] = i;
    net.n_in = n_in;
    // topological order: emit a node once all its inputs are known
    std::vector<bool> done(raws.size(), false);
    size_t emitted = 0;
    while (emitted < raws.size()) {
        bool progress = false;
        for (size_t ri = 0; ri < raws.size(); ri++) {
            if (done[ri])
                continue;
            Raw &r = raws[ri];
            bool ready = true;
            for (auto &i : r.ins)
                ready &= signal.count(i) > 0;
            if (!ready)
                continue;
            if (r.ins.size() > 6) {
                error = "a node of more than six inputs";
                return false;
            }
            Node n;
            for (auto &i : r.ins)
                n.ins.push_back(signal.at(i));
            const int k = int(r.ins.size());
            uint64_t on = 0;
            bool off_set = false;
            for (auto &c : r.cover) {
                off_set = c.second == '0';
                for (int m = 0; m < (1 << k); m++) {
                    bool match = true;
                    for (int i = 0; i < k; i++)
                        match &= c.first[i] == '-' || (c.first[i] == '1') == bool((m >> i) & 1);
                    if (match)
                        on |= uint64_t(1) << m;
                }
            }
            const uint64_t mask = k == 6 ? ~uint64_t(0) : ((uint64_t(1) << (1 << k)) - 1);
            n.tt = (off_set ? ~on : on) & mask;
            n.out = net.n_in + int(net.nodes.size());
            signal[r.out] = n.out;
            net.nodes.push_back(n);
            done[ri] = true;
            emitted++;
            progress = true;
        }
        if (!progress) {
            error = "the mapped network has a loop or an undriven signal";
            return false;
        }
    }
    for (int o = 0; o < n_out; o++) {
        auto found = signal.find("o" + std::to_string(o));
        if (found == signal.end()) {
            error = "output o" + std::to_string(o) + " is missing from the mapped network";
            return false;
        }
        net.outs.push_back(found->second);
    }
    return true;
}

void write_blif(const std::string &path, const Network &net)
{
    std::ofstream f(path);
    auto name = [&](int s) {
        for (size_t o = 0; o < net.outs.size(); o++)
            if (net.outs[o] == s)
                return "o" + std::to_string(o);
        return (s < net.n_in ? "i" : "n") + std::to_string(s);
    };
    f << ".model window\n.inputs";
    for (int i = 0; i < net.n_in; i++)
        f << " i" << i;
    f << "\n.outputs";
    for (size_t o = 0; o < net.outs.size(); o++)
        f << " o" << o;
    f << "\n";
    for (auto &n : net.nodes) {
        f << ".names";
        for (int i : n.ins)
            f << " " << name(i);
        f << " " << name(n.out) << "\n";
        const int k = int(n.ins.size());
        for (int m = 0; m < (1 << k); m++) {
            if (!((n.tt >> m) & 1))
                continue;
            for (int i = 0; i < k; i++)
                f << (((m >> i) & 1) ? '1' : '0');
            f << (k ? " 1\n" : "1\n");
        }
    }
    f << ".end\n";
}

// A directory of this process's own for the files handed to ABC and back (mkdtemp: a fresh name, mode 0700),
// removed with everything in it at the end of the pass.
struct TempDir
{
    std::string path;
    TempDir()
    {
        std::string pattern = (std::filesystem::temp_directory_path() / "nextpnr-physopt-XXXXXX").string();
        std::vector<char> name(pattern.begin(), pattern.end());
        name.push_back('\0');
        if (mkdtemp(name.data()) == nullptr)
            log_error("physopt: cannot make a temporary directory from '%s': %s\n", pattern.c_str(), strerror(errno));
        path = name.data();
    }
    ~TempDir()
    {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

} // namespace

void XilinxImpl::physopt_remap()
{
    if (!ctx->args.options.count("physopt"))
        return;
    const int rounds = std::max(1, std::atoi(ctx->args.options.at("physopt").as<std::string>().c_str()));
    double margin_ns = 0.5;
    if (ctx->args.options.count("physopt-margin"))
        margin_ns = std::atof(ctx->args.options.at("physopt-margin").as<std::string>().c_str());
    const bool verbose = getenv("PHYSOPT_VERBOSE") != nullptr;
    const TempDir tmp_dir;
    const std::string tmp = tmp_dir.path + "/window";

    // A LUT this pass may take apart: logic only, bound to nothing else.
    auto eligible = [&](const CellInfo *ci) {
        if (ci->type != id_SLICE_LUTX || ci->bel == BelId() || ci->belStrength > STRENGTH_STRONG)
            return false;
        if (ci->cluster != ClusterId() || !ci->constr_children.empty())
            return false;
        if (ci->attrs.count(id_X_LUT_AS_SRL) || ci->attrs.count(id_X_LUT_AS_DRAM))
            return false;
        if (!ci->attrs.count(id_X_ORIG_TYPE) || ci->attrs.at(id_X_ORIG_TYPE).as_string().compare(0, 3, "LUT") != 0)
            return false;
        if ((ctx->getBelLocation(ci->bel).z & 0xF) != BEL_6LUT)
            return false;
        const NetInfo *o = ci->getPort(id_O6);
        if (o == nullptr || o->users.empty())
            return false;
        for (auto &p : ci->ports) {
            if (p.second.type == PORT_OUT && p.first != id_O6 && p.second.net != nullptr)
                return false;
            if (p.second.type == PORT_IN && p.second.net != nullptr) {
                const std::string n = p.first.str(ctx);
                if (n.size() != 2 || n[0] != 'A' || n[1] < '1' || n[1] > '6')
                    return false;
                if (!ci->attrs.count(ctx->idf("X_ORIG_PORT_%s", n.c_str())))
                    return false;
            }
        }
        return true;
    };
    auto erase_net = [&](NetInfo *net) {
        const IdString name = net->name;
        ctx->nets.erase(name);
        ctx->net_aliases.erase(name);
    };
    auto worst_lut_slack = [&](TimingAnalyser &tmg) {
        delay_t worst = std::numeric_limits<delay_t>::max();
        for (auto &cell : ctx->cells) {
            delay_t a, s;
            for (auto &p : cell.second->ports)
                if (p.second.type == PORT_IN && p.second.net != nullptr &&
                    tmg.get_arrival_slack(CellPortKey(cell.first, p.first), a, s))
                    worst = std::min(worst, s);
        }
        return worst;
    };

    int serial = 0;
    for (int round = 0; round < rounds; round++) {
        TimingAnalyser tmg(ctx);
        tmg.setup_only = true;
        tmg.with_clock_skew = true;
        tmg.setup();
        const delay_t wns = worst_lut_slack(tmg);
        const delay_t threshold = wns + delay_t(margin_ns * 1000);

        // 1. the critical LUTs and the windows they form
        dict<IdString, int> window_of;
        std::vector<std::vector<CellInfo *>> windows;
        std::vector<delay_t> window_slack;
        auto lut_slack = [&](const CellInfo *ci, delay_t &s) {
            delay_t a;
            return tmg.get_arrival_slack(CellPortKey(ci->name, id_O6), a, s);
        };
        for (auto &cell : ctx->cells) {
            CellInfo *seed = cell.second.get();
            delay_t s;
            if (window_of.count(seed->name) || !eligible(seed) || !lut_slack(seed, s) || s > threshold)
                continue;
            const int w = int(windows.size());
            windows.emplace_back();
            window_slack.push_back(s);
            std::queue<CellInfo *> todo;
            todo.push(seed);
            window_of[seed->name] = w;
            while (!todo.empty() && int(windows[w].size()) < MAX_WINDOW_LUTS) {
                CellInfo *ci = todo.front();
                todo.pop();
                windows[w].push_back(ci);
                auto visit = [&](CellInfo *other) {
                    delay_t so;
                    if (other == nullptr || window_of.count(other->name) || !eligible(other) || !lut_slack(other, so) ||
                        so > threshold)
                        return;
                    window_of[other->name] = w;
                    window_slack[w] = std::min(window_slack[w], so);
                    todo.push(other);
                };
                for (auto &p : ci->ports) {
                    if (p.second.net == nullptr)
                        continue;
                    if (p.second.type == PORT_IN)
                        visit(p.second.net->driver.cell);
                    else
                        for (auto &u : p.second.net->users)
                            visit(u.cell);
                }
            }
            // what the queue still held when the window filled is left for another round
            while (!todo.empty()) {
                window_of.erase(todo.front()->name);
                todo.pop();
            }
        }
        // LUTs that feed only a window's LUTs join it
        for (size_t w = 0; w < windows.size(); w++) {
            for (size_t i = 0; i < windows[w].size() && int(windows[w].size()) < MAX_WINDOW_LUTS; i++) {
                for (auto &p : windows[w][i]->ports) {
                    if (p.second.type != PORT_IN || p.second.net == nullptr)
                        continue;
                    CellInfo *drv = p.second.net->driver.cell;
                    if (drv == nullptr || window_of.count(drv->name) || !eligible(drv))
                        continue;
                    bool all_inside = true;
                    for (auto &u : p.second.net->users)
                        all_inside &= window_of.count(u.cell->name) && window_of.at(u.cell->name) == int(w);
                    if (!all_inside)
                        continue;
                    window_of[drv->name] = int(w);
                    windows[w].push_back(drv);
                }
            }
        }
        std::vector<int> order;
        for (size_t w = 0; w < windows.size(); w++)
            if (int(windows[w].size()) >= MIN_WINDOW_LUTS)
                order.push_back(int(w));
        std::sort(order.begin(), order.end(), [&](int a, int b) { return window_slack[a] < window_slack[b]; });
        log_info("physopt: round %d: worst slack %.3f ns; %d windows of critical LUTs (slack below %.3f ns)\n", round + 1,
                 ctx->getDelayNS(wns), int(order.size()), ctx->getDelayNS(threshold));

        pool<IdString> touched; // cells changed this round, or at the edge of a change: their times are stale
        int taken = 0, luts_before = 0, luts_after = 0;
        for (int w : order) {
            auto &cells = windows[w];
            bool stale = false;
            for (auto ci : cells)
                stale |= touched.count(ci->name) > 0;
            if (stale)
                continue;

            // 2. the window as a network
            Network old_net;
            std::vector<NetInfo *> in_nets, out_nets;
            dict<IdString, int> in_index, cell_signal;
            pool<IdString> inside;
            for (auto ci : cells)
                inside.insert(ci->name);
            // inputs first, so that their signal numbers do not depend on the order of the LUTs
            for (auto ci : cells)
                for (auto &p : ci->ports) {
                    NetInfo *n = p.second.net;
                    if (p.second.type != PORT_IN || n == nullptr)
                        continue;
                    const bool from_inside = n->driver.cell != nullptr && inside.count(n->driver.cell->name);
                    if (!from_inside && !in_index.count(n->name)) {
                        in_index[n->name] = int(in_nets.size());
                        in_nets.push_back(n);
                    }
                }
            old_net.n_in = int(in_nets.size());
            // the LUTs in topological order
            std::vector<CellInfo *> sorted;
            {
                pool<IdString> placed_in_order;
                while (sorted.size() < cells.size()) {
                    bool progress = false;
                    for (auto ci : cells) {
                        if (placed_in_order.count(ci->name))
                            continue;
                        bool ready = true;
                        for (auto &p : ci->ports) {
                            NetInfo *n = p.second.net;
                            if (p.second.type != PORT_IN || n == nullptr || n->driver.cell == nullptr)
                                continue;
                            if (inside.count(n->driver.cell->name) && !placed_in_order.count(n->driver.cell->name))
                                ready = false;
                        }
                        if (!ready)
                            continue;
                        placed_in_order.insert(ci->name);
                        sorted.push_back(ci);
                        progress = true;
                    }
                    if (!progress)
                        break; // a combinational loop: leave this window alone
                }
            }
            if (sorted.size() != cells.size())
                continue;
            bool readable = true;
            for (auto ci : sorted) {
                // the truth table is indexed by the logical inputs I0.. that each physical pin A<n> stands for
                const std::string orig_type = ci->attrs.at(id_X_ORIG_TYPE).as_string();
                const int k = std::atoi(orig_type.c_str() + 3);
                const Property &init = ci->params.count(id_INIT) ? ci->params.at(id_INIT) : Property(0, 1 << k);
                if (k < 1 || k > 6 || init.is_string) {
                    readable = false;
                    break;
                }
                const uint64_t full = uint64_t(init.as_int64());
                std::vector<int> logical(k, -1); // signal on logical input I<n>, -1 if left open
                for (auto &p : ci->ports) {
                    NetInfo *n = p.second.net;
                    if (p.second.type != PORT_IN || n == nullptr)
                        continue;
                    const std::string orig =
                            ci->attrs.at(ctx->idf("X_ORIG_PORT_%s", p.first.c_str(ctx))).as_string();
                    const int li = orig.size() == 2 && orig[0] == 'I' ? orig[1] - '0' : -1;
                    if (li < 0 || li >= k) {
                        readable = false;
                        break;
                    }
                    const bool from_inside = n->driver.cell != nullptr && inside.count(n->driver.cell->name);
                    logical[li] = from_inside ? cell_signal.at(n->driver.cell->name) : in_index.at(n->name);
                }
                if (!readable)
                    break;
                // as a function of the distinct signals (an open input reads as 0)
                Node node;
                for (int s : logical)
                    if (s >= 0 && std::find(node.ins.begin(), node.ins.end(), s) == node.ins.end())
                        node.ins.push_back(s);
                for (int m = 0; m < (1 << node.ins.size()); m++) {
                    int idx = 0;
                    for (int li = 0; li < k; li++) {
                        if (logical[li] < 0)
                            continue;
                        const int pos = int(std::find(node.ins.begin(), node.ins.end(), logical[li]) - node.ins.begin());
                        if ((m >> pos) & 1)
                            idx |= 1 << li;
                    }
                    if ((full >> idx) & 1)
                        node.tt |= uint64_t(1) << m;
                }
                node.out = old_net.n_in + int(old_net.nodes.size());
                cell_signal[ci->name] = node.out;
                old_net.nodes.push_back(node);
            }
            if (!readable)
                continue;

            // times at the boundary, and what the nets inside cost on average
            std::vector<double> arrival(in_nets.size(), 0.0), required;
            std::vector<delay_t> in_source_arrival(in_nets.size(), 0);
            double inner_route = 0;
            int inner_arcs = 0;
            delay_t lut_delay = 0;
            for (auto ci : sorted) {
                DelayQuad dq;
                for (auto &p : ci->ports) {
                    NetInfo *n = p.second.net;
                    if (p.second.type != PORT_IN || n == nullptr)
                        continue;
                    if (ctx->getCellDelay(ci, p.first, id_O6, dq))
                        lut_delay = std::max(lut_delay, dq.maxDelay());
                    delay_t a = 0, s = 0;
                    const bool timed = tmg.get_arrival_slack(CellPortKey(ci->name, p.first), a, s);
                    if (in_index.count(n->name)) {
                        if (timed) {
                            double &t = arrival[in_index.at(n->name)];
                            t = std::max(t, double(ctx->getDelayNS(a)));
                        }
                    } else {
                        inner_route += ctx->getDelayNS(ctx->getNetinfoRouteDelay(n, PortRef{ci, p.first}));
                        inner_arcs++;
                    }
                }
            }
            for (size_t i = 0; i < in_nets.size(); i++) {
                delay_t a = 0, s = 0;
                if (in_nets[i]->driver.cell != nullptr &&
                    tmg.get_arrival_slack(CellPortKey(in_nets[i]->driver), a, s))
                    in_source_arrival[i] = a;
            }
            std::vector<delay_t> out_required;
            for (auto ci : sorted) {
                NetInfo *o = ci->getPort(id_O6);
                bool leaves = false;
                for (auto &u : o->users)
                    leaves |= !inside.count(u.cell->name);
                if (!leaves)
                    continue;
                delay_t a = 0, s = 0;
                const bool timed = tmg.get_arrival_slack(CellPortKey(ci->name, id_O6), a, s);
                old_net.outs.push_back(cell_signal.at(ci->name));
                out_nets.push_back(o);
                required.push_back(timed ? double(ctx->getDelayNS(a + s)) : UNTIMED_REQUIRED_NS);
                out_required.push_back(timed ? a + s : std::numeric_limits<delay_t>::max());
            }
            if (out_nets.empty() || in_nets.empty())
                continue;
            const double model_delay =
                    ctx->getDelayNS(lut_delay) + (inner_arcs ? inner_route / inner_arcs : 0.3);
            int old_depth = 0, new_depth = 0;
            const double old_slack = model_slack(old_net, arrival, required, model_delay, &old_depth);

            // 3. map it again, and check the result
            Network new_net;
            std::string error;
            write_blif(tmp + ".blif", old_net);
            const bool mapped = physopt_abc_map(tmp + ".blif", tmp + ".out.blif", model_delay, arrival, required, error) &&
                                read_blif(tmp + ".out.blif", old_net.n_in, int(old_net.outs.size()), new_net, error);
            std::remove((tmp + ".blif").c_str());
            std::remove((tmp + ".out.blif").c_str());
            if (!mapped) {
                if (error.find("built without ABC") != std::string::npos)
                    log_error("physopt: %s\n", error.c_str());
                log_warning("physopt: window of %d LUTs left as it is: %s\n", int(cells.size()), error.c_str());
                continue;
            }
            bool usable = true;
            for (auto &n : new_net.nodes)
                usable &= !n.ins.empty(); // a constant: not worth a special case
            if (!usable)
                continue;
            {
                std::mt19937_64 rng(0x9e3779b97f4a7c15ULL + serial);
                bool same = true;
                for (int rep = 0; rep < 64 && same; rep++) {
                    std::vector<uint64_t> in(old_net.n_in);
                    for (auto &x : in)
                        x = rng();
                    same = simulate(old_net, in) == simulate(new_net, in);
                }
                if (!same) {
                    log_warning("physopt: ABC's cover of a window of %d LUTs is not the same function; left as it is\n",
                                int(cells.size()));
                    continue;
                }
            }
            const double new_slack = model_slack(new_net, arrival, required, model_delay, &new_depth);
            const bool worth_it = new_slack > old_slack + 0.5 * model_delay;
            if (verbose)
                log_info("physopt:   window %d: %d LUTs, %d in, %d out, depth %d -> %d, %d LUTs after, slack by the "
                         "model %.3f -> %.3f ns (LUT + net %.3f ns)%s\n",
                         w, int(cells.size()), int(in_nets.size()), int(out_nets.size()), old_depth, new_depth,
                         int(new_net.nodes.size()), old_slack, new_slack, model_delay, worth_it ? "" : ": left");
            if (!worth_it)
                continue;

            // 4. out with the old LUTs, in with the new
            std::vector<BelId> sites;
            pool<BelId> offered;
            int cx = 0, cy = 0;
            for (auto ci : cells) {
                Loc l = ctx->getBelLocation(ci->bel);
                cx += l.x;
                cy += l.y;
                if (offered.insert(ci->bel).second)
                    sites.push_back(ci->bel);
            }
            cx /= int(cells.size());
            cy /= int(cells.size());
            // everything at the edge of the window has stale times from here on
            for (auto n : in_nets) {
                if (n->driver.cell != nullptr)
                    touched.insert(n->driver.cell->name);
                for (auto &u : n->users)
                    touched.insert(u.cell->name);
            }
            // who reads each output, and by when, before the cells go
            struct Reader
            {
                BelId bel;
                IdString pin;
                delay_t required;
            };
            std::vector<std::vector<Reader>> readers(out_nets.size());
            for (size_t o = 0; o < out_nets.size(); o++)
                for (auto &u : out_nets[o]->users) {
                    touched.insert(u.cell->name);
                    if (inside.count(u.cell->name) || u.cell->bel == BelId())
                        continue;
                    delay_t a = 0, s = 0;
                    if (tmg.get_arrival_slack(CellPortKey(u), a, s))
                        readers[o].push_back({u.cell->bel, u.port, a + s});
                }
            const std::vector<BelId> freed = sites;
            for (BelId b : freed) {
                Loc l = ctx->getBelLocation(b);
                for (int x = l.x - NEIGHBOUR_TILES; x <= l.x + NEIGHBOUR_TILES; x++)
                    for (int y = l.y - NEIGHBOUR_TILES; y <= l.y + NEIGHBOUR_TILES; y++) {
                        if (x < 0 || y < 0 || x >= ctx->getGridDimX() || y >= ctx->getGridDimY())
                            continue;
                        for (BelId nb : ctx->getBelsByTile(x, y))
                            if (ctx->getBelType(nb) == id_SLICE_LUTX &&
                                (ctx->getBelLocation(nb).z & 0xF) == BEL_6LUT && ctx->checkBelAvail(nb) &&
                                offered.insert(nb).second)
                                sites.push_back(nb);
                    }
            }
            const std::string hierpath_cell = cells.front()->name.str(ctx);
            const IdString hierpath = cells.front()->hierpath;
            std::vector<NetInfo *> inner; // nets read only inside the window go with it
            for (auto ci : cells) {
                NetInfo *o = ci->getPort(id_O6);
                if (std::find(out_nets.begin(), out_nets.end(), o) == out_nets.end())
                    inner.push_back(o);
            }
            for (auto ci : cells) {
                touched.insert(ci->name);
                ctx->unbindBel(ci->bel);
                std::vector<IdString> port_names;
                for (auto &p : ci->ports)
                    port_names.push_back(p.first);
                for (IdString p : port_names)
                    ci->disconnectPort(p);
            }
            const int n_old = int(cells.size());
            for (auto ci : cells)
                ctx->cells.erase(ci->name);
            cells.clear();
            for (auto n : inner)
                erase_net(n);

            std::vector<NetInfo *> signal_net(new_net.n_signals(), nullptr);
            for (int i = 0; i < new_net.n_in; i++)
                signal_net[i] = in_nets[i];
            // an output signal takes the net that was there; two outputs on one signal, or an output that is an
            // input, need a LUT of their own to drive the second net
            std::vector<Node> extra;
            for (size_t o = 0; o < out_nets.size(); o++) {
                int s = new_net.outs[o];
                if (s >= new_net.n_in && signal_net[s] == nullptr) {
                    signal_net[s] = out_nets[o];
                    continue;
                }
                Node buf;
                buf.ins = {s};
                buf.tt = 2;
                buf.out = new_net.n_signals() + int(extra.size());
                extra.push_back(buf);
                signal_net.push_back(out_nets[o]);
                new_net.outs[o] = buf.out;
            }
            for (auto &b : extra)
                new_net.nodes.push_back(b);
            std::vector<CellInfo *> made;
            for (auto &n : new_net.nodes) {
                const int k = int(n.ins.size());
                CellInfo *lut = ctx->createCell(ctx->idf("physopt$%d$%s", serial++, hierpath_cell.c_str()), id_SLICE_LUTX);
                lut->hierpath = hierpath;
                if (signal_net[n.out] == nullptr)
                    signal_net[n.out] = ctx->createNet(ctx->idf("%s$O", lut->name.c_str(ctx)));
                lut->params[id_INIT] = Property(int64_t(n.tt), 1 << k);
                lut->attrs[id_X_ORIG_TYPE] = stringf("LUT%d", k);
                lut->attrs[ctx->id("X_ORIG_PORT_O6")] = std::string("O");
                lut->addOutput(id_O6);
                lut->connectPort(id_O6, signal_net[n.out]);
                for (int i = 0; i < k; i++) {
                    const IdString pin = ctx->idf("A%d", i + 1);
                    lut->addInput(pin);
                    lut->attrs[ctx->idf("X_ORIG_PORT_A%d", i + 1)] = stringf("I%d", i);
                    lut->connectPort(pin, signal_net[n.ins[i]]);
                }
                made.push_back(lut);
            }
            ctx->assignArchInfo();
            assign_cell_tags();

            // each new LUT, in order, to the site where it does best
            std::vector<delay_t> signal_arrival(new_net.n_signals(), 0);
            std::vector<BelId> signal_bel(new_net.n_signals());
            for (int i = 0; i < new_net.n_in; i++) {
                signal_arrival[i] = in_source_arrival[i];
                if (in_nets[i]->driver.cell != nullptr)
                    signal_bel[i] = in_nets[i]->driver.cell->bel;
            }
            delay_t earliest_required = std::numeric_limits<delay_t>::max();
            for (delay_t r : out_required)
                earliest_required = std::min(earliest_required, r);
            dict<int, int> out_of_signal;
            for (size_t o = 0; o < out_nets.size(); o++)
                out_of_signal[new_net.outs[o]] = int(o);
            for (size_t ni = 0; ni < new_net.nodes.size(); ni++) {
                const Node &n = new_net.nodes[ni];
                CellInfo *lut = made[ni];
                auto arrival_at = [&](BelId b) {
                    delay_t t = 0;
                    for (size_t i = 0; i < n.ins.size(); i++) {
                        const int s = n.ins[i];
                        delay_t a = signal_arrival[s];
                        if (signal_bel[s] != BelId()) {
                            const NetInfo *sn = signal_net[s];
                            a += ctx->predictDelay(signal_bel[s], sn->driver.port, b, ctx->idf("A%d", int(i) + 1));
                        }
                        t = std::max(t, a);
                    }
                    return t + lut_delay;
                };
                auto lateness = [&](BelId b, delay_t t) {
                    // how far past the time it is needed the output would be, at the worst of its readers
                    delay_t worst = t - earliest_required;
                    if (out_of_signal.count(n.out))
                        for (auto &r : readers[out_of_signal.at(n.out)])
                            worst = std::max(worst, t + ctx->predictDelay(b, id_O6, r.bel, r.pin) - r.required);
                    return worst;
                };
                std::vector<std::pair<delay_t, BelId>> ranked;
                for (BelId b : sites)
                    if (ctx->checkBelAvail(b))
                        ranked.push_back({lateness(b, arrival_at(b)), b});
                std::sort(ranked.begin(), ranked.end(),
                          [](const std::pair<delay_t, BelId> &a, const std::pair<delay_t, BelId> &b) {
                              return a.first < b.first;
                          });
                BelId found;
                for (auto &cand : ranked) {
                    ctx->bindBel(cand.second, lut, STRENGTH_WEAK);
                    if (ctx->isBelLocationValid(cand.second)) {
                        found = cand.second;
                        break;
                    }
                    ctx->unbindBel(cand.second);
                }
                for (int r = 0; r <= FALLBACK_RADIUS && found == BelId(); r++)
                    for (int dx = -r; dx <= r && found == BelId(); dx++)
                        for (int dy = -r; dy <= r && found == BelId(); dy++) {
                            const int x = cx + dx, y = cy + dy;
                            if (std::max(std::abs(dx), std::abs(dy)) != r || x < 0 || y < 0 ||
                                x >= ctx->getGridDimX() || y >= ctx->getGridDimY())
                                continue;
                            for (BelId b : ctx->getBelsByTile(x, y)) {
                                if (ctx->getBelType(b) != id_SLICE_LUTX ||
                                    (ctx->getBelLocation(b).z & 0xF) != BEL_6LUT || !ctx->checkBelAvail(b))
                                    continue;
                                ctx->bindBel(b, lut, STRENGTH_WEAK);
                                if (ctx->isBelLocationValid(b)) {
                                    found = b;
                                    break;
                                }
                                ctx->unbindBel(b);
                            }
                        }
                if (found == BelId())
                    log_error("physopt: no LUT site within %d tiles of (%d,%d) for '%s'\n", FALLBACK_RADIUS, cx, cy,
                              ctx->nameOf(lut));
                signal_arrival[n.out] = arrival_at(found);
                signal_bel[n.out] = found;
            }
            taken++;
            luts_before += n_old;
            luts_after += int(made.size());
        }
        if (taken == 0) {
            log_info("physopt: nothing to gain in round %d\n", round + 1);
            break;
        }
        TimingAnalyser after(ctx);
        after.setup_only = true;
        after.with_clock_skew = true;
        after.setup();
        log_info("physopt: round %d: %d windows re-mapped, %d LUTs became %d; worst slack %.3f -> %.3f ns\n", round + 1,
                 taken, luts_before, luts_after, ctx->getDelayNS(wns), ctx->getDelayNS(worst_lut_slack(after)));
    }
}

NEXTPNR_NAMESPACE_END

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

// fom_rank.h -- which of two placements of one netlist to route, from the "fom:" line -o place-metrics writes
// (himbaechel/uarch/xilinx/place_metrics.cc, from place_fom.h's figures):
//
//   fom: fmax F tort T revs R turn U over250 O hot H cl_all A cl_crit C
//
// Header-only and standard C++ only, so an outer loop (synthgui's autotune, the selector in
// himbaechel/uarch/xilinx/examples/sonata-photoframe/selector) ranks with the same rules without linking nextpnr.
// The rules, each step deciding only when the difference is beyond one seed's noise:
//
//   1. hot (% of cells in tiles over RUDY demand 300), then over250 (demand above 250 per placed cell): lower wins,
//      beyond 0.1 point and 10% (hot) or 0.5 and 10% (over250);
//   2. turn (total turning of the worst paths, half-turns): lower wins beyond 10%;
//   3. fmax, the post-placement estimate: higher wins.
//
// On legend64_sonata these picked the best routed of six placements on every seed that routed, where the estimate
// alone picked unroutable ones (examples/sonata-photoframe/selector/README.md).
#ifndef FOM_RANK_H
#define FOM_RANK_H

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <map>
#include <sstream>
#include <string>

namespace fom_rank {

struct Fom
{
    bool ok = false; // a "fom:" line with hot, over250 and turn was found
    double fmax = 0, tort = 0, revs = 0, turn = 0, over250 = 0, hot = 0, cl_all = 0, cl_crit = 0;
};

// one "fom:" line; ok stays false if it is not one
inline Fom parse_line(const std::string &line)
{
    Fom f;
    if (line.compare(0, 4, "fom:") != 0)
        return f;
    std::istringstream w(line.substr(4));
    std::map<std::string, double> m;
    std::string k;
    double v;
    while (w >> k >> v)
        m[k] = v;
    if (!m.count("hot") || !m.count("over250") || !m.count("turn"))
        return f;
    auto get = [&](const char *key) { return m.count(key) ? m[key] : 0.0; };
    f.ok = true;
    f.fmax = get("fmax"), f.tort = get("tort"), f.revs = get("revs"), f.turn = get("turn");
    f.over250 = get("over250"), f.hot = get("hot"), f.cl_all = get("cl_all"), f.cl_crit = get("cl_crit");
    return f;
}

// the last "fom:" line of a place-metrics report
inline Fom read_file(const std::string &path)
{
    std::ifstream in(path);
    std::string line;
    Fom f;
    while (std::getline(in, line)) {
        Fom g = parse_line(line);
        if (g.ok)
            f = g;
    }
    return f;
}

// a beyond b by more than both an absolute and a relative step
inline bool beyond(double a, double b, double abs_step, double rel_step)
{
    return a - b > std::max(abs_step, rel_step * std::min(std::fabs(a), std::fabs(b)));
}

// negative if a ranks above b, positive if b ranks above a, 0 if neither; why (if given) names the deciding step
inline int compare(const Fom &a, const Fom &b, std::string *why = nullptr)
{
    auto say = [&](int r, const char *fmt, double x, double y) {
        if (why) {
            char t[160];
            std::snprintf(t, sizeof t, fmt, x, y);
            *why = t;
        }
        return r;
    };
    struct Step
    {
        double Fom::*key;
        double abs_step, rel_step;
        const char *what;
    };
    static const Step steps[] = {
            {&Fom::hot, 0.1, 0.1, "hot %.2f%% against %.2f%%"},
            {&Fom::over250, 0.5, 0.1, "over250 %.2f against %.2f"},
            {&Fom::turn, 0.0, 0.1, "turning %.2f against %.2f"},
    };
    for (const Step &s : steps) {
        if (beyond(b.*s.key, a.*s.key, s.abs_step, s.rel_step))
            return say(-1, s.what, a.*s.key, b.*s.key);
        if (beyond(a.*s.key, b.*s.key, s.abs_step, s.rel_step))
            return say(1, s.what, b.*s.key, a.*s.key);
    }
    if (a.fmax != b.fmax)
        return say(a.fmax > b.fmax ? -1 : 1, "estimate %.2f MHz against %.2f MHz", std::max(a.fmax, b.fmax),
                   std::min(a.fmax, b.fmax));
    return 0;
}

} // namespace fom_rank

#endif

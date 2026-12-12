// rank -- which of several placements of one netlist to route (README.md), with the rules of
// common/place/fom_rank.h, against the post-placement Fmax estimate alone.  Only the six base candidates are ranked;
// the sd_* ones (placer1's directed moves) are reported beside their base.
//
//   rank --picks OUT          the candidates run.sh routes: the FOM pick, the estimate pick, sd_s_dpsa
//   rank --check OUT SEED DIR table, picks and outcomes of a run.sh directory beside the recorded ones (DIR/results.tsv);
//                             exit 1 if the FOM pick routed worse than the estimate pick
//   rank --recorded DIR       the same from DIR/results.tsv for every seed, checked against DIR/picks.txt
//   rank --tsv DIR...         results.tsv lines from run directories named NAME_sSEED
//
// Build: c++ -std=c++17 -O2 -I<nextpnr>/common/place rank.cc -o rank  (run.sh does it)
#include "fom_rank.h"

#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <sys/stat.h>
#include <fstream>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

namespace {

const std::vector<std::string> BASE = {"ci", "s_dpsa", "s_dpsa_pm", "t_w20", "h_board", "h_cs"};
const char *COLS = "config\tseed\test\thot\tover250\tturn\trouted\titers\toverused\tplace_s\troute_s";

struct Run
{
    std::string config;
    int seed = 0;
    fom_rank::Fom fom;
    std::optional<double> routed;      // clk Fmax after a converged route
    std::optional<long> iters, overused; // router2's last iteration, and its overused wires if not converged
    std::optional<int> route_rc, place_s, route_s;
    bool is_base() const
    {
        for (auto &b : BASE)
            if (b == config)
                return true;
        return false;
    }
};

std::string read_text(const std::string &path)
{
    std::ifstream in(path);
    std::stringstream s;
    s << in.rdbuf();
    return s.str();
}

std::optional<long> read_int(const std::string &path)
{
    std::string t = read_text(path);
    if (t.find_first_of("0123456789") == std::string::npos)
        return std::nullopt;
    return std::strtol(t.c_str(), nullptr, 10);
}

// how well a candidate routed: routed beats unrouted, then Fmax, then fewer overused wires at the cut-off
std::tuple<int, double> score(const Run &r)
{
    if (r.routed)
        return {2, *r.routed};
    if (r.overused)
        return {1, -double(*r.overused)};
    return {0, 0};
}

std::string outcome(const Run &r)
{
    char t[120];
    if (r.routed) {
        if (r.iters)
            std::snprintf(t, sizeof t, "%.2f MHz (%ld passes)", *r.routed, *r.iters);
        else
            std::snprintf(t, sizeof t, "%.2f MHz", *r.routed);
        return t;
    }
    if (r.overused) {
        std::snprintf(t, sizeof t, "not routed (iter %ld, %ld overused)", r.iters.value_or(0), *r.overused);
        return t;
    }
    return r.route_rc ? "not routed" : "not tried";
}

// "Elapsed (wall clock) time (h:mm:ss or m:ss): 2:27.41" from /usr/bin/time -v
std::optional<int> elapsed(const std::string &text)
{
    std::smatch m;
    static const std::regex re(R"(Elapsed \(wall clock\) time.*?: (?:(\d+):)?(\d+):([0-9.]+))");
    if (!std::regex_search(text, m, re))
        return std::nullopt;
    double s = (m[1].matched ? std::stod(m[1]) * 3600 : 0) + std::stod(m[2]) * 60 + std::stod(m[3]);
    return int(s + 0.5);
}

// a run directory: metrics.txt (place-metrics), route.log or route.time, route.rc, place.secs/route.secs
std::optional<Run> load_dir(const std::string &d, const std::string &config, int seed)
{
    Run r;
    r.config = config, r.seed = seed;
    r.fom = fom_rank::read_file(d + "/metrics.txt");
    if (!r.fom.ok)
        return std::nullopt;
    if (auto rc = read_int(d + "/route.rc"))
        r.route_rc = int(*rc);
    std::string log = read_text(d + "/route.log") + read_text(d + "/route.time");
    static const std::regex it_re(R"(iter=(\d+) [^\n]*?overused=(\d+))");
    for (auto i = std::sregex_iterator(log.begin(), log.end(), it_re); i != std::sregex_iterator(); ++i)
        r.iters = std::stol((*i)[1]), r.overused = std::stol((*i)[2]);
    static const std::regex mhz_re(R"(Max frequency for clock +'clk': ([0-9.]+) MHz)");
    std::optional<double> mhz;
    for (auto i = std::sregex_iterator(log.begin(), log.end(), mhz_re); i != std::sregex_iterator(); ++i)
        mhz = std::stod((*i)[1]);
    if (r.route_rc && *r.route_rc == 0 && mhz)
        r.routed = mhz, r.overused.reset();
    for (const char *k : {"place", "route"}) {
        std::optional<int> s;
        if (auto v = read_int(d + "/" + k + ".secs"))
            s = int(*v);
        else
            s = elapsed(read_text(d + "/" + k + ".time"));
        (std::string(k) == "place" ? r.place_s : r.route_s) = s;
    }
    return r;
}

std::vector<std::string> subdirs(const std::string &out)
{
    std::vector<std::string> v;
    if (DIR *d = opendir(out.c_str())) {
        while (dirent *e = readdir(d)) {
            std::string n = e->d_name;
            struct stat st;
            if (n != "." && n != ".." && stat((out + "/" + n).c_str(), &st) == 0 && S_ISDIR(st.st_mode))
                v.push_back(n);
        }
        closedir(d);
    }
    std::sort(v.begin(), v.end());
    return v;
}

std::vector<Run> load_run(const std::string &out, int seed)
{
    std::vector<Run> rs;
    for (auto &n : subdirs(out))
        if (auto r = load_dir(out + "/" + n, n, seed))
            rs.push_back(*r);
    return rs;
}

std::vector<Run> load_tsv(const std::string &path)
{
    std::vector<Run> rs;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#')
            continue;
        std::vector<std::string> v;
        std::stringstream s(line);
        for (std::string f; std::getline(s, f, '\t');)
            v.push_back(f);
        if (v.size() < 11)
            continue;
        auto num = [](const std::string &f) { return f == "-" || f.empty() ? std::optional<double>() : std::stod(f); };
        Run r;
        r.config = v[0], r.seed = std::stoi(v[1]);
        r.fom.ok = true, r.fom.fmax = *num(v[2]), r.fom.hot = *num(v[3]), r.fom.over250 = *num(v[4]);
        r.fom.turn = *num(v[5]);
        r.routed = num(v[6]);
        if (auto x = num(v[7]))
            r.iters = long(*x);
        if (auto x = num(v[8]))
            r.overused = long(*x);
        if (auto x = num(v[9]))
            r.place_s = int(*x);
        if (auto x = num(v[10]))
            r.route_s = int(*x);
        r.route_rc = r.routed ? 0 : 124;
        rs.push_back(r);
    }
    return rs;
}

void table(std::vector<Run> rs)
{
    std::sort(rs.begin(), rs.end(), [](const Run &a, const Run &b) {
        return std::tie(a.seed, a.config) < std::tie(b.seed, b.config);
    });
    std::printf("%-11s %4s %7s %6s %8s %6s  %s\n", "candidate", "seed", "est", "hot%", "over250", "turn", "route");
    for (auto &r : rs)
        std::printf("%-11s %4d %7.2f %6.2f %8.2f %6.2f  %s\n", r.config.c_str(), r.seed, r.fom.fmax, r.fom.hot,
                    r.fom.over250, r.fom.turn, outcome(r).c_str());
}

const Run *find(const std::vector<Run> &rs, int seed, const std::string &config)
{
    for (auto &r : rs)
        if (r.seed == seed && r.config == config)
            return &r;
    return nullptr;
}

// the FOM ranking's pick and the estimate's among the base candidates of one seed
std::pair<const Run *, const Run *> picks(const std::vector<Run> &rs, int seed)
{
    // in candidates.txt's order, so a tie goes to the earlier candidate whatever order the runs were read in
    const Run *f = nullptr, *e = nullptr;
    for (auto &name : BASE) {
        const Run *rp = find(rs, seed, name);
        if (!rp)
            continue;
        const Run &r = *rp;
        if (!f || fom_rank::compare(r.fom, f->fom) < 0)
            f = &r;
        if (!e || r.fom.fmax > e->fom.fmax)
            e = &r;
    }
    return {f, e};
}

// print the picks of one seed; false if the FOM pick routed worse than the estimate pick
bool verdict(const std::vector<Run> &rs, int seed, const std::vector<Run> *recorded = nullptr)
{
    auto [f, e] = picks(rs, seed);
    if (!f) {
        std::printf("seed %d: no base candidate placed\n", seed);
        return false;
    }
    std::string why;
    if (f != e)
        fom_rank::compare(f->fom, e->fom, &why);
    std::printf("seed %d: FOM ranking picks %s: %s\n", seed, f->config.c_str(), outcome(*f).c_str());
    if (f != e)
        std::printf("        (over %s by %s)\n", e->config.c_str(), why.c_str());
    std::printf("        estimate ranking picks %s: %s\n", e->config.c_str(), outcome(*e).c_str());
    const Run *best = nullptr;
    for (auto &r : rs)
        if (r.seed == seed && r.is_base() && r.routed && (!best || *r.routed > *best->routed))
            best = &r;
    if (best)
        std::printf("        best routed base candidate: %s, %.2f MHz\n", best->config.c_str(), *best->routed);
    if (recorded) {
        auto [rf, re] = picks(*recorded, seed);
        if (rf)
            std::printf("        recorded: FOM pick %s (%s), estimate pick %s (%s)\n", rf->config.c_str(),
                        outcome(*rf).c_str(), re->config.c_str(), outcome(*re).c_str());
    }
    for (auto &r : rs) {
        if (r.seed != seed || r.config.compare(0, 3, "sd_") != 0)
            continue;
        if (const Run *b = find(rs, seed, r.config.substr(3)))
            std::printf("        directed moves, %s: est %.2f -> %.2f, hot %.2f -> %.2f, turn %.2f -> %.2f, %s -> %s\n",
                        b->config.c_str(), b->fom.fmax, r.fom.fmax, b->fom.hot, r.fom.hot, b->fom.turn, r.fom.turn,
                        outcome(*b).c_str(), outcome(r).c_str());
    }
    if (f == e)
        return true;
    if (score(*f) < score(*e)) {
        std::printf("        FOM pick routed worse than the estimate pick\n");
        return false;
    }
    return true;
}

} // namespace

int main(int argc, char **argv)
{
    std::vector<std::string> a(argv + 1, argv + argc);
    if (a.size() >= 2 && a[0] == "--picks") {
        auto rs = load_run(a[1], 0);
        auto [f, e] = picks(rs, 0);
        std::vector<std::string> names;
        for (const Run *r : {f, e})
            if (r && std::find(names.begin(), names.end(), r->config) == names.end())
                names.push_back(r->config);
        if (find(rs, 0, "sd_s_dpsa"))
            names.push_back("sd_s_dpsa");
        for (size_t i = 0; i < names.size(); i++)
            std::printf("%s%s", i ? " " : "", names[i].c_str());
        std::printf("\n");
        return 0;
    }
    if (a.size() >= 4 && a[0] == "--check") {
        int seed = std::stoi(a[2]);
        auto rs = load_run(a[1], seed);
        auto rec = load_tsv(a[3] + "/results.tsv");
        table(rs);
        std::printf("\n");
        bool ok = verdict(rs, seed, &rec);
        if (!ok)
            std::printf("::error::the routability ranking picked a placement that routed worse than the estimate's pick\n");
        return ok ? 0 : 1;
    }
    if (a.size() >= 2 && a[0] == "--recorded") {
        auto rs = load_tsv(a[1] + "/results.tsv");
        table(rs);
        std::printf("\n");
        std::map<int, std::pair<std::string, std::string>> want;
        std::ifstream in(a[1] + "/picks.txt");
        for (std::string line; std::getline(in, line);) {
            if (line.empty() || line[0] == '#')
                continue;
            std::istringstream w(line);
            int s;
            std::string fp, ep;
            if (w >> s >> fp >> ep)
                want[s] = {fp, ep};
        }
        std::set<int> seeds;
        for (auto &r : rs)
            seeds.insert(r.seed);
        bool ok = !seeds.empty();
        for (int s : seeds) {
            ok &= verdict(rs, s);
            auto [f, e] = picks(rs, s);
            auto w = want.count(s) ? want[s] : std::make_pair(std::string("?"), std::string("?"));
            if (!f || w != std::make_pair(f->config, e->config)) {
                std::printf("::error::seed %d: the ranking now picks %s / %s, picks.txt says %s / %s\n", s,
                            f ? f->config.c_str() : "-", e ? e->config.c_str() : "-", w.first.c_str(), w.second.c_str());
                ok = false;
            }
        }
        std::printf("\nrecorded results %s\n", ok ? "agree with picks.txt" : "DO NOT agree with picks.txt");
        return ok ? 0 : 1;
    }
    if (a.size() >= 2 && a[0] == "--tsv") {
        std::printf("# columns: %s\n", COLS);
        static const std::regex name_re(R"((.+)_s(\d+)/?$)");
        for (size_t i = 1; i < a.size(); i++) {
            std::string base = a[i].substr(a[i].find_last_of('/', a[i].size() - 2) + 1);
            std::smatch m;
            if (!std::regex_match(base, m, name_re))
                continue;
            auto r = load_dir(a[i], m[1], std::stoi(m[2]));
            if (!r)
                continue;
            auto o = [](auto v, const char *fmt) {
                char t[40];
                if (!v)
                    return std::string("-");
                std::snprintf(t, sizeof t, fmt, *v);
                return std::string(t);
            };
            std::printf("%s\t%d\t%g\t%g\t%g\t%g\t%s\t%s\t%s\t%s\t%s\n", r->config.c_str(), r->seed, r->fom.fmax,
                        r->fom.hot, r->fom.over250, r->fom.turn, o(r->routed, "%g").c_str(), o(r->iters, "%ld").c_str(),
                        o(r->overused, "%ld").c_str(), o(r->place_s, "%d").c_str(), o(r->route_s, "%d").c_str());
        }
        return 0;
    }
    std::fprintf(stderr, "usage: rank --picks OUT | --check OUT SEED DIR | --recorded DIR | --tsv RUNDIR...\n");
    return 2;
}

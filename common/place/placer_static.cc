/*
 *  nextpnr -- Next Generation Place and Route
 *
 *  Copyright (C) 2022  gatecat <gatecat@ds0.me>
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

#include "placer_static.h"
#include "static_util.h"

#include <boost/optional.hpp>
#include <chrono>
#include <deque>
#include <fstream>
#include <numeric>
#include <queue>
#include <tuple>
#include "array2d.h"
#include "fast_bels.h"
#include "log.h"
#include "nextpnr.h"
#include "parallel_refine.h"
#include "place_common.h"
#include "placer1.h"
#include "timing.h"
#include "util.h"

#include "fftsg.h"

#ifndef NPNR_DISABLE_THREADS
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

#endif

NEXTPNR_NAMESPACE_BEGIN

using namespace StaticUtil;

namespace {

struct PlacerGroup
{
    bool enabled = true;
    int total_bels = 0;
    double concrete_area = 0;
    double dark_area = 0;
    double total_area = 0;
    array2d<float> loc_area;

    float overlap = 0;

    array2d<double> conc_density; // excludes fillers and dark nodes
    array2d<double> density;
    // FFT related data (TODO: should these be per group?)
    FFTArray density_fft;
    FFTArray electro_phi;
    FFTArray electro_fx, electro_fy;
    // Work area and cosine/sine table of the FFT routines. They are filled in by the first transform, so every group
    // needs its own copy as the groups are transformed in parallel
    std::vector<float> cs_table_fft;
    std::vector<int> work_area_fft;

    double init_potential = 0;
    double curr_potential = 0;
};

// Could be an actual concrete netlist cell; or just a spacer
struct MoveCell
{
    StaticRect rect;
    // TODO: multiple contiguous vectors is probably faster than an array of structs, but also messier
    RealPair pos, ref_pos, last_pos, last_ref_pos, solver_pos;
    RealPair ref_wl_grad, wl_grad, last_wl_grad;
    RealPair ref_dens_grad, dens_grad, last_dens_grad;
    RealPair ref_total_grad, total_grad, last_total_grad;
    int32_t pin_count;
    int16_t group;
    int16_t bx, by; // bins
    bool is_fixed : 1;
    bool is_spacer : 1;
    bool is_dark : 1;
};

// Extra data for cells that aren't spacers
struct ConcreteCell
{
    CellInfo *base_cell;
    // When cells are macros; we split them up into chunks
    // based on dx/dy location
    int32_t macro_idx = -1;
    int16_t chunk_dx = 0, chunk_dy = 0;
};

struct ClusterGroupKey
{
    ClusterGroupKey(int dx = 0, int dy = 0, int group = -1) : dx(dx), dy(dy), group(group) {};
    bool operator==(const ClusterGroupKey &other) const
    {
        return dx == other.dx && dy == other.dy && group == other.group;
    }
    unsigned hash() const { return mkhash(mkhash(dx, dy), group); }
    int16_t dx, dy, group;
};

struct PlacerMacro
{
    CellInfo *root;
    std::vector<int32_t> conc_cells;
    dict<ClusterGroupKey, std::vector<CellInfo *>> cells;
    RealPair centroid;
    int total_cell_count = 0;
};

struct PlacerBin
{
    float density;
    // ...
};

struct PlacerPort
{
    // for wirelength data
    static constexpr double invalid = std::numeric_limits<double>::lowest();

    PortRef ref;
    DoublePair max_exp{invalid, invalid};
    DoublePair min_exp{invalid, invalid};
    bool has_max_exp(Axis axis) const { return max_exp.at(axis) != invalid; }
    bool has_min_exp(Axis axis) const { return min_exp.at(axis) != invalid; }
};

struct PlacerNet
{
    NetInfo *ni;
    bool skip = false;
    RealPair b1, b0; // real bounding box
    DoublePair min_exp, x_min_exp;
    DoublePair max_exp, x_max_exp;
    RealPair wa_wl;
    // lines up with user indexes; plus one for driver
    std::vector<PlacerPort> ports;
    int hpwl() { return (b1.x - b0.x) + (b1.y - b0.y); }
};

#ifdef NPNR_DISABLE_THREADS
struct ThreadPool
{
    ThreadPool(int) {};

    void run(int N, std::function<void(int)> func)
    {
        for (int i = 0; i < N; i++)
            func(i);
    };
};
#else
struct ThreadPool
{
    ThreadPool(int thread_count)
    {
        done.resize(thread_count, false);
        for (int i = 0; i < thread_count; i++) {
            threads.emplace_back([this, i]() { this->worker(i); });
        }
    }
    std::vector<std::thread> threads;
    std::condition_variable cv_start, cv_done;
    std::mutex mutex;

    bool work_available = false;
    bool shutdown = false;
    std::vector<bool> done;
    std::function<void(int)> work;
    int work_count;

    ~ThreadPool()
    {
        {
            std::lock_guard lk(mutex);
            shutdown = true;
        }
        cv_start.notify_all();
        for (auto &t : threads)
            t.join();
    }

    void run(int N, std::function<void(int)> func)
    {
        {
            std::lock_guard lk(mutex);
            work = func;
            work_count = N;
            work_available = true;
            std::fill(done.begin(), done.end(), false);
        }
        cv_start.notify_all();
        {
            std::unique_lock lk(mutex);
            cv_done.wait(lk, [this] { return std::all_of(done.begin(), done.end(), [](bool x) { return x; }); });
            work_available = false;
        }
    }

    void worker(int idx)
    {
        while (true) {
            std::unique_lock lk(mutex);
            cv_start.wait(lk, [this, idx] { return (work_available && !done.at(idx)) || shutdown; });
            if (shutdown) {
                lk.unlock();
                break;
            } else if (work_available && !done.at(idx)) {
                int work_per_thread = (work_count + int(threads.size()) - 1) / threads.size();
                int begin = work_per_thread * idx;
                int end = std::min(work_count, work_per_thread * (idx + 1));
                lk.unlock();

                for (int j = begin; j < end; j++) {
                    work(j);
                }

                lk.lock();
                done.at(idx) = true;
                lk.unlock();
                cv_done.notify_one();
            }
        }
    }
};
#endif

class StaticPlacer
{
    Context *ctx;
    PlacerStaticCfg cfg;

    std::vector<MoveCell> mcells;
    std::vector<ConcreteCell> ccells;
    std::vector<PlacerMacro> macros;
    std::vector<PlacerGroup> groups;
    std::vector<PlacerNet> nets;
    idict<ClusterId> cluster2idx;
    dict<ClusterId, std::vector<CellInfo *>> cluster2cells;

    FastBels fast_bels;
    TimingAnalyser tmg;
    ThreadPool pool;

    int width, height;
    int bel_width, bel_height;

    int iter = 0;
    bool fft_debug = false;
    bool dump_density = false;

    dict<IdString, BoundingBox> constraint_region_bounds_bel, constraint_region_bounds_place;

    // legalisation queue
    std::priority_queue<std::pair<int, IdString>> to_legalise;

    std::vector<int> place_x_to_bel_x, place_y_to_bel_y;
    std::vector<int> bel_x_to_place_x, bel_y_to_place_y;

    void prepare_cells()
    {
        for (auto &cell : ctx->cells) {
            CellInfo *ci = cell.second.get();
            ci->udata = -1;
            // process legacy-ish bel attributes
            if (ci->attrs.count(ctx->id("BEL")) && ci->bel == BelId()) {
                std::string loc_name = ci->attrs.at(ctx->id("BEL")).as_string();
                BelId bel = ctx->getBelByNameStr(loc_name);
                NPNR_ASSERT(ctx->isValidBelForCellType(ci->type, bel));
                NPNR_ASSERT(ctx->checkBelAvail(bel));
                ctx->bindBel(bel, ci, STRENGTH_USER);
            }
            if (ci->cluster != ClusterId())
                cluster2cells[ci->cluster].push_back(ci);
        }

        // Determine bounding boxes of region constraints in both bel and placer coordinates
        for (auto &region : ctx->region) {
            Region *r = region.second.get();
            BoundingBox bel_bb, place_bb;
            if (r->constr_bels) {
                bel_bb.x0 = std::numeric_limits<int>::max();
                bel_bb.x1 = std::numeric_limits<int>::min();
                bel_bb.y0 = std::numeric_limits<int>::max();
                bel_bb.y1 = std::numeric_limits<int>::min();

                place_bb.x0 = std::numeric_limits<int>::max();
                place_bb.x1 = std::numeric_limits<int>::min();
                place_bb.y0 = std::numeric_limits<int>::max();
                place_bb.y1 = std::numeric_limits<int>::min();

                for (auto bel : r->bels) {
                    Loc loc = ctx->getBelLocation(bel);
                    bel_bb.x0 = std::min(bel_bb.x0, loc.x);
                    bel_bb.x1 = std::max(bel_bb.x1, loc.x);
                    bel_bb.y0 = std::min(bel_bb.y0, loc.y);
                    bel_bb.y1 = std::max(bel_bb.y1, loc.y);

                    Loc place_loc = get_place_loc(loc);
                    place_bb.x0 = std::min(place_bb.x0, place_loc.x);
                    place_bb.x1 = std::max(place_bb.x1, place_loc.x);
                    place_bb.y0 = std::min(place_bb.y0, place_loc.y);
                    place_bb.y1 = std::max(place_bb.y1, place_loc.y);
                }
            } else {
                bel_bb.x0 = 0;
                bel_bb.y0 = 0;
                bel_bb.x1 = bel_width - 1;
                bel_bb.y1 = bel_height - 1;

                place_bb.x0 = 0;
                place_bb.y0 = 0;
                place_bb.x1 = width - 1;
                place_bb.y1 = height - 1;
            }
            constraint_region_bounds_bel[r->name] = bel_bb;
            constraint_region_bounds_place[r->name] = place_bb;
        }
    }

    bool lookup_group(const CellInfo *ci, int &group, StaticRect &rect)
    {
        for (size_t i = 0; i < cfg.cell_groups.size(); i++) {
            const auto &g = cfg.cell_groups.at(i);
            if (g.cell_area.count(ci->type)) {
                group = i;
                rect = g.cell_area.at(ci->type);
                if (auto rect_override = cfg.get_cell_area_override(ctx, ci)) {
                    rect = *rect_override;
                }
                return true;
            }
        }
        return false;
    }

    void init_grid()
    {
        // The bel grid might have holes (e.g. Xilinx INT/NULL tiles). This makes our FFT much
        // more annoying so flatten these out to a compacter grid we use internal to the placer
        std::set<int> used_cols;
        std::set<int> used_rows;
        bel_width = 0;
        bel_height = 0;
        for (auto bel : ctx->getBels()) {
            Loc loc = ctx->getBelLocation(bel);
            bel_width = std::max(bel_width, loc.x + 1);
            bel_height = std::max(bel_height, loc.y + 1);
            used_cols.insert(loc.x);
            used_rows.insert(loc.y);
        }
        bel_x_to_place_x.resize(bel_width, -1);
        bel_y_to_place_y.resize(bel_height, -1);
        for (int col : used_cols) {
            bel_x_to_place_x.at(col) = int(place_x_to_bel_x.size());
            place_x_to_bel_x.push_back(col);
        }
        for (int row : used_rows) {
            bel_y_to_place_y.at(row) = int(place_y_to_bel_y.size());
            place_y_to_bel_y.push_back(row);
        }
        width = int(used_cols.size());
        height = int(used_rows.size());

        log_info("⌁ bel grid %dx%d, placer grid %dx%d...\n", bel_width, bel_height, width, height);
    }

    Loc get_place_loc(Loc bel_loc)
    {
        int x = bel_x_to_place_x.at(bel_loc.x), y = bel_y_to_place_y.at(bel_loc.y);
        NPNR_ASSERT(x != -1);
        NPNR_ASSERT(y != -1);

        return Loc(x, y, bel_loc.z);
    }

    Loc get_bel_loc(Loc place_loc)
    {
        return Loc(place_x_to_bel_x.at(std::max(0, std::min(place_loc.x, width - 1))),
                   place_y_to_bel_y.at(std::max(0, std::min(place_loc.y, height - 1))), place_loc.z);
    }

    void init_bels()
    {
        log_info("⌁ initialising bels...\n");
        dict<IdString, int> beltype2group;
        for (int i = 0; i < int(groups.size()); i++) {
            groups.at(i).loc_area.reset(width, height);
            for (const auto &bel_type : cfg.cell_groups.at(i).bel_area)
                beltype2group[bel_type.first] = i;
        }
        for (auto bel : ctx->getBels()) {
            Loc loc = get_place_loc(ctx->getBelLocation(bel));
            IdString type = ctx->getBelType(bel);
            auto fnd = beltype2group.find(type);
            if (fnd == beltype2group.end())
                continue;
            auto size = cfg.cell_groups.at(fnd->second).bel_area.at(type); // TODO: do we care about dimensions too
            auto &group = groups.at(fnd->second);
            for (int dy = 0; dy <= int(size.h); dy++) {
                for (int dx = 0; dx <= int(size.w); dx++) {
                    float h = (dy == int(size.h)) ? (size.h - int(size.h)) : 1;
                    float w = (dx == int(size.w)) ? (size.w - int(size.w)) : 1;
                    if ((loc.x + dx) >= width || (loc.y + dy) >= height)
                        continue;
                    group.loc_area.at(loc.x + dx, loc.y + dy) += w * h;
                }
            }
            group.total_area += size.area();
            group.total_bels += 1;
        }
    }

    void init_nets()
    {
        nets.reserve(ctx->nets.size());
        for (auto &net : ctx->nets) {
            NetInfo *ni = net.second.get();
            ni->udata = nets.size();
            nets.emplace_back();

            auto &nd = nets.back();
            nd.ni = ni;
            nd.skip = (ni->driver.cell == nullptr || cfg.glbBufTypes.count(ni->driver.cell->type));
            nd.ports.resize(ni->users.capacity() + 1); // +1 for the driver
            nd.ports.back().ref = ni->driver;
            for (auto usr : ni->users.enumerate()) {
                nd.ports.at(usr.index.idx()).ref = usr.value;
            }
        }
    }

    int add_cell(StaticRect rect, int group, RealPair pos, CellInfo *ci = nullptr)
    {
        int idx = mcells.size();
        mcells.emplace_back();
        auto &m = mcells.back();
        m.rect = rect;
        m.group = group;
        m.pos = pos;
        if (ci) {
            // Is a concrete cell (might be a macro, in which case ci is just one of them...)
            // Can't add concrete cells once we have spacers (we define it such that indices line up between mcells and
            // ccells; spacer cells only exist in mcells)
            NPNR_ASSERT(idx == int(ccells.size()));
            ccells.emplace_back();
            auto &c = ccells.back();
            c.base_cell = ci;
            groups.at(group).concrete_area += rect.area();
        } else {
            // Is a spacer cell
            m.is_spacer = true;
        }
        return idx;
    }

    const float pi = 3.141592653589793f;

    RealPair rand_loc(Region *region = nullptr)
    {
        // Box-muller
        float u1 = ctx->rngf(1.0f);
        while (u1 < 1e-5)
            u1 = ctx->rngf(1.0f);
        float u2 = ctx->rngf(1.0f);
        float m = std::sqrt(-2.f * std::log(u1));
        float z0 = m * std::cos(2.f * pi * u2);
        float z1 = m * std::sin(2.f * pi * u2);

        float cx = (width / 2.f), cy = (height / 2.f);
        if (region) {
            const auto &bounds = constraint_region_bounds_place.at(region->name);
            cx = (bounds.x0 + bounds.x1) / 2.f;
            cy = (bounds.y0 + bounds.y1) / 2.f;
        }

        float x = cx + (width / 250.f) * z0;
        float y = cy + (height / 250.f) * z1;
        x = std::min<float>(width - 1.f, std::max<float>(x, 0));
        y = std::min<float>(height - 1.f, std::max<float>(y, 0));
        return RealPair(x, y);
    }

    RealPair cell_loc(CellInfo *ci, bool ref)
    {
        if (ci->udata == -1) {
            // not handled?
            NPNR_ASSERT_MSG(ci->bel != BelId(),
                            stringf("Cell %s of type %s has no bel", ci->name.c_str(ctx), ci->type.c_str(ctx))
                                    .c_str()); // already fixed
            return RealPair(get_place_loc(ctx->getBelLocation(ci->bel)), 0.5f);
        } else {
            return ref ? mcells.at(ci->udata).ref_pos : mcells.at(ci->udata).pos;
        }
    }

    RealPair limit_to_reg(Region *reg, RealPair val)
    {
        if (reg == nullptr)
            return val;
        const auto &b = constraint_region_bounds_place[reg->name];
        return RealPair(std::max<float>(std::min<float>(val.x, b.x1), b.x0),
                        std::max<float>(std::min<float>(val.y, b.y1), b.y0));
    }

    void place_misc(CellInfo *ci)
    {
        for (auto bel : ctx->getBels()) {
            if (ctx->isValidBelForCellType(ci->type, bel) && ctx->checkBelAvail(bel)) {
                ctx->bindBel(bel, ci, STRENGTH_STRONG);
                if (!ctx->isBelLocationValid(bel)) {
                    ctx->unbindBel(bel);
                } else {
                    log_info("    placed potpourri cell '%s' at bel '%s'\n", ctx->nameOf(ci), ctx->nameOfBel(bel));
                    break;
                }
            }
        }
        if (ci->bel == BelId())
            log_error("Unable to place cell '%s', no BELs remaining to implement cell type '%s'\n", ctx->nameOf(ci),
                      ci->type.c_str(ctx));
    }

    void place_clustered_misc(CellInfo *ci)
    {
        for (auto bel : ctx->getBels()) {
            if (ctx->isValidBelForCellType(ci->type, bel) && ctx->checkBelAvail(bel)) {
                std::vector<std::pair<CellInfo *, BelId>> cluster_placement;
                if (!ctx->getClusterPlacement(ci->cluster, bel, cluster_placement))
                    continue;
                bool invalid = false;
                for (auto &entry : cluster_placement) {
                    if (!ctx->checkBelAvail(entry.second)) {
                        invalid = true;
                    }
                }
                if (invalid)
                    continue;
                for (auto &entry : cluster_placement) {
                    ctx->bindBel(entry.second, entry.first, STRENGTH_STRONG);
                }
                for (auto &entry : cluster_placement) {
                    if (!ctx->isBelLocationValid(entry.second)) {
                        invalid = true;
                        break;
                    }
                }
                if (invalid) {
                    for (auto &entry : cluster_placement) {
                        ctx->unbindBel(entry.second);
                    }
                } else {
                    log_info("    placed potpourri cell cluster '%s' at bel '%s'\n", ctx->nameOf(ci),
                             ctx->nameOfBel(bel));
                    break;
                }
            }
        }
        if (ci->bel == BelId())
            log_error("Unable to place cell cluster '%s', no BELs remaining to implement cell type '%s'\n",
                      ctx->nameOf(ci), ci->type.c_str(ctx));
    }

    void init_cells()
    {
        log_info("⌁ initialising cells...\n");
        // Process non-clustered cells and find clusters
        for (auto &cell : ctx->cells) {
            CellInfo *ci = cell.second.get();
            int cell_group;
            StaticRect rect;
            // Mismatched group case
            if (!lookup_group(ci, cell_group, rect)) {
                if (ci->bel == BelId()) {
                    if (ci->cluster != ClusterId()) {
                        if (ctx->getClusterRootCell(ci->cluster) == ci)
                            place_clustered_misc(ci);
                    } else {
                        place_misc(ci);
                    }
                }
                continue;
            }
            if (ci->cluster != ClusterId()) {
                // Defer processing of macro clusters
                int c_idx = cluster2idx(ci->cluster);
                if (c_idx >= int(macros.size())) {
                    macros.emplace_back();
                    macros.back().root = ctx->getClusterRootCell(ci->cluster);
                }
                auto &m = macros.at(c_idx);
                Loc delta = ctx->getClusterOffset(ci);
                m.cells[ClusterGroupKey(delta.x, delta.y, cell_group)].push_back(ci);
                m.total_cell_count += 1;
            } else {
                // Non-clustered cells can be processed already
                int idx = add_cell(rect, cell_group, rand_loc(ci->region), ci);
                ci->udata = idx;
                auto &mc = mcells.at(idx);
                mc.pin_count += int(ci->ports.size());
                if (ci->bel != BelId()) {
                    // Currently; treat all ready-placed cells as fixed (eventually we might do incremental ripups
                    // here...)
                    Loc loc = get_place_loc(ctx->getBelLocation(ci->bel));
                    mc.pos.x = loc.x + 0.5;
                    mc.pos.y = loc.y + 0.5;
                    mc.is_fixed = true;
                }
            }
        }
        // Process clustered cells
        for (int i = 0; i < int(macros.size()); i++) {
            auto &m = macros.at(i);
            float total_area = 0;
            m.centroid = RealPair(0, 0);
            for (auto &kv : m.cells) {
                const auto &g = cfg.cell_groups.at(kv.first.group);
                // Only treat zero-area cells as zero-area; if this cluster also contains non-zero area cells
                bool has_nonzero = std::any_of(kv.second.begin(), kv.second.end(),
                                               [&](const CellInfo *ci) { return !g.zero_area_cells.count(ci->type); });
                StaticRect cluster_size;
                for (auto ci : kv.second) {
                    if (has_nonzero && g.zero_area_cells.count(ci->type))
                        continue;
                    // Compute an equivalent-area stacked rectange for cells in this cluster group.
                    // There are probably some ugly cases this handles badly.
                    StaticRect r = g.cell_area.at(ci->type);
                    if (auto rect_override = cfg.get_cell_area_override(ctx, ci)) {
                        r = *rect_override;
                    }
                    if (r.w > r.h) {
                        // Long and thin, "stack" vertically
                        // Compute height we add to stack
                        if (cluster_size.w < r.w) {
                            cluster_size.h *= (cluster_size.w / r.w);
                            cluster_size.w = r.w;
                        }
                        cluster_size.h += ((r.w * r.h) / cluster_size.w);
                    } else {
                        // "stack" horizontally
                        if (cluster_size.h < r.h) {
                            cluster_size.w *= (cluster_size.h / r.h);
                            cluster_size.h = r.h;
                        }
                        cluster_size.w += ((r.w * r.h) / cluster_size.h);
                    }
                }
                // Now add the moveable cell
                if (cluster_size.area() > 0) {
                    int idx = add_cell(cluster_size, kv.first.group, rand_loc(kv.second.front()->region),
                                       kv.second.front());
                    auto &mc = mcells.at(idx);
                    if (kv.second.front()->bel != BelId()) {
                        // Currently; treat all ready-placed cells as fixed (eventually we might do incremental ripups
                        // here...)
                        Loc loc = get_place_loc(ctx->getBelLocation(kv.second.front()->bel));
                        mc.pos.x = loc.x + 0.5;
                        mc.pos.y = loc.y + 0.5;
                        mc.is_fixed = true;
                    }
                    for (auto ci : kv.second) {
                        ci->udata = idx;
                        mc.pin_count += int(ci->ports.size());
                    }
                    auto &cc = ccells.at(idx);
                    cc.macro_idx = i;
                    cc.chunk_dx = kv.first.dx;
                    cc.chunk_dy = kv.first.dy;
                    m.centroid.x += float(kv.first.dx) * cluster_size.area();
                    m.centroid.y += float(kv.first.dy) * cluster_size.area();
                    total_area += cluster_size.area();
                    m.conc_cells.push_back(idx);
                }
            }
            if (total_area > 0)
                m.centroid /= total_area;
        }
    }

    const double target_util = 0.7;

    void insert_dark()
    {
        log_info("⌁ inserting dark nodes...\n");
        for (int group = cfg.logic_groups; group < int(groups.size()); group++) {
            array2d<float> bin_area;
            bin_area.reset(m, m);
            // convert loc_area to bins
            auto &g = groups.at(group);
            const auto &cg = cfg.cell_groups.at(group);

            for (auto tile : g.loc_area) {
                StaticRect tile_area(std::sqrt(tile.value), std::sqrt(tile.value));
                iter_slithers(RealPair(tile.x + 0.5f, tile.y + 0.5f), tile_area,
                              [&](int x, int y, float area) { bin_area.at(x, y) += area; });
            }

            int dark_count = 0;
            for (auto bin : bin_area) {
                if (bin.value >= 0.25f)
                    continue;

                StaticRect dark_area(std::sqrt(1.0f - bin.value) * bin_w, std::sqrt(1.0f - bin.value) * bin_h);

                int cell_idx = add_cell(dark_area, group, RealPair((bin.x + 0.5f) * bin_w, (bin.y + 0.5f) * bin_h),
                                        nullptr /*spacer*/);
                mcells.at(cell_idx).is_dark = true;
                ++dark_count;
            }
            log_info("⌁   group %s inserted a total of %d dark nodes\n", ctx->nameOf(cg.name), dark_count);
        }
    }

    void insert_spacer()
    {
        log_info("⌁ inserting spacers...\n");

        for (int group = 0; group < int(groups.size()); group++) {
            const auto &cg = cfg.cell_groups.at(group);
            const auto &g = groups.at(group);
            double util = g.concrete_area / g.total_area;
            log_info("⌁   group %s pre-spacer utilisation %.02f%% (target %.02f%%)\n", ctx->nameOf(cg.name),
                     (util * 100.0), (target_util * 100.0));
            // TODO: better computation of spacer size and placement?
            int inserted_spacers = 0;
            int spacer_count = (g.total_area * target_util - g.concrete_area) / cg.spacer_rect.area();
            if (spacer_count <= 0)
                continue;
            while (inserted_spacers < spacer_count) {
                int x = ctx->rng(width);
                int y = ctx->rng(height);
                // avoid placing spacers at locations with dark nodes
                if (ctx->rngf(1.0) > g.loc_area.at(x, y))
                    continue;
                add_cell(cg.spacer_rect, group, RealPair(x + ctx->rngf(1.0), y + ctx->rngf(1.0)), nullptr /*spacer*/);
                ++inserted_spacers;
            }
            log_info("⌁   group %s inserted a total of %d spacers\n", ctx->nameOf(cg.name), inserted_spacers);
        }
    }

    // TODO: dark node insertion when we have obstructions or non-rectangular placement regions
    int m;
    double bin_w, bin_h;

    void prepare_density_bins()
    {
        // TODO: a m x m grid follows the paper and makes the DCTs easier, but is it actually ideal for non-square
        // FPGAs?
        m = 1 << int(std::ceil(std::log2(std::max(width, height))));
        bin_w = double(width) / m;
        bin_h = double(height) / m;

        for (auto &g : groups) {
            g.density.reset(m, m, 0);
            g.density_fft.reset(m, m, 0);
            g.electro_phi.reset(m, m, 0);
            g.electro_fx.reset(m, m, 0);
            g.electro_fy.reset(m, m, 0);
            g.cs_table_fft.resize(m * 3 / 2, 0);
            g.work_area_fft.resize(std::round(std::sqrt(m)) + 2, 0);
            g.work_area_fft.at(0) = 0;
        }
    }

    template <typename TFunc> void iter_slithers(RealPair pos, StaticRect rect, TFunc func)
    {
        // compute the stamp over bins (this could probably be more efficient?)

        double width = rect.w, height = rect.h;
        double scaled_density = 1.0;
        if (width < bin_w) {
            scaled_density *= (width / bin_w);
            width = bin_w;
        }
        if (height < bin_h) {
            scaled_density *= (height / bin_h);
            height = bin_h;
        }

        double x0 = pos.x - width / 2.f, x1 = pos.x + width / 2.f;
        double y0 = pos.y - height / 2.f, y1 = pos.y + height / 2.f;
        for (int y = int(y0 / bin_h); y <= int(y1 / bin_h); y++) {
            for (int x = int(x0 / bin_w); x <= int(x1 / bin_w); x++) {
                if (x < 0 || x >= m || y < 0 || y >= m)
                    continue;
                double slither_w = 1.0, slither_h = 1.0;
                if (y == int(y0 / bin_h)) // y slithers
                    slither_h = ((y + 1) * bin_h) - y0;
                else if (y == int(y1 / bin_h))
                    slither_h = (y1 - y * bin_h);
                if (x == int(x0 / bin_w)) // x slithers
                    slither_w = ((x + 1) * bin_w) - x0;
                else if (x == int(x1 / bin_w))
                    slither_w = (x1 - x * bin_w);
                func(x, y, scaled_density * slither_w * slither_h);
            }
        }
    };

    void compute_density(int group, bool ref)
    {
        auto &g = groups.at(group);
        // reset
        for (auto entry : g.density)
            entry.value = 0;
        // populate
        for (int idx = 0; idx < int(mcells.size()); idx++) {
            auto &mc = mcells.at(idx);
            if (mc.group != group)
                continue;
            // scale width and height to be at least one bin (local density smoothing from the eplace paper)
            // TODO: should we really do this every iteration?

            auto pos = ref ? mc.ref_pos : mc.pos;
            iter_slithers(pos, mc.rect, [&](int x, int y, float area) { g.density.at(x, y) += area; });
        }
    }

    void compute_conc_density()
    {
        for (auto &g : groups)
            g.conc_density.reset(width, height, 0);
        for (int idx = 0; idx < int(ccells.size()); idx++) {
            auto &mc = mcells.at(idx);
            if (mc.is_fixed)
                continue;
            auto &g = groups.at(mc.group);
            auto loc = mc.pos;
            auto size = mc.rect;

            for (int dy = 0; dy <= int(size.h); dy++) {
                for (int dx = 0; dx <= int(size.w); dx++) {
                    float h = (dy == int(size.h)) ? (size.h - int(size.h)) : 1;
                    float w = (dx == int(size.w)) ? (size.w - int(size.w)) : 1;
                    if ((loc.x + dx) >= 0 && (loc.x + dx) < width && (loc.y + dy) >= 0 && (loc.y + dy) < height)
                        g.conc_density.at(loc.x + dx, loc.y + dy) += w * h;
                }
            }
        }
    }

    void compute_overlap(bool print)
    {
        // populate for concrete cells only
        compute_conc_density();

        std::string overlap_str = "";
        for (int idx = 0; idx < int(groups.size()); idx++) {
            auto &g = groups.at(idx);
            g.overlap = 0;
            float total_area = 0;
            for (auto tile : g.loc_area) {
                // g.overlap += std::max<float>(0, g.conc_density.at(tile.x, tile.y) - tile.value);
                g.overlap += std::max<float>(0, g.conc_density.at(tile.x, tile.y) - 1);
                total_area += g.conc_density.at(tile.x, tile.y);
            }
            g.overlap /= std::max(1.0f, total_area);
            if (!overlap_str.empty())
                overlap_str += ", ";
            overlap_str += stringf("%s=%.1f%%", cfg.cell_groups.at(idx).name.c_str(ctx), g.overlap * 100);
            if (dump_density)
                g.conc_density.write_csv(stringf("out_conc_density_%d_%d.csv", iter, idx));
        }
        if (print)
            log_info("   overlap: %s\n", overlap_str.c_str());
    }

    void run_fft(int group)
    {
        // get data into form that fft wants
        auto &g = groups.at(group);
        for (auto entry : g.density)
            g.density_fft.at(entry.x, entry.y) = entry.value;
        if (fft_debug || dump_density)
            g.density_fft.write_csv(stringf("out_bin_density_%d_%d.csv", iter, group));
        // Based on
        // https://github.com/ALIGN-analoglayout/ALIGN-public/blob/master/PlaceRouteHierFlow/EA_placer/FFT/fft.cpp
        // initial DCT for coefficients
        ddct2d(m, m, -1, g.density_fft.data(), nullptr, g.work_area_fft.data(), g.cs_table_fft.data());
        // postprocess coefficients
        for (int x = 0; x < m; x++)
            g.density_fft.at(x, 0) *= 0.5f;
        for (int y = 0; y < m; y++)
            g.density_fft.at(0, y) *= 0.5f;
        for (int x = 0; x < m; x++)
            for (int y = 0; y < m; y++)
                g.density_fft.at(x, y) *= (4.0f / (m * m));
        // scale inputs to IDCT for potentials and field
        for (int x = 0; x < m; x++) {
            float wx = pi * (x / float(m));
            float wx2 = wx * wx;
            for (int y = 0; y < m; y++) {
                float wy = pi * (y / float(m));
                float wy2 = wy * wy;

                float dens = g.density_fft.at(x, y);
                float phi = 0, ex = 0, ey = 0;

                if (x != 0 || y != 0) { // avoid divide by zero...
                    phi = dens / (wx2 + wy2);
                    ex = phi * wx;
                    ey = phi * wy;
                }

                g.electro_phi.at(x, y) = phi;
                g.electro_fx.at(x, y) = ex;
                g.electro_fy.at(x, y) = ey;
            }
        }
        // IDCT for potential; 2D derivatives for field
        ddct2d(m, m, 1, g.electro_phi.data(), nullptr, g.work_area_fft.data(), g.cs_table_fft.data());
        ddsct2d(m, m, 1, g.electro_fx.data(), nullptr, g.work_area_fft.data(), g.cs_table_fft.data());
        ddcst2d(m, m, 1, g.electro_fy.data(), nullptr, g.work_area_fft.data(), g.cs_table_fft.data());
        if (fft_debug) {
            g.electro_phi.write_csv(stringf("out_bin_phi_%d_%d.csv", iter, group));
            g.electro_fx.write_csv(stringf("out_bin_ex_%d_%d.csv", iter, group));
            g.electro_fy.write_csv(stringf("out_bin_ey_%d_%d.csv", iter, group));
        }
    }

    void compute_bounds(PlacerNet &net, Axis axis, bool ref)
    {
        NetInfo *ni = net.ni;
        auto drv_loc = cell_loc(ni->driver.cell, ref);
        // seed with driver location
        net.b1.at(axis) = net.b0.at(axis) = drv_loc.at(axis);
        // iterate over users
        for (auto &usr : ni->users) {
            auto usr_loc = cell_loc(usr.cell, ref);
            net.b1.at(axis) = std::max(net.b1.at(axis), usr_loc.at(axis));
            net.b0.at(axis) = std::min(net.b0.at(axis), usr_loc.at(axis));
        }
    }

    RealPair wl_coeff{0.5f, 0.5f};

    void update_nets(bool ref)
    {
        static constexpr float min_wirelen_force = -3000.f;
        pool.run(2 * nets.size(), [&](int i) {
            auto &net = nets.at(i / 2);
            auto axis = (i % 2) ? Axis::Y : Axis::X;
            if (net.skip)
                return;
            net.min_exp.at(axis) = 0;
            net.x_min_exp.at(axis) = 0;
            net.max_exp.at(axis) = 0;
            net.x_max_exp.at(axis) = 0;
            // update bounding box
            compute_bounds(net, axis, ref);
            // The exponents are taken relative to the edge of the bounding box they pull towards, so none is
            // positive and the largest term of each sum is exp(0). Every expression below that uses them is a
            // ratio in which a common factor cancels, so the reference point changes no result; with the centre
            // of the box as the reference, exp() overflowed a float on a net spanning more than about 355 rows
            // or columns (half the span times wl_coeff over 88.7), which a large device has.
            const float lo = net.b0.at(axis), hi = net.b1.at(axis);
            for (auto &port : net.ports) {
                if (!port.ref.cell)
                    continue;
                RealPair loc = cell_loc(port.ref.cell, ref);
                // update weighted-average model exponents
                float emin = (lo - loc.at(axis)) * wl_coeff.at(axis);
                float emax = (loc.at(axis) - hi) * wl_coeff.at(axis);

                if (emin > min_wirelen_force) {
                    port.min_exp.at(axis) = std::exp(emin);
                    net.min_exp.at(axis) += port.min_exp.at(axis);
                    net.x_min_exp.at(axis) += loc.at(axis) * port.min_exp.at(axis);
                } else {
                    port.min_exp.at(axis) = PlacerPort::invalid;
                }
                if (emax > min_wirelen_force) {
                    port.max_exp.at(axis) = std::exp(emax);
                    net.max_exp.at(axis) += port.max_exp.at(axis);
                    NPNR_ASSERT(std::isfinite(port.max_exp.at(axis)));
                    net.x_max_exp.at(axis) += loc.at(axis) * port.max_exp.at(axis);
                    NPNR_ASSERT(std::isfinite(net.x_max_exp.at(axis)));
                } else {
                    port.max_exp.at(axis) = PlacerPort::invalid;
                }
            }
            net.wa_wl.at(axis) =
                    (net.x_max_exp.at(axis) / net.max_exp.at(axis)) - (net.x_min_exp.at(axis) / net.min_exp.at(axis));
        });
    }

    std::vector<std::pair<CellInfo *, RealPair>> gathered_wirelen_grad;

    float wirelen_grad(CellInfo *cell, Axis axis, bool ref)
    {
        float gradient = 0;
        if (cell->udata == -1)
            return 0;
        RealPair loc = cell_loc(cell, ref);
        for (auto &port : cell->ports) {
            NetInfo *ni = port.second.net;
            if (!ni)
                continue;
            auto &nd = nets.at(ni->udata);
            if (nd.skip)
                continue;
            auto &pd = nd.ports.at(port.second.type == PORT_OUT ? (nd.ports.size() - 1) : port.second.user_idx.idx());
            // From Replace
            // TODO: check these derivatives on paper
            double d_min = 0, d_max = 0;
            if (pd.has_min_exp(axis)) {
                double min_sum = nd.min_exp.at(axis), x_min_sum = nd.x_min_exp.at(axis);
                d_min = (min_sum * (pd.min_exp.at(axis) * (1.0f - wl_coeff.at(axis) * loc.at(axis))) +
                         wl_coeff.at(axis) * pd.min_exp.at(axis) * x_min_sum) /
                        (min_sum * min_sum);
                NPNR_ASSERT(std::isfinite(d_min));
            }
            if (pd.has_max_exp(axis)) {
                double max_sum = nd.max_exp.at(axis), x_max_sum = nd.x_max_exp.at(axis);
                d_max = (max_sum * (pd.max_exp.at(axis) * (1.0f + wl_coeff.at(axis) * loc.at(axis))) -
                         wl_coeff.at(axis) * pd.max_exp.at(axis) * x_max_sum) /
                        (max_sum * max_sum);
                NPNR_ASSERT(std::isfinite(d_max));
            }
            float crit = 0.0;
            if (cfg.timing_driven) {
                if (port.second.type == PORT_IN) {
                    crit = tmg.get_criticality(CellPortKey(cell->name, port.first));
                } else if (port.second.type == PORT_OUT) {
                    if (ni && int(ni->users.entries()) < cfg.timing_drv_fanout) {
                        for (auto usr : ni->users)
                            crit = std::max(crit, tmg.get_criticality(CellPortKey(usr)));
                    }
                }
            }
            float weight = 1.0 + cfg.timing_weight * std::pow(crit, cfg.timing_exp);
            gradient += weight * (d_min - d_max);
        }

        NPNR_ASSERT(std::isfinite(gradient));
        return gradient;
    }

    std::vector<float> dens_penalty;
    float nesterov_a = 1.0f;

    void update_gradients(bool ref = true, bool set_prev = true, bool init_penalty = false)
    {
        // TODO: skip non-group cells more efficiently?
        pool.run(groups.size(), [&](int group) {
            if (groups.at(group).enabled) {
                compute_density(group, ref);
                run_fft(group);
            }
        });
        update_nets(ref);
        // First loop: back up gradients if required; set to zero; and compute density gradient
        pool.run(mcells.size(), [&](int i) {
            auto &cell = mcells.at(i);
            auto &g = groups.at(cell.group);
            if (!g.enabled)
                return;
            if (set_prev && ref) {
                cell.last_wl_grad = cell.ref_wl_grad;
                cell.last_dens_grad = cell.ref_dens_grad;
                cell.last_total_grad = cell.ref_total_grad;
            }
            // wirelength gradient updated based on cell instances in next loop
            (ref ? cell.ref_wl_grad : cell.wl_grad) = RealPair(0, 0);
            // density grad based on bins - do we need to interpolate?
            auto &grad = (ref ? cell.ref_dens_grad : cell.dens_grad);
            grad = RealPair(0, 0);
            iter_slithers((ref ? cell.ref_pos : cell.pos), cell.rect, [&](int x, int y, float area) {
                grad += RealPair(g.electro_fx.at(x, y) * area, g.electro_fy.at(x, y) * area);
            });
            // total gradient computed at the end
            (ref ? cell.ref_total_grad : cell.total_grad) = RealPair(0, 0);
        });
        if (gathered_wirelen_grad.empty()) {
            for (auto &cell : ctx->cells) {
                CellInfo *ci = cell.second.get();
                if (ci->udata == -1)
                    continue;
                gathered_wirelen_grad.emplace_back(ci, RealPair());
            }
        }
        // Compute wirelength gradients for cells in parallel, this is a slow part
        pool.run(gathered_wirelen_grad.size(), [&](int i) {
            auto &entry = gathered_wirelen_grad.at(i);
            CellInfo *ci = entry.first;
            float wl_gx = wirelen_grad(ci, Axis::X, ref);
            float wl_gy = wirelen_grad(ci, Axis::Y, ref);
            entry.second = RealPair(wl_gx, wl_gy);
        });
        // Second loop: sum up wirelength gradients across concrete cell instances
        for (auto entry : gathered_wirelen_grad) {
            auto &mc = mcells.at(entry.first->udata);
            (ref ? mc.ref_wl_grad : mc.wl_grad) += entry.second;
        }
        if (init_penalty) {
            // set initial density penalty
            double wirelen_sum = 0, force_sum = 0;
            for (int i = 0; i < int(ccells.size()); i++) {
                auto mc = mcells.at(i);
                wirelen_sum += std::abs(mc.ref_wl_grad.x) + std::abs(mc.ref_wl_grad.y);
                force_sum += std::abs(mc.ref_dens_grad.x) + std::abs(mc.ref_dens_grad.y);
            }
            const float eta = 1e-3;
            float init_dens_penalty = eta * (wirelen_sum / force_sum);
            NPNR_ASSERT(std::isfinite(init_dens_penalty));
            log_info("initial density penalty: %f\n", init_dens_penalty);
            dens_penalty.resize(groups.size(), init_dens_penalty);
            update_potentials(true); // set initial potential
        }
        // Third loop: compute total gradient, and precondition
        // TODO: ALM as well as simple penalty
        for (auto &cell : mcells) {
#if 0
            if (!cell.is_spacer) {
                printf("%d (%f, %f) wirelen_grad: (%f,%f) density_grad: (%f,%f)\n", iter, cell.ref_pos.x,
                       cell.ref_pos.y, cell.ref_wl_grad.x, cell.ref_wl_grad.y, cell.ref_dens_grad.x,
                       cell.ref_dens_grad.y);
            }
#endif
            if (!groups.at(cell.group).enabled)
                continue;
            // Preconditioner from replace for now

            float dens_penalty_mult = (cell.group >= cfg.logic_groups) ? 10.f : 1.f;

            float precond = std::max(1.0f, float(cell.pin_count) + dens_penalty_mult * dens_penalty[cell.group] * cell.rect.area());
            if (ref) {
                cell.ref_total_grad =
                        ((cell.ref_wl_grad * -1) - cell.ref_dens_grad * dens_penalty[cell.group] * dens_penalty_mult) / precond;
            } else {
                cell.total_grad = ((cell.wl_grad * -1) - cell.dens_grad * dens_penalty[cell.group] * dens_penalty_mult) / precond;
            }
        }
    }

    float steplen = 0.01;

    float get_steplen()
    {
        float coord_dist = 0;
        float grad_dist = 0;
        int n = 0;
        for (auto &cell : mcells) {
            if (cell.is_fixed || cell.is_dark || !groups.at(cell.group).enabled)
                continue;
            coord_dist += (cell.ref_pos.x - cell.last_ref_pos.x) * (cell.ref_pos.x - cell.last_ref_pos.x);
            coord_dist += (cell.ref_pos.y - cell.last_ref_pos.y) * (cell.ref_pos.y - cell.last_ref_pos.y);
            grad_dist +=
                    (cell.ref_total_grad.x - cell.last_total_grad.x) * (cell.ref_total_grad.x - cell.last_total_grad.x);
            grad_dist +=
                    (cell.ref_total_grad.y - cell.last_total_grad.y) * (cell.ref_total_grad.y - cell.last_total_grad.y);
            n++;
        }
        coord_dist = std::sqrt(coord_dist / (2 * float(n)));
        grad_dist = std::sqrt(grad_dist / (2 * float(n)));
        if (ctx->verbose)
            log_info("coord_dist: %f grad_dist: %f\n", coord_dist, grad_dist);
        return coord_dist / grad_dist;
        // return 0.1;
    }

    float system_hpwl()
    {
        float hpwl = 0;
        for (auto &net : nets) {
            if (net.skip)
                continue;
            // update bounding box
            compute_bounds(net, Axis::X, false);
            compute_bounds(net, Axis::Y, false);
            hpwl += cfg.hpwl_scale_x * (net.b1.x - net.b0.x);
            hpwl += cfg.hpwl_scale_y * (net.b1.y - net.b0.y);
        }
        return hpwl;
    }

    void update_potentials(bool init = false)
    {
        for (auto &group : groups)
            group.curr_potential = 0;
        for (auto &cell : mcells) {
            auto &g = groups.at(cell.group);
            iter_slithers(cell.ref_pos, cell.rect,
                          [&](int x, int y, float area) { g.curr_potential += g.electro_phi.at(x, y) * area; });
        }
        if (init) {
            for (auto &group : groups)
                group.init_potential = group.curr_potential;
        }
    }

    float system_potential()
    {
        float pot = 0;
        for (auto &group : groups) {
            if (group.enabled)
                pot += group.curr_potential;
        }
        return pot;
    }

    float penalty_beta = 2.0e3f;
    float alpha_l = 1.05f, alpha_h = 1.06f;
    double penalty_incr = alpha_h - 1;
    void update_penalties()
    {
        float pot_norm = 0;
        // compute L2-norm of relative system potential
        std::vector<float> rel_pot;
        for (int g = 0; g < int(groups.size()); g++) {
            auto &group = groups.at(g);
            if (!group.enabled)
                continue;
            float phi_hat = group.curr_potential / group.init_potential;
            rel_pot.push_back(phi_hat);
            pot_norm += phi_hat * phi_hat;
        }
        pot_norm = sqrt(pot_norm);
        log_info("pot_norm: %f\n", pot_norm);
        // update penalty multiplier (ELFPlace equation 22)
        double log_term = std::log(penalty_beta * pot_norm + 1);
        penalty_incr = penalty_incr * ((log_term / (log_term + 1)) * (alpha_h - alpha_l) + alpha_l);
        // update density penalties (ELFPlace equation 21)
        for (int g = 0; g < int(groups.size()); g++) {
            if (!groups.at(g).enabled)
                continue;
            float next_penalty = dens_penalty.at(g) * (1 + (penalty_incr * (rel_pot.at(g) / pot_norm)));
            dens_penalty.at(g) = next_penalty;
        }
    }

    void initialise()
    {
        float initial_steplength = 0.01f;
        // Update current and previous gradients with initial solution
        for (auto &cell : mcells) {
            cell.ref_pos = cell.pos;
        }
        while (true) {
            update_gradients(true, true, /* init_penalty */ true);
            // compute a "fake" previous position based on an arbitrary steplength and said gradients for nesterov
            for (auto &cell : mcells) {
                if (cell.is_fixed || cell.is_dark)
                    continue;
                // save current position in last_pos
                cell.last_pos = cell.pos;
                cell.last_ref_pos = cell.ref_pos;
                // compute previous position; but store it in current for gradient computation
                cell.ref_pos = cell.pos - cell.ref_total_grad * initial_steplength;
            }
            // Compute the previous gradients (albeit into the current state fields)
            update_gradients(true);
            // Now we have the fake previous state in the current state
            for (auto &cell : mcells) {
                if (cell.is_fixed || cell.is_dark)
                    continue;
                std::swap(cell.last_ref_pos, cell.ref_pos);
                std::swap(cell.ref_total_grad, cell.last_total_grad);
                std::swap(cell.ref_wl_grad, cell.last_wl_grad);
                std::swap(cell.ref_dens_grad, cell.last_dens_grad);
            }
            float next_steplen = get_steplen();
            log_info("initial steplen=%f next steplen = %f\n", initial_steplength, next_steplen);
            if (next_steplen != 0 && std::isfinite(next_steplen) && std::abs(next_steplen) < 1e10) {
                break;
            } else {
                initial_steplength *= 10;
            }
        }
        update_timing();
    }

    RealPair clamp_loc(RealPair loc)
    {
        return RealPair(std::max<float>(0, std::min<float>(width - 1, loc.x)),
                        std::max<float>(0, std::min<float>(height - 1, loc.y)));
    }

    void update_chains()
    {
        // Move the post-solve position of a chain towards be the weighted average of its constituents
        // The strength increases with iterations
        float alpha = std::min<float>(std::pow(1.0005f, iter) - 1, 1.0f);
        float dist = 0;
        for (int i = 0; i < int(macros.size()); i++) {
            auto &macro = macros.at(i);
            float total_area = 0;
            const float area_epsilon = 0.05;
            RealPair pos(0, 0), ref_pos(0, 0);
            for (int c : macro.conc_cells) {
                auto &mc = mcells.at(c);
                float a = std::max(mc.rect.area(), area_epsilon);
                pos += mc.pos * a;
                ref_pos += mc.ref_pos * a;
                total_area += a;
            }
            pos /= total_area;
            ref_pos /= total_area;
            for (int c : macro.conc_cells) {
                auto &cc = ccells.at(c);
                auto &mc = mcells.at(c);
                if (mc.is_fixed)
                    continue;
                auto last_pos = mc.pos;
                mc.pos = mc.pos * (1 - alpha) + (pos + RealPair(cc.chunk_dx, cc.chunk_dy) - macro.centroid) * alpha;
                mc.ref_pos = mc.ref_pos * (1 - alpha) +
                             (ref_pos + RealPair(cc.chunk_dx, cc.chunk_dy) - macro.centroid) * alpha;
                dist += std::sqrt(std::pow(last_pos.x - mc.pos.x, 2) + std::pow(last_pos.y - mc.pos.y, 2));
            }
        }
        if (ctx->verbose)
            log_info("   update_chains distance %.2f\n", dist);
    }

    void step(bool print)
    {
        // TODO: update penalties; wirelength factor; etc
        steplen = get_steplen();
        std::string penalty_str = "";
        for (auto p : dens_penalty) {
            penalty_str += stringf("%s%.2f", penalty_str.empty() ? "" : ", ", p);
        }
        if (print)
            log_info("iter=%d steplen=%f a=%f penalty=[%s]\n", iter, steplen, nesterov_a, penalty_str.c_str());
        float a_next = (1.0f + std::sqrt(4.0f * nesterov_a * nesterov_a + 1)) / 2.0f;
        // Update positions using Nesterov's
        for (int idx = 0; idx < int(mcells.size()); idx++) {
            auto &cell = mcells.at(idx);
            if (cell.is_fixed || cell.is_dark || !groups.at(cell.group).enabled)
                continue;
            // save current position in last_pos
            cell.last_ref_pos = cell.ref_pos;
            cell.last_pos = cell.pos;
            // compute new position
            cell.pos = clamp_loc(cell.ref_pos - cell.ref_total_grad * steplen);
            // compute reference position
            cell.ref_pos = clamp_loc(cell.pos + (cell.pos - cell.last_pos) * ((nesterov_a - 1) / a_next));
            if (idx < int(ccells.size()) && ccells.at(idx).base_cell->region != nullptr) {
                cell.pos = limit_to_reg(ccells.at(idx).base_cell->region, cell.pos);
                cell.ref_pos = limit_to_reg(ccells.at(idx).base_cell->region, cell.ref_pos);
            }
        }
        nesterov_a = a_next;
        update_chains();
        update_gradients(true);
        update_potentials();
        if (ctx->verbose) {
            std::string pot_str = "";
            for (auto &g : groups) {
                pot_str += stringf("%s%.0f", pot_str.empty() ? "" : ", ", g.curr_potential);
            }
            log_info("    potentials: [%s]\n", pot_str.c_str());
        }
        if (print)
            log_info("   system potential: %.0f hpwl: %.0f\n", system_potential(), system_hpwl());
        compute_overlap(print);
        if ((iter % 10) == 0)
            update_timing();
    }

    void update_timing()
    {
        if (!cfg.timing_driven)
            return;
        for (auto &net : nets) {
            NetInfo *ni = net.ni;
            if (ni->driver.cell == nullptr)
                continue;
            RealPair drv_loc = cell_loc(ni->driver.cell, false);
            for (auto usr : ni->users.enumerate()) {
                RealPair usr_loc = cell_loc(usr.value.cell, false);
                delay_t est_delay = ctx->predictDelay(get_bel_loc(Loc(drv_loc.x, drv_loc.y, 0)), ni->driver.port,
                    get_bel_loc(Loc(usr_loc.x, usr_loc.y, 0)), usr.value.port);
                tmg.set_route_delay(CellPortKey(usr.value), DelayPair(est_delay));
            }
        }
        tmg.run(false);
    }

    // ---- stage figures: the same connection-length figure as the Xilinx place-metrics (mean Manhattan distance in
    // bel tiles over the connections with a timed sink), from solver positions before legalisation and from bels after
    std::vector<std::vector<char>> conn_timed; // per nets[] entry, per user index
    void build_timed_set()
    {
        if (!conn_timed.empty())
            return;
        if (!cfg.timing_driven) {
            for (auto &net : nets) {
                NetInfo *ni = net.ni;
                if (ni->driver.cell == nullptr)
                    continue;
                for (auto &usr : ni->users)
                    tmg.set_route_delay(CellPortKey(usr), DelayPair(0));
            }
            tmg.run(false);
        }
        conn_timed.resize(nets.size());
        for (int i = 0; i < int(nets.size()); i++) {
            NetInfo *ni = nets.at(i).ni;
            conn_timed.at(i).resize(ni->users.capacity(), 0);
            if (ni->driver.cell == nullptr)
                continue;
            for (auto usr : ni->users.enumerate()) {
                delay_t arr, slack;
                conn_timed.at(i).at(usr.index.idx()) = tmg.get_arrival_slack(CellPortKey(usr.value), arr, slack);
            }
        }
    }

    // Where a cell is for the stage figures; false for a cell that has no position yet.
    bool stage_loc(const CellInfo *ci, bool from_bels, Loc &loc)
    {
        if (from_bels || ci->udata == -1) {
            if (ci->bel != BelId()) {
                loc = ctx->getBelLocation(ci->bel);
                return true;
            }
            // a zero-area cell of a macro: where its root is, or is meant to go
            if (ci->cluster == ClusterId())
                return false;
            const CellInfo *root = ctx->getClusterRootCell(ci->cluster);
            if (root->bel != BelId() && (from_bels || root->udata == -1)) {
                loc = ctx->getBelLocation(root->bel);
                return true;
            }
            if (root->udata == -1)
                return false;
            ci = root;
        }
        const auto &p = mcells.at(ci->udata).pos;
        loc = get_bel_loc(Loc(int(p.x), int(p.y), 0));
        return true;
    }

    void log_stage(const char *stage, bool from_bels)
    {
        if (!cfg.stage_metrics)
            return;
        build_timed_set();
        long total = 0;
        int count = 0;
        double hpwl = 0;
        for (int i = 0; i < int(nets.size()); i++) {
            NetInfo *ni = nets.at(i).ni;
            if (ni->driver.cell == nullptr)
                continue;
            Loc d;
            if (!stage_loc(ni->driver.cell, from_bels, d))
                continue;
            int x0 = d.x, x1 = d.x, y0 = d.y, y1 = d.y;
            for (auto usr : ni->users.enumerate()) {
                Loc u;
                if (!stage_loc(usr.value.cell, from_bels, u))
                    continue;
                x0 = std::min(x0, u.x);
                x1 = std::max(x1, u.x);
                y0 = std::min(y0, u.y);
                y1 = std::max(y1, u.y);
                if (!conn_timed.at(i).at(usr.index.idx()))
                    continue;
                total += std::abs(u.x - d.x) + std::abs(u.y - d.y);
                count++;
            }
            if (!nets.at(i).skip)
                hpwl += cfg.hpwl_scale_x * (x1 - x0) + cfg.hpwl_scale_y * (y1 - y0);
        }
        log_info("stage-metrics %s: placer HPWL %.0f, bel-grid HPWL %.0f, timed connections %d mean %.2f tiles\n",
                 stage, from_bels ? bel_hpwl() : system_hpwl(), hpwl, count, double(total) / std::max(1, count));
    }

    // HPWL in placer coordinates from the bound bels (comparable with system_hpwl)
    float bel_hpwl()
    {
        float hpwl = 0;
        for (auto &net : nets) {
            if (net.skip)
                continue;
            NetInfo *ni = net.ni;
            Loc d = get_place_loc(ctx->getBelLocation(ni->driver.cell->bel));
            int x0 = d.x, x1 = d.x, y0 = d.y, y1 = d.y;
            for (auto &usr : ni->users) {
                Loc u = get_place_loc(ctx->getBelLocation(usr.cell->bel));
                x0 = std::min(x0, u.x);
                x1 = std::max(x1, u.x);
                y0 = std::min(y0, u.y);
                y1 = std::max(y1, u.y);
            }
            hpwl += cfg.hpwl_scale_x * (x1 - x0) + cfg.hpwl_scale_y * (y1 - y0);
        }
        return hpwl;
    }

    // displacement from solver position (in bel tiles) of the cells legalised in the last step
    void log_displacement(bool dsp_bram)
    {
        if (!cfg.stage_metrics)
            return;
        std::vector<int> disp;
        for (int i = 0; i < int(ccells.size()); i++) {
            auto &mc = mcells.at(i);
            if (dsp_bram != (mc.group >= cfg.logic_groups))
                continue;
            for (CellInfo *ci : cells_of_mcell(i)) {
                if (ci->bel == BelId())
                    continue;
                Loc s = get_bel_loc(Loc(int(mc.solver_pos.x), int(mc.solver_pos.y), 0));
                Loc b = ctx->getBelLocation(ci->bel);
                disp.push_back(std::abs(s.x - b.x) + std::abs(s.y - b.y));
            }
        }
        if (disp.empty())
            return;
        std::sort(disp.begin(), disp.end());
        long sum = 0;
        int over2 = 0, over5 = 0, over10 = 0, moved = 0;
        for (int d : disp) {
            sum += d;
            moved += (d > 0);
            over2 += (d > 2);
            over5 += (d > 5);
            over10 += (d > 10);
        }
        auto pct = [&](double q) { return disp.at(std::min<size_t>(disp.size() - 1, size_t(q * disp.size()))); };
        log_info("displacement (bel tiles) of %d cells: mean %.2f, median %d, p90 %d, p99 %d, max %d; moved %.1f%%, "
                 ">2 %.1f%%, >5 %.1f%%, >10 %.1f%%\n",
                 int(disp.size()), double(sum) / disp.size(), pct(0.5), pct(0.9), pct(0.99), disp.back(),
                 100.0 * moved / disp.size(), 100.0 * over2 / disp.size(), 100.0 * over5 / disp.size(),
                 100.0 * over10 / disp.size());
    }

    // the netlist cells a concrete placer cell stands for (one, or a chunk of a macro)
    std::vector<CellInfo *> cells_of_mcell(int i)
    {
        auto &cc = ccells.at(i);
        if (cc.macro_idx == -1)
            return {cc.base_cell};
        auto &m = macros.at(cc.macro_idx);
        std::vector<CellInfo *> result;
        for (auto &kv : m.cells)
            if (kv.first.dx == cc.chunk_dx && kv.first.dy == cc.chunk_dy && kv.second.front()->udata == i)
                for (auto ci : kv.second)
                    result.push_back(ci);
        return result;
    }

    void legalise_step(bool dsp_bram)
    {
        for (int i = 0; i < int(ccells.size()); i++) {
            auto &mc = mcells.at(i);
            auto &cc = ccells.at(i);
            mc.solver_pos = mc.pos;
            if (dsp_bram && mc.group < cfg.logic_groups)
                continue;
            if (!dsp_bram && mc.group >= cfg.logic_groups)
                continue;
            if (cc.macro_idx != -1 && i != macros.at(cc.macro_idx).root->udata)
                continue;      // not macro root
            if (mc.is_fixed) { // already placed
                NPNR_ASSERT(cc.base_cell->bel != BelId());
                continue;
            }
            enqueue_legalise(i);
        }
        // in the DSP/BRAM step, also merge any cells outside of a group (global buffers, other random crud/singletons)
        for (auto &cell : ctx->cells) {
            if (cell.second->udata == -1)
                enqueue_legalise(cell.second.get());
        }
        float pre_hpwl = system_hpwl();
        auto leg_start = std::chrono::high_resolution_clock::now();
        if (!dsp_bram && cfg.legaliser == "window") {
            log_info("Window legalising %d cells...\n", int(to_legalise.size()));
            legalise_placement_window();
        } else {
            log_info("Strict legalising %d cells...\n", int(to_legalise.size()));
            legalise_placement_strict(true);
        }
        auto leg_end = std::chrono::high_resolution_clock::now();
        update_nets(true);
        float post_hpwl = system_hpwl();
        log_info("HPWL after legalise: %f (delta: %f), %.2fs\n", post_hpwl, post_hpwl - pre_hpwl,
                 std::chrono::duration<double>(leg_end - leg_start).count());
        log_displacement(dsp_bram);
        if (ctx->verbose) {
            std::vector<float> disp_by_group(cfg.cell_groups.size());
            for (int i = 0; i < int(ccells.size()); i++) {
                auto &mc = mcells.at(i);
                disp_by_group.at(mc.group) +=
                        std::sqrt(std::pow(mc.pos.x - mc.solver_pos.x, 2) + std::pow(mc.pos.y - mc.solver_pos.y, 2));
            }
            log_info(" displacement by group: \n");
            for (int i = 0; i < int(cfg.cell_groups.size()); i++) {
                log_info("    %s %.0f\n", cfg.cell_groups.at(i).name.c_str(ctx), disp_by_group.at(i));
            }
        }
    }

    void enqueue_legalise(int cell_idx)
    {
        NPNR_ASSERT(cell_idx < int(ccells.size())); // we should never be legalising spacers or dark nodes
        auto &ccell = ccells.at(cell_idx);
        if (ccell.macro_idx != -1) {
            // is a macro
            auto &macro = macros.at(ccell.macro_idx);
            to_legalise.emplace(macro.total_cell_count, macro.root->name);
        } else {
            to_legalise.emplace(1, ccell.base_cell->name);
        }
    }

    void enqueue_legalise(CellInfo *ci)
    {
        if (ci->udata != -1) {
            // managed by static
            enqueue_legalise(ci->udata);
        } else {
            // special case
            to_legalise.emplace(1, ci->name);
        }
    }
    // Strict placement legalisation, performed after the initial HeAP spreading
    void legalise_placement_strict(bool require_validity = true)
    {
        // At the moment we don't follow the full HeAP algorithm using cuts for legalisation, instead using
        // the simple greedy largest-macro-first approach.
        int ripup_radius = 2;
        int chain_ripup_radius = std::max(bel_width, bel_height); // only as a last resort
        int total_iters = 0;
        int total_iters_noreset = 0;
        while (!to_legalise.empty()) {
            auto top = to_legalise.top();
            to_legalise.pop();

            CellInfo *ci = ctx->cells.at(top.second).get();
            // Was now placed, ignore
            if (ci->bel != BelId())
                continue;
            // log_info("   Legalising %s (%s) %d\n", top.second.c_str(ctx), ci->type.c_str(ctx), top.first);
            FastBels::FastBelsData *fb;
            fast_bels.getBelsForCellType(ci->type, &fb);
            int radius = 0;
            int iter = 0;
            int iter_at_radius = 0;
            bool placed = false;
            BelId bestBel;
            int best_inp_len = std::numeric_limits<int>::max();

            total_iters++;
            total_iters_noreset++;
            if (total_iters > int(ccells.size())) {
                total_iters = 0;
                ripup_radius = std::min(std::max(bel_width + 1, bel_height + 1), ripup_radius * 2);
            }

            if (total_iters_noreset > std::max(5000, 8 * int(ctx->cells.size()))) {
                log_error("Unable to find legal placement for all cells, design is probably at utilisation limit.\n");
            }

            auto found_init_radius = cfg.radius_override.find(ci->type);
            if (found_init_radius != cfg.radius_override.end()) {
                radius = found_init_radius->second;
                ripup_radius = radius + 10; // disable ripup when overriding radius to avoid cycles
            }

            while (!placed) {
                // Determine a search radius around the solver location (which increases over time) that is clamped to
                // the region constraint for the cell (if applicable)
                int rx = radius, ry = radius;

                // Pick a random X and Y location within our search radius
                int cx, cy;
                if (ci->udata == -1) {
                    cx = bel_width / 2;
                    cy = bel_height / 2;
                } else {
                    cx = int(mcells.at(ci->udata).solver_pos.x - 0.5f);
                    cy = int(mcells.at(ci->udata).solver_pos.y - 0.5f);
                    cx = place_x_to_bel_x.at(std::max(0, std::min(cx, width - 1)));
                    cy = place_y_to_bel_y.at(std::max(0, std::min(cy, height - 1)));
                }

                int x0 = std::max(cx - rx, 0);
                int y0 = std::max(cy - ry, 0);
                int x1 = cx + rx;
                int y1 = cy + ry;

                if (ci->region != nullptr) {
                    auto &r = constraint_region_bounds_bel[ci->region->name];
                    // Clamp search box to a region
                    x0 = std::max(x0, r.x0);
                    y0 = std::max(y0, r.y0);
                    x1 = std::min(x1, r.x1);
                    y1 = std::min(y1, r.y1);
                    if (x0 > x1)
                        std::swap(x0, x1);
                    if (y0 > y1)
                        std::swap(y0, y1);
                }

                int nx = ctx->rng(x1 - x0 + 1) + x0;
                int ny = ctx->rng(y1 - y0 + 1) + y0;

                iter++;
                iter_at_radius++;
                if (iter >= (10 * (radius + 1))) {
                    // No luck yet, increase radius
                    radius = std::min(std::max(bel_width + 1, bel_height + 1), radius + 1);
                    while (radius < std::max(bel_width + 1, bel_height + 1)) {
                        // Keep increasing the radius until it will actually increase the number of cells we are
                        // checking (e.g. BRAM and DSP will not be in all cols/rows), so we don't waste effort
                        for (int x = std::max(0, cx - radius); x <= std::min(bel_width + 1, cx + radius); x++) {
                            if (x >= int(fb->size()))
                                break;
                            for (int y = std::max(0, cy - radius); y <= std::min(bel_height + 1, cy + radius); y++) {
                                if (y >= int(fb->at(x).size()))
                                    break;
                                if (fb->at(x).at(y).size() > 0)
                                    goto notempty;
                            }
                        }
                        radius = std::min(std::max(bel_width + 1, bel_height + 1), radius + 1);
                    }
                notempty:
                    iter_at_radius = 0;
                    iter = 0;
                }
                // If our randomly chosen cooridnate is out of bounds; or points to a tile with no relevant bels; ignore
                // it
                if (nx < 0 || nx > bel_width + 1)
                    continue;
                if (ny < 0 || ny > bel_height + 1)
                    continue;

                if (nx >= int(fb->size()))
                    continue;
                if (ny >= int(fb->at(nx).size()))
                    continue;
                if (fb->at(nx).at(ny).empty())
                    continue;

                // The number of attempts to find a location to try
                int need_to_explore = 2 * radius;

                // If we have found at least one legal location; and made enough attempts; assume it's good enough and
                // finish
                if (iter_at_radius >= need_to_explore && bestBel != BelId()) {
                    CellInfo *bound = ctx->getBoundBelCell(bestBel);
                    if (bound != nullptr) {
                        ctx->unbindBel(bound->bel);
                        enqueue_legalise(bound);
                    }
                    ctx->bindBel(bestBel, ci, STRENGTH_WEAK);
                    placed = true;
                    Loc loc = get_place_loc(ctx->getBelLocation(bestBel));
                    if (ci->udata != -1) {
                        auto &mc = mcells.at(ci->udata);
                        mc.pos = mc.ref_pos = RealPair(loc, 0.5);
                        mc.is_fixed = true;
                    }
                    break;
                }

                if (ci->cluster == ClusterId()) {
                    // The case where we have no relative constraints
                    for (auto sz : fb->at(nx).at(ny)) {
                        // Look through all bels in this tile; checking region constraint if applicable
                        if (!ci->testRegion(sz))
                            continue;
                        // Prefer available bels; unless we are dealing with a wide radius (e.g. difficult control sets)
                        // or occasionally trigger a tiebreaker
                        if (ctx->checkBelAvail(sz) || (radius > ripup_radius || ctx->rng(20000) < 10)) {
                            CellInfo *bound = ctx->getBoundBelCell(sz);
                            if (bound != nullptr) {
                                // Only rip up cells without constraints
                                if (bound->cluster != ClusterId())
                                    continue;
                                ctx->unbindBel(bound->bel);
                            }
                            // Provisionally bind the bel
                            ctx->bindBel(sz, ci, STRENGTH_WEAK);
                            if (require_validity && !ctx->isBelLocationValid(sz)) {
                                // New location is not legal; unbind the cell (and rebind the cell we ripped up if
                                // applicable)
                                ctx->unbindBel(sz);
                                if (bound != nullptr)
                                    ctx->bindBel(sz, bound, STRENGTH_WEAK);
                            } else if (iter_at_radius < need_to_explore) {
                                // It's legal, but we haven't tried enough locations yet
                                ctx->unbindBel(sz);
                                if (bound != nullptr)
                                    ctx->bindBel(sz, bound, STRENGTH_WEAK);
                                int input_len = 0;
                                // Compute a fast input wirelength metric at this bel; and save if better than our last
                                // try
                                for (auto &port : ci->ports) {
                                    auto &p = port.second;
                                    if (p.type != PORT_IN || p.net == nullptr || p.net->driver.cell == nullptr)
                                        continue;
                                    CellInfo *drv = p.net->driver.cell;
                                    if (drv->udata == -1)
                                        continue;
                                    const auto &drv_data = mcells.at(drv->udata);
                                    auto drv_bel_loc = get_bel_loc(Loc(int(drv_data.pos.x - 0.5f), int(drv_data.pos.y - 0.5f), 0));
                                    input_len += std::abs(drv_bel_loc.x - nx) + std::abs(drv_bel_loc.y - ny);
                                }
                                if (input_len < best_inp_len) {
                                    best_inp_len = input_len;
                                    bestBel = sz;
                                }
                                break;
                            } else {
                                // It's legal, and we've tried enough. Finish.
                                if (bound != nullptr)
                                    enqueue_legalise(bound);
                                Loc loc = get_place_loc(ctx->getBelLocation(sz));
                                if (ci->udata != -1) {
                                    auto &mc = mcells.at(ci->udata);
                                    mc.pos = mc.ref_pos = RealPair(loc, 0.5);
                                    mc.is_fixed = true;
                                }
                                placed = true;
                                break;
                            }
                        }
                    }
                } else {
                    // We do have relative constraints
                    for (auto sz : fb->at(nx).at(ny)) {
                        // List of cells and their destination
                        std::vector<std::pair<CellInfo *, BelId>> targets;
                        // Map of bels we placed things at; and the cell that was there before if applicable
                        dict<BelId, CellInfo *> moves_made;

                        if (!ctx->getClusterPlacement(ci->cluster, sz, targets))
                            continue;

                        for (auto &target : targets) {
                            // Check it satisfies the region constraint if applicable
                            if (!target.first->testRegion(target.second))
                                goto fail;
                            CellInfo *bound = ctx->getBoundBelCell(target.second);
                            // Chains cannot overlap unless in chainRipup mode
                            if (bound != nullptr) {
                                if (bound->belStrength > (cfg.chainRipup ? STRENGTH_STRONG : STRENGTH_WEAK))
                                    goto fail;
                                if (bound->cluster != ClusterId() && (!cfg.chainRipup || radius < chain_ripup_radius))
                                    goto fail;
                            }
                        }
                        // Actually perform the move; keeping track of the moves we make so we can revert them if needed
                        for (auto &target : targets) {
                            CellInfo *bound = ctx->getBoundBelCell(target.second);
                            if (bound != nullptr) {
                                if (bound->cluster != ClusterId()) {
                                    for (auto cell : cluster2cells[bound->cluster]) {
                                        if (cell->bel != BelId()) {
                                            moves_made[cell->bel] = cell;
                                            ctx->unbindBel(cell->bel);
                                        }
                                    }
                                } else {
                                    ctx->unbindBel(target.second);
                                }
                            }
                            ctx->bindBel(target.second, target.first, STRENGTH_STRONG);
                            moves_made[target.second] = bound;
                        }
                        // Check that the move we have made is legal
                        for (auto &move : moves_made) {
                            if (!ctx->isBelLocationValid(move.first))
                                goto fail;
                        }

                        if (false) {
                        fail:
                            // If the move turned out to be illegal; revert all the moves we made
                            for (auto &move : moves_made) {
                                if (ctx->getBoundBelCell(move.first))
                                    ctx->unbindBel(move.first);
                                if (move.second != nullptr)
                                    ctx->bindBel(move.first, move.second, STRENGTH_WEAK);
                            }
                            continue;
                        }
                        for (auto &target : targets) {
                            Loc loc = get_place_loc(ctx->getBelLocation(target.second));
                            if (ci->udata != -1) {
                                auto &mc = mcells.at(target.first->udata);
                                mc.pos = mc.ref_pos = RealPair(loc, 0.5);
                                mc.is_fixed = true;
                            }
                            // log_info("%s %d %d %d\n", target.first->name.c_str(ctx), loc.x, loc.y, loc.z);
                        }
                        for (auto &move : moves_made) {
                            // Where we have ripped up cells; add them to the queue
                            if (move.second != nullptr &&
                                (move.second->cluster == ClusterId() ||
                                 ctx->getClusterRootCell(move.second->cluster) == move.second))
                                enqueue_legalise(move.second);
                        }

                        placed = true;
                        break;
                    }
                }
            }
        }
    }

    // ---- window legaliser ----
    // Every cell goes to the nearest site (in the arch's predicted-delay metric, from its solver position) where the
    // arch says the tile is still valid with it there: macros first, largest first, then the cells that only fit a
    // few site types (e.g. LUT RAM/SRL in SLICEMs), then the others in order of how near their solver position is to
    // the middle of a tile (those on a tile boundary are the cheapest to push to the next tile). Candidate sites are
    // tried strictly in order of cost from the solver position; nothing placed is ripped up. Cells that find no free
    // site within the search radius go to the strict legaliser at the end.
    FastBels all_bels{ctx, false, -1};
    std::vector<std::pair<int, int>> leg_offsets; // (dx, dy) in bel tiles, by increasing cost

    void init_leg_offsets(int radius)
    {
        if (!leg_offsets.empty())
            return;
        std::vector<std::tuple<delay_t, int, int, int>> offs;
        for (int dy = -radius; dy <= radius; dy++)
            for (int dx = -radius; dx <= radius; dx++) {
                delay_t d = cfg.predict_delay(ctx, cfg, Loc(0, 0, 0), IdString(), Loc(dx, dy, 0), IdString());
                offs.emplace_back(d, std::abs(dx) + std::abs(dy), dx, dy);
            }
        std::sort(offs.begin(), offs.end());
        for (auto &o : offs)
            leg_offsets.emplace_back(std::get<2>(o), std::get<3>(o));
    }

    // solver position of a cell in (fractional) bel coordinates
    std::pair<float, float> solver_bel_pos(const CellInfo *ci)
    {
        const auto &p = mcells.at(ci->udata).pos;
        auto interp = [](const std::vector<int> &map, float v) {
            int n = int(map.size());
            float c = std::max(0.f, std::min(float(n) - 1.001f, v - 0.5f));
            int i = int(c);
            float f = c - i;
            return map.at(i) * (1 - f) + map.at(std::min(i + 1, n - 1)) * f + 0.5f;
        };
        return {interp(place_x_to_bel_x, p.x), interp(place_y_to_bel_y, p.y)};
    }

    void mark_placed(CellInfo *ci)
    {
        if (ci->udata == -1)
            return;
        auto &mc = mcells.at(ci->udata);
        mc.pos = mc.ref_pos = RealPair(get_place_loc(ctx->getBelLocation(ci->bel)), 0.5);
        mc.is_fixed = true;
    }

    bool try_place_macro_at(CellInfo *root, BelId root_bel)
    {
        std::vector<std::pair<CellInfo *, BelId>> targets;
        if (!ctx->getClusterPlacement(root->cluster, root_bel, targets))
            return false;
        for (auto &t : targets)
            if (!ctx->checkBelAvail(t.second) || !t.first->testRegion(t.second))
                return false;
        for (auto &t : targets)
            ctx->bindBel(t.second, t.first, STRENGTH_STRONG);
        bool ok = true;
        for (auto &t : targets)
            if (!ctx->isBelLocationValid(t.second)) {
                ok = false;
                break;
            }
        if (!ok) {
            for (auto &t : targets)
                ctx->unbindBel(t.second);
            return false;
        }
        for (auto &t : targets)
            mark_placed(t.first);
        return true;
    }

    bool try_place_single_at(CellInfo *ci, BelId bel)
    {
        if (!ctx->checkBelAvail(bel) || !ci->testRegion(bel))
            return false;
        ctx->bindBel(bel, ci, STRENGTH_WEAK);
        if (!ctx->isBelLocationValid(bel)) {
            ctx->unbindBel(bel);
            return false;
        }
        mark_placed(ci);
        return true;
    }

    // nearest valid free site, trying tiles in order of cost from the solver position
    bool place_nearest(CellInfo *ci, int max_tiles)
    {
        FastBels::FastBelsData *fb;
        all_bels.getBelsForCellType(ci->type, &fb);
        auto sp = solver_bel_pos(ci);
        int cx = int(sp.first), cy = int(sp.second);
        BoundingBox rb{0, 0, bel_width - 1, bel_height - 1};
        if (ci->region != nullptr)
            rb = constraint_region_bounds_bel.at(ci->region->name);
        int tiles_tried = 0;
        for (auto &off : leg_offsets) {
            int x = cx + off.first, y = cy + off.second;
            if (x < rb.x0 || y < rb.y0 || x > rb.x1 || y > rb.y1)
                continue;
            if (x >= int(fb->size()) || y >= int(fb->at(x).size()) || fb->at(x).at(y).empty())
                continue;
            if (++tiles_tried > max_tiles)
                return false;
            for (BelId bel : fb->at(x).at(y)) {
                bool ok = (ci->cluster == ClusterId()) ? try_place_single_at(ci, bel) : try_place_macro_at(ci, bel);
                if (ok)
                    return true;
            }
        }
        return false;
    }

    void legalise_placement_window()
    {
        init_leg_offsets(std::max(bel_width, bel_height) / 3);
        std::vector<CellInfo *> macro_roots, singles;
        while (!to_legalise.empty()) {
            CellInfo *ci = ctx->cells.at(to_legalise.top().second).get();
            to_legalise.pop();
            if (ci->bel != BelId())
                continue;
            if (ci->udata == -1) {
                enqueue_legalise(ci); // not managed by the solver: leave it to the strict legaliser
                continue;
            }
            // macros that span tiles (carry chains) go first; those in one placer cell (a LUT and its flip-flop,
            // LUT pairs, MUXF trees, LUT RAM) are ordered with the single cells
            bool multi = false;
            if (ci->cluster != ClusterId()) {
                multi = !cfg.window_small_macros_with_cells;
                for (auto &kv : macros.at(ccells.at(ci->udata).macro_idx).cells)
                    multi |= (kv.first.dx != 0 || kv.first.dy != 0);
            }
            (multi ? macro_roots : singles).push_back(ci);
        }
        // macros, largest first (stable in solver x so the order is reproducible)
        auto macro_size = [&](CellInfo *ci) { return int(macros.at(ccells.at(ci->udata).macro_idx).cells.size()); };
        std::stable_sort(macro_roots.begin(), macro_roots.end(),
                         [&](CellInfo *a, CellInfo *b) { return macro_size(a) > macro_size(b); });
        // singles: the ones with few candidate bels first, then by distance of the solver position from the middle
        // of its tile
        dict<IdString, int> type_bels;
        auto restricted = [&](CellInfo *ci) { return cfg.is_restricted_cell && cfg.is_restricted_cell(ctx, ci); };
        auto centre_dist = [&](CellInfo *ci) {
            auto &p = mcells.at(ci->udata).pos;
            return std::abs(p.x - std::floor(p.x) - 0.5f) * cfg.hpwl_scale_x +
                   std::abs(p.y - std::floor(p.y) - 0.5f) * cfg.hpwl_scale_y;
        };
        std::vector<std::tuple<int, float, int>> order;
        for (int i = 0; i < int(singles.size()); i++)
            order.emplace_back(restricted(singles.at(i)) ? 0 : 1, centre_dist(singles.at(i)), i);
        std::sort(order.begin(), order.end());

        int macro_ok = 0, single_ok = 0, failed = 0;
        for (CellInfo *ci : macro_roots) {
            if (place_nearest(ci, 4000))
                macro_ok++;
            else {
                failed++;
                enqueue_legalise(ci);
            }
        }
        for (auto &o : order) {
            CellInfo *ci = singles.at(std::get<2>(o));
            if (place_nearest(ci, ci->cluster != ClusterId() ? 1000 : 400))
                single_ok++;
            else {
                failed++;
                enqueue_legalise(ci);
            }
        }
        log_info("window legaliser: %d multi-tile macros and %d cells/small macros placed, %d left to the strict legaliser\n", macro_ok,
                 single_ok, failed);
        if (!to_legalise.empty())
            legalise_placement_strict(true);
    }
    // ---- detailed optimiser ----
    // Global swap in the manner of FastPlace-DP / OpenROAD's DPO: each movable unit (a cell, or a whole cluster such
    // as a LUT with its flip-flop, a MUXF tree or a carry chain) is tried at the sites in and around its optimal
    // region (the median of the bounding boxes of its nets without it) and around the criticality-weighted centre of
    // its critical connections: a move to free bels, or one that displaces the single cells there to the bels at the
    // same offset from where the unit was (a swap, for a single cell). The best improving change of wirelength plus
    // criticality-weighted predicted delay is kept if the arch says every tile touched is still valid. Never
    // illegal; a few passes, re-timing between them.
    struct DpCtx
    {
        FastBels *fb;
        TimingAnalyser *tmg;
        delay_t delay_unit;
        int max_fanout = 400;
        double tweight = 0; // wirelength units per (crit^e * delay unit), set each pass
    };
    typedef std::vector<std::pair<CellInfo *, BelId>> DpMove;

    // the cells moved with a cell: itself, or (from its root) its whole cluster if none of it is fixed
    bool dp_unit(CellInfo *ci, std::vector<CellInfo *> &unit)
    {
        unit.clear();
        if (ci->bel == BelId() || ci->belStrength > STRENGTH_STRONG)
            return false;
        if (ci->cluster == ClusterId()) {
            if (ci->belStrength > STRENGTH_WEAK)
                return false;
            unit.push_back(ci);
            return true;
        }
        CellInfo *root = ctx->getClusterRootCell(ci->cluster);
        if (root != ci)
            return false;
        unit.push_back(root);
        for (auto &cell : cluster_cells.at(root->cluster)) {
            if (cell == root)
                continue;
            if (cell->bel == BelId() || cell->belStrength > STRENGTH_STRONG)
                return false;
            unit.push_back(cell);
        }
        return true;
    }
    dict<ClusterId, std::vector<CellInfo *>> cluster_cells;

    // Cost of a net with some cells at overridden bels: scaled HPWL in bel tiles, plus the weighted delay of the
    // connections touching the overridden cells (only those differ between before and after)
    double dp_net_cost(DpCtx &d, const NetInfo *ni, const DpMove &ov)
    {
        if (ni->driver.cell == nullptr || cfg.glbBufTypes.count(ni->driver.cell->type))
            return 0;
        auto moved = [&](const CellInfo *ci) {
            for (auto &o : ov)
                if (o.first == ci)
                    return true;
            return false;
        };
        auto bel_of = [&](const CellInfo *ci) {
            for (auto &o : ov)
                if (o.first == ci)
                    return o.second;
            return ci->bel;
        };
        BelId db = bel_of(ni->driver.cell);
        if (db == BelId())
            return 0;
        double cost = 0;
        if (int(ni->users.entries()) <= d.max_fanout) {
            Loc dl = ctx->getBelLocation(db);
            int x0 = dl.x, x1 = dl.x, y0 = dl.y, y1 = dl.y;
            for (auto &usr : ni->users) {
                BelId ub = bel_of(usr.cell);
                if (ub == BelId())
                    continue;
                Loc ul = ctx->getBelLocation(ub);
                x0 = std::min(x0, ul.x);
                x1 = std::max(x1, ul.x);
                y0 = std::min(y0, ul.y);
                y1 = std::max(y1, ul.y);
            }
            cost += cfg.hpwl_scale_x * (x1 - x0) + cfg.hpwl_scale_y * (y1 - y0);
        }
        if (d.tweight > 0) {
            bool drv_moved = moved(ni->driver.cell);
            for (auto &usr : ni->users) {
                if (!drv_moved && !moved(usr.cell))
                    continue;
                BelId ub = bel_of(usr.cell);
                if (ub == BelId())
                    continue;
                float crit = d.tmg->get_criticality(CellPortKey(usr));
                if (crit <= 0)
                    continue;
                delay_t dly = ctx->predictDelay(ctx->getBelLocation(db), ni->driver.port, ctx->getBelLocation(ub), usr.port);
                cost += d.tweight * std::pow(crit, cfg.dp_crit_exp) * double(dly) / d.delay_unit;
            }
        }
        return cost;
    }

    double dp_delta(DpCtx &d, const DpMove &mv)
    {
        std::vector<const NetInfo *> nets_touched;
        for (auto &m : mv)
            for (auto &port : m.first->ports) {
                NetInfo *ni = port.second.net;
                if (ni == nullptr)
                    continue;
                if (std::find(nets_touched.begin(), nets_touched.end(), ni) == nets_touched.end())
                    nets_touched.push_back(ni);
            }
        static const DpMove none;
        double delta = 0;
        for (auto ni : nets_touched)
            delta += dp_net_cost(d, ni, mv) - dp_net_cost(d, ni, none);
        return delta;
    }

    // median of the bounding-box bounds of the unit's nets, the unit itself left out
    bool dp_optimal_point(DpCtx &d, const std::vector<CellInfo *> &unit, int &tx, int &ty)
    {
        std::vector<int> xs, ys;
        auto in_unit = [&](const CellInfo *c) { return std::find(unit.begin(), unit.end(), c) != unit.end(); };
        for (CellInfo *ci : unit)
            for (auto &port : ci->ports) {
                NetInfo *ni = port.second.net;
                if (ni == nullptr || ni->driver.cell == nullptr || cfg.glbBufTypes.count(ni->driver.cell->type) ||
                    int(ni->users.entries()) > d.max_fanout)
                    continue;
                int x0 = std::numeric_limits<int>::max(), x1 = std::numeric_limits<int>::min(), y0 = x0, y1 = x1;
                auto add = [&](const CellInfo *other) {
                    if (in_unit(other) || other->bel == BelId())
                        return;
                    Loc l = ctx->getBelLocation(other->bel);
                    x0 = std::min(x0, l.x);
                    x1 = std::max(x1, l.x);
                    y0 = std::min(y0, l.y);
                    y1 = std::max(y1, l.y);
                };
                add(ni->driver.cell);
                for (auto &usr : ni->users)
                    add(usr.cell);
                if (x0 > x1)
                    continue;
                xs.push_back(x0);
                xs.push_back(x1);
                ys.push_back(y0);
                ys.push_back(y1);
            }
        if (xs.empty())
            return false;
        std::nth_element(xs.begin(), xs.begin() + xs.size() / 2, xs.end());
        std::nth_element(ys.begin(), ys.begin() + ys.size() / 2, ys.end());
        tx = xs.at(xs.size() / 2);
        ty = ys.at(ys.size() / 2);
        return true;
    }

    // the bels of a unit with its root at root_bel (no availability check)
    bool dp_targets(const std::vector<CellInfo *> &unit, BelId root_bel, DpMove &mv)
    {
        mv.clear();
        CellInfo *root = unit.front();
        if (!root->testRegion(root_bel))
            return false;
        if (root->cluster == ClusterId()) {
            mv.emplace_back(root, root_bel);
            return true;
        }
        if (!ctx->getClusterPlacement(root->cluster, root_bel, mv))
            return false;
        for (auto &m : mv)
            if (!m.first->testRegion(m.second))
                return false;
        return mv.size() == unit.size();
    }

    // apply a set of (cell, bel) bindings, all old bels unbound first; returns the old bindings
    DpMove dp_apply(const DpMove &mv)
    {
        DpMove old;
        for (auto &m : mv) {
            old.emplace_back(m.first, m.first->bel);
        }
        std::vector<PlaceStrength> strength;
        for (auto &m : mv)
            strength.push_back(m.first->belStrength);
        for (auto &m : mv)
            if (m.first->bel != BelId())
                ctx->unbindBel(m.first->bel);
        for (int i = 0; i < int(mv.size()); i++)
            if (mv.at(i).second != BelId())
                ctx->bindBel(mv.at(i).second, mv.at(i).first, strength.at(i));
        return old;
    }

    bool dp_legal(const DpMove &mv, const DpMove &old)
    {
        for (auto &m : mv)
            if (!ctx->isBelLocationValid(m.second))
                return false;
        for (auto &m : old)
            if (!ctx->isBelLocationValid(m.second))
                return false;
        return true;
    }

    // try to move a unit to a better place, returns true if it moved
    // criticality-weighted centre of the other ends of the unit's critical connections
    bool dp_timing_point(DpCtx &d, const std::vector<CellInfo *> &unit, int &tx, int &ty)
    {
        if (d.tweight <= 0)
            return false;
        auto in_unit = [&](const CellInfo *c) { return std::find(unit.begin(), unit.end(), c) != unit.end(); };
        double wx = 0, wy = 0, w = 0;
        auto add = [&](const CellInfo *other, float crit) {
            if (crit < 0.8f || in_unit(other) || other->bel == BelId())
                return;
            double cw = std::pow(crit, cfg.dp_crit_exp);
            Loc l = ctx->getBelLocation(other->bel);
            wx += cw * l.x;
            wy += cw * l.y;
            w += cw;
        };
        for (CellInfo *ci : unit)
            for (auto &port : ci->ports) {
                NetInfo *ni = port.second.net;
                if (ni == nullptr || ni->driver.cell == nullptr || cfg.glbBufTypes.count(ni->driver.cell->type))
                    continue;
                if (port.second.type == PORT_IN) {
                    add(ni->driver.cell, d.tmg->get_criticality(CellPortKey(ci->name, port.first)));
                } else if (port.second.type == PORT_OUT && int(ni->users.entries()) <= d.max_fanout) {
                    for (auto &usr : ni->users)
                        add(usr.cell, d.tmg->get_criticality(CellPortKey(usr)));
                }
            }
        if (w <= 0)
            return false;
        tx = int(std::lround(wx / w));
        ty = int(std::lround(wy / w));
        return true;
    }

    // try to move a unit to a better place, returns true if it moved
    bool dp_improve(DpCtx &d, const std::vector<CellInfo *> &unit)
    {
        // candidate windows: around the wirelength-optimal point, and the timing one; both moved so that the unit's
        // centre (not its root) lands there
        std::vector<std::pair<int, int>> centres;
        int tx, ty;
        if (dp_optimal_point(d, unit, tx, ty))
            centres.emplace_back(tx, ty);
        if (dp_timing_point(d, unit, tx, ty))
            centres.emplace_back(tx, ty);
        static const char *dbg_name = getenv("NPNR_DP_DEBUG");
        const bool dbg = dbg_name != nullptr && std::any_of(unit.begin(), unit.end(), [&](CellInfo *c) {
                             return c->name.str(ctx) == dbg_name;
                         });
        if (dbg) {
            log_info("dp debug: unit of %d cells rooted at %s (%s), centres:", int(unit.size()),
                     unit.front()->name.c_str(ctx), ctx->nameOfBel(unit.front()->bel));
            for (auto &c : centres)
                log(" (%d,%d)", c.first, c.second);
            log("\n");
        }
        if (centres.empty())
            return false;
        CellInfo *root = unit.front();
        Loc cur = ctx->getBelLocation(root->bel);
        if (unit.size() > 1) {
            double sx = 0, sy = 0;
            for (auto ci : unit) {
                Loc l = ctx->getBelLocation(ci->bel);
                sx += l.x;
                sy += l.y;
            }
            int ox = int(std::lround(sx / unit.size())) - cur.x, oy = int(std::lround(sy / unit.size())) - cur.y;
            for (auto &c : centres) {
                c.first -= ox;
                c.second -= oy;
            }
        }
        FastBels::FastBelsData *fb;
        d.fb->getBelsForCellType(root->type, &fb);
        struct Cand
        {
            double delta;
            int x, y;
        };
        std::vector<Cand> cands;
        const int r = cfg.dp_radius;
        DpMove mv;
        std::vector<std::pair<int, int>> seen;
        for (auto &centre : centres)
            for (int y = centre.second - r; y <= centre.second + r; y++)
                for (int x = centre.first - r; x <= centre.first + r; x++) {
                    if (x < 0 || y < 0 || x >= int(fb->size()) || y >= int(fb->at(x).size()) ||
                        fb->at(x).at(y).empty())
                        continue;
                    if (x == cur.x && y == cur.y)
                        continue;
                    if (centres.size() > 1) {
                        if (std::find(seen.begin(), seen.end(), std::make_pair(x, y)) != seen.end())
                            continue;
                        seen.emplace_back(x, y);
                    }
                    // the unit's own change, with the first fitting root bel of the tile standing for the tile
                    bool found = false;
                    for (BelId bel : fb->at(x).at(y))
                        if (dp_targets(unit, bel, mv)) {
                            found = true;
                            break;
                        }
                    if (!found)
                        continue;
                    double delta = dp_delta(d, mv);
                    if (delta < -1e-3)
                        cands.push_back(Cand{delta, x, y});
                }
        std::sort(cands.begin(), cands.end(), [](const Cand &a, const Cand &b) { return a.delta < b.delta; });
        if (dbg) {
            log_info("dp debug: %d improving tiles", int(cands.size()));
            for (int i = 0; i < std::min<int>(6, cands.size()); i++)
                log(" (%d,%d %.1f)", cands.at(i).x, cands.at(i).y, cands.at(i).delta);
            log("\n");
        }
        if (cands.size() > 4)
            cands.resize(4);
        BelId old_root = root->bel;
        for (auto &c : cands) {
            double best = -1e-3;
            DpMove best_mv;
            for (BelId bel : fb->at(c.x).at(c.y)) {
                if (!dp_targets(unit, bel, mv))
                    continue;
                // every target bel free, or held by a movable single cell, which goes to the bel at the same
                // offset from the unit's old root (as placer1 does with the cells a chain displaces)
                DpMove displaced;
                bool ok = true;
                Loc new_root = ctx->getBelLocation(bel), old_root_loc = ctx->getBelLocation(old_root);
                for (auto &m : mv) {
                    CellInfo *b = ctx->getBoundBelCell(m.second);
                    if (b == nullptr || std::find(unit.begin(), unit.end(), b) != unit.end())
                        continue;
                    if (b->cluster != ClusterId() || b->belStrength > STRENGTH_WEAK) {
                        ok = false;
                        break;
                    }
                    Loc tl = ctx->getBelLocation(m.second);
                    BelId dest = ctx->getBelByLocation(Loc(old_root_loc.x + tl.x - new_root.x,
                                                           old_root_loc.y + tl.y - new_root.y, tl.z));
                    if (dest == BelId() || !ctx->isValidBelForCellType(b->type, dest) || !b->testRegion(dest)) {
                        ok = false;
                        break;
                    }
                    // the destination must be left by the unit, or free
                    CellInfo *at_dest = ctx->getBoundBelCell(dest);
                    bool dest_freed = at_dest == nullptr;
                    if (!dest_freed && std::find(unit.begin(), unit.end(), at_dest) != unit.end()) {
                        dest_freed = true;
                        for (auto &m2 : mv)
                            if (m2.second == dest)
                                dest_freed = false; // taken again by the unit itself
                    }
                    for (auto &dsp : displaced)
                        if (dsp.second == dest)
                            dest_freed = false;
                    if (!dest_freed) {
                        ok = false;
                        break;
                    }
                    displaced.emplace_back(b, dest);
                }
                if (!ok)
                    continue;
                DpMove full = mv;
                for (auto &dsp : displaced)
                    full.push_back(dsp);
                double delta = dp_delta(d, full);
                if (delta >= best)
                    continue;
                DpMove old = dp_apply(full);
                // the bels the unit left (for the validity check of the old tile)
                DpMove left;
                for (auto &o : old)
                    left.emplace_back(o.first, o.second);
                bool legal = dp_legal(full, left);
                dp_apply(old);
                if (legal) {
                    best = delta;
                    best_mv = full;
                }
            }
            if (!best_mv.empty()) {
                dp_apply(best_mv);
                return true;
            }
        }
        return false;
    }

    void detail_place()
    {
        FastBels fb(ctx, false, -1);
        TimingAnalyser dtmg(ctx);
        dtmg.setup_only = true;
        dtmg.setup();
        DpCtx d;
        d.fb = &fb;
        d.tmg = &dtmg;
        d.delay_unit = std::max<delay_t>(
                1, cfg.predict_delay(ctx, cfg, Loc(0, 0, 0), IdString(), Loc(1, 0, 0), IdString()) -
                           cfg.predict_delay(ctx, cfg, Loc(0, 0, 0), IdString(), Loc(0, 0, 0), IdString()));
        cluster_cells.clear();
        for (auto &cell : ctx->cells)
            if (cell.second->cluster != ClusterId())
                cluster_cells[cell.second->cluster].push_back(cell.second.get());
        std::vector<CellInfo *> movable, unit;
        int clusters = 0;
        for (auto &cell : ctx->cells)
            if (dp_unit(cell.second.get(), unit)) {
                movable.push_back(cell.second.get());
                clusters += (unit.size() > 1);
            }
        log_info("  dp: %d movable units, %d of them clusters\n", int(movable.size()), clusters);
        if (const char *dn = getenv("NPNR_DP_DEBUG")) {
            CellInfo *ci = ctx->cells.count(ctx->id(dn)) ? ctx->cells.at(ctx->id(dn)).get() : nullptr;
            if (ci != nullptr) {
                CellInfo *root = ci->cluster != ClusterId() ? ctx->getClusterRootCell(ci->cluster) : ci;
                bool ok = dp_unit(root, unit);
                log_info("dp debug: %s at %s strength %d, root %s, movable unit %d (%d cells)\n", dn,
                         ctx->nameOfBel(ci->bel), int(ci->belStrength), root->name.c_str(ctx), ok, int(unit.size()));
                for (auto c : cluster_cells[root->cluster])
                    if (c->bel == BelId() || c->belStrength > STRENGTH_STRONG)
                        log_info("   blocking: %s strength %d\n", c->name.c_str(ctx), int(c->belStrength));
            }
        }
        double last_wl = bel_hpwl();
        for (int pass = 0; pass < cfg.dp_passes; pass++) {
            dtmg.run(true);
            // as in placer1: timing and wirelength weighted by their totals, dp_timing_weight = 1 being lambda 0.5
            {
                double twl = 0, tt = 0;
                static const DpMove none;
                DpCtx d0 = d;
                d0.tweight = 0;
                for (auto &net : ctx->nets) {
                    NetInfo *ni = net.second.get();
                    twl += dp_net_cost(d0, ni, none);
                    if (ni->driver.cell == nullptr || ni->driver.cell->bel == BelId() ||
                        cfg.glbBufTypes.count(ni->driver.cell->type))
                        continue;
                    for (auto &usr : ni->users) {
                        if (usr.cell->bel == BelId())
                            continue;
                        float crit = dtmg.get_criticality(CellPortKey(usr));
                        tt += std::pow(crit, cfg.dp_crit_exp) *
                              double(ctx->predictDelay(ctx->getBelLocation(ni->driver.cell->bel), ni->driver.port,
                                                       ctx->getBelLocation(usr.cell->bel), usr.port)) /
                              d.delay_unit;
                    }
                }
                d.tweight = cfg.dp_timing_weight * twl / std::max(1e-9, tt);
            }
            ctx->shuffle(movable);
            int moved = 0;
            for (CellInfo *ci : movable)
                if (dp_unit(ci, unit) && dp_improve(d, unit))
                    moved++;
            double wl = bel_hpwl();
            log_info("  dp pass %d: %d of %d units moved, placer HPWL %.0f\n", pass + 1, moved, int(movable.size()),
                     wl);
            if (wl > last_wl * 0.998 && moved < int(movable.size()) / 200)
                break;
            last_wl = wl;
        }
    }

  public:
    StaticPlacer(Context *ctx, PlacerStaticCfg cfg)
            : ctx(ctx), cfg(cfg), fast_bels(ctx, true, 8), tmg(ctx), pool(ctx->setting<int>("threads", 8))
    {
        groups.resize(cfg.cell_groups.size());
        tmg.setup_only = true;
        tmg.setup();
        dump_density = ctx->setting<bool>("static/dump_density", false);
    };
    void place()
    {
        log_info("Running Static placer...\n");

        auto startt = std::chrono::high_resolution_clock::now();

        init_grid();
        init_bels();
        prepare_cells();
        init_cells();
        init_nets();
        prepare_density_bins();
        insert_dark();
        insert_spacer();

        if (ccells.empty()) {
            log_info("No cells available for static to place\n");
        } else {
            auto gp_start = std::chrono::high_resolution_clock::now();
            initialise();
            bool legalised_ip = false;
            float best_overlap = 1.0;
            int best_overlap_iter = 0;
            while (true) {
                step(ctx->verbose || ((iter % 10) == 0));
                for (auto &p : dens_penalty)
                    if (p < 50.0)
                        p *= 1.025;
                    else
                        p += 1.0;
                // wl_coeff.at(Axis::X) = std::max(0.005, 0.995 * wl_coeff.at(Axis::X));
                // wl_coeff.at(Axis::Y) = std::max(0.005, 0.995 * wl_coeff.at(Axis::Y));

                // update_penalties();
                if (!legalised_ip) {
                    float ip_overlap = 0;
                    for (int i = cfg.logic_groups; i < int(groups.size()); i++)
                        ip_overlap = std::max(ip_overlap, groups.at(i).overlap);
                    if (ip_overlap < 0.15) {
                        legalise_step(true);
                        legalised_ip = true;
                        for (int i = cfg.logic_groups; i < int(groups.size()); i++)
                            groups.at(i).enabled = false;
                    }
                } else {
                    float logic_overlap = 0;
                    for (int i = 0; i < cfg.logic_groups; i++)
                        logic_overlap = std::max(logic_overlap, groups.at(i).overlap);
                    if (logic_overlap < best_overlap) {
                        best_overlap = logic_overlap;
                        best_overlap_iter = iter;
                    }
                    if (logic_overlap < cfg.stop_overlap ||
                        (logic_overlap < cfg.stall_overlap && iter > (best_overlap_iter + cfg.stall_iters))) {
                        auto gp_end = std::chrono::high_resolution_clock::now();
                        log_info("global placement: %d iterations, logic overlap %.1f%%, %.2fs\n", iter,
                                 logic_overlap * 100, std::chrono::duration<double>(gp_end - gp_start).count());
                        log_stage("global placement", false);
                        legalise_step(false);
                        log_stage("legalised", true);
                        break;
                    }
                }
                ++iter;
            }
        }
        auto run_sa = [&]() {
#if !defined(NPNR_DISABLE_THREADS)
            if (cfg.parallelRefine) {
                auto refine_config = ParallelRefineCfg(ctx);
                refine_config.hpwl_scale_x = cfg.hpwl_scale_x;
                refine_config.hpwl_scale_y = cfg.hpwl_scale_y;
                parallel_refine(ctx, refine_config);
                return;
            }
#endif
            auto placer1_cfg = Placer1Cfg(ctx);
            placer1_cfg.hpwl_scale_x = cfg.hpwl_scale_x;
            placer1_cfg.hpwl_scale_y = cfg.hpwl_scale_y;
            placer1_refine(ctx, placer1_cfg);
        };
        auto timed = [&](const char *what, std::function<void()> f) {
            auto t0 = std::chrono::high_resolution_clock::now();
            f();
            auto t1 = std::chrono::high_resolution_clock::now();
            log_info("%s: %.2fs\n", what, std::chrono::duration<double>(t1 - t0).count());
            if (!ccells.empty())
                log_stage(what, true);
        };
        if (bool_or_default(ctx->settings, ctx->id("placer/noRefine"))) {
            timing_analysis(ctx, true, true, false, false, false, "Estimated post-place ");
        } else if (cfg.refine == "sa") {
            timed("refine sa", run_sa);
        } else if (cfg.refine == "dp") {
            timed("refine dp", [&]() { detail_place(); });
        } else if (cfg.refine == "dp+sa") {
            timed("refine dp", [&]() { detail_place(); });
            timed("refine sa", run_sa);
        } else if (cfg.refine == "sa+dp") {
            timed("refine sa", run_sa);
            timed("refine dp", [&]() { detail_place(); });
        } else if (cfg.refine != "none") {
            log_error("unknown static placer refinement '%s'\n", cfg.refine.c_str());
        }
    }
};
}; // namespace

bool placer_static(Context *ctx, PlacerStaticCfg cfg)
{
    StaticPlacer(ctx, cfg).place();
    return true;
}

PlacerStaticCfg::PlacerStaticCfg(Context *ctx)
{
    timing_driven = ctx->setting<bool>("timing_driven");

    parallelRefine = ctx->setting<bool>("placerHeap/parallelRefine", false);

    hpwl_scale_x = 1;
    hpwl_scale_y = 1;
}

NEXTPNR_NAMESPACE_END

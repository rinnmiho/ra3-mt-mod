#include "core/pathfind/parallel_astar.hpp"
#include "core/base/capacity_ledger.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <windows.h>

namespace corona::pathfind {

namespace {
constexpr uint32_t kCostStraight = 10;
constexpr uint32_t kCostDiag = 14;

inline uint32_t octile_heuristic(int x0, int y0, int x1, int y1) noexcept {
    const uint32_t dx = static_cast<uint32_t>(x0 > x1 ? x0 - x1 : x1 - x0);
    const uint32_t dy = static_cast<uint32_t>(y0 > y1 ? y0 - y1 : y1 - y0);
    const uint32_t mn = dx < dy ? dx : dy;
    const uint32_t mx = dx > dy ? dx : dy;
    return kCostStraight * (mx - mn) + kCostDiag * mn;
}

inline uint64_t request_key(const PathRequest& r) noexcept {
    return (static_cast<uint64_t>(r.start_x) << 48) |
           (static_cast<uint64_t>(r.start_y) << 32) |
           (static_cast<uint64_t>(r.goal_x) << 16) |
           (static_cast<uint64_t>(r.goal_y)) ^
           (static_cast<uint64_t>(r.required_pass_mask) << 56);
}
} // namespace

bool ParallelPathfinder::init(uint32_t max_grid_cells, uint32_t active_worker_slots) noexcept {
    max_cells_ = max_grid_cells > 0 ? max_grid_cells : (256 * 256);
    const uint32_t slots = std::min(active_worker_slots > 0 ? active_worker_slots : 9u, base::kMaxWorkers + 1);
    active_slots_ = slots;
    const size_t bytes_per_worker =
        sizeof(uint32_t) * max_cells_ * 3 +
        sizeof(uint8_t) * max_cells_ +
        sizeof(uint32_t) * kMaxNodeExpansions * 2 +
        4096;

    for (uint32_t w = 0; w < slots; ++w) {
        auto& ws = scratches_[w];
        if (!ws.arena.init(bytes_per_worker)) {
            return false;
        }
        ws.g_score = ws.arena.alloc_array<uint32_t>(max_cells_);
        ws.parent = ws.arena.alloc_array<uint32_t>(max_cells_);
        ws.visit_gen = ws.arena.alloc_array<uint32_t>(max_cells_);
        ws.closed = ws.arena.alloc_array<uint8_t>(max_cells_);
        ws.heap_nodes = ws.arena.alloc_array<uint32_t>(kMaxNodeExpansions);
        ws.heap_f = ws.arena.alloc_array<uint32_t>(kMaxNodeExpansions);
        std::memset(ws.visit_gen, 0, sizeof(uint32_t) * max_cells_);
        ws.generation = 1;
    }
    return true;
}

void ParallelPathfinder::solve_single(const NavGrid& grid, const PathRequest& req,
                                      WorkerScratch& ws, PathResult& out) noexcept {
    out.unit_id = req.unit_id;
    out.waypoints.clear();
    out.total_cost = 0;
    out.nodes_expanded = 0;

    const uint32_t w = grid.width;
    const uint32_t h = grid.height;
    const uint32_t total_cells = w * h;
    if (total_cells == 0 || total_cells > max_cells_ ||
        !grid.is_passable(req.start_x, req.start_y, req.required_pass_mask) ||
        !grid.is_passable(req.goal_x, req.goal_y, req.required_pass_mask)) {
        out.status = PathStatus::Unreachable;
        return;
    }

    const uint32_t start_idx = static_cast<uint32_t>(req.start_y) * w + req.start_x;
    const uint32_t goal_idx = static_cast<uint32_t>(req.goal_y) * w + req.goal_x;
    if (start_idx == goal_idx) {
        out.status = PathStatus::Found;
        out.waypoints.push_back({req.goal_x, req.goal_y});
        return;
    }

    // O(1) generation increment avoids memset of full grid!
    const uint32_t gen = ++ws.generation;
    if (gen == 0) {
        std::memset(ws.visit_gen, 0, sizeof(uint32_t) * total_cells);
        ws.generation = 1;
    }
    const uint32_t g_id = ws.generation;

    uint32_t heap_size = 0;
    auto heap_push = [&](uint32_t node, uint32_t f_val) {
        if (heap_size >= kMaxNodeExpansions) return;
        uint32_t i = heap_size++;
        while (i > 0) {
            const uint32_t p = (i - 1) >> 1;
            if (ws.heap_f[p] <= f_val) break;
            ws.heap_nodes[i] = ws.heap_nodes[p];
            ws.heap_f[i] = ws.heap_f[p];
            i = p;
        }
        ws.heap_nodes[i] = node;
        ws.heap_f[i] = f_val;
    };

    auto heap_pop = [&]() -> uint32_t {
        const uint32_t top = ws.heap_nodes[0];
        --heap_size;
        if (heap_size > 0) {
            const uint32_t last_n = ws.heap_nodes[heap_size];
            const uint32_t last_f = ws.heap_f[heap_size];
            uint32_t i = 0;
            for (;;) {
                uint32_t l = (i << 1) + 1;
                if (l >= heap_size) break;
                uint32_t r = l + 1;
                uint32_t best = (r < heap_size && ws.heap_f[r] < ws.heap_f[l]) ? r : l;
                if (last_f <= ws.heap_f[best]) break;
                ws.heap_nodes[i] = ws.heap_nodes[best];
                ws.heap_f[i] = ws.heap_f[best];
                i = best;
            }
            ws.heap_nodes[i] = last_n;
            ws.heap_f[i] = last_f;
        }
        return top;
    };

    ws.visit_gen[start_idx] = g_id;
    ws.g_score[start_idx] = 0;
    ws.parent[start_idx] = start_idx;
    ws.closed[start_idx] = 0;
    heap_push(start_idx, octile_heuristic(req.start_x, req.start_y, req.goal_x, req.goal_y));

    static constexpr int kDx[8] = {1, -1, 0, 0, 1, 1, -1, -1};
    static constexpr int kDy[8] = {0, 0, 1, -1, 1, -1, 1, -1};
    static constexpr uint32_t kStep[8] = {
        kCostStraight, kCostStraight, kCostStraight, kCostStraight,
        kCostDiag, kCostDiag, kCostDiag, kCostDiag
    };

    uint32_t expanded = 0;
    bool found = false;

    while (heap_size > 0) {
        const uint32_t cur = heap_pop();
        if (ws.closed[cur]) continue;
        ws.closed[cur] = 1;
        ++expanded;

        if (cur == goal_idx) {
            found = true;
            break;
        }
        if (expanded >= kMaxNodeExpansions) {
            base::CapacityLedger::instance().record_fallback(base::FallbackEvent::PathfindNodeCap);
            out.status = PathStatus::NodeCapReached;
            out.nodes_expanded = expanded;
            return;
        }

        const int cx = static_cast<int>(cur % w);
        const int cy = static_cast<int>(cur / w);
        const uint32_t cur_g = ws.g_score[cur];

        for (int dir = 0; dir < 8; ++dir) {
            const int nx = cx + kDx[dir];
            const int ny = cy + kDy[dir];
            if (nx < 0 || ny < 0 || nx >= static_cast<int>(w) || ny >= static_cast<int>(h)) continue;
            if (!grid.is_passable(static_cast<uint32_t>(nx), static_cast<uint32_t>(ny), req.required_pass_mask)) {
                continue;
            }
            // Prevent diagonal corner cutting through blocked orthogonal neighbors
            if (dir >= 4) {
                if (!grid.is_passable(static_cast<uint32_t>(cx + kDx[dir]), static_cast<uint32_t>(cy), req.required_pass_mask) ||
                    !grid.is_passable(static_cast<uint32_t>(cx), static_cast<uint32_t>(cy + kDy[dir]), req.required_pass_mask)) {
                    continue;
                }
            }
            const uint32_t nidx = static_cast<uint32_t>(ny) * w + static_cast<uint32_t>(nx);
            const uint32_t ng = cur_g + kStep[dir];
            if (ws.visit_gen[nidx] != g_id) {
                ws.visit_gen[nidx] = g_id;
                ws.closed[nidx] = 0;
                ws.g_score[nidx] = ng;
                ws.parent[nidx] = cur;
                heap_push(nidx, ng + octile_heuristic(nx, ny, req.goal_x, req.goal_y));
            } else if (!ws.closed[nidx] && ng < ws.g_score[nidx]) {
                ws.g_score[nidx] = ng;
                ws.parent[nidx] = cur;
                heap_push(nidx, ng + octile_heuristic(nx, ny, req.goal_x, req.goal_y));
            }
        }
    }

    base::CapacityLedger::instance().observe_usage(3, expanded, kMaxNodeExpansions);
    out.nodes_expanded = expanded;

    if (!found) {
        out.status = PathStatus::Unreachable;
        return;
    }

    out.status = PathStatus::Found;
    out.total_cost = ws.g_score[goal_idx];
    uint32_t trace = goal_idx;
    while (trace != start_idx) {
        out.waypoints.push_back({static_cast<uint16_t>(trace % w), static_cast<uint16_t>(trace / w)});
        trace = ws.parent[trace];
    }
    out.waypoints.push_back({req.start_x, req.start_y});
    std::reverse(out.waypoints.begin(), out.waypoints.end());
}

void ParallelPathfinder::solve_batch(const NavGrid& grid,
                                     const PathRequest* requests,
                                     uint32_t request_count,
                                     uint32_t time_budget_ms,
                                     job::JobSystem& jobs,
                                     PathResult* out_results) noexcept {
    if (!requests || !out_results || request_count == 0) return;

    // Step 1: Deduplicate identical (start, goal, mask) formation queries
    std::vector<uint32_t> unique_indices;
    unique_indices.reserve(request_count);
    std::vector<int32_t> dup_of(request_count, -1);
    std::unordered_map<uint64_t, uint32_t> seen;
    seen.reserve(request_count);

    for (uint32_t i = 0; i < request_count; ++i) {
        const uint64_t k = request_key(requests[i]);
        auto it = seen.find(k);
        if (it == seen.end()) {
            const uint32_t uidx = static_cast<uint32_t>(unique_indices.size());
            seen.emplace(k, uidx);
            unique_indices.push_back(i);
        } else {
            dup_of[i] = static_cast<int32_t>(unique_indices[it->second]);
        }
    }

    LARGE_INTEGER freq{}, t0{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    const int64_t deadline = (time_budget_ms > 0)
        ? (t0.QuadPart + (freq.QuadPart * static_cast<int64_t>(time_budget_ms)) / 1000)
        : 0;

    struct Ctx {
        ParallelPathfinder* self;
        const NavGrid* grid;
        const PathRequest* reqs;
        const uint32_t* uniq;
        PathResult* out;
        int64_t deadline;
    } ctx{this, &grid, requests, unique_indices.data(), out_results, deadline};

    jobs.parallel_for(static_cast<uint32_t>(unique_indices.size()), 1,
        [](uint32_t widx, uint32_t begin, uint32_t end, base::PersistentArena&, void* raw_ctx) {
            auto* c = static_cast<Ctx*>(raw_ctx);
            const uint32_t slot = widx <= base::kMaxWorkers ? widx : base::kMaxWorkers;
            auto& ws = c->self->scratches_[slot];
            if (!ws.arena.is_initialized()) {
                c->self->lazy_init_lock_.lock();
                if (!ws.arena.is_initialized()) {
                    const size_t bytes = sizeof(uint32_t) * c->self->max_cells_ * 3 +
                                         sizeof(uint8_t) * c->self->max_cells_ +
                                         sizeof(uint32_t) * kMaxNodeExpansions * 2 + 4096;
                    if (ws.arena.init(bytes)) {
                        ws.g_score = ws.arena.alloc_array<uint32_t>(c->self->max_cells_);
                        ws.parent = ws.arena.alloc_array<uint32_t>(c->self->max_cells_);
                        ws.visit_gen = ws.arena.alloc_array<uint32_t>(c->self->max_cells_);
                        ws.closed = ws.arena.alloc_array<uint8_t>(c->self->max_cells_);
                        ws.heap_nodes = ws.arena.alloc_array<uint32_t>(kMaxNodeExpansions);
                        ws.heap_f = ws.arena.alloc_array<uint32_t>(kMaxNodeExpansions);
                        std::memset(ws.visit_gen, 0, sizeof(uint32_t) * c->self->max_cells_);
                        ws.generation = 1;
                    }
                }
                c->self->lazy_init_lock_.unlock();
            }
            if (!ws.arena.is_initialized()) return;
            for (uint32_t u = begin; u < end; ++u) {
                const uint32_t idx = c->uniq[u];
                if (c->deadline > 0) {
                    LARGE_INTEGER now{};
                    QueryPerformanceCounter(&now);
                    if (now.QuadPart >= c->deadline) {
                        c->out[idx].unit_id = c->reqs[idx].unit_id;
                        c->out[idx].status = PathStatus::DeferredByBudget;
                        c->out[idx].waypoints.clear();
                        base::CapacityLedger::instance().record_fallback(
                            base::FallbackEvent::PathfindTimeBudgetDefer);
                        continue;
                    }
                }
                c->self->solve_single(*c->grid, c->reqs[idx], ws, c->out[idx]);
            }
        }, &ctx);

    // Step 2: Copy deduplicated formation results to duplicate entries
    for (uint32_t i = 0; i < request_count; ++i) {
        if (dup_of[i] >= 0) {
            out_results[i] = out_results[dup_of[i]];
            out_results[i].unit_id = requests[i].unit_id;
        }
    }
}

} // namespace corona::pathfind

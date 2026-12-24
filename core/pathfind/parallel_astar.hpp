#pragma once

#include "core/base/persistent_arena.hpp"
#include "core/base/sync_primitives.hpp"
#include "core/job/job_system.hpp"
#include <cstdint>
#include <vector>

namespace corona::pathfind {

// Passability bitmask per cell (supports Ground, Naval, Amphibious, Air layers)
enum PassLayer : uint8_t {
    PassGround     = 1 << 0,
    PassWater      = 1 << 1,
    PassCliff      = 1 << 2,
    PassAir        = 1 << 3,
    PassAmphibious = PassGround | PassWater
};

struct NavGrid {
    static constexpr uint32_t kMaxDim = 512;
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> pass_mask; // size = width * height

    void init(uint32_t w, uint32_t h, uint8_t default_mask = PassGround | PassAir) {
        width = w > kMaxDim ? kMaxDim : w;
        height = h > kMaxDim ? kMaxDim : h;
        pass_mask.assign(static_cast<size_t>(width) * height, default_mask);
    }

    bool is_passable(uint32_t x, uint32_t y, uint8_t required_mask) const noexcept {
        if (x >= width || y >= height) return false;
        return (pass_mask[y * width + x] & required_mask) != 0;
    }
};

struct PathRequest {
    uint32_t unit_id = 0;
    uint16_t start_x = 0, start_y = 0;
    uint16_t goal_x = 0, goal_y = 0;
    uint8_t required_pass_mask = PassGround;
};

enum class PathStatus : uint8_t {
    Found = 0,
    Unreachable,
    DeferredByBudget,
    NodeCapReached
};

struct PathPoint {
    uint16_t x;
    uint16_t y;
};

struct PathResult {
    uint32_t unit_id = 0;
    PathStatus status = PathStatus::Unreachable;
    uint32_t total_cost = 0;
    uint32_t nodes_expanded = 0;
    std::vector<PathPoint> waypoints;
};

// ============================================================================
// Parallel Read-Only NavGrid A* Pathfinder
// - Zero global scratch lock: each worker uses its own generation-stamped arena!
// - Group deduplication: identical (start, goal, mask) queries in a batch solve once!
// - Wall-clock budget guardrail: defers excess requests instead of hanging the tick!
// ============================================================================
class ParallelPathfinder {
public:
    static constexpr uint32_t kMaxNodeExpansions = 65536; // 4x typical RA3 map search

    bool init(uint32_t max_grid_cells = 256 * 256, uint32_t active_worker_slots = 9) noexcept;

    void solve_batch(const NavGrid& grid,
                     const PathRequest* requests,
                     uint32_t request_count,
                     uint32_t time_budget_ms,
                     job::JobSystem& jobs,
                     PathResult* out_results) noexcept;

private:
    struct alignas(base::kCacheLineSize) WorkerScratch {
        base::PersistentArena arena;
        uint32_t* g_score = nullptr;
        uint32_t* parent = nullptr;
        uint32_t* visit_gen = nullptr;
        uint8_t* closed = nullptr;
        uint32_t* heap_nodes = nullptr;
        uint32_t* heap_f = nullptr;
        uint32_t generation = 1;
    };

    void solve_single(const NavGrid& grid, const PathRequest& req,
                      WorkerScratch& ws, PathResult& out) noexcept;

    uint32_t max_cells_ = 0;
    uint32_t active_slots_ = 0;
    base::TtasSpinLock lazy_init_lock_;
    WorkerScratch scratches_[base::kMaxWorkers + 1]{};
};

} // namespace corona::pathfind

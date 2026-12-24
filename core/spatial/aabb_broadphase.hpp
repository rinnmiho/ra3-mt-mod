#pragma once

#include "core/base/sync_primitives.hpp"
#include "core/job/job_system.hpp"
#include <cstdint>
#include <vector>

namespace corona::spatial {

// ============================================================================
// High-Capacity Parallel 2D-Grid + Exact 3D AABB Broadphase (AVX2 + CCD0 MT)
//
// Eliminates SAGE CollisionManager's O(N^2)/O(N^3) Z-axis Sweep-and-Prune
// explosion (where co-planar sea/ground units all overlap in Z and allocate
// millions of pair nodes in a fixed 1,171-bucket hash chain).
//
// Properties:
// - Dynamic capacity up to 131,072+ objects (zero 32-bit VA waste when idle)
// - Adaptive 128x128 2D CSR spatial grid over (X, Y) with large-object list
// - Runtime-guarded AVX2 8-wide 3D AABB + 16-bit self/ignore mask filter
// - Deterministic sorted & deduplicated output pairs (id_a < id_b)
// ============================================================================
struct AabbEntry {
    float min_x, max_x;
    float min_y, max_y;
    float min_z, max_z;
    uint32_t id;
    uint16_t mask_self;
    uint16_t mask_ignore;
    void* user_ptr;
};

struct AabbPair {
    uint32_t idx_a;
    uint32_t idx_b;
    uint32_t id_a;
    uint32_t id_b;
};

class ParallelAabbBroadphase {
public:
    static constexpr uint32_t kGridDim = 128;
    static constexpr uint32_t kGridCells = kGridDim * kGridDim;

    ParallelAabbBroadphase() noexcept = default;

    // Resets buffers and reserves SoA arrays for `n` entries (no shrink/thrash).
    void begin_frame(uint32_t reserve_hint) noexcept;

    void push_entry(float min_x, float max_x,
                    float min_y, float max_y,
                    float min_z, float max_z,
                    uint32_t id, uint16_t mask_self, uint16_t mask_ignore,
                    void* user_ptr) noexcept;

    // Runs O(N) CSR grid build + CCD0 parallel AVX2 3D AABB overlap detection.
    // Uses canonical overlap cell deduplication (zero duplicate pairs across multi-cell spans).
    // If max_pairs_per_entry_in_cell > 0, caps dense stacked cells to O(N*K) and logs to CapacityLedger.
    // If sort_output is true, sorts deterministically by (id_a, id_b).
    void detect_pairs(job::JobSystem* jobs,
                      std::vector<AabbPair>& out_pairs,
                      uint32_t max_pairs_per_entry_in_cell = 0,
                      bool sort_output = true) noexcept;

    uint32_t count() const noexcept { return static_cast<uint32_t>(id_.size()); }
    void* user_ptr(uint32_t idx) const noexcept { return user_ptr_[idx]; }

    // Reference O(N^2) detector for differential parity testing
    void detect_pairs_reference(std::vector<AabbPair>& out_pairs) const;

private:
    // Flat SoA arrays for cache-line & AVX2 streaming
    std::vector<float> min_x_;
    std::vector<float> max_x_;
    std::vector<float> min_y_;
    std::vector<float> max_y_;
    std::vector<float> min_z_;
    std::vector<float> max_z_;
    std::vector<uint32_t> id_;
    std::vector<uint16_t> mask_self_;
    std::vector<uint16_t> mask_ignore_;
    std::vector<void*> user_ptr_;

    // 2D CSR spatial grid storage
    uint32_t cell_counts_[kGridCells]{};
    uint32_t cell_offsets_[kGridCells + 1]{};
    uint32_t cell_cursors_[kGridCells]{};
    std::vector<uint32_t> cell_entries_;
    std::vector<uint32_t> large_entries_;
    std::vector<uint16_t> obj_cx0_, obj_cx1_, obj_cy0_, obj_cy1_;

    // Cell-ordered SoA copy for contiguous AVX2 loads inside each cell
    std::vector<float> s_min_x_, s_max_x_, s_min_y_, s_max_y_, s_min_z_, s_max_z_;
    std::vector<uint32_t> s_id_, s_orig_idx_;
    std::vector<uint16_t> s_mask_self_, s_mask_ignore_, s_cx0_, s_cy0_;

    struct alignas(base::kCacheLineSize) WorkerBuf {
        std::vector<AabbPair> pairs;
    };
    WorkerBuf worker_bufs_[base::kMaxWorkers + 1]{};
};

} // namespace corona::spatial

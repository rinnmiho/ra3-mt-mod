#pragma once

#include "core/base/persistent_arena.hpp"
#include "core/base/sync_primitives.hpp"
#include "core/job/job_system.hpp"
#include <cstdint>
#include <vector>

namespace corona::spatial {

// ============================================================================
// Flat SoA Spatial Partition & Parallel Collision Engine
// Replaces SAGE's 1,171-bucket chained CollisionManager (0x009985E0) and
// accelerates PartitionManager range/target-acquisition queries.
// ============================================================================
struct ObjectSnapshotSoA {
    static constexpr uint32_t kMaxObjects = 16384; // 4x S2 capacity ledger

    uint32_t count = 0;
    alignas(64) uint32_t object_id[kMaxObjects]{};
    alignas(64) float pos_x[kMaxObjects]{};
    alignas(64) float pos_y[kMaxObjects]{};
    alignas(64) float radius[kMaxObjects]{};
    alignas(64) uint8_t team[kMaxObjects]{};
    alignas(64) uint32_t kind_mask[kMaxObjects]{};
};

struct CollisionPair {
    uint32_t id_a;
    uint32_t id_b;
    float dist_sq;
};

struct TargetQuery {
    uint32_t shooter_idx;
    float range;
    uint32_t required_kind_mask;
};

struct TargetResult {
    uint32_t shooter_id;
    uint32_t target_id; // 0 if none found
    float dist_sq;
};

class SpatialCollisionEngine {
public:
    static constexpr uint32_t kGridDim = 128;          // 128 x 128 = 16,384 cells
    static constexpr uint32_t kGridCells = kGridDim * kGridDim;
    static constexpr uint32_t kMaxPairsPerWorker = 16384;

    SpatialCollisionEngine() noexcept = default;
    bool init(float world_size = 8192.0f) noexcept;

    // Builds flat CSR (Compressed Sparse Row) spatial grid from SoA snapshot.
    // O(N) counting-sort build — zero hash chains, zero heap allocations!
    void rebuild_grid(const ObjectSnapshotSoA& snap) noexcept;

    // Parallel broad-phase collision detection across all objects.
    // Emits deterministic pairs (id_a < id_b) sorted by (id_a, id_b).
    void detect_collisions_parallel(const ObjectSnapshotSoA& snap,
                                    job::JobSystem& jobs,
                                    std::vector<CollisionPair>& out_pairs) noexcept;

    // Parallel batch nearest-enemy target acquisition (replaces PartitionManager range scans).
    void batch_find_nearest_enemy(const ObjectSnapshotSoA& snap,
                                  const TargetQuery* queries,
                                  uint32_t query_count,
                                  job::JobSystem& jobs,
                                  TargetResult* out_results) noexcept;

    // Reference scalar O(N^2) collision detector for bit-exact differential verification.
    static void detect_collisions_reference(const ObjectSnapshotSoA& snap,
                                            std::vector<CollisionPair>& out_pairs);

    // Reference scalar nearest-enemy query for bit-exact differential verification.
    static void batch_find_nearest_enemy_reference(const ObjectSnapshotSoA& snap,
                                                   const TargetQuery* queries,
                                                   uint32_t query_count,
                                                   TargetResult* out_results);

private:
    uint32_t world_to_cell_coord(float v) const noexcept;

    float world_size_ = 8192.0f;
    float inv_cell_size_ = 128.0f / 8192.0f;
    float cell_size_ = 64.0f;
    float max_radius_ = 0.0f;

    // Persistent CSR spatial grid arrays (zero per-tick malloc)
    base::PersistentArena storage_;
    uint32_t* cell_counts_ = nullptr;    // [kGridCells]
    uint32_t* cell_offsets_ = nullptr;   // [kGridCells + 1]
    uint32_t* cell_cursors_ = nullptr;   // [kGridCells]
    uint32_t* sorted_indices_ = nullptr; // [kMaxObjects]
    uint32_t* obj_cell_xy_ = nullptr;    // packed (cx | (cy << 16)) [kMaxObjects]

    // Per-worker collision output buffers (64B isolated, zero false sharing)
    struct alignas(base::kCacheLineSize) WorkerPairBuf {
        CollisionPair* pairs = nullptr;
        uint32_t count = 0;
    };
    WorkerPairBuf worker_bufs_[base::kMaxWorkers + 1]{};
};

} // namespace corona::spatial

#pragma once

#include "core/base/persistent_arena.hpp"
#include "core/base/sync_primitives.hpp"
#include "core/job/job_system.hpp"
#include <cstdint>
#include <vector>

namespace corona::shroud {

// ============================================================================
// Incremental Dirty-Cell Fog-of-War & Shroud Engine
// Eliminates O(U * R^2 * P) full recomputation when units haven't changed cells.
// - Per-unit dirty tracking (only moved / changed-radius / spawned / died units update)
// - Parallel per-player sharding across CCD0 workers
// - AVX2 / SSE2 256-bit SIMD visibility bitmap merge (`vpmaxub` / `vpor`)
// ============================================================================
struct VisionUnit {
    uint32_t unit_id;
    uint16_t cell_x;
    uint16_t cell_y;
    uint8_t vision_radius;
    uint8_t player_idx; // 0..kMaxPlayers-1
    uint8_t active;     // 0 = dead/removed, 1 = active
};

class IncrementalShroudEngine {
public:
    static constexpr uint32_t kMaxPlayers = 8;
    static constexpr uint32_t kMaxGridDim = 256;

    bool init(uint32_t width, uint32_t height, uint32_t player_count = kMaxPlayers) noexcept;

    // Updates shroud incrementally for all players in parallel.
    // Returns total dirty unit updates executed (0 when stationary!).
    uint32_t update_incremental(const VisionUnit* units,
                                uint32_t unit_count,
                                job::JobSystem& jobs) noexcept;

    // Reference full recompute (for bit-exact differential verification).
    void compute_reference_player(const VisionUnit* units,
                                  uint32_t unit_count,
                                  uint32_t player_idx,
                                  std::vector<uint8_t>& out_visible,
                                  std::vector<uint8_t>& out_explored) const;

    const uint8_t* player_visible(uint32_t p) const noexcept { return visible_[p]; }
    const uint8_t* player_explored(uint32_t p) const noexcept { return explored_[p]; }
    uint32_t cell_count() const noexcept { return width_ * height_; }

private:
    void apply_circle_delta(int16_t* refcount_grid, int cx, int cy, int radius, int16_t delta) const noexcept;
    void sync_visibility_simd(const int16_t* refcount_grid, uint8_t* vis, uint8_t* exp) const noexcept;

    struct PrevState {
        uint16_t cell_x = 0xFFFF;
        uint16_t cell_y = 0xFFFF;
        uint8_t radius = 0;
        uint8_t player_idx = 0xFF;
        uint8_t active = 0;
    };

    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t player_count_ = 0;

    base::PersistentArena storage_;
    int16_t* refcounts_[kMaxPlayers]{}; // per-cell active viewer count
    uint8_t* visible_[kMaxPlayers]{};   // 0 or 1 (current vision)
    uint8_t* explored_[kMaxPlayers]{};  // 0 or 1 (ever revealed)

    static constexpr uint32_t kMaxTrackedUnits = 16384;
    PrevState* prev_states_ = nullptr;
};

} // namespace corona::shroud

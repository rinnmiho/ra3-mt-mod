#pragma once

#include "core/base/persistent_arena.hpp"
#include "core/base/sync_primitives.hpp"
#include <atomic>
#include <cstdint>

namespace corona::render_frame {

struct DrawableRenderState {
    uint32_t drawable_id;
    float pos_x, pos_y, pos_z;
    float yaw;
    uint32_t flags;
};

struct RenderFrameSnapshot {
    uint64_t sim_tick = 0;
    float interp_alpha = 0.0f;
    uint32_t drawable_count = 0;
    DrawableRenderState* drawables = nullptr;
};

// ============================================================================
// Lock-Free Triple-Buffered Render Snapshot Ring
// Decouples CCD0 T_SIM producer from CCD1 T_RENDER consumer with bounded
// backpressure: latest-frame-wins overwrite prevents slow GPU/D3D9 from ever
// stalling 15Hz game logic, while logging explicit RenderSnapshotDropped counts.
// ============================================================================
class RenderSnapshotRing {
public:
    static constexpr uint32_t kMaxDrawables = 32768; // 4x S2 capacity ledger

    bool init(uint32_t max_drawables = kMaxDrawables) noexcept;

    // Producer (T_SIM / T_MAIN): acquires private write buffer, fills it, then publishes.
    RenderFrameSnapshot& begin_write() noexcept;
    void publish_write() noexcept;

    // Consumer (T_RENDER): atomically grabs the latest published snapshot (returns nullptr if none new).
    const RenderFrameSnapshot* acquire_latest() noexcept;

    uint64_t published_count() const noexcept {
        return published_frames_.load(std::memory_order_relaxed);
    }

private:
    uint32_t capacity_ = 0;
    base::PersistentArena storage_;
    RenderFrameSnapshot buffers_[3]{};

    uint32_t write_idx_ = 0;
    uint32_t read_idx_ = 2;

    // Packed exchange slot: bits [0..1] = buffer index (0..2), bit [2] = unread fresh flag
    alignas(base::kCacheLineSize) std::atomic<uint32_t> shared_slot_{(1u)};
    alignas(base::kCacheLineSize) std::atomic<uint64_t> published_frames_{0};
};

// ============================================================================
// D3D9 Render-State / Constant-Buffer Content Hash Deduplicator
// Avoids redundant D3D9 driver state uploads (frequent 90%+ repetition in SAGE).
// ============================================================================
class StateDedupCache {
public:
    static constexpr uint32_t kMaxSlots = 64;

    void reset() noexcept;

    // Returns true if content changed (caller MUST upload); false if identical (safe to skip!).
    bool should_upload(uint32_t slot, const void* data, size_t bytes) noexcept;

    uint64_t hits() const noexcept { return hits_; }
    uint64_t misses() const noexcept { return misses_; }

private:
    static uint64_t fnv1a_64(const void* data, size_t bytes) noexcept;

    uint64_t hashes_[kMaxSlots]{};
    uint32_t sizes_[kMaxSlots]{};
    uint8_t valid_[kMaxSlots]{};
    uint64_t hits_ = 0;
    uint64_t misses_ = 0;
};

} // namespace corona::render_frame

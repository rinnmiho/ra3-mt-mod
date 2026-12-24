#include "core/render_frame/render_snapshot.hpp"
#include "core/base/capacity_ledger.hpp"
#include <cstring>

namespace corona::render_frame {

bool RenderSnapshotRing::init(uint32_t max_drawables) noexcept {
    capacity_ = max_drawables > 0 ? max_drawables : kMaxDrawables;
    const size_t total = sizeof(DrawableRenderState) * capacity_ * 3 + 4096;
    if (!storage_.init(total)) return false;

    for (int i = 0; i < 3; ++i) {
        buffers_[i].sim_tick = 0;
        buffers_[i].interp_alpha = 0.0f;
        buffers_[i].drawable_count = 0;
        buffers_[i].drawables = storage_.alloc_array<DrawableRenderState>(capacity_, 64);
    }
    write_idx_ = 0;
    read_idx_ = 2;
    shared_slot_.store(1u, std::memory_order_seq_cst);
    published_frames_.store(0, std::memory_order_relaxed);
    return true;
}

RenderFrameSnapshot& RenderSnapshotRing::begin_write() noexcept {
    buffers_[write_idx_].drawable_count = 0;
    return buffers_[write_idx_];
}

void RenderSnapshotRing::publish_write() noexcept {
    base::CapacityLedger::instance().observe_usage(8, buffers_[write_idx_].drawable_count, capacity_);
    const uint32_t next_shared = (write_idx_ & 3u) | 4u; // mark unread fresh bit
    const uint32_t prev = shared_slot_.exchange(next_shared, std::memory_order_acq_rel);
    if (prev & 4u) {
        // Consumer hadn't read previous snapshot -> bounded drop (never blocks T_SIM!)
        base::CapacityLedger::instance().record_fallback(base::FallbackEvent::RenderSnapshotDropped);
    }
    write_idx_ = prev & 3u;
    published_frames_.fetch_add(1, std::memory_order_relaxed);
}

const RenderFrameSnapshot* RenderSnapshotRing::acquire_latest() noexcept {
    const uint32_t cur = shared_slot_.load(std::memory_order_acquire);
    if ((cur & 4u) == 0) {
        return nullptr; // no new frame published since last consume
    }
    const uint32_t prev = shared_slot_.exchange(read_idx_ & 3u, std::memory_order_acq_rel);
    read_idx_ = prev & 3u;
    return &buffers_[read_idx_];
}

void StateDedupCache::reset() noexcept {
    std::memset(valid_, 0, sizeof(valid_));
    hits_ = 0;
    misses_ = 0;
}

uint64_t StateDedupCache::fnv1a_64(const void* data, size_t bytes) noexcept {
    const auto* p = static_cast<const uint8_t*>(data);
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < bytes; ++i) {
        h ^= static_cast<uint64_t>(p[i]);
        h *= 1099511628211ull;
    }
    return h;
}

bool StateDedupCache::should_upload(uint32_t slot, const void* data, size_t bytes) noexcept {
    if (slot >= kMaxSlots || !data) return true;
    const uint64_t h = fnv1a_64(data, bytes);
    if (valid_[slot] && sizes_[slot] == bytes && hashes_[slot] == h) {
        ++hits_;
        return false;
    }
    valid_[slot] = 1;
    sizes_[slot] = static_cast<uint32_t>(bytes);
    hashes_[slot] = h;
    ++misses_;
    return true;
}

} // namespace corona::render_frame

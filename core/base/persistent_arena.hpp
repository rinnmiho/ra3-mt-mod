#pragma once

#include "core/base/sync_primitives.hpp"
#include <cstddef>
#include <cstdint>

namespace corona::base {

// ============================================================================
// PersistentArena
// Process-lifetime scratch arena allocated once via VirtualAlloc.
// NEVER calls VirtualFree on match teardown — only resets cursor to 0!
// Eliminates hot-path heap allocations, worker stack overflows, and teardown UAF.
// ============================================================================
class alignas(kCacheLineSize) PersistentArena {
public:
    PersistentArena() = default;
    ~PersistentArena() = default; // Intentionally persistent (zero teardown UAF)

    PersistentArena(const PersistentArena&) = delete;
    PersistentArena& operator=(const PersistentArena&) = delete;

    bool init(size_t reserve_bytes) noexcept;
    void reset() noexcept { offset_ = 0; }

    void* alloc(size_t bytes, size_t alignment = 64) noexcept;

    template <typename T>
    T* alloc_array(size_t count, size_t alignment = alignof(T)) noexcept {
        const size_t align = alignment < 64 ? 64 : alignment;
        return static_cast<T*>(alloc(sizeof(T) * count, align));
    }

    size_t used() const noexcept { return offset_; }
    size_t capacity() const noexcept { return capacity_; }
    size_t high_water() const noexcept { return high_water_; }
    bool is_initialized() const noexcept { return base_ != nullptr; }

private:
    uint8_t* base_ = nullptr;
    size_t capacity_ = 0;
    size_t offset_ = 0;
    size_t high_water_ = 0;
};

// 32-bit VA space diagnostics (safe VAD-skipping VirtualQuery with wall-clock timeout)
struct VaSpaceSnapshot {
    uint64_t total_free_bytes = 0;
    uint64_t largest_free_block = 0;
    uint64_t total_committed_bytes = 0;
    uint64_t total_reserved_bytes = 0;
    uint32_t regions_scanned = 0;
    bool timed_out = false;
};

// Scans process VA space using proper AllocationBase/RegionSize jumping
// with an explicit wall-clock budget (default 50ms) so giant VADs never stall.
VaSpaceSnapshot sample_va_space(uint32_t timeout_ms = 50) noexcept;

} // namespace corona::base

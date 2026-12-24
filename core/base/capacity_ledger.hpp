#pragma once

#include "core/base/sync_primitives.hpp"
#include <atomic>
#include <cstdint>
#include <string>

namespace corona::base {

// ============================================================================
// Capacity Cliff & Zero Silent Fallback Ledger
// Every bounded buffer, fallback path, or timeout registers here.
// Any fallback or capacity breach increments an explicit atomic counter and
// emits a one-time / rate-limited warning to the diagnostics sink.
// ============================================================================
enum class FallbackEvent : uint32_t {
    AllocLargeFallback = 0,
    AllocAlignedFallback,
    AllocSlabExhausted,
    AllocForeignFree,
    SpatialCellOverflow,
    CollisionPairOverflow,
    PathfindNodeCap,
    PathfindTimeBudgetDefer,
    ShroudDirtyOverflow,
    ParticleBudgetClipped,
    RenderSnapshotDropped,
    HookConflictDetected,
    VadSearchTimeout,
    SwarmProxyPoolOverflow,
    Count
};

struct CapacityWatermark {
    const char* name;
    uint32_t capacity;
    alignas(kCacheLineSize) std::atomic<uint32_t> high_water{0};
    alignas(kCacheLineSize) std::atomic<uint64_t> breaches{0};
};

class CapacityLedger {
public:
    static CapacityLedger& instance() noexcept;

    void record_fallback(FallbackEvent ev, uint64_t delta = 1) noexcept;
    uint64_t get_fallback_count(FallbackEvent ev) const noexcept;

    void observe_usage(uint32_t slot, uint32_t used, uint32_t capacity) noexcept;
    void reset_for_tests() noexcept;
    std::string format_report() const;

    static const char* event_name(FallbackEvent ev) noexcept;

private:
    CapacityLedger() noexcept;

    struct alignas(kCacheLineSize) EventSlot {
        std::atomic<uint64_t> count{0};
    };

    EventSlot events_[static_cast<size_t>(FallbackEvent::Count)]{};
    static constexpr uint32_t kMaxWatermarks = 16;
    CapacityWatermark watermarks_[kMaxWatermarks]{};
};

} // namespace corona::base

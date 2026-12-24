#include "core/base/capacity_ledger.hpp"
#include <sstream>

namespace corona::base {

CapacityLedger::CapacityLedger() noexcept {
    static const char* kWatermarkNames[kMaxWatermarks] = {
        "tls_slab_pages", "spatial_objects", "collision_pairs", "astar_open_nodes",
        "shroud_dirty_units", "vfx_particles", "skin_drawables", "deferred_cmds",
        "render_snapshots", "job_queue", "swarm_proxies", "unused_11",
        "unused_12", "unused_13", "unused_14", "unused_15"
    };
    for (uint32_t i = 0; i < kMaxWatermarks; ++i) {
        watermarks_[i].name = kWatermarkNames[i];
        watermarks_[i].capacity = 0;
    }
}

CapacityLedger& CapacityLedger::instance() noexcept {
    // Persistent process-lifetime singleton: never destroyed during teardown (zero UAF)
    static CapacityLedger* g_ledger = new CapacityLedger();
    return *g_ledger;
}

void CapacityLedger::record_fallback(FallbackEvent ev, uint64_t delta) noexcept {
    const auto idx = static_cast<size_t>(ev);
    if (idx < static_cast<size_t>(FallbackEvent::Count)) {
        events_[idx].count.fetch_add(delta, std::memory_order_relaxed);
    }
}

uint64_t CapacityLedger::get_fallback_count(FallbackEvent ev) const noexcept {
    const auto idx = static_cast<size_t>(ev);
    if (idx < static_cast<size_t>(FallbackEvent::Count)) {
        return events_[idx].count.load(std::memory_order_relaxed);
    }
    return 0;
}

void CapacityLedger::observe_usage(uint32_t slot, uint32_t used, uint32_t capacity) noexcept {
    if (slot >= kMaxWatermarks) return;
    auto& w = watermarks_[slot];
    w.capacity = capacity;
    uint32_t prev = w.high_water.load(std::memory_order_relaxed);
    while (used > prev && !w.high_water.compare_exchange_weak(prev, used, std::memory_order_relaxed)) {
    }
    if (used > capacity) {
        w.breaches.fetch_add(1, std::memory_order_relaxed);
    }
}

void CapacityLedger::reset_for_tests() noexcept {
    for (auto& e : events_) {
        e.count.store(0, std::memory_order_relaxed);
    }
    for (auto& w : watermarks_) {
        w.high_water.store(0, std::memory_order_relaxed);
        w.breaches.store(0, std::memory_order_relaxed);
    }
}

const char* CapacityLedger::event_name(FallbackEvent ev) noexcept {
    switch (ev) {
        case FallbackEvent::AllocLargeFallback:      return "alloc_large_fallback";
        case FallbackEvent::AllocAlignedFallback:    return "alloc_aligned_fallback";
        case FallbackEvent::AllocSlabExhausted:      return "alloc_slab_exhausted";
        case FallbackEvent::AllocForeignFree:        return "alloc_foreign_free";
        case FallbackEvent::SpatialCellOverflow:     return "spatial_cell_overflow";
        case FallbackEvent::CollisionPairOverflow:   return "collision_pair_overflow";
        case FallbackEvent::PathfindNodeCap:         return "pathfind_node_cap";
        case FallbackEvent::PathfindTimeBudgetDefer: return "pathfind_time_budget_defer";
        case FallbackEvent::ShroudDirtyOverflow:     return "shroud_dirty_overflow";
        case FallbackEvent::ParticleBudgetClipped:   return "particle_budget_clipped";
        case FallbackEvent::RenderSnapshotDropped:   return "render_snapshot_dropped";
        case FallbackEvent::HookConflictDetected:    return "hook_conflict_detected";
        case FallbackEvent::VadSearchTimeout:        return "vad_search_timeout";
        case FallbackEvent::SwarmProxyPoolOverflow:  return "swarm_proxy_pool_overflow";
        default:                                     return "unknown";
    }
}

std::string CapacityLedger::format_report() const {
    std::ostringstream oss;
    oss << "[CapacityLedger] Fallbacks:\n";
    for (size_t i = 0; i < static_cast<size_t>(FallbackEvent::Count); ++i) {
        uint64_t c = events_[i].count.load(std::memory_order_relaxed);
        if (c > 0) {
            oss << "  " << event_name(static_cast<FallbackEvent>(i)) << " = " << c << "\n";
        }
    }
    oss << "[CapacityLedger] Watermarks:\n";
    for (uint32_t i = 0; i < kMaxWatermarks; ++i) {
        uint32_t hw = watermarks_[i].high_water.load(std::memory_order_relaxed);
        if (hw > 0 || watermarks_[i].capacity > 0) {
            oss << "  " << watermarks_[i].name << ": high=" << hw
                << " / cap=" << watermarks_[i].capacity
                << " breaches=" << watermarks_[i].breaches.load(std::memory_order_relaxed) << "\n";
        }
    }
    return oss.str();
}

} // namespace corona::base

#pragma once

#include "core/base/sync_primitives.hpp"
#include <atomic>
#include <cstdint>
#include <string>

namespace corona::telemetry {

enum class StageId : uint32_t {
    EngineUpdate = 0,
    EnginePhaseDispatch,
    GameLogicPhase1,
    GameLogicPhase2,
    GameLogicPhase3,
    GameLogicPhase4,
    GameLogicPhase5,
    GameLogicPhase6,
    PartitionUpdate,
    CollisionUpdate,
    ShroudUpdate,
    PathfindBatch,
    VfxSkinParallel,
    RenderSubmit,
    AllocSlowPath,
    Count
};

struct StageStats {
    uint64_t calls = 0;
    double total_ms = 0.0;
    double avg_ms = 0.0;
    double p95_ms = 0.0;
    double p99_ms = 0.0;
    double max_ms = 0.0;
};

// ============================================================================
// Low-Overhead Pipeline Profiler
// Zero QPC calls when disabled (single relaxed bool branch).
// Fixed ring buffer per stage (no heap allocation in hot path).
// ============================================================================
class PipelineProfiler {
public:
    static PipelineProfiler& instance() noexcept;

    void set_enabled(bool enabled) noexcept {
        enabled_.store(enabled, std::memory_order_relaxed);
    }

    bool is_enabled() const noexcept {
        return enabled_.load(std::memory_order_relaxed);
    }

    uint64_t now_ticks() const noexcept;
    void record_ticks(StageId stage, uint64_t elapsed_ticks) noexcept;
    StageStats compute_stats(StageId stage) const noexcept;
    void reset() noexcept;
    std::string format_summary() const;

    static const char* stage_name(StageId stage) noexcept;

    class ScopedStage {
    public:
        explicit ScopedStage(StageId stage) noexcept : stage_(stage), active_(PipelineProfiler::instance().is_enabled()) {
            if (active_) {
                start_ = PipelineProfiler::instance().now_ticks();
            }
        }
        ~ScopedStage() noexcept {
            if (active_) {
                uint64_t end = PipelineProfiler::instance().now_ticks();
                PipelineProfiler::instance().record_ticks(stage_, end - start_);
            }
        }
        ScopedStage(const ScopedStage&) = delete;
        ScopedStage& operator=(const ScopedStage&) = delete;
    private:
        StageId stage_;
        bool active_;
        uint64_t start_ = 0;
    };

private:
    PipelineProfiler() noexcept;

    static constexpr uint32_t kRingSize = 512; // power of two

    struct alignas(base::kCacheLineSize) StageRing {
        std::atomic<uint64_t> calls{0};
        std::atomic<uint64_t> total_ticks{0};
        std::atomic<uint64_t> max_ticks{0};
        std::atomic<uint32_t> write_idx{0};
        uint32_t samples[kRingSize]{}; // microseconds * 10 (0.1 us units)
    };

    alignas(base::kCacheLineSize) std::atomic<bool> enabled_{false};
    double ticks_to_ms_ = 0.0;
    double ticks_to_tenth_us_ = 0.0;
    StageRing rings_[static_cast<size_t>(StageId::Count)]{};
};

} // namespace corona::telemetry

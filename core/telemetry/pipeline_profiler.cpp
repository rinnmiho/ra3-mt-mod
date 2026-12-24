#include "core/telemetry/pipeline_profiler.hpp"
#include <algorithm>
#include <array>
#include <iomanip>
#include <sstream>
#include <windows.h>

namespace corona::telemetry {

PipelineProfiler::PipelineProfiler() noexcept {
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    if (freq.QuadPart > 0) {
        ticks_to_ms_ = 1000.0 / static_cast<double>(freq.QuadPart);
        ticks_to_tenth_us_ = 10000000.0 / static_cast<double>(freq.QuadPart);
    }
}

PipelineProfiler& PipelineProfiler::instance() noexcept {
    static PipelineProfiler* g_prof = new PipelineProfiler();
    return *g_prof;
}

uint64_t PipelineProfiler::now_ticks() const noexcept {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return static_cast<uint64_t>(li.QuadPart);
}

void PipelineProfiler::record_ticks(StageId stage, uint64_t elapsed_ticks) noexcept {
    const auto idx = static_cast<size_t>(stage);
    if (idx >= static_cast<size_t>(StageId::Count)) return;
    auto& r = rings_[idx];
    r.calls.fetch_add(1, std::memory_order_relaxed);
    r.total_ticks.fetch_add(elapsed_ticks, std::memory_order_relaxed);

    uint64_t prev_max = r.max_ticks.load(std::memory_order_relaxed);
    while (elapsed_ticks > prev_max &&
           !r.max_ticks.compare_exchange_weak(prev_max, elapsed_ticks, std::memory_order_relaxed)) {
    }

    const uint32_t slot = r.write_idx.fetch_add(1, std::memory_order_relaxed) & (kRingSize - 1);
    const uint64_t tenth_us = static_cast<uint64_t>(static_cast<double>(elapsed_ticks) * ticks_to_tenth_us_);
    r.samples[slot] = tenth_us > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(tenth_us);
}

StageStats PipelineProfiler::compute_stats(StageId stage) const noexcept {
    StageStats out{};
    const auto idx = static_cast<size_t>(stage);
    if (idx >= static_cast<size_t>(StageId::Count)) return out;
    const auto& r = rings_[idx];
    out.calls = r.calls.load(std::memory_order_relaxed);
    if (out.calls == 0) return out;

    const uint64_t tot = r.total_ticks.load(std::memory_order_relaxed);
    const uint64_t mx = r.max_ticks.load(std::memory_order_relaxed);
    out.total_ms = static_cast<double>(tot) * ticks_to_ms_;
    out.avg_ms = out.total_ms / static_cast<double>(out.calls);
    out.max_ms = static_cast<double>(mx) * ticks_to_ms_;

    const uint32_t n = out.calls < kRingSize ? static_cast<uint32_t>(out.calls) : kRingSize;
    std::array<uint32_t, kRingSize> sorted{};
    for (uint32_t i = 0; i < n; ++i) {
        sorted[i] = r.samples[i];
    }
    std::sort(sorted.begin(), sorted.begin() + n);
    const uint32_t p95_i = (n * 95u) / 100u;
    const uint32_t p99_i = (n * 99u) / 100u;
    out.p95_ms = static_cast<double>(sorted[p95_i < n ? p95_i : n - 1]) * 0.0001;
    out.p99_ms = static_cast<double>(sorted[p99_i < n ? p99_i : n - 1]) * 0.0001;
    return out;
}

void PipelineProfiler::reset() noexcept {
    for (auto& r : rings_) {
        r.calls.store(0, std::memory_order_relaxed);
        r.total_ticks.store(0, std::memory_order_relaxed);
        r.max_ticks.store(0, std::memory_order_relaxed);
        r.write_idx.store(0, std::memory_order_relaxed);
        for (uint32_t i = 0; i < kRingSize; ++i) r.samples[i] = 0;
    }
}

const char* PipelineProfiler::stage_name(StageId stage) noexcept {
    switch (stage) {
        case StageId::EngineUpdate:        return "Engine::update";
        case StageId::EnginePhaseDispatch: return "Engine::phaseDispatch";
        case StageId::GameLogicPhase1:     return "GameLogic::phase1";
        case StageId::GameLogicPhase2:     return "GameLogic::phase2";
        case StageId::GameLogicPhase3:     return "GameLogic::phase3";
        case StageId::GameLogicPhase4:     return "GameLogic::phase4";
        case StageId::GameLogicPhase5:     return "GameLogic::phase5";
        case StageId::GameLogicPhase6:     return "GameLogic::phase6";
        case StageId::PartitionUpdate:     return "PartitionMgr::update";
        case StageId::CollisionUpdate:     return "CollisionMgr::update";
        case StageId::ShroudUpdate:        return "ShroudMgr::update";
        case StageId::PathfindBatch:       return "Pathfind::batch";
        case StageId::VfxSkinParallel:     return "VfxSkin::parallel";
        case StageId::RenderSubmit:        return "Render::submit";
        case StageId::AllocSlowPath:       return "Alloc::slowPath";
        default:                           return "unknown";
    }
}

std::string PipelineProfiler::format_summary() const {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(3);
    oss << "[PipelineProfiler] Stage Breakdown (ms):\n";
    for (size_t i = 0; i < static_cast<size_t>(StageId::Count); ++i) {
        auto st = compute_stats(static_cast<StageId>(i));
        if (st.calls == 0) continue;
        oss << "  " << std::left << std::setw(24) << stage_name(static_cast<StageId>(i))
            << " calls=" << std::setw(8) << st.calls
            << " avg=" << std::setw(7) << st.avg_ms
            << " p95=" << std::setw(7) << st.p95_ms
            << " p99=" << std::setw(7) << st.p99_ms
            << " max=" << std::setw(7) << st.max_ms << "\n";
    }
    return oss.str();
}

} // namespace corona::telemetry

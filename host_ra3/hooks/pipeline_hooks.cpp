#include "host_ra3/hooks/pipeline_hooks.hpp"
#include "core/base/sync_primitives.hpp"
#include "core/telemetry/pipeline_profiler.hpp"
#include "host_ra3/hooks/bullfrog_bench.hpp"
#include "host_ra3/hooks/hook_manager.hpp"
#include "host_ra3/loader/conflict_audit.hpp"
#include "host_ra3/swarm/swarm_proxy_bridge.hpp"
#if defined(CORONA_MT_LOCAL_SANDBOX)
#include "host_ra3/local_sandbox/camera_unlocker.hpp"
#include <cstdio>
#include <cstdlib>
#endif
#include <atomic>
#include <windows.h>

namespace corona::host {

namespace {
// Exact verified MSVC __thiscall <-> __fastcall ABI-compatible signatures
using EngineUpdateFn = void(__fastcall*)(void* ecx_this, void* edx_unused);
using EnginePhaseFn  = void(__fastcall*)(void* ecx_this, void* edx_unused, int phase);
using LogicPhaseFn   = void(__fastcall*)(void* ecx_this, void* edx_unused, int phase);

constexpr uint8_t kPrologue6027D0[5] = {0x51, 0x53, 0x56, 0x8B, 0xF1};
constexpr uint8_t kPrologue616130[7] = {0x53, 0x55, 0x56, 0x8B, 0x74, 0x24, 0x10};
constexpr uint8_t kPrologue4F81F0[6] = {0x83, 0xEC, 0x2C, 0x53, 0x55, 0x56};

InlineHook g_hook_engine_update{};
InlineHook g_hook_engine_phase{};
InlineHook g_hook_logic_phase{};

base::ShutdownGate g_gate_pipeline{};

alignas(64) std::atomic<uint64_t> g_engine_frames{0};
alignas(64) std::atomic<uint64_t> g_logic_ticks{0};
std::atomic<float> g_last_logic_ms{0.0f};
int64_t g_cur_logic_ticks = 0;
double g_pipe_qpc_to_ms = 0.0;
job::JobSystem* g_jobs = nullptr;

void __fastcall detour_engine_update(void* ecx_this, void* edx_unused) {
    base::ShutdownGate::FlightGuard fg(g_gate_pipeline);
    if (!fg) {
        reinterpret_cast<EngineUpdateFn>(g_hook_engine_update.trampoline)(ecx_this, edx_unused);
        return;
    }
    telemetry::PipelineProfiler::ScopedStage sc(telemetry::StageId::EngineUpdate);
    g_engine_frames.fetch_add(1, std::memory_order_relaxed);
#if defined(CORONA_MT_LOCAL_SANDBOX)
    tick_local_camera_unlocker_frame();
#endif
    reinterpret_cast<EngineUpdateFn>(g_hook_engine_update.trampoline)(ecx_this, edx_unused);
}

void __fastcall detour_engine_phase(void* ecx_this, void* edx_unused, int phase) {
    base::ShutdownGate::FlightGuard fg(g_gate_pipeline);
    if (!fg) {
        reinterpret_cast<EnginePhaseFn>(g_hook_engine_phase.trampoline)(ecx_this, edx_unused, phase);
        return;
    }
    telemetry::PipelineProfiler::ScopedStage sc(telemetry::StageId::EnginePhaseDispatch);
    reinterpret_cast<EnginePhaseFn>(g_hook_engine_phase.trampoline)(ecx_this, edx_unused, phase);
}

#if defined(CORONA_MT_LOCAL_SANDBOX)
using GameLogicGetCrcFn = uint32_t(__fastcall*)(void* ecx_gl, void* edx_unused, int crc_file, int mode, int full_all);
using InitRandomFn = void(__cdecl*)(int seed);
constexpr uintptr_t kAddrGameLogicGetCrc = 0x004D7F40u;
constexpr uintptr_t kAddrInitRandom = 0x00600970u;
constexpr uintptr_t kAddrInitLogicRandom = 0x00600A30u;
constexpr uint8_t kPrologue600970[10] = {0x8B, 0x54, 0x24, 0x04, 0x8D, 0x8A, 0x56, 0x0E, 0x2D, 0xF2};
constexpr uint8_t kPrologue600A30[10] = {0x8B, 0x4C, 0x24, 0x04, 0x8D, 0x81, 0x56, 0x0E, 0x2D, 0xF2};
InlineHook g_hook_init_random{};
InlineHook g_hook_init_logic_random{};
int g_fixed_seed_val = 0;

void __cdecl detour_init_random(int seed) {
    base::ShutdownGate::FlightGuard fg(g_gate_pipeline);
    const int use_seed = (g_fixed_seed_val != 0) ? g_fixed_seed_val : seed;
    reinterpret_cast<InitRandomFn>(g_hook_init_random.trampoline)(use_seed);
}

void __cdecl detour_init_logic_random(int seed) {
    base::ShutdownGate::FlightGuard fg(g_gate_pipeline);
    const int use_seed = (g_fixed_seed_val != 0) ? g_fixed_seed_val : seed;
    reinterpret_cast<InitRandomFn>(g_hook_init_logic_random.trampoline)(use_seed);
}

void maybe_log_lockstep_crc_seh(void* ecx_gl) noexcept {
    static int s_init = 0;
    static char s_path[MAX_PATH]{};
    if (s_init == 0) {
        s_init = (GetEnvironmentVariableA("CORONA_MT_CRC_LOG", s_path, MAX_PATH) > 0 && s_path[0] != '\0') ? 1 : -1;
    }
    if (s_init != 1 || !ecx_gl) return;
    __try {
        const auto* base = reinterpret_cast<const uint8_t*>(ecx_gl);
        const uint32_t frame = *reinterpret_cast<const uint32_t*>(base + 0x50u);
        if (frame == 0u || (frame % 15u) != 0u) return;
        uint32_t objs = 0;
        const uint8_t* obj = *reinterpret_cast<const uint8_t* const*>(base + 0xB4u);
        while (obj && objs < 100000u) {
            ++objs;
            obj = *reinterpret_cast<const uint8_t* const*>(obj + 0x7Cu);
        }
        auto* crc_mem_flag = reinterpret_cast<uint8_t*>(0x00CE2F5Cu);
        const uint8_t prev_flag = *crc_mem_flag;
        *crc_mem_flag = 1u;
        const uint32_t crc = reinterpret_cast<GameLogicGetCrcFn>(kAddrGameLogicGetCrc)(ecx_gl, nullptr, 0, 2, 1);
        *crc_mem_flag = prev_flag;
        if (FILE* f = std::fopen(s_path, "ab")) {
            std::fprintf(f, "%u,%u,0x%08X\n", frame, objs, crc);
            std::fclose(f);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}
#endif

void __fastcall detour_logic_phase(void* ecx_this, void* edx_unused, int phase) {
    base::ShutdownGate::FlightGuard fg(g_gate_pipeline);
    if (!fg) {
        reinterpret_cast<LogicPhaseFn>(g_hook_logic_phase.trampoline)(ecx_this, edx_unused, phase);
        return;
    }
    if (phase == 1) {
        g_logic_ticks.fetch_add(1, std::memory_order_relaxed);
        g_cur_logic_ticks = 0;
    }
    const auto st = (phase >= 1 && phase <= 6)
        ? static_cast<telemetry::StageId>(static_cast<uint32_t>(telemetry::StageId::GameLogicPhase1) + (phase - 1))
        : telemetry::StageId::GameLogicPhase1;
    telemetry::PipelineProfiler::ScopedStage sc(st);
    LARGE_INTEGER t0{}, t1{};
    QueryPerformanceCounter(&t0);
    reinterpret_cast<LogicPhaseFn>(g_hook_logic_phase.trampoline)(ecx_this, edx_unused, phase);
    QueryPerformanceCounter(&t1);
    g_cur_logic_ticks += (t1.QuadPart - t0.QuadPart);
    if (phase == 6) {
        const float lms = static_cast<float>(static_cast<double>(g_cur_logic_ticks) * g_pipe_qpc_to_ms);
        const float prev = g_last_logic_ms.load(std::memory_order_relaxed);
        g_last_logic_ms.store(prev > 0.01f ? (prev * 0.85f + lms * 0.15f) : lms, std::memory_order_relaxed);
        const uint64_t lt = g_logic_ticks.load(std::memory_order_relaxed);
        const uint64_t ef = g_engine_frames.load(std::memory_order_relaxed);
        tick_bullfrog_benchmark(lt, ef);
        tick_swarm_proxy_bridge(lt, ef);
#if defined(CORONA_MT_LOCAL_SANDBOX)
        maybe_log_lockstep_crc_seh(ecx_this);
#endif
    }
}
} // namespace

bool install_pipeline_hooks(const HostConfig& cfg, job::JobSystem* jobs) noexcept {
    g_jobs = jobs;
    LARGE_INTEGER fq{};
    QueryPerformanceFrequency(&fq);
    g_pipe_qpc_to_ms = (fq.QuadPart > 0) ? (1000.0 / static_cast<double>(fq.QuadPart)) : 0.0;
    if (!cfg.enable_pipeline_hooks) return true;

#if !defined(CORONA_MT_LOCAL_SANDBOX)
    // In production default mode (profiler/benchmark/hollow_swarm all OFF), pipeline hooks
    // perform zero optimization work while 0x006027D0 is referenced by RA3BattleNet NativeDll V4
    // (crc_recovery) and 0x004F81F0 by EnhancerCorona. Skipping them guarantees zero hook surface conflict.
    if (!cfg.enable_profiler && cfg.benchmark_bullfrog_count == 0u && cfg.hollow_swarm_count == 0u) {
        write_host_log(cfg.dll_dir, "INFO: Pipeline hooks skipped in default release mode (zero conflict with BattleNet 3 / EnhancerCorona)");
        return true;
    }
#endif

    if (cfg.strict_conflict_check) {
        if (is_known_corona_conflict_address(addr::kGameEngineUpdate) ||
            is_known_corona_conflict_address(addr::kGameEnginePhase) ||
            is_known_corona_conflict_address(addr::kGameLogicPhase)) {
            write_host_log(cfg.dll_dir, "ERROR: Pipeline hook address flagged by conflict audit");
            return false;
        }
    }

    auto& mgr = HookManager::instance();
    bool ok = true;
    ok &= mgr.register_and_install(&g_hook_engine_update, &g_gate_pipeline, "GameEngine::update_006027D0",
        addr::kGameEngineUpdate, reinterpret_cast<uintptr_t>(&detour_engine_update),
        kPrologue6027D0, sizeof(kPrologue6027D0));
    ok &= mgr.register_and_install(&g_hook_engine_phase, &g_gate_pipeline, "GameEngine::phase_00616130",
        addr::kGameEnginePhase, reinterpret_cast<uintptr_t>(&detour_engine_phase),
        kPrologue616130, sizeof(kPrologue616130));
    ok &= mgr.register_and_install(&g_hook_logic_phase, &g_gate_pipeline, "GameLogic::phase_004F81F0",
        addr::kGameLogicPhase, reinterpret_cast<uintptr_t>(&detour_logic_phase),
        kPrologue4F81F0, sizeof(kPrologue4F81F0));
#if defined(CORONA_MT_LOCAL_SANDBOX)
    char seed_env[32]{};
    if (GetEnvironmentVariableA("CORONA_MT_FIXED_SEED", seed_env, sizeof(seed_env)) > 0 && seed_env[0] != '\0') {
        g_fixed_seed_val = std::atoi(seed_env);
        if (g_fixed_seed_val != 0) {
            mgr.register_and_install(&g_hook_init_random, &g_gate_pipeline, "LocalTest::InitRandom_00600970",
                kAddrInitRandom, reinterpret_cast<uintptr_t>(&detour_init_random),
                kPrologue600970, sizeof(kPrologue600970));
            mgr.register_and_install(&g_hook_init_logic_random, &g_gate_pipeline, "LocalTest::InitLogicRandom_00600A30",
                kAddrInitLogicRandom, reinterpret_cast<uintptr_t>(&detour_init_logic_random),
                kPrologue600A30, sizeof(kPrologue600A30));
        }
    }
#endif

    write_host_log(cfg.dll_dir, ok
        ? "OK: Pipeline hooks installed (0x006027D0 / 0x00616130 / 0x004F81F0)"
        : "WARN: One or more pipeline hooks skipped due to prologue mismatch");
    return ok;
}

uint64_t get_engine_frame_count() noexcept {
    return g_engine_frames.load(std::memory_order_relaxed);
}

uint64_t get_logic_tick_count() noexcept {
    return g_logic_ticks.load(std::memory_order_relaxed);
}

float get_last_logic_tick_ms() noexcept {
    return g_last_logic_ms.load(std::memory_order_relaxed);
}

} // namespace corona::host

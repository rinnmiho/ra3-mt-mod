#include "core/alloc/tls_slab_allocator.hpp"
#include "core/base/capacity_ledger.hpp"
#include "core/base/persistent_arena.hpp"
#include "core/base/sync_primitives.hpp"
#include "core/job/job_system.hpp"
#include "core/telemetry/pipeline_profiler.hpp"
#include "host_ra3/compat/corona_compat.hpp"
#include "host_ra3/hooks/alloc_hook.hpp"
#include "host_ra3/hooks/bullfrog_bench.hpp"
#include "host_ra3/hooks/d3d9_render_opt.hpp"
#include "host_ra3/hooks/hook_manager.hpp"
#include "host_ra3/hooks/input_opt_hooks.hpp"
#include "host_ra3/hooks/light_opt_hooks.hpp"
#include "host_ra3/hooks/logic_opt_hooks.hpp"
#include "host_ra3/hooks/particle_opt_hooks.hpp"
#include "host_ra3/hooks/scene_opt_hooks.hpp"
#include "host_ra3/hooks/pipeline_hooks.hpp"
#include "host_ra3/hooks/subsystem_hooks.hpp"
#include "host_ra3/loader/config.hpp"
#include "host_ra3/loader/conflict_audit.hpp"
#include "host_ra3/loader/crash_diag.hpp"
#include "host_ra3/swarm/swarm_proxy_bridge.hpp"
#if defined(CORONA_MT_LOCAL_SANDBOX)
#include "host_ra3/local_sandbox/camera_unlocker.hpp"
#include "host_ra3/local_sandbox/frame_recorder.hpp"
#include "host_ra3/local_sandbox/gpu_swarm_renderer.hpp"
#include "host_ra3/local_sandbox/lossless_mesh_capture.hpp"
#include "host_ra3/local_sandbox/sandbox_toolbar.hpp"
#endif

#include <atomic>
#include <cstdio>
#include <sstream>
#include <windows.h>

namespace {

HMODULE g_self_module = nullptr;
std::atomic<bool> g_initialized{false};
std::atomic<bool> g_watchdog_stop{false};
HANDLE g_watchdog_thread = nullptr;

// Persistent process-lifetime state (never VirtualFree'd or nulled during teardown)
corona::host::HostConfig g_cfg{};
corona::job::JobSystem* g_sim_jobs = nullptr;
std::atomic<bool> g_crash_logged{false};
std::atomic<uint32_t> g_env_d3d9_kb{0};
std::atomic<uint8_t> g_env_d3d9_kind{0}; // 0=sys/unknown, 1=local_proxy, 2=local_dxvk

LONG WINAPI corona_veh_handler(EXCEPTION_POINTERS* ep) noexcept {
    if (!ep || !ep->ExceptionRecord || !ep->ContextRecord) return EXCEPTION_CONTINUE_SEARCH;
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_PRIV_INSTRUCTION && code != EXCEPTION_STACK_OVERFLOW &&
        code != EXCEPTION_INT_DIVIDE_BY_ZERO && code != 0xC0000409u) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const auto eip = static_cast<uintptr_t>(ep->ContextRecord->Eip);
    HMODULE mod = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(eip), &mod) && mod) {
        // Ignore handled IsBadReadPtr/probe access violations inside kernel32/kernelbase SEH
        if (code == EXCEPTION_ACCESS_VIOLATION &&
            (mod == GetModuleHandleW(L"kernel32.dll") || mod == GetModuleHandleW(L"kernelbase.dll"))) {
            return EXCEPTION_CONTINUE_SEARCH;
        }
    }
    if (g_crash_logged.exchange(true, std::memory_order_seq_cst)) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    const auto d3d_stats = corona::host::get_d3d9_render_opt_stats();
    const auto p_stats = corona::host::get_particle_opt_stats();
    const auto i_stats = corona::host::get_input_opt_stats();
    const uint8_t dkind = g_env_d3d9_kind.load(std::memory_order_relaxed);
    corona::host::CrashRuntimeSnapshot snap{};
    snap.d3d9_name = (dkind == 2u) ? "local-dxvk" : ((dkind == 1u) ? "local-proxy" : "sys-d3d9");
    snap.d3d9_size_kb = g_env_d3d9_kb.load(std::memory_order_relaxed);
    snap.live_fps = d3d_stats.live_fps;
    snap.gpu_vb_peak = p_stats.gpu_vb_peak;
    snap.gpu_vb_capped = p_stats.gpu_vb_capped;
    snap.part_active_peak = p_stats.list_peak_active;
    snap.input_events = i_stats.total_events;

    char buf[2048]{};
    const size_t len = corona::host::format_crash_diagnostics(ep, snap, buf, sizeof(buf));
    if (len > 0u) {
        corona::host::append_crash_log_raw(g_cfg.dll_dir_w.c_str(), buf, len);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

void dump_diagnostics_impl(const char* reason) noexcept {
    try {
    std::ostringstream oss;
    oss << "=== CoronaMT Diagnostics (" << (reason ? reason : "manual") << ") ===\n";
    oss << "frames=" << corona::host::get_engine_frame_count()
        << " logic_ticks=" << corona::host::get_logic_tick_count() << "\n";

    const auto astats = corona::alloc::TlsSlabAllocator::instance().snapshot_stats();
    oss << "[TlsSlabAllocator] local_allocs=" << astats.local_allocs
        << " local_frees=" << astats.local_frees
        << " remote_frees=" << astats.remote_frees
        << " superblocks=" << astats.superblocks_allocated << "/" << astats.max_superblocks
        << " (" << (astats.superblocks_allocated * 64u / 1024u) << " MB)\n";

    const auto va = corona::base::sample_va_space(50);
    oss << "[VA_32] free=" << (va.total_free_bytes / (1024 * 1024)) << "MB"
        << " largest_free=" << (va.largest_free_block / (1024 * 1024)) << "MB"
        << " commit=" << (va.total_committed_bytes / (1024 * 1024)) << "MB"
        << " reserve=" << (va.total_reserved_bytes / (1024 * 1024)) << "MB"
        << " regions=" << va.regions_scanned
        << (va.timed_out ? " [TIMED_OUT]" : "") << "\n";

    const auto pstats = corona::host::get_particle_opt_stats();
    if (pstats.installed || pstats.list_opt_installed) {
        oss << "[ParticleBatchOpt] buckets=" << pstats.buckets_processed
            << " systems=" << pstats.systems_batched
            << " batches=" << pstats.batches_before << "->" << pstats.batches_after
            << " capped=" << pstats.systems_capped << "\n";
        oss << "[ParticleListOpt] adds=" << pstats.list_adds
            << " removes=" << pstats.list_removes
            << " o1_hits=" << pstats.list_o1_hits
            << " rebuilds=" << pstats.list_rebuilds
            << " peak_active=" << pstats.list_peak_active
            << " gpu_vb_peak=" << pstats.gpu_vb_peak
            << " gpu_vb_capped=" << pstats.gpu_vb_capped << "\n";
    }
    const auto sstats = corona::host::get_scene_opt_stats();
    if (sstats.installed) {
        oss << "[SceneQuadOpt] quad_adds=" << sstats.quad_adds
            << " dup_skips=" << sstats.quad_add_dup_skips
            << " quad_rem_o1=" << sstats.quad_rem_o1
            << " quad_rem_fb=" << sstats.quad_rem_fallback
            << " scene_rem_o1=" << sstats.scene_rem_o1
            << " scene_rem_fb=" << sstats.scene_rem_fallback << "\n";
    }

    const auto istats = corona::host::get_input_opt_stats();
    if (istats.installed) {
        oss << "[InputOpt] events=" << istats.total_events
            << " moves_rx=" << istats.moves_received
            << " coalesced=" << istats.moves_coalesced
            << " moves_emitted=" << istats.moves_emitted
            << " clicks_wheels=" << istats.non_move_events << "\n";
    }
    const auto lstats = corona::host::get_logic_opt_stats();
    if (lstats.poly_installed || lstats.col_reset_installed) {
        oss << "[LogicOpt] poly_scans=" << lstats.poly_scans
            << " early_hits=" << lstats.poly_early_hits
            << " cells=" << lstats.poly_cells_checked
            << " col_resets=" << lstats.col_resets
            << " col_pairs=" << lstats.col_pairs_visited << "\n";
    }
    if (corona::telemetry::PipelineProfiler::instance().is_enabled()) {
        oss << corona::telemetry::PipelineProfiler::instance().format_summary();
    }
    oss << corona::base::CapacityLedger::instance().format_report();

    const std::wstring report_path_w = g_cfg.dll_dir_w + L"\\CoronaMT_profile.log";
    if (FILE* f = _wfopen(report_path_w.c_str(), L"ab")) {
        const std::string s = oss.str();
        std::fwrite(s.data(), 1, s.size(), f);
        std::fclose(f);
    }
    } catch (...) {
    }
}

unsigned long __stdcall watchdog_thread_proc(void* param) noexcept {
    try {
    const uint64_t ccd1_mask = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(param));
    if (ccd1_mask != 0) {
        SetThreadAffinityMask(GetCurrentThread(), static_cast<DWORD_PTR>(ccd1_mask));
    }

    uint32_t elapsed_sec = 0;
    while (!g_watchdog_stop.load(std::memory_order_seq_cst)) {
        Sleep(1000);
        if (g_watchdog_stop.load(std::memory_order_seq_cst)) break;
        ++elapsed_sec;

        if (g_cfg.enable_va_watchdog && (elapsed_sec % 2u) == 0u) {
            MEMORYSTATUSEX ms{};
            ms.dwLength = sizeof(ms);
            if (GlobalMemoryStatusEx(&ms)) {
                const uint32_t free_mb = static_cast<uint32_t>(ms.ullAvailVirtual / (1024ull * 1024ull));
                corona::host::update_cached_va_free_mb(free_mb);
                if ((elapsed_sec % 6u) == 0u && free_mb < g_cfg.va_warn_free_mb) {
                    const auto va = corona::base::sample_va_space(50);
                    std::ostringstream oss;
                    oss << "WARN [VA_32 LOW]: free=" << free_mb
                        << "MB largest_block=" << (va.largest_free_block / (1024 * 1024))
                        << "MB commit=" << (va.total_committed_bytes / (1024 * 1024)) << "MB";
                    corona::host::write_host_log(g_cfg.dll_dir, oss.str());
                }
            }
        }

        if (g_cfg.enable_profiler && (elapsed_sec % g_cfg.profiler_dump_interval_sec) == 0u) {
            dump_diagnostics_impl("periodic");
        }
    }
    } catch (...) {
    }
    return 0;
}

} // namespace

extern "C" {

#pragma comment(linker, "/export:CoronaMT_Initialize=_CoronaMT_Initialize@0")
#pragma comment(linker, "/export:CoronaMT_DumpDiagnostics=_CoronaMT_DumpDiagnostics@0")
#pragma comment(linker, "/export:CoronaMT_Shutdown=_CoronaMT_Shutdown@0")

int __stdcall CoronaMT_Initialize() noexcept {
    try {
    bool expected = false;
    if (!g_initialized.compare_exchange_strong(expected, true, std::memory_order_seq_cst)) {
        return 1;
    }

    g_cfg = corona::host::load_host_config(g_self_module);
    AddVectoredExceptionHandler(1, &corona_veh_handler);
    corona::host::write_host_log(g_cfg.dll_dir, "=== CoronaMT v1.0.6 (Pure-Render + Bit-Exact LogicOpt + FlatPtrMap, BattleNet 3 + MP-Safe) Starting ===");

    if (!g_cfg.enabled) {
        corona::host::write_host_log(g_cfg.dll_dir, "INFO: Disabled via CoronaMT.ini (enabled=0)");
        return 0;
    }

    if (!corona::host::verify_ra3_112_image()) {
        corona::host::write_host_log(g_cfg.dll_dir, "SKIP: Host executable is not verified ra3_1.12.game (PE timestamp mismatch)");
        return 0;
    }

    const auto env = corona::host::probe_runtime_environment(g_cfg);
    g_env_d3d9_kb.store(env.d3d9_size_kb, std::memory_order_relaxed);
    g_env_d3d9_kind.store(env.has_dxvk_d3d9 ? 2u : (env.has_local_d3d9 ? 1u : 0u), std::memory_order_relaxed);
    corona::host::apply_main_thread_ccd0_affinity(env.topology, g_cfg);

    corona::telemetry::PipelineProfiler::instance().set_enabled(g_cfg.enable_profiler);

    // Only spawn CCD0 simulation worker threads when an MT simulation subsystem is explicitly enabled
    // (pure-render default needs 0 background workers and saves ~9 MB of 32-bit virtual address space)
    const bool need_sim_jobs = g_cfg.enable_mt_collision || g_cfg.hollow_swarm_count > 0 || g_cfg.benchmark_bullfrog_count > 0;
    if (need_sim_jobs) {
        g_sim_jobs = new corona::job::JobSystem();
        const uint64_t sim_mask = (g_cfg.enable_ccd_affinity && env.topology.l3_groups > 1) ? env.topology.ccd0_mask : 0;
        if (g_sim_jobs->init(g_cfg.sim_workers, sim_mask, 1024 * 1024)) {
            std::ostringstream oss;
            oss << "OK: CCD0 JobSystem online: workers=" << g_sim_jobs->worker_count()
                << " WaitOnAddress(kernelbase)=" << (g_sim_jobs->using_wait_on_address() ? 1 : 0);
            corona::host::write_host_log(g_cfg.dll_dir, oss.str());
        } else {
            corona::host::write_host_log(g_cfg.dll_dir, "WARN: JobSystem init failed; running single-thread fallback");
        }
    } else {
        corona::host::write_host_log(g_cfg.dll_dir, "INFO: Pure-render mode active; skipping idle simulation worker threads");
    }

    // Install hooks in dependency order (LIFO teardown reverses this):
    // 1. Allocator hooks (permanent free/msize first, then alloc)
    // 2. Pipeline hooks (skipped in default release mode for BattleNet 3 / EnhancerCorona zero-conflict)
    // 3. Subsystem hooks (PartitionManager / CollisionManager / OffscreenDrawableCull)
    corona::host::install_alloc_hooks(g_cfg);
    corona::host::install_pipeline_hooks(g_cfg, g_sim_jobs);
    corona::host::install_subsystem_hooks(g_cfg, g_sim_jobs);
    corona::host::install_d3d9_render_optimizer(g_cfg);
    corona::host::install_input_opt_hooks(g_cfg);
    corona::host::install_light_opt_hooks(g_cfg);
    corona::host::install_particle_opt_hooks(g_cfg, env.has_astra_render);
    corona::host::install_scene_opt_hooks(g_cfg);
    corona::host::install_logic_opt_hooks(g_cfg);
    corona::host::init_bullfrog_benchmark(g_cfg);
    corona::host::init_swarm_proxy_bridge(g_cfg, g_sim_jobs);
    corona::host::try_sideload_sage_unlocked_clr(g_cfg, env);
#if defined(CORONA_MT_LOCAL_SANDBOX)
    corona::host::install_local_camera_unlocker(g_cfg);
    corona::host::install_lossless_mesh_capturer(g_cfg);
    corona::host::install_local_gpu_swarm_renderer(g_cfg);
    corona::host::init_local_frame_recorder();
    corona::host::register_pre_present_extra_callback(&corona::host::on_local_frame_recorder_pre_present);
    corona::host::start_local_sandbox_toolbar(g_cfg, g_cfg.enable_ccd_affinity ? env.topology.ccd1_mask : 0);
#endif

    if (g_cfg.enable_va_watchdog || g_cfg.enable_profiler) {
        g_watchdog_stop.store(false, std::memory_order_seq_cst);
        const uint64_t bg_mask = g_cfg.enable_ccd_affinity ? env.topology.ccd1_mask : 0;
        g_watchdog_thread = CreateThread(
            nullptr, 128 * 1024, &watchdog_thread_proc,
            reinterpret_cast<void*>(static_cast<uintptr_t>(bg_mask)),
            STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    }

    corona::host::write_host_log(g_cfg.dll_dir, "=== CoronaMT Initialization Complete ===");
    return 1;
    } catch (...) {
        return 0;
    }
}

void __stdcall CoronaMT_DumpDiagnostics() noexcept {
    if (g_initialized.load(std::memory_order_seq_cst)) {
        dump_diagnostics_impl("exported_call");
    }
}

void __stdcall CoronaMT_Shutdown() noexcept {
    try {
    if (!g_initialized.exchange(false, std::memory_order_seq_cst)) {
        return;
    }
    g_watchdog_stop.store(true, std::memory_order_seq_cst);
    if (g_watchdog_thread) {
        WaitForSingleObject(g_watchdog_thread, 2500);
        CloseHandle(g_watchdog_thread);
        g_watchdog_thread = nullptr;
    }

    dump_diagnostics_impl("shutdown");
#if defined(CORONA_MT_LOCAL_SANDBOX)
    corona::host::stop_local_sandbox_toolbar();
    corona::host::register_pre_present_extra_callback(nullptr);
    corona::host::shutdown_local_frame_recorder();
    corona::host::shutdown_local_gpu_swarm_renderer();
    corona::host::shutdown_lossless_mesh_capturer();
#endif
    corona::host::shutdown_d3d9_render_optimizer();
    corona::host::shutdown_swarm_proxy_bridge();

    // Strict LIFO teardown: drains seq_cst ShutdownGates before restoring non-permanent hooks.
    // Permanent free/msize hooks stay active until process exit to guarantee zero teardown UAF.
    corona::host::HookManager::instance().uninstall_all_lifo();
    if (g_sim_jobs) {
        g_sim_jobs->shutdown();
    }
    corona::host::write_host_log(g_cfg.dll_dir, "=== CoronaMT Shutdown Complete (LIFO) ===");
    } catch (...) {
    }
}

} // extern "C"

BOOL WINAPI DllMain(HMODULE hModule, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self_module = hModule;
        DisableThreadLibraryCalls(hModule);
        // Never run heavy init / CreateThread / LoadLibrary under OS Loader Lock!
        // Caller (winmm.dll proxy on first timeGetTime/timeBeginPeriod, or external injector)
        // invokes CoronaMT_Initialize() safely outside Loader Lock.
    } else if (reason == DLL_PROCESS_DETACH) {
        if (reserved == nullptr) {
            // Explicit FreeLibrary unload
            CoronaMT_Shutdown();
        } else {
            // Process terminating: dump final summary safely without waiting on dead threads
            if (g_initialized.load(std::memory_order_seq_cst)) {
                dump_diagnostics_impl("process_exit");
            }
        }
    }
    return TRUE;
}

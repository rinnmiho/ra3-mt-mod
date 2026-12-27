#pragma once

#include <cstdint>
#include <string>

namespace corona::host {

struct HostConfig {
    bool enabled = true;
    bool enable_tls_allocator = false;     // Pure-render safe default: keep native EA::GeneralAllocator in MP (opt-in for SP/sandbox)
    bool enable_ccd_affinity = true;       // Only pins T_MAIN on multi-CCD CPUs (l3_groups > 1)
    bool enable_pipeline_hooks = false;
    bool enable_subsystem_hooks = false;   // Pure-render safe default: zero PartitionMgr/Drawable/Collision hooks unless opted-in
    bool enable_mt_collision = false;      // Safe MP default: native CollisionGrid unless explicitly opted-in for SP/LAN
    bool enable_offscreen_drawable_cull = false; // Disabled by default: avoids camera-asymmetric Drawable skipping & click lag
    bool enable_d3d9_state_cache = true;   // Frame-scoped D3D9 state & shader-constant dedup cache (pure T_RENDER, lossless)
    bool enable_input_opt = true;          // Client-side WM_MOUSEMOVE coalescer for 1000Hz-8000Hz mice (100% lossless & MP-safe)
    bool enable_light_grid_opt = true;     // AVX2 2D Spatial Hash Grid for T_RENDER point-light add/query (pure T_RENDER, lossless)
    bool enable_particle_batch_opt = true; // Pure T_RENDER FXParticleSystemManager::renderBucket template-grouping batcher (lossless)
    bool enable_particle_list_opt = true;  // O(1) addSystem/removeSystem + createSystem FloodCap (auto-yielded when Astra Render is detected)
    bool enable_logic_opt = true;          // 100% bit-exact GameLogic accelerators (PathfindPolyScan 0x0068E960 + AVX2 ColReset 0x00998010)
    uint32_t particle_max_per_template = 0;// 0 = 100% lossless unlimited; >0 caps redundant identical emitters per render bucket
    uint32_t particle_flood_cap = 32;      // 0 = lossless unlimited; >0 caps non-critical duplicate emitters in createSystem ONLY during extreme floods (>1200 active)
    uint32_t particle_flood_threshold = 1200; // Active system count threshold before particle_flood_cap activates (normal matches <600 = untouched)
    uint32_t gpu_particle_vb_cap = 256;    // Hard ceiling on 80KB GPUParticlePool dynamic VBs (0 = unlimited; prevents 0x006CB6B0 -> 0x009C6C48 OOM crash under 120FPS/Corona)
    uint32_t gpu_particle_min_free_va_mb = 512; // Min free 32-bit VA space required to grow GPUParticlePool beyond initial 32 VBs
    bool sideload_sage_unlocked = true;    // If CnCFpsUnlocker.dll exists alongside DXVK d3d9.dll, side-load it cleanly via CLR v4.0 outside Loader Lock
    bool multiplayer_safe = true;          // Safe MP default: strict lockstep determinism & native collision in online/LAN MP
    bool enable_profiler = false;          // Default OFF in production (zero QPC overhead)
    bool enable_va_watchdog = true;
    bool strict_conflict_check = true;
    uint32_t sim_workers = 7;              // CCD0 workers (auto-clamped to CCD0 cores - 1)
    uint32_t slab_max_mb = 256;            // Max on-demand 64KB superblocks (32-bit VA safe)
    uint32_t collision_dense_neighbor_cap = 6; // 0 = unlimited; >0 caps stacked dense cells when N>1500
    uint32_t profiler_dump_interval_sec = 10;
    uint32_t va_warn_free_mb = 400;
    uint32_t benchmark_bullfrog_count = 0; // 0 = OFF; >0 = live native Bullfrog stress test
    uint32_t benchmark_spawn_per_tick = 250;
    uint32_t benchmark_move_per_tick = 256;
    // Route-C Stage-B Hollowed-Out Swarm Engine (Corona-first + Vanilla dual-compatible)
    uint32_t hollow_swarm_count = 0;       // 0 = OFF in production; supports up to 1,000,000 units
    uint32_t hollow_proxy_pool_size = 512; // Bounded live native RA3/Corona W3D Drawable* pool (32..2048)
    bool hollow_full_tech = false;         // Enable Heroic/Full-Tech upgrade animations & shield regen
    std::string hollow_unit_template = "SovietAntiAirShip"; // Supports Vanilla or Corona Celestial templates (e.g. DragonShip)
#if defined(CORONA_MT_LOCAL_SANDBOX)
    bool local_sandbox_ui = true;          // Local-only floating toolbar (NOT in release dist/)
    bool unlimited_camera_zoom = true;     // Local-only unlimited camera zoom-out & borderless pan
#endif
    std::string dll_dir;
    std::wstring dll_dir_w;
};

HostConfig load_host_config(void* hmodule) noexcept;
void write_host_log(const std::string& dir, const std::string& line) noexcept;
void write_host_log_w(const std::wstring& dir_w, const std::string& line) noexcept;

} // namespace corona::host

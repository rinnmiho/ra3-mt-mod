#pragma once

#include <cstdint>
#include <string>

namespace corona::host {

struct HostConfig {
    bool enabled = true;
    bool enable_tls_allocator = true;
    bool enable_ccd_affinity = true;
    bool enable_pipeline_hooks = true;
    bool enable_subsystem_hooks = true;
    bool enable_mt_collision = false;      // Safe MP default: native CollisionGrid unless explicitly opted-in for SP/LAN
    bool enable_offscreen_drawable_cull = true; // Throttle off-screen Drawable::updateDrawable (0x0053A730) 1-in-8 in normal play
    bool enable_d3d9_state_cache = true;   // Frame-scoped D3D9 state & shader-constant dedup cache (100% lossless & MP-safe)
    bool enable_light_grid_opt = true;     // AVX2 2D Spatial Hash Grid for T_RENDER point-light add/query (100% lossless & MP-safe)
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

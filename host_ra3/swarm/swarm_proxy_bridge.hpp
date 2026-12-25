#pragma once

#include "core/job/job_system.hpp"
#include "host_ra3/loader/config.hpp"
#include <cstdint>

namespace corona::host {

// Initializes the Route-C Stage-B hollowed-out 100k SoA swarm + native W3D Drawable proxy bridge.
// Designed Corona-Mod-first (coexists with Lyi + RA3LuaBridge + EnhancerCorona + Celestial assets)
// while remaining 100% compatible with vanilla RA3 1.12.
void init_swarm_proxy_bridge(const HostConfig& cfg, job::JobSystem* jobs) noexcept;

// Called once per GameLogic tick (phase == 6) on T_MAIN inside ShutdownGate.
// Zero-cost fast-path return when hollow_swarm_count == 0.
void tick_swarm_proxy_bridge(uint64_t logic_tick, uint64_t engine_frames) noexcept;

// Safe teardown before HookManager LIFO uninstall.
void shutdown_swarm_proxy_bridge() noexcept;

// Refreshes the cached live 4-plane W3D camera frustum (safe to call from PartitionMgr::update).
void refresh_live_camera_frustum() noexcept;

// Exposes the cached live 4-plane W3D camera frustum (16 floats: [nx,ny,nz,d]*4)
// so normal-match off-screen Drawable throttling can cull off-screen Drawables cleanly.
bool get_cached_live_camera_frustum(float out_planes_4x4[16]) noexcept;

struct SwarmLiveStatus {
    uint32_t unit_count = 0;
    uint32_t alive_units = 0;
    uint32_t visible_units = 0;
    uint32_t active_proxies = 0;
    float fps = 0.0f;
    float sim_ms = 0.0f;
    bool active = false;
    bool full_tech = false;
    bool corona_mod = false;
};

// Thread-safe runtime commands (processed on T_MAIN inside tick_swarm_proxy_bridge)
void request_runtime_swarm_spawn(uint32_t count, const char* template_name, bool full_tech) noexcept;
void request_runtime_swarm_clear() noexcept;
SwarmLiveStatus get_swarm_live_status() noexcept;

#if defined(CORONA_MT_LOCAL_SANDBOX)
// Local-sandbox-only: genuinely spawns real selectable native CelestialMCV (青龙龙船) Object*s for local player on T_MAIN.
void request_native_dragon_spawn(uint32_t count) noexcept;
uint32_t get_native_dragon_spawned_total() noexcept;
#endif

} // namespace corona::host

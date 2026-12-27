#pragma once

#include <cstddef>
#include <cstdint>

namespace corona::host {

struct HostConfig;

struct ParticleCoalesceStats {
    uint64_t default_runs_coalesced = 0;
    uint64_t default_systems_merged = 0;
    uint64_t default_draw_calls     = 0;
    uint64_t default_particles_drawn = 0;
    uint64_t streak_runs_coalesced  = 0;
    uint64_t streak_systems_merged  = 0;
    uint64_t streak_flushes         = 0;
    bool streak_hook_installed      = false;
};

// Installs the fast SSE + deferred-flush hook on 0x006BDE60 (FXParticleStreakDraw::emitRibbons).
bool install_particle_coalesce_hooks(const HostConfig& cfg) noexcept;

// Renders a sorted array of valid FXParticleSystem* pointers using multi-emitter coalescing
// for DefaultDraw (0x006C63E0) and StreakDraw (0x006C7380 / 0x006BDE60), and exact EA dispatch
// for all other draw module types. 100% pixel-exact lossless & pure T_RENDER MP-safe.
void render_sorted_particle_systems_coalesced(void* mgr, void* rinfo,
                                              void* const* systems, size_t count) noexcept;

ParticleCoalesceStats get_particle_coalesce_stats() noexcept;

} // namespace corona::host

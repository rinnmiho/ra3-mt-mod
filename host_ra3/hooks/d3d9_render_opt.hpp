#pragma once

#include "host_ra3/loader/config.hpp"
#include <cstdint>

struct IDirect3DDevice9;

namespace corona::host {

struct D3D9RenderOptStats {
    uint64_t total_state_calls = 0;
    uint64_t skipped_state_calls = 0;
    uint64_t total_const_calls = 0;
    uint64_t skipped_const_calls = 0;
    uint32_t last_frame_dips = 0;
    uint32_t last_frame_batchable_dips = 0;
    uint32_t last_frame_tris = 0;
    float last_render_cpu_ms = 0.0f;
    float last_present_ms = 0.0f;
    float last_frame_ms = 0.0f;
    uint32_t last_render_passes = 0;
    float live_fps = 0.0f;
    bool attached = false;
    bool enabled = true;
};

using BeginSceneExtraCb = void(*)(IDirect3DDevice9* dev) noexcept;

// Pure-release + local-sandbox D3D9 Render Optimizer (100% lossless, 100% multiplayer-safe).
// Hooks D3D9RenderDevice::BeginScene (0x009CCF40) once and attaches a frame-scoped
// IDirect3DDevice9 state & shader-constant deduplication cache (eliminates DX9/DXVK
// redundant state churn across native on-screen units).
bool install_d3d9_render_optimizer(const HostConfig& cfg) noexcept;
void shutdown_d3d9_render_optimizer() noexcept;

// Allows local sandbox renderer/recorder to share the single 0x009CCF40 BeginScene / Present hooks cleanly.
void register_begin_scene_extra_callback(BeginSceneExtraCb cb) noexcept;
void register_pre_present_extra_callback(BeginSceneExtraCb cb) noexcept;

// Invalidate shadow state cache (e.g. after custom GPU pass modifies device state directly).
void invalidate_d3d9_render_state_cache() noexcept;

D3D9RenderOptStats get_d3d9_render_opt_stats() noexcept;

} // namespace corona::host

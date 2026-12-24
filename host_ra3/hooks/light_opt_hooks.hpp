#pragma once

#include "host_ra3/loader/config.hpp"
#include <cstdint>

namespace corona::host {

struct LightOptStats {
    uint64_t add_calls = 0;
    uint64_t add_merges = 0;
    uint64_t sphere_queries = 0;
    uint64_t aabb_queries = 0;
    uint32_t peak_lights = 0;
    bool installed = false;
};

// Pure-release + local-sandbox Stage-2 Native On-Screen Render Accelerator (100% lossless & MP-safe).
// Replaces RA3's O(L^2) LightManager::AddPointLight (0x009AFB80) and O(M*L) per-mesh
// CollectLightsSphere / CollectLightsAABB (0x009B1EB0 / 0x009B1CF0) on T_RENDER with
// our 2D Spatial Hash Grid + AVX2 8-wide SoA Light Index.
bool install_light_opt_hooks(const HostConfig& cfg) noexcept;
LightOptStats get_light_opt_stats() noexcept;

} // namespace corona::host

#pragma once

#include "host_ra3/loader/config.hpp"
#include <cstdint>

namespace corona::host {

struct ParticleOptStats {
    uint64_t buckets_processed = 0;
    uint64_t systems_batched = 0;
    uint64_t batches_before = 0;
    uint64_t batches_after = 0;
    uint64_t systems_capped = 0;
    uint64_t list_adds = 0;
    uint64_t list_removes = 0;
    uint64_t list_o1_hits = 0;
    uint64_t list_rebuilds = 0;
    uint32_t list_peak_active = 0;
    uint64_t gpu_vb_capped = 0;
    uint32_t gpu_vb_peak = 0;
    bool installed = false;
    bool list_opt_installed = false;
    bool gpu_vb_guard_installed = false;
};

// Pure T_RENDER / FXParticleSystemManager lossless optimizations (100% MP-safe):
// 1) 0x005BF050 renderBucket: stable (draw_vtable, tmpl_ptr) batching
// 2) 0x006CAA60 addSystem + 0x006C7A90 removeSystem: O(1) inline stop-cache insert
//    (100% exact EA non-first-hit predecessor semantics) + O(1) hash remove,
//    immune to M+0x80 batch-cleanup 32-bit wrap-around.
// 3) 0x006CB6B0 GPUParticlePool::allocNewVB: hard VB ceiling + low-VA OOM shield.
bool install_particle_opt_hooks(const HostConfig& cfg, bool yield_list_to_astra = false) noexcept;
void update_cached_va_free_mb(uint32_t free_mb) noexcept;

ParticleOptStats get_particle_opt_stats() noexcept;

} // namespace corona::host

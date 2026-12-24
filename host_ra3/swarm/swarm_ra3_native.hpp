#pragma once

#include "core/swarm/swarm_engine.hpp"
#include <cstdint>

namespace corona::host::native_swarm {

uint32_t super_fast_hash(const char* data, uint32_t len) noexcept;
uint32_t super_fast_hash_lower(const char* s) noexcept;

void build_mcf_masks(uint16_t anim_flags, uint32_t clear15[15], uint32_t set15[15]) noexcept;

bool read_live_w3d_frustum_seh(float water_z, corona::swarm::Frustum4Planes& out) noexcept;
void* safe_find_asset(const char* type_name, const char* inst_name) noexcept;
bool safe_probe_real_unit_stats(void* tmpl, float spawn_x, float spawn_y, float& out_max_hp) noexcept;
void* safe_spawn_real_local_unit(void* tmpl, float x, float y, float z, float yaw) noexcept;
bool safe_play_fxlist_pos(void* fx_list, float x, float y, float z) noexcept;
void* safe_create_standalone_drawable(void* tmpl) noexcept;
bool safe_sync_drawable_full(void* drawable, float x, float y, float z, float angle,
                             uint8_t hidden, bool set_hidden,
                             uint32_t team_argb, bool set_color,
                             const uint32_t* clear15, const uint32_t* set15, bool set_mcf) noexcept;

} // namespace corona::host::native_swarm

#pragma once

#include "core/job/job_system.hpp"
#include "host_ra3/loader/config.hpp"

namespace corona::host {

struct RuntimeEnvInfo {
    bool has_enhancer_corona = false;
    bool has_lua_bridge = false;
    bool has_local_d3d9 = false;
    bool has_dxvk_d3d9 = false;
    uint32_t d3d9_size_kb = 0;
    uint32_t render_fps_cap = 30;
    bool has_patched_fps_exe = false;
    bool has_sage_unlocked = false;
    bool has_astra_render = false;
    job::CcdTopology topology{};
};

RuntimeEnvInfo probe_runtime_environment(const HostConfig& cfg) noexcept;
void apply_main_thread_ccd0_affinity(const job::CcdTopology& topo, const HostConfig& cfg) noexcept;
void try_sideload_sage_unlocked_clr(const HostConfig& cfg, const RuntimeEnvInfo& env) noexcept;

} // namespace corona::host

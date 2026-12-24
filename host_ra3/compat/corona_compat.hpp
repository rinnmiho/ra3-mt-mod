#pragma once

#include "core/job/job_system.hpp"
#include "host_ra3/loader/config.hpp"

namespace corona::host {

struct RuntimeEnvInfo {
    bool has_enhancer_corona = false;
    bool has_lua_bridge = false;
    bool has_dxvk_d3d9 = false;
    bool has_sage_unlocked = false;
    job::CcdTopology topology{};
};

RuntimeEnvInfo probe_runtime_environment(const HostConfig& cfg) noexcept;
void apply_main_thread_ccd0_affinity(const job::CcdTopology& topo, const HostConfig& cfg) noexcept;

} // namespace corona::host

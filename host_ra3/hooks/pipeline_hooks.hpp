#pragma once

#include "core/job/job_system.hpp"
#include "host_ra3/loader/config.hpp"

namespace corona::host {

bool install_pipeline_hooks(const HostConfig& cfg, job::JobSystem* jobs) noexcept;
uint64_t get_engine_frame_count() noexcept;
uint64_t get_logic_tick_count() noexcept;
float get_last_logic_tick_ms() noexcept;

} // namespace corona::host

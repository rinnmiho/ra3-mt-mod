#pragma once

#include "core/job/job_system.hpp"
#include "host_ra3/loader/config.hpp"
#include <cstdint>

namespace corona::host {

struct CollisionTickTelemetry {
    double dirty_ms = 0.0;
    double pack_ms = 0.0;
    double broadphase_ms = 0.0;
    double narrow_ms = 0.0;
    double dispatch_ms = 0.0;
    uint32_t entries = 0;
    uint32_t entries_with_mods = 0;
    uint32_t pairs_found = 0;
    uint32_t pairs_dispatched = 0;
};

bool install_subsystem_hooks(const HostConfig& cfg, job::JobSystem* jobs) noexcept;
CollisionTickTelemetry get_last_collision_telemetry() noexcept;
float get_last_drawable_update_ms() noexcept;

} // namespace corona::host

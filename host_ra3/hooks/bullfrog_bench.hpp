#pragma once

#include "host_ra3/loader/config.hpp"
#include <cstdint>

namespace corona::host {

void init_bullfrog_benchmark(const HostConfig& cfg) noexcept;

// Called from T_MAIN at the end of GameLogic::phase 6 (safe logic tick boundary).
// Zero-cost inline branch when benchmark_bullfrog_count == 0.
void tick_bullfrog_benchmark(uint64_t logic_tick, uint64_t engine_frames) noexcept;

uint32_t get_bullfrog_spawned_count() noexcept;

} // namespace corona::host

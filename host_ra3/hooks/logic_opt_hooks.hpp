#pragma once

#include "host_ra3/loader/config.hpp"
#include <cstdint>

namespace corona::host {

struct LogicOptStats {
    uint64_t poly_scans = 0;
    uint64_t poly_early_hits = 0;
    uint64_t poly_cells_checked = 0;
    uint64_t col_resets = 0;
    uint64_t col_pairs_visited = 0;
    bool poly_installed = false;
    bool col_reset_installed = false;
};

bool install_logic_opt_hooks(const HostConfig& cfg) noexcept;
LogicOptStats get_logic_opt_stats() noexcept;

} // namespace corona::host

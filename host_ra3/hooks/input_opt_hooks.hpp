#pragma once

#include "host_ra3/loader/config.hpp"
#include <cstdint>

namespace corona::host {

struct InputOptStats {
    uint64_t total_events = 0;
    uint64_t moves_received = 0;
    uint64_t moves_coalesced = 0;
    uint64_t moves_emitted = 0;
    uint64_t non_move_events = 0;
    bool installed = false;
};

// 100% client-side, multiplayer-safe high-polling-rate mouse input coalescer:
// Coalesces redundant back-to-back WM_MOUSEMOVE events inside RA3's Win32 message pumps
// (0x004FD2D0 / 0x004FFEA0 / 0x005000E0 / 0x00875C60) while strictly preserving every click,
// double-click, box-drag, wheel scroll, and 0-frame hover latency.
bool install_input_opt_hooks(const HostConfig& cfg) noexcept;

InputOptStats get_input_opt_stats() noexcept;

} // namespace corona::host

#pragma once

#include <cstdint>
#include <windows.h>

namespace corona::host {

struct CrashRuntimeSnapshot {
    const char* d3d9_name = "unknown";
    uint32_t d3d9_size_kb = 0;
    float live_fps = 0.0f;
    uint32_t gpu_vb_peak = 0;
    uint64_t gpu_vb_capped = 0;
    uint32_t part_active_peak = 0;
    uint64_t input_events = 0;
};

// Format multi-line crash diagnostics (registers, VA headroom, EBP + FPO-safe CALL-site stack scan,
// and runtime snapshot) into caller-supplied fixed buffer with ZERO heap allocations.
// Returns number of bytes written (excluding null terminator).
size_t format_crash_diagnostics(const EXCEPTION_POINTERS* ep,
                                const CrashRuntimeSnapshot& snap,
                                char* out_buf,
                                size_t out_cap) noexcept;

// Append raw text directly to <dll_dir_w>\CoronaMT.log using Win32 CreateFileW/WriteFile
// (zero CRT/heap allocation; safe inside a crashing VEH handler).
void append_crash_log_raw(const wchar_t* dll_dir_w, const char* text, size_t len) noexcept;

} // namespace corona::host

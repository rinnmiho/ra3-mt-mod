#pragma once

#include <cstddef>
#include <cstdint>

namespace corona::host {

// ============================================================================
// Persistent RWX Trampoline Pool + x86-32 Inline Hook
// - Never calls VirtualFree on teardown (zero UAF during exit).
// - Enforces patch_len >= 5 (prevents <5B instruction tearing).
// - Verifies expected prologue bytes before writing.
// ============================================================================
struct InlineHook {
    uintptr_t target = 0;
    uintptr_t detour = 0;
    uintptr_t trampoline = 0;
    size_t patch_len = 0;
    uint8_t original_bytes[16]{};
    bool installed = false;
    bool permanent = false; // If true (e.g., free/msize ownership hooks), stays alive until process exit
    const char* name = "";
};

bool inline_hook_install(InlineHook& hook,
                         const char* name,
                         uintptr_t target,
                         uintptr_t detour,
                         const uint8_t* expected_prologue,
                         size_t patch_len,
                         bool permanent = false) noexcept;

// Restores original prologue bytes (MUST ONLY be called after ShutdownGate::disable_and_drain!).
bool inline_hook_uninstall(InlineHook& hook) noexcept;

} // namespace corona::host

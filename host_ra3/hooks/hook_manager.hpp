#pragma once

#include "core/base/sync_primitives.hpp"
#include "host_ra3/hooks/inline_hook.hpp"
#include <cstdint>
#include <vector>

namespace corona::host {

// ============================================================================
// LIFO Hook Lifecycle Manager
// Guarantees strict reverse-dependency teardown:
//   1. Disable each hook's seq_cst ShutdownGate & drain in-flight callers.
//   2. Uninstall non-permanent inline patches in exact LIFO order.
//   3. Never VirtualFree trampolines or null out persistent globals.
// ============================================================================
class HookManager {
public:
    static HookManager& instance() noexcept;

    bool register_and_install(InlineHook* hook,
                              base::ShutdownGate* gate,
                              const char* name,
                              uintptr_t target,
                              uintptr_t detour,
                              const uint8_t* expected_prologue,
                              size_t patch_len,
                              bool permanent = false) noexcept;

    // Drains gates and uninstalls in strict LIFO order; returns count uninstalled.
    uint32_t uninstall_all_lifo(std::vector<const char*>* out_order = nullptr) noexcept;

    uint32_t installed_count() const noexcept { return count_; }

private:
    HookManager() = default;

    static constexpr uint32_t kMaxHooks = 64;
    struct Entry {
        InlineHook* hook = nullptr;
        base::ShutdownGate* gate = nullptr;
    };

    Entry entries_[kMaxHooks]{};
    uint32_t count_ = 0;
};

} // namespace corona::host

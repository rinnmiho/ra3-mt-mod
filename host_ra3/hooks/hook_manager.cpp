#include "host_ra3/hooks/hook_manager.hpp"

namespace corona::host {

HookManager& HookManager::instance() noexcept {
    static HookManager* g_mgr = new HookManager();
    return *g_mgr;
}

bool HookManager::register_and_install(InlineHook* hook,
                                       base::ShutdownGate* gate,
                                       const char* name,
                                       uintptr_t target,
                                       uintptr_t detour,
                                       const uint8_t* expected_prologue,
                                       size_t patch_len,
                                       bool permanent) noexcept {
    if (!hook || !gate || count_ >= kMaxHooks) return false;
    if (!inline_hook_install(*hook, name, target, detour, expected_prologue, patch_len, permanent)) {
        return false;
    }
    gate->enable();
    entries_[count_++] = {hook, gate};
    return true;
}

uint32_t HookManager::uninstall_all_lifo(std::vector<const char*>* out_order) noexcept {
    uint32_t removed = 0;
    while (count_ > 0) {
        Entry e = entries_[--count_];
        if (e.gate) {
            e.gate->disable_and_drain();
        }
        if (e.hook) {
            if (out_order) {
                out_order->push_back(e.hook->name);
            }
            inline_hook_uninstall(*e.hook);
            ++removed;
        }
    }
    return removed;
}

} // namespace corona::host

#include "host_ra3/hooks/inline_hook.hpp"
#include "core/base/sync_primitives.hpp"
#include "host_ra3/loader/conflict_audit.hpp"
#include <cstring>
#include <windows.h>

namespace corona::host {

namespace {
// Process-lifetime persistent executable trampoline slab (64KB = up to 1024 trampolines, NEVER VirtualFree'd)
constexpr size_t kTrampolinePoolBytes = 64 * 1024;
constexpr size_t kTrampolineSlotBytes = 64;

base::TtasSpinLock g_pool_lock;
uint8_t* g_trampoline_pool = nullptr;
size_t g_trampoline_offset = 0;

uint8_t* alloc_trampoline_slot() noexcept {
    g_pool_lock.lock();
    if (!g_trampoline_pool) {
        g_trampoline_pool = static_cast<uint8_t*>(
            VirtualAlloc(nullptr, kTrampolinePoolBytes, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    }
    uint8_t* slot = nullptr;
    if (g_trampoline_pool && g_trampoline_offset + kTrampolineSlotBytes <= kTrampolinePoolBytes) {
        slot = g_trampoline_pool + g_trampoline_offset;
        g_trampoline_offset += kTrampolineSlotBytes;
    }
    g_pool_lock.unlock();
    return slot;
}
} // namespace

bool inline_hook_install(InlineHook& hook,
                         const char* name,
                         uintptr_t target,
                         uintptr_t detour,
                         const uint8_t* expected_prologue,
                         size_t patch_len,
                         bool permanent) noexcept {
    if (hook.installed) return true;
    if (!target || !detour || patch_len < 5 || patch_len > sizeof(hook.original_bytes)) {
        return false;
    }
    if (expected_prologue && !verify_live_prologue(target, expected_prologue, patch_len)) {
        return false;
    }

    uint8_t* tramp = alloc_trampoline_slot();
    if (!tramp) return false;

    std::memcpy(hook.original_bytes, reinterpret_cast<const void*>(target), patch_len);
    std::memcpy(tramp, hook.original_bytes, patch_len);

    // Append relative JMP back to target + patch_len
    const uintptr_t resume_va = target + patch_len;
    const uintptr_t jmp_from = reinterpret_cast<uintptr_t>(tramp + patch_len);
    const int32_t rel_back = static_cast<int32_t>(resume_va - (jmp_from + 5));
    tramp[patch_len] = 0xE9;
    std::memcpy(tramp + patch_len + 1, &rel_back, sizeof(rel_back));
    FlushInstructionCache(GetCurrentProcess(), tramp, patch_len + 5);

    // Patch target with 5-byte relative JMP + NOP padding
    uint8_t patch[16]{};
    const int32_t rel_detour = static_cast<int32_t>(detour - (target + 5));
    patch[0] = 0xE9;
    std::memcpy(patch + 1, &rel_detour, sizeof(rel_detour));
    for (size_t i = 5; i < patch_len; ++i) {
        patch[i] = 0x90;
    }

    DWORD old_prot = 0;
    if (!VirtualProtect(reinterpret_cast<LPVOID>(target), patch_len, PAGE_EXECUTE_READWRITE, &old_prot)) {
        return false;
    }
    std::memcpy(reinterpret_cast<void*>(target), patch, patch_len);
    DWORD ignored = 0;
    VirtualProtect(reinterpret_cast<LPVOID>(target), patch_len, old_prot, &ignored);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(target), patch_len);

    hook.target = target;
    hook.detour = detour;
    hook.trampoline = reinterpret_cast<uintptr_t>(tramp);
    hook.patch_len = patch_len;
    hook.installed = true;
    hook.permanent = permanent;
    hook.name = name ? name : "";
    return true;
}

bool inline_hook_uninstall(InlineHook& hook) noexcept {
    if (!hook.installed) return true;
    if (hook.permanent) {
        // Intentionally kept live until process exit (e.g., ownership-checked free/msize)
        return true;
    }
    DWORD old_prot = 0;
    if (!VirtualProtect(reinterpret_cast<LPVOID>(hook.target), hook.patch_len, PAGE_EXECUTE_READWRITE, &old_prot)) {
        return false;
    }
    std::memcpy(reinterpret_cast<void*>(hook.target), hook.original_bytes, hook.patch_len);
    DWORD ignored = 0;
    VirtualProtect(reinterpret_cast<LPVOID>(hook.target), hook.patch_len, old_prot, &ignored);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(hook.target), hook.patch_len);
    hook.installed = false;
    return true;
}

} // namespace corona::host

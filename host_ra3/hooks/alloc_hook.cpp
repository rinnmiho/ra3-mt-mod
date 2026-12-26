#include "host_ra3/hooks/alloc_hook.hpp"
#include "core/alloc/tls_slab_allocator.hpp"
#include "core/base/capacity_ledger.hpp"
#include "core/base/sync_primitives.hpp"
#include "core/telemetry/pipeline_profiler.hpp"
#include "host_ra3/hooks/hook_manager.hpp"
#include "host_ra3/loader/conflict_audit.hpp"
#include <windows.h>

namespace corona::host {

namespace {
using LiteAllocFn        = void*(__cdecl*)(size_t);
using LiteAllocAlignedFn = void*(__cdecl*)(size_t, size_t, size_t);
using LiteMsizeFn        = size_t(__cdecl*)(void*);
using LiteFreeCsFn       = int(__cdecl*)(void*, void*, size_t, LPCRITICAL_SECTION);
using EaGenFreeFn        = void(__fastcall*)(void* ecx_this, void* edx_unused, void* ptr);
using EaGenChunkSizeFn   = size_t(__fastcall*)(void* ecx_this, void* edx_unused, void* ptr, int exact);
using EaGenUsableSizeFn  = size_t(__fastcall*)(void* ecx_this, void* edx_unused, void* ptr);

// Exact verified prologues from dumpbin /disasm on ra3_1.12.game
// Note: 0x00416830 (kLiteFree) is intentionally NOT patched because BattleNet 3 NativeDll.dll (V4)
// strictly verifies its 5-byte prologue at startup and calls __fastfail (0xC0000409) if modified.
// All calls to 0x00416830 invoke 0x00A6D2A0 (kEaGenChunkSize) and 0x00A6DDE0 (kEaGenFree), which
// are permanently hooked below so 100% of TLS slab blocks are intercepted safely with zero conflict.
constexpr uint8_t kPrologue416720[8]  = {0x56, 0x57, 0x8B, 0x3D, 0x98, 0x75, 0xCD, 0x00};
constexpr uint8_t kPrologue4167A0[8]  = {0x56, 0x57, 0x8B, 0x3D, 0x98, 0x75, 0xCD, 0x00};
constexpr uint8_t kPrologue416880[5]  = {0xA1, 0x98, 0x75, 0xCD, 0x00};
constexpr uint8_t kPrologue416C70[7]  = {0x53, 0x55, 0x56, 0x8B, 0x74, 0x24, 0x1C};
constexpr uint8_t kPrologueA6DDE0[10] = {0x56, 0x57, 0x8B, 0xF9, 0x8B, 0xB7, 0xE8, 0x04, 0x00, 0x00};
constexpr uint8_t kPrologueA6D2A0[7]  = {0x56, 0x8B, 0xB1, 0xE8, 0x04, 0x00, 0x00};
constexpr uint8_t kPrologueA6D230[7]  = {0x56, 0x8B, 0xB1, 0xE8, 0x04, 0x00, 0x00};

InlineHook g_hook_alloc{};
InlineHook g_hook_alloc_aligned{};
InlineHook g_hook_msize{};
InlineHook g_hook_free_cs{};
InlineHook g_hook_ea_free{};
InlineHook g_hook_ea_chunk_size{};
InlineHook g_hook_ea_usable_size{};

base::ShutdownGate g_gate_alloc{};
base::ShutdownGate g_gate_free{};

// RA3 1.12 global EA allocator accounting counters (updated by 0x00416720/A0/830/C70/D00)
constexpr uintptr_t kAddrHeapFreeBudget = 0x00CD75A4u;
constexpr uintptr_t kAddrHeapUsedBytes  = 0x00CD75A8u;

inline void account_tls_alloc(void* ptr) noexcept {
    const LONG bsz = static_cast<LONG>(alloc::TlsSlabAllocator::instance().try_usable_size(ptr));
    if (bsz > 0) {
        InterlockedExchangeAdd(reinterpret_cast<volatile LONG*>(kAddrHeapFreeBudget), -bsz);
        InterlockedExchangeAdd(reinterpret_cast<volatile LONG*>(kAddrHeapUsedBytes), bsz);
    }
}

inline void account_tls_free(void* ptr) noexcept {
    const LONG bsz = static_cast<LONG>(alloc::TlsSlabAllocator::instance().try_usable_size(ptr));
    if (bsz > 0) {
        InterlockedExchangeAdd(reinterpret_cast<volatile LONG*>(kAddrHeapFreeBudget), bsz);
        InterlockedExchangeAdd(reinterpret_cast<volatile LONG*>(kAddrHeapUsedBytes), -bsz);
    }
}

void* __cdecl detour_lite_alloc(size_t size) {
    base::ShutdownGate::FlightGuard fg(g_gate_alloc);
    if (fg) {
        if (void* p = alloc::TlsSlabAllocator::instance().alloc(size)) {
            account_tls_alloc(p);
            return p;
        }
    }
    telemetry::PipelineProfiler::ScopedStage sc(telemetry::StageId::AllocSlowPath);
    return reinterpret_cast<LiteAllocFn>(g_hook_alloc.trampoline)(size);
}

void* __cdecl detour_lite_alloc_aligned(size_t size, size_t alignment, size_t offset) {
    base::ShutdownGate::FlightGuard fg(g_gate_alloc);
    if (fg && offset == 0) {
        if (void* p = alloc::TlsSlabAllocator::instance().alloc_aligned(size, alignment)) {
            account_tls_alloc(p);
            return p;
        }
    } else if (fg && offset != 0) {
        base::CapacityLedger::instance().record_fallback(base::FallbackEvent::AllocAlignedFallback);
    }
    telemetry::PipelineProfiler::ScopedStage sc(telemetry::StageId::AllocSlowPath);
    return reinterpret_cast<LiteAllocAlignedFn>(g_hook_alloc_aligned.trampoline)(size, alignment, offset);
}

size_t __cdecl detour_lite_msize(void* ptr) {
    if (!ptr) return 0;
    const size_t sz = alloc::TlsSlabAllocator::instance().try_usable_size(ptr);
    if (sz != 0) return sz;
    return reinterpret_cast<LiteMsizeFn>(g_hook_msize.trampoline)(ptr);
}

int __cdecl detour_lite_free_cs(void* arg0, void* ptr, size_t size, LPCRITICAL_SECTION cs) {
    if (ptr && alloc::TlsSlabAllocator::instance().owns(ptr)) {
        // Preserve exact FUN_00416c70 accounting: sub dword ptr [esi+54Ch], ebx under cs + global counters
        if (cs) {
            EnterCriticalSection(cs);
            auto* counter = reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(cs) + 0x54C);
            *counter -= static_cast<int32_t>(size);
            LeaveCriticalSection(cs);
        }
        account_tls_free(ptr);
        alloc::TlsSlabAllocator::instance().try_free(ptr);
        return static_cast<int>(size);
    }
    return reinterpret_cast<LiteFreeCsFn>(g_hook_free_cs.trampoline)(arg0, ptr, size, cs);
}

void __fastcall detour_ea_gen_free(void* ecx_this, void* edx_unused, void* ptr) {
    if (!ptr) return;
    if (alloc::TlsSlabAllocator::instance().try_free(ptr)) {
        return;
    }
    reinterpret_cast<EaGenFreeFn>(g_hook_ea_free.trampoline)(ecx_this, edx_unused, ptr);
}

size_t __fastcall detour_ea_gen_chunk_size(void* ecx_this, void* edx_unused, void* ptr, int exact) {
    if (ptr) {
        const size_t sz = alloc::TlsSlabAllocator::instance().try_usable_size(ptr);
        if (sz != 0) return sz;
    }
    return reinterpret_cast<EaGenChunkSizeFn>(g_hook_ea_chunk_size.trampoline)(ecx_this, edx_unused, ptr, exact);
}

size_t __fastcall detour_ea_gen_usable_size(void* ecx_this, void* edx_unused, void* ptr) {
    if (ptr) {
        const size_t sz = alloc::TlsSlabAllocator::instance().try_usable_size(ptr);
        if (sz != 0) return sz;
    }
    return reinterpret_cast<EaGenUsableSizeFn>(g_hook_ea_usable_size.trampoline)(ecx_this, edx_unused, ptr);
}
} // namespace

bool install_alloc_hooks(const HostConfig& cfg) noexcept {
    if (!cfg.enable_tls_allocator) {
        write_host_log(cfg.dll_dir, "INFO: TLS Slab Allocator disabled (pure-render MP-safe default; native EA allocator untouched)");
        return true;
    }

    const uint32_t max_superblocks = (cfg.slab_max_mb * 1024u) / 64u;
    if (!alloc::TlsSlabAllocator::instance().init(max_superblocks)) {
        write_host_log(cfg.dll_dir, "ERROR: TlsSlabAllocator::init failed");
        return false;
    }

    auto& mgr = HookManager::instance();
    // Install ALL free/msize/EA::GeneralAllocator hooks FIRST (permanent=true) BEFORE enabling alloc hooks!
    // Guarantees zero race where a newly allocated TLS block could reach EA::GeneralAllocator::Free (0x00A6D71C).
    bool ok = true;
    ok &= mgr.register_and_install(&g_hook_ea_free, &g_gate_free, "ea_gen_free_00A6DDE0",
        addr::kEaGenFree, reinterpret_cast<uintptr_t>(&detour_ea_gen_free),
        kPrologueA6DDE0, sizeof(kPrologueA6DDE0), true);
    ok &= mgr.register_and_install(&g_hook_ea_chunk_size, &g_gate_free, "ea_gen_chunksize_00A6D2A0",
        addr::kEaGenChunkSize, reinterpret_cast<uintptr_t>(&detour_ea_gen_chunk_size),
        kPrologueA6D2A0, sizeof(kPrologueA6D2A0), true);
    ok &= mgr.register_and_install(&g_hook_ea_usable_size, &g_gate_free, "ea_gen_usablesize_00A6D230",
        addr::kEaGenUsableSize, reinterpret_cast<uintptr_t>(&detour_ea_gen_usable_size),
        kPrologueA6D230, sizeof(kPrologueA6D230), true);
    ok &= mgr.register_and_install(&g_hook_msize, &g_gate_free, "lite_msize_00416880",
        addr::kLiteMsize, reinterpret_cast<uintptr_t>(&detour_lite_msize),
        kPrologue416880, sizeof(kPrologue416880), true);
    ok &= mgr.register_and_install(&g_hook_free_cs, &g_gate_free, "lite_free_cs_00416C70",
        addr::kLiteFreeCs, reinterpret_cast<uintptr_t>(&detour_lite_free_cs),
        kPrologue416C70, sizeof(kPrologue416C70), true);
    if (!ok) {
        write_host_log(cfg.dll_dir, "ERROR: Failed installing permanent free/msize hooks; aborting alloc hooks");
        return false;
    }

    ok &= mgr.register_and_install(&g_hook_alloc, &g_gate_alloc, "lite_alloc_00416720",
        addr::kLiteAlloc, reinterpret_cast<uintptr_t>(&detour_lite_alloc),
        kPrologue416720, sizeof(kPrologue416720), false);
    ok &= mgr.register_and_install(&g_hook_alloc_aligned, &g_gate_alloc, "lite_alloc_aligned_004167A0",
        addr::kLiteAllocAligned, reinterpret_cast<uintptr_t>(&detour_lite_alloc_aligned),
        kPrologue4167A0, sizeof(kPrologue4167A0), false);

    write_host_log(cfg.dll_dir, ok
        ? "OK: TLS Slab Allocator hooks installed (0x00416720/A0/880/C70 + 0x00A6DDE0/D2A0/D230; 0x00416830 untouched for BattleNet 3)"
        : "WARN: Partial failure installing alloc hooks");
    return ok;
}

} // namespace corona::host

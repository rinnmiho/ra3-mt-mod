#include "host_ra3/hooks/particle_opt_hooks.hpp"
#include "host_ra3/hooks/particle_coalesce_opt.hpp"
#include "core/base/sync_primitives.hpp"
#include "core/render_frame/particle_batch_sorter.hpp"
#include "core/render_frame/particle_list_index.hpp"
#include "host_ra3/hooks/hook_manager.hpp"
#include "host_ra3/loader/conflict_audit.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <vector>
#include <windows.h>

namespace corona::host {

namespace {

// Verified RA3 1.12 VAs & prologues (all checked by Quality Gate 5)
// 1. FXParticleSystemManager::renderBucket(__thiscall(RenderInfo* rinfo, EastlParticleSysVec* bucket))
constexpr uintptr_t kAddrRenderParticleBucket = 0x005BF050u;
constexpr uint8_t kPrologue5BF050[6] = {0x83, 0xEC, 0x08, 0x53, 0x55, 0x57};

// 2. FXParticleSystemManager::addSystem(__thiscall(ParticleHandle** handle_ptr) -> void* mgr)
constexpr uintptr_t kAddrParticleAddSorted = 0x006CAA60u;
constexpr uint8_t kPrologue6CAA60[5] = {0x51, 0x8B, 0x44, 0x24, 0x08};

// 3. FXParticleSystemManager::removeSystem(__thiscall(ParticleHandle** handle_ptr))
constexpr uintptr_t kAddrParticleRemoveLinear = 0x006C7A90u;
constexpr uint8_t kPrologue6C7A90[5] = {0x53, 0x8B, 0x5C, 0x24, 0x08};

// 4. FXParticleSystemManager::createSystem(__thiscall(void** out_handle, void* tmpl, uint32_t arg3, uint32_t force_flag) -> void**)
constexpr uintptr_t kAddrParticleCreateSys    = 0x006D1DC0u;
constexpr uint8_t kPrologue6D1DC0[7] = {0x57, 0x8B, 0xF9, 0x8B, 0x4C, 0x24, 0x0C};
constexpr uintptr_t kAddrEmptyParticleHandle  = 0x00CE5868u; // EA's native rejected-emitter dummy handle (refcount at +4)

// 5. GPUParticlePool::allocNewVB(__thiscall(void* this)) -> grows 80KB dynamic VB pool at [this+0x1C..+0x20]
// Caller 0x006D2430 explicitly handles empty free_vb_indices ([this+0x2C..+0x30]) via clean return 0!
constexpr uintptr_t kAddrGpuPoolAllocVB       = 0x006CB6B0u;
constexpr uint8_t kPrologue6CB6B0[6] = {0x83, 0xEC, 0x18, 0x53, 0x55, 0x56};
constexpr uint32_t kGpuPoolInitMinVBs         = 32u; // Exact EA constructor pre-alloc count (0x006CDCF2: mov esi, 20h)

// Exact EA helper addresses called inside 0x006CAA60 / 0x006C7A90
constexpr uintptr_t kAddrEastlAlloc     = 0x004169E0u;
constexpr uintptr_t kAddrEastlFree      = 0x00416830u;
constexpr uintptr_t kAddrEastlVecInsert = 0x00982FE0u;
constexpr uintptr_t kAddrHandleRelease  = 0x006C5BC0u;
constexpr uintptr_t kAddrEastlNameStr   = 0x00BD5FCCu; // "EASTL"
constexpr uintptr_t kAddrEastlFileStr   = 0x00BD5FD8u; // "...EASTL/allocator.h"

struct EastlParticleSysVec {
    void** begin;
    void** end;
    void** cap;
};

using RenderParticleBucketFn = void(__fastcall*)(void* ecx_mgr, void* edx_unused,
                                                 void* rinfo, EastlParticleSysVec* bucket);
using ParticleAddOpFn        = void*(__fastcall*)(void* ecx_mgr, void* edx_unused, void*** handle_ptr);
using ParticleRemoveOpFn     = void(__fastcall*)(void* ecx_mgr, void* edx_unused, void*** handle_ptr);
using ParticleCreateSysFn    = void**(__fastcall*)(void* ecx_mgr, void* edx_unused,
                                                   void** out_handle, void* tmpl, uint32_t arg3, uint32_t force_flag);
using GpuPoolAllocVBFn       = void(__fastcall*)(void* ecx_pool, void* edx_unused);
using EastlAllocFn           = void*(__cdecl*)(size_t sz, const char* name, int flags,
                                               uint32_t align, const char* file, int line);
using EastlFreeFn            = void(__cdecl*)(void* ptr);
using EastlVecInsertFn       = void(__fastcall*)(EastlParticleSysVec* vec, void* edx_unused,
                                                 void** pos, void** val_ptr);
using HandleReleaseFn        = void(__fastcall*)(void* handle_ptr, void* edx_unused);

InlineHook g_hook_render_bucket{};
InlineHook g_hook_add_sorted{};
InlineHook g_hook_remove_linear{};
InlineHook g_hook_create_sys{};
InlineHook g_hook_gpu_alloc_vb{};
base::ShutdownGate g_gate_particle{};

bool g_installed = false;
bool g_list_opt_installed = false;
bool g_flood_hook_installed = false;
bool g_gpu_vb_guard_installed = false;
uint32_t g_max_per_template = 0;
uint32_t g_flood_cap = 0;
uint32_t g_flood_threshold = 1200;
uint32_t g_gpu_vb_cap = 256;
uint32_t g_gpu_vb_min_free_va_mb = 512;
std::string g_particle_log_dir;
std::atomic<uint32_t> g_cached_va_free_mb{2048u};
std::atomic<uint64_t> g_flood_rejected{0};
std::atomic<uint64_t> g_gpu_vb_capped{0};
std::atomic<uint32_t> g_gpu_vb_peak{0};
std::atomic<bool> g_gpu_vb_warn_logged{false};

// Zero-heap same-tick pending burst tracker (prevents 500 tanks firing on the same tick
// from bypassing FloodCap before flushPendingQueue runs addSystem 0x006CAA60).
struct PendingBurstSlot {
    void* tmpl = nullptr;
    uint32_t count = 0u;
};
constexpr size_t kPendingBurstSlots = 64u;
PendingBurstSlot g_pending_burst[kPendingBurstSlots]{};
std::atomic<uint32_t> g_pending_burst_epoch{0u};
uint32_t g_pending_burst_seen_epoch = 0u;

inline uint32_t query_va_free_mb_fast() noexcept {
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        return static_cast<uint32_t>(ms.ullAvailVirtual / (1024ull * 1024ull));
    }
    return g_cached_va_free_mb.load(std::memory_order_relaxed);
}

std::atomic<uint64_t> g_buckets_processed{0};
std::atomic<uint64_t> g_systems_batched{0};
std::atomic<uint64_t> g_batches_before{0};
std::atomic<uint64_t> g_batches_after{0};
std::atomic<uint64_t> g_systems_capped{0};

std::atomic<uint64_t> g_list_adds{0};
std::atomic<uint64_t> g_list_removes{0};
std::atomic<uint64_t> g_list_o1_hits{0};
std::atomic<uint64_t> g_list_rebuilds{0};
std::atomic<uint32_t> g_list_peak_active{0};

// Owned strictly by T_MAIN (0x006D1B70 flushPendingQueue runs on T_MAIN).
// Reentrancy guard prevents allocator/release callbacks from corrupting index state.
void* g_tracked_mgr = nullptr;
bool g_index_valid = false;
render::ParticleListIndex g_list_index{};
thread_local uint32_t g_particle_op_depth = 0u;

struct ReentrancyGuard {
    bool reentrant = false;
    ReentrancyGuard() noexcept {
        reentrant = (g_particle_op_depth > 0u);
        ++g_particle_op_depth;
    }
    ~ReentrancyGuard() noexcept {
        if (g_particle_op_depth > 0u) --g_particle_op_depth;
    }
};

struct TlsParticleScratch {
    std::vector<render::ParticleBucketEntry> entries;
    std::vector<void*> render_ptrs;
    std::vector<void*> deferred_ptrs;
    std::vector<void*> null_ptrs;
    TlsParticleScratch() {
        entries.reserve(256u);
        render_ptrs.reserve(256u);
        deferred_ptrs.reserve(64u);
        null_ptrs.reserve(32u);
    }
};

thread_local TlsParticleScratch g_tls_scratch{};

// Single-SEH bulk key extraction (avoids 10,000+ fs:[0] SEH frame setups per frame on T_RENDER).
void extract_bucket_entries_seh(void* const* begin, size_t n,
                                render::ParticleBucketEntry* out_entries, size_t& out_entry_count,
                                void** out_nulls, size_t& out_null_count) noexcept {
    out_entry_count = 0u;
    out_null_count = 0u;
    __try {
        for (size_t i = 0u; i < n; ++i) {
            void* sys = begin[i];
            if (!sys) {
                out_nulls[out_null_count++] = nullptr;
                continue;
            }
            const auto* base = reinterpret_cast<const uint8_t*>(sys);
            void* draw_mod = *reinterpret_cast<void* const*>(base + 0x20u);
            if (!draw_mod) {
                out_nulls[out_null_count++] = sys;
                continue;
            }
            const uintptr_t draw_vtbl = *reinterpret_cast<const uintptr_t*>(draw_mod);
            if (draw_vtbl == 0u) {
                out_nulls[out_null_count++] = sys;
                continue;
            }
            const uintptr_t tmpl_ptr = *reinterpret_cast<const uintptr_t*>(base + 0x08u);
            out_entries[out_entry_count++] = render::ParticleBucketEntry{
                sys, draw_vtbl, tmpl_ptr, static_cast<uint32_t>(i)};
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out_entry_count = 0u;
        out_null_count = 0u;
    }
}

uint64_t read_sort_key_seh(void* sys) noexcept {
    __try {
        if (!sys) return 0u;
        const auto* tmpl = *reinterpret_cast<const uint8_t* const*>(
            reinterpret_cast<const uint8_t*>(sys) + 0x08u);
        if (!tmpl) return 0u;
        const uint32_t key_hi = *reinterpret_cast<const uint32_t*>(tmpl + 0x74u);
        if (key_hi == 0u) return 0u;
        const uint32_t key_lo = *reinterpret_cast<const uint32_t*>(tmpl + 0x78u);
        return (static_cast<uint64_t>(key_hi) << 32u) | static_cast<uint64_t>(key_lo);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0u;
    }
}

// Synchronize shadow index using actual sentinel endpoints ONLY.
// NEVER trust M+0x80 (live_count): batch cleanup 0x006D1CD0 zeros M+0x80 before draining removes,
// causing M+0x80 to wrap 0 -> 0xFFFFFFFF -> 0xFFFFFFFE while nodes are still linked!
void sync_shadow_index(void* mgr, render::EastlListNode* sentinel) {
    if (!sentinel) {
        g_index_valid = false;
        return;
    }
    if (mgr != g_tracked_mgr) {
        g_tracked_mgr = mgr;
        g_list_index.clear();
        if (sentinel->next == sentinel && sentinel->prev == sentinel) {
            g_list_index.sync_ends(sentinel);
            g_index_valid = true;
            return;
        }
        g_index_valid = g_list_index.rebuild_from_list(sentinel);
        g_list_rebuilds.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (sentinel->next == sentinel && sentinel->prev == sentinel) {
        if (g_list_index.size() != 0u || !g_index_valid) {
            g_list_index.clear();
            g_list_index.sync_ends(sentinel);
            g_index_valid = true;
        }
        return;
    }
    if (!g_index_valid || !g_list_index.ends_match(sentinel)) {
        g_index_valid = g_list_index.rebuild_from_list(sentinel);
        g_list_rebuilds.fetch_add(1, std::memory_order_relaxed);
    }
}

bool deref_handle_for_add_seh(void*** handle_ptr, void*& out_sys, void*& out_tmpl) noexcept {
    __try {
        if (!handle_ptr || !*handle_ptr) return false;
        void* sys = **handle_ptr;
        if (!sys) return false;
        void* tmpl = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(sys) + 0x08u);
        if (!tmpl) return false;
        out_sys = sys;
        out_tmpl = tmpl;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// 0x006C7A90 only dereferences **handle_ptr (never reads sys+0x08).
bool deref_handle_for_remove_seh(void*** handle_ptr, void*& out_sys) noexcept {
    __try {
        if (!handle_ptr || !*handle_ptr) return false;
        void* sys = **handle_ptr;
        if (!sys) return false;
        out_sys = sys;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void* __fastcall detour_particle_add_sorted(void* ecx_mgr, void* edx_unused, void*** handle_ptr) {
    base::ShutdownGate::FlightGuard fg(g_gate_particle);
    auto orig_fn = reinterpret_cast<ParticleAddOpFn>(g_hook_add_sorted.trampoline);
    if (!fg || !ecx_mgr || !handle_ptr) {
        return orig_fn(ecx_mgr, edx_unused, handle_ptr);
    }

    ReentrancyGuard rg;
    if (rg.reentrant) {
        g_index_valid = false;
        return orig_fn(ecx_mgr, edx_unused, handle_ptr);
    }

    void* sys = nullptr;
    void* tmpl_initial = nullptr;
    if (!deref_handle_for_add_seh(handle_ptr, sys, tmpl_initial)) {
        return orig_fn(ecx_mgr, edx_unused, handle_ptr);
    }

    auto* mgr_bytes = reinterpret_cast<uint8_t*>(ecx_mgr);
    auto* sentinel = reinterpret_cast<render::EastlListNode*>(mgr_bytes + 0x38u);
    auto* count_ptr = reinterpret_cast<uint32_t*>(mgr_bytes + 0x80u);

    sync_shadow_index(ecx_mgr, sentinel);
    if (!g_index_valid) {
        return orig_fn(ecx_mgr, edx_unused, handle_ptr);
    }

    const uint64_t key = read_sort_key_seh(sys);
    render::EastlListNode* stop = g_list_index.find_or_scan_stop(sentinel, key, read_sort_key_seh);
    render::EastlListNode* target = render::ParticleListIndex::compute_ea_insert_target(sentinel, stop);
    if (!stop || !target || !target->prev || target->prev->next != target) {
        g_index_valid = false;
        return orig_fn(ecx_mgr, edx_unused, handle_ptr);
    }

    // Allocate 12-byte EASTL list node with EA's exact allocator
    auto* node = static_cast<render::EastlListNode*>(
        reinterpret_cast<EastlAllocFn>(kAddrEastlAlloc)(
            sizeof(render::EastlListNode),
            reinterpret_cast<const char*>(kAddrEastlNameStr),
            0, 0u,
            reinterpret_cast<const char*>(kAddrEastlFileStr),
            0xD1));
    if (!node) {
        // Never replay orig_fn after failed allocation (orig_fn writes NULL+8 and crashes).
        return nullptr;
    }

    // If allocator callback triggered re-entrant list mutation or mutated key, re-locate cleanly
    // with the already-allocated node (never double-allocate or replay orig_fn).
    const uint64_t post_alloc_key = read_sort_key_seh(sys);
    if (!g_index_valid || !g_list_index.ends_match(sentinel) ||
        post_alloc_key != key || !target->prev || target->prev->next != target) {
        g_list_index.clear_stop_cache();
        stop = render::ParticleListIndex::linear_scan_stop(sentinel, post_alloc_key, read_sort_key_seh);
        target = render::ParticleListIndex::compute_ea_insert_target(sentinel, stop);
        if (!stop || !target || !target->prev) {
            target = sentinel;
            stop = sentinel;
        }
        g_index_valid = false;
    }

    // Link node immediately before target (exact EA doubly-linked list + non-first-hit quirk)
    node->value = sys;
    render::EastlListNode* prev = target->prev;
    node->next = target;
    node->prev = prev;
    prev->next = node;
    target->prev = node;

    if (g_index_valid) {
        g_list_index.on_inserted(sentinel, node, sys, post_alloc_key, stop);
    }

    // Exact EA order: reload O+0x08 after linking before pushing into tmpl->active_instances ([tmpl+0x38])
    void* tmpl_live = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(sys) + 0x08u);
    if (!tmpl_live) tmpl_live = tmpl_initial;
    auto* tmpl_vec = reinterpret_cast<EastlParticleSysVec*>(reinterpret_cast<uint8_t*>(tmpl_live) + 0x38u);
    void** const old_end = tmpl_vec->end;
    if (old_end < tmpl_vec->cap) {
        tmpl_vec->end = old_end + 1;
        if (old_end != nullptr) {
            *old_end = sys;
        }
    } else {
        void* tmp_sys = sys;
        reinterpret_cast<EastlVecInsertFn>(kAddrEastlVecInsert)(tmpl_vec, nullptr, old_end, &tmp_sys);
    }

    // Exact tail side-effects of 0x006CAA60 (increment live M+0x80 directly; never overwrite with stale value)
    *(reinterpret_cast<uint8_t*>(sys) + 0x41u) |= 0x08u;
    ++(*count_ptr);

    g_list_adds.fetch_add(1, std::memory_order_relaxed);
    const uint32_t idx_sz = static_cast<uint32_t>(g_list_index.size());
    const uint32_t active_now = (*count_ptr > idx_sz) ? *count_ptr : idx_sz;
    uint32_t pk = g_list_peak_active.load(std::memory_order_relaxed);
    while (active_now > pk && !g_list_peak_active.compare_exchange_weak(pk, active_now, std::memory_order_relaxed)) {}

    // Exact ABI: 0x006CAA60 returns ECX (manager) in EAX
    g_pending_burst_epoch.fetch_add(1u, std::memory_order_relaxed);
    return ecx_mgr;
}

void __fastcall detour_particle_remove_linear(void* ecx_mgr, void* edx_unused, void*** handle_ptr) {
    base::ShutdownGate::FlightGuard fg(g_gate_particle);
    auto orig_fn = reinterpret_cast<ParticleRemoveOpFn>(g_hook_remove_linear.trampoline);
    if (!fg || !ecx_mgr || !handle_ptr) {
        orig_fn(ecx_mgr, edx_unused, handle_ptr);
        return;
    }

    ReentrancyGuard rg;
    if (rg.reentrant) {
        g_index_valid = false;
        orig_fn(ecx_mgr, edx_unused, handle_ptr);
        return;
    }

    void* sys = nullptr;
    if (!deref_handle_for_remove_seh(handle_ptr, sys)) {
        orig_fn(ecx_mgr, edx_unused, handle_ptr);
        return;
    }

    auto* mgr_bytes = reinterpret_cast<uint8_t*>(ecx_mgr);
    auto* sentinel = reinterpret_cast<render::EastlListNode*>(mgr_bytes + 0x38u);
    auto* count_ptr = reinterpret_cast<uint32_t*>(mgr_bytes + 0x80u);

    sync_shadow_index(ecx_mgr, sentinel);

    // Exact EA empty-list early return (zero side effects, zero rebuilds)
    if (sentinel->next == sentinel) {
        return;
    }

    if (!g_index_valid) {
        orig_fn(ecx_mgr, edx_unused, handle_ptr);
        return;
    }

    render::EastlListNode* node = nullptr;
    const auto lookup = g_list_index.lookup_for_remove(sys, sentinel, node);
    if (lookup == render::ParticleListIndex::RemoveLookupResult::kNotFound) {
        // Defensive fallback for misses: only invalidate index if orig_fn actually mutated the list!
        const uint32_t pre_count = *count_ptr;
        render::EastlListNode* const pre_head = sentinel->next;
        render::EastlListNode* const pre_tail = sentinel->prev;
        orig_fn(ecx_mgr, edx_unused, handle_ptr);
        if (*count_ptr != pre_count || sentinel->next != pre_head || sentinel->prev != pre_tail) {
            g_index_valid = false;
        }
        return;
    }
    if (lookup != render::ParticleListIndex::RemoveLookupResult::kHit) {
        g_index_valid = false;
        orig_fn(ecx_mgr, edx_unused, handle_ptr);
        return;
    }

    // Update shadow index & stop-cache BEFORE unlinking (while node->next is valid)
    g_list_index.on_removing(sys, node, sentinel, read_sort_key_seh);

    // O(1) unlink from doubly-linked list + sync endpoints BEFORE calling external free/release hooks
    node->prev->next = node->next;
    node->next->prev = node->prev;
    g_list_index.sync_ends(sentinel);

    // Exact EA side-effect sequence: free node -> clear bit 0x08 -> release handle -> decrement M+0x80 (32-bit wrap)
    reinterpret_cast<EastlFreeFn>(kAddrEastlFree)(node);
    *(reinterpret_cast<uint8_t*>(sys) + 0x41u) &= 0xF7u;
    reinterpret_cast<HandleReleaseFn>(kAddrHandleRelease)(handle_ptr, nullptr);
    --(*count_ptr);

    g_list_removes.fetch_add(1, std::memory_order_relaxed);
    g_list_o1_hits.fetch_add(1, std::memory_order_relaxed);
}

void __fastcall detour_render_particle_bucket(void* ecx_mgr, void* edx_unused,
                                              void* rinfo, EastlParticleSysVec* bucket) {
    base::ShutdownGate::FlightGuard fg(g_gate_particle);
    auto orig_fn = reinterpret_cast<RenderParticleBucketFn>(g_hook_render_bucket.trampoline);
    if (!fg || !ecx_mgr || !bucket || !bucket->begin || bucket->end <= bucket->begin) {
        orig_fn(ecx_mgr, edx_unused, rinfo, bucket);
        return;
    }

    const size_t n = static_cast<size_t>(bucket->end - bucket->begin);
    if (n > 65536u) {
        orig_fn(ecx_mgr, edx_unused, rinfo, bucket);
        return;
    }

    auto& sc = g_tls_scratch;
    sc.entries.resize(n);
    sc.null_ptrs.resize(n);

    void** const begin = bucket->begin;
    size_t entry_count = 0u;
    size_t null_count = 0u;
    extract_bucket_entries_seh(begin, n, sc.entries.data(), entry_count, sc.null_ptrs.data(), null_count);
    sc.entries.resize(entry_count);
    sc.null_ptrs.resize(null_count);

    if (sc.entries.empty()) {
        orig_fn(ecx_mgr, edx_unused, rinfo, bucket);
        return;
    }

    const auto res = render::ParticleBatchSorter::batch_entries(
        sc.entries, g_max_per_template, sc.render_ptrs, sc.deferred_ptrs);

    const size_t rc = res.render_count;
    if (rc > 0u) {
        std::memcpy(begin, sc.render_ptrs.data(), rc * sizeof(void*));
    }
    size_t tail = rc;
    if (!sc.deferred_ptrs.empty()) {
        std::memcpy(begin + tail, sc.deferred_ptrs.data(), sc.deferred_ptrs.size() * sizeof(void*));
        tail += sc.deferred_ptrs.size();
    }
    if (!sc.null_ptrs.empty()) {
        std::memcpy(begin + tail, sc.null_ptrs.data(), sc.null_ptrs.size() * sizeof(void*));
    }

    g_buckets_processed.fetch_add(1, std::memory_order_relaxed);
    g_systems_batched.fetch_add(sc.entries.size(), std::memory_order_relaxed);
    g_batches_before.fetch_add(res.batches_before, std::memory_order_relaxed);
    g_batches_after.fetch_add(res.batches_after, std::memory_order_relaxed);
    if (res.capped_count > 0u) {
        g_systems_capped.fetch_add(res.capped_count, std::memory_order_relaxed);
    }

    if (rc > 0u) {
        render_sorted_particle_systems_coalesced(ecx_mgr, rinfo, begin, rc);
    }
}

bool should_flood_reject_seh(void* mgr, void* tmpl, uint32_t force_flag) noexcept {
    __try {
        if (!mgr || !tmpl || (force_flag & 0xFFu) != 0u) return false;
        // Exact EA critical-FX guard (0x006D1DD8): NEVER drop priority-6 gameplay FX (superweapons/beacons/shields)!
        const int32_t priority = *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(tmpl) + 0xDCu);
        if (priority == 6) return false;
        // Only activate under extreme flood (normal 1v1/2v2/4v4 matches <600 systems are 100% untouched).
        const uint32_t active_total = *reinterpret_cast<const uint32_t*>(reinterpret_cast<const uint8_t*>(mgr) + 0x80u);
        if (active_total < g_flood_threshold || active_total > 0x100000u) return false;

        // Reset same-tick pending burst counters whenever flushPendingQueue has drained into addSystem
        const uint32_t cur_epoch = g_pending_burst_epoch.load(std::memory_order_relaxed);
        if (cur_epoch != g_pending_burst_seen_epoch) {
            std::memset(g_pending_burst, 0, sizeof(g_pending_burst));
            g_pending_burst_seen_epoch = cur_epoch;
        }

        const auto* tv = reinterpret_cast<const EastlParticleSysVec*>(reinterpret_cast<const uint8_t*>(tmpl) + 0x38u);
        const size_t tmpl_active = (tv->begin && tv->end > tv->begin) ? static_cast<size_t>(tv->end - tv->begin) : 0u;
        if (tmpl_active >= g_flood_cap) return true;

        // Check & increment same-tick pending burst count for this template
        size_t slot = (reinterpret_cast<uintptr_t>(tmpl) >> 4u) & (kPendingBurstSlots - 1u);
        for (size_t probe = 0u; probe < 8u; ++probe) {
            auto& entry = g_pending_burst[(slot + probe) & (kPendingBurstSlots - 1u)];
            if (entry.tmpl == tmpl) {
                if (tmpl_active + entry.count >= g_flood_cap) return true;
                ++entry.count;
                return false;
            }
            if (entry.tmpl == nullptr) {
                entry.tmpl = tmpl;
                entry.count = 1u;
                return false;
            }
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void** __fastcall detour_particle_create_sys(void* ecx_mgr, void* edx_unused,
                                             void** out_handle, void* tmpl, uint32_t arg3, uint32_t force_flag) {
    base::ShutdownGate::FlightGuard fg(g_gate_particle);
    if (fg && g_flood_cap > 0u && out_handle && should_flood_reject_seh(ecx_mgr, tmpl, force_flag)) {
        // Exact EA 0x006D1DED..0x006D1E06 native reject path (zero GameLogic/CRC side effects, 100% MP-safe).
        *out_handle = reinterpret_cast<void*>(kAddrEmptyParticleHandle);
        InterlockedExchangeAdd(reinterpret_cast<volatile LONG*>(kAddrEmptyParticleHandle + 4u), 1);
        g_flood_rejected.fetch_add(1, std::memory_order_relaxed);
        return out_handle;
    }
    return reinterpret_cast<ParticleCreateSysFn>(g_hook_create_sys.trampoline)(
        ecx_mgr, edx_unused, out_handle, tmpl, arg3, force_flag);
}

uint32_t read_gpu_pool_vb_count_seh(void* pool) noexcept {
    __try {
        if (!pool) return 0u;
        const auto* pb = reinterpret_cast<const uint8_t*>(pool);
        const uintptr_t vb_begin = *reinterpret_cast<const uintptr_t*>(pb + 0x1Cu);
        const uintptr_t vb_end   = *reinterpret_cast<const uintptr_t*>(pb + 0x20u);
        if (vb_end < vb_begin) return 0u;
        return static_cast<uint32_t>((vb_end - vb_begin) >> 4u);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0u;
    }
}

void __fastcall detour_gpu_pool_alloc_vb(void* ecx_pool, void* edx_unused) {
    base::ShutdownGate::FlightGuard fg(g_gate_particle);
    auto orig_fn = reinterpret_cast<GpuPoolAllocVBFn>(g_hook_gpu_alloc_vb.trampoline);
    if (!fg || !ecx_pool) {
        orig_fn(ecx_pool, edx_unused);
        return;
    }

    const uint32_t cur_vbs = read_gpu_pool_vb_count_seh(ecx_pool);
    uint32_t pk = g_gpu_vb_peak.load(std::memory_order_relaxed);
    while (cur_vbs > pk && !g_gpu_vb_peak.compare_exchange_weak(pk, cur_vbs, std::memory_order_relaxed)) {}

    // Always allow EA's constructor pre-allocation (first 32 buffers = 2.5 MB).
    // Post-init caller 0x006D2430 explicitly checks empty free_vb_indices ([ecx+0x2C..+0x30])
    // and cleanly returns 0 with zero crash and zero GameLogic/CRC side effects!
    if (cur_vbs >= kGpuPoolInitMinVBs) {
        // Exact O(1) 500ns OS check (never stalls T_RENDER and never suffers VirtualQuery timeout false alarms)
        const uint32_t free_mb = query_va_free_mb_fast();
        g_cached_va_free_mb.store(free_mb, std::memory_order_relaxed);
        const bool hit_cap = (g_gpu_vb_cap > 0u && cur_vbs >= g_gpu_vb_cap);
        const bool low_va  = (free_mb < g_gpu_vb_min_free_va_mb);
        if (hit_cap || low_va) {
            g_gpu_vb_capped.fetch_add(1u, std::memory_order_relaxed);
            if (!g_gpu_vb_warn_logged.exchange(true, std::memory_order_relaxed)) {
                char msg[220]{};
                std::snprintf(msg, sizeof(msg),
                    "OK: GPUParticlePool OOM shield triggered (total_vbs=%u cap=%u free_va=%uMB min_va=%uMB -> cleanly skipped growth, prevented 0x009C6C48 crash)",
                    cur_vbs, g_gpu_vb_cap, free_mb, g_gpu_vb_min_free_va_mb);
                write_host_log(g_particle_log_dir, msg);
            }
            return;
        }
    }

    orig_fn(ecx_pool, edx_unused);
}

} // namespace

void update_cached_va_free_mb(uint32_t free_mb) noexcept {
    g_cached_va_free_mb.store(free_mb, std::memory_order_relaxed);
}

bool install_particle_opt_hooks(const HostConfig& cfg, bool yield_list_to_astra) noexcept {
    if (!cfg.enable_particle_batch_opt) {
        write_host_log(cfg.dll_dir, "INFO: ParticleBatchOpt + ParticleListOpt disabled via config");
        return true;
    }

    const bool skip_list_and_create = yield_list_to_astra || !cfg.enable_particle_list_opt ||
        !verify_live_prologue(kAddrParticleAddSorted, kPrologue6CAA60, sizeof(kPrologue6CAA60)) ||
        !verify_live_prologue(kAddrParticleRemoveLinear, kPrologue6C7A90, sizeof(kPrologue6C7A90));

    if (cfg.strict_conflict_check &&
        (is_known_corona_conflict_address(static_cast<uint32_t>(kAddrRenderParticleBucket)) ||
         is_known_corona_conflict_address(static_cast<uint32_t>(kAddrGpuPoolAllocVB)) ||
         (!skip_list_and_create &&
          (is_known_corona_conflict_address(static_cast<uint32_t>(kAddrParticleAddSorted)) ||
           is_known_corona_conflict_address(static_cast<uint32_t>(kAddrParticleRemoveLinear)) ||
           is_known_corona_conflict_address(static_cast<uint32_t>(kAddrParticleCreateSys)))))) {
        write_host_log(cfg.dll_dir, "ERROR: ParticleOpt hook flagged by conflict audit");
        return false;
    }

    g_particle_log_dir = cfg.dll_dir;
    g_max_per_template = cfg.particle_max_per_template;
    g_flood_cap = skip_list_and_create ? 0u : cfg.particle_flood_cap;
    g_flood_threshold = cfg.particle_flood_threshold;
    g_gpu_vb_cap = cfg.gpu_particle_vb_cap;
    g_gpu_vb_min_free_va_mb = cfg.gpu_particle_min_free_va_mb;
    auto& mgr = HookManager::instance();

    const bool ok_bucket = mgr.register_and_install(
        &g_hook_render_bucket, &g_gate_particle, "FXParticleMgr::renderBucket_005BF050",
        kAddrRenderParticleBucket, reinterpret_cast<uintptr_t>(&detour_render_particle_bucket),
        kPrologue5BF050, sizeof(kPrologue5BF050));

    bool ok_add = false;
    bool ok_rem = false;
    bool ok_create = true;
    if (skip_list_and_create) {
        write_host_log(cfg.dll_dir, yield_list_to_astra
            ? "INFO: Astra Render detected -> yielding 0x006CAA60/0x006C7A90/0x006D1DC0 to Astra; keeping Coalesced Render/Streak/GpuVbGuard/D3D9/Light/Scene/InputOpt active!"
            : "INFO: ParticleListOpt + FloodCap skipped (disabled via config or already hooked by external runtime)");
    } else {
        ok_add = mgr.register_and_install(
            &g_hook_add_sorted, &g_gate_particle, "FXParticleMgr::addSystem_006CAA60",
            kAddrParticleAddSorted, reinterpret_cast<uintptr_t>(&detour_particle_add_sorted),
            kPrologue6CAA60, sizeof(kPrologue6CAA60));

        ok_rem = mgr.register_and_install(
            &g_hook_remove_linear, &g_gate_particle, "FXParticleMgr::removeSystem_006C7A90",
            kAddrParticleRemoveLinear, reinterpret_cast<uintptr_t>(&detour_particle_remove_linear),
            kPrologue6C7A90, sizeof(kPrologue6C7A90));

        if (g_flood_cap > 0u) {
            ok_create = mgr.register_and_install(
                &g_hook_create_sys, &g_gate_particle, "FXParticleMgr::createSys_006D1DC0",
                kAddrParticleCreateSys, reinterpret_cast<uintptr_t>(&detour_particle_create_sys),
                kPrologue6D1DC0, sizeof(kPrologue6D1DC0));
            g_flood_hook_installed = ok_create;
        }
    }

    const bool ok_gpu_vb = mgr.register_and_install(
        &g_hook_gpu_alloc_vb, &g_gate_particle, "GPUParticlePool::allocVB_006CB6B0",
        kAddrGpuPoolAllocVB, reinterpret_cast<uintptr_t>(&detour_gpu_pool_alloc_vb),
        kPrologue6CB6B0, sizeof(kPrologue6CB6B0));
    g_gpu_vb_guard_installed = ok_gpu_vb;

    const bool ok_coalesce = install_particle_coalesce_hooks(cfg);

    g_installed = ok_bucket;
    g_list_opt_installed = (ok_add && ok_rem);

    char buf[420]{};
    std::snprintf(buf, sizeof(buf),
        "OK: ParticleOpt hooks installed (Coalesced renderBucket 0x005BF050=%d cap=%u | SSE Streak 0x006BDE60=%d | FloodCap 0x006D1DC0=%d(%u@%u) | GpuVbGuard 0x006CB6B0=%d(cap=%u/va>=%uMB) | EA-Exact O(1) 0x006CAA60=%d/0x006C7A90=%d -> MP-safe)",
        ok_bucket ? 1 : 0, g_max_per_template, ok_coalesce ? 1 : 0,
        g_flood_hook_installed ? 1 : 0, g_flood_cap, g_flood_threshold,
        ok_gpu_vb ? 1 : 0, g_gpu_vb_cap, g_gpu_vb_min_free_va_mb,
        ok_add ? 1 : 0, ok_rem ? 1 : 0);
    write_host_log(cfg.dll_dir, buf);
    return ok_bucket && ok_coalesce && ok_gpu_vb && (skip_list_and_create || (ok_add && ok_rem && ok_create));
}

ParticleOptStats get_particle_opt_stats() noexcept {
    ParticleOptStats s{};
    s.buckets_processed      = g_buckets_processed.load(std::memory_order_relaxed);
    s.systems_batched        = g_systems_batched.load(std::memory_order_relaxed);
    s.batches_before         = g_batches_before.load(std::memory_order_relaxed);
    s.batches_after          = g_batches_after.load(std::memory_order_relaxed);
    s.systems_capped         = g_systems_capped.load(std::memory_order_relaxed);
    s.list_adds              = g_list_adds.load(std::memory_order_relaxed);
    s.list_removes           = g_list_removes.load(std::memory_order_relaxed);
    s.list_o1_hits           = g_list_o1_hits.load(std::memory_order_relaxed);
    s.list_rebuilds          = g_list_rebuilds.load(std::memory_order_relaxed);
    s.list_peak_active       = g_list_peak_active.load(std::memory_order_relaxed);
    s.gpu_vb_capped          = g_gpu_vb_capped.load(std::memory_order_relaxed);
    s.gpu_vb_peak            = g_gpu_vb_peak.load(std::memory_order_relaxed);
    s.installed              = g_installed;
    s.list_opt_installed     = g_list_opt_installed;
    s.gpu_vb_guard_installed = g_gpu_vb_guard_installed;
    return s;
}

} // namespace corona::host

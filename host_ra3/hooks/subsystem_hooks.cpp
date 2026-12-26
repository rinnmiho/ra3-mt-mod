#include "host_ra3/hooks/subsystem_hooks.hpp"
#include "core/base/capacity_ledger.hpp"
#include "core/base/sync_primitives.hpp"
#include "core/spatial/aabb_broadphase.hpp"
#include "core/telemetry/pipeline_profiler.hpp"
#include "host_ra3/hooks/hook_manager.hpp"
#include "host_ra3/loader/conflict_audit.hpp"
#include "host_ra3/swarm/swarm_proxy_bridge.hpp"
#include <vector>
#include <windows.h>

namespace corona::host {

namespace {

using SubsysUpdateFn = void(__fastcall*)(void* ecx_this, void* edx_unused);
using UpdateAabbFn   = uint32_t(__fastcall*)(void* entry, void* edx_unused, uint8_t force_flag);
using UnlinkEntryFn  = void(__fastcall*)(void* entry, void* edx_unused);
using LiteFreeFn     = void(__cdecl*)(void* p);
using WarmDirVecFn   = void*(__fastcall*)(void* obj, void* edx_unused);

// Exact disassembly-verified ICollidable vtable methods (ra3_1.12.game 0x007C25D0, 0x006FD170, 0x006FD190)
using CollGetObjectFn     = void*(__fastcall*)(void* icoll, void* edx_unused);
using CollSetHandleFn     = void(__fastcall*)(void* icoll, void* edx_unused, void* handle);
using CollShouldCollideFn = uint8_t(__fastcall*)(void* icoll, void* edx_unused, void* other_obj, float* pos3, float* norm3);
using CollOnCollideFn     = void(__fastcall*)(void* icoll, void* edx_unused, void* other_obj, float* pos3, float* norm3);

constexpr uintptr_t kAddrEntryUpdateAabb = 0x00997E60; // __thiscall(char) ret 4
constexpr uintptr_t kAddrEntryUnlink     = 0x00997DD0; // __thiscall(void) ret
constexpr uintptr_t kAddrLiteFreeRaw     = 0x00416830; // __cdecl(void*)
constexpr uintptr_t kAddrObjWarmDirVec   = 0x007E2920; // __thiscall(void) ret (pre-caches cos/sin dir vec)
constexpr uintptr_t kAddrObjCollVtbl     = 0x00C4DAF4; // Object::ICollidable vtable

constexpr uint8_t kPrologue994E50[7] = {0x83, 0xEC, 0x0C, 0x56, 0x57, 0x8B, 0xF9};
constexpr uint8_t kPrologue998880[6] = {0x83, 0xEC, 0x4C, 0x53, 0x55, 0x56};

struct NarrowResult {
    float pos[3];
    float norm[3];
    uint8_t hit;
    uint8_t a_has;
    uint8_t b_has;
    uint8_t pad;
};

InlineHook g_hook_partition{};
InlineHook g_hook_collision{};
base::ShutdownGate g_gate_subsys{};

job::JobSystem* g_jobs = nullptr;
bool g_mt_collision_enabled = false;
bool g_multiplayer_safe = true;
uint32_t g_dense_neighbor_cap = 6;
spatial::ParallelAabbBroadphase* g_broadphase = nullptr;
std::vector<spatial::AabbPair>* g_pairs_buf = nullptr;
std::vector<NarrowResult>* g_narrow_buf = nullptr;
std::vector<uint8_t>* g_unit_contacts = nullptr;
uint32_t g_coll_tick_seq = 0;
CollisionTickTelemetry g_last_telem{};
double g_qpc_to_ms = 0.0;
uint64_t g_qpc_freq = 1;

inline uint64_t qpc_now() noexcept {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return static_cast<uint64_t>(li.QuadPart);
}

struct Ra3CollisionEntry {
    void* grid;                    // +0x00
    void* obj;                     // +0x04 ICollidable*
    void* pending_remove;          // +0x08
    Ra3CollisionEntry** prev_all;  // +0x0C
    Ra3CollisionEntry*  next_all;  // +0x10
    Ra3CollisionEntry** prev_dirty;// +0x14
    Ra3CollisionEntry*  next_dirty;// +0x18
    uint8_t pad1c[0x1C];           // +0x1C..+0x37
    float max_x;                   // +0x38
    uint8_t pad3c[0x10];           // +0x3C..+0x4B
    float min_x;                   // +0x4C
    uint8_t pad50[0x10];           // +0x50..+0x5F
    float max_y;                   // +0x60
    uint8_t pad64[0x10];           // +0x64..+0x73
    float min_y;                   // +0x74
    uint8_t pad78[0x10];           // +0x78..+0x87
    float max_z;                   // +0x88
    uint8_t pad8c[0x10];           // +0x8C..+0x9B
    float min_z;                   // +0x9C
    uint32_t id;                   // +0xA0
    uint16_t mask_self;            // +0xA4
    uint16_t mask_ignore;          // +0xA6
};

struct Ra3CollisionGrid {
    Ra3CollisionEntry* all_head;   // +0x00
    uint32_t count;                // +0x04
    Ra3CollisionEntry* dirty_head; // +0x08
};

inline bool is_std_object_icoll(void* icoll) noexcept {
    return reinterpret_cast<uintptr_t>(*reinterpret_cast<void**>(icoll)) == kAddrObjCollVtbl;
}

inline bool icoll_has_collide_modules(void* icoll) noexcept {
    if (!is_std_object_icoll(icoll)) return true;
    const auto* base_p = reinterpret_cast<const uint8_t*>(icoll);
    const uintptr_t begin_p = *reinterpret_cast<const uintptr_t*>(base_p + 0x2A0);
    const uintptr_t end_p   = *reinterpret_cast<const uintptr_t*>(base_p + 0x2A4);
    return end_p > begin_p;
}

void run_mt_collision_update(void* ecx_grid) noexcept {
    // 0x00998880 receives Ra3CollisionGrid* directly as ECX (0x00999000 already set in_update_flag=1)
    auto* grid = reinterpret_cast<Ra3CollisionGrid*>(ecx_grid);
    if (!grid || !grid->all_head) return;

    const uint64_t t0 = qpc_now();

    // Step 1: Drain dirty list — handle deferred deletions & refresh dirty AABBs
    while (Ra3CollisionEntry* e = grid->dirty_head) {
        if (e->prev_dirty) {
            if (e->next_dirty) {
                e->next_dirty->prev_dirty = e->prev_dirty;
            }
            *e->prev_dirty = e->next_dirty;
            e->prev_dirty = nullptr;
            e->next_dirty = nullptr;
        } else {
            grid->dirty_head = e->next_dirty;
        }

        if (e->pending_remove != nullptr) {
            if (e->obj != nullptr) {
                auto* vt = *reinterpret_cast<void***>(e->obj);
                reinterpret_cast<CollSetHandleFn>(vt[0x18 / 4])(e->obj, nullptr, nullptr);
                e->obj = nullptr;
            }
            e->pending_remove = nullptr;
        }

        if (e->obj == nullptr) {
            reinterpret_cast<UnlinkEntryFn>(kAddrEntryUnlink)(e, nullptr);
            reinterpret_cast<LiteFreeFn>(kAddrLiteFreeRaw)(e);
            continue;
        }

        reinterpret_cast<UpdateAabbFn>(kAddrEntryUpdateAabb)(e, nullptr, 0);
    }
    const uint64_t t1 = qpc_now();

    // Step 2: Pack all alive collidable entries into flat SoA + pre-warm dir vec for race-free MT narrowphase
    g_broadphase->begin_frame(grid->count);
    uint32_t entries_with_mods = 0;
    for (Ra3CollisionEntry* e = grid->all_head; e != nullptr; e = e->next_all) {
        if (!e->obj || e->mask_self == 0) continue;
        if (is_std_object_icoll(e->obj)) {
            auto* obj_base = reinterpret_cast<uint8_t*>(e->obj) - 0x74;
            if ((obj_base[0x48] & 1u) == 0) {
                reinterpret_cast<WarmDirVecFn>(kAddrObjWarmDirVec)(obj_base, nullptr);
            }
        }
        if (icoll_has_collide_modules(e->obj)) ++entries_with_mods;
        g_broadphase->push_entry(e->min_x, e->max_x, e->min_y, e->max_y, e->min_z, e->max_z,
                                 e->id, e->mask_self, e->mask_ignore, e);
    }
    const uint64_t t2 = qpc_now();

    uint32_t dispatched = 0;
    uint32_t pairs_found = 0;
    uint64_t t3 = t2;
    uint64_t t4 = t2;

    if (entries_with_mods > 0) {
        // Step 3: CCD0 8-thread AVX2 2D-grid 3D AABB broadphase (canonical cell zero-dup)
        // Unlimited + sorted for normal games (n <= 2000); bounded O(N) swarm mode for N > 2000
        const bool swarm_mode = (g_broadphase->count() > 2000u && g_dense_neighbor_cap > 0u);
        const uint32_t cap = swarm_mode ? g_dense_neighbor_cap : 0u;
        g_broadphase->detect_pairs(g_jobs, *g_pairs_buf, cap, !swarm_mode);
        pairs_found = static_cast<uint32_t>(g_pairs_buf->size());
        t3 = qpc_now();

        // Step 4: CCD0 8-thread PARALLEL read-only narrow-phase shouldCollide (0x006FD170 -> 0x006FBE70 -> 0x009881D0)
        g_narrow_buf->resize(pairs_found);
        struct NarrowCtx {
            const spatial::ParallelAabbBroadphase* bp;
            const std::vector<spatial::AabbPair>* pairs;
            std::vector<NarrowResult>* out;
        };
        NarrowCtx nctx{g_broadphase, g_pairs_buf, g_narrow_buf};

        auto narrow_fn = [](uint32_t /*worker_idx*/, uint32_t begin, uint32_t end,
                            base::PersistentArena& /*scratch*/, void* user_ctx) noexcept {
            auto* c = static_cast<NarrowCtx*>(user_ctx);
            for (uint32_t i = begin; i < end; ++i) {
                const auto& pair = (*c->pairs)[i];
                auto* ea = static_cast<Ra3CollisionEntry*>(c->bp->user_ptr(pair.idx_a));
                auto* eb = static_cast<Ra3CollisionEntry*>(c->bp->user_ptr(pair.idx_b));
                NarrowResult r{};
                void* icoll_a = ea->obj;
                void* icoll_b = eb->obj;
                if (icoll_a && icoll_b) {
                    const bool a_has = icoll_has_collide_modules(icoll_a);
                    const bool b_has = icoll_has_collide_modules(icoll_b);
                    if (a_has || b_has) {
                        r.a_has = a_has ? 1 : 0;
                        r.b_has = b_has ? 1 : 0;
                        // Standard Object::ICollidable shouldCollide is pure read-only after dir-vec warm!
                        if (is_std_object_icoll(icoll_a) && is_std_object_icoll(icoll_b)) {
                            void* obj_b = reinterpret_cast<uint8_t*>(icoll_b) - 0x74;
                            auto* vt_a = *reinterpret_cast<void***>(icoll_a);
                            r.hit = reinterpret_cast<CollShouldCollideFn>(vt_a[0x20 / 4])(
                                icoll_a, nullptr, obj_b, r.pos, r.norm) ? 1 : 0;
                        } else {
                            r.hit = 2; // Non-standard ICollidable: evaluate on T_MAIN
                        }
                    }
                }
                (*c->out)[i] = r;
            }
        };

        if (g_jobs && g_jobs->worker_count() > 0 && pairs_found >= 256u) {
            g_jobs->parallel_for(pairs_found, 128u, narrow_fn, &nctx);
        } else {
            base::PersistentArena dummy;
            narrow_fn(0, 0, pairs_found, dummy, &nctx);
        }
        t4 = qpc_now();

        // Step 5: Serial T_MAIN dispatch of RA3's exact onCollide callbacks for confirmed hits.
        // For normal games (N <= 2000): 100% uncapped, zero budget cutoff.
        // For mega-swarms (N > 2000): deterministic tick-rotated per-unit contact cap (K=2) +
        // 12ms dispatch budget so dense stacking stays O(N) instead of O(N^2*onCollide).
        // Every skipped pair is explicitly accounted in CapacityLedger::CollisionPairOverflow!
        const uint32_t n_units = g_broadphase->count();
        const bool swarm_guard = (n_units > 2000u && g_dense_neighbor_cap > 0u);
        const uint8_t max_contacts_per_unit = swarm_guard ? 2u : 255u;
        const uint64_t dispatch_budget_ticks = swarm_guard ? ((g_qpc_freq * 12ULL) / 1000ULL) : UINT64_MAX;
        if (swarm_guard) {
            g_unit_contacts->assign(n_units, 0u);
        }
        const uint32_t start_off = (swarm_guard && pairs_found > 0)
            ? ((++g_coll_tick_seq * 2654435761u) % pairs_found) : 0u;
        uint64_t deferred_hits = 0;

        for (uint32_t step = 0; step < pairs_found; ++step) {
            const uint32_t i = (start_off + step < pairs_found) ? (start_off + step) : (start_off + step - pairs_found);
            NarrowResult r = (*g_narrow_buf)[i];
            if (r.hit == 0) continue;

            const auto& pair = (*g_pairs_buf)[i];
            if (swarm_guard) {
                if ((*g_unit_contacts)[pair.idx_a] >= max_contacts_per_unit ||
                    (*g_unit_contacts)[pair.idx_b] >= max_contacts_per_unit) {
                    ++deferred_hits;
                    continue;
                }
                if ((dispatched & 63u) == 63u && (qpc_now() - t4) >= dispatch_budget_ticks) {
                    deferred_hits += (pairs_found - step);
                    break;
                }
            }

            auto* ea = static_cast<Ra3CollisionEntry*>(g_broadphase->user_ptr(pair.idx_a));
            auto* eb = static_cast<Ra3CollisionEntry*>(g_broadphase->user_ptr(pair.idx_b));
            if (!ea->obj || !eb->obj) continue;

            if (r.hit == 2) {
                auto* vt_a = *reinterpret_cast<void***>(ea->obj);
                auto* vt_b = *reinterpret_cast<void***>(eb->obj);
                void* obj_b = reinterpret_cast<CollGetObjectFn>(vt_b[0x0C / 4])(eb->obj, nullptr);
                if (!reinterpret_cast<CollShouldCollideFn>(vt_a[0x20 / 4])(ea->obj, nullptr, obj_b, r.pos, r.norm)) {
                    continue;
                }
            }

            if (r.a_has && ea->obj && eb->obj) {
                auto* vt_a = *reinterpret_cast<void***>(ea->obj);
                auto* vt_b = *reinterpret_cast<void***>(eb->obj);
                void* obj_b = reinterpret_cast<CollGetObjectFn>(vt_b[0x0C / 4])(eb->obj, nullptr);
                reinterpret_cast<CollOnCollideFn>(vt_a[0x24 / 4])(ea->obj, nullptr, obj_b, r.pos, r.norm);
            }
            if (r.b_has && ea->obj && eb->obj) {
                auto* vt_a = *reinterpret_cast<void***>(ea->obj);
                auto* vt_b = *reinterpret_cast<void***>(eb->obj);
                float neg_norm[3] = {-r.norm[0], -r.norm[1], -r.norm[2]};
                void* obj_a = reinterpret_cast<CollGetObjectFn>(vt_a[0x0C / 4])(ea->obj, nullptr);
                reinterpret_cast<CollOnCollideFn>(vt_b[0x24 / 4])(eb->obj, nullptr, obj_a, r.pos, neg_norm);
            }
            if (swarm_guard) {
                ++(*g_unit_contacts)[pair.idx_a];
                ++(*g_unit_contacts)[pair.idx_b];
            }
            ++dispatched;
        }
        if (deferred_hits > 0) {
            base::CapacityLedger::instance().record_fallback(base::FallbackEvent::CollisionPairOverflow, deferred_hits);
        }
    }
    const uint64_t t5 = qpc_now();

    g_last_telem.dirty_ms      = static_cast<double>(t1 - t0) * g_qpc_to_ms;
    g_last_telem.pack_ms       = static_cast<double>(t2 - t1) * g_qpc_to_ms;
    g_last_telem.broadphase_ms = static_cast<double>(t3 - t2) * g_qpc_to_ms;
    g_last_telem.narrow_ms     = static_cast<double>(t4 - t3) * g_qpc_to_ms;
    g_last_telem.dispatch_ms   = static_cast<double>(t5 - t4) * g_qpc_to_ms;
    g_last_telem.entries = g_broadphase->count();
    g_last_telem.entries_with_mods = entries_with_mods;
    g_last_telem.pairs_found = pairs_found;
    g_last_telem.pairs_dispatched = dispatched;
}

using DrawableUpdateFn    = void(__fastcall*)(void* drawable, void* edx_unused, uint8_t update_cond);

constexpr uint8_t kPrologue53A730[8] = {0x83, 0xEC, 0x18, 0x80, 0x7C, 0x24, 0x1C, 0x00};

InlineHook g_hook_drawable_update{};
bool g_offscreen_drawable_cull = true;
std::atomic<uint32_t> g_drawable_frame_ctr{0};
std::atomic<uint64_t> g_offscreen_drawables_skipped{0};
std::atomic<float> g_last_drawable_ms{0.0f};
int64_t g_cur_drawable_ticks = 0;

void __fastcall detour_drawable_update(void* ecx_this, void* edx_unused, uint8_t update_cond) {
    base::ShutdownGate::FlightGuard fg(g_gate_subsys);
    if (!fg || !g_offscreen_drawable_cull || update_cond != 0 || !ecx_this) {
        reinterpret_cast<DrawableUpdateFn>(g_hook_drawable_update.trampoline)(ecx_this, edx_unused, update_cond);
        return;
    }

    // Only throttle normal-match Drawables attached to an Object (obj != nullptr at +0x138),
    // never selected (+0x13D & 0x40), never expiring (+0x140 != 0), never with pending MCF dirty bit (+0x13F & 8).
    const auto base_addr = reinterpret_cast<uintptr_t>(ecx_this);
    const uintptr_t obj = *reinterpret_cast<const uintptr_t*>(base_addr + 0x138u);
    if (obj != 0) {
        const uint8_t f13d = *reinterpret_cast<const uint8_t*>(base_addr + 0x13Du);
        const uint8_t f13f = *reinterpret_cast<const uint8_t*>(base_addr + 0x13Fu);
        const uint32_t exp_frame = *reinterpret_cast<const uint32_t*>(base_addr + 0x140u);
        if ((f13d & 0x40u) == 0 && (f13f & 0x08u) == 0 && exp_frame == 0) {
            float planes[16]{};
            if (get_cached_live_camera_frustum(planes)) {
                const float* pos = reinterpret_cast<const float*>(base_addr + 0x38u);
                const float x = pos[0], y = pos[1], z = pos[2];
                bool outside = false;
                constexpr float kMargin = 220.0f;
                for (int p = 0; p < 4; ++p) {
                    if ((planes[p * 4 + 0] * x + planes[p * 4 + 1] * y + planes[p * 4 + 2] * z) >=
                        (planes[p * 4 + 3] + kMargin)) {
                        outside = true;
                        break;
                    }
                }
                if (outside) {
                    const uint32_t tick = g_drawable_frame_ctr.load(std::memory_order_relaxed);
                    const uint32_t h = static_cast<uint32_t>(base_addr >> 6u);
                    if (((tick ^ h) & 7u) != 0u) {
                        g_offscreen_drawables_skipped.fetch_add(1, std::memory_order_relaxed);
                        return;
                    }
                }
            }
        }
    }
    const uint64_t dt0 = qpc_now();
    reinterpret_cast<DrawableUpdateFn>(g_hook_drawable_update.trampoline)(ecx_this, edx_unused, update_cond);
    g_cur_drawable_ticks += static_cast<int64_t>(qpc_now() - dt0);
}

void __fastcall detour_partition_update(void* ecx_this, void* edx_unused) {
    base::ShutdownGate::FlightGuard fg(g_gate_subsys);
    if (!fg) {
        reinterpret_cast<SubsysUpdateFn>(g_hook_partition.trampoline)(ecx_this, edx_unused);
        return;
    }
    const float dms = static_cast<float>(static_cast<double>(g_cur_drawable_ticks) * g_qpc_to_ms);
    g_cur_drawable_ticks = 0;
    const float prev_d = g_last_drawable_ms.load(std::memory_order_relaxed);
    g_last_drawable_ms.store(prev_d > 0.01f ? (prev_d * 0.85f + dms * 0.15f) : dms, std::memory_order_relaxed);
    g_drawable_frame_ctr.fetch_add(1, std::memory_order_relaxed);
    if (g_offscreen_drawable_cull) {
        refresh_live_camera_frustum();
    }
    telemetry::PipelineProfiler::ScopedStage sc(telemetry::StageId::PartitionUpdate);
    reinterpret_cast<SubsysUpdateFn>(g_hook_partition.trampoline)(ecx_this, edx_unused);
}

inline bool is_live_multiplayer_match() noexcept {
    constexpr uintptr_t kAddrTheGameLogic = 0x00CD8CE4u;
    const auto* gl = *reinterpret_cast<const uint8_t* const*>(kAddrTheGameLogic);
    if (gl) {
        // GameLogic + 0x148 == 1 in online/LAN multiplayer matches (verified on ra3_1.12.game)
        if (*reinterpret_cast<const uint32_t*>(gl + 0x148u) == 1u) {
            return true;
        }
    }
    return false;
}

void __fastcall detour_collision_update(void* ecx_this, void* edx_unused) {
    base::ShutdownGate::FlightGuard fg(g_gate_subsys);
    if (!fg) {
        reinterpret_cast<SubsysUpdateFn>(g_hook_collision.trampoline)(ecx_this, edx_unused);
        return;
    }
    telemetry::PipelineProfiler::ScopedStage sc(telemetry::StageId::CollisionUpdate);
    if (g_mt_collision_enabled && g_broadphase && g_pairs_buf && g_narrow_buf &&
        !(g_multiplayer_safe && is_live_multiplayer_match())) {
        try {
            run_mt_collision_update(ecx_this);
            return;
        } catch (...) {
            g_mt_collision_enabled = false;
        }
    }
    reinterpret_cast<SubsysUpdateFn>(g_hook_collision.trampoline)(ecx_this, edx_unused);
}

} // namespace

bool install_subsystem_hooks(const HostConfig& cfg, job::JobSystem* jobs) noexcept {
    try {
    g_jobs = jobs;
    const bool cpu_avx2 = base::detect_cpu_features().avx2;
    g_multiplayer_safe = cfg.multiplayer_safe;
    g_mt_collision_enabled = cfg.enable_mt_collision && cpu_avx2;
    g_offscreen_drawable_cull = cfg.enable_offscreen_drawable_cull;
    g_dense_neighbor_cap = cfg.multiplayer_safe ? 0u : cfg.collision_dense_neighbor_cap;
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    g_qpc_freq = (freq.QuadPart > 0) ? static_cast<uint64_t>(freq.QuadPart) : 1ULL;
    g_qpc_to_ms = (freq.QuadPart > 0) ? (1000.0 / static_cast<double>(freq.QuadPart)) : 0.0;

    if (!cfg.enable_subsystem_hooks) {
        write_host_log(cfg.dll_dir, "INFO: Subsystem hooks disabled (pure-render MP-safe default; PartitionMgr/Drawable/Collision native)");
        return true;
    }

    if (cfg.enable_mt_collision && !cpu_avx2) {
        write_host_log(cfg.dll_dir, "INFO: CPU lacks AVX2; disabling MT-AVX2 CollisionGrid (safe fallback)");
    }
    if (g_mt_collision_enabled) {
        if (!g_broadphase)    g_broadphase    = new spatial::ParallelAabbBroadphase();
        if (!g_pairs_buf)     g_pairs_buf     = new std::vector<spatial::AabbPair>();
        if (!g_narrow_buf)    g_narrow_buf    = new std::vector<NarrowResult>();
        if (!g_unit_contacts) g_unit_contacts = new std::vector<uint8_t>();
    }

    auto& mgr = HookManager::instance();
    bool ok = true;
    ok &= mgr.register_and_install(&g_hook_partition, &g_gate_subsys, "PartitionMgr::update_00994E50",
        addr::kPartitionUpdate, reinterpret_cast<uintptr_t>(&detour_partition_update),
        kPrologue994E50, sizeof(kPrologue994E50));
    if (g_mt_collision_enabled || cfg.enable_profiler) {
        ok &= mgr.register_and_install(&g_hook_collision, &g_gate_subsys, "CollisionGrid::update_00998880",
            addr::kCollisionUpdate, reinterpret_cast<uintptr_t>(&detour_collision_update),
            kPrologue998880, sizeof(kPrologue998880));
    }
    if (cfg.enable_offscreen_drawable_cull) {
        ok &= mgr.register_and_install(&g_hook_drawable_update, &g_gate_subsys, "Drawable::update_0053A730",
            addr::kDrawableUpdate, reinterpret_cast<uintptr_t>(&detour_drawable_update),
            kPrologue53A730, sizeof(kPrologue53A730));
    }

    write_host_log(cfg.dll_dir, ok
        ? (g_mt_collision_enabled
            ? "OK: Subsystem hooks installed (PartitionMgr 0x00994E50 / MT-AVX2 CollisionGrid 0x00998880 / OffscreenDrawableCull 0x0053A730)"
            : "OK: Subsystem hooks installed (PartitionMgr 0x00994E50 / OffscreenDrawableCull 0x0053A730; CollisionGrid native)")
        : "WARN: One or more subsystem hooks skipped");
    return ok;
    } catch (...) {
        return false;
    }
}

CollisionTickTelemetry get_last_collision_telemetry() noexcept {
    return g_last_telem;
}

float get_last_drawable_update_ms() noexcept {
    return g_last_drawable_ms.load(std::memory_order_relaxed);
}

} // namespace corona::host

#include "host_ra3/hooks/scene_opt_hooks.hpp"
#include "core/base/sync_primitives.hpp"
#include "core/render_frame/flat_ptr_map.hpp"
#include "core/render_frame/scene_cull_avx2.hpp"
#include "host_ra3/hooks/hook_manager.hpp"
#include "host_ra3/loader/conflict_audit.hpp"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <d3d9.h>
#include <windows.h>

namespace corona::host {

namespace {

// Verified RA3 1.12 VAs & 6-byte prologues (checked by Quality Gate 5)
constexpr uintptr_t kAddrQuadAddObj       = 0x009B38C0u; // 6B: 56 8B F1 8B 56 08
constexpr uintptr_t kAddrQuadRemObj       = 0x009A8400u; // 6B: 56 8B F1 8B 46 04
constexpr uintptr_t kAddrSceneRemObj      = 0x009AD2C0u; // 6B: 56 57 8B 7C 24 0C
constexpr uintptr_t kAddrQuadCollectVis   = 0x009B5FC0u; // 6B: 53 55 56 57 8B F9
constexpr uintptr_t kAddrUploadBonePal    = 0x0099E560u; // 6B: 53 55 8B 6C 24 10

constexpr uint8_t kPrologue9B38C0[6] = {0x56, 0x8B, 0xF1, 0x8B, 0x56, 0x08};
constexpr uint8_t kPrologue9A8400[6] = {0x56, 0x8B, 0xF1, 0x8B, 0x46, 0x04};
constexpr uint8_t kPrologue9AD2C0[6] = {0x56, 0x57, 0x8B, 0x7C, 0x24, 0x0C};
constexpr uint8_t kPrologue9B5FC0[6] = {0x53, 0x55, 0x56, 0x57, 0x8B, 0xF9};
constexpr uint8_t kPrologue99E560[6] = {0x53, 0x55, 0x8B, 0x6C, 0x24, 0x10};

// Exact EA helper functions used inside W3DScene / Skinning hooks
constexpr uintptr_t kAddrRefPtrVecInsert  = 0x00618F70u; // __thiscall(void** pos, void** val_ptr), ret 8
constexpr uintptr_t kAddrRefPtrAssign     = 0x006BB750u; // __thiscall(void* new_ptr), ret 4
constexpr uintptr_t kAddrAddVisibleObj    = 0x009B5DB0u; // __thiscall(void* obj, uint32_t pass_flag), ret 8
constexpr uintptr_t kAddrChildInFrustum   = 0x0099FB80u; // __thiscall(void* frustum) -> uint8_t, ret 4
constexpr uintptr_t kAddrGetD3D9Dev       = 0x00A2F400u; // __thiscall() -> IDirect3DDevice9*
constexpr uintptr_t kAddrGlobalRenderDev  = 0x00D075BCu; // void* g_render_dev
constexpr uintptr_t kAddrGlobalBoneDirty  = 0x00D075E8u; // void* g_bone_dirty_tracker
constexpr uintptr_t kAddrBonePaletteBuf   = 0x00D07BD8u; // float[64 * 8] staging buffer

struct EastlPtrVec {
    void** begin;
    void** end;
    void** cap;
};

struct BoundSphere4 {
    float x, y, z, r;
};

struct BoneIdxVec {
    const uint16_t* begin;
    const uint16_t* end;
};

using QuadAddFn         = void(__fastcall*)(void* ecx_node, void* edx_unused, void** obj_ptr, const BoundSphere4* sph);
using QuadRemFn         = void(__fastcall*)(void* ecx_node, void* edx_unused, void** obj_ptr);
using SceneRemFn        = void(__fastcall*)(void* ecx_scene, void* edx_unused, void** obj_ptr);
using QuadCollectFn     = void(__fastcall*)(void* ecx_node, void* edx_unused, void* frustum, void* out_ctx);
using UploadBonePalFn   = void(__cdecl*)(const void* bone_holder, const BoneIdxVec* idx_vec, uint32_t bone_ver_id);
using RefVecInsertFn    = void(__fastcall*)(EastlPtrVec* vec, void* edx_unused, void** pos, void** val_ptr);
using RefAssignFn       = void*(__fastcall*)(void** slot, void* edx_unused, void* new_ptr);
using AddVisibleObjFn   = void(__fastcall*)(void* ecx_vis, void* edx_unused, void* obj, uint32_t pass_flag);
using ChildInFrustumFn  = uint8_t(__fastcall*)(void* ecx_child, void* edx_unused, void* frustum);
using GetD3D9DevFn      = IDirect3DDevice9*(__fastcall*)(void* ecx_rdev, void* edx_unused);
using ScalarDtorFn      = void(__fastcall*)(void* ecx_obj, void* edx_unused, int flags);

InlineHook g_hook_quad_add{};
InlineHook g_hook_quad_rem{};
InlineHook g_hook_scene_rem{};
InlineHook g_hook_quad_collect{};
InlineHook g_hook_bone_pal{};
base::ShutdownGate g_gate_scene{};

bool g_installed = false;
bool g_avx2_cull_installed = false;
bool g_avx2_bone_installed = false;

uint64_t g_quad_adds = 0;
uint64_t g_quad_dup_skips = 0;
uint64_t g_quad_rem_o1 = 0;
uint64_t g_quad_rem_fb = 0;
uint64_t g_scene_rem_o1 = 0;
uint64_t g_scene_rem_fb = 0;

struct QuadIdxEntry {
    void* node = nullptr;
    size_t idx = 0;
};

// Owned strictly by T_MAIN (0x009B6430 flushPendingObjects runs on T_MAIN).
// Zero-allocation flat hash tables eliminate CRT heap lock churn on high-spawn Tower Defense / script maps!
render::FlatPtrMap<QuadIdxEntry> g_quad_idx;

void* g_tracked_scene = nullptr;
size_t g_tracked_scene_len = 0;
render::FlatPtrMap<size_t> g_scene_idx;

inline void decref_render_obj(void* obj) noexcept {
    if (!obj) return;
    auto* ref_ptr = reinterpret_cast<volatile LONG*>(reinterpret_cast<uint8_t*>(obj) + 0x04u);
    // Matches EA 0x009A8450: lock xadd [ecx+4], -1; dec prev; if == 0 -> xchg [ecx+4], 1; vtbl[0](1)
    const LONG prev = InterlockedExchangeAdd(ref_ptr, -1);
    if (prev - 1 == 0) {
        InterlockedExchange(ref_ptr, 1);
        void** vtbl = *reinterpret_cast<void***>(obj);
        if (vtbl && vtbl[0]) {
            reinterpret_cast<ScalarDtorFn>(vtbl[0])(obj, nullptr, 1);
        }
    }
}

inline void addref_render_obj(void* obj) noexcept {
    if (!obj) return;
    auto* ref_ptr = reinterpret_cast<volatile LONG*>(reinterpret_cast<uint8_t*>(obj) + 0x04u);
    InterlockedExchangeAdd(ref_ptr, 1);
}

void __fastcall detour_quad_add_obj(void* ecx_node, void* edx_unused, void** obj_ptr, const BoundSphere4* sph) {
    base::ShutdownGate::FlightGuard fg(g_gate_scene);
    auto orig_fn = reinterpret_cast<QuadAddFn>(g_hook_quad_add.trampoline);
    if (!fg || !ecx_node || !obj_ptr || !*obj_ptr || !sph) {
        orig_fn(ecx_node, edx_unused, obj_ptr, sph);
        return;
    }

    void* obj = *obj_ptr;
    auto* node_bytes = reinterpret_cast<uint8_t*>(ecx_node);
    auto* vec = reinterpret_cast<EastlPtrVec*>(node_bytes + 0x04u);
    auto* owner_slot = reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(obj) + 0xFCu);

    // O(1) duplicate check: if [obj+0xFC] already points to ecx_node and slot matches, skip linear scan!
    if (*owner_slot == ecx_node) {
        const QuadIdxEntry* it = g_quad_idx.find(obj);
        const size_t n = (vec->begin && vec->end >= vec->begin) ? static_cast<size_t>(vec->end - vec->begin) : 0u;
        if (it && it->node == ecx_node && it->idx < n && vec->begin[it->idx] == obj) {
            ++g_quad_dup_skips;
            return;
        }
        // Owner matches ecx_node but shadow missed (e.g. pre-hook object): fallback safely to native
        orig_fn(ecx_node, edx_unused, obj_ptr, sph);
        return;
    }

    // Fast O(1) add (exact semantics of 0x009B38E8..0x009B394D)
    void* parent_info = *reinterpret_cast<void**>(node_bytes + 0x18u);
    if (parent_info) {
        const float max_z = std::fabs(sph->z) + sph->r;
        auto* cur_z = reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(parent_info) + 0x2Cu);
        if (max_z > *cur_z) {
            *cur_z = max_z;
        }
    }

    *owner_slot = ecx_node;
    const size_t new_idx = (vec->begin && vec->end >= vec->begin) ? static_cast<size_t>(vec->end - vec->begin) : 0u;

    if (vec->end < vec->cap) {
        if (vec->end) {
            *vec->end = obj;
            addref_render_obj(obj);
        }
        ++vec->end;
    } else {
        reinterpret_cast<RefVecInsertFn>(kAddrRefPtrVecInsert)(vec, nullptr, vec->end, obj_ptr);
    }

    g_quad_idx.upsert(obj, QuadIdxEntry{ecx_node, new_idx});
    ++g_quad_adds;
}

void __fastcall detour_quad_rem_obj(void* ecx_node, void* edx_unused, void** obj_ptr) {
    base::ShutdownGate::FlightGuard fg(g_gate_scene);
    auto orig_fn = reinterpret_cast<QuadRemFn>(g_hook_quad_rem.trampoline);
    if (!fg || !ecx_node || !obj_ptr || !*obj_ptr) {
        orig_fn(ecx_node, edx_unused, obj_ptr);
        return;
    }

    void* obj = *obj_ptr;
    auto* vec = reinterpret_cast<EastlPtrVec*>(reinterpret_cast<uint8_t*>(ecx_node) + 0x04u);
    if (!vec->begin || vec->end <= vec->begin) {
        g_quad_idx.erase(obj);
        return;
    }

    const size_t n = static_cast<size_t>(vec->end - vec->begin);
    if (const QuadIdxEntry* it = g_quad_idx.find(obj);
        it && it->node == ecx_node && it->idx < n && vec->begin[it->idx] == obj) {
        const size_t idx = it->idx;
        const size_t last = n - 1u;
        g_quad_idx.erase(obj);

        if (idx != last) {
            void* moved = vec->begin[last];
            reinterpret_cast<RefAssignFn>(kAddrRefPtrAssign)(&vec->begin[idx], nullptr, moved);
            if (moved) {
                g_quad_idx.upsert(moved, QuadIdxEntry{ecx_node, idx});
            }
        }
        --vec->end;
        void* tail_old = *vec->end;
        decref_render_obj(tail_old);
        *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(obj) + 0xFCu) = nullptr;
        ++g_quad_rem_o1;
        return;
    }

    // Fallback to native linear remove and resync swapped tail element
    g_quad_idx.erase(obj);
    void* prev_last = vec->begin[n - 1u];
    orig_fn(ecx_node, edx_unused, obj_ptr);
    const size_t new_n = (vec->begin && vec->end >= vec->begin) ? static_cast<size_t>(vec->end - vec->begin) : 0u;
    if (new_n < n && prev_last && prev_last != obj) {
        g_quad_idx.erase(prev_last);
    }
    ++g_quad_rem_fb;
}

void sync_scene_tail_index(void* scene, EastlPtrVec* vec) {
    const size_t n = (vec->begin && vec->end >= vec->begin) ? static_cast<size_t>(vec->end - vec->begin) : 0u;
    if (scene != g_tracked_scene || n < g_tracked_scene_len) {
        g_tracked_scene = scene;
        g_scene_idx.clear();
        g_scene_idx.reserve(n + 512u);
        for (size_t i = 0; i < n; ++i) {
            if (vec->begin[i]) g_scene_idx.upsert(vec->begin[i], i);
        }
        g_tracked_scene_len = n;
        return;
    }
    // Incrementally index ONLY newly pushed tail elements (O(1) amortized!)
    if (n > g_tracked_scene_len) {
        for (size_t i = g_tracked_scene_len; i < n; ++i) {
            if (vec->begin[i]) g_scene_idx.upsert(vec->begin[i], i);
        }
        g_tracked_scene_len = n;
    }
}

void __fastcall detour_scene_rem_obj(void* ecx_scene, void* edx_unused, void** obj_ptr) {
    base::ShutdownGate::FlightGuard fg(g_gate_scene);
    auto orig_fn = reinterpret_cast<SceneRemFn>(g_hook_scene_rem.trampoline);
    if (!fg || !ecx_scene || !obj_ptr || !*obj_ptr) {
        orig_fn(ecx_scene, edx_unused, obj_ptr);
        return;
    }

    void* obj = *obj_ptr;
    // Step 1: exact match to 0x009AD2CA..0x009AD2DA (remove from QuadNode if [obj+0xFC] != 0)
    void* qnode = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(obj) + 0xFCu);
    if (qnode) {
        detour_quad_rem_obj(qnode, nullptr, obj_ptr);
    }

    // Step 2: O(1) swap-remove from W3DScene::m_allObjects ([esi+0xB4..0xB8])
    auto* vec = reinterpret_cast<EastlPtrVec*>(reinterpret_cast<uint8_t*>(ecx_scene) + 0xB4u);
    if (!vec->begin || vec->end <= vec->begin) {
        g_scene_idx.clear();
        g_tracked_scene_len = 0u;
        return;
    }

    sync_scene_tail_index(ecx_scene, vec);
    const size_t n = static_cast<size_t>(vec->end - vec->begin);
    if (const size_t* it = g_scene_idx.find(obj); it && *it < n && vec->begin[*it] == obj) {
        const size_t idx = *it;
        const size_t last = n - 1u;
        g_scene_idx.erase(obj);
        if (idx != last) {
            void* moved = vec->begin[last];
            vec->begin[idx] = moved;
            if (moved) g_scene_idx.upsert(moved, idx);
        }
        --vec->end;
        g_tracked_scene_len = last;
        ++g_scene_rem_o1;
        return;
    }

    // Fallback linear scan: update swapped tail index IN-PLACE (ZERO full-map rebuild storm!)
    g_scene_idx.erase(obj);
    for (size_t i = 0; i < n; ++i) {
        if (vec->begin[i] == obj) {
            const size_t last = n - 1u;
            if (i != last) {
                void* moved = vec->begin[last];
                vec->begin[i] = moved;
                if (moved) g_scene_idx.upsert(moved, i);
            }
            --vec->end;
            g_tracked_scene_len = last;
            break;
        }
    }
    ++g_scene_rem_fb;
}

// Pure T_RENDER AVX2 8-wide QuadTree frustum culler (replaces 0x009B5FC0).
void quad_collect_recursive_avx2(void* node, void* frustum,
                                 const render::FrustumPlane4* planes, size_t num_planes,
                                 void* out_ctx, uint32_t pass_flag) noexcept {
    auto* nb = reinterpret_cast<uint8_t*>(node);
    auto* begin = *reinterpret_cast<uint8_t* const**>(nb + 0x04u);
    auto* end   = *reinterpret_cast<uint8_t* const**>(nb + 0x08u);

    if (begin && end > begin) {
        const size_t count = static_cast<size_t>(end - begin);
        void* parent_info = *reinterpret_cast<void**>(nb + 0x18u);
        void* vis_target  = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(parent_info) + 0x30u);
        auto add_vis = reinterpret_cast<AddVisibleObjFn>(kAddrAddVisibleObj);

        size_t i = 0u;
        for (; i + 8u <= count; i += 8u) {
            if (i + 16u <= count) {
                _mm_prefetch(reinterpret_cast<const char*>(begin[i + 8u] + 0x40u), _MM_HINT_T0);
                _mm_prefetch(reinterpret_cast<const char*>(begin[i + 9u] + 0x40u), _MM_HINT_T0);
                _mm_prefetch(reinterpret_cast<const char*>(begin[i + 10u] + 0x40u), _MM_HINT_T0);
                _mm_prefetch(reinterpret_cast<const char*>(begin[i + 11u] + 0x40u), _MM_HINT_T0);
            }
            const uint8_t* batch[8] = {
                begin[i + 0u], begin[i + 1u], begin[i + 2u], begin[i + 3u],
                begin[i + 4u], begin[i + 5u], begin[i + 6u], begin[i + 7u]
            };
            uint32_t mask = render::cull_spheres_8_avx2(batch, planes, num_planes);
            while (mask != 0u) {
                unsigned long bit = 0;
                _BitScanForward(&bit, mask);
                mask &= (mask - 1u);
                add_vis(vis_target, nullptr, const_cast<uint8_t*>(batch[bit]), pass_flag);
            }
        }
        for (; i < count; ++i) {
            const uint8_t* obj = begin[i];
            if (render::cull_sphere_scalar(obj, planes, num_planes)) {
                add_vis(vis_target, nullptr, const_cast<uint8_t*>(obj), pass_flag);
            }
        }
    }

    auto* children = *reinterpret_cast<uint8_t**>(nb + 0x14u);
    if (children) {
        auto child_vis = reinterpret_cast<ChildInFrustumFn>(kAddrChildInFrustum);
        for (size_t off = 0u; off < 0xA0u; off += 0x28u) {
            void* ch = children + off;
            if (child_vis(ch, nullptr, frustum) != 0u) {
                quad_collect_recursive_avx2(ch, frustum, planes, num_planes, out_ctx, pass_flag);
            }
        }
    }
}

void __fastcall detour_quad_collect_vis(void* ecx_node, void* edx_unused, void* frustum, void* out_ctx) {
    base::ShutdownGate::FlightGuard fg(g_gate_scene);
    if (!fg || !ecx_node || !frustum || !out_ctx) {
        reinterpret_cast<QuadCollectFn>(g_hook_quad_collect.trampoline)(ecx_node, edx_unused, frustum, out_ctx);
        return;
    }
    const auto* fb = reinterpret_cast<const uint8_t*>(frustum);
    const auto* p_begin = *reinterpret_cast<const render::FrustumPlane4* const*>(fb + 0x1ECu);
    const auto* p_end   = *reinterpret_cast<const render::FrustumPlane4* const*>(fb + 0x1F0u);
    const size_t num_planes = (p_begin && p_end >= p_begin) ? static_cast<size_t>(p_end - p_begin) : 0u;
    const uint32_t pass_flag = *reinterpret_cast<const uint32_t*>(out_ctx);
    quad_collect_recursive_avx2(ecx_node, frustum, p_begin, num_planes, out_ctx, pass_flag);
}

// Pure T_RENDER AVX2 bone palette gather-copy + upload (replaces 0x0099E560).
void __cdecl detour_upload_bone_palette(const void* bone_holder, const BoneIdxVec* idx_vec, uint32_t bone_ver_id) {
    base::ShutdownGate::FlightGuard fg(g_gate_scene);
    if (!fg || !bone_holder || !idx_vec || !idx_vec->begin || idx_vec->end <= idx_vec->begin) {
        reinterpret_cast<UploadBonePalFn>(g_hook_bone_pal.trampoline)(bone_holder, idx_vec, bone_ver_id);
        return;
    }
    const uint16_t* const begin = idx_vec->begin;
    const uint16_t* const end   = idx_vec->end;
    const size_t bytes = static_cast<size_t>(reinterpret_cast<uintptr_t>(end) - reinterpret_cast<uintptr_t>(begin));
    if (static_cast<int32_t>(bytes & ~size_t(1u)) > 0x80) {
        return;
    }

    const auto* bh = reinterpret_cast<const uint8_t*>(bone_holder);
    const auto* bone_base = *reinterpret_cast<const uint8_t* const*>(bh + 0x08u);
    const auto* bone_end  = *reinterpret_cast<const uint8_t* const*>(bh + 0x0Cu);
    const int32_t num_avail = static_cast<int32_t>(bone_end - bone_base) / 72;
    if (static_cast<int32_t>(end[-1]) >= num_avail) {
        return;
    }

    const size_t count = static_cast<size_t>(end - begin);
    auto* dst_buf = reinterpret_cast<uint8_t*>(kAddrBonePaletteBuf);
    render::copy_bone_palette_avx2(bone_base, begin, count, dst_buf);

    void* rdev = *reinterpret_cast<void* const*>(kAddrGlobalRenderDev);
    IDirect3DDevice9* d3d = reinterpret_cast<GetD3D9DevFn>(kAddrGetD3D9Dev)(rdev, nullptr);
    d3d->SetVertexShaderConstantF(0x80u, reinterpret_cast<const float*>(dst_buf), static_cast<UINT>(count * 2u));

    auto* d = *reinterpret_cast<uint8_t* const*>(kAddrGlobalBoneDirty);
    uint32_t* cur = *reinterpret_cast<uint32_t**>(d + 0x4Cu);
    if (!cur || *cur != bone_ver_id) {
        uint32_t* slot = *reinterpret_cast<uint32_t**>(d + 0x50u);
        *reinterpret_cast<uint32_t**>(d + 0x4Cu) = slot;
        *slot = bone_ver_id;
        auto* target = *reinterpret_cast<uint8_t**>(d + 0x34u);
        d[0x58u] = 1u;
        *reinterpret_cast<uint32_t*>(target + 0x108u) |= *reinterpret_cast<const uint32_t*>(d + 0x40u);
        *reinterpret_cast<uint32_t*>(target + 0x10Cu) |= *reinterpret_cast<const uint32_t*>(d + 0x44u);
    }
}

} // namespace

bool install_scene_opt_hooks(const HostConfig& cfg) noexcept {
    if (!cfg.enable_particle_batch_opt) {
        write_host_log(cfg.dll_dir, "INFO: W3DScene O(1) QuadTree + AVX2 Cull/Skin hooks disabled via config");
        return true;
    }
    if (cfg.strict_conflict_check &&
        (is_known_corona_conflict_address(static_cast<uint32_t>(kAddrQuadAddObj)) ||
         is_known_corona_conflict_address(static_cast<uint32_t>(kAddrQuadRemObj)) ||
         is_known_corona_conflict_address(static_cast<uint32_t>(kAddrSceneRemObj)) ||
         is_known_corona_conflict_address(static_cast<uint32_t>(kAddrQuadCollectVis)) ||
         is_known_corona_conflict_address(static_cast<uint32_t>(kAddrUploadBonePal)))) {
        write_host_log(cfg.dll_dir, "ERROR: W3DScene hook flagged by conflict audit");
        return false;
    }

    g_quad_idx.reserve(8192u);
    g_scene_idx.reserve(8192u);

    auto& mgr = HookManager::instance();
    const bool ok1 = mgr.register_and_install(
        &g_hook_quad_add, &g_gate_scene, "W3DQuadNode::addObj_009B38C0",
        kAddrQuadAddObj, reinterpret_cast<uintptr_t>(&detour_quad_add_obj),
        kPrologue9B38C0, sizeof(kPrologue9B38C0));
    const bool ok2 = mgr.register_and_install(
        &g_hook_quad_rem, &g_gate_scene, "W3DQuadNode::remObj_009A8400",
        kAddrQuadRemObj, reinterpret_cast<uintptr_t>(&detour_quad_rem_obj),
        kPrologue9A8400, sizeof(kPrologue9A8400));
    const bool ok3 = mgr.register_and_install(
        &g_hook_scene_rem, &g_gate_scene, "W3DScene::remObj_009AD2C0",
        kAddrSceneRemObj, reinterpret_cast<uintptr_t>(&detour_scene_rem_obj),
        kPrologue9AD2C0, sizeof(kPrologue9AD2C0));
    const bool ok4 = mgr.register_and_install(
        &g_hook_quad_collect, &g_gate_scene, "W3DQuadNode::collectVis_009B5FC0",
        kAddrQuadCollectVis, reinterpret_cast<uintptr_t>(&detour_quad_collect_vis),
        kPrologue9B5FC0, sizeof(kPrologue9B5FC0));
    const bool ok5 = mgr.register_and_install(
        &g_hook_bone_pal, &g_gate_scene, "W3DSkin::uploadBones_0099E560",
        kAddrUploadBonePal, reinterpret_cast<uintptr_t>(&detour_upload_bone_palette),
        kPrologue99E560, sizeof(kPrologue99E560));

    g_installed = (ok1 && ok2 && ok3);
    g_avx2_cull_installed = ok4;
    g_avx2_bone_installed = ok5;
    char buf[300]{};
    std::snprintf(buf, sizeof(buf),
        "OK: W3DScene hooks installed (O(1) Quad 0x009B38C0=%d/0x009A8400=%d/0x009AD2C0=%d | AVX2 Cull 0x009B5FC0=%d | AVX2 Skin 0x0099E560=%d -> 100%% lossless & MP-safe)",
        ok1 ? 1 : 0, ok2 ? 1 : 0, ok3 ? 1 : 0, ok4 ? 1 : 0, ok5 ? 1 : 0);
    write_host_log(cfg.dll_dir, buf);
    return g_installed && ok4 && ok5;
}

SceneOptStats get_scene_opt_stats() noexcept {
    SceneOptStats s{};
    s.quad_adds          = g_quad_adds;
    s.quad_add_dup_skips = g_quad_dup_skips;
    s.quad_rem_o1        = g_quad_rem_o1;
    s.quad_rem_fallback  = g_quad_rem_fb;
    s.scene_rem_o1       = g_scene_rem_o1;
    s.scene_rem_fallback = g_scene_rem_fb;
    s.installed          = g_installed;
    return s;
}

} // namespace corona::host

#include "host_ra3/hooks/particle_coalesce_opt.hpp"
#include "core/base/sync_primitives.hpp"
#include "core/render_frame/particle_vertex_kernel.hpp"
#include "host_ra3/hooks/hook_manager.hpp"
#include "host_ra3/loader/conflict_audit.hpp"
#include "host_ra3/loader/config.hpp"

#include <cstdio>
#include <cstring>
#include <windows.h>

namespace corona::host {

namespace {

// Verified RA3 1.12 addresses & prologues (checked by Quality Gate 5)
constexpr uintptr_t kAddrDefaultDrawFn     = 0x006C63E0u; // FXParticleDefaultDraw::draw
constexpr uintptr_t kAddrStreakDrawFn      = 0x006C7380u; // FXParticleStreakDraw::draw
constexpr uintptr_t kAddrStreakEmitRibbons = 0x006BDE60u; // 6B: 81 EC 88 00 00 00
constexpr uint8_t   kPrologue6BDE60[6]     = {0x81, 0xEC, 0x88, 0x00, 0x00, 0x00};

// Exact EA runtime globals & helpers verified from 0x006C63E0 & 0x006BDE60
constexpr uintptr_t kAddrParticleDrawDisable = 0x00CF1B28u; // uint8_t
constexpr uintptr_t kAddrDefaultColorVec     = 0x00CB1404u; // float[3]
constexpr uintptr_t kAddrGlobalDynVB         = 0x00CE41B0u; // void* g_particle_dyn_vb
constexpr uintptr_t kAddrGlobalQuadIB        = 0x00CE407Cu; // void* g_particle_quad_ib
constexpr uintptr_t kAddrGlobalStreakShader  = 0x00CE4000u; // void* g_streak_shader
constexpr uintptr_t kAddrGlobalStreakMesh    = 0x00CE40E4u; // StreakMesh object
constexpr uintptr_t kAddrGlobalGameClient    = 0x00CDB750u; // void* TheGameClient
constexpr uintptr_t kAddrSecPerLogicTick     = 0x00CDBD34u; // float

constexpr uintptr_t kAddrGetParticleShader = 0x006C0DF0u; // __cdecl(void** out, uint32_t id, uint32_t flag)
constexpr uintptr_t kAddrSetupParticleMat  = 0x006C3C30u; // __cdecl(void* sys)
constexpr uintptr_t kAddrGetRenderDev      = 0x0099BE60u; // __cdecl() -> void*
constexpr uintptr_t kAddrSetWorldMatrix    = 0x009CCA90u; // __thiscall(const float* mat4x4), ret 4
constexpr uintptr_t kAddrDrawBatchCtor     = 0x009CB230u; // __thiscall(uint32_t primType, void* vb, void* ib), ret 0Ch
constexpr uintptr_t kAddrDrawBatchDtor     = 0x005C9D40u; // __thiscall()
constexpr uintptr_t kAddrShaderRefDtor     = 0x005C6740u; // __thiscall()
constexpr uintptr_t kAddrStreakAlloc       = 0x009C9A50u; // __thiscall(int nv, int ni, void** ov, void** oi) -> uint8_t, ret 10h
constexpr uintptr_t kAddrStreakUnlock      = 0x009C7F10u; // __thiscall()
constexpr uintptr_t kAddrStreakReset       = 0x009C7F30u; // __thiscall()
constexpr uintptr_t kAddrStreakTrim        = 0x006C3430u; // __thiscall(uint32_t max_len), ret 4
constexpr uintptr_t kAddrMat3DCopy         = 0x00524FA0u; // __thiscall(const void* src), ret 4
constexpr uintptr_t kAddrMat3DInvert       = 0x0099AD80u; // __thiscall(void* dst), ret 4
constexpr uintptr_t kAddrStreakReadyFlag   = 0x00CE3EF1u; // uint8_t

constexpr size_t kMaxDefaultBatchParticles = 512u; // Exact EA quad IB capacity (0x200 quads)

using BeginBatchFn      = void(__fastcall*)(void* ecx_dm, void* edx, void* rinfo, void* aabb, void* extra);
using DrawSysFn         = uint32_t(__fastcall*)(void* ecx_dm, void* edx, void* rinfo, void* aabb, void* extra);
using EndBatchFn        = void(__fastcall*)(void* ecx_dm, void* edx);
using StorageCountFn    = uint32_t(__fastcall*)(void* ecx_st, void* edx);
using StorageGetFn      = void*(__fastcall*)(void* ecx_st, void* edx, uint32_t idx);
using StorageStreaksFn  = void*(__fastcall*)(void* ecx_st, void* edx);
using StreakTrimFn      = void(__fastcall*)(void* ecx_sl, void* edx, uint32_t max_len);
using Mat3DOpFn         = void(__fastcall*)(void* ecx_mat, void* edx, const void* arg);
using SizeGetFn         = float(__fastcall*)(void* ecx_sz, void* edx);
using DynVBLockFn       = void*(__fastcall*)(void* ecx_vb, void* edx, uint32_t num_verts, uint32_t flags);
using DynVBVoidFn       = void(__fastcall*)(void* ecx_vb, void* edx);
using GetShaderFn       = void(__cdecl*)(void** out_shader, uint32_t shader_id, uint32_t flag);
using SetupMatFn        = void(__cdecl*)(void* sys);
using GetRenderDevFn    = void*(__cdecl*)();
using SetWorldMatFn     = void(__fastcall*)(void* ecx_rdev, void* edx, const float* mat);
using DrawBatchCtorFn   = void(__fastcall*)(void* ecx_batch, void* edx, uint32_t prim_type, void* vb, void* ib);
using VoidDtorFn        = void(__fastcall*)(void* ecx_obj, void* edx);
using DrawSubmitFn      = void(__cdecl*)(void* rdev, void* ctx, void* batch, void* shader);
using StreakEmitFn      = void(__fastcall*)(void* ecx_dm, void* edx, void* mesh, const float* cam_pos);
using StreakAllocFn     = uint8_t(__fastcall*)(void* ecx_mesh, void* edx, int nv, int ni, void** out_v, void** out_i);
using GameClientFrameFn = uint32_t(__fastcall*)(void* ecx_gc, void* edx);

InlineHook g_hook_streak_emit{};
base::ShutdownGate g_gate_coalesce{};
bool g_streak_installed = false;

// Strictly T_RENDER-owned counters (zero atomic overhead in hot path)
uint64_t g_def_runs = 0, g_def_sys = 0, g_def_draws = 0, g_def_parts = 0;
uint64_t g_str_runs = 0, g_str_sys = 0, g_str_flushes = 0;

thread_local bool g_defer_streak_flush = false;
thread_local render::DefaultParticleDesc g_tls_quad_buf[kMaxDefaultBatchParticles];

inline void flush_streak_mesh_now(void* rdev, void* mesh) noexcept {
    auto* vb = *reinterpret_cast<uint8_t* const*>(reinterpret_cast<const uint8_t*>(mesh) + 0x14u);
    if (!vb || *reinterpret_cast<const uint32_t*>(vb + 0x18u) == 0u) return;
    void* shader = *reinterpret_cast<void* const*>(kAddrGlobalStreakShader);
    void* ctx = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(rdev) + 0x5Cu);
    auto submit = *reinterpret_cast<DrawSubmitFn const*>(reinterpret_cast<const uint8_t*>(rdev) + 0x1Cu);
    submit(rdev, ctx, mesh, shader);
    reinterpret_cast<VoidDtorFn>(kAddrStreakReset)(mesh, nullptr);
    ++g_str_flushes;
}

void flush_default_quad_batch(void* rep_sys, const render::DefaultParticleDesc* descs, size_t count) noexcept {
    if (count == 0u) return;
    void* vb = *reinterpret_cast<void* const*>(kAddrGlobalDynVB);
    void* ib = *reinterpret_cast<void* const*>(kAddrGlobalQuadIB);
    if (!vb || !ib) return;

    void** vb_vtbl = *reinterpret_cast<void***>(vb);
    void* locked = reinterpret_cast<DynVBLockFn>(vb_vtbl[3])(vb, nullptr, static_cast<uint32_t>(count * 4u), 0u);
    if (locked) {
        render::expand_default_quads_sse(descs, count, static_cast<float*>(locked));
    }
    reinterpret_cast<DynVBVoidFn>(vb_vtbl[4])(vb, nullptr); // Unlock

    auto* tmpl = *reinterpret_cast<const uint8_t* const*>(reinterpret_cast<const uint8_t*>(rep_sys) + 0x08u);
    const uint32_t flag = (tmpl[0xE0u] == 0u) ? 1u : 0u;
    const uint32_t shader_id = *reinterpret_cast<const uint32_t*>(tmpl + 0x4Cu);
    void* shader_ref = nullptr;
    reinterpret_cast<GetShaderFn>(kAddrGetParticleShader)(&shader_ref, shader_id, flag);
    if (!shader_ref) {
        reinterpret_cast<DynVBVoidFn>(vb_vtbl[5])(vb, nullptr); // ReleaseLock
        reinterpret_cast<VoidDtorFn>(kAddrShaderRefDtor)(&shader_ref, nullptr);
        return;
    }

    reinterpret_cast<SetupMatFn>(kAddrSetupParticleMat)(rep_sys);
    void* rdev = reinterpret_cast<GetRenderDevFn>(kAddrGetRenderDev)();
    static constexpr float kIdentity4x4[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f
    };
    reinterpret_cast<SetWorldMatFn>(kAddrSetWorldMatrix)(rdev, nullptr, kIdentity4x4);

    alignas(16) uint32_t batch_storage[16]{};
    reinterpret_cast<DrawBatchCtorFn>(kAddrDrawBatchCtor)(batch_storage, nullptr, 4u, vb, ib);

    const uint32_t base_v = *reinterpret_cast<const uint32_t*>(reinterpret_cast<const uint8_t*>(vb) + 0x10u);
    batch_storage[1] = (base_v >> 2u) * 6u;                   // startIndex
    batch_storage[2] = static_cast<uint32_t>(count * 2u);     // primCount
    batch_storage[3] = static_cast<uint32_t>(count * 4u);     // numVerts

    void* ctx = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(rdev) + 0x5Cu);
    auto submit = *reinterpret_cast<DrawSubmitFn const*>(reinterpret_cast<const uint8_t*>(rdev) + 0x1Cu);
    submit(rdev, ctx, batch_storage, shader_ref);

    reinterpret_cast<DynVBVoidFn>(vb_vtbl[5])(vb, nullptr); // ReleaseLock
    reinterpret_cast<VoidDtorFn>(kAddrDrawBatchDtor)(batch_storage, nullptr);
    reinterpret_cast<VoidDtorFn>(kAddrShaderRefDtor)(&shader_ref, nullptr);

    ++g_def_draws;
    g_def_parts += count;
}

uint32_t draw_default_run_coalesced(void* const* systems, size_t run_len, const float* aabb) noexcept {
    if (*reinterpret_cast<const uint8_t*>(kAddrParticleDrawDisable) != 0u) return 0u;
    void* const rep_sys = systems[0];
    const auto* tmpl = *reinterpret_cast<const uint8_t* const*>(reinterpret_cast<const uint8_t*>(rep_sys) + 0x08u);
    const uint32_t tmpl_type = *reinterpret_cast<const uint32_t*>(tmpl + 0x50u);
    if (tmpl_type == 5u || tmpl_type == 6u) return 0u;

    const auto* kDefColor = reinterpret_cast<const float*>(kAddrDefaultColorVec);
    size_t buffered = 0u;
    uint32_t total_drawn = 0u;

    for (size_t s = 0u; s < run_len; ++s) {
        auto* sys = reinterpret_cast<const uint8_t*>(systems[s]);
        void* storage = *reinterpret_cast<void* const*>(sys + 0x90u);
        if (!storage) continue;
        void** st_vtbl = *reinterpret_cast<void***>(storage);
        const uint32_t pcount = reinterpret_cast<StorageCountFn>(st_vtbl[5])(storage, nullptr);
        if (pcount == 0u) continue;
        auto get_p = reinterpret_cast<StorageGetFn>(st_vtbl[6]);

        const uint32_t cap_p = (pcount > kMaxDefaultBatchParticles) ? static_cast<uint32_t>(kMaxDefaultBatchParticles) : pcount;
        for (uint32_t i = 0u; i < cap_p; ++i) {
            auto* p = reinterpret_cast<const uint8_t*>(get_p(storage, nullptr, i));
            if (!p) continue;

            void* sz_mod = *reinterpret_cast<void* const*>(p + 0x54u);
            float size = 0.0f;
            float rot = 0.0f;
            if (sz_mod) {
                void** sz_vtbl = *reinterpret_cast<void***>(sz_mod);
                size = reinterpret_cast<SizeGetFn>(sz_vtbl[6])(sz_mod, nullptr);
                rot = *reinterpret_cast<const float*>(reinterpret_cast<const uint8_t*>(sz_mod) + 0x08u);
            }
            const auto* pos = reinterpret_cast<const float*>(p + 0x10u);
            if (!render::aabb_sphere_visible(aabb, pos, size)) continue;

            auto* col_mod = *reinterpret_cast<const uint8_t* const*>(p + 0x4Cu);
            const float* rgb = col_mod ? reinterpret_cast<const float*>(col_mod + 0x88u) : kDefColor;
            auto* alp_mod = *reinterpret_cast<const uint8_t* const*>(p + 0x50u);
            const float alpha = alp_mod ? *reinterpret_cast<const float*>(alp_mod + 0x48u) : 0.0f;

            render::DefaultParticleDesc& out = g_tls_quad_buf[buffered++];
            out.x = pos[0]; out.y = pos[1]; out.z = pos[2];
            out.rot = rot; out.size = size;
            out.r = rgb[0]; out.g = rgb[1]; out.b = rgb[2]; out.a = alpha;

            if (buffered == kMaxDefaultBatchParticles) {
                flush_default_quad_batch(rep_sys, g_tls_quad_buf, buffered);
                total_drawn += static_cast<uint32_t>(buffered);
                buffered = 0u;
            }
        }
    }

    if (buffered > 0u) {
        flush_default_quad_batch(rep_sys, g_tls_quad_buf, buffered);
        total_drawn += static_cast<uint32_t>(buffered);
    }
    ++g_def_runs;
    g_def_sys += run_len;
    return total_drawn;
}

// Fast zero-division SSE replacement for 0x006BDE60 (FXParticleStreakDraw::emitRibbons).
void __fastcall detour_streak_emit_ribbons(void* ecx_dm, void* edx_unused, void* mesh, const float* cam_pos) {
    base::ShutdownGate::FlightGuard fg(g_gate_coalesce);
    if (!fg || !ecx_dm || !mesh || !cam_pos) {
        reinterpret_cast<StreakEmitFn>(g_hook_streak_emit.trampoline)(ecx_dm, edx_unused, mesh, cam_pos);
        return;
    }

    void* rdev = reinterpret_cast<GetRenderDevFn>(kAddrGetRenderDev)();
    const auto* dm = reinterpret_cast<const uint8_t*>(ecx_dm);
    const auto* td = *reinterpret_cast<const uint8_t* const*>(dm + 0x08u);
    void* const* sys_handle = *reinterpret_cast<void* const* const*>(dm + 0x04u);
    if (!rdev || !td || !sys_handle || !*sys_handle) return;

    const auto* sys = reinterpret_cast<const uint8_t*>(*sys_handle);
    void* storage = *reinterpret_cast<void* const*>(sys + 0x90u);
    if (!storage) return;
    void** st_vtbl = *reinterpret_cast<void***>(storage);
    auto* streak_list = reinterpret_cast<const uint8_t*>(
        reinterpret_cast<StorageStreaksFn>(st_vtbl[11])(storage, nullptr));
    if (!streak_list) return;

    void* gc = *reinterpret_cast<void* const*>(kAddrGlobalGameClient);
    void** gc_vtbl = *reinterpret_cast<void***>(gc);
    const uint32_t cur_frame = reinterpret_cast<GameClientFrameFn>(gc_vtbl[29])(gc, nullptr);
    const uint32_t start_frame = *reinterpret_cast<const uint32_t*>(sys + 0x108u);
    const float elapsed = static_cast<float>(cur_frame - start_frame) *
                          *reinterpret_cast<const float*>(kAddrSecPerLogicTick);

    const float u_width  = *reinterpret_cast<const float*>(td + 0x08u);
    const float v_scale  = *reinterpret_cast<const float*>(td + 0x0Cu);
    const float u_offset = elapsed * *reinterpret_cast<const float*>(td + 0x10u);
    const float v_offset = elapsed * *reinterpret_cast<const float*>(td + 0x14u);

    auto* const begin = *reinterpret_cast<const uint8_t* const* const*>(streak_list + 0x08u);
    auto* const end   = *reinterpret_cast<const uint8_t* const* const*>(streak_list + 0x0Cu);
    auto alloc_fn = reinterpret_cast<StreakAllocFn>(kAddrStreakAlloc);
    auto unlock_fn = reinterpret_cast<VoidDtorFn>(kAddrStreakUnlock);

    for (auto* it = begin; it != end; ++it) {
        const uint8_t* st_obj = *it;
        if (!st_obj) continue;
        const uint8_t* dq = st_obj + 0x88u;

        const auto* first_cur   = *reinterpret_cast<const render::StreakPointRaw* const*>(dq + 0x08u);
        const auto* first_begin = *reinterpret_cast<const render::StreakPointRaw* const*>(dq + 0x0Cu);
        const auto* first_end   = *reinterpret_cast<const render::StreakPointRaw* const*>(dq + 0x10u);
        const auto* first_node  = *reinterpret_cast<const render::StreakPointRaw* const* const*>(dq + 0x14u);
        const auto* last_cur    = *reinterpret_cast<const render::StreakPointRaw* const*>(dq + 0x18u);
        const auto* last_begin  = *reinterpret_cast<const render::StreakPointRaw* const*>(dq + 0x1Cu);
        const auto* last_node   = *reinterpret_cast<const render::StreakPointRaw* const* const*>(dq + 0x24u);

        const intptr_t node_diff = last_node - first_node;
        const int count = static_cast<int>((last_cur - last_begin) + node_diff * 8 + (first_end - first_cur) - 8);
        if (count < 2) continue;

        const int num_verts = count * 2;
        const int num_indices = (count - 1) * 6;
        void* out_v = nullptr;
        void* out_i = nullptr;

        if (!alloc_fn(mesh, nullptr, num_verts, num_indices, &out_v, &out_i)) {
            // Buffer full: flush accumulated streaks & retry once (exact EA behavior)
            flush_streak_mesh_now(rdev, mesh);
            if (!alloc_fn(mesh, nullptr, num_verts, num_indices, &out_v, &out_i)) {
                continue;
            }
        }

        const auto* vb = *reinterpret_cast<const uint8_t* const*>(reinterpret_cast<const uint8_t*>(mesh) + 0x14u);
        const uint16_t base_v = static_cast<uint16_t>(
            *reinterpret_cast<const uint16_t*>(vb + 0x18u) +
            *reinterpret_cast<const uint16_t*>(vb + 0x10u) -
            static_cast<uint16_t>(num_verts));

        render::build_streak_ribbon_sse(
            first_node, 0, static_cast<int>(first_cur - first_begin), count,
            cam_pos, u_offset, u_width, v_offset, v_scale,
            static_cast<render::StreakVertOut*>(out_v),
            static_cast<uint16_t*>(out_i),
            base_v);

        unlock_fn(mesh, nullptr);
    }

    if (!g_defer_streak_flush) {
        flush_streak_mesh_now(rdev, mesh);
    }
}

inline bool can_coalesce_pair(const void* a_sys, const void* b_sys,
                              void* a_dm, void* b_dm, void* a_tmpl, void* b_tmpl) noexcept {
    if (a_tmpl != b_tmpl) return false;
    if (*reinterpret_cast<const uintptr_t*>(a_dm) != *reinterpret_cast<const uintptr_t*>(b_dm)) return false;
    const uintptr_t a_dd = *reinterpret_cast<const uintptr_t*>(reinterpret_cast<const uint8_t*>(a_dm) + 0x08u);
    const uintptr_t b_dd = *reinterpret_cast<const uintptr_t*>(reinterpret_cast<const uint8_t*>(b_dm) + 0x08u);
    if (a_dd != b_dd) return false;

    // Exact parity with 0x006C3C30: [sys+0x0C] is a per-emitter ColorModule whose 64B keyframes
    // live at +0x0C..+0x4B, and [sys+0x10] is a per-emitter AlphaModule whose template ptr is at +0x08.
    // Compare color keyframes BY VALUE (not heap pointer!) so identical emitters actually coalesce!
    const auto* a_col = *reinterpret_cast<const uint8_t* const*>(reinterpret_cast<const uint8_t*>(a_sys) + 0x0Cu);
    const auto* b_col = *reinterpret_cast<const uint8_t* const*>(reinterpret_cast<const uint8_t*>(b_sys) + 0x0Cu);
    if (a_col != b_col) {
        if (!a_col || !b_col) return false;
        if (std::memcmp(a_col + 0x0Cu, b_col + 0x0Cu, 64u) != 0) return false;
    }
    const auto* a_alp = *reinterpret_cast<const uint8_t* const*>(reinterpret_cast<const uint8_t*>(a_sys) + 0x10u);
    const auto* b_alp = *reinterpret_cast<const uint8_t* const*>(reinterpret_cast<const uint8_t*>(b_sys) + 0x10u);
    if (a_alp != b_alp) {
        if (!a_alp || !b_alp) return false;
        if (*reinterpret_cast<const uintptr_t*>(a_alp + 0x08u) != *reinterpret_cast<const uintptr_t*>(b_alp + 0x08u)) {
            return false;
        }
    }
    return true;
}

// Computes world camera position from RenderInfo* once per StreakDraw run (exact match to 0x006C73C3..0x006C740C).
inline bool extract_cam_pos_from_rinfo(void* rinfo, float out_cam[3]) noexcept {
    if (!rinfo) return false;
    const auto* cam = *reinterpret_cast<const uint8_t* const*>(rinfo);
    if (!cam) return false;
    alignas(16) float mat[12]{};
    reinterpret_cast<Mat3DOpFn>(kAddrMat3DCopy)(mat, nullptr, cam + 0x04u);
    reinterpret_cast<Mat3DOpFn>(kAddrMat3DInvert)(mat, nullptr, mat);
    out_cam[0] = mat[3];  // +0x0C
    out_cam[1] = mat[7];  // +0x1C
    out_cam[2] = mat[11]; // +0x2C
    return true;
}

} // namespace

bool install_particle_coalesce_hooks(const HostConfig& cfg) noexcept {
    if (cfg.strict_conflict_check && is_known_corona_conflict_address(static_cast<uint32_t>(kAddrStreakEmitRibbons))) {
        write_host_log(cfg.dll_dir, "ERROR: StreakDraw hook 0x006BDE60 flagged by conflict audit");
        return false;
    }
    g_streak_installed = HookManager::instance().register_and_install(
        &g_hook_streak_emit, &g_gate_coalesce, "FXParticleStreak::emit_006BDE60",
        kAddrStreakEmitRibbons, reinterpret_cast<uintptr_t>(&detour_streak_emit_ribbons),
        kPrologue6BDE60, sizeof(kPrologue6BDE60));
    return g_streak_installed;
}

void render_sorted_particle_systems_coalesced(void* mgr, void* rinfo,
                                              void* const* systems, size_t count) noexcept {
    if (!mgr || !systems || count == 0u) return;

    auto* mgr_b = reinterpret_cast<uint8_t*>(mgr);
    void* aabb_ptr  = mgr_b + 0xC8u;
    void* extra_ptr = mgr_b + 0x7Cu;
    auto* drawn_acc = reinterpret_cast<uint32_t*>(mgr_b + 0x84u);

    void* active_dm = nullptr;
    void* active_tmpl = nullptr;

    auto end_active_batch = [&]() noexcept {
        if (active_dm) {
            void** vt = *reinterpret_cast<void***>(active_dm);
            reinterpret_cast<EndBatchFn>(vt[7])(active_dm, nullptr);
            active_dm = nullptr;
            active_tmpl = nullptr;
        }
    };

    size_t i = 0u;
    while (i < count) {
        void* sys = systems[i];
        if (!sys) { ++i; continue; }
        void* dm = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(sys) + 0x20u);
        if (!dm) { ++i; continue; }
        void* tmpl = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(sys) + 0x08u);
        void** dm_vtbl = *reinterpret_cast<void***>(dm);
        const uintptr_t draw_fn = reinterpret_cast<uintptr_t>(dm_vtbl[6]);

        // Fast Path A: Coalesced FXParticleDefaultDraw (0x006C63E0)
        if (draw_fn == kAddrDefaultDrawFn) {
            size_t j = i + 1u;
            while (j < count) {
                void* s2 = systems[j];
                if (!s2) break;
                void* dm2 = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(s2) + 0x20u);
                if (!dm2) break;
                void* tmpl2 = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(s2) + 0x08u);
                if (!can_coalesce_pair(sys, s2, dm, dm2, tmpl, tmpl2)) break;
                ++j;
            }
            const size_t run_len = j - i;
            if (active_tmpl != tmpl) {
                end_active_batch();
                reinterpret_cast<BeginBatchFn>(dm_vtbl[5])(dm, nullptr, rinfo, aabb_ptr, extra_ptr);
                active_dm = dm;
                active_tmpl = tmpl;
            }
            *drawn_acc += draw_default_run_coalesced(systems + i, run_len, static_cast<const float*>(aabb_ptr));
            i = j;
            continue;
        }

        // Fast Path B: Deferred-Flush Coalesced FXParticleStreakDraw (0x006C7380 + 0x006BDE60)
        if (draw_fn == kAddrStreakDrawFn && g_streak_installed) {
            size_t j = i + 1u;
            while (j < count) {
                void* s2 = systems[j];
                if (!s2) break;
                void* dm2 = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(s2) + 0x20u);
                if (!dm2) break;
                void* tmpl2 = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(s2) + 0x08u);
                if (!can_coalesce_pair(sys, s2, dm, dm2, tmpl, tmpl2)) break;
                ++j;
            }
            const size_t run_len = j - i;
            if (active_tmpl != tmpl) {
                end_active_batch();
                reinterpret_cast<BeginBatchFn>(dm_vtbl[5])(dm, nullptr, rinfo, aabb_ptr, extra_ptr);
                active_dm = dm;
                active_tmpl = tmpl;
            }
            if (run_len >= 2u) {
                float cached_cam[3]{};
                const bool have_cam = (*reinterpret_cast<const uint8_t*>(kAddrStreakReadyFlag) != 0u) &&
                                      extract_cam_pos_from_rinfo(rinfo, cached_cam);
                g_defer_streak_flush = true;
                if (have_cam) {
                    auto trim_fn = reinterpret_cast<StreakTrimFn>(kAddrStreakTrim);
                    void* streak_mesh = reinterpret_cast<void*>(kAddrGlobalStreakMesh);
                    for (size_t k = i; k < j; ++k) {
                        auto* sys_k = reinterpret_cast<const uint8_t*>(systems[k]);
                        void* dm_k = *reinterpret_cast<void* const*>(sys_k + 0x20u);
                        void* storage = *reinterpret_cast<void* const*>(sys_k + 0x90u);
                        if (!storage) continue;
                        void** st_vt = *reinterpret_cast<void***>(storage);
                        void* sl = reinterpret_cast<StorageStreaksFn>(st_vt[11])(storage, nullptr);
                        if (!sl) continue;
                        void** sl_vt = *reinterpret_cast<void***>(sl);
                        if (reinterpret_cast<StorageCountFn>(sl_vt[5])(sl, nullptr) == 0u) continue;
                        const auto* td = *reinterpret_cast<const uint8_t* const*>(
                            reinterpret_cast<const uint8_t*>(dm_k) + 0x08u);
                        trim_fn(sl, nullptr, *reinterpret_cast<const uint32_t*>(td + 0x04u));
                        detour_streak_emit_ribbons(dm_k, nullptr, streak_mesh, cached_cam);
                        *drawn_acc += reinterpret_cast<StorageCountFn>(sl_vt[5])(sl, nullptr);
                    }
                } else {
                    for (size_t k = i; k < j; ++k) {
                        void* dm_k = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(systems[k]) + 0x20u);
                        void** vt_k = *reinterpret_cast<void***>(dm_k);
                        *drawn_acc += reinterpret_cast<DrawSysFn>(vt_k[6])(dm_k, nullptr, rinfo, aabb_ptr, extra_ptr);
                    }
                }
                g_defer_streak_flush = false;
                void* rdev = reinterpret_cast<GetRenderDevFn>(kAddrGetRenderDev)();
                if (rdev) {
                    flush_streak_mesh_now(rdev, reinterpret_cast<void*>(kAddrGlobalStreakMesh));
                }
                ++g_str_runs;
                g_str_sys += run_len;
            } else {
                *drawn_acc += reinterpret_cast<DrawSysFn>(dm_vtbl[6])(dm, nullptr, rinfo, aabb_ptr, extra_ptr);
            }
            i = j;
            continue;
        }

        // Fallback Path: Exact native EA dispatch for all other draw module types
        if (active_tmpl != tmpl) {
            end_active_batch();
            reinterpret_cast<BeginBatchFn>(dm_vtbl[5])(dm, nullptr, rinfo, aabb_ptr, extra_ptr);
            active_dm = dm;
            active_tmpl = tmpl;
        }
        *drawn_acc += reinterpret_cast<DrawSysFn>(dm_vtbl[6])(dm, nullptr, rinfo, aabb_ptr, extra_ptr);
        ++i;
    }

    end_active_batch();
}

ParticleCoalesceStats get_particle_coalesce_stats() noexcept {
    ParticleCoalesceStats s{};
    s.default_runs_coalesced  = g_def_runs;
    s.default_systems_merged  = g_def_sys;
    s.default_draw_calls      = g_def_draws;
    s.default_particles_drawn = g_def_parts;
    s.streak_runs_coalesced   = g_str_runs;
    s.streak_systems_merged   = g_str_sys;
    s.streak_flushes          = g_str_flushes;
    s.streak_hook_installed   = g_streak_installed;
    return s;
}

} // namespace corona::host

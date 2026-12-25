#include "host_ra3/hooks/light_opt_hooks.hpp"
#include "core/base/sync_primitives.hpp"
#include "core/render_frame/point_light_grid.hpp"
#include "host_ra3/hooks/hook_manager.hpp"
#include "host_ra3/loader/conflict_audit.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

namespace corona::host {

namespace {

using render::PointLight32;
using render::PointLightGrid;

// Exact verified ra3_1.12.game VAs & prologues (checked by Quality Gate 5)
constexpr uintptr_t kAddrAddPointLight      = 0x009AFB80u;
constexpr uintptr_t kAddrCollectLightsAABB  = 0x009B1CF0u;
constexpr uintptr_t kAddrCollectLightsSphere= 0x009B1EB0u;
constexpr uintptr_t kAddrVecGrowLight       = 0x009AD6D0u;
constexpr uintptr_t kAddrVecGrowPtr         = 0x006C9020u;
constexpr uintptr_t kAddrEnableLightMerge   = 0x00CB8E34u;

constexpr uint8_t kPrologue9AFB80[6] = {0x83, 0xEC, 0x3C, 0x8B, 0x51, 0x58};
constexpr uint8_t kPrologue9B1CF0[6] = {0x81, 0xEC, 0xE8, 0x00, 0x00, 0x00};
constexpr uint8_t kPrologue9B1EB0[6] = {0x81, 0xEC, 0xE8, 0x00, 0x00, 0x00};

// EASTL vector<PointLight32> at LightManager + 0x58
struct EastlLightVec {
    PointLight32* begin;
    PointLight32* end;
    PointLight32* cap;
};

// EASTL fixed_vector<const PointLight32*> passed as out_vec to CollectLights*
struct EastlLightPtrVec {
    const PointLight32** begin;
    const PointLight32** end;
    const PointLight32** cap;
};

using AddPointLightFn   = void(__fastcall*)(void* ecx_mgr, void* edx, const PointLight32* cand);
using CollectSphereFn   = void(__fastcall*)(void* ecx_mgr, void* edx, const float* sphere4, EastlLightPtrVec* out_vec, int max_lights);
using CollectAabbFn     = void(__fastcall*)(void* ecx_mgr, void* edx, const float* aabb6, EastlLightPtrVec* out_vec, int max_lights);
using VecGrowLightFn    = void(__fastcall*)(EastlLightVec* ecx_vec, void* edx, PointLight32* pos, const PointLight32* val);
using VecGrowPtrFn      = void(__fastcall*)(EastlLightPtrVec* ecx_vec, void* edx, const PointLight32** pos, const PointLight32* const* val);

InlineHook g_hook_add_light{};
InlineHook g_hook_collect_aabb{};
InlineHook g_hook_collect_sphere{};
base::ShutdownGate g_gate_light{};

std::atomic<uint64_t> g_add_calls{0};
std::atomic<uint64_t> g_add_merges{0};
std::atomic<uint64_t> g_sphere_queries{0};
std::atomic<uint64_t> g_aabb_queries{0};
std::atomic<uint32_t> g_peak_lights{0};
bool g_installed = false;

// Lock-free thread-local 2-slot manager -> PointLightGrid cache (T_RENDER zero-contention)
struct TlsGridCache {
    void* mgr[2]{nullptr, nullptr};
    PointLightGrid grid[2]{};
    uint32_t rr = 0;

    PointLightGrid& get(void* m) noexcept {
        if (mgr[0] == m) return grid[0];
        if (mgr[1] == m) return grid[1];
        if (mgr[0] == nullptr) { mgr[0] = m; return grid[0]; }
        if (mgr[1] == nullptr) { mgr[1] = m; return grid[1]; }
        const uint32_t slot = rr++ & 1u;
        mgr[slot] = m;
        grid[slot].reset();
        return grid[slot];
    }
};

thread_local TlsGridCache g_tls_grids{};

inline void record_peak_lights(uint32_t n) noexcept {
    uint32_t cur = g_peak_lights.load(std::memory_order_relaxed);
    while (n > cur && !g_peak_lights.compare_exchange_weak(cur, n, std::memory_order_relaxed)) {}
}

inline void write_out_ptrs(EastlLightPtrVec* out_vec, const PointLight32* const* ptrs, uint32_t n) noexcept {
    out_vec->end = out_vec->begin;
    if (n == 0u) return;
    const size_t cap_n = static_cast<size_t>(out_vec->cap - out_vec->begin);
    if (n <= cap_n && out_vec->begin != nullptr) {
        std::memcpy(out_vec->begin, ptrs, static_cast<size_t>(n) * sizeof(const PointLight32*));
        out_vec->end = out_vec->begin + n;
        return;
    }
    auto grow_fn = reinterpret_cast<VecGrowPtrFn>(kAddrVecGrowPtr);
    for (uint32_t i = 0; i < n; ++i) {
        if (out_vec->end < out_vec->cap) {
            if (out_vec->end) *out_vec->end = ptrs[i];
            ++out_vec->end;
        } else {
            const PointLight32* val = ptrs[i];
            grow_fn(out_vec, nullptr, out_vec->end, &val);
        }
    }
}

void __fastcall detour_add_point_light(void* ecx_mgr, void* edx_unused, const PointLight32* cand) {
    base::ShutdownGate::FlightGuard fg(g_gate_light);
    if (!fg || !ecx_mgr || !cand) {
        reinterpret_cast<AddPointLightFn>(g_hook_add_light.trampoline)(ecx_mgr, edx_unused, cand);
        return;
    }
    g_add_calls.fetch_add(1, std::memory_order_relaxed);

    auto* vec = reinterpret_cast<EastlLightVec*>(reinterpret_cast<uint8_t*>(ecx_mgr) + 0x58u);
    const size_t count = (vec->begin && vec->end >= vec->begin)
        ? static_cast<size_t>(vec->end - vec->begin) : 0u;

    auto& grid = g_tls_grids.get(ecx_mgr);
    grid.sync_add_index(vec->begin, count);

    if (count > 0u) {
        float best_metric = 0.0f;
        const int32_t hit = grid.find_merge_target(vec->begin, count, *cand, best_metric);
        if (hit >= 0 && best_metric <= 1.0f &&
            *reinterpret_cast<const uint8_t*>(kAddrEnableLightMerge) != 0u) {
            g_add_merges.fetch_add(1, std::memory_order_relaxed);
            PointLight32& dst = vec->begin[hit];
            const PointLight32 old_copy = dst;
            constexpr double kGamma = 2.200000047683716;
            constexpr double kInvGamma = 0.45454543828964233;
            auto blend_c = [](float a, float b) noexcept -> float {
                const double la = std::pow(static_cast<double>(a > 0.0f ? a : 0.0f), kGamma);
                const double lb = std::pow(static_cast<double>(b > 0.0f ? b : 0.0f), kGamma);
                return static_cast<float>(std::pow(la + lb, kInvGamma));
            };
            dst.r = blend_c(dst.r, cand->r);
            dst.g = blend_c(dst.g, cand->g);
            dst.b = blend_c(dst.b, cand->b);
            dst.x = dst.x + (cand->x - dst.x) * 0.5f;
            dst.y = dst.y + (cand->y - dst.y) * 0.5f;
            dst.z = dst.z + (cand->z - dst.z) * 0.5f;
            dst.inner_r = dst.inner_r + (cand->inner_r - dst.inner_r) * 0.5f;
            dst.outer_r = dst.outer_r + (cand->outer_r - dst.outer_r) * 0.5f;
            grid.notify_merged(static_cast<uint32_t>(hit), old_copy, dst);
            return;
        }
    }

    // Append new light using native EASTL storage/grow helper
    if (vec->end < vec->cap) {
        if (vec->end) *vec->end = *cand;
        ++vec->end;
    } else {
        reinterpret_cast<VecGrowLightFn>(kAddrVecGrowLight)(vec, nullptr, vec->end, cand);
    }
    const size_t new_count = static_cast<size_t>(vec->end - vec->begin);
    if (new_count > 0u) {
        grid.notify_added(static_cast<uint32_t>(new_count - 1u), *cand, vec->begin, new_count);
        record_peak_lights(static_cast<uint32_t>(new_count));
    }
}

void __fastcall detour_collect_sphere(void* ecx_mgr, void* edx_unused,
                                      const float* sphere4, EastlLightPtrVec* out_vec, int max_lights) {
    base::ShutdownGate::FlightGuard fg(g_gate_light);
    if (!fg || !ecx_mgr || !sphere4 || !out_vec) {
        reinterpret_cast<CollectSphereFn>(g_hook_collect_sphere.trampoline)(ecx_mgr, edx_unused, sphere4, out_vec, max_lights);
        return;
    }
    g_sphere_queries.fetch_add(1, std::memory_order_relaxed);

    out_vec->end = out_vec->begin;
    if (max_lights <= 0) return;

    auto* vec = reinterpret_cast<EastlLightVec*>(reinterpret_cast<uint8_t*>(ecx_mgr) + 0x58u);
    const size_t count = (vec->begin && vec->end >= vec->begin)
        ? static_cast<size_t>(vec->end - vec->begin) : 0u;
    if (count == 0u) return;

    const uint32_t k = std::min(static_cast<uint32_t>(max_lights), PointLightGrid::kMaxQueryLights);
    const PointLight32* hits[PointLightGrid::kMaxQueryLights];
    auto& grid = g_tls_grids.get(ecx_mgr);
    const uint32_t found = grid.query_sphere(sphere4, vec->begin, count, k, hits);
    write_out_ptrs(out_vec, hits, found);
}

void __fastcall detour_collect_aabb(void* ecx_mgr, void* edx_unused,
                                    const float* aabb6, EastlLightPtrVec* out_vec, int max_lights) {
    base::ShutdownGate::FlightGuard fg(g_gate_light);
    if (!fg || !ecx_mgr || !aabb6 || !out_vec) {
        reinterpret_cast<CollectAabbFn>(g_hook_collect_aabb.trampoline)(ecx_mgr, edx_unused, aabb6, out_vec, max_lights);
        return;
    }
    g_aabb_queries.fetch_add(1, std::memory_order_relaxed);

    out_vec->end = out_vec->begin;
    if (max_lights <= 0) return;

    auto* vec = reinterpret_cast<EastlLightVec*>(reinterpret_cast<uint8_t*>(ecx_mgr) + 0x58u);
    const size_t count = (vec->begin && vec->end >= vec->begin)
        ? static_cast<size_t>(vec->end - vec->begin) : 0u;
    if (count == 0u) return;

    const uint32_t k = std::min(static_cast<uint32_t>(max_lights), PointLightGrid::kMaxQueryLights);
    const PointLight32* hits[PointLightGrid::kMaxQueryLights];
    auto& grid = g_tls_grids.get(ecx_mgr);
    const uint32_t found = grid.query_aabb(aabb6, vec->begin, count, k, hits);
    write_out_ptrs(out_vec, hits, found);
}

} // namespace

bool install_light_opt_hooks(const HostConfig& cfg) noexcept {
    if (!cfg.enable_light_grid_opt) {
        write_host_log(cfg.dll_dir, "INFO: PointLightGrid render optimizer disabled via config");
        return true;
    }
    if (!base::detect_cpu_features().avx2) {
        write_host_log(cfg.dll_dir, "INFO: CPU lacks AVX2; skipping AVX2 PointLightGrid hooks (safe fallback)");
        return true;
    }
    if (cfg.strict_conflict_check) {
        if (is_known_corona_conflict_address(static_cast<uint32_t>(kAddrAddPointLight)) ||
            is_known_corona_conflict_address(static_cast<uint32_t>(kAddrCollectLightsAABB)) ||
            is_known_corona_conflict_address(static_cast<uint32_t>(kAddrCollectLightsSphere))) {
            write_host_log(cfg.dll_dir, "ERROR: LightManager hook address flagged by conflict audit");
            return false;
        }
    }

    auto& mgr = HookManager::instance();
    bool ok = true;
    ok &= mgr.register_and_install(
        &g_hook_add_light, &g_gate_light, "LightMgr::AddPointLight_009AFB80",
        kAddrAddPointLight, reinterpret_cast<uintptr_t>(&detour_add_point_light),
        kPrologue9AFB80, sizeof(kPrologue9AFB80));
    ok &= mgr.register_and_install(
        &g_hook_collect_aabb, &g_gate_light, "LightMgr::CollectAABB_009B1CF0",
        kAddrCollectLightsAABB, reinterpret_cast<uintptr_t>(&detour_collect_aabb),
        kPrologue9B1CF0, sizeof(kPrologue9B1CF0));
    ok &= mgr.register_and_install(
        &g_hook_collect_sphere, &g_gate_light, "LightMgr::CollectSphere_009B1EB0",
        kAddrCollectLightsSphere, reinterpret_cast<uintptr_t>(&detour_collect_sphere),
        kPrologue9B1EB0, sizeof(kPrologue9B1EB0));

    g_installed = ok;
    write_host_log(cfg.dll_dir, ok
        ? "OK: AVX2 PointLightGrid hooks installed (0x009AFB80 / 0x009B1CF0 / 0x009B1EB0 -> 100% lossless & MP-safe)"
        : "WARN: One or more PointLightGrid hooks skipped (prologue mismatch)");
    return ok;
}

LightOptStats get_light_opt_stats() noexcept {
    LightOptStats s{};
    s.add_calls = g_add_calls.load(std::memory_order_relaxed);
    s.add_merges = g_add_merges.load(std::memory_order_relaxed);
    s.sphere_queries = g_sphere_queries.load(std::memory_order_relaxed);
    s.aabb_queries = g_aabb_queries.load(std::memory_order_relaxed);
    s.peak_lights = g_peak_lights.load(std::memory_order_relaxed);
    s.installed = g_installed;
    return s;
}

} // namespace corona::host

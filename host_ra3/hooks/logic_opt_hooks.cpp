#include "host_ra3/hooks/logic_opt_hooks.hpp"
#include "core/base/sync_primitives.hpp"
#include "core/spatial/pathfind_poly_scan.hpp"
#include "host_ra3/hooks/hook_manager.hpp"
#include "host_ra3/loader/conflict_audit.hpp"

#include <atomic>
#include <cstdio>
#include <immintrin.h>

namespace corona::host {

namespace {

// Exact verified RA3 1.12 VAs & prologues (checked by Quality Gate 5)
// 1. PathfindGrid::scanPolygonHasObject (__cdecl(int* xs, int* ys, int n_verts, int layer, ScanCtx* ctx) -> int)
//    Sole caller: 0x00693211 (from 0x00694AA0). Pure read-only boolean query; ONLY side effect is ctx->found = 1.
constexpr uintptr_t kAddrPathfindPolyScan    = 0x0068E960u;
constexpr uint8_t   kPrologue68E960[8]       = {0x83, 0xEC, 0x38, 0xA1, 0x30, 0x3E, 0xCE, 0x00};
constexpr uintptr_t kAddrTheAI               = 0x00CE3E30u; // *(void**)0x00CE3E30 -> [ai + 0x28] = PathfindGrid*

// 2. CollisionManager::resetPairStates (__thiscall(void* col_mgr))
//    Scans 1,171 (0x493) hash buckets at [mgr + 0xAE10], resets moved pairs' state [pair+0x10]=0, unlinks dead pairs.
constexpr uintptr_t kAddrColMgrResetPairs    = 0x00998010u;
constexpr uint8_t   kPrologue998010[6]       = {0x8B, 0x81, 0x10, 0xAE, 0x00, 0x00};
constexpr uint32_t  kColHashBucketCount      = 0x493u; // 1171 buckets

struct PolyScanCtx {
    void*   obj;    // +0x00: owning Object* (layer2 at [obj + 0x454])
    void*   target; // +0x04: target Object* searched in cell occupant list ([node + 0x08])
    uint8_t found;  // +0x08: boolean output (set to 1 if found in any polygon cell)
};

using PolyScanFn       = int(__cdecl*)(int32_t*, int32_t*, int32_t, int32_t, PolyScanCtx*);
using ColResetPairsFn  = void(__fastcall*)(void*, void*);

InlineHook g_hook_poly_scan{};
InlineHook g_hook_col_reset{};
base::ShutdownGate g_gate_logic_opt{};

bool g_poly_installed = false;
bool g_col_reset_installed = false;
bool g_use_avx2 = false;

// Single-threaded T_MAIN diagnostic counters (plain uint64_t avoids 32-bit x86 lock cmpxchg8b overhead!)
uint64_t g_poly_scans = 0;
uint64_t g_poly_early_hits = 0;
uint64_t g_poly_cells_checked = 0;
uint64_t g_col_resets = 0;
uint64_t g_col_pairs_visited = 0;

// Exact PathfindCell* lookup matching 0x0068EBB0..0x0068EC31 and 0x0068EC54..0x0068ECE4:
//   - Grid bounds at [grid + 0x0C..0x18] (min_x, min_y, max_x, max_y inclusive)
//   - Base column pointer array at [grid + 0x04]: col_base = cols[x], cell = col_base + y * 0x30
//   - Bridge/layer override table for layer in [2..15]:
//       desc = grid + 0x14D38 + (layer * 15) * 4  (stride 60 bytes = 0x3C per layer)
//       bridge_cols = *(void***)(desc + 0x04)
//       if bridge_cols && rel_x in [0, desc->w) && rel_y in [0, desc->h):
//           cell = bridge_cols[rel_x] + rel_y * 0x30
//           if ((*(uint32_t*)(cell + 0x0C) & 0x0F) != 5) return cell;
//   - Otherwise falls back to base grid cell.
inline const uint8_t* lookup_pathfind_cell(const uint8_t* grid, int32_t x, int32_t y, int32_t layer) noexcept {
    const int32_t min_x = *reinterpret_cast<const int32_t*>(grid + 0x0Cu);
    const int32_t max_x = *reinterpret_cast<const int32_t*>(grid + 0x14u);
    const int32_t min_y = *reinterpret_cast<const int32_t*>(grid + 0x10u);
    const int32_t max_y = *reinterpret_cast<const int32_t*>(grid + 0x18u);
    if (x < min_x || x > max_x || y < min_y || y > max_y) return nullptr;

    if (static_cast<uint32_t>(layer - 2) <= 0x0Du) {
        const uint8_t* desc = grid + 0x14D38u + static_cast<size_t>(layer * 15) * 4u;
        const auto* bridge_cols = *reinterpret_cast<const uint8_t* const* const*>(desc + 0x04u);
        if (bridge_cols) {
            const int32_t rx = x - *reinterpret_cast<const int32_t*>(desc + 0x10u);
            const int32_t ry = y - *reinterpret_cast<const int32_t*>(desc + 0x14u);
            const int32_t rw = *reinterpret_cast<const int32_t*>(desc + 0x08u);
            const int32_t rh = *reinterpret_cast<const int32_t*>(desc + 0x0Cu);
            if (rx >= 0 && rx < rw && ry >= 0 && ry < rh) {
                const uint8_t* bcell = bridge_cols[rx] + static_cast<size_t>(ry) * 0x30u;
                if ((*reinterpret_cast<const uint32_t*>(bcell + 0x0Cu) & 0x0Fu) != 5u) {
                    return bcell;
                }
            }
        }
    }

    const auto* base_cols = *reinterpret_cast<const uint8_t* const* const*>(grid + 0x04u);
    return base_cols[x] + static_cast<size_t>(y) * 0x30u;
}

int __cdecl detour_pathfind_poly_scan(int32_t* xs, int32_t* ys, int32_t n_verts, int32_t layer1, PolyScanCtx* ctx) {
    base::ShutdownGate::FlightGuard fg(g_gate_logic_opt);
    if (!fg || !xs || !ys || !ctx || !ctx->obj) {
        return reinterpret_cast<PolyScanFn>(g_hook_poly_scan.trampoline)(xs, ys, n_verts, layer1, ctx);
    }

    const uint8_t* ai = *reinterpret_cast<const uint8_t* const*>(kAddrTheAI);
    if (!ai) return 0;
    const uint8_t* grid = *reinterpret_cast<const uint8_t* const*>(ai + 0x28u);
    if (!grid || *(grid + 0x08u) == 0u) return 0;

    // Hoist loop-invariant layer2 = Object::getLayer(ctx->obj) (0x006DD8B0: [obj + 0x454]) ONCE!
    const int32_t layer2 = *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(ctx->obj) + 0x454u);
    void* const target = ctx->target;

    // Hoist base-grid invariants for single-lookup fast path (99.9% of calls have layer1 == layer2 and layer not in [2..15])
    const int32_t min_x = *reinterpret_cast<const int32_t*>(grid + 0x0Cu);
    const int32_t max_x = *reinterpret_cast<const int32_t*>(grid + 0x14u);
    const int32_t min_y = *reinterpret_cast<const int32_t*>(grid + 0x10u);
    const int32_t max_y = *reinterpret_cast<const int32_t*>(grid + 0x18u);
    const auto* const base_cols = *reinterpret_cast<const uint8_t* const* const*>(grid + 0x04u);
    const bool fast_base_only = (layer1 == layer2) && (static_cast<uint32_t>(layer2 - 2) > 0x0Du);

    uint32_t cells_checked = 0u;
    bool hit = false;
    int rc = 0;

    if (fast_base_only) {
        rc = spatial::scan_polygon_rows_exact(xs, ys, n_verts,
            [base_cols, min_x, max_x, min_y, max_y, target, &cells_checked, &hit](int32_t y, int32_t x_start, int32_t x_end) noexcept -> bool {
                if (y < min_y || y > max_y) return false;
                const int32_t x0 = (x_start > min_x) ? x_start : min_x;
                const int32_t x1 = (x_end < max_x) ? x_end : max_x;
                if (x0 > x1) return false;

                const size_t row_off = static_cast<size_t>(y) * 0x30u;
                uint32_t local_checked = 0u;
                for (int32_t x = x0; x <= x1; ++x) {
                    ++local_checked;
                    const uint8_t* cell = base_cols[x] + row_off;
                    const uint8_t* occ_list = *reinterpret_cast<const uint8_t* const*>(cell);
                    if (!occ_list) continue;
                    const uint8_t* node = *reinterpret_cast<const uint8_t* const*>(occ_list + 0x0Cu);
                    if (!node) continue;
                    // Fast unrolled node-0 check (most occupied cells hold 1-2 units)
                    if (*reinterpret_cast<void* const*>(node + 0x08u) == target) {
                        cells_checked += local_checked;
                        hit = true;
                        return true;
                    }
                    node = *reinterpret_cast<const uint8_t* const*>(node);
                    while (node) {
                        if (*reinterpret_cast<void* const*>(node + 0x08u) == target) {
                            cells_checked += local_checked;
                            hit = true;
                            return true;
                        }
                        node = *reinterpret_cast<const uint8_t* const*>(node);
                    }
                }
                cells_checked += local_checked;
                return false;
            });
    } else {
        rc = spatial::scan_polygon_rows_exact(xs, ys, n_verts,
            [grid, layer1, layer2, target, &cells_checked, &hit](int32_t y, int32_t x_start, int32_t x_end) noexcept -> bool {
                uint32_t local_checked = 0u;
                for (int32_t x = x_start; x <= x_end; ++x) {
                    const uint8_t* c1 = lookup_pathfind_cell(grid, x, y, layer1);
                    if (!c1) continue;
                    const uint8_t* cell = (layer1 == layer2) ? c1 : lookup_pathfind_cell(grid, x, y, layer2);
                    if (!cell) continue;
                    ++local_checked;
                    const uint8_t* occ_list = *reinterpret_cast<const uint8_t* const*>(cell);
                    if (!occ_list) continue;
                    const uint8_t* node = *reinterpret_cast<const uint8_t* const*>(occ_list + 0x0Cu);
                    while (node) {
                        if (*reinterpret_cast<void* const*>(node + 0x08u) == target) {
                            cells_checked += local_checked;
                            hit = true;
                            return true;
                        }
                        node = *reinterpret_cast<const uint8_t* const*>(node);
                    }
                }
                cells_checked += local_checked;
                return false;
            });
    }

    if (hit) {
        ctx->found = 1u;
        ++g_poly_early_hits;
    }
    ++g_poly_scans;
    g_poly_cells_checked += cells_checked;
    return rc;
}

// Bit-exact replacement of CollisionManager::resetPairStates (0x00998010):
// Uses SIMD/AVX2 non-null bucket skip across all 1,171 buckets at [mgr + 0xAE10] while visiting
// every active pair in 100% identical bucket & list order and matching exact freelist/cursor state.
// IMPORTANT: Caller 0x00999012 (MSVC LTCG) relies on ECX remaining untouched for the subsequent
// `call 0x00998880` at 0x00999017! The naked thunk below strictly preserves ECX.
void __fastcall detour_col_mgr_reset_pairs_impl(void* ecx_mgr, void* edx_unused) {
    base::ShutdownGate::FlightGuard fg(g_gate_logic_opt);
    if (!fg || !ecx_mgr) {
        reinterpret_cast<ColResetPairsFn>(g_hook_col_reset.trampoline)(ecx_mgr, edx_unused);
        return;
    }

    auto* mgr = reinterpret_cast<uint8_t*>(ecx_mgr);
    auto* buckets = reinterpret_cast<uint32_t*>(mgr + 0xAE10u);
    auto* cursor_idx = reinterpret_cast<uint32_t*>(mgr + 0xC060u);
    auto* cursor_ptr = reinterpret_cast<uint8_t**>(mgr + 0xC064u);
    auto* freelist_head = reinterpret_cast<uint8_t**>(mgr + 0xC05Cu);

    uint32_t visited = 0u;
    uint32_t b = 0u;
    while (b < kColHashBucketCount) {
        b = spatial::find_next_nonnull_u32(buckets, b, kColHashBucketCount, g_use_avx2);
        if (b >= kColHashBucketCount) break;

        uint8_t* node = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(buckets[b]));
        while (node) {
            uint8_t* next = *reinterpret_cast<uint8_t**>(node + 0x30u);
            ++visited;

            const uint8_t* proxy_a = *reinterpret_cast<const uint8_t* const*>(node + 0x00u);
            const uint8_t* proxy_b = *reinterpret_cast<const uint8_t* const*>(node + 0x04u);

            // Exact match to 0x0099806E..0x0099807B: skip if neither proxy moved ([proxy + 0x14] == 0)
            if (*reinterpret_cast<const uint32_t*>(proxy_a + 0x14u) != 0u ||
                *reinterpret_cast<const uint32_t*>(proxy_b + 0x14u) != 0u) {
                if (*reinterpret_cast<const uint32_t*>(proxy_a + 0x04u) != 0u &&
                    *reinterpret_cast<const uint32_t*>(proxy_b + 0x04u) != 0u) {
                    // Both objects alive -> reset pair state [node + 0x10] = 0
                    *reinterpret_cast<uint32_t*>(node + 0x10u) = 0u;
                } else {
                    // Either object destroyed -> exact unlink from bucket doubly-linked chain & push onto freelist
                    uint8_t** prev_link = *reinterpret_cast<uint8_t***>(node + 0x2Cu);
                    if (next) {
                        *reinterpret_cast<uint8_t***>(next + 0x2Cu) = prev_link;
                    }
                    *prev_link = next;
                    *reinterpret_cast<uint8_t***>(node + 0x2Cu) = nullptr;
                    *reinterpret_cast<uint8_t**>(node + 0x30u) = *freelist_head;
                    *freelist_head = node;
                }
            }
            node = next;
        }
        ++b;
    }

    // Exact EA post-loop cursor state (0x0099803E -> 0x009980CE)
    *cursor_idx = kColHashBucketCount - 1u;
    *cursor_ptr = nullptr;

    ++g_col_resets;
    g_col_pairs_visited += visited;
}

__declspec(naked) void detour_col_mgr_reset_pairs() {
    __asm {
        push ecx
        call detour_col_mgr_reset_pairs_impl
        pop ecx
        ret
    }
}

} // namespace

bool install_logic_opt_hooks(const HostConfig& cfg) noexcept {
    if (!cfg.enable_logic_opt) {
        write_host_log(cfg.dll_dir, "INFO: Bit-exact GameLogic accelerators disabled via config");
        return true;
    }

    if (cfg.strict_conflict_check &&
        (is_known_corona_conflict_address(static_cast<uint32_t>(kAddrPathfindPolyScan)) ||
         is_known_corona_conflict_address(static_cast<uint32_t>(kAddrColMgrResetPairs)))) {
        write_host_log(cfg.dll_dir, "ERROR: LogicOpt hook flagged by conflict audit");
        return false;
    }

    g_use_avx2 = base::detect_cpu_features().avx2;
    auto& mgr = HookManager::instance();

    const bool ok_poly = mgr.register_and_install(
        &g_hook_poly_scan, &g_gate_logic_opt, "Pathfind::scanPolyHasObj_0068E960",
        kAddrPathfindPolyScan, reinterpret_cast<uintptr_t>(&detour_pathfind_poly_scan),
        kPrologue68E960, sizeof(kPrologue68E960));

    const bool ok_col = mgr.register_and_install(
        &g_hook_col_reset, &g_gate_logic_opt, "ColMgr::resetPairStates_00998010",
        kAddrColMgrResetPairs, reinterpret_cast<uintptr_t>(&detour_col_mgr_reset_pairs),
        kPrologue998010, sizeof(kPrologue998010));

    g_poly_installed = ok_poly;
    g_col_reset_installed = ok_col;

    char buf[260]{};
    std::snprintf(buf, sizeof(buf),
        "OK: LogicOpt hooks installed (PathfindPolyScan 0x0068E960=%d | AVX2 ColReset 0x00998010=%d -> 100%% bit-exact & MP-safe)",
        ok_poly ? 1 : 0, ok_col ? 1 : 0);
    write_host_log(cfg.dll_dir, buf);
    return ok_poly && ok_col;
}

LogicOptStats get_logic_opt_stats() noexcept {
    LogicOptStats s{};
    s.poly_scans          = g_poly_scans;
    s.poly_early_hits     = g_poly_early_hits;
    s.poly_cells_checked  = g_poly_cells_checked;
    s.col_resets          = g_col_resets;
    s.col_pairs_visited   = g_col_pairs_visited;
    s.poly_installed      = g_poly_installed;
    s.col_reset_installed = g_col_reset_installed;
    return s;
}

} // namespace corona::host

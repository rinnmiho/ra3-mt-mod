#include "host_ra3/swarm/swarm_proxy_bridge.hpp"
#include "host_ra3/swarm/swarm_ra3_native.hpp"
#if defined(CORONA_MT_LOCAL_SANDBOX)
#include "host_ra3/local_sandbox/gpu_swarm_renderer.hpp"
#include "host_ra3/local_sandbox/lossless_mesh_capture.hpp"
#endif
#include "core/base/capacity_ledger.hpp"
#include "core/base/persistent_arena.hpp"
#include "core/swarm/swarm_engine.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <windows.h>

namespace corona::host {

namespace {

using namespace native_swarm;

struct ProxyDrawableHandle {
    void* drawable = nullptr;
    uint8_t currently_hidden = 1;
    uint8_t last_team = 0xFF;
    uint16_t last_anim_flags = 0xFFFFu;
};

struct BridgeState {
    bool configured = false;
    bool runtime_probed = false;
    bool started = false;
    bool failed = false;
    bool has_corona_lua_bridge = false;
    bool has_enhancer_corona = false;
    bool has_lyi = false;
    bool has_celestial_assets = false;

    uint32_t target_units = 0;
    uint32_t target_proxies = 512;
    bool full_tech = false;
    std::string unit_template_name = "SovietAntiAirShip";
    std::string dll_dir;
    job::JobSystem* jobs = nullptr;

    void* unit_tmpl = nullptr;
    void* fx_fire = nullptr;
    void* fx_impact = nullptr;
    void* fx_death = nullptr;
    std::string fx_fire_name;
    std::string fx_impact_name;
    std::string fx_death_name;
    float probed_max_hp = 350.0f;
    float anchor_x = 1500.0f;
    float anchor_y = 3000.0f;
    bool stats_probed_live = false;

    corona::swarm::SwarmEngine* engine = nullptr;
    std::vector<ProxyDrawableHandle> pool;
    uint32_t created_proxies = 0;

    uint64_t last_log_tick = 0;
    uint64_t last_log_frames = 0;
    LARGE_INTEGER qpc_freq{};
    LARGE_INTEGER last_log_qpc{};
    uint64_t total_waypoints = 0;
    uint64_t total_shots = 0;
    uint64_t total_kills = 0;
    uint64_t total_anim_transitions = 0;
    uint64_t total_fx_played = 0;
    uint64_t total_orders_applied = 0;
    bool prev_rally_key = false;
};

BridgeState g_bridge{};
std::atomic<bool> g_bridge_active{false};
std::atomic<int> g_cmd_kind{0}; // 0=none, 1=spawn, 2=clear
std::atomic<uint32_t> g_cmd_count{500000u};
std::atomic<bool> g_cmd_full_tech{true};
char g_cmd_tmpl[64] = "DragonShip";

std::atomic<uint32_t> g_st_units{0}, g_st_alive{0}, g_st_vis{0}, g_st_proxies{0};
std::atomic<float> g_st_fps{0.0f}, g_st_sim_ms{0.0f};
std::atomic<bool> g_st_active{false}, g_st_full_tech{false}, g_st_corona{false};
#if defined(CORONA_MT_LOCAL_SANDBOX)
std::atomic<uint32_t> g_pending_native_dragons{0};
std::atomic<uint32_t> g_native_dragons_spawned{0};
uint32_t g_native_spawn_seq = 0;
#endif

// Shared cached live frustum (also read by default normal-match off-screen Drawable throttling!)
alignas(64) corona::swarm::Frustum4Planes g_cached_live_frustum{};
std::atomic<bool> g_has_cached_frustum{false};

constexpr uint32_t kTeamColors[4] = {
    0xFFD82020u, // Soviet Crimson
    0xFF2078F0u, // Allied Azure
    0xFFF0B820u, // Empire Gold
    0xFF18D8B8u  // Corona Celestial Jade
};

void write_hollow_log(const char* line) noexcept {
    if (g_bridge.dll_dir.empty()) return;
    const std::string path = g_bridge.dll_dir + "\\CoronaMT_hollow.log";
    if (FILE* f = std::fopen(path.c_str(), "ab")) {
        SYSTEMTIME st{};
        GetLocalTime(&st);
        std::fprintf(f, "[%02u:%02u:%02u.%03u] %s\r\n",
                     st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, line);
        std::fclose(f);
    }
}

void resolve_fx_lists() noexcept {
    auto pick_first = [](const char* const* list, size_t n, std::string& out_name) noexcept -> void* {
        for (size_t i = 0; i < n; ++i) {
            if (void* p = safe_find_asset("FXList", list[i])) {
                out_name = list[i];
                return p;
            }
        }
        out_name = "none";
        return nullptr;
    };
    static const char* const kDeathCandidates[] = {
        "FX_SovietShipVehicleDie", "FX_SOV_MediumVehicleDie", "FX_SovWaterTorpedoExplosion",
        "FX_VehicleDie", "FX_JapanAntiAirShipDie", "FX_ALL_LargeVehicleDie"
    };
    static const char* const kImpactCandidates[] = {
        "FX_FlakHit", "FX_DebrisHitWater", "FX_SovWaterTorpedoExplosion", "FX_BulletHitSoviet"
    };
    static const char* const kFireCandidates[] = {
        "FX_SovietFlakTrooperFire", "FX_FlakHit", "FX_AlliedIFVMissileFire"
    };
    g_bridge.fx_death  = pick_first(kDeathCandidates,  sizeof(kDeathCandidates) / sizeof(kDeathCandidates[0]),   g_bridge.fx_death_name);
    g_bridge.fx_impact = pick_first(kImpactCandidates, sizeof(kImpactCandidates) / sizeof(kImpactCandidates[0]), g_bridge.fx_impact_name);
    g_bridge.fx_fire   = pick_first(kFireCandidates,   sizeof(kFireCandidates) / sizeof(kFireCandidates[0]),     g_bridge.fx_fire_name);
}

void probe_late_corona_modules() noexcept {
    if (g_bridge.runtime_probed) return;
    g_bridge.runtime_probed = true;
    g_bridge.has_corona_lua_bridge = GetModuleHandleW(L"RA3LuaBridge.dll") != nullptr;
    g_bridge.has_enhancer_corona = GetModuleHandleW(L"EnhancerCorona.dll") != nullptr;
    g_bridge.has_lyi = GetModuleHandleW(L"Lyi.dll") != nullptr;
    g_bridge.has_celestial_assets = (safe_find_asset("GameObject", "CelestialSupportAircraft") != nullptr);
    g_st_corona.store(g_bridge.has_corona_lua_bridge || g_bridge.has_lyi || g_bridge.has_celestial_assets,
                      std::memory_order_relaxed);

    char buf[384]{};
    std::snprintf(buf, sizeof(buf),
                  "CORONA RUNTIME PROBE (in-game): CoronaMod=%d Lyi=%d RA3LuaBridge=%d EnhancerCorona=%d CelestialAssets=%d",
                  (g_bridge.has_corona_lua_bridge || g_bridge.has_lyi || g_bridge.has_celestial_assets) ? 1 : 0,
                  g_bridge.has_lyi ? 1 : 0,
                  g_bridge.has_corona_lua_bridge ? 1 : 0,
                  g_bridge.has_enhancer_corona ? 1 : 0,
                  g_bridge.has_celestial_assets ? 1 : 0);
    write_host_log(g_bridge.dll_dir, buf);
    if (g_bridge.configured) write_hollow_log(buf);
}

void hide_all_pooled_drawables() noexcept {
    for (auto& h : g_bridge.pool) {
        if (h.drawable && h.currently_hidden == 0) {
            safe_sync_drawable_full(h.drawable, 0.0f, 0.0f, 0.0f, 0.0f, 1, true, 0, false, nullptr, nullptr, false);
            h.currently_hidden = 1;
        }
    }
}

} // namespace

void refresh_live_camera_frustum() noexcept {
    corona::swarm::Frustum4Planes frustum{};
    if (read_live_w3d_frustum_seh(200.0f, frustum)) {
        g_cached_live_frustum = frustum;
        g_has_cached_frustum.store(true, std::memory_order_release);
    }
}

bool get_cached_live_camera_frustum(float out_planes_4x4[16]) noexcept {
    if (!g_has_cached_frustum.load(std::memory_order_acquire)) return false;
    for (int p = 0; p < 4; ++p) {
        out_planes_4x4[p * 4 + 0] = g_cached_live_frustum.nx[p];
        out_planes_4x4[p * 4 + 1] = g_cached_live_frustum.ny[p];
        out_planes_4x4[p * 4 + 2] = g_cached_live_frustum.nz[p];
        out_planes_4x4[p * 4 + 3] = g_cached_live_frustum.d[p];
    }
    return true;
}

void init_swarm_proxy_bridge(const HostConfig& cfg, job::JobSystem* jobs) noexcept {
    g_bridge.dll_dir = cfg.dll_dir;
    g_bridge.jobs = jobs;
    g_bridge.target_units = cfg.hollow_swarm_count;
    g_bridge.target_proxies = cfg.hollow_proxy_pool_size;
    g_bridge.full_tech = cfg.hollow_full_tech;
    g_bridge.unit_template_name = cfg.hollow_unit_template.empty() ? "SovietAntiAirShip" : cfg.hollow_unit_template;
    g_bridge.configured = (cfg.hollow_swarm_count > 0);
    g_bridge.runtime_probed = false;
    g_bridge.started = false;
    g_bridge.failed = false;
    g_bridge.created_proxies = 0;
    QueryPerformanceFrequency(&g_bridge.qpc_freq);

    if (g_bridge.configured) {
        if (!g_bridge.engine) g_bridge.engine = new corona::swarm::SwarmEngine();
        g_bridge.pool.assign(g_bridge.target_proxies, ProxyDrawableHandle{});
        char buf[256]{};
        std::snprintf(buf, sizeof(buf),
                      "OK: Stage-B Full-Warfare Hollow Bridge armed: units=%u proxies=%u template=%s",
                      g_bridge.target_units, g_bridge.target_proxies, g_bridge.unit_template_name.c_str());
        write_host_log(g_bridge.dll_dir, buf);
        write_hollow_log(buf);
    }
    g_bridge_active.store(true, std::memory_order_release);
}

void tick_swarm_proxy_bridge(uint64_t logic_tick, uint64_t engine_frames) noexcept {
    if (!g_bridge_active.load(std::memory_order_acquire)) return;

    corona::swarm::Frustum4Planes frustum{};
    const bool live_frustum = read_live_w3d_frustum_seh(200.0f, frustum);
    if (live_frustum) {
        g_cached_live_frustum = frustum;
        g_has_cached_frustum.store(true, std::memory_order_release);
    }

    if (!g_bridge.runtime_probed && logic_tick >= 5) {
        probe_late_corona_modules();
    }

#if defined(CORONA_MT_LOCAL_SANDBOX)
    // Process local-sandbox-only [+100 Native Dragon Ships] requests safely on T_MAIN (20/tick)
    const uint32_t pend_nat = g_pending_native_dragons.load(std::memory_order_acquire);
    if (pend_nat > 0u) {
        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof(ms);
        GlobalMemoryStatusEx(&ms);
        const uint32_t va_free_mb = static_cast<uint32_t>(ms.ullAvailVirtual / (1024u * 1024u));
        if (va_free_mb < 300u) {
            g_pending_native_dragons.store(0u, std::memory_order_release);
            write_host_log(g_bridge.dll_dir, "WARN: Native DragonShip spawn paused (32-bit VA_free < 300MB)");
        } else {
            void* tmpl = safe_find_asset("GameObject", "CelestialMCV");
            const char* used_name = "CelestialMCV";
            if (!tmpl) { tmpl = safe_find_asset("GameObject", "CelestialMCV_Air"); used_name = "CelestialMCV_Air"; }
            if (!tmpl) { tmpl = safe_find_asset("GameObject", "SovietAntiAirShip"); used_name = "SovietAntiAirShip"; }
            if (!tmpl) {
                g_pending_native_dragons.store(0u, std::memory_order_release);
                write_host_log(g_bridge.dll_dir, "WARN: Native DragonShip spawn failed (template not found)");
            } else {
                const uint32_t batch = std::min<uint32_t>(pend_nat, 20u);
                const float cx = live_frustum ? frustum.look_at_x : 1500.0f;
                const float cy = live_frustum ? frustum.look_at_y : 1500.0f;
                uint32_t ok_cnt = 0;
                for (uint32_t i = 0; i < batch; ++i) {
                    const uint32_t idx = g_native_spawn_seq++;
                    const uint32_t cell = idx % 100u;
                    const uint32_t ring = idx / 100u;
                    const int gx = static_cast<int>(cell % 10u) - 5;
                    const int gy = static_cast<int>(cell / 10u) - 5;
                    const float sx = cx + static_cast<float>(gx) * 120.0f + static_cast<float>(ring & 3u) * 35.0f;
                    const float sy = cy + static_cast<float>(gy) * 120.0f + static_cast<float>((ring >> 2) & 3u) * 35.0f;
                    if (safe_spawn_real_local_unit(tmpl, sx, sy, 200.0f, 0.0f) != nullptr) {
                        ++ok_cnt;
                    }
                }
                g_pending_native_dragons.fetch_sub(batch, std::memory_order_acq_rel);
                const uint32_t tot = g_native_dragons_spawned.fetch_add(ok_cnt, std::memory_order_relaxed) + ok_cnt;
                if (g_pending_native_dragons.load(std::memory_order_relaxed) == 0u) {
                    char nbuf[256]{};
                    std::snprintf(nbuf, sizeof(nbuf),
                                  "NATIVE SPAWN COMPLETE: +%u real %s units (total=%u, VA_free=%uMB)",
                                  ok_cnt, used_name, tot, va_free_mb);
                    write_host_log(g_bridge.dll_dir, nbuf);
                }
            }
        }
    }
#endif

    const int cmd = g_cmd_kind.exchange(0, std::memory_order_acq_rel);
    if (cmd == 2) {
        hide_all_pooled_drawables();
        if (g_bridge.engine) g_bridge.engine->clear();
        g_bridge.configured = false;
        g_bridge.started = false;
        g_bridge.failed = false;
        g_st_active.store(false, std::memory_order_relaxed);
        g_st_units.store(0, std::memory_order_relaxed);
        g_st_alive.store(0, std::memory_order_relaxed);
        g_st_vis.store(0, std::memory_order_relaxed);
#if defined(CORONA_MT_LOCAL_SANDBOX)
        clear_local_gpu_swarm_snapshot();
#endif
        write_hollow_log("RUNTIME CLEAR: swarm cleared cleanly");
        return;
    } else if (cmd == 1) {
        const uint32_t req_n = std::clamp(g_cmd_count.load(std::memory_order_relaxed), 1u, 1000000u);
        const bool req_ft = g_cmd_full_tech.load(std::memory_order_relaxed);
        const std::string req_t(g_cmd_tmpl);
        if (!g_bridge.engine) g_bridge.engine = new corona::swarm::SwarmEngine();
        if (g_bridge.pool.size() < g_bridge.target_proxies) {
            g_bridge.pool.assign(g_bridge.target_proxies, ProxyDrawableHandle{});
        }
        hide_all_pooled_drawables();
        if (g_bridge.unit_template_name != req_t && g_bridge.created_proxies > 0) {
            g_bridge.pool.assign(g_bridge.target_proxies, ProxyDrawableHandle{});
            g_bridge.created_proxies = 0;
        }
        g_bridge.target_units = req_n;
        g_bridge.full_tech = req_ft;
        g_bridge.unit_template_name = req_t;
        g_bridge.configured = true;
        g_bridge.started = false;
        g_bridge.failed = false;
        g_bridge.total_shots = g_bridge.total_kills = g_bridge.total_anim_transitions = g_bridge.total_fx_played = 0;
        char cbuf[256]{};
        std::snprintf(cbuf, sizeof(cbuf), "RUNTIME SUMMON REQUEST: units=%u template=%s full_tech=%d",
                      req_n, req_t.c_str(), req_ft ? 1 : 0);
        write_hollow_log(cbuf);
        write_host_log(g_bridge.dll_dir, cbuf);
    }

    if (!g_bridge.configured || g_bridge.failed) return;
    if (logic_tick < 15 && cmd == 0) return;

    if (!g_bridge.started) {
        std::string resolved_name = g_bridge.unit_template_name;
        void* tmpl = nullptr;
        if (resolved_name == "DragonShip") {
            // In Red Alert 3 Corona Mod, "龙船" (青龙战斗核心舰 / Qinglong Core Battleship) is CelestialMCV!
            static const char* const kDragonCandidates[] = {
                "CelestialMCV", "CelestialMCVAir", "CelestialMCV_Air", "CelestialDragonShip",
                "CelestialAntiStructureShip", "CelestialAntiNavyShipTech3", "CelestialBomberAircraft"
            };
            std::string found_list;
            for (const char* cand : kDragonCandidates) {
                if (void* p = safe_find_asset("GameObject", cand)) {
                    if (!found_list.empty()) found_list += ", ";
                    found_list += cand;
                    if (!tmpl) {
                        tmpl = p;
                        resolved_name = cand;
                    }
                }
            }
            char pbuf[512]{};
            std::snprintf(pbuf, sizeof(pbuf), "CORONA DRAGONSHIP PROBE: matched=[%s] selected=%s",
                          found_list.empty() ? "none" : found_list.c_str(), resolved_name.c_str());
            write_hollow_log(pbuf);
            write_host_log(g_bridge.dll_dir, pbuf);
        } else {
            tmpl = safe_find_asset("GameObject", resolved_name.c_str());
        }
        if (!tmpl && resolved_name != "SovietAntiAirShip") {
            write_hollow_log("WARN: Requested template not found in active mod; falling back to SovietAntiAirShip");
            resolved_name = "SovietAntiAirShip";
            tmpl = safe_find_asset("GameObject", resolved_name.c_str());
        }
        if (!tmpl) {
            write_hollow_log("ERROR: FindThingTemplate returned null; aborting hollow swarm bridge");
            g_bridge.failed = true;
            return;
        }
        g_bridge.unit_template_name = resolved_name;
        g_bridge.unit_tmpl = tmpl;

        float probed_hp = 350.0f;
        const float cam_x = live_frustum ? frustum.look_at_x : 1500.0f;
        const float cam_y = live_frustum ? frustum.look_at_y : 3000.0f;
        g_bridge.anchor_x = cam_x;
        g_bridge.anchor_y = cam_y;
        g_bridge.stats_probed_live = safe_probe_real_unit_stats(tmpl, g_bridge.anchor_x, g_bridge.anchor_y, probed_hp);
        g_bridge.probed_max_hp = probed_hp;
        resolve_fx_lists();

        corona::swarm::SwarmConfig scfg{};
        scfg.unit_count = g_bridge.target_units;
        scfg.max_proxies = g_bridge.target_proxies;
        scfg.template_variants = 1;
        scfg.team_count = 4;
        scfg.max_hp = probed_hp;
        scfg.full_tech = g_bridge.full_tech;
#if defined(CORONA_MT_LOCAL_SANDBOX)
        if (live_frustum) {
            // Spread 500,000 Dragon Ships over a realistic 70,000x70,000 ocean (~100-unit spacing,
            // zero 90x confetti stacking!) so every individual Dragon Ship is crystal-clear at 1.0x zoom!
            scfg.map_min_x = cam_x - 35000.0f;
            scfg.map_max_x = cam_x + 35000.0f;
            scfg.map_min_y = cam_y - 35000.0f;
            scfg.map_max_y = cam_y + 35000.0f;
        }
#endif
        if (g_bridge.full_tech) {
            scfg.weapon_range = 320.0f;
            scfg.weapon_cooldown = 0.85f;
            scfg.weapon_damage = std::max(45.0f, probed_hp * 0.16f);
            scfg.shield_regen_per_sec = probed_hp * 0.04f;
        } else {
            scfg.weapon_damage = std::max(25.0f, probed_hp * 0.14f);
        }
        g_bridge.engine->init_non_uniform_ocean(scfg);
        g_bridge.started = true;
#if defined(CORONA_MT_LOCAL_SANDBOX)
        reset_lossless_mesh_capture();
#endif
        g_bridge.last_log_tick = logic_tick;
        g_bridge.last_log_frames = engine_frames;
        QueryPerformanceCounter(&g_bridge.last_log_qpc);

        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof(ms);
        GlobalMemoryStatusEx(&ms);
        char buf[512]{};
        std::snprintf(buf, sizeof(buf),
                      "STARTED Stage-B Full-Warfare Swarm: units=%u SoA=%.2fMB proxies=%u full_tech=%d tmpl=%s(0x%08X) "
                      "live_maxHP=%.0f(probed=%d) FX[death=%s impact=%s fire=%s] VA_free=%uMB",
                      scfg.unit_count,
                      static_cast<double>(g_bridge.engine->approx_memory_bytes()) / (1024.0 * 1024.0),
                      scfg.max_proxies, scfg.full_tech ? 1 : 0, g_bridge.unit_template_name.c_str(),
                      static_cast<uint32_t>(reinterpret_cast<uintptr_t>(tmpl)),
                      probed_hp, g_bridge.stats_probed_live ? 1 : 0,
                      g_bridge.fx_death_name.c_str(), g_bridge.fx_impact_name.c_str(), g_bridge.fx_fire_name.c_str(),
                      static_cast<uint32_t>(ms.ullAvailVirtual / (1024u * 1024u)));
        write_hollow_log(buf);
        write_host_log(g_bridge.dll_dir, buf);
    }

    constexpr uint32_t kCreateBatch = 32;
    uint32_t created_now = 0;
    while (g_bridge.created_proxies < g_bridge.target_proxies && created_now < kCreateBatch) {
        void* d = safe_create_standalone_drawable(g_bridge.unit_tmpl);
        if (!d) break;
        auto& h = g_bridge.pool[g_bridge.created_proxies];
        h.drawable = d;
        h.currently_hidden = 1;
        h.last_team = 0xFF;
        h.last_anim_flags = 0xFFFFu;
        safe_sync_drawable_full(d, 2500.0f, 2500.0f, 200.0f, 0.0f, 1, true, kTeamColors[0], true, nullptr, nullptr, false);
        ++g_bridge.created_proxies;
        ++created_now;
    }

    if (!live_frustum) {
        frustum = corona::swarm::SwarmEngine::make_default_rts_frustum(650.0f, 550.0f, 200.0f, 450.0f, 320.0f);
    }

    corona::swarm::PlayerCommandOrder order{};
    const bool rally_down = ((GetAsyncKeyState(VK_F9) & 0x8000) != 0) ||
                            ((GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0);
    if (rally_down && !g_bridge.prev_rally_key) {
        order.active = true;
        order.team_id = 0;
        order.target_x = frustum.look_at_x;
        order.target_y = frustum.look_at_y;
        order.radius = 1200.0f;
    }
    g_bridge.prev_rally_key = rally_down;

    const auto st = g_bridge.engine->tick(1.0f / 30.0f, frustum, g_bridge.jobs, order.active ? &order : nullptr);
#if defined(CORONA_MT_LOCAL_SANDBOX)
    update_local_gpu_swarm_snapshot(*g_bridge.engine, frustum, live_frustum);
#endif
    g_bridge.total_waypoints += st.waypoints_reached;
    g_bridge.total_shots += st.shots_fired;
    g_bridge.total_kills += st.units_killed;
    g_bridge.total_orders_applied += st.orders_applied;

    LARGE_INTEGER t_sync0{}, t_sync1{};
    QueryPerformanceCounter(&t_sync0);
    const auto& slots = g_bridge.engine->proxy_slots();
    const uint32_t sync_limit = std::min<uint32_t>(g_bridge.created_proxies, static_cast<uint32_t>(slots.size()));
    uint32_t synced_visible = 0;
    uint32_t anim_updates_now = 0;
    uint32_t clear15[15]{};
    uint32_t set15[15]{};

    for (uint32_t s = 0; s < sync_limit; ++s) {
        auto& h = g_bridge.pool[s];
        if (!h.drawable) continue;
        const auto& ps = slots[s];
        if (ps.active) {
            const bool need_show = (h.currently_hidden != 0);
            const bool need_color = (ps.team_id != h.last_team);
            const bool need_mcf = (ps.anim_flags != h.last_anim_flags) || need_show;
            if (need_mcf) {
                build_mcf_masks(ps.anim_flags, clear15, set15);
                ++anim_updates_now;
            }
            safe_sync_drawable_full(
                h.drawable, ps.x, ps.y, ps.z, ps.angle,
                0, need_show,
                kTeamColors[ps.team_id & 3u], need_color,
                clear15, set15, need_mcf);
            h.currently_hidden = 0;
            h.last_team = ps.team_id;
            h.last_anim_flags = ps.anim_flags;
            ++synced_visible;
        } else if (h.currently_hidden == 0) {
            safe_sync_drawable_full(h.drawable, 0.0f, 0.0f, 0.0f, 0.0f, 1, true, 0, false, nullptr, nullptr, false);
            h.currently_hidden = 1;
        }
    }
    g_bridge.total_anim_transitions += anim_updates_now;

#if defined(CORONA_MT_LOCAL_SANDBOX)
    if (is_lossless_mesh_capture_armed() && g_bridge.created_proxies > 0 && g_bridge.pool[0].drawable) {
        // Park calibration proxy #0 cleanly in the sky (Z=420, well above ground/water Z~200,
        // yet squarely inside the 1.0x camera frustum) so ONLY CelestialAntiStructureShip matches!
        const float cal_x = frustum.look_at_x;
        const float cal_y = frustum.look_at_y;
        const float cal_z = 420.0f;
        uint32_t cal_clr[15]{}, cal_set[15]{};
        build_mcf_masks(corona::swarm::kAnimMoving | corona::swarm::kAnimOverWater |
                        (g_bridge.full_tech ? corona::swarm::kAnimFullTech : 0u), cal_clr, cal_set);
        safe_sync_drawable_full(g_bridge.pool[0].drawable, cal_x, cal_y, cal_z, 0.0f,
                                0, true, kTeamColors[0], true, cal_clr, cal_set, true);
        g_bridge.pool[0].currently_hidden = 0;
        const ProxyMatchPos cal_pos{cal_x, cal_y, cal_z, 0.0f};
        update_lossless_capture_proxy_positions(&cal_pos, 1u);
    }
#endif

    uint32_t fx_played_now = 0;
    for (const auto& ev : g_bridge.engine->fx_events()) {
        if (fx_played_now >= 6u) break;
        void* fx_ptr = nullptr;
        switch (ev.kind) {
            case corona::swarm::CombatFxKind::DeathExplosion: fx_ptr = g_bridge.fx_death; break;
            case corona::swarm::CombatFxKind::ImpactSplash:   fx_ptr = g_bridge.fx_impact; break;
            case corona::swarm::CombatFxKind::FireMuzzle:     fx_ptr = g_bridge.fx_fire; break;
        }
        if (fx_ptr && safe_play_fxlist_pos(fx_ptr, ev.x, ev.y, ev.z)) {
            ++fx_played_now;
        }
    }
    g_bridge.total_fx_played += fx_played_now;

    QueryPerformanceCounter(&t_sync1);
    const double sync_ms = (g_bridge.qpc_freq.QuadPart > 0)
        ? (static_cast<double>(t_sync1.QuadPart - t_sync0.QuadPart) * 1000.0 /
           static_cast<double>(g_bridge.qpc_freq.QuadPart))
        : 0.0;

    g_st_units.store(st.total_units, std::memory_order_relaxed);
    g_st_alive.store(st.alive_units, std::memory_order_relaxed);
    g_st_vis.store(st.visible_units, std::memory_order_relaxed);
    g_st_proxies.store(synced_visible, std::memory_order_relaxed);
    g_st_sim_ms.store(static_cast<float>(st.total_ms), std::memory_order_relaxed);
    g_st_active.store(true, std::memory_order_relaxed);
    g_st_full_tech.store(g_bridge.full_tech, std::memory_order_relaxed);

    if (logic_tick >= g_bridge.last_log_tick + 30u) {
        LARGE_INTEGER now_qpc{};
        QueryPerformanceCounter(&now_qpc);
        const double sec = (g_bridge.qpc_freq.QuadPart > 0)
            ? static_cast<double>(now_qpc.QuadPart - g_bridge.last_log_qpc.QuadPart) /
              static_cast<double>(g_bridge.qpc_freq.QuadPart)
            : 1.0;
        const double fps = (sec > 0.01) ? static_cast<double>(engine_frames - g_bridge.last_log_frames) / sec : 0.0;
        const double tps = (sec > 0.01) ? static_cast<double>(logic_tick - g_bridge.last_log_tick) / sec : 0.0;
        g_st_fps.store(static_cast<float>(fps), std::memory_order_relaxed);

        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof(ms);
        GlobalMemoryStatusEx(&ms);
        const uint32_t va_free_mb = static_cast<uint32_t>(ms.ullAvailVirtual / (1024u * 1024u));

        char buf[640]{};
        std::snprintf(buf, sizeof(buf),
            "tick=%llu fps=%.1f tps=%.1f corona=%d live_frustum=%d units=%u(alive=%u) vis=%u proxies=%u/%u "
            "shots=%llu kills=%llu anim_tx=%llu fx_played=%llu "
            "sim=%.2fms(mv=%.2f sep_cbt=%.2f cull=%.2f) sync_fx=%.2fms VA_free=%uMB",
            static_cast<unsigned long long>(logic_tick), fps, tps,
            (g_bridge.has_corona_lua_bridge || g_bridge.has_celestial_assets) ? 1 : 0,
            live_frustum ? 1 : 0, st.total_units, st.alive_units, st.visible_units,
            synced_visible, g_bridge.created_proxies,
            static_cast<unsigned long long>(g_bridge.total_shots),
            static_cast<unsigned long long>(g_bridge.total_kills),
            static_cast<unsigned long long>(g_bridge.total_anim_transitions),
            static_cast<unsigned long long>(g_bridge.total_fx_played),
            st.total_ms, st.move_ms, st.sep_combat_ms, st.cull_ms, sync_ms, va_free_mb);
        write_hollow_log(buf);

        g_bridge.last_log_tick = logic_tick;
        g_bridge.last_log_frames = engine_frames;
        g_bridge.last_log_qpc = now_qpc;
    }
}

void request_runtime_swarm_spawn(uint32_t count, const char* template_name, bool full_tech) noexcept {
    g_cmd_count.store(count, std::memory_order_relaxed);
    g_cmd_full_tech.store(full_tech, std::memory_order_relaxed);
    if (template_name && template_name[0] != '\0') {
        std::snprintf(g_cmd_tmpl, sizeof(g_cmd_tmpl), "%s", template_name);
    }
    g_cmd_kind.store(1, std::memory_order_release);
}

void request_runtime_swarm_clear() noexcept {
    g_cmd_kind.store(2, std::memory_order_release);
}

#if defined(CORONA_MT_LOCAL_SANDBOX)
void request_native_dragon_spawn(uint32_t count) noexcept {
    if (count == 0u) return;
    g_pending_native_dragons.fetch_add(count, std::memory_order_acq_rel);
}

uint32_t get_native_dragon_spawned_total() noexcept {
    return g_native_dragons_spawned.load(std::memory_order_relaxed);
}
#endif

SwarmLiveStatus get_swarm_live_status() noexcept {
    SwarmLiveStatus s{};
    s.unit_count = g_st_units.load(std::memory_order_relaxed);
    s.alive_units = g_st_alive.load(std::memory_order_relaxed);
    s.visible_units = g_st_vis.load(std::memory_order_relaxed);
    s.active_proxies = g_st_proxies.load(std::memory_order_relaxed);
    s.fps = g_st_fps.load(std::memory_order_relaxed);
    s.sim_ms = g_st_sim_ms.load(std::memory_order_relaxed);
    s.active = g_st_active.load(std::memory_order_relaxed);
    s.full_tech = g_st_full_tech.load(std::memory_order_relaxed);
    s.corona_mod = g_st_corona.load(std::memory_order_relaxed);
    return s;
}

void shutdown_swarm_proxy_bridge() noexcept {
    g_bridge_active.store(false, std::memory_order_seq_cst);
    g_has_cached_frustum.store(false, std::memory_order_release);
    g_st_active.store(false, std::memory_order_relaxed);
#if defined(CORONA_MT_LOCAL_SANDBOX)
    clear_local_gpu_swarm_snapshot();
#endif
    g_bridge.pool.clear();
    g_bridge.created_proxies = 0;
}

} // namespace corona::host

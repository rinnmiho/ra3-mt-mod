#include "host_ra3/loader/config.hpp"
#include <algorithm>
#include <cstdio>
#include <windows.h>

namespace corona::host {

namespace {
uint32_t read_ini_u32(const char* ini, const char* key, uint32_t def_val) noexcept {
    return static_cast<uint32_t>(GetPrivateProfileIntA("CoronaMT", key, static_cast<INT>(def_val), ini));
}

bool read_ini_bool(const char* ini, const char* key, bool def_val) noexcept {
    return read_ini_u32(ini, key, def_val ? 1u : 0u) != 0;
}
} // namespace

HostConfig load_host_config(void* hmodule) noexcept {
    HostConfig cfg{};
    try {
    wchar_t wpath[MAX_PATH + 4]{};
    const DWORD wlen = GetModuleFileNameW(static_cast<HMODULE>(hmodule), wpath, MAX_PATH);
    if (wlen > 0 && wlen < MAX_PATH) {
        DWORD slash = 0;
        for (DWORD i = wlen; i > 0; --i) {
            if (wpath[i - 1] == L'\\' || wpath[i - 1] == L'/') {
                slash = i - 1;
                break;
            }
        }
        if (slash > 0) {
            wpath[slash] = L'\0';
            char abuf[MAX_PATH * 2]{};
            const int n = WideCharToMultiByte(CP_ACP, 0, wpath, -1, abuf, static_cast<int>(sizeof(abuf)), nullptr, nullptr);
            if (n > 1) cfg.dll_dir.assign(abuf);
        }
    }
    if (cfg.dll_dir.empty()) {
        cfg.dll_dir = ".";
    }

    const std::string ini_path = cfg.dll_dir + "\\CoronaMT.ini";
    if (GetFileAttributesA(ini_path.c_str()) != INVALID_FILE_ATTRIBUTES) {
        const char* p = ini_path.c_str();
        cfg.enabled = read_ini_bool(p, "enabled", cfg.enabled);
        cfg.enable_tls_allocator = read_ini_bool(p, "enable_tls_allocator", cfg.enable_tls_allocator);
        cfg.enable_ccd_affinity = read_ini_bool(p, "enable_ccd_affinity", cfg.enable_ccd_affinity);
        cfg.enable_pipeline_hooks = read_ini_bool(p, "enable_pipeline_hooks", cfg.enable_pipeline_hooks);
        cfg.enable_subsystem_hooks = read_ini_bool(p, "enable_subsystem_hooks", cfg.enable_subsystem_hooks);
        cfg.enable_mt_collision = read_ini_bool(p, "enable_mt_collision", cfg.enable_mt_collision);
        cfg.enable_offscreen_drawable_cull = read_ini_bool(p, "enable_offscreen_drawable_cull", cfg.enable_offscreen_drawable_cull);
        cfg.enable_d3d9_state_cache = read_ini_bool(p, "enable_d3d9_state_cache", cfg.enable_d3d9_state_cache);
        cfg.enable_light_grid_opt = read_ini_bool(p, "enable_light_grid_opt", cfg.enable_light_grid_opt);
        cfg.multiplayer_safe = read_ini_bool(p, "multiplayer_safe", cfg.multiplayer_safe);
        cfg.enable_profiler = read_ini_bool(p, "enable_profiler", cfg.enable_profiler);
        cfg.enable_va_watchdog = read_ini_bool(p, "enable_va_watchdog", cfg.enable_va_watchdog);
        cfg.strict_conflict_check = read_ini_bool(p, "strict_conflict_check", cfg.strict_conflict_check);
        cfg.sim_workers = std::clamp(read_ini_u32(p, "sim_workers", cfg.sim_workers), 0u, 31u);
        cfg.slab_max_mb = std::clamp(read_ini_u32(p, "slab_max_mb", cfg.slab_max_mb), 32u, 2400u);
        cfg.collision_dense_neighbor_cap = std::clamp(read_ini_u32(p, "collision_dense_neighbor_cap", cfg.collision_dense_neighbor_cap), 0u, 64u);
        cfg.profiler_dump_interval_sec = std::clamp(read_ini_u32(p, "profiler_dump_interval_sec", cfg.profiler_dump_interval_sec), 2u, 300u);
        cfg.va_warn_free_mb = std::clamp(read_ini_u32(p, "va_warn_free_mb", cfg.va_warn_free_mb), 128u, 1500u);
        cfg.benchmark_bullfrog_count = std::clamp(read_ini_u32(p, "benchmark_bullfrog_count", cfg.benchmark_bullfrog_count), 0u, 200000u);
        cfg.benchmark_spawn_per_tick = std::clamp(read_ini_u32(p, "benchmark_spawn_per_tick", cfg.benchmark_spawn_per_tick), 10u, 5000u);
        cfg.benchmark_move_per_tick = std::clamp(read_ini_u32(p, "benchmark_move_per_tick", cfg.benchmark_move_per_tick), 16u, 5000u);
        cfg.hollow_swarm_count = std::clamp(read_ini_u32(p, "hollow_swarm_count", cfg.hollow_swarm_count), 0u, 1000000u);
        cfg.hollow_proxy_pool_size = std::clamp(read_ini_u32(p, "hollow_proxy_pool_size", cfg.hollow_proxy_pool_size), 32u, 2048u);
        cfg.hollow_full_tech = read_ini_bool(p, "hollow_full_tech", cfg.hollow_full_tech);
        char tmpl_buf[128]{};
        if (GetPrivateProfileStringA("CoronaMT", "hollow_unit_template", cfg.hollow_unit_template.c_str(),
                                     tmpl_buf, static_cast<DWORD>(sizeof(tmpl_buf)), p) > 0 && tmpl_buf[0] != '\0') {
            cfg.hollow_unit_template = tmpl_buf;
        }
#if defined(CORONA_MT_LOCAL_SANDBOX)
        cfg.local_sandbox_ui = read_ini_bool(p, "local_sandbox_ui", cfg.local_sandbox_ui);
        cfg.unlimited_camera_zoom = read_ini_bool(p, "unlimited_camera_zoom", cfg.unlimited_camera_zoom);
#endif
    }
    } catch (...) {
    }
    return cfg;
}

void write_host_log(const std::string& dir, const std::string& line) noexcept {
    try {
    const std::string log_path = dir + "\\CoronaMT.log";
    FILE* f = std::fopen(log_path.c_str(), "ab");
    if (!f) return;
    SYSTEMTIME st{};
    GetLocalTime(&st);
    std::fprintf(f, "[%02u:%02u:%02u.%03u] %s\r\n",
                 st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, line.c_str());
    std::fclose(f);
    } catch (...) {
    }
}

} // namespace corona::host

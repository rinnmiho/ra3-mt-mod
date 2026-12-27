#include "host_ra3/loader/config.hpp"
#include <algorithm>
#include <cstdio>
#include <windows.h>

namespace corona::host {

namespace {
uint32_t read_ini_u32_w(const wchar_t* ini, const wchar_t* key, uint32_t def_val) noexcept {
    return static_cast<uint32_t>(GetPrivateProfileIntW(L"CoronaMT", key, static_cast<INT>(def_val), ini));
}

bool read_ini_bool_w(const wchar_t* ini, const wchar_t* key, bool def_val) noexcept {
    return read_ini_u32_w(ini, key, def_val ? 1u : 0u) != 0;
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
            cfg.dll_dir_w.assign(wpath);
            char abuf[MAX_PATH * 4]{};
            const int n = WideCharToMultiByte(CP_UTF8, 0, wpath, -1, abuf, static_cast<int>(sizeof(abuf)), nullptr, nullptr);
            if (n > 1) cfg.dll_dir.assign(abuf);
        }
    }
    if (cfg.dll_dir_w.empty()) {
        cfg.dll_dir_w = L".";
    }
    if (cfg.dll_dir.empty()) {
        cfg.dll_dir = ".";
    }

    const std::wstring ini_path_w = cfg.dll_dir_w + L"\\CoronaMT.ini";
    if (GetFileAttributesW(ini_path_w.c_str()) != INVALID_FILE_ATTRIBUTES) {
        const wchar_t* p = ini_path_w.c_str();
        cfg.enabled = read_ini_bool_w(p, L"enabled", cfg.enabled);
        cfg.enable_tls_allocator = read_ini_bool_w(p, L"enable_tls_allocator", cfg.enable_tls_allocator);
        cfg.enable_ccd_affinity = read_ini_bool_w(p, L"enable_ccd_affinity", cfg.enable_ccd_affinity);
        cfg.enable_pipeline_hooks = read_ini_bool_w(p, L"enable_pipeline_hooks", cfg.enable_pipeline_hooks);
        cfg.enable_subsystem_hooks = read_ini_bool_w(p, L"enable_subsystem_hooks", cfg.enable_subsystem_hooks);
        cfg.enable_mt_collision = read_ini_bool_w(p, L"enable_mt_collision", cfg.enable_mt_collision);
        cfg.enable_offscreen_drawable_cull = read_ini_bool_w(p, L"enable_offscreen_drawable_cull", cfg.enable_offscreen_drawable_cull);
        cfg.enable_d3d9_state_cache = read_ini_bool_w(p, L"enable_d3d9_state_cache", cfg.enable_d3d9_state_cache);
        cfg.enable_input_opt = read_ini_bool_w(p, L"enable_input_opt", cfg.enable_input_opt);
        cfg.enable_light_grid_opt = read_ini_bool_w(p, L"enable_light_grid_opt", cfg.enable_light_grid_opt);
        cfg.enable_particle_batch_opt = read_ini_bool_w(p, L"enable_particle_batch_opt", cfg.enable_particle_batch_opt);
        cfg.enable_particle_list_opt = read_ini_bool_w(p, L"enable_particle_list_opt", cfg.enable_particle_list_opt);
        cfg.enable_logic_opt = read_ini_bool_w(p, L"enable_logic_opt", cfg.enable_logic_opt);
        cfg.particle_max_per_template = std::clamp(read_ini_u32_w(p, L"particle_max_per_template", cfg.particle_max_per_template), 0u, 1024u);
        cfg.particle_flood_cap = std::clamp(read_ini_u32_w(p, L"particle_flood_cap", cfg.particle_flood_cap), 0u, 512u);
        cfg.particle_flood_threshold = std::clamp(read_ini_u32_w(p, L"particle_flood_threshold", cfg.particle_flood_threshold), 100u, 20000u);
        cfg.gpu_particle_vb_cap = std::clamp(read_ini_u32_w(p, L"gpu_particle_vb_cap", cfg.gpu_particle_vb_cap), 0u, 4096u);
        cfg.gpu_particle_min_free_va_mb = std::clamp(read_ini_u32_w(p, L"gpu_particle_min_free_va_mb", cfg.gpu_particle_min_free_va_mb), 128u, 2048u);
        cfg.sideload_sage_unlocked = read_ini_bool_w(p, L"sideload_sage_unlocked", cfg.sideload_sage_unlocked);
        cfg.multiplayer_safe = read_ini_bool_w(p, L"multiplayer_safe", cfg.multiplayer_safe);
        cfg.enable_profiler = read_ini_bool_w(p, L"enable_profiler", cfg.enable_profiler);
        cfg.enable_va_watchdog = read_ini_bool_w(p, L"enable_va_watchdog", cfg.enable_va_watchdog);
        cfg.strict_conflict_check = read_ini_bool_w(p, L"strict_conflict_check", cfg.strict_conflict_check);
        cfg.sim_workers = std::clamp(read_ini_u32_w(p, L"sim_workers", cfg.sim_workers), 0u, 31u);
        cfg.slab_max_mb = std::clamp(read_ini_u32_w(p, L"slab_max_mb", cfg.slab_max_mb), 32u, 2400u);
        cfg.collision_dense_neighbor_cap = std::clamp(read_ini_u32_w(p, L"collision_dense_neighbor_cap", cfg.collision_dense_neighbor_cap), 0u, 64u);
        cfg.profiler_dump_interval_sec = std::clamp(read_ini_u32_w(p, L"profiler_dump_interval_sec", cfg.profiler_dump_interval_sec), 2u, 300u);
        cfg.va_warn_free_mb = std::clamp(read_ini_u32_w(p, L"va_warn_free_mb", cfg.va_warn_free_mb), 128u, 1500u);
        cfg.benchmark_bullfrog_count = std::clamp(read_ini_u32_w(p, L"benchmark_bullfrog_count", cfg.benchmark_bullfrog_count), 0u, 200000u);
        cfg.benchmark_spawn_per_tick = std::clamp(read_ini_u32_w(p, L"benchmark_spawn_per_tick", cfg.benchmark_spawn_per_tick), 10u, 5000u);
        cfg.benchmark_move_per_tick = std::clamp(read_ini_u32_w(p, L"benchmark_move_per_tick", cfg.benchmark_move_per_tick), 16u, 5000u);
        cfg.hollow_swarm_count = std::clamp(read_ini_u32_w(p, L"hollow_swarm_count", cfg.hollow_swarm_count), 0u, 1000000u);
        cfg.hollow_proxy_pool_size = std::clamp(read_ini_u32_w(p, L"hollow_proxy_pool_size", cfg.hollow_proxy_pool_size), 32u, 2048u);
        cfg.hollow_full_tech = read_ini_bool_w(p, L"hollow_full_tech", cfg.hollow_full_tech);
        wchar_t tmpl_w[128]{};
        if (GetPrivateProfileStringW(L"CoronaMT", L"hollow_unit_template", L"",
                                     tmpl_w, static_cast<DWORD>(sizeof(tmpl_w) / sizeof(wchar_t)), p) > 0 && tmpl_w[0] != L'\0') {
            char tmpl_u8[256]{};
            const int n = WideCharToMultiByte(CP_UTF8, 0, tmpl_w, -1, tmpl_u8, static_cast<int>(sizeof(tmpl_u8)), nullptr, nullptr);
            if (n > 1) cfg.hollow_unit_template.assign(tmpl_u8);
        }
#if defined(CORONA_MT_LOCAL_SANDBOX)
        cfg.local_sandbox_ui = read_ini_bool_w(p, L"local_sandbox_ui", cfg.local_sandbox_ui);
        cfg.unlimited_camera_zoom = read_ini_bool_w(p, L"unlimited_camera_zoom", cfg.unlimited_camera_zoom);
#endif
    }
    } catch (...) {
    }
    return cfg;
}

void write_host_log_w(const std::wstring& dir_w, const std::string& line) noexcept {
    try {
    const std::wstring log_path = dir_w + L"\\CoronaMT.log";
    FILE* f = _wfopen(log_path.c_str(), L"ab");
    if (!f) return;
    SYSTEMTIME st{};
    GetLocalTime(&st);
    std::fprintf(f, "[%02u:%02u:%02u.%03u] %s\r\n",
                 st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, line.c_str());
    std::fclose(f);
    } catch (...) {
    }
}

void write_host_log(const std::string& dir, const std::string& line) noexcept {
    try {
    int wlen = MultiByteToWideChar(CP_UTF8, 0, dir.c_str(), -1, nullptr, 0);
    if (wlen > 1) {
        std::wstring wdir(static_cast<size_t>(wlen - 1), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, dir.c_str(), -1, wdir.data(), wlen);
        write_host_log_w(wdir, line);
        return;
    }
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

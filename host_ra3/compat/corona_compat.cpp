#include "host_ra3/compat/corona_compat.hpp"
#include "core/base/sync_primitives.hpp"
#include <sstream>
#include <windows.h>

namespace corona::host {

RuntimeEnvInfo probe_runtime_environment(const HostConfig& cfg) noexcept {
    RuntimeEnvInfo env{};
    env.has_enhancer_corona = GetModuleHandleW(L"EnhancerCorona.dll") != nullptr;
    env.has_lua_bridge = GetModuleHandleW(L"RA3LuaBridge.dll") != nullptr;
    env.has_sage_unlocked = GetModuleHandleW(L"CnCFpsUnlocker.dll") != nullptr;

    HMODULE d3d9 = GetModuleHandleW(L"d3d9.dll");
    if (d3d9) {
        // DXVK exports Direct3DCreate9On12 or lives in game Data dir rather than SysWOW64
        wchar_t path[MAX_PATH]{};
        if (GetModuleFileNameW(d3d9, path, MAX_PATH) > 0) {
            std::wstring wp(path);
            env.has_dxvk_d3d9 = (wp.find(L"Windows\\") == std::wstring::npos &&
                                 wp.find(L"WINDOWS\\") == std::wstring::npos);
        }
    }

    env.topology = job::detect_ccd_topology();
    const auto& cpu = base::detect_cpu_features();

    std::ostringstream oss;
    oss << "ENV: logical_cpus=" << env.topology.logical_cpus
        << " l3_groups=" << env.topology.l3_groups
        << " ccd0_mask=0x" << std::hex << env.topology.ccd0_mask
        << " ccd1_mask=0x" << env.topology.ccd1_mask << std::dec
        << " AVX2=" << (cpu.avx2 ? 1 : 0)
        << " FMA=" << (cpu.fma ? 1 : 0)
        << " EnhancerCorona=" << (env.has_enhancer_corona ? 1 : 0)
        << " RA3LuaBridge=" << (env.has_lua_bridge ? 1 : 0)
        << " LocalD3D9/DXVK=" << (env.has_dxvk_d3d9 ? 1 : 0)
        << " SAGEUnlocked=" << (env.has_sage_unlocked ? 1 : 0);
    write_host_log(cfg.dll_dir, oss.str());
    return env;
}

void apply_main_thread_ccd0_affinity(const job::CcdTopology& topo, const HostConfig& cfg) noexcept {
    if (!cfg.enable_ccd_affinity || topo.ccd0_mask == 0) return;
    if (topo.l3_groups <= 1) {
        write_host_log(cfg.dll_dir, "INFO: Single L3 cache domain detected; skipping thread affinity pinning");
        return;
    }
    // Pin main thread to CCD0 (3D V-Cache domain on dual-CCD Ryzen X3D) to avoid cross-CCD bouncing
    const DWORD_PTR prev = SetThreadAffinityMask(GetCurrentThread(), static_cast<DWORD_PTR>(topo.ccd0_mask));
    if (prev != 0) {
        write_host_log(cfg.dll_dir, "OK: Pinned T_MAIN to CCD0 L3/V-Cache affinity domain");
    }
}

} // namespace corona::host

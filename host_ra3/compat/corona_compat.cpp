#include "host_ra3/compat/corona_compat.hpp"
#include "core/base/sync_primitives.hpp"
#include <cstdio>
#include <sstream>
#include <unknwn.h>
#include <windows.h>

namespace corona::host {

namespace {
constexpr GUID kClsidClrMetaHost    = {0x9280188D, 0x0E8E, 0x4867, {0xB3, 0x0C, 0x7F, 0xA8, 0x38, 0x84, 0xE8, 0xDE}};
constexpr GUID kIidIClrMetaHost     = {0xD332DB9E, 0xB9B3, 0x4125, {0x82, 0x07, 0xA1, 0x48, 0x84, 0xF5, 0x32, 0x16}};
constexpr GUID kIidIClrRuntimeInfo  = {0xBD39D1D2, 0xBA2F, 0x486A, {0x89, 0xB0, 0xB4, 0xB0, 0xCB, 0x46, 0x68, 0x91}};
constexpr GUID kClsidClrRuntimeHost = {0x90F1A06E, 0x7712, 0x4762, {0x86, 0xB5, 0x7A, 0x5E, 0xBA, 0x6B, 0xDB, 0x02}};
constexpr GUID kIidIClrRuntimeHost  = {0x90F1A06C, 0x7712, 0x4762, {0x86, 0xB5, 0x7A, 0x5E, 0xBA, 0x6B, 0xDB, 0x02}};

using ClrCreateInstanceFn  = HRESULT(STDAPICALLTYPE*)(REFCLSID, REFIID, LPVOID*);
using MetaGetRuntimeFn     = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, LPCWSTR, REFIID, LPVOID*);
using InfoGetInterfaceFn   = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, REFCLSID, REFIID, LPVOID*);
using HostStartFn          = HRESULT(STDMETHODCALLTYPE*)(IUnknown*);
using HostExecInDomainFn   = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, DWORD*);

void probe_fps_cap_seh(uint32_t& out_cap, bool& out_patched) noexcept {
    out_cap = 30u;
    out_patched = false;
    __try {
        // RA3 1.12 frame limiter at 0x00BB3C50: `B8 E8 03 00 00 33 D2 F7 35 [D4 F9 CA 00]` (div [0x00CAF9D4])
        // Follow the live pointer at 0x00BB3C59 when intact so BOTH static-patched 60FPS binaries (editing 0x00CAF9D4)
        // AND runtime-redirected unlockers (redirecting 0x00BB3C59 -> custom slot) are detected accurately.
        uintptr_t fps_va = 0x00CAF9D4u;
        const auto* lim = reinterpret_cast<const uint8_t*>(0x00BB3C57u);
        bool redirected = false;
        if (lim[0] == 0xF7u && lim[1] == 0x35u) {
            const uintptr_t target = *reinterpret_cast<const uintptr_t*>(0x00BB3C59u);
            if (target >= 0x00010000u) {
                redirected = (target != 0x00CAF9D4u);
                fps_va = target;
            }
        } else {
            redirected = true;
        }
        const uint32_t cap = *reinterpret_cast<const uint32_t*>(fps_va);
        if (cap >= 15u && cap <= 1000u) out_cap = cap;
        // Stock 0x005FEBA2 begins with `03 05 6C 17 CE 00` (add eax, [0x00CE176C]); patched by 60/120 FPS mods
        const uint8_t b0 = *reinterpret_cast<const uint8_t*>(0x005FEBA2u);
        out_patched = (out_cap != 30u) || redirected || (b0 != 0x03u);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}
} // namespace

RuntimeEnvInfo probe_runtime_environment(const HostConfig& cfg) noexcept {
    RuntimeEnvInfo env{};
    env.has_enhancer_corona = GetModuleHandleW(L"EnhancerCorona.dll") != nullptr;
    env.has_lua_bridge = GetModuleHandleW(L"RA3LuaBridge.dll") != nullptr;
    env.has_sage_unlocked =
        GetModuleHandleW(L"CnCFpsUnlocker.dll") != nullptr ||
        GetModuleHandleW(L"CnCFpsUnlocker.original.dll") != nullptr ||
        GetFileAttributesW((cfg.dll_dir_w + L"\\CnCFpsUnlocker.dll").c_str()) != INVALID_FILE_ATTRIBUTES;

    // Auto-detect Astra Render runtime (tail70/tail47/tail46 DLLs or TAIL46/47/70 env vars)
    wchar_t env_probe[8]{};
    env.has_astra_render =
        GetModuleHandleW(L"tail70_runtime.dll") != nullptr ||
        GetModuleHandleW(L"tail47_runtime.dll") != nullptr ||
        GetModuleHandleW(L"tail46_runtime.dll") != nullptr ||
        GetModuleHandleW(L"astra_runtime.dll") != nullptr ||
        (GetEnvironmentVariableW(L"TAIL46_ENABLE", env_probe, 8) > 0 && env_probe[0] == L'1') ||
        (GetEnvironmentVariableW(L"TAIL47_ENABLE", env_probe, 8) > 0 && env_probe[0] == L'1') ||
        (GetEnvironmentVariableW(L"TAIL70_ENABLE", env_probe, 8) > 0 && env_probe[0] == L'1');

    HMODULE d3d9 = GetModuleHandleW(L"d3d9.dll");
    if (d3d9) {
        wchar_t path[MAX_PATH]{};
        if (GetModuleFileNameW(d3d9, path, MAX_PATH) > 0) {
            WIN32_FILE_ATTRIBUTE_DATA fad{};
            if (GetFileAttributesExW(path, GetFileExInfoStandard, &fad)) {
                const uint64_t bytes = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32u) | fad.nFileSizeLow;
                env.d3d9_size_kb = static_cast<uint32_t>((bytes + 1023u) / 1024u);
            }
            std::wstring wp(path);
            const bool is_local = (wp.find(L"Windows\\") == std::wstring::npos &&
                                   wp.find(L"WINDOWS\\") == std::wstring::npos);
            if (is_local) {
                env.has_local_d3d9 = true;
                // Distinguish real DXVK (>512 KB) from tiny 9 KB SAGEUnlocked d3d9.dll proxy
                env.has_dxvk_d3d9 = (env.d3d9_size_kb == 0u || env.d3d9_size_kb > 512u);
            }
        }
    }

    probe_fps_cap_seh(env.render_fps_cap, env.has_patched_fps_exe);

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
        << " LocalD3D9/DXVK=" << (env.has_dxvk_d3d9 ? 1 : 0);
    if (env.has_local_d3d9) {
        oss << "(" << env.d3d9_size_kb << "KB)";
    } else if (env.d3d9_size_kb > 0u) {
        oss << "(sys:" << env.d3d9_size_kb << "KB)";
    }
    oss << " RenderCap=" << env.render_fps_cap << (env.has_patched_fps_exe ? "(patched)" : "")
        << " SAGEUnlocked=" << (env.has_sage_unlocked ? 1 : 0)
        << " AstraRender=" << (env.has_astra_render ? 1 : 0);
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

void try_sideload_sage_unlocked_clr(const HostConfig& cfg, const RuntimeEnvInfo& env) noexcept {
    if (!cfg.sideload_sage_unlocked || !env.has_dxvk_d3d9) return;
    if (GetModuleHandleW(L"CnCFpsUnlocker.dll") != nullptr ||
        GetModuleHandleW(L"CnCFpsUnlocker.original.dll") != nullptr) {
        return;
    }

    const std::wstring unlocker_path = cfg.dll_dir_w + L"\\CnCFpsUnlocker.dll";
    if (GetFileAttributesW(unlocker_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return;
    }

    // Dynamic load mscoree.dll (zero static import overhead when CnCFpsUnlocker.dll is absent)
    HMODULE mscoree = LoadLibraryW(L"mscoree.dll");
    if (!mscoree) {
        write_host_log(cfg.dll_dir, "WARN: CnCFpsUnlocker.dll found alongside DXVK but mscoree.dll unavailable");
        return;
    }
    auto create_inst = reinterpret_cast<ClrCreateInstanceFn>(GetProcAddress(mscoree, "CLRCreateInstance"));
    if (!create_inst) {
        write_host_log(cfg.dll_dir, "WARN: CLRCreateInstance export not found in mscoree.dll");
        return;
    }

    IUnknown* meta = nullptr;
    IUnknown* info = nullptr;
    IUnknown* host = nullptr;
    HRESULT hr = create_inst(kClsidClrMetaHost, kIidIClrMetaHost, reinterpret_cast<LPVOID*>(&meta));
    if (SUCCEEDED(hr) && meta) {
        void** vt = *reinterpret_cast<void***>(meta);
        hr = reinterpret_cast<MetaGetRuntimeFn>(vt[3])(meta, L"v4.0.30319", kIidIClrRuntimeInfo, reinterpret_cast<LPVOID*>(&info));
    }
    if (SUCCEEDED(hr) && info) {
        void** vt = *reinterpret_cast<void***>(info);
        hr = reinterpret_cast<InfoGetInterfaceFn>(vt[9])(info, kClsidClrRuntimeHost, kIidIClrRuntimeHost, reinterpret_cast<LPVOID*>(&host));
    }
    if (SUCCEEDED(hr) && host) {
        void** vt = *reinterpret_cast<void***>(host);
        hr = reinterpret_cast<HostStartFn>(vt[3])(host);
        if (SUCCEEDED(hr) || hr == S_FALSE) {
            DWORD ret_val = 0;
            hr = reinterpret_cast<HostExecInDomainFn>(vt[11])(
                host, unlocker_path.c_str(), L"SAGEUnlocked.DllEntry", L"Run", cfg.dll_dir_w.c_str(), &ret_val);
            char msg[220]{};
            if (SUCCEEDED(hr)) {
                std::snprintf(msg, sizeof(msg),
                    "OK: Side-loaded CnCFpsUnlocker.dll via CLR v4.0 (ret=%lu -> DXVK + HighFPS/Zoom/AutoRepair active simultaneously!)",
                    static_cast<unsigned long>(ret_val));
            } else {
                std::snprintf(msg, sizeof(msg),
                    "WARN: CnCFpsUnlocker.dll CLR ExecuteInDefaultAppDomain failed (hr=0x%08lX)",
                    static_cast<unsigned long>(hr));
            }
            write_host_log(cfg.dll_dir, msg);
        }
    } else {
        char msg[160]{};
        std::snprintf(msg, sizeof(msg),
            "WARN: CLR v4.0.30319 host init failed for CnCFpsUnlocker.dll (hr=0x%08lX)",
            static_cast<unsigned long>(hr));
        write_host_log(cfg.dll_dir, msg);
    }

    if (host) host->Release();
    if (info) info->Release();
    if (meta) meta->Release();
}

} // namespace corona::host

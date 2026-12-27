#include "host_ra3/hooks/d3d9_render_opt.hpp"
#include "core/base/sync_primitives.hpp"
#include "host_ra3/hooks/hook_manager.hpp"
#include "host_ra3/loader/conflict_audit.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <d3d9.h>
#include <immintrin.h>
#include <string>
#include <windows.h>

namespace corona::host {

namespace {

constexpr uintptr_t kAddrBeginScene = 0x009CCF40u; // D3D9RenderDevice::BeginScene (__thiscall)
constexpr uint8_t kPrologue9CCF40[6] = {0x83, 0xEC, 0x30, 0x56, 0x8B, 0xF1};
constexpr uintptr_t kAddrDrawInstanced = 0x009BD7C0u; // D3D9::DrawInstanced (__cdecl)
constexpr uint8_t kPrologue9BD7C0[7] = {0x8B, 0x44, 0x24, 0x10, 0x83, 0xEC, 0x08};
using BeginSceneHookFn = uint8_t(__fastcall*)(void* ecx_rdev, void* edx_unused);
using DrawInstancedFn  = void(__cdecl*)(void*, void*, void*, void*, const float*, uint32_t, uint32_t, uint32_t);
using RdevSetShaderFn  = void(__fastcall*)(void*, void*, void*);
using RdevGetDevFn     = IDirect3DDevice9*(__fastcall*)(void*, void*);
using EffGetPassesFn   = int(__fastcall*)(void*, void*);
using EffSetPassFn     = void(__fastcall*)(void*, void*, int);
using EffVoidFn        = void(__fastcall*)(void*, void*);

// Standard fixed IDirect3DDevice9 vtable indices (d3d9.h ABI)
constexpr size_t kIdxReset          = 16u;
constexpr size_t kIdxPresent        = 17u;
constexpr size_t kIdxBeginScene     = 41u;
constexpr size_t kIdxEndScene       = 42u;
constexpr size_t kIdxSetRS          = 57u;
constexpr size_t kIdxCreateSB       = 59u;
constexpr size_t kIdxBeginSB        = 60u;
constexpr size_t kIdxEndSB          = 61u;
constexpr size_t kIdxSetTex         = 65u;
constexpr size_t kIdxSetSS          = 69u;
constexpr size_t kIdxDIP            = 82u;
constexpr size_t kIdxSetVDecl       = 87u;
constexpr size_t kIdxSetVS          = 92u;
constexpr size_t kIdxSetVSC         = 94u;
constexpr size_t kIdxSetStream      = 100u;
constexpr size_t kIdxSetStreamFreq  = 102u;
constexpr size_t kIdxSetIB          = 104u;
constexpr size_t kIdxSetPS          = 107u;
constexpr size_t kIdxSetPSC         = 109u;
constexpr size_t kIdxSBApply        = 5u; // IDirect3DStateBlock9::Apply

using ResetFn        = HRESULT(WINAPI*)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
using PresentFn      = HRESULT(WINAPI*)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
using BeginSceneFn   = HRESULT(WINAPI*)(IDirect3DDevice9*);
using EndSceneFn     = HRESULT(WINAPI*)(IDirect3DDevice9*);
using SetRSFn        = HRESULT(WINAPI*)(IDirect3DDevice9*, D3DRENDERSTATETYPE, DWORD);
using CreateSBFn     = HRESULT(WINAPI*)(IDirect3DDevice9*, D3DSTATEBLOCKTYPE, IDirect3DStateBlock9**);
using BeginSBFn      = HRESULT(WINAPI*)(IDirect3DDevice9*);
using EndSBFn        = HRESULT(WINAPI*)(IDirect3DDevice9*, IDirect3DStateBlock9**);
using SetTexFn       = HRESULT(WINAPI*)(IDirect3DDevice9*, DWORD, IDirect3DBaseTexture9*);
using SetSSFn        = HRESULT(WINAPI*)(IDirect3DDevice9*, DWORD, D3DSAMPLERSTATETYPE, DWORD);
using DIPFn          = HRESULT(WINAPI*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT);
using SetVDeclFn     = HRESULT(WINAPI*)(IDirect3DDevice9*, IDirect3DVertexDeclaration9*);
using SetVSFn        = HRESULT(WINAPI*)(IDirect3DDevice9*, IDirect3DVertexShader9*);
using SetVSCFn       = HRESULT(WINAPI*)(IDirect3DDevice9*, UINT, const float*, UINT);
using SetStreamFn    = HRESULT(WINAPI*)(IDirect3DDevice9*, UINT, IDirect3DVertexBuffer9*, UINT, UINT);
using SetFreqFn      = HRESULT(WINAPI*)(IDirect3DDevice9*, UINT, UINT);
using SetIBFn        = HRESULT(WINAPI*)(IDirect3DDevice9*, IDirect3DIndexBuffer9*);
using SetPSFn        = HRESULT(WINAPI*)(IDirect3DDevice9*, IDirect3DPixelShader9*);
using SetPSCFn       = HRESULT(WINAPI*)(IDirect3DDevice9*, UINT, const float*, UINT);
using SBApplyFn      = HRESULT(WINAPI*)(IDirect3DStateBlock9*);

InlineHook g_hook_begin{};
InlineHook g_hook_draw_inst{};
base::ShutdownGate g_gate_ropt{};
std::string g_dll_dir;
bool g_cache_enabled = true;
bool g_profiler_enabled = false;
std::atomic<BeginSceneExtraCb> g_extra_cb{nullptr};
std::atomic<BeginSceneExtraCb> g_pre_present_cb{nullptr};

void** g_vtbl = nullptr;
void** g_sb_vtbl = nullptr;
bool g_vtbl_patched = false;
bool g_dip_patched = false;
bool g_sb_patched = false;

ResetFn      g_oReset = nullptr;
PresentFn    g_oPresent = nullptr;
BeginSceneFn g_oBeginScene = nullptr;
EndSceneFn   g_oEndScene = nullptr;
SetRSFn      g_oSetRS = nullptr;
CreateSBFn   g_oCreateSB = nullptr;
BeginSBFn    g_oBeginSB = nullptr;
EndSBFn      g_oEndSB = nullptr;
SetTexFn     g_oSetTex = nullptr;
SetSSFn      g_oSetSS = nullptr;
DIPFn        g_oDIP = nullptr;
SetVDeclFn   g_oSetVDecl = nullptr;
SetVSFn      g_oSetVS = nullptr;
SetVSCFn     g_oSetVSC = nullptr;
SetStreamFn  g_oSetStream = nullptr;
SetFreqFn    g_oSetFreq = nullptr;
SetIBFn      g_oSetIB = nullptr;
SetPSFn      g_oSetPS = nullptr;
SetPSCFn     g_oSetPSC = nullptr;
SBApplyFn    g_oSBApply = nullptr;

// Frame-scoped shadow cache (zero cross-frame stale pointer ABA risk, zero heap allocs!)
struct ShadowCache {
    bool recording_sb = false;
    DWORD rs_val[256]{};
    uint8_t rs_valid[256]{};
    IDirect3DBaseTexture9* tex[16]{};
    uint8_t tex_valid[16]{};
    DWORD ss_val[16][16]{};
    uint8_t ss_valid[16][16]{};
    IDirect3DVertexDeclaration9* vdecl = nullptr;
    uint8_t vdecl_valid = 0;
    IDirect3DVertexShader9* vs = nullptr;
    uint8_t vs_valid = 0;
    IDirect3DPixelShader9* ps = nullptr;
    uint8_t ps_valid = 0;
    IDirect3DIndexBuffer9* ib = nullptr;
    uint8_t ib_valid = 0;
    struct StreamRec {
        IDirect3DVertexBuffer9* vb = nullptr;
        UINT off = 0, stride = 0, freq = 1;
        uint8_t valid = 0;
    } stream[4]{};
    alignas(32) float vsc[256 * 4]{};
    uint64_t vsc_mask[4]{};
    alignas(32) float psc[224 * 4]{};
    uint64_t psc_mask[4]{};

    void invalidate_all() noexcept {
        std::memset(rs_valid, 0, sizeof(rs_valid));
        std::memset(tex_valid, 0, sizeof(tex_valid));
        std::memset(ss_valid, 0, sizeof(ss_valid));
        vdecl_valid = vs_valid = ps_valid = ib_valid = 0;
        for (auto& s : stream) { s.valid = 0; s.freq = 1; }
        vsc_mask[0] = vsc_mask[1] = vsc_mask[2] = vsc_mask[3] = 0u;
        psc_mask[0] = psc_mask[1] = psc_mask[2] = psc_mask[3] = 0u;
    }

    static inline bool mask_all_set(const uint64_t m[4], UINT start, UINT count) noexcept {
        UINT idx = start >> 6u;
        UINT bit = start & 63u;
        UINT rem = count;
        while (rem > 0u) {
            const UINT take = (64u - bit < rem) ? (64u - bit) : rem;
            const uint64_t bits = (take == 64u) ? ~uint64_t(0u) : ((uint64_t(1u) << take) - 1u) << bit;
            if ((m[idx] & bits) != bits) return false;
            rem -= take;
            ++idx;
            bit = 0u;
        }
        return true;
    }

    static inline void mask_set_range(uint64_t m[4], UINT start, UINT count) noexcept {
        UINT idx = start >> 6u;
        UINT bit = start & 63u;
        UINT rem = count;
        while (rem > 0u) {
            const UINT take = (64u - bit < rem) ? (64u - bit) : rem;
            const uint64_t bits = (take == 64u) ? ~uint64_t(0u) : ((uint64_t(1u) << take) - 1u) << bit;
            m[idx] |= bits;
            rem -= take;
            ++idx;
            bit = 0u;
        }
    }

    static inline void mask_clear_range(uint64_t m[4], UINT start, UINT count) noexcept {
        UINT idx = start >> 6u;
        UINT bit = start & 63u;
        UINT rem = count;
        while (rem > 0u) {
            const UINT take = (64u - bit < rem) ? (64u - bit) : rem;
            const uint64_t bits = (take == 64u) ? ~uint64_t(0u) : ((uint64_t(1u) << take) - 1u) << bit;
            m[idx] &= ~bits;
            rem -= take;
            ++idx;
            bit = 0u;
        }
    }
};

ShadowCache g_sc{};

// Plain T_RENDER-owned hot-path counters (avoids 100k+/frame x86 lock cmpxchg8b spin-loops!).
// Flushed to atomics once per Present() for telemetry readers.
uint64_t g_rt_st_total = 0, g_rt_st_skip = 0;
uint64_t g_rt_cf_total = 0, g_rt_cf_skip = 0;

std::atomic<uint64_t> g_st_total{0}, g_st_skip{0};
std::atomic<uint64_t> g_cf_total{0}, g_cf_skip{0};

inline bool float4_eq_simd(const float* dst, const float* src, UINT count) noexcept {
    const auto* a = reinterpret_cast<const __m128i*>(dst);
    const auto* b = reinterpret_cast<const __m128i*>(src);
    UINT i = 0u;
    for (; i + 1u < count; i += 2u) {
        const __m256i va = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i));
        const __m256i vb = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + i));
        const __m256i eq = _mm256_cmpeq_epi32(va, vb);
        if (_mm256_movemask_epi8(eq) != -1) return false;
    }
    if (i < count) {
        const __m128i va = _mm_loadu_si128(a + i);
        const __m128i vb = _mm_loadu_si128(b + i);
        if (_mm_movemask_epi8(_mm_cmpeq_epi32(va, vb)) != 0xFFFF) return false;
    }
    return true;
}

inline void float4_copy_simd(float* dst, const float* src, UINT count) noexcept {
    auto* a = reinterpret_cast<__m128i*>(dst);
    const auto* b = reinterpret_cast<const __m128i*>(src);
    UINT i = 0u;
    for (; i + 1u < count; i += 2u) {
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(a + i),
                            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + i)));
    }
    if (i < count) {
        _mm_storeu_si128(a + i, _mm_loadu_si128(b + i));
    }
}
std::atomic<uint32_t> g_last_dips{0}, g_last_batch_dips{0}, g_last_tris{0}, g_last_passes{0};
std::atomic<float> g_last_render_ms{0.0f}, g_last_present_ms{0.0f}, g_last_frame_ms{0.0f}, g_live_fps{0.0f};
LARGE_INTEGER g_qpc_freq{};
LARGE_INTEGER g_t_begin{}, g_t_prev_present{}, g_t_fps_anchor{};
int64_t g_cur_render_ticks = 0;
uint32_t g_cur_passes = 0;
uint32_t g_fps_frames = 0;
uint32_t g_cur_dips = 0, g_cur_tris = 0;
uint64_t g_frame_counter = 0;

HRESULT WINAPI dt_SBApply(IDirect3DStateBlock9* sb) {
    g_sc.invalidate_all();
    return g_oSBApply(sb);
}

void hook_stateblock_apply(IDirect3DStateBlock9* sb) noexcept {
    if (g_sb_patched || !sb) return;
    void** vtbl = *reinterpret_cast<void***>(sb);
    if (!vtbl || !vtbl[kIdxSBApply]) return;
    DWORD old_p = 0;
    if (VirtualProtect(&vtbl[kIdxSBApply], sizeof(void*), PAGE_READWRITE, &old_p)) {
        g_oSBApply = reinterpret_cast<SBApplyFn>(vtbl[kIdxSBApply]);
        vtbl[kIdxSBApply] = reinterpret_cast<void*>(&dt_SBApply);
        VirtualProtect(&vtbl[kIdxSBApply], sizeof(void*), old_p, &old_p);
        g_sb_vtbl = vtbl;
        g_sb_patched = true;
    }
}

HRESULT WINAPI dt_Reset(IDirect3DDevice9* dev, D3DPRESENT_PARAMETERS* pp) {
    g_sc.invalidate_all();
    return g_oReset(dev, pp);
}

HRESULT WINAPI dt_BeginScene(IDirect3DDevice9* dev) {
    QueryPerformanceCounter(&g_t_begin);
    return g_oBeginScene(dev);
}

HRESULT WINAPI dt_EndScene(IDirect3DDevice9* dev) {
    const HRESULT hr = g_oEndScene(dev);
    if (g_t_begin.QuadPart != 0) {
        LARGE_INTEGER t_end{};
        QueryPerformanceCounter(&t_end);
        g_cur_render_ticks += (t_end.QuadPart - g_t_begin.QuadPart);
        ++g_cur_passes;
        g_t_begin.QuadPart = 0;
    }
    return hr;
}

HRESULT WINAPI dt_Present(IDirect3DDevice9* dev, const RECT* sr, const RECT* dr, HWND hw, const RGNDATA* rg) {
    if (auto cb = g_pre_present_cb.load(std::memory_order_acquire)) {
        cb(dev);
    }
    LARGE_INTEGER t0{}, t1{};
    QueryPerformanceCounter(&t0);
    const HRESULT hr = g_oPresent(dev, sr, dr, hw, rg);
    QueryPerformanceCounter(&t1);

    if (g_qpc_freq.QuadPart > 0) {
        const double inv_ms = 1000.0 / static_cast<double>(g_qpc_freq.QuadPart);
        const float pms = static_cast<float>(static_cast<double>(t1.QuadPart - t0.QuadPart) * inv_ms);
        const float rms = static_cast<float>(static_cast<double>(g_cur_render_ticks) * inv_ms);
        const float prev_r = g_last_render_ms.load(std::memory_order_relaxed);
        const float prev_p = g_last_present_ms.load(std::memory_order_relaxed);
        g_last_render_ms.store(prev_r > 0.01f ? (prev_r * 0.85f + rms * 0.15f) : rms, std::memory_order_relaxed);
        g_last_present_ms.store(prev_p > 0.01f ? (prev_p * 0.85f + pms * 0.15f) : pms, std::memory_order_relaxed);
        g_last_passes.store(g_cur_passes, std::memory_order_relaxed);
        if (g_t_prev_present.QuadPart != 0) {
            const float fms = static_cast<float>(static_cast<double>(t1.QuadPart - g_t_prev_present.QuadPart) * inv_ms);
            const float prev_f = g_last_frame_ms.load(std::memory_order_relaxed);
            g_last_frame_ms.store(prev_f > 0.01f ? (prev_f * 0.85f + fms * 0.15f) : fms, std::memory_order_relaxed);
        }
        g_t_prev_present = t1;
        ++g_fps_frames;
        if (g_t_fps_anchor.QuadPart == 0) {
            g_t_fps_anchor = t1;
        } else {
            const double dt = static_cast<double>(t1.QuadPart - g_t_fps_anchor.QuadPart) /
                              static_cast<double>(g_qpc_freq.QuadPart);
            if (dt >= 0.5) {
                g_live_fps.store(static_cast<float>(static_cast<double>(g_fps_frames) / dt), std::memory_order_relaxed);
                g_fps_frames = 0;
                g_t_fps_anchor = t1;
            }
        }
    }

    g_sc.invalidate_all();
    g_st_total.store(g_rt_st_total, std::memory_order_relaxed);
    g_st_skip.store(g_rt_st_skip, std::memory_order_relaxed);
    g_cf_total.store(g_rt_cf_total, std::memory_order_relaxed);
    g_cf_skip.store(g_rt_cf_skip, std::memory_order_relaxed);
    g_t_begin.QuadPart = 0;
    g_cur_render_ticks = 0;
    g_cur_passes = 0;
    if (g_dip_patched) {
        g_last_dips.store(g_cur_dips, std::memory_order_relaxed);
        g_last_tris.store(g_cur_tris, std::memory_order_relaxed);
        g_cur_dips = g_cur_tris = 0;
    }

    const uint64_t fr = ++g_frame_counter;
    if (g_profiler_enabled && (fr % 120u) == 0u) {
        const uint64_t st_t = g_st_total.load(std::memory_order_relaxed);
        const uint64_t st_s = g_st_skip.load(std::memory_order_relaxed);
        const uint64_t cf_t = g_cf_total.load(std::memory_order_relaxed);
        const uint64_t cf_s = g_cf_skip.load(std::memory_order_relaxed);
        const double st_pct = st_t ? (100.0 * static_cast<double>(st_s) / static_cast<double>(st_t)) : 0.0;
        const double cf_pct = cf_t ? (100.0 * static_cast<double>(cf_s) / static_cast<double>(cf_t)) : 0.0;
        char buf[320]{};
        std::snprintf(buf, sizeof(buf),
            "D3D9 RENDER OPT: fps=%.1f render_cpu=%.2fms present=%.2fms dips=%u tris=%u "
            "state_dedup=%.1f%%(%llu/%llu) const_dedup=%.1f%%(%llu/%llu)",
            g_live_fps.load(std::memory_order_relaxed),
            g_last_render_ms.load(std::memory_order_relaxed),
            g_last_present_ms.load(std::memory_order_relaxed),
            g_last_dips.load(std::memory_order_relaxed),
            g_last_tris.load(std::memory_order_relaxed),
            st_pct, static_cast<unsigned long long>(st_s), static_cast<unsigned long long>(st_t),
            cf_pct, static_cast<unsigned long long>(cf_s), static_cast<unsigned long long>(cf_t));
        write_host_log(g_dll_dir, buf);
    }
    return hr;
}

HRESULT WINAPI dt_CreateSB(IDirect3DDevice9* dev, D3DSTATEBLOCKTYPE t, IDirect3DStateBlock9** out) {
    const HRESULT hr = g_oCreateSB(dev, t, out);
    if (SUCCEEDED(hr) && out && *out) hook_stateblock_apply(*out);
    return hr;
}

HRESULT WINAPI dt_BeginSB(IDirect3DDevice9* dev) {
    g_sc.recording_sb = true;
    return g_oBeginSB(dev);
}

HRESULT WINAPI dt_EndSB(IDirect3DDevice9* dev, IDirect3DStateBlock9** out) {
    g_sc.recording_sb = false;
    g_sc.invalidate_all();
    const HRESULT hr = g_oEndSB(dev, out);
    if (SUCCEEDED(hr) && out && *out) hook_stateblock_apply(*out);
    return hr;
}

HRESULT WINAPI dt_SetRS(IDirect3DDevice9* dev, D3DRENDERSTATETYPE st, DWORD val) {
    if (g_cache_enabled && !g_sc.recording_sb && static_cast<uint32_t>(st) < 256u) {
        ++g_rt_st_total;
        const uint32_t i = static_cast<uint32_t>(st);
        if (g_sc.rs_valid[i] && g_sc.rs_val[i] == val) {
            ++g_rt_st_skip;
            return D3D_OK;
        }
        g_sc.rs_val[i] = val;
        g_sc.rs_valid[i] = 1;
    }
    return g_oSetRS(dev, st, val);
}

HRESULT WINAPI dt_SetTex(IDirect3DDevice9* dev, DWORD stage, IDirect3DBaseTexture9* tex) {
    if (g_cache_enabled && !g_sc.recording_sb && stage < 16u) {
        ++g_rt_st_total;
        if (g_sc.tex_valid[stage] && g_sc.tex[stage] == tex) {
            ++g_rt_st_skip;
            return D3D_OK;
        }
        g_sc.tex[stage] = tex;
        g_sc.tex_valid[stage] = 1;
    }
    return g_oSetTex(dev, stage, tex);
}

HRESULT WINAPI dt_SetSS(IDirect3DDevice9* dev, DWORD stage, D3DSAMPLERSTATETYPE type, DWORD val) {
    if (g_cache_enabled && !g_sc.recording_sb && stage < 16u && static_cast<uint32_t>(type) < 16u) {
        ++g_rt_st_total;
        const uint32_t t = static_cast<uint32_t>(type);
        if (g_sc.ss_valid[stage][t] && g_sc.ss_val[stage][t] == val) {
            ++g_rt_st_skip;
            return D3D_OK;
        }
        g_sc.ss_val[stage][t] = val;
        g_sc.ss_valid[stage][t] = 1;
    }
    return g_oSetSS(dev, stage, type, val);
}

HRESULT WINAPI dt_SetVDecl(IDirect3DDevice9* dev, IDirect3DVertexDeclaration9* decl) {
    if (g_cache_enabled && !g_sc.recording_sb) {
        ++g_rt_st_total;
        if (g_sc.vdecl_valid && g_sc.vdecl == decl) {
            ++g_rt_st_skip;
            return D3D_OK;
        }
        g_sc.vdecl = decl;
        g_sc.vdecl_valid = 1;
    }
    return g_oSetVDecl(dev, decl);
}

HRESULT WINAPI dt_SetVS(IDirect3DDevice9* dev, IDirect3DVertexShader9* vs) {
    if (g_cache_enabled && !g_sc.recording_sb) {
        ++g_rt_st_total;
        if (g_sc.vs_valid && g_sc.vs == vs) {
            ++g_rt_st_skip;
            return D3D_OK;
        }
        g_sc.vs = vs;
        g_sc.vs_valid = 1;
    }
    return g_oSetVS(dev, vs);
}

HRESULT WINAPI dt_SetPS(IDirect3DDevice9* dev, IDirect3DPixelShader9* ps) {
    if (g_cache_enabled && !g_sc.recording_sb) {
        ++g_rt_st_total;
        if (g_sc.ps_valid && g_sc.ps == ps) {
            ++g_rt_st_skip;
            return D3D_OK;
        }
        g_sc.ps = ps;
        g_sc.ps_valid = 1;
    }
    return g_oSetPS(dev, ps);
}

HRESULT WINAPI dt_SetIB(IDirect3DDevice9* dev, IDirect3DIndexBuffer9* ib) {
    if (g_cache_enabled && !g_sc.recording_sb) {
        ++g_rt_st_total;
        if (g_sc.ib_valid && g_sc.ib == ib) {
            ++g_rt_st_skip;
            return D3D_OK;
        }
        g_sc.ib = ib;
        g_sc.ib_valid = 1;
    }
    return g_oSetIB(dev, ib);
}

HRESULT WINAPI dt_SetStream(IDirect3DDevice9* dev, UINT idx, IDirect3DVertexBuffer9* vb, UINT off, UINT stride) {
    if (g_cache_enabled && !g_sc.recording_sb && idx < 4u) {
        ++g_rt_st_total;
        auto& s = g_sc.stream[idx];
        if (s.valid && s.vb == vb && s.off == off && s.stride == stride) {
            ++g_rt_st_skip;
            return D3D_OK;
        }
        s.vb = vb; s.off = off; s.stride = stride; s.valid = 1;
    }
    return g_oSetStream(dev, idx, vb, off, stride);
}

HRESULT WINAPI dt_SetFreq(IDirect3DDevice9* dev, UINT idx, UINT freq) {
    if (idx < 4u) g_sc.stream[idx].freq = freq;
    return g_oSetFreq(dev, idx, freq);
}

HRESULT WINAPI dt_SetVSC(IDirect3DDevice9* dev, UINT start, const float* data, UINT count) {
    if (g_cache_enabled && !g_sc.recording_sb && data && count > 0u && start < 256u && count <= 256u - start) {
        ++g_rt_cf_total;
        float* dst = g_sc.vsc + start * 4u;
        if (ShadowCache::mask_all_set(g_sc.vsc_mask, start, count) && float4_eq_simd(dst, data, count)) {
            ++g_rt_cf_skip;
            return D3D_OK;
        }
        float4_copy_simd(dst, data, count);
        ShadowCache::mask_set_range(g_sc.vsc_mask, start, count);
    }
    return g_oSetVSC(dev, start, data, count);
}

HRESULT WINAPI dt_SetPSC(IDirect3DDevice9* dev, UINT start, const float* data, UINT count) {
    if (g_cache_enabled && !g_sc.recording_sb && data && count > 0u && start < 224u && count <= 224u - start) {
        ++g_rt_cf_total;
        float* dst = g_sc.psc + start * 4u;
        if (ShadowCache::mask_all_set(g_sc.psc_mask, start, count) && float4_eq_simd(dst, data, count)) {
            ++g_rt_cf_skip;
            return D3D_OK;
        }
        float4_copy_simd(dst, data, count);
        ShadowCache::mask_set_range(g_sc.psc_mask, start, count);
    }
    return g_oSetPSC(dev, start, data, count);
}

HRESULT WINAPI dt_DIP(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, INT bv, UINT mv, UINT nv, UINT si, UINT pc) {
    ++g_cur_dips;
    if (type == D3DPT_TRIANGLELIST) g_cur_tris += pc;
    return g_oDIP(dev, type, bv, mv, nv, si, pc);
}

void attach_d3d9_vtable(IDirect3DDevice9* dev) noexcept {
    if (g_vtbl_patched || !dev) return;
    void** vtbl = *reinterpret_cast<void***>(dev);
    if (!vtbl || !vtbl[kIdxPresent] || !vtbl[kIdxSetPSC]) return;

    DWORD old_p = 0;
    if (!VirtualProtect(&vtbl[kIdxReset], sizeof(void*) * (kIdxSetPSC - kIdxReset + 1u), PAGE_READWRITE, &old_p)) {
        return;
    }
    g_oReset      = reinterpret_cast<ResetFn>(vtbl[kIdxReset]);
    g_oPresent    = reinterpret_cast<PresentFn>(vtbl[kIdxPresent]);
    g_oBeginScene = reinterpret_cast<BeginSceneFn>(vtbl[kIdxBeginScene]);
    g_oEndScene   = reinterpret_cast<EndSceneFn>(vtbl[kIdxEndScene]);
    g_oSetRS      = reinterpret_cast<SetRSFn>(vtbl[kIdxSetRS]);
    g_oCreateSB   = reinterpret_cast<CreateSBFn>(vtbl[kIdxCreateSB]);
    g_oBeginSB    = reinterpret_cast<BeginSBFn>(vtbl[kIdxBeginSB]);
    g_oEndSB      = reinterpret_cast<EndSBFn>(vtbl[kIdxEndSB]);
    g_oSetTex     = reinterpret_cast<SetTexFn>(vtbl[kIdxSetTex]);
    g_oSetSS      = reinterpret_cast<SetSSFn>(vtbl[kIdxSetSS]);
    g_oSetVDecl   = reinterpret_cast<SetVDeclFn>(vtbl[kIdxSetVDecl]);
    g_oSetVS      = reinterpret_cast<SetVSFn>(vtbl[kIdxSetVS]);
    g_oSetVSC     = reinterpret_cast<SetVSCFn>(vtbl[kIdxSetVSC]);
    g_oSetStream  = reinterpret_cast<SetStreamFn>(vtbl[kIdxSetStream]);
    g_oSetFreq    = reinterpret_cast<SetFreqFn>(vtbl[kIdxSetStreamFreq]);
    g_oSetIB      = reinterpret_cast<SetIBFn>(vtbl[kIdxSetIB]);
    g_oSetPS      = reinterpret_cast<SetPSFn>(vtbl[kIdxSetPS]);
    g_oSetPSC     = reinterpret_cast<SetPSCFn>(vtbl[kIdxSetPSC]);

    vtbl[kIdxReset]         = reinterpret_cast<void*>(&dt_Reset);
    vtbl[kIdxPresent]       = reinterpret_cast<void*>(&dt_Present);
    vtbl[kIdxBeginScene]    = reinterpret_cast<void*>(&dt_BeginScene);
    vtbl[kIdxEndScene]      = reinterpret_cast<void*>(&dt_EndScene);
    vtbl[kIdxSetRS]         = reinterpret_cast<void*>(&dt_SetRS);
    vtbl[kIdxCreateSB]      = reinterpret_cast<void*>(&dt_CreateSB);
    vtbl[kIdxBeginSB]       = reinterpret_cast<void*>(&dt_BeginSB);
    vtbl[kIdxEndSB]         = reinterpret_cast<void*>(&dt_EndSB);
    vtbl[kIdxSetTex]        = reinterpret_cast<void*>(&dt_SetTex);
    vtbl[kIdxSetSS]         = reinterpret_cast<void*>(&dt_SetSS);
    vtbl[kIdxSetVDecl]      = reinterpret_cast<void*>(&dt_SetVDecl);
    vtbl[kIdxSetVS]         = reinterpret_cast<void*>(&dt_SetVS);
    vtbl[kIdxSetVSC]        = reinterpret_cast<void*>(&dt_SetVSC);
    vtbl[kIdxSetStream]     = reinterpret_cast<void*>(&dt_SetStream);
    vtbl[kIdxSetStreamFreq] = reinterpret_cast<void*>(&dt_SetFreq);
    vtbl[kIdxSetIB]         = reinterpret_cast<void*>(&dt_SetIB);
    vtbl[kIdxSetPS]         = reinterpret_cast<void*>(&dt_SetPS);
    vtbl[kIdxSetPSC]        = reinterpret_cast<void*>(&dt_SetPSC);

    if (g_profiler_enabled && vtbl[kIdxDIP]) {
        g_oDIP = reinterpret_cast<DIPFn>(vtbl[kIdxDIP]);
        vtbl[kIdxDIP] = reinterpret_cast<void*>(&dt_DIP);
        g_dip_patched = true;
    }

    VirtualProtect(&vtbl[kIdxReset], sizeof(void*) * (kIdxSetPSC - kIdxReset + 1u), old_p, &old_p);
    g_vtbl = vtbl;
    g_vtbl_patched = true;

    // Proactively hook IDirect3DStateBlock9::Apply even for StateBlocks created before frame 1
    // (critical on native Windows D3D9 where pre-created StateBlocks modify device states outside dt_CreateSB)
    if (g_cache_enabled && !g_sb_patched && g_oCreateSB) {
        IDirect3DStateBlock9* probe_sb = nullptr;
        if (SUCCEEDED(g_oCreateSB(dev, D3DSBT_PIXELSTATE, &probe_sb)) && probe_sb) {
            hook_stateblock_apply(probe_sb);
            probe_sb->Release();
        }
    }

    write_host_log(g_dll_dir, g_cache_enabled
        ? (g_sb_patched
            ? "OK: D3D9 Render Optimizer attached (State+Constant Dedup Cache active, StateBlock::Apply hooked)"
            : "OK: D3D9 Render Optimizer attached (State+Constant Dedup Cache active, lazy StateBlock hook)")
        : "OK: D3D9 Render Telemetry attached (State Cache disabled via config)");
}

void detach_d3d9_vtable() noexcept {
    if (g_sb_patched && g_sb_vtbl && g_oSBApply) {
        DWORD old_p = 0;
        if (VirtualProtect(&g_sb_vtbl[kIdxSBApply], sizeof(void*), PAGE_READWRITE, &old_p)) {
            g_sb_vtbl[kIdxSBApply] = reinterpret_cast<void*>(g_oSBApply);
            VirtualProtect(&g_sb_vtbl[kIdxSBApply], sizeof(void*), old_p, &old_p);
        }
        g_sb_patched = false;
    }
    if (!g_vtbl_patched || !g_vtbl) return;
    DWORD old_p = 0;
    if (VirtualProtect(&g_vtbl[kIdxReset], sizeof(void*) * (kIdxSetPSC - kIdxReset + 1u), PAGE_READWRITE, &old_p)) {
        g_vtbl[kIdxReset]         = reinterpret_cast<void*>(g_oReset);
        g_vtbl[kIdxPresent]       = reinterpret_cast<void*>(g_oPresent);
        g_vtbl[kIdxBeginScene]    = reinterpret_cast<void*>(g_oBeginScene);
        g_vtbl[kIdxEndScene]      = reinterpret_cast<void*>(g_oEndScene);
        g_vtbl[kIdxSetRS]         = reinterpret_cast<void*>(g_oSetRS);
        g_vtbl[kIdxCreateSB]      = reinterpret_cast<void*>(g_oCreateSB);
        g_vtbl[kIdxBeginSB]       = reinterpret_cast<void*>(g_oBeginSB);
        g_vtbl[kIdxEndSB]         = reinterpret_cast<void*>(g_oEndSB);
        g_vtbl[kIdxSetTex]        = reinterpret_cast<void*>(g_oSetTex);
        g_vtbl[kIdxSetSS]         = reinterpret_cast<void*>(g_oSetSS);
        g_vtbl[kIdxSetVDecl]      = reinterpret_cast<void*>(g_oSetVDecl);
        g_vtbl[kIdxSetVS]         = reinterpret_cast<void*>(g_oSetVS);
        g_vtbl[kIdxSetVSC]        = reinterpret_cast<void*>(g_oSetVSC);
        g_vtbl[kIdxSetStream]     = reinterpret_cast<void*>(g_oSetStream);
        g_vtbl[kIdxSetStreamFreq] = reinterpret_cast<void*>(g_oSetFreq);
        g_vtbl[kIdxSetIB]         = reinterpret_cast<void*>(g_oSetIB);
        g_vtbl[kIdxSetPS]         = reinterpret_cast<void*>(g_oSetPS);
        g_vtbl[kIdxSetPSC]        = reinterpret_cast<void*>(g_oSetPSC);
        if (g_dip_patched && g_oDIP) {
            g_vtbl[kIdxDIP] = reinterpret_cast<void*>(g_oDIP);
            g_dip_patched = false;
        }
        VirtualProtect(&g_vtbl[kIdxReset], sizeof(void*) * (kIdxSetPSC - kIdxReset + 1u), old_p, &old_p);
    }
    g_vtbl_patched = false;
}

void on_begin_scene_seh(void* ecx_rdev) noexcept {
    __try {
        if (!ecx_rdev) return;
        auto* dev = *reinterpret_cast<IDirect3DDevice9**>(reinterpret_cast<uint8_t*>(ecx_rdev) + 0x0Cu);
        if (!dev) return;
        if (!g_vtbl_patched) attach_d3d9_vtable(dev);
        if (auto cb = g_extra_cb.load(std::memory_order_acquire)) {
            cb(dev);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void __cdecl detour_draw_instanced(void* rdev, void* arg2_unused, void* geom, void* shader_ov,
                                   const float* inst_data, uint32_t inst_count,
                                   uint32_t vec4_count, uint32_t start_reg) {
    base::ShutdownGate::FlightGuard fg(g_gate_ropt);
    auto orig_fn = reinterpret_cast<DrawInstancedFn>(g_hook_draw_inst.trampoline);
    if (!fg || !g_vtbl_patched || !g_oSetVSC || !rdev || !geom || !inst_data || inst_count < 2u) {
        orig_fn(rdev, arg2_unused, geom, shader_ov, inst_data, inst_count, vec4_count, start_reg);
        return;
    }
    if (shader_ov) reinterpret_cast<RdevSetShaderFn>(0x009CB080u)(rdev, nullptr, shader_ov);
    IDirect3DDevice9* dev = reinterpret_cast<RdevGetDevFn>(0x00A2F400u)(rdev, nullptr);
    const auto* g = reinterpret_cast<const uint8_t*>(geom);
    reinterpret_cast<RdevSetShaderFn>(0x009C8B20u)(rdev, nullptr, *reinterpret_cast<void* const*>(g + 0x18u));

    const uint32_t num_streams = g[0x13u];
    const auto* streams = *reinterpret_cast<const uint8_t* const* const*>(g + 0x20u);
    for (uint32_t i = 0u; i < num_streams; ++i) {
        const uint8_t* st = streams[i];
        dev->SetStreamSource(i, *reinterpret_cast<IDirect3DVertexBuffer9* const*>(st + 0x24u), 0u,
                             *reinterpret_cast<const UINT*>(st + 0x14u));
    }
    const uint8_t* ib_wrap = *reinterpret_cast<const uint8_t* const*>(g + 0x24u);
    if (ib_wrap) dev->SetIndices(*reinterpret_cast<IDirect3DIndexBuffer9* const*>(ib_wrap + 0x18u));

    const D3DPRIMITIVETYPE prim_type = reinterpret_cast<const D3DPRIMITIVETYPE*>(0x00CB8EBCu)[g[0x12u]];
    const INT  base_v = *reinterpret_cast<const INT*>(g + 0x28u);
    const UINT start_i = *reinterpret_cast<const UINT*>(g + 0x2Cu), prim_cnt = *reinterpret_cast<const UINT*>(g + 0x30u);
    const UINT min_v = *reinterpret_cast<const UINT*>(g + 0x34u);
    UINT num_v = *reinterpret_cast<const UINT*>(g + 0x38u);
    if (ib_wrap && num_v == 0u) num_v = *reinterpret_cast<const UINT*>(streams[0] + 0x10u);
    const size_t step_f = static_cast<size_t>(vec4_count) * 4u;
    const SetVSCFn raw_vsc = g_oSetVSC;
    const DIPFn raw_dip = g_dip_patched ? g_oDIP : reinterpret_cast<DIPFn>((*reinterpret_cast<void***>(dev))[kIdxDIP]);
    auto* dip_counter = reinterpret_cast<uint32_t*>(0x00D086ECu);

    auto get_passes = reinterpret_cast<EffGetPassesFn>(0x009C6270u);
    auto set_pass   = reinterpret_cast<EffSetPassFn>(0x009C6290u);
    auto apply_sub  = reinterpret_cast<EffVoidFn>(0x009C9800u);
    auto commit_eff = reinterpret_cast<EffVoidFn>(0x009C91D0u);
    auto apply_pass = [&](int p) noexcept {
        set_pass(rdev, nullptr, p);
        apply_sub(reinterpret_cast<uint8_t*>(rdev) + 0xF8u, nullptr);
        if (void* cb = *reinterpret_cast<void* const*>(reinterpret_cast<uint8_t*>(rdev) + 0xC0u)) {
            reinterpret_cast<EffVoidFn>((*reinterpret_cast<void***>(cb))[12])(cb, nullptr);
        }
        commit_eff(rdev, nullptr);
    };

    const int n_passes = get_passes(rdev, nullptr);
    for (int pass = 0; pass < n_passes; ++pass) {
        apply_pass(pass);
        const float* cur = inst_data;
        if (ib_wrap) {
            for (uint32_t k = 0u; k < inst_count; ++k, cur += step_f) {
                raw_vsc(dev, start_reg, cur, vec4_count);
                raw_dip(dev, prim_type, base_v, min_v, num_v, start_i, prim_cnt);
            }
        } else {
            for (uint32_t k = 0u; k < inst_count; ++k, cur += step_f) {
                raw_vsc(dev, start_reg, cur, vec4_count);
                dev->DrawPrimitive(prim_type, min_v, prim_cnt);
            }
        }
        *dip_counter += inst_count;
        if (g_dip_patched) {
            g_cur_dips += inst_count;
            if (prim_type == D3DPT_TRIANGLELIST) g_cur_tris += prim_cnt * inst_count;
        }
    }
    if (n_passes > 1) apply_pass(0);
    if (g_cache_enabled && start_reg < 256u && vec4_count > 0u && vec4_count <= 256u - start_reg) {
        ShadowCache::mask_clear_range(g_sc.vsc_mask, start_reg, vec4_count);
    }
}

uint8_t __fastcall detour_begin_scene(void* ecx_rdev, void* edx_unused) {
    base::ShutdownGate::FlightGuard fg(g_gate_ropt);
    const uint8_t ok = reinterpret_cast<BeginSceneHookFn>(g_hook_begin.trampoline)(ecx_rdev, edx_unused);
    if (fg && ok != 0) {
        on_begin_scene_seh(ecx_rdev);
    }
    return ok;
}

} // namespace

bool install_d3d9_render_optimizer(const HostConfig& cfg) noexcept {
    g_dll_dir = cfg.dll_dir;
    g_cache_enabled = cfg.enable_d3d9_state_cache;
    g_profiler_enabled = cfg.enable_profiler;
    QueryPerformanceFrequency(&g_qpc_freq);

    if (cfg.strict_conflict_check && is_known_corona_conflict_address(static_cast<uint32_t>(kAddrBeginScene))) {
        write_host_log(cfg.dll_dir, "ERROR: D3D9 Render Optimizer hook 0x009CCF40 flagged by conflict audit");
        return false;
    }
    const bool ok = HookManager::instance().register_and_install(
        &g_hook_begin, &g_gate_ropt, "D3D9RenderOpt::beginScene_009CCF40",
        kAddrBeginScene, reinterpret_cast<uintptr_t>(&detour_begin_scene),
        kPrologue9CCF40, sizeof(kPrologue9CCF40));
    bool ok_inst = false;
    if (ok && cfg.enable_d3d9_state_cache &&
        (!cfg.strict_conflict_check || !is_known_corona_conflict_address(static_cast<uint32_t>(kAddrDrawInstanced)))) {
        ok_inst = HookManager::instance().register_and_install(
            &g_hook_draw_inst, &g_gate_ropt, "D3D9RenderOpt::drawInstanced_009BD7C0",
            kAddrDrawInstanced, reinterpret_cast<uintptr_t>(&detour_draw_instanced),
            kPrologue9BD7C0, sizeof(kPrologue9BD7C0));
    }
    write_host_log(cfg.dll_dir, ok
        ? (ok_inst ? "OK: D3D9 Render Optimizer hooks installed (0x009CCF40 + DrawInstanced 0x009BD7C0)"
                   : "OK: D3D9 Render Optimizer hook installed (0x009CCF40)")
        : "WARN: D3D9 Render Optimizer hook skipped (prologue mismatch)");
    return ok;
}

void shutdown_d3d9_render_optimizer() noexcept {
    g_extra_cb.store(nullptr, std::memory_order_seq_cst);
    g_pre_present_cb.store(nullptr, std::memory_order_seq_cst);
    detach_d3d9_vtable();
}

void register_begin_scene_extra_callback(BeginSceneExtraCb cb) noexcept {
    g_extra_cb.store(cb, std::memory_order_release);
}

void register_pre_present_extra_callback(BeginSceneExtraCb cb) noexcept {
    g_pre_present_cb.store(cb, std::memory_order_release);
}

void invalidate_d3d9_render_state_cache() noexcept {
    g_sc.invalidate_all();
}

D3D9RenderOptStats get_d3d9_render_opt_stats() noexcept {
    D3D9RenderOptStats s{};
    s.total_state_calls = g_st_total.load(std::memory_order_relaxed);
    s.skipped_state_calls = g_st_skip.load(std::memory_order_relaxed);
    s.total_const_calls = g_cf_total.load(std::memory_order_relaxed);
    s.skipped_const_calls = g_cf_skip.load(std::memory_order_relaxed);
    s.last_frame_dips = g_last_dips.load(std::memory_order_relaxed);
    s.last_frame_batchable_dips = g_last_batch_dips.load(std::memory_order_relaxed);
    s.last_frame_tris = g_last_tris.load(std::memory_order_relaxed);
    s.last_render_cpu_ms = g_last_render_ms.load(std::memory_order_relaxed);
    s.last_present_ms = g_last_present_ms.load(std::memory_order_relaxed);
    s.last_frame_ms = g_last_frame_ms.load(std::memory_order_relaxed);
    s.last_render_passes = g_last_passes.load(std::memory_order_relaxed);
    s.live_fps = g_live_fps.load(std::memory_order_relaxed);
    s.attached = g_vtbl_patched;
    s.enabled = g_cache_enabled;
    return s;
}

} // namespace corona::host

#include "host_ra3/hooks/bullfrog_bench.hpp"
#include "host_ra3/hooks/subsystem_hooks.hpp"
#include "core/alloc/tls_slab_allocator.hpp"
#include "core/base/persistent_arena.hpp"
#include "core/telemetry/pipeline_profiler.hpp"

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

// Verified RA3 1.12 native addresses (disassembly-verified on ra3_1.12.game PE 0x4A53BB67)
constexpr uintptr_t kAddrFindThingTemplate = 0x004A6BE0; // __cdecl(uint32_t typeHash, uint32_t instHash, void* out)
constexpr uintptr_t kAddrCreateObject      = 0x004D8420; // __cdecl(CreateParams*)
constexpr uintptr_t kAddrObjectSetPos      = 0x007E3D00; // __thiscall(const float[3])  ret 4
constexpr uintptr_t kAddrObjectSetOri      = 0x007E3170; // __thiscall(float radians)   ret 4
constexpr uintptr_t kAddrObjectFinalize    = 0x007451C0; // __thiscall(void)            ret
constexpr uintptr_t kAddrAIClear1          = 0x006D92D0; // __thiscall(void) on ai      ret
constexpr uintptr_t kAddrAIClear2          = 0x006DDED0; // __thiscall(void) on obj     ret
constexpr uintptr_t kAddrAIMoveTo          = 0x00571D90; // __thiscall(const float[3], int) on ai  ret 8
constexpr uintptr_t kAddrThePlayerList     = 0x00CE8C9C; // global PlayerList*
constexpr uintptr_t kAddrGetNthPlayer      = 0x00838F60; // __thiscall(int idx)         ret 4
constexpr uintptr_t kAddrGetDefaultTeam    = 0x0083B300; // __thiscall(void) on Player* ret

struct CreateParams {
    void* tmpl;
    void* team;
    uint32_t pad[6];
};

using FindThingTemplateFn = void*(__cdecl*)(uint32_t type_hash, uint32_t inst_hash, void* out_zero);
using CreateObjectFn      = void*(__cdecl*)(CreateParams* params);
using ObjectSetPosFn      = void(__fastcall*)(void* obj, void* edx_unused, const float* pos);
using ObjectSetOriFn      = void(__fastcall*)(void* obj, void* edx_unused, float radians);
using ObjectVoidFn        = void(__fastcall*)(void* obj, void* edx_unused);
using AIMoveToFn          = void(__fastcall*)(void* ai, void* edx_unused, const float* pos, int flag);
using GetNthPlayerFn      = void*(__fastcall*)(void* player_list, void* edx_unused, int idx);
using GetDefaultTeamFn    = void*(__fastcall*)(void* player, void* edx_unused);

// Exact EA SAGE 2004 SuperFastHash matching EnhancerCorona FUN_100c88d0 bit-for-bit
uint32_t super_fast_hash(const char* data, uint32_t len) noexcept {
    if (!data || len == 0) return 0;
    uint32_t hash = len;
    const uint32_t rem = len & 3u;
    const uint32_t blocks = len >> 2u;
    const auto* p = reinterpret_cast<const uint8_t*>(data);
    for (uint32_t i = 0; i < blocks; ++i) {
        const uint16_t lo = static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
        const uint16_t hi = static_cast<uint16_t>(p[2] | (static_cast<uint16_t>(p[3]) << 8));
        p += 4;
        hash += lo;
        hash ^= (static_cast<uint32_t>(hi) ^ (hash << 5)) << 11;
        hash += hash >> 11;
    }
    if (rem == 3) {
        const uint16_t lo = static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
        hash += lo;
        const uint32_t c2 = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(p[2])));
        hash ^= ((c2 << 2) ^ hash) << 16;
        hash += hash >> 11;
    } else if (rem == 2) {
        const uint16_t lo = static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
        hash += lo;
        hash ^= hash << 11;
        hash += hash >> 17;
    } else if (rem == 1) {
        hash += static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(p[0])));
        hash ^= hash << 10;
        hash += hash >> 1;
    }
    hash ^= hash << 3;
    hash += hash >> 5;
    hash ^= hash << 2;
    hash += hash >> 15;
    hash ^= hash << 10;
    return hash;
}

uint32_t super_fast_hash_lower(const char* s) noexcept {
    char buf[128]{};
    uint32_t n = 0;
    while (s[n] != '\0' && n + 1 < sizeof(buf)) {
        char c = s[n];
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        buf[n++] = c;
    }
    return super_fast_hash(buf, n);
}

// Fast deterministic xorshift64* PRNG for non-uniform spatial distribution & random sea movement
struct FastRng {
    uint64_t state = 0xC090AA100000ULL;
    uint32_t next_u32() noexcept {
        uint64_t x = state;
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        state = x;
        return static_cast<uint32_t>((x * 0x2545F4914F6CDD1DULL) >> 32);
    }
    float next_f01() noexcept {
        return static_cast<float>(next_u32() >> 8) * (1.0f / 16777216.0f);
    }
    float next_gauss() noexcept {
        // Irwin-Hall sum of 6 uniforms - 3 (mean=0, std~=0.707 -> *1.414 = std 1.0), zero trig!
        float s = 0.0f;
        for (int i = 0; i < 6; ++i) s += next_f01();
        return (s - 3.0f) * 1.41421356f;
    }
};

struct FleetCluster {
    float cx;
    float cy;
    float sigma;
    float cum_weight;
};

// 10 multi-scale non-uniform clusters across the 5000x5000 open sea [200..4800]
// 3 dense mega-armadas (sigma 220-300), 4 medium task forces (450-650), 3 wide patrols (900-1100)
constexpr FleetCluster kClusters[10] = {
    {1100.0f, 1200.0f,  230.0f, 0.16f}, // Dense Armada NW
    {3750.0f, 3650.0f,  250.0f, 0.31f}, // Dense Armada SE
    {2550.0f, 2400.0f,  290.0f, 0.45f}, // Dense Center Cluster
    {1350.0f, 3700.0f,  480.0f, 0.56f}, // Medium Task Force SW
    {3900.0f, 1150.0f,  520.0f, 0.67f}, // Medium Task Force NE
    {2500.0f,  850.0f,  580.0f, 0.76f}, // Medium North Patrol
    { 750.0f, 2500.0f,  620.0f, 0.84f}, // Medium West Patrol
    {4200.0f, 2450.0f,  920.0f, 0.90f}, // Wide East Scatter
    {2500.0f, 4150.0f, 1000.0f, 0.95f}, // Wide South Scatter
    {1900.0f, 1950.0f, 1100.0f, 1.00f}, // Wide Mid-NW Scatter
};

constexpr uint32_t kMilestones[] = {
    500, 1000, 2500, 5000, 10000, 15000, 20000, 30000, 40000, 50000, 65000, 80000, 100000
};

constexpr float kMapMin = 220.0f;
constexpr float kMapMax = 4780.0f;
constexpr float kSeaZ   = 200.0f;
constexpr uint32_t kStartTick = 20;
constexpr uint32_t kMeasureTicks = 30;
constexpr uint64_t kMeasureMaxWallMs = 7000;
constexpr uint64_t kVaOomFloorMb = 180;

struct BenchState {
    bool enabled = false;
    bool initialized_ptrs = false;
    bool cliff_stopped = false;
    bool all_done = false;
    uint32_t target_count = 0;
    uint32_t spawn_per_tick = 250;
    uint32_t move_per_tick = 256;
    std::string log_path;

    void* bullfrog_tmpl = nullptr;
    void* player_team = nullptr;

    std::vector<void*> units;
    uint32_t move_cursor = 0;
    uint64_t total_move_orders = 0;
    uint32_t spawn_failures = 0;
    uint32_t move_exceptions = 0;

    size_t milestone_idx = 0;
    bool measuring = false;
    uint64_t measure_start_tick = 0;
    uint64_t measure_start_frames = 0;
    uint64_t measure_start_qpc = 0;
    uint64_t baseline_commit_mb = 0;
    uint64_t qpc_freq = 1;
    FastRng rng{};
};

BenchState g_bench{};
std::atomic<uint32_t> g_spawned_atomic{0};

uint64_t qpc_now() noexcept {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return static_cast<uint64_t>(li.QuadPart);
}

void append_bench_log(const char* line) noexcept {
    if (g_bench.log_path.empty()) return;
    if (FILE* f = std::fopen(g_bench.log_path.c_str(), "ab")) {
        SYSTEMTIME st{};
        GetLocalTime(&st);
        std::fprintf(f, "[%02u:%02u:%02u.%03u] %s\r\n",
                     st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, line);
        std::fclose(f);
    }
}

void sample_non_uniform_sea_pos(float& out_x, float& out_y) noexcept {
    const float u = g_bench.rng.next_f01();
    if (u < 0.75f) {
        // Pick one of 10 multi-scale Gaussian clusters
        const float w = g_bench.rng.next_f01();
        const FleetCluster* cl = &kClusters[9];
        for (const auto& c : kClusters) {
            if (w <= c.cum_weight) {
                cl = &c;
                break;
            }
        }
        out_x = std::clamp(cl->cx + g_bench.rng.next_gauss() * cl->sigma, kMapMin, kMapMax);
        out_y = std::clamp(cl->cy + g_bench.rng.next_gauss() * cl->sigma, kMapMin, kMapMax);
    } else {
        // 25% full-map uniform ocean coverage
        out_x = kMapMin + g_bench.rng.next_f01() * (kMapMax - kMapMin);
        out_y = kMapMin + g_bench.rng.next_f01() * (kMapMax - kMapMin);
    }
}

// Plain SEH wrappers (no C++ objects with destructors inside __try)
void* seh_spawn_one(void* tmpl, void* team, float x, float y, float z, float angle, bool* faulted, int* stage_out) noexcept {
    __try {
        if (stage_out) *stage_out = 1;
        CreateParams params{};
        params.tmpl = tmpl;
        params.team = team;
        void* obj = reinterpret_cast<CreateObjectFn>(kAddrCreateObject)(&params);
        if (!obj) return nullptr;
        if (stage_out) *stage_out = 2;
        reinterpret_cast<ObjectSetOriFn>(kAddrObjectSetOri)(obj, nullptr, angle);
        if (stage_out) *stage_out = 3;
        const float pos[3] = {x, y, z};
        reinterpret_cast<ObjectSetPosFn>(kAddrObjectSetPos)(obj, nullptr, pos);
        if (stage_out) *stage_out = 4;
        const int16_t vision_i16 = *reinterpret_cast<const int16_t*>(
            reinterpret_cast<const uint8_t*>(tmpl) + 0x304);
        *reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(obj) + 0x430) = static_cast<float>(vision_i16);
        if (stage_out) *stage_out = 5;
        reinterpret_cast<ObjectVoidFn>(kAddrObjectFinalize)(obj, nullptr);
        if (stage_out) *stage_out = 6;
        return obj;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (faulted) *faulted = true;
        return nullptr;
    }
}

bool seh_move_one(void* obj, float tx, float ty, float tz, bool* faulted) noexcept {
    __try {
        const uint8_t flags = *reinterpret_cast<const uint8_t*>(reinterpret_cast<const uint8_t*>(obj) + 0x471);
        if ((flags & 1u) != 0) return false;
        void* ai = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(obj) + 0x374);
        if (!ai) return false;
        const float pos[3] = {tx, ty, tz};
        reinterpret_cast<ObjectVoidFn>(kAddrAIClear1)(ai, nullptr);
        reinterpret_cast<ObjectVoidFn>(kAddrAIClear2)(obj, nullptr);
        // Verified from ra3_1.12.game 0x0058D6E8: lea ecx, [edi+24h]; call 00571D90
        void* ai_cmd_iface = reinterpret_cast<uint8_t*>(ai) + 0x24;
        reinterpret_cast<AIMoveToFn>(kAddrAIMoveTo)(ai_cmd_iface, nullptr, pos, 1);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (faulted) *faulted = true;
        return false;
    }
}

bool seh_resolve_ptrs(void** out_tmpl, void** out_team, int* out_player_count) noexcept {
    __try {
        const uint32_t h_type = super_fast_hash("GameObject", 10);
        const uint32_t h_inst = super_fast_hash_lower("SovietAntiAirShip");
        void* tmpl = reinterpret_cast<FindThingTemplateFn>(kAddrFindThingTemplate)(h_type, h_inst, nullptr);
        *out_tmpl = tmpl;

        void* pl = *reinterpret_cast<void* const*>(kAddrThePlayerList);
        if (!pl) return false;
        const int pcount = *reinterpret_cast<const int*>(reinterpret_cast<const uint8_t*>(pl) + 0x2C);
        *out_player_count = pcount;
        void* best_team = nullptr;
        // Prefer player index 1 (human skirmish player), fallback to any valid non-null team
        for (int idx = 1; idx < pcount && !best_team; ++idx) {
            void* p = reinterpret_cast<GetNthPlayerFn>(kAddrGetNthPlayer)(pl, nullptr, idx);
            if (p) best_team = reinterpret_cast<GetDefaultTeamFn>(kAddrGetDefaultTeam)(p, nullptr);
        }
        if (!best_team && pcount > 0) {
            void* p0 = reinterpret_cast<GetNthPlayerFn>(kAddrGetNthPlayer)(pl, nullptr, 0);
            if (p0) best_team = reinterpret_cast<GetDefaultTeamFn>(kAddrGetDefaultTeam)(p0, nullptr);
        }
        *out_team = best_team;
        return (tmpl != nullptr && best_team != nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void log_milestone_metrics(const char* tag, uint64_t logic_tick, uint64_t engine_frames) noexcept {
    const uint64_t now_qpc = qpc_now();
    const double dt_sec = std::max(0.001, static_cast<double>(now_qpc - g_bench.measure_start_qpc) /
                                          static_cast<double>(g_bench.qpc_freq));
    const uint64_t d_frames = engine_frames - g_bench.measure_start_frames;
    const uint64_t d_ticks  = logic_tick - g_bench.measure_start_tick;
    const double fps      = static_cast<double>(d_frames) / dt_sec;
    const double logic_hz = static_cast<double>(d_ticks) / dt_sec;

    const auto va = base::sample_va_space(250);
    MEMORYSTATUSEX msx{};
    msx.dwLength = sizeof(msx);
    GlobalMemoryStatusEx(&msx);
    const uint64_t free_mb    = va.timed_out ? (msx.ullAvailVirtual / (1024 * 1024)) : (va.total_free_bytes / (1024 * 1024));
    const uint64_t commit_mb  = va.timed_out ? ((msx.ullTotalVirtual - msx.ullAvailVirtual) / (1024 * 1024)) : (va.total_committed_bytes / (1024 * 1024));
    const uint64_t largest_mb = va.largest_free_block / (1024 * 1024);
    const auto astats = alloc::TlsSlabAllocator::instance().snapshot_stats();
    const uint64_t slab_mb = (astats.superblocks_allocated * 64ULL) / 1024ULL;
    const uint32_t units = static_cast<uint32_t>(g_bench.units.size());
    const double kb_per_unit = (units > 0 && commit_mb > g_bench.baseline_commit_mb)
        ? (static_cast<double>(commit_mb - g_bench.baseline_commit_mb) * 1024.0 / static_cast<double>(units))
        : 0.0;

    auto& prof = telemetry::PipelineProfiler::instance();
    const auto s_eng = prof.compute_stats(telemetry::StageId::EngineUpdate);
    const auto s_p1  = prof.compute_stats(telemetry::StageId::GameLogicPhase1);
    const auto s_p2  = prof.compute_stats(telemetry::StageId::GameLogicPhase2);
    const auto s_p3  = prof.compute_stats(telemetry::StageId::GameLogicPhase3);
    const auto s_p4  = prof.compute_stats(telemetry::StageId::GameLogicPhase4);
    const auto s_p5  = prof.compute_stats(telemetry::StageId::GameLogicPhase5);
    const auto s_pm  = prof.compute_stats(telemetry::StageId::PartitionUpdate);
    const auto s_cm  = prof.compute_stats(telemetry::StageId::CollisionUpdate);

    const auto ct = get_last_collision_telemetry();
    char buf[1024]{};
    std::snprintf(buf, sizeof(buf),
        "[%s] units=%u fps=%.1f logic_hz=%.1f dt=%.2fs | "
        "eng_avg=%.2fms p1=%.2f p2=%.2f p3=%.2f p4=%.2f p5=%.2f part=%.2f coll=%.2f "
        "[d=%.2f pk=%.2f bp=%.2f nr=%.2f dp=%.2f n=%u pairs=%u hit=%u] | "
        "VA_free=%lluMB largest=%lluMB commit=%lluMB slab=%lluMB (~%.1fKB/unit) | "
        "moves=%llu fail=%u exc=%u",
        tag, units, fps, logic_hz, dt_sec,
        s_eng.avg_ms, s_p1.avg_ms, s_p2.avg_ms, s_p3.avg_ms, s_p4.avg_ms, s_p5.avg_ms,
        s_pm.avg_ms, s_cm.avg_ms,
        ct.dirty_ms, ct.pack_ms, ct.broadphase_ms, ct.narrow_ms, ct.dispatch_ms,
        ct.entries, ct.pairs_found, ct.pairs_dispatched,
        static_cast<unsigned long long>(free_mb),
        static_cast<unsigned long long>(largest_mb),
        static_cast<unsigned long long>(commit_mb),
        static_cast<unsigned long long>(slab_mb),
        kb_per_unit,
        static_cast<unsigned long long>(g_bench.total_move_orders),
        g_bench.spawn_failures, g_bench.move_exceptions);
    append_bench_log(buf);
    prof.reset();
}

void issue_random_sea_moves() noexcept {
    const uint32_t n = static_cast<uint32_t>(g_bench.units.size());
    if (n == 0) return;
    const uint32_t batch = std::min(n, g_bench.move_per_tick);
    for (uint32_t i = 0; i < batch; ++i) {
        if (g_bench.move_cursor >= n) g_bench.move_cursor = 0;
        void* obj = g_bench.units[g_bench.move_cursor++];
        if (!obj) continue;
        float tx = 0.0f;
        float ty = 0.0f;
        // 40% cross-map roam, 60% mid-range random sea waypoint
        if (g_bench.rng.next_f01() < 0.40f) {
            tx = kMapMin + g_bench.rng.next_f01() * (kMapMax - kMapMin);
            ty = kMapMin + g_bench.rng.next_f01() * (kMapMax - kMapMin);
        } else {
            const float cx = *reinterpret_cast<const float*>(reinterpret_cast<const uint8_t*>(obj) + 0x14);
            const float cy = *reinterpret_cast<const float*>(reinterpret_cast<const uint8_t*>(obj) + 0x24);
            const float ang = g_bench.rng.next_f01() * 6.2831853f;
            const float dist = 350.0f + g_bench.rng.next_f01() * 1400.0f;
            tx = std::clamp(cx + std::cos(ang) * dist, kMapMin, kMapMax);
            ty = std::clamp(cy + std::sin(ang) * dist, kMapMin, kMapMax);
        }
        bool faulted = false;
        if (seh_move_one(obj, tx, ty, kSeaZ, &faulted)) {
            ++g_bench.total_move_orders;
        } else if (faulted) {
            ++g_bench.move_exceptions;
        }
    }
}

uint32_t current_milestone_target() noexcept {
    constexpr size_t kNum = sizeof(kMilestones) / sizeof(kMilestones[0]);
    if (g_bench.milestone_idx >= kNum) return g_bench.target_count;
    return std::min(kMilestones[g_bench.milestone_idx], g_bench.target_count);
}

} // namespace

void init_bullfrog_benchmark(const HostConfig& cfg) noexcept {
    g_bench.enabled = (cfg.benchmark_bullfrog_count > 0);
    g_bench.target_count = cfg.benchmark_bullfrog_count;
    g_bench.spawn_per_tick = cfg.benchmark_spawn_per_tick;
    g_bench.move_per_tick = cfg.benchmark_move_per_tick;
    g_bench.log_path = cfg.dll_dir + "\\CoronaMT_bullfrog100k.log";
    LARGE_INTEGER f{};
    QueryPerformanceFrequency(&f);
    g_bench.qpc_freq = (f.QuadPart > 0) ? static_cast<uint64_t>(f.QuadPart) : 1ULL;

    if (g_bench.enabled) {
        g_bench.units.reserve(std::min<uint32_t>(cfg.benchmark_bullfrog_count, 100000u));
        char buf[256]{};
        std::snprintf(buf, sizeof(buf),
            "=== CoronaMT Non-Uniform Sea Bullfrog Benchmark Armed: target=%u spawn/tick=%u move/tick=%u ===",
            g_bench.target_count, g_bench.spawn_per_tick, g_bench.move_per_tick);
        append_bench_log(buf);
    }
}

void tick_bullfrog_benchmark(uint64_t logic_tick, uint64_t engine_frames) noexcept {
    if (!g_bench.enabled || logic_tick < kStartTick) return;

    if (!g_bench.initialized_ptrs) {
        int pcount = 0;
        const bool ok = seh_resolve_ptrs(&g_bench.bullfrog_tmpl, &g_bench.player_team, &pcount);
        const auto va0 = base::sample_va_space(50);
        g_bench.baseline_commit_mb = va0.total_committed_bytes / (1024 * 1024);
        char buf[256]{};
        std::snprintf(buf, sizeof(buf),
            "INIT tick=%llu ok=%d tmpl=%p team=%p players=%d VA_free=%lluMB commit=%lluMB",
            static_cast<unsigned long long>(logic_tick), ok ? 1 : 0,
            g_bench.bullfrog_tmpl, g_bench.player_team, pcount,
            static_cast<unsigned long long>(va0.total_free_bytes / (1024 * 1024)),
            static_cast<unsigned long long>(g_bench.baseline_commit_mb));
        append_bench_log(buf);
        g_bench.initialized_ptrs = true;
        if (!ok) {
            g_bench.enabled = false;
            return;
        }
        telemetry::PipelineProfiler::instance().set_enabled(true);
        telemetry::PipelineProfiler::instance().reset();
    }

    // Always issue random open-sea movement orders for existing Bullfrogs
    issue_random_sea_moves();

    if (g_bench.all_done || g_bench.cliff_stopped) {
        // Periodic steady-state heartbeat every 30 ticks after completion/cliff
        if ((logic_tick - g_bench.measure_start_tick) >= kMeasureTicks) {
            log_milestone_metrics(g_bench.cliff_stopped ? "CLIFF_STEADY" : "TARGET_STEADY", logic_tick, engine_frames);
            g_bench.measure_start_tick = logic_tick;
            g_bench.measure_start_frames = engine_frames;
            g_bench.measure_start_qpc = qpc_now();
        }
        return;
    }

    const uint32_t cur_target = current_milestone_target();
    if (!g_bench.measuring) {
        // Spawn wave toward cur_target
        const uint32_t cur = static_cast<uint32_t>(g_bench.units.size());
        if (cur < cur_target) {
            // Instant O(1) GlobalMemoryStatusEx VA_32 floor check (never times out like VAD walk!)
            if (cur >= 2000) {
                MEMORYSTATUSEX msx{};
                msx.dwLength = sizeof(msx);
                GlobalMemoryStatusEx(&msx);
                const uint64_t free_mb = msx.ullAvailVirtual / (1024 * 1024);
                const uint64_t used_mb = (msx.ullTotalVirtual - msx.ullAvailVirtual) / (1024 * 1024);
                if (free_mb < kVaOomFloorMb) {
                    g_bench.cliff_stopped = true;
                    g_bench.measure_start_tick = logic_tick;
                    g_bench.measure_start_frames = engine_frames;
                    g_bench.measure_start_qpc = qpc_now();
                    const auto va = base::sample_va_space(250);
                    char buf[256]{};
                    std::snprintf(buf, sizeof(buf),
                        "CLIFF [VA_32_OOM_FLOOR]: halted spawn at units=%u VA_free=%lluMB largest=%lluMB used=%lluMB",
                        cur, static_cast<unsigned long long>(free_mb),
                        static_cast<unsigned long long>(va.largest_free_block / (1024 * 1024)),
                        static_cast<unsigned long long>(used_mb));
                    append_bench_log(buf);
                    return;
                }
            }
            const uint32_t to_spawn = std::min(g_bench.spawn_per_tick, cur_target - cur);
            for (uint32_t i = 0; i < to_spawn; ++i) {
                float x = 0.0f;
                float y = 0.0f;
                sample_non_uniform_sea_pos(x, y);
                const float angle = g_bench.rng.next_f01() * 6.2831853f;
                bool faulted = false;
                int stage = 0;
                void* obj = seh_spawn_one(g_bench.bullfrog_tmpl, g_bench.player_team, x, y, kSeaZ, angle, &faulted, &stage);
                if (g_bench.units.empty() && i == 0) {
                    char dbg[320]{};
                    std::snprintf(dbg, sizeof(dbg), "FIRST_SPAWN obj=%p stage=%d faulted=%d pos=(%.1f,%.1f,%.1f)",
                                  obj, stage, faulted ? 1 : 0, x, y, kSeaZ);
                    append_bench_log(dbg);
                    if (obj) {
                        const auto* icoll = reinterpret_cast<const uint8_t*>(obj) + 0x74;
                        const auto* mb = *reinterpret_cast<void* const* const*>(icoll + 0x2A0);
                        const auto* me = *reinterpret_cast<void* const* const*>(icoll + 0x2A4);
                        const ptrdiff_t mc = (mb && me >= mb) ? (me - mb) : 0;
                        char mdbg[512]{};
                        int pos_c = std::snprintf(mdbg, sizeof(mdbg), "COLLIDE_MODS count=%d:", static_cast<int>(mc));
                        for (ptrdiff_t k = 0; k < mc && k < 8 && pos_c > 0 && static_cast<size_t>(pos_c) < sizeof(mdbg); ++k) {
                            void* mod = mb[k];
                            void** vt = mod ? *reinterpret_cast<void***>(mod) : nullptr;
                            const int n_add = std::snprintf(mdbg + pos_c, sizeof(mdbg) - static_cast<size_t>(pos_c),
                                                            " [%d]vt=%p fn0=%p", static_cast<int>(k), vt, vt ? vt[0] : nullptr);
                            if (n_add <= 0) break;
                            pos_c += n_add;
                        }
                        append_bench_log(mdbg);
                    }
                }
                if (obj) {
                    g_bench.units.push_back(obj);
                    // Immediately issue an initial random sea move order so every unit moves right away!
                    float tx = kMapMin + g_bench.rng.next_f01() * (kMapMax - kMapMin);
                    float ty = kMapMin + g_bench.rng.next_f01() * (kMapMax - kMapMin);
                    bool mf = false;
                    if (seh_move_one(obj, tx, ty, kSeaZ, &mf)) {
                        ++g_bench.total_move_orders;
                    } else if (mf) {
                        ++g_bench.move_exceptions;
                    }
                } else {
                    ++g_bench.spawn_failures;
                    if (faulted || g_bench.spawn_failures >= 16) {
                        g_bench.cliff_stopped = true;
                        g_bench.measure_start_tick = logic_tick;
                        g_bench.measure_start_frames = engine_frames;
                        g_bench.measure_start_qpc = qpc_now();
                        char buf[256]{};
                        std::snprintf(buf, sizeof(buf),
                            "CLIFF [SPAWN_NULL_OR_FAULT]: halted at units=%u failures=%u faulted=%d",
                            static_cast<uint32_t>(g_bench.units.size()), g_bench.spawn_failures, faulted ? 1 : 0);
                        append_bench_log(buf);
                        break;
                    }
                }
            }
            g_spawned_atomic.store(static_cast<uint32_t>(g_bench.units.size()), std::memory_order_relaxed);
            if (!g_bench.cliff_stopped && g_bench.units.size() < cur_target &&
                (g_bench.units.size() / 2500u) > (cur / 2500u)) {
                MEMORYSTATUSEX msx{};
                msx.dwLength = sizeof(msx);
                GlobalMemoryStatusEx(&msx);
                char pbuf[200]{};
                std::snprintf(pbuf, sizeof(pbuf), "SPAWN_PROGRESS units=%u/%u VA_free=%lluMB",
                              static_cast<uint32_t>(g_bench.units.size()), cur_target,
                              static_cast<unsigned long long>(msx.ullAvailVirtual / (1024 * 1024)));
                append_bench_log(pbuf);
            }
        }
        if (!g_bench.cliff_stopped && g_bench.units.size() >= cur_target) {
            g_bench.measuring = true;
            g_bench.measure_start_tick = logic_tick;
            g_bench.measure_start_frames = engine_frames;
            g_bench.measure_start_qpc = qpc_now();
            telemetry::PipelineProfiler::instance().reset();
        }
    } else {
        const uint64_t elapsed_ticks = logic_tick - g_bench.measure_start_tick;
        const uint64_t elapsed_ms = ((qpc_now() - g_bench.measure_start_qpc) * 1000ULL) / g_bench.qpc_freq;
        if (elapsed_ticks >= kMeasureTicks || (elapsed_ticks >= 3 && elapsed_ms >= kMeasureMaxWallMs)) {
            log_milestone_metrics("MILESTONE", logic_tick, engine_frames);
            g_bench.measuring = false;
            constexpr size_t kNum = sizeof(kMilestones) / sizeof(kMilestones[0]);
            if (g_bench.units.size() >= g_bench.target_count || g_bench.milestone_idx + 1 >= kNum) {
                g_bench.all_done = true;
                g_bench.measure_start_tick = logic_tick;
                g_bench.measure_start_frames = engine_frames;
                g_bench.measure_start_qpc = qpc_now();
                append_bench_log("=== TARGET REACHED: ALL MILESTONES COMPLETED ===");
            } else {
                ++g_bench.milestone_idx;
            }
        }
    }
}

uint32_t get_bullfrog_spawned_count() noexcept {
    return g_spawned_atomic.load(std::memory_order_relaxed);
}

} // namespace corona::host

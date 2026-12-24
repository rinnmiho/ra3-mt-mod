#include "core/alloc/tls_slab_allocator.hpp"
#include "core/render_frame/point_light_grid.hpp"
#include "core/job/job_system.hpp"
#include "core/pathfind/parallel_astar.hpp"
#include "core/shroud/incremental_shroud.hpp"
#include "core/spatial/aabb_broadphase.hpp"
#include "core/spatial/spatial_collision.hpp"
#include "core/swarm/swarm_engine.hpp"
#include "core/vfx_skin/simd_vfx_skin.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <random>
#include <thread>
#include <vector>
#include <windows.h>

namespace {

double now_ms() noexcept {
    static double scale = []() {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return 1000.0 / static_cast<double>(f.QuadPart);
    }();
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return static_cast<double>(t.QuadPart) * scale;
}

void bench_allocator_vs_global_cs() {
    constexpr int kThreads = 8;
    constexpr int kIters = 100000;

    // 1. Baseline: simulated RA3 global CRITICAL_SECTION + malloc/free
    CRITICAL_SECTION cs;
    InitializeCriticalSection(&cs);
    double t0 = now_ms();
    {
        std::vector<std::thread> ths;
        for (int t = 0; t < kThreads; ++t) {
            ths.emplace_back([&]() {
                for (int i = 0; i < kIters; ++i) {
                    EnterCriticalSection(&cs);
                    void* p = std::malloc(64);
                    LeaveCriticalSection(&cs);
                    EnterCriticalSection(&cs);
                    std::free(p);
                    LeaveCriticalSection(&cs);
                }
            });
        }
        for (auto& th : ths) th.join();
    }
    double cs_ms = now_ms() - t0;
    DeleteCriticalSection(&cs);

    // 2. CoronaMT Lock-Free TLS Slab Allocator
    auto& tls = corona::alloc::TlsSlabAllocator::instance();
    tls.init(2048);
    double t1 = now_ms();
    {
        std::vector<std::thread> ths;
        for (int t = 0; t < kThreads; ++t) {
            ths.emplace_back([&]() {
                for (int i = 0; i < kIters; ++i) {
                    void* p = tls.alloc(64);
                    tls.try_free(p);
                }
            });
        }
        for (auto& th : ths) th.join();
    }
    double tls_ms = now_ms() - t1;
    std::printf("[Bench 1] 8-Thread Alloc/Free (800k ops): GlobalCS=%.2f ms vs TlsSlab=%.2f ms (%.1fx speedup)\n",
                cs_ms, tls_ms, cs_ms / (tls_ms > 0.001 ? tls_ms : 0.001));
}

void bench_spatial_collision(corona::job::JobSystem& jobs) {
    auto snap = std::make_unique<corona::spatial::ObjectSnapshotSoA>();
    snap->count = 3000; // S2 8-player extreme battle
    std::mt19937 rng(7);
    std::uniform_real_distribution<float> pos(200.0f, 3800.0f);
    for (uint32_t i = 0; i < snap->count; ++i) {
        snap->object_id[i] = i + 1;
        snap->pos_x[i] = pos(rng);
        snap->pos_y[i] = pos(rng);
        snap->radius[i] = 18.0f;
        snap->team[i] = static_cast<uint8_t>(i % 8);
        snap->kind_mask[i] = 1;
    }

    std::vector<corona::spatial::CollisionPair> ref_pairs, par_pairs;
    double t0 = now_ms();
    corona::spatial::SpatialCollisionEngine::detect_collisions_reference(*snap, ref_pairs);
    double ref_ms = now_ms() - t0;

    corona::spatial::SpatialCollisionEngine eng;
    eng.init(4096.0f);
    // Warmup
    eng.rebuild_grid(*snap);
    eng.detect_collisions_parallel(*snap, jobs, par_pairs);

    double t1 = now_ms();
    constexpr int kReps = 20;
    for (int r = 0; r < kReps; ++r) {
        eng.rebuild_grid(*snap);
        eng.detect_collisions_parallel(*snap, jobs, par_pairs);
    }
    double par_ms = (now_ms() - t1) / kReps;
    std::printf("[Bench 2] Collision 3000 units (%zu pairs): O(N^2) Ref=%.2f ms vs Grid+AVX2+CCD0=%.3f ms (%.1fx speedup)\n",
                par_pairs.size(), ref_ms, par_ms, ref_ms / (par_ms > 0.001 ? par_ms : 0.001));
}

void bench_astar_batch(corona::job::JobSystem& jobs) {
    corona::pathfind::NavGrid grid;
    grid.init(256, 256);
    for (uint32_t y = 20; y < 236; ++y) {
        if (y != 128 && y != 64 && y != 192) grid.pass_mask[y * 256 + 128] = corona::pathfind::PassAir;
    }
    corona::pathfind::ParallelPathfinder pf;
    pf.init(256 * 256, 16);

    std::vector<corona::pathfind::PathRequest> reqs;
    for (uint32_t i = 0; i < 128; ++i) {
        reqs.push_back({i + 1, static_cast<uint16_t>(10 + (i % 16)),
                        static_cast<uint16_t>(16 + (i * 7) % 220),
                        static_cast<uint16_t>(240 - (i % 16)),
                        static_cast<uint16_t>(240 - (i * 5) % 220),
                        corona::pathfind::PassGround});
    }
    std::vector<corona::pathfind::PathResult> res(reqs.size());

    corona::job::JobSystem single;
    single.init(0, 0, 512 * 1024);

    double t0 = now_ms();
    pf.solve_batch(grid, reqs.data(), static_cast<uint32_t>(reqs.size()), 0, single, res.data());
    double s_ms = now_ms() - t0;

    double t1 = now_ms();
    pf.solve_batch(grid, reqs.data(), static_cast<uint32_t>(reqs.size()), 0, jobs, res.data());
    double p_ms = now_ms() - t1;
    std::printf("[Bench 3] Batch A* 128 long cross-map paths (256x256): 1T=%.2f ms vs CCD0-8T=%.2f ms (%.2fx speedup)\n",
                s_ms, p_ms, s_ms / (p_ms > 0.001 ? p_ms : 0.001));
}

void bench_vfx_and_skinning(corona::job::JobSystem& jobs) {
    auto pool = std::make_unique<corona::vfx_skin::ParticlePoolSoA>();
    pool->count = 32768;
    for (uint32_t i = 0; i < pool->count; ++i) {
        pool->pos_x[i] = static_cast<float>(i % 500);
        pool->pos_y[i] = static_cast<float>((i * 3) % 500);
        pool->pos_z[i] = 10.0f;
        pool->vel_x[i] = 2.0f;
        pool->vel_y[i] = -1.0f;
        pool->vel_z[i] = 5.0f;
        pool->lifetime[i] = 10.0f;
        pool->gravity[i] = -9.8f;
        pool->drag[i] = 0.1f;
    }
    corona::vfx_skin::FrustumAABB fr{-1000, 1000, -1000, 1000, -1000, 1000};

    constexpr int kReps = 50;
    double t0 = now_ms();
    for (int r = 0; r < kReps; ++r) {
        corona::vfx_skin::step_particles_reference(*pool, 1.0f / 30.0f, fr, 65536);
    }
    double ref_ms = (now_ms() - t0) / kReps;

    double t1 = now_ms();
    for (int r = 0; r < kReps; ++r) {
        corona::vfx_skin::step_particles_parallel(*pool, 1.0f / 30.0f, fr, 65536, jobs);
    }
    double par_ms = (now_ms() - t1) / kReps;
    std::printf("[Bench 4] 32,768 Particles step+cull: Scalar-1T=%.3f ms vs AVX2+MT=%.3f ms (%.1fx speedup)\n",
                ref_ms, par_ms, ref_ms / (par_ms > 0.001 ? par_ms : 0.001));

    constexpr uint32_t kBones = 16384;
    std::vector<corona::vfx_skin::Mat3x4> p(kBones), l(kBones), o(kBones);
    double t2 = now_ms();
    for (int r = 0; r < kReps; ++r) {
        corona::vfx_skin::compose_bone_matrices_reference(p.data(), l.data(), o.data(), kBones);
    }
    double bref_ms = (now_ms() - t2) / kReps;

    double t3 = now_ms();
    for (int r = 0; r < kReps; ++r) {
        corona::vfx_skin::compose_bone_matrices_parallel(p.data(), l.data(), o.data(), kBones, jobs);
    }
    double bpar_ms = (now_ms() - t3) / kReps;
    std::printf("[Bench 5] 16,384 W3D Bone Matrices: Scalar-1T=%.3f ms vs SSE2+MT=%.3f ms (%.1fx speedup)\n",
                bref_ms, bpar_ms, bref_ms / (bpar_ms > 0.001 ? bpar_ms : 0.001));
}

void bench_bullfrog_100k_nonuniform_sea(corona::job::JobSystem& jobs) {
    constexpr uint32_t kN = 100000;
    constexpr float kMapMin = 220.0f, kMapMax = 4780.0f, kHalf = 18.0f, kSpeed = 6.5f;

    struct Cluster { float cx, cy, sigma, cw; };
    constexpr Cluster kClusters[10] = {
        {1100.f, 1200.f,  230.f, 0.16f}, {3750.f, 3650.f,  250.f, 0.31f},
        {2550.f, 2400.f,  290.f, 0.45f}, {1350.f, 3700.f,  480.f, 0.56f},
        {3900.f, 1150.f,  520.f, 0.67f}, {2500.f,  850.f,  580.f, 0.76f},
        { 750.f, 2500.f,  620.f, 0.84f}, {4200.f, 2450.f,  920.f, 0.90f},
        {2500.f, 4150.f, 1000.f, 0.95f}, {1900.f, 1950.f, 1100.f, 1.00f},
    };

    std::vector<float> px(kN), py(kN), tx(kN), ty(kN);
    std::mt19937 rng(2026);
    std::uniform_real_distribution<float> u01(0.0f, 1.0f);
    std::normal_distribution<float> g01(0.0f, 1.0f);

    for (uint32_t i = 0; i < kN; ++i) {
        if (u01(rng) < 0.75f) {
            const float w = u01(rng);
            const Cluster* cl = &kClusters[9];
            for (const auto& c : kClusters) { if (w <= c.cw) { cl = &c; break; } }
            px[i] = std::clamp(cl->cx + g01(rng) * cl->sigma, kMapMin, kMapMax);
            py[i] = std::clamp(cl->cy + g01(rng) * cl->sigma, kMapMin, kMapMax);
        } else {
            px[i] = kMapMin + u01(rng) * (kMapMax - kMapMin);
            py[i] = kMapMin + u01(rng) * (kMapMax - kMapMin);
        }
        tx[i] = kMapMin + u01(rng) * (kMapMax - kMapMin);
        ty[i] = kMapMin + u01(rng) * (kMapMax - kMapMin);
    }

    corona::spatial::ParallelAabbBroadphase bp;
    std::vector<corona::spatial::AabbPair> pairs;
    struct MoveCtx { float *px, *py, *tx, *ty; uint32_t tick; };

    auto move_fn = [](uint32_t /*wi*/, uint32_t begin, uint32_t end,
                      corona::base::PersistentArena& /*scratch*/, void* uctx) noexcept {
        auto* c = static_cast<MoveCtx*>(uctx);
        for (uint32_t i = begin; i < end; ++i) {
            const float dx = c->tx[i] - c->px[i];
            const float dy = c->ty[i] - c->py[i];
            const float d2 = dx * dx + dy * dy;
            if (d2 < 64.0f) {
                uint32_t h = (i * 747796405u + c->tick * 2891336453u) ^ 0x9E3779B9u;
                h ^= h >> 16; h *= 0x85EBCA6Bu;
                c->tx[i] = kMapMin + static_cast<float>(h & 0xFFFFu) * ((kMapMax - kMapMin) / 65535.0f);
                c->ty[i] = kMapMin + static_cast<float>((h >> 16) & 0xFFFFu) * ((kMapMax - kMapMin) / 65535.0f);
            } else {
                const float inv_d = kSpeed / std::sqrt(d2);
                c->px[i] = std::clamp(c->px[i] + dx * inv_d, kMapMin, kMapMax);
                c->py[i] = std::clamp(c->py[i] + dy * inv_d, kMapMin, kMapMax);
            }
        }
    };

    constexpr int kTicks = 10;
    double move_ms = 0.0, coll_ms = 0.0;
    for (int t = 0; t < kTicks; ++t) {
        MoveCtx mctx{px.data(), py.data(), tx.data(), ty.data(), static_cast<uint32_t>(t + 1)};
        const double t0 = now_ms();
        jobs.parallel_for(kN, 2048u, move_fn, &mctx);
        const double t1 = now_ms();

        bp.begin_frame(kN);
        for (uint32_t i = 0; i < kN; ++i) {
            bp.push_entry(px[i] - kHalf, px[i] + kHalf, py[i] - kHalf, py[i] + kHalf,
                          190.0f, 225.0f, i + 1u, 1u, 0u, nullptr);
        }
        bp.detect_pairs(&jobs, pairs, 3u, false);
        const double t2 = now_ms();
        move_ms += (t1 - t0);
        coll_ms += (t2 - t1);
    }
    move_ms /= kTicks;
    coll_ms /= kTicks;
    const double total_ms = move_ms + coll_ms;
    const double ram_mb = (static_cast<double>(kN) * (16.0 + 40.0)) / (1024.0 * 1024.0);
    std::printf("[Bench 6] Route-C SoA 100,000 Non-Uniform Sea Bullfrogs: move=%.2f ms + AVX2-coll=%.2f ms = %.2f ms/tick (%.1f Hz, pairs=%zu, ~%.1f MB SoA)\n",
                move_ms, coll_ms, total_ms, 1000.0 / (total_ms > 0.01 ? total_ms : 0.01), pairs.size(), ram_mb);
}

void bench_stage_b_hollow_swarm_100k(corona::job::JobSystem& jobs) {
    corona::swarm::SwarmEngine sw;
    corona::swarm::SwarmConfig cfg{};
    cfg.unit_count = 100000;
    cfg.max_proxies = 512;
    sw.init_non_uniform_ocean(cfg);

    const auto fr = corona::swarm::SwarmEngine::make_default_rts_frustum(2500.0f, 2500.0f, 200.0f, 450.0f, 300.0f);
    // Warmup
    sw.tick(1.0f / 30.0f, fr, &jobs);

    constexpr int kTicks = 20;
    double mv = 0.0, sep = 0.0, cull = 0.0, tot = 0.0;
    uint32_t vis = 0, act = 0, shots = 0;
    for (int t = 0; t < kTicks; ++t) {
        const auto st = sw.tick(1.0f / 30.0f, fr, &jobs);
        mv += st.move_ms;
        sep += st.sep_combat_ms;
        cull += st.cull_ms;
        tot += st.total_ms;
        vis = st.visible_units;
        act = st.active_proxies;
        shots += st.shots_fired;
    }
    mv /= kTicks; sep /= kTicks; cull /= kTicks; tot /= kTicks;
    const double mb = static_cast<double>(sw.approx_memory_bytes()) / (1024.0 * 1024.0);
    std::printf("[Bench 7] Stage-B Full-Warfare 100,000 Sea Swarm: move=%.2f ms + AVX2-sep+combat=%.2f ms + AVX2-cull=%.2f ms = %.2f ms/tick (%.1f Hz, vis=%u, proxies=%u, shots=%u, %.2f MB SoA)\n",
                mv, sep, cull, tot, 1000.0 / (tot > 0.01 ? tot : 0.01), vis, act, shots, mb);

    // [Bench 8] 500,000 Full-Tech Dragon Ships stress test!
    corona::swarm::SwarmEngine sw500;
    corona::swarm::SwarmConfig cfg500{};
    cfg500.unit_count = 500000;
    cfg500.max_proxies = 512;
    cfg500.max_hp = 3500.0f;
    cfg500.full_tech = true;
    cfg500.weapon_range = 320.0f;
    cfg500.weapon_cooldown = 0.85f;
    cfg500.weapon_damage = 560.0f;
    cfg500.shield_regen_per_sec = 140.0f;
    sw500.init_non_uniform_ocean(cfg500);
    sw500.tick(1.0f / 30.0f, fr, &jobs);
    constexpr int kTicks500 = 8;
    double mv5 = 0.0, sep5 = 0.0, cull5 = 0.0, tot5 = 0.0;
    uint32_t vis5 = 0, act5 = 0, shots5 = 0;
    for (int t = 0; t < kTicks500; ++t) {
        const auto st = sw500.tick(1.0f / 30.0f, fr, &jobs);
        mv5 += st.move_ms; sep5 += st.sep_combat_ms; cull5 += st.cull_ms; tot5 += st.total_ms;
        vis5 = st.visible_units; act5 = st.active_proxies; shots5 += st.shots_fired;
    }
    mv5 /= kTicks500; sep5 /= kTicks500; cull5 /= kTicks500; tot5 /= kTicks500;
    const double mb5 = static_cast<double>(sw500.approx_memory_bytes()) / (1024.0 * 1024.0);
    std::printf("[Bench 8] Stage-B Full-Tech 500,000 Dragon Ships: move=%.2f ms + AVX2-sep+combat=%.2f ms + AVX2-cull=%.2f ms = %.2f ms/tick (%.1f Hz, vis=%u, proxies=%u, shots=%u, %.2f MB SoA)\n",
                mv5, sep5, cull5, tot5, 1000.0 / (tot5 > 0.01 ? tot5 : 0.01), vis5, act5, shots5, mb5);
}

void bench_point_light_grid() {
    using corona::render::PointLight32;
    using corona::render::PointLightGrid;
    constexpr size_t kLights = 1200u;
    constexpr size_t kQueries = 4000u;
    std::mt19937 rng(9911u);
    std::uniform_real_distribution<float> u_pos(100.0f, 1500.0f);
    std::uniform_real_distribution<float> u_z(0.0f, 80.0f);
    std::uniform_real_distribution<float> u_rad(40.0f, 95.0f);

    std::vector<PointLight32> lights(kLights);
    for (auto& l : lights) {
        l.r = 1.0f; l.g = 0.8f; l.b = 0.4f;
        l.x = u_pos(rng); l.y = u_pos(rng); l.z = u_z(rng);
        l.outer_r = u_rad(rng); l.inner_r = l.outer_r * 0.25f;
    }
    std::vector<float> qx(kQueries), qy(kQueries), qz(kQueries);
    for (size_t i = 0; i < kQueries; ++i) { qx[i] = u_pos(rng); qy[i] = u_pos(rng); qz[i] = u_z(rng); }

    // Brute-force reference (mirrors RA3 FUN_009b1eb0)
    const double t0 = now_ms();
    uint64_t ref_sink = 0;
    for (size_t q = 0; q < kQueries; ++q) {
        uint32_t cnt = 0;
        float scores[4]{};
        bool ready = false;
        for (size_t i = 0; i < kLights; ++i) {
            const float dx = qx[q] - lights[i].x, dy = qy[q] - lights[i].y, dz = qz[q] - lights[i].z;
            const float rs = 30.0f + lights[i].outer_r;
            if (dx * dx + dy * dy + dz * dz <= rs * rs) {
                if (cnt < 4u) { scores[cnt++] = static_cast<float>(i); }
                else {
                    if (!ready) {
                        for (uint32_t j = 0; j < 4u; ++j)
                            scores[j] = PointLightGrid::compute_score(lights[static_cast<size_t>(scores[j])], qx[q], qy[q], qz[q]);
                        ready = true;
                    }
                    uint32_t ms = 0;
                    for (uint32_t j = 1; j < 4u; ++j) if (scores[j] < scores[ms]) ms = j;
                    const float sc = PointLightGrid::compute_score(lights[i], qx[q], qy[q], qz[q]);
                    if (sc > scores[ms]) scores[ms] = sc;
                }
            }
        }
        ref_sink += cnt;
    }
    const double ref_ms = now_ms() - t0;

    PointLightGrid grid;
    grid.ensure_query_soa(lights.data(), lights.size());
    const double t1 = now_ms();
    uint64_t opt_sink = 0;
    const PointLight32* out[8]{};
    for (size_t q = 0; q < kQueries; ++q) {
        const float sph[4] = {qx[q], qy[q], qz[q], 30.0f};
        opt_sink += grid.query_sphere(sph, lights.data(), lights.size(), 4u, out);
    }
    const double opt_ms = now_ms() - t1;
    std::printf("[Bench 9] T_RENDER PointLightGrid (%zu lights x %zu queries, sink=%llu/%llu): BruteForce=%.2f ms vs AVX2-Grid=%.2f ms (%.1fx speedup)\n",
                kLights, kQueries, static_cast<unsigned long long>(ref_sink), static_cast<unsigned long long>(opt_sink),
                ref_ms, opt_ms, ref_ms / (opt_ms > 0.001 ? opt_ms : 0.001));
}

} // namespace

int main() {
    std::printf("=== CoronaMT Scaling Benchmarks (%zu-bit, Ryzen 9 9955HX3D CCD0) ===\n", sizeof(void*) * 8);
    const auto topo = corona::job::detect_ccd_topology();
    corona::job::JobSystem jobs;
    jobs.init(7, topo.ccd0_mask, 512 * 1024);

    bench_allocator_vs_global_cs();
    bench_spatial_collision(jobs);
    bench_astar_batch(jobs);
    bench_vfx_and_skinning(jobs);
    bench_bullfrog_100k_nonuniform_sea(jobs);
    bench_stage_b_hollow_swarm_100k(jobs);
    bench_point_light_grid();

    jobs.shutdown();
    return 0;
}

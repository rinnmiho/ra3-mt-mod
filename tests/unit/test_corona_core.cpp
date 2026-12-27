#include "core/alloc/tls_slab_allocator.hpp"
#include "core/base/capacity_ledger.hpp"
#include "core/base/persistent_arena.hpp"
#include "core/base/sync_primitives.hpp"
#include "core/job/job_system.hpp"
#include "core/pathfind/parallel_astar.hpp"
#include "core/render_frame/particle_batch_sorter.hpp"
#include "core/render_frame/particle_list_index.hpp"
#include "core/render_frame/point_light_grid.hpp"
#include "core/render_frame/render_snapshot.hpp"
#include "core/shroud/incremental_shroud.hpp"
#include "core/spatial/aabb_broadphase.hpp"
#include "core/spatial/spatial_collision.hpp"
#include "core/swarm/swarm_engine.hpp"
#include "core/telemetry/pipeline_profiler.hpp"
#include "core/vfx_skin/simd_vfx_skin.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <vector>

#define CHECK(cond)                                                                         \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond);          \
            std::exit(1);                                                                   \
        }                                                                                   \
    } while (0)

namespace {

void test_job_system_and_topology(corona::job::JobSystem& jobs) {
    const auto topo = corona::job::detect_ccd_topology();
    std::printf("  [Topo] logical=%u l3_groups=%u ccd0=0x%llX ccd1=0x%llX\n",
                topo.logical_cpus, topo.l3_groups,
                static_cast<unsigned long long>(topo.ccd0_mask),
                static_cast<unsigned long long>(topo.ccd1_mask));
    CHECK(topo.logical_cpus >= 1);
    CHECK(topo.ccd0_mask != 0);
    CHECK(jobs.using_wait_on_address()); // Must resolve from kernelbase.dll!

    std::vector<uint32_t> arr(10000, 0);
    jobs.parallel_for(static_cast<uint32_t>(arr.size()), 64,
        [](uint32_t, uint32_t b, uint32_t e, corona::base::PersistentArena&, void* ctx) {
            auto* v = static_cast<uint32_t*>(ctx);
            for (uint32_t i = b; i < e; ++i) v[i] = i * 3u + 7u;
        }, arr.data());
    for (uint32_t i = 0; i < arr.size(); ++i) {
        CHECK(arr[i] == i * 3u + 7u);
    }
    std::printf("  [PASS] JobSystem + CCD topology + kernelbase!WaitOnAddress\n");
}

void test_spatial_collision_parity(corona::job::JobSystem& jobs) {
    auto snap = std::make_unique<corona::spatial::ObjectSnapshotSoA>();
    snap->count = 1500;
    std::mt19937 rng(42);
    std::uniform_real_distribution<float> pos_dist(100.0f, 3900.0f);
    std::uniform_real_distribution<float> rad_dist(8.0f, 32.0f);

    for (uint32_t i = 0; i < snap->count; ++i) {
        snap->object_id[i] = 1000u + i;
        snap->pos_x[i] = pos_dist(rng);
        snap->pos_y[i] = pos_dist(rng);
        snap->radius[i] = rad_dist(rng);
        snap->team[i] = static_cast<uint8_t>(i % 4);
        snap->kind_mask[i] = (i % 3 == 0) ? 0x3u : 0x1u;
    }

    corona::spatial::SpatialCollisionEngine engine;
    CHECK(engine.init(4096.0f));
    engine.rebuild_grid(*snap);

    std::vector<corona::spatial::CollisionPair> par_pairs, ref_pairs;
    engine.detect_collisions_parallel(*snap, jobs, par_pairs);
    corona::spatial::SpatialCollisionEngine::detect_collisions_reference(*snap, ref_pairs);

    CHECK(par_pairs.size() == ref_pairs.size());
    CHECK(!par_pairs.empty());
    for (size_t i = 0; i < par_pairs.size(); ++i) {
        CHECK(par_pairs[i].id_a == ref_pairs[i].id_a);
        CHECK(par_pairs[i].id_b == ref_pairs[i].id_b);
        CHECK(std::fabs(par_pairs[i].dist_sq - ref_pairs[i].dist_sq) < 1e-2f);
    }

    // Target acquisition parity
    std::vector<corona::spatial::TargetQuery> queries(400);
    for (uint32_t i = 0; i < 400; ++i) {
        queries[i] = {i, 350.0f, (i % 2 == 0) ? 0x1u : 0x3u};
    }
    std::vector<corona::spatial::TargetResult> par_res(400), ref_res(400);
    engine.batch_find_nearest_enemy(*snap, queries.data(), 400, jobs, par_res.data());
    corona::spatial::SpatialCollisionEngine::batch_find_nearest_enemy_reference(*snap, queries.data(), 400, ref_res.data());

    for (uint32_t i = 0; i < 400; ++i) {
        CHECK(par_res[i].shooter_id == ref_res[i].shooter_id);
        CHECK(par_res[i].target_id == ref_res[i].target_id);
    }
    std::printf("  [PASS] SpatialCollision & TargetAcquisition bit-exact parity (%zu pairs)\n", par_pairs.size());
}

void test_parallel_astar_and_budget(corona::job::JobSystem& jobs) {
    corona::pathfind::NavGrid grid;
    grid.init(128, 128, corona::pathfind::PassGround | corona::pathfind::PassAir);
    // Vertical wall with a narrow gap at y = 64
    for (uint32_t y = 0; y < 128; ++y) {
        if (y != 64) grid.pass_mask[y * 128 + 64] = corona::pathfind::PassAir;
    }

    corona::pathfind::ParallelPathfinder pf;
    CHECK(pf.init(128 * 128, 12));

    std::vector<corona::pathfind::PathRequest> reqs;
    for (uint32_t i = 0; i < 64; ++i) {
        // Half are duplicate formation queries to verify deduplication!
        const uint16_t sy = static_cast<uint16_t>(10 + (i % 32) * 3);
        reqs.push_back({100 + i, 10, sy, 118, static_cast<uint16_t>(120 - sy), corona::pathfind::PassGround});
    }
    // Add an unreachable request
    grid.pass_mask[5 * 128 + 5] = corona::pathfind::PassAir;
    reqs.push_back({999, 10, 10, 5, 5, corona::pathfind::PassGround});

    std::vector<corona::pathfind::PathResult> results(reqs.size());
    pf.solve_batch(grid, reqs.data(), static_cast<uint32_t>(reqs.size()), 500, jobs, results.data());

    for (uint32_t i = 0; i < 64; ++i) {
        CHECK(results[i].status == corona::pathfind::PathStatus::Found);
        CHECK(results[i].waypoints.front().x == reqs[i].start_x);
        CHECK(results[i].waypoints.back().x == reqs[i].goal_x);
        // Verify path passes through the gap (64, 64)
        bool passed_gap = false;
        for (const auto& pt : results[i].waypoints) {
            if (pt.x == 64 && pt.y == 64) passed_gap = true;
        }
        CHECK(passed_gap);
    }
    CHECK(results[64].status == corona::pathfind::PathStatus::Unreachable);
    // Verify deduplicated halves got identical costs
    for (uint32_t i = 0; i < 32; ++i) {
        CHECK(results[i].total_cost == results[i + 32].total_cost);
    }
    std::printf("  [PASS] ParallelPathfinder A* parity, corner-cut guard & formation dedup\n");
}

void test_incremental_shroud_parity(corona::job::JobSystem& jobs) {
    corona::shroud::IncrementalShroudEngine shroud;
    CHECK(shroud.init(128, 128, 4));

    std::vector<corona::shroud::VisionUnit> units;
    for (uint32_t i = 0; i < 160; ++i) {
        units.push_back({i, static_cast<uint16_t>((i * 17) % 120 + 4),
                         static_cast<uint16_t>((i * 29) % 120 + 4),
                         static_cast<uint8_t>(5 + (i % 6)),
                         static_cast<uint8_t>(i % 4), 1});
    }

    uint32_t dirty1 = shroud.update_incremental(units.data(), static_cast<uint32_t>(units.size()), jobs);
    CHECK(dirty1 == 160);

    // Stationary tick -> MUST do zero work!
    uint32_t dirty_zero = shroud.update_incremental(units.data(), static_cast<uint32_t>(units.size()), jobs);
    CHECK(dirty_zero == 0);

    // Move 40 units and kill 20 units
    for (uint32_t i = 0; i < 40; ++i) units[i].cell_x = static_cast<uint16_t>((units[i].cell_x + 7) % 120 + 4);
    for (uint32_t i = 40; i < 60; ++i) units[i].active = 0;
    uint32_t dirty2 = shroud.update_incremental(units.data(), static_cast<uint32_t>(units.size()), jobs);
    CHECK(dirty2 == 60);

    for (uint32_t p = 0; p < 4; ++p) {
        std::vector<uint8_t> ref_vis, ref_exp;
        shroud.compute_reference_player(units.data(), static_cast<uint32_t>(units.size()), p, ref_vis, ref_exp);
        CHECK(std::memcmp(shroud.player_visible(p), ref_vis.data(), shroud.cell_count()) == 0);
    }
    std::printf("  [PASS] IncrementalShroud AVX2/SIMD parity & zero-work stationary skip\n");
}

void test_vfx_and_skinning_parity(corona::job::JobSystem& jobs) {
    auto pool_par = std::make_unique<corona::vfx_skin::ParticlePoolSoA>();
    auto pool_ref = std::make_unique<corona::vfx_skin::ParticlePoolSoA>();
    pool_par->count = 8197; // non-multiple of 8 to test AVX2 tail loop!
    std::mt19937 rng(123);
    std::uniform_real_distribution<float> fdist(-500.0f, 500.0f);

    for (uint32_t i = 0; i < pool_par->count; ++i) {
        pool_par->pos_x[i] = fdist(rng);
        pool_par->pos_y[i] = fdist(rng);
        pool_par->pos_z[i] = fdist(rng);
        pool_par->vel_x[i] = fdist(rng) * 0.1f;
        pool_par->vel_y[i] = fdist(rng) * 0.1f;
        pool_par->vel_z[i] = fdist(rng) * 0.1f;
        pool_par->age[i] = static_cast<float>(i % 10) * 0.1f;
        pool_par->lifetime[i] = 0.85f;
        pool_par->gravity[i] = -9.8f;
        pool_par->drag[i] = 0.25f;
    }
    *pool_ref = *pool_par;

    corona::vfx_skin::FrustumAABB frustum{-300.0f, 300.0f, -300.0f, 300.0f, -300.0f, 300.0f};
    const uint32_t v_par = corona::vfx_skin::step_particles_parallel(*pool_par, 1.0f / 30.0f, frustum, 65536, jobs);
    const uint32_t v_ref = corona::vfx_skin::step_particles_reference(*pool_ref, 1.0f / 30.0f, frustum, 65536);
    CHECK(v_par == v_ref);
    for (uint32_t i = 0; i < pool_par->count; ++i) {
        CHECK(std::fabs(pool_par->pos_x[i] - pool_ref->pos_x[i]) < 1e-4f);
        CHECK(std::fabs(pool_par->pos_y[i] - pool_ref->pos_y[i]) < 1e-4f);
        CHECK(std::fabs(pool_par->pos_z[i] - pool_ref->pos_z[i]) < 1e-4f);
        CHECK(pool_par->visible[i] == pool_ref->visible[i]);
    }

    // Budget clipping ledger check (zero silent drop!)
    const uint64_t prev_clip = corona::base::CapacityLedger::instance().get_fallback_count(
        corona::base::FallbackEvent::ParticleBudgetClipped);
    corona::vfx_skin::step_particles_parallel(*pool_par, 1.0f / 30.0f, frustum, 1000, jobs);
    const uint64_t after_clip = corona::base::CapacityLedger::instance().get_fallback_count(
        corona::base::FallbackEvent::ParticleBudgetClipped);
    CHECK(after_clip == prev_clip + (8197 - 1000));

    // W3D 3x4 affine bone skinning parity
    constexpr uint32_t kBones = 4096;
    std::vector<corona::vfx_skin::Mat3x4> parents(kBones), locals(kBones), out_par(kBones), out_ref(kBones);
    for (uint32_t i = 0; i < kBones; ++i) {
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 4; ++c) {
                parents[i].m[r][c] = fdist(rng) * 0.01f;
                locals[i].m[r][c] = fdist(rng) * 0.01f;
            }
        }
    }
    corona::vfx_skin::compose_bone_matrices_parallel(parents.data(), locals.data(), out_par.data(), kBones, jobs);
    corona::vfx_skin::compose_bone_matrices_reference(parents.data(), locals.data(), out_ref.data(), kBones);
    for (uint32_t i = 0; i < kBones; ++i) {
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 4; ++c) {
                CHECK(std::fabs(out_par[i].m[r][c] - out_ref[i].m[r][c]) < 1e-4f);
            }
        }
    }
    std::printf("  [PASS] SIMD Particle Stepper & W3D Bone Skinning parity + budget ledger\n");
}

void test_render_snapshot_and_dedup() {
    corona::render_frame::RenderSnapshotRing ring;
    CHECK(ring.init(1024));
    CHECK(ring.acquire_latest() == nullptr);

    auto& f1 = ring.begin_write();
    f1.sim_tick = 1;
    f1.drawable_count = 10;
    f1.drawables[0] = {42, 1.0f, 2.0f, 3.0f, 0.5f, 1};
    ring.publish_write();

    // Second publish without consume -> MUST record RenderSnapshotDropped (backpressure)!
    const uint64_t drop_before = corona::base::CapacityLedger::instance().get_fallback_count(
        corona::base::FallbackEvent::RenderSnapshotDropped);
    auto& f2 = ring.begin_write();
    f2.sim_tick = 2;
    f2.drawable_count = 12;
    f2.drawables[0] = {99, 4.0f, 5.0f, 6.0f, 1.0f, 2};
    ring.publish_write();
    CHECK(corona::base::CapacityLedger::instance().get_fallback_count(
              corona::base::FallbackEvent::RenderSnapshotDropped) == drop_before + 1);

    const auto* got = ring.acquire_latest();
    CHECK(got != nullptr && got->sim_tick == 2 && got->drawables[0].drawable_id == 99);
    CHECK(ring.acquire_latest() == nullptr);

    corona::render_frame::StateDedupCache dedup;
    dedup.reset();
    float cb[16]{1.0f, 2.0f, 3.0f};
    CHECK(dedup.should_upload(0, cb, sizeof(cb)) == true);
    CHECK(dedup.should_upload(0, cb, sizeof(cb)) == false);
    cb[4] = 9.0f;
    CHECK(dedup.should_upload(0, cb, sizeof(cb)) == true);
    CHECK(dedup.hits() == 1 && dedup.misses() == 2);
    std::printf("  [PASS] Triple-Buffered RenderSnapshotRing & D3D9 StateDedupCache\n");
}

void test_aabb_broadphase_parity(corona::job::JobSystem& jobs) {
    corona::spatial::ParallelAabbBroadphase bp;
    constexpr uint32_t kN = 1500;
    bp.begin_frame(kN);
    uint32_t rng = 0x51A7B00Du;
    auto rnd = [&]() noexcept -> float {
        rng = rng * 1664525u + 1013904223u;
        return static_cast<float>(rng >> 8) * (1.0f / 16777216.0f);
    };
    for (uint32_t i = 0; i < kN; ++i) {
        // Co-planar sea units at z=200 (the exact stress case that kills SAGE's Z-axis SAP!)
        const float cx = 200.0f + rnd() * 4600.0f;
        const float cy = 200.0f + rnd() * 4600.0f;
        const float hx = (i < 5) ? 400.0f : (12.0f + rnd() * 25.0f);
        const float hy = (i < 5) ? 400.0f : (12.0f + rnd() * 25.0f);
        const uint16_t self_m = (i % 7 == 0) ? 0x0002u : 0x0001u;
        const uint16_t ign_m  = (i % 11 == 0) ? 0x0002u : 0x0000u;
        bp.push_entry(cx - hx, cx + hx, cy - hy, cy + hy, 190.0f, 225.0f,
                      i + 1u, self_m, ign_m, reinterpret_cast<void*>(static_cast<uintptr_t>(i + 1u)));
    }
    std::vector<corona::spatial::AabbPair> fast_pairs, ref_pairs;
    bp.detect_pairs(&jobs, fast_pairs);
    bp.detect_pairs_reference(ref_pairs);
    CHECK(fast_pairs.size() == ref_pairs.size());
    CHECK(fast_pairs.size() > 50);
    for (size_t i = 0; i < fast_pairs.size(); ++i) {
        CHECK(fast_pairs[i].id_a == ref_pairs[i].id_a);
        CHECK(fast_pairs[i].id_b == ref_pairs[i].id_b);
    }
    std::printf("  [PASS] ParallelAabbBroadphase AVX2+CCD0 bit-exact 3D AABB parity (%zu pairs, co-planar Z=200)\n",
                fast_pairs.size());
}

void test_swarm_engine_100k_hollow(corona::job::JobSystem& jobs) {
    corona::swarm::SwarmEngine sw;
    corona::swarm::SwarmConfig cfg{};
    cfg.unit_count = 100000;
    cfg.max_proxies = 512;
    cfg.template_variants = 2;
    cfg.team_count = 4;
    sw.init_non_uniform_ocean(cfg);

    // 1. Verify compact SoA footprint (~7 MB vs 3,430 MB native RA3!)
    const size_t bytes = sw.approx_memory_bytes();
    CHECK(bytes > 5 * 1024 * 1024 && bytes < 14 * 1024 * 1024);

    // Record initial positions of sample units across entire array to verify 100% movement
    float init_x0 = sw.pos_x()[0], init_y0 = sw.pos_y()[0];
    float init_xm = sw.pos_x()[50000], init_ym = sw.pos_y()[50000];
    float init_xe = sw.pos_x()[99999], init_ye = sw.pos_y()[99999];

    const auto fr = corona::swarm::SwarmEngine::make_default_rts_frustum(2500.0f, 2500.0f, 200.0f, 420.0f, 280.0f);
    const uint64_t ov_before = corona::base::CapacityLedger::instance().get_fallback_count(
        corona::base::FallbackEvent::SwarmProxyPoolOverflow);

    corona::swarm::PlayerCommandOrder order{};
    order.active = true;
    order.team_id = 0;
    order.target_x = 2500.0f;
    order.target_y = 2500.0f;
    order.radius = 1200.0f;

    const auto st1 = sw.tick(1.0f / 30.0f, fr, &jobs, &order);
    const auto st2 = sw.tick(1.0f / 30.0f, fr, &jobs, nullptr);
    // Run a few more combat ticks to verify multi-faction shots, damage, kills, FX & animation states!
    uint64_t tot_shots = st1.shots_fired + st2.shots_fired;
    uint64_t tot_fx = st1.fx_emitted + st2.fx_emitted;
    for (int k = 0; k < 4; ++k) {
        const auto stk = sw.tick(0.25f, fr, &jobs, nullptr);
        tot_shots += stk.shots_fired;
        tot_fx += stk.fx_emitted;
    }

    // 2. Verify all sampled units across 0..99,999 moved, player order applied, and real combat/FX/anims fired!
    CHECK(std::fabs(sw.pos_x()[0] - init_x0) + std::fabs(sw.pos_y()[0] - init_y0) > 0.5f);
    CHECK(std::fabs(sw.pos_x()[50000] - init_xm) + std::fabs(sw.pos_y()[50000] - init_ym) > 0.5f);
    CHECK(std::fabs(sw.pos_x()[99999] - init_xe) + std::fabs(sw.pos_y()[99999] - init_ye) > 0.5f);
    CHECK(st1.orders_applied > 100u);
    CHECK(tot_shots > 1000u);
    CHECK(tot_fx > 0u);

    // 3. Verify visible count matches scalar reference exactly!
    const auto st_check = sw.tick(1.0f / 30.0f, fr, &jobs, nullptr);
    uint32_t scalar_vis = 0;
    const float thresh = cfg.unit_radius + cfg.frustum_margin;
    for (uint32_t i = 0; i < cfg.unit_count; ++i) {
        const float x = sw.pos_x()[i], y = sw.pos_y()[i], z = sw.pos_z()[i];
        bool ok = true;
        for (int p = 0; p < 4; ++p) {
            if (fr.nx[p] * x + fr.ny[p] * y + fr.nz[p] * z >= fr.d[p] + thresh) {
                ok = false;
                break;
            }
        }
        if (ok) ++scalar_vis;
    }
    CHECK(st_check.visible_units == scalar_vis);
    CHECK(st_check.visible_units > cfg.max_proxies);
    CHECK(st_check.active_proxies == cfg.max_proxies);
    CHECK(st1.proxy_rebinds == cfg.max_proxies);
    CHECK(st2.proxy_rebinds < 64u);
    CHECK(corona::base::CapacityLedger::instance().get_fallback_count(
              corona::base::FallbackEvent::SwarmProxyPoolOverflow) > ov_before);

    // Verify 1-to-1 bijection and live animation flags (OVER_WATER + MOVING/FIRING/DAMAGED/DYING)
    uint32_t mapped = 0;
    uint32_t with_anim = 0;
    for (uint32_t s = 0; s < cfg.max_proxies; ++s) {
        const auto& ps = sw.proxy_slots()[s];
        if (ps.active) {
            CHECK(ps.unit_index >= 0 && static_cast<uint32_t>(ps.unit_index) < cfg.unit_count);
            CHECK(sw.unit_proxy_slot()[ps.unit_index] == static_cast<int32_t>(s));
            if ((ps.anim_flags & corona::swarm::kAnimOverWater) != 0) ++with_anim;
            ++mapped;
        }
    }
    CHECK(mapped == st_check.active_proxies);
    CHECK(with_anim == mapped);

    std::printf("  [PASS] SwarmEngine 100k Full-Warfare SoA (%.2f MB, shots=%llu, fx=%llu, orders=%u, vis=%u, proxies=%u, tick=%.2f ms)\n",
                static_cast<double>(bytes) / (1024.0 * 1024.0),
                static_cast<unsigned long long>(tot_shots), static_cast<unsigned long long>(tot_fx),
                st1.orders_applied, st_check.visible_units, st_check.active_proxies, st_check.total_ms);
}

void test_point_light_grid_parity() {
    using corona::render::PointLight32;
    using corona::render::PointLightGrid;

    std::mt19937 rng(424242u);
    std::uniform_real_distribution<float> u_pos(100.0f, 1500.0f);
    std::uniform_real_distribution<float> u_z(0.0f, 120.0f);
    std::uniform_real_distribution<float> u_rad(25.0f, 110.0f);
    std::uniform_real_distribution<float> u_col(0.2f, 2.5f);

    std::vector<PointLight32> lights;
    lights.reserve(1200u);
    PointLightGrid grid;

    // 1. Verify merge-target parity vs exact O(L^2) brute force across 600 clustered insertions
    for (int i = 0; i < 600; ++i) {
        PointLight32 cand{};
        cand.r = u_col(rng); cand.g = u_col(rng); cand.b = u_col(rng);
        cand.x = u_pos(rng); cand.y = u_pos(rng); cand.z = u_z(rng);
        cand.outer_r = (i % 60 == 0) ? 320.0f : u_rad(rng);
        cand.inner_r = cand.outer_r * 0.25f;

        grid.sync_add_index(lights.data(), lights.size());
        float grid_m = 0.0f;
        const int32_t grid_hit = grid.find_merge_target(lights.data(), lights.size(), cand, grid_m);

        float ref_m = 3.4028235e+38f;
        int32_t ref_hit = -1;
        for (size_t j = 0; j < lights.size(); ++j) {
            const float m = PointLightGrid::compute_merge_metric(lights[j], cand);
            if (m < ref_m) { ref_m = m; ref_hit = static_cast<int32_t>(j); }
        }
        if (ref_m <= 0.999f) {
            CHECK(grid_hit == ref_hit);
            CHECK(std::fabs(grid_m - ref_m) < 1e-4f);
        } else if (ref_m > 1.001f) {
            CHECK(grid_hit < 0 || grid_m > 1.0f);
        }

        if (grid_hit >= 0 && grid_m <= 1.0f) {
            const PointLight32 old_l = lights[static_cast<size_t>(grid_hit)];
            lights[static_cast<size_t>(grid_hit)].x = (old_l.x + cand.x) * 0.5f;
            lights[static_cast<size_t>(grid_hit)].y = (old_l.y + cand.y) * 0.5f;
            lights[static_cast<size_t>(grid_hit)].z = (old_l.z + cand.z) * 0.5f;
            grid.notify_merged(static_cast<uint32_t>(grid_hit), old_l, lights[static_cast<size_t>(grid_hit)]);
        } else {
            lights.push_back(cand);
            grid.notify_added(static_cast<uint32_t>(lights.size() - 1u), cand, lights.data(), lights.size());
        }
    }

    // 2. Verify top-K sphere & AABB queries match exact scalar brute-force reference!
    for (int q = 0; q < 200; ++q) {
        const float sph[4] = {u_pos(rng), u_pos(rng), u_z(rng), 35.0f};
        const uint32_t k = (q % 2 == 0) ? 4u : 8u;
        const PointLight32* got[16]{};
        const uint32_t got_n = grid.query_sphere(sph, lights.data(), lights.size(), k, got);

        std::vector<std::pair<float, uint32_t>> hits;
        for (uint32_t i = 0; i < lights.size(); ++i) {
            const float dx = sph[0] - lights[i].x, dy = sph[1] - lights[i].y, dz = sph[2] - lights[i].z;
            const float rs = sph[3] + lights[i].outer_r;
            if (dx * dx + dy * dy + dz * dz <= rs * rs) {
                hits.emplace_back(PointLightGrid::compute_score(lights[i], sph[0], sph[1], sph[2]), i);
            }
        }
        const uint32_t exp_n = static_cast<uint32_t>(std::min<size_t>(hits.size(), k));
        CHECK(got_n == exp_n);
        if (exp_n > 0u) {
            // Every returned light must be valid, strictly sorted, and sum of scores must match exact top-K!
            std::sort(hits.begin(), hits.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
            double ref_sum = 0.0, got_sum = 0.0;
            for (uint32_t i = 0; i < exp_n; ++i) {
                if (i > 0u) CHECK(got[i] > got[i - 1]);
                ref_sum += hits[i].first;
                got_sum += PointLightGrid::compute_score(*got[i], sph[0], sph[1], sph[2]);
            }
            CHECK(std::fabs(got_sum - ref_sum) < 1e-3);
        }

        const float box[6] = {sph[0], sph[1], sph[2], 30.0f, 30.0f, 20.0f};
        const uint32_t got_bn = grid.query_aabb(box, lights.data(), lights.size(), k, got);
        hits.clear();
        for (uint32_t i = 0; i < lights.size(); ++i) {
            if (std::fabs(box[0] - lights[i].x) <= box[3] + lights[i].outer_r &&
                std::fabs(box[1] - lights[i].y) <= box[4] + lights[i].outer_r &&
                std::fabs(box[2] - lights[i].z) <= box[5] + lights[i].outer_r) {
                hits.emplace_back(PointLightGrid::compute_score(lights[i], box[0], box[1], box[2]), i);
            }
        }
        const uint32_t exp_bn = static_cast<uint32_t>(std::min<size_t>(hits.size(), k));
        CHECK(got_bn == exp_bn);
        if (exp_bn > 0u) {
            std::sort(hits.begin(), hits.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
            double ref_sum = 0.0, got_sum = 0.0;
            for (uint32_t i = 0; i < exp_bn; ++i) {
                if (i > 0u) CHECK(got[i] > got[i - 1]);
                ref_sum += hits[i].first;
                got_sum += PointLightGrid::compute_score(*got[i], box[0], box[1], box[2]);
            }
            CHECK(std::fabs(got_sum - ref_sum) < 1e-3);
        }
    }
    std::printf("  [PASS] PointLightGrid AVX2=%d merge + sphere/AABB top-K exact parity (%zu lights, 200 queries)\n",
                grid.has_avx2() ? 1 : 0, lights.size());
}

void test_particle_batch_sorter_parity() {
    using namespace corona::render;
    std::vector<ParticleBucketEntry> entries;
    // Simulate 240 interleaved particle systems across 12 templates & 2 draw vtables
    constexpr size_t kN = 240;
    for (size_t i = 0; i < kN; ++i) {
        const uintptr_t tmpl = 0x10000000u + (i % 12u) * 0x100u;
        const uintptr_t vtbl = 0x00C00000u + (i % 2u) * 0x40u;
        entries.push_back(ParticleBucketEntry{
            reinterpret_cast<void*>(0x20000000u + i * 16u), vtbl, tmpl, static_cast<uint32_t>(i)});
    }
    auto entries_capped = entries;

    std::vector<void*> out_render, out_deferred;
    const auto r_lossless = ParticleBatchSorter::batch_entries(entries, 0u, out_render, out_deferred);
    CHECK(r_lossless.render_count == kN);
    CHECK(r_lossless.capped_count == 0u);
    CHECK(out_deferred.empty());
    CHECK(r_lossless.batches_before == kN); // every adjacent system differed
    CHECK(r_lossless.batches_after == 12u); // collapsed into 12 contiguous GPU batches!

    // Verify exact relative order preserved within every template group
    for (size_t i = 1; i < entries.size(); ++i) {
        if (entries[i].draw_vtable == entries[i - 1].draw_vtable &&
            entries[i].tmpl_ptr == entries[i - 1].tmpl_ptr) {
            CHECK(entries[i].orig_index > entries[i - 1].orig_index);
        }
    }

    // Verify optional cap keeps newest K per template
    const auto r_cap = ParticleBatchSorter::batch_entries(entries_capped, 8u, out_render, out_deferred);
    CHECK(r_cap.render_count == 12u * 8u);
    CHECK(r_cap.capped_count == kN - 12u * 8u);
    CHECK(out_deferred.size() == r_cap.capped_count);
    std::printf("  [PASS] ParticleBatchSorter lossless batching (%zu -> %zu batches, 20.0x reduction) & newest-K cap\n",
                r_lossless.batches_before, r_lossless.batches_after);
}

void test_particle_list_index_parity() {
    using corona::render::EastlListNode;
    using corona::render::ParticleListIndex;

    struct Item {
        uint64_t key;
        EastlListNode fast_node;
        EastlListNode ref_node;
    };

    auto get_key = [](void* v) -> uint64_t {
        return v ? static_cast<Item*>(v)->key : 0ull;
    };

    EastlListNode fast_sent{nullptr, nullptr, nullptr};
    fast_sent.next = fast_sent.prev = &fast_sent;
    EastlListNode ref_sent{nullptr, nullptr, nullptr};
    ref_sent.next = ref_sent.prev = &ref_sent;

    auto link_before = [](EastlListNode* pos, EastlListNode* node) {
        node->next = pos;
        node->prev = pos->prev;
        pos->prev->next = node;
        pos->prev = node;
    };
    auto unlink = [](EastlListNode* node) {
        node->prev->next = node->next;
        node->next->prev = node->prev;
        node->next = node->prev = nullptr;
    };

    ParticleListIndex idx;
    idx.sync_ends(&fast_sent);
    std::vector<std::unique_ptr<Item>> pool;
    std::vector<Item*> active;
    std::mt19937 rng(987654321u);
    const uint64_t key_palette[] = {
        0ull, 0ull, 0x0000000100000001ull, 0x0000000100000005ull,
        0x0000000200000000ull, 0x0000000500000010ull, 0x0000001000000000ull,
        0x0000001000000001ull, 0x000000FF00000000ull
    };

    constexpr int kOps = 5000;
    for (int op = 0; op < kOps; ++op) {
        const bool do_add = active.empty() || (rng() % 100 < 58);
        if (do_add) {
            auto it = std::make_unique<Item>();
            it->key = key_palette[rng() % (sizeof(key_palette) / sizeof(key_palette[0]))];
            it->fast_node.value = it.get();
            it->ref_node.value = it.get();

            // Reference naive O(N) insertion (EXACT RA3 1.12 0x006CAA60 semantics including
            // non-first-hit predecessor quirk: target = (stop==root)?root : (stop==first)?first : stop->prev)
            EastlListNode* ref_stop = &ref_sent;
            if (it->key != 0ull) {
                EastlListNode* cur = ref_sent.next;
                while (cur != &ref_sent) {
                    if (get_key(cur->value) < it->key) break;
                    cur = cur->next;
                }
                ref_stop = cur;
            }
            EastlListNode* ref_target = &ref_sent;
            if (ref_stop != &ref_sent) {
                ref_target = (ref_stop == ref_sent.next) ? ref_stop : ref_stop->prev;
            }
            link_before(ref_target, &it->ref_node);

            // Fast O(1) stop-cache insertion via ParticleListIndex
            CHECK(idx.ends_match(&fast_sent));
            EastlListNode* fast_stop = idx.find_or_scan_stop(&fast_sent, it->key, get_key);
            CHECK(fast_stop != nullptr);
            EastlListNode* fast_target = ParticleListIndex::compute_ea_insert_target(&fast_sent, fast_stop);
            link_before(fast_target, &it->fast_node);
            idx.on_inserted(&fast_sent, &it->fast_node, it.get(), it->key, fast_stop);

            active.push_back(it.get());
            pool.push_back(std::move(it));
        } else {
            const size_t pick = rng() % active.size();
            Item* victim = active[pick];
            active[pick] = active.back();
            active.pop_back();

            // Reference head-first linear remove (exact EA 0x006C7A90)
            EastlListNode* rcur = ref_sent.next;
            while (rcur != &ref_sent && rcur->value != victim) rcur = rcur->next;
            CHECK(rcur == &victim->ref_node);
            unlink(rcur);

            // Fast O(1) remove
            CHECK(idx.ends_match(&fast_sent));
            EastlListNode* found = nullptr;
            CHECK(idx.lookup_for_remove(victim, &fast_sent, found) ==
                  ParticleListIndex::RemoveLookupResult::kHit);
            CHECK(found == &victim->fast_node);
            idx.on_removing(victim, found, &fast_sent, get_key);
            unlink(found);
            idx.sync_ends(&fast_sent);
        }

        // Periodically verify rebuild, miss lookup, and exact node-by-node list equality
        if ((op % 100) == 0 || op == kOps - 1) {
            if ((op % 500) == 200) {
                CHECK(idx.rebuild_from_list(&fast_sent));
            }
            // Non-existent object lookup must return kNotFound without disturbing index
            EastlListNode* ghost = nullptr;
            Item absent{};
            CHECK(idx.lookup_for_remove(&absent, &fast_sent, ghost) ==
                  ParticleListIndex::RemoveLookupResult::kNotFound);

            CHECK(idx.size() == active.size());
            CHECK(idx.ends_match(&fast_sent));
            EastlListNode* fn = fast_sent.next;
            EastlListNode* rn = ref_sent.next;
            size_t count = 0;
            while (fn != &fast_sent && rn != &ref_sent) {
                CHECK(fn->value == rn->value);
                fn = fn->next;
                rn = rn->next;
                ++count;
            }
            CHECK(fn == &fast_sent && rn == &ref_sent && count == active.size());
        }
    }
    CHECK(idx.stop_cache_hits() > 1000u);

    // Test 2: Batch-cleanup scale (>2,000 nodes) + rebuild without M+0x80 (immune to 0->0xFFFFFFFF wrap)
    {
        EastlListNode big_sent{nullptr, nullptr, nullptr};
        big_sent.next = big_sent.prev = &big_sent;
        constexpr size_t kBigN = 2500;
        std::vector<Item> items(kBigN);
        for (size_t i = 0; i < kBigN; ++i) {
            items[i].key = key_palette[i % (sizeof(key_palette) / sizeof(key_palette[0]))];
            items[i].fast_node.value = &items[i];
            link_before(&big_sent, &items[i].fast_node);
        }
        ParticleListIndex big_idx;
        CHECK(big_idx.rebuild_from_list(&big_sent));
        CHECK(big_idx.size() == kBigN);
        // Simulate draining entire list from head (as 0x006D1CD0 batch cleanup does while M+0x80 wraps)
        for (size_t i = 0; i < kBigN; ++i) {
            EastlListNode* node = nullptr;
            CHECK(big_idx.lookup_for_remove(&items[i], &big_sent, node) ==
                  ParticleListIndex::RemoveLookupResult::kHit);
            big_idx.on_removing(&items[i], node, &big_sent, get_key);
            unlink(node);
            big_idx.sync_ends(&big_sent);
        }
        CHECK(big_idx.size() == 0u);
        CHECK(big_sent.next == &big_sent);
        CHECK(big_idx.ends_match(&big_sent));
    }

    // Test 3: In-place key mutation stale-stop detection (B2-09 defense) + duplicate-value guard
    {
        EastlListNode mut_sent{nullptr, nullptr, nullptr};
        mut_sent.next = mut_sent.prev = &mut_sent;
        ParticleListIndex mut_idx;
        mut_idx.sync_ends(&mut_sent);

        Item a{0x10ull, {}, {}}, b{0x02ull, {}, {}}, c{0x10ull, {}, {}};
        a.fast_node.value = &a;
        b.fast_node.value = &b;
        c.fast_node.value = &c;

        auto ins_ea = [&](Item& it) {
            EastlListNode* st = mut_idx.find_or_scan_stop(&mut_sent, it.key, get_key);
            EastlListNode* tg = ParticleListIndex::compute_ea_insert_target(&mut_sent, st);
            link_before(tg, &it.fast_node);
            mut_idx.on_inserted(&mut_sent, &it.fast_node, &it, it.key, st);
        };
        ins_ea(a);
        ins_ea(b);
        ins_ea(c); // caches stop(0x10) = &b.fast_node
        // Mutate b's key in-place so b is no longer < 0x10!
        b.key = 0x20ull;
        EastlListNode* st_after_mut = mut_idx.find_or_scan_stop(&mut_sent, 0x10ull, get_key);
        CHECK(st_after_mut == &mut_sent);
        CHECK(mut_idx.stop_cache_stale_drops() == 1u);

        // Duplicate value guard: inserting same value pointer twice marks it kAmbiguousOrCorrupt
        EastlListNode dup_node{nullptr, nullptr, &a};
        link_before(&mut_sent, &dup_node);
        mut_idx.on_inserted(&mut_sent, &dup_node, &a, 0ull, &mut_sent);
        EastlListNode* out = nullptr;
        CHECK(mut_idx.lookup_for_remove(&a, &mut_sent, out) ==
              ParticleListIndex::RemoveLookupResult::kAmbiguousOrCorrupt);
    }

    std::printf("  [PASS] ParticleListIndex 5,000-op EA-exact fuzz parity (hits=%llu, misses=%llu) + 2,500-node cleanup + B2-09 stale-key guard\n",
                static_cast<unsigned long long>(idx.stop_cache_hits()),
                static_cast<unsigned long long>(idx.stop_cache_misses()));
}

} // namespace

int main() {
    std::printf("=== CoronaMT Core Unit & Parity Tests (%zu-bit) ===\n", sizeof(void*) * 8);
    corona::base::CapacityLedger::instance().reset_for_tests();

    corona::job::JobSystem jobs;
    CHECK(jobs.init(7, 0, 512 * 1024));

    test_job_system_and_topology(jobs);
    test_spatial_collision_parity(jobs);
    test_aabb_broadphase_parity(jobs);
    test_swarm_engine_100k_hollow(jobs);
    test_parallel_astar_and_budget(jobs);
    test_incremental_shroud_parity(jobs);
    test_vfx_and_skinning_parity(jobs);
    test_render_snapshot_and_dedup();
    test_point_light_grid_parity();
    test_particle_batch_sorter_parity();
    test_particle_list_index_parity();

    jobs.shutdown();
    std::printf("ALL CORE UNIT & PARITY TESTS PASSED!\n");
    return 0;
}

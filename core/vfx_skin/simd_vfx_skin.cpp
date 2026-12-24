#include "core/vfx_skin/simd_vfx_skin.hpp"
#include "core/base/capacity_ledger.hpp"
#include <algorithm>
#include <atomic>
#include <immintrin.h>

namespace corona::vfx_skin {

uint32_t step_particles_parallel(ParticlePoolSoA& pool,
                                 float dt,
                                 const FrustumAABB& frustum,
                                 uint32_t max_budget,
                                 job::JobSystem& jobs) noexcept {
    uint32_t n = std::min(pool.count, ParticlePoolSoA::kMaxParticles);
    base::CapacityLedger::instance().observe_usage(5, pool.count, max_budget);
    if (n > max_budget) {
        base::CapacityLedger::instance().record_fallback(
            base::FallbackEvent::ParticleBudgetClipped, n - max_budget);
        n = max_budget;
    }
    if (n == 0) return 0;

    const bool use_avx2 = base::detect_cpu_features().avx2;
    struct alignas(64) WorkerVisibleCount {
        uint32_t count = 0;
    } per_worker[base::kMaxWorkers + 1]{};

    struct Ctx {
        ParticlePoolSoA* pool;
        float dt;
        FrustumAABB frustum;
        bool use_avx2;
        WorkerVisibleCount* counts;
    } ctx{&pool, dt, frustum, use_avx2, per_worker};

    jobs.parallel_for(n, 256, [](uint32_t widx, uint32_t begin, uint32_t end,
                                 base::PersistentArena&, void* raw_ctx) {
        auto* c = static_cast<Ctx*>(raw_ctx);
        auto& p = *c->pool;
        const float dt_s = c->dt;
        uint32_t vis_cnt = 0;
        uint32_t i = begin;

#if defined(CORONA_MT_AVX2_COMPILED)
        if (c->use_avx2) {
            const __m256 v_dt = _mm256_set1_ps(dt_s);
            const __m256 v_one = _mm256_set1_ps(1.0f);
            const __m256 v_minx = _mm256_set1_ps(c->frustum.min_x);
            const __m256 v_maxx = _mm256_set1_ps(c->frustum.max_x);
            const __m256 v_miny = _mm256_set1_ps(c->frustum.min_y);
            const __m256 v_maxy = _mm256_set1_ps(c->frustum.max_y);
            const __m256 v_minz = _mm256_set1_ps(c->frustum.min_z);
            const __m256 v_maxz = _mm256_set1_ps(c->frustum.max_z);

            for (; i + 8 <= end; i += 8) {
                const __m256 v_age = _mm256_add_ps(_mm256_loadu_ps(p.age + i), v_dt);
                const __m256 v_life = _mm256_loadu_ps(p.lifetime + i);
                _mm256_storeu_ps(p.age + i, v_age);

                const __m256 v_drag = _mm256_sub_ps(v_one, _mm256_mul_ps(_mm256_loadu_ps(p.drag + i), v_dt));
                const __m256 v_grav = _mm256_mul_ps(_mm256_loadu_ps(p.gravity + i), v_dt);

                const __m256 vx = _mm256_mul_ps(_mm256_loadu_ps(p.vel_x + i), v_drag);
                const __m256 vy = _mm256_mul_ps(_mm256_loadu_ps(p.vel_y + i), v_drag);
                const __m256 vz = _mm256_add_ps(_mm256_mul_ps(_mm256_loadu_ps(p.vel_z + i), v_drag), v_grav);

                _mm256_storeu_ps(p.vel_x + i, vx);
                _mm256_storeu_ps(p.vel_y + i, vy);
                _mm256_storeu_ps(p.vel_z + i, vz);

                const __m256 px = _mm256_add_ps(_mm256_loadu_ps(p.pos_x + i), _mm256_mul_ps(vx, v_dt));
                const __m256 py = _mm256_add_ps(_mm256_loadu_ps(p.pos_y + i), _mm256_mul_ps(vy, v_dt));
                const __m256 pz = _mm256_add_ps(_mm256_loadu_ps(p.pos_z + i), _mm256_mul_ps(vz, v_dt));

                _mm256_storeu_ps(p.pos_x + i, px);
                _mm256_storeu_ps(p.pos_y + i, py);
                _mm256_storeu_ps(p.pos_z + i, pz);

                const __m256 alive = _mm256_cmp_ps(v_age, v_life, _CMP_LT_OQ);
                const __m256 in_x = _mm256_and_ps(_mm256_cmp_ps(px, v_minx, _CMP_GE_OQ), _mm256_cmp_ps(px, v_maxx, _CMP_LE_OQ));
                const __m256 in_y = _mm256_and_ps(_mm256_cmp_ps(py, v_miny, _CMP_GE_OQ), _mm256_cmp_ps(py, v_maxy, _CMP_LE_OQ));
                const __m256 in_z = _mm256_and_ps(_mm256_cmp_ps(pz, v_minz, _CMP_GE_OQ), _mm256_cmp_ps(pz, v_maxz, _CMP_LE_OQ));
                const __m256 vis_m = _mm256_and_ps(_mm256_and_ps(alive, in_x), _mm256_and_ps(in_y, in_z));
                const int mask = _mm256_movemask_ps(vis_m);
                for (int lane = 0; lane < 8; ++lane) {
                    const uint8_t v = (mask & (1 << lane)) ? 1u : 0u;
                    p.visible[i + lane] = v;
                    vis_cnt += v;
                }
            }
        }
#endif
        for (; i < end; ++i) {
            const float new_age = p.age[i] + dt_s;
            p.age[i] = new_age;
            const float damp = 1.0f - p.drag[i] * dt_s;
            const float vx = p.vel_x[i] * damp;
            const float vy = p.vel_y[i] * damp;
            const float vz = p.vel_z[i] * damp + p.gravity[i] * dt_s;
            p.vel_x[i] = vx;
            p.vel_y[i] = vy;
            p.vel_z[i] = vz;
            const float px = p.pos_x[i] + vx * dt_s;
            const float py = p.pos_y[i] + vy * dt_s;
            const float pz = p.pos_z[i] + vz * dt_s;
            p.pos_x[i] = px;
            p.pos_y[i] = py;
            p.pos_z[i] = pz;
            const bool vis = (new_age < p.lifetime[i]) &&
                             (px >= c->frustum.min_x && px <= c->frustum.max_x) &&
                             (py >= c->frustum.min_y && py <= c->frustum.max_y) &&
                             (pz >= c->frustum.min_z && pz <= c->frustum.max_z);
            p.visible[i] = vis ? 1u : 0u;
            vis_cnt += vis ? 1u : 0u;
        }
        c->counts[widx <= base::kMaxWorkers ? widx : base::kMaxWorkers].count += vis_cnt;
    }, &ctx);

    uint32_t total_vis = 0;
    for (uint32_t w = 0; w <= base::kMaxWorkers; ++w) {
        total_vis += per_worker[w].count;
    }
    return total_vis;
}

uint32_t step_particles_reference(ParticlePoolSoA& pool,
                                  float dt,
                                  const FrustumAABB& frustum,
                                  uint32_t max_budget) noexcept {
    const uint32_t n = std::min(std::min(pool.count, ParticlePoolSoA::kMaxParticles), max_budget);
    uint32_t vis_cnt = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const float new_age = pool.age[i] + dt;
        pool.age[i] = new_age;
        const float damp = 1.0f - pool.drag[i] * dt;
        const float vx = pool.vel_x[i] * damp;
        const float vy = pool.vel_y[i] * damp;
        const float vz = pool.vel_z[i] * damp + pool.gravity[i] * dt;
        pool.vel_x[i] = vx;
        pool.vel_y[i] = vy;
        pool.vel_z[i] = vz;
        const float px = pool.pos_x[i] + vx * dt;
        const float py = pool.pos_y[i] + vy * dt;
        const float pz = pool.pos_z[i] + vz * dt;
        pool.pos_x[i] = px;
        pool.pos_y[i] = py;
        pool.pos_z[i] = pz;
        const bool vis = (new_age < pool.lifetime[i]) &&
                         (px >= frustum.min_x && px <= frustum.max_x) &&
                         (py >= frustum.min_y && py <= frustum.max_y) &&
                         (pz >= frustum.min_z && pz <= frustum.max_z);
        pool.visible[i] = vis ? 1u : 0u;
        vis_cnt += vis ? 1u : 0u;
    }
    return vis_cnt;
}

void compose_bone_matrices_parallel(const Mat3x4* __restrict parents,
                                    const Mat3x4* __restrict locals,
                                    Mat3x4* __restrict out_world,
                                    uint32_t count,
                                    job::JobSystem& jobs) noexcept {
    if (!parents || !locals || !out_world || count == 0) return;
    base::CapacityLedger::instance().observe_usage(6, count, 32768);

    struct Ctx {
        const Mat3x4* p;
        const Mat3x4* l;
        Mat3x4* o;
    } ctx{parents, locals, out_world};

    jobs.parallel_for(count, 128, [](uint32_t, uint32_t begin, uint32_t end,
                                     base::PersistentArena&, void* raw_ctx) {
        auto* c = static_cast<Ctx*>(raw_ctx);
        for (uint32_t i = begin; i < end; ++i) {
            const Mat3x4& A = c->p[i];
            const Mat3x4& B = c->l[i];
            Mat3x4& R = c->o[i];

            const __m128 b0 = _mm_loadu_ps(B.m[0]);
            const __m128 b1 = _mm_loadu_ps(B.m[1]);
            const __m128 b2 = _mm_loadu_ps(B.m[2]);

            for (int row = 0; row < 3; ++row) {
                const __m128 a0 = _mm_set1_ps(A.m[row][0]);
                const __m128 a1 = _mm_set1_ps(A.m[row][1]);
                const __m128 a2 = _mm_set1_ps(A.m[row][2]);
                const __m128 a3 = _mm_set_ps(A.m[row][3], 0.0f, 0.0f, 0.0f);
                __m128 res = _mm_add_ps(_mm_mul_ps(a0, b0), _mm_mul_ps(a1, b1));
                res = _mm_add_ps(res, _mm_mul_ps(a2, b2));
                res = _mm_add_ps(res, a3);
                _mm_storeu_ps(R.m[row], res);
            }
        }
    }, &ctx);
}

void compose_bone_matrices_reference(const Mat3x4* parents,
                                     const Mat3x4* locals,
                                     Mat3x4* out_world,
                                     uint32_t count) noexcept {
    for (uint32_t i = 0; i < count; ++i) {
        const Mat3x4& A = parents[i];
        const Mat3x4& B = locals[i];
        Mat3x4& R = out_world[i];
        for (int r = 0; r < 3; ++r) {
            R.m[r][0] = A.m[r][0] * B.m[0][0] + A.m[r][1] * B.m[1][0] + A.m[r][2] * B.m[2][0];
            R.m[r][1] = A.m[r][0] * B.m[0][1] + A.m[r][1] * B.m[1][1] + A.m[r][2] * B.m[2][1];
            R.m[r][2] = A.m[r][0] * B.m[0][2] + A.m[r][1] * B.m[1][2] + A.m[r][2] * B.m[2][2];
            R.m[r][3] = A.m[r][0] * B.m[0][3] + A.m[r][1] * B.m[1][3] + A.m[r][2] * B.m[2][3] + A.m[r][3];
        }
    }
}

} // namespace corona::vfx_skin

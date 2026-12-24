#include "core/swarm/swarm_engine.hpp"
#include "core/base/capacity_ledger.hpp"
#include "core/base/sync_primitives.hpp"

#include <algorithm>
#include <cmath>

#if defined(CORONA_MT_AVX2_COMPILED) && (defined(_M_IX86) || defined(_M_X64) || defined(__x86_64__) || defined(__i386__))
#include <immintrin.h>
#include <intrin.h>
#define CORONA_SWARM_CULL_HAS_AVX2 1
#else
#define CORONA_SWARM_CULL_HAS_AVX2 0
#endif

namespace corona::swarm {

namespace {

inline bool cull_point_in_frustum(const Frustum4Planes& fr, float x, float y, float z, float thresh) noexcept {
    for (int p = 0; p < 4; ++p) {
        if ((fr.nx[p] * x + fr.ny[p] * y + fr.nz[p] * z) >= (fr.d[p] + thresh)) {
            return false;
        }
    }
    return true;
}

} // namespace

Frustum4Planes SwarmEngine::make_default_rts_frustum(float cx, float cy, float cz,
                                                     float half_w, float half_h) noexcept {
    Frustum4Planes f{};
    f.nx[0] = -1.0f; f.ny[0] =  0.0f; f.nz[0] = 0.0f; f.d[0] = -(cx - half_w);
    f.nx[1] =  1.0f; f.ny[1] =  0.0f; f.nz[1] = 0.0f; f.d[1] =  (cx + half_w);
    f.nx[2] =  0.0f; f.ny[2] = -1.0f; f.nz[2] = 0.0f; f.d[2] = -(cy - half_h);
    f.nx[3] =  0.0f; f.ny[3] =  1.0f; f.nz[3] = 0.0f; f.d[3] =  (cy + half_h);
    f.look_at_x = cx;
    f.look_at_y = cy;
    f.look_at_z = cz;
    f.valid = true;
    return f;
}

void SwarmEngine::step_frustum_and_proxies(const Frustum4Planes& frustum, job::JobSystem* jobs,
                                           uint32_t& out_visible, uint32_t& out_active, uint32_t& out_rebinds) {
    const uint32_t n = count_;
    for (uint32_t w = 0; w < kMaxWorkerSlots; ++w) chunk_vis_[w].clear();

    struct CullCtx {
        SwarmEngine* self;
        Frustum4Planes frustum;
        float thresh;
        bool use_avx2;
    } cctx{
        this, frustum, cfg_.unit_radius + cfg_.frustum_margin,
        (CORONA_SWARM_CULL_HAS_AVX2 != 0) && base::detect_cpu_features().avx2
    };

    auto cull_fn = [](uint32_t wi, uint32_t begin, uint32_t end,
                      base::PersistentArena& /*scratch*/, void* uctx) noexcept {
        auto* c = static_cast<CullCtx*>(uctx);
        SwarmEngine* s = c->self;
        const uint32_t slot = (wi < kMaxWorkerSlots) ? wi : (kMaxWorkerSlots - 1u);
        auto& out = s->chunk_vis_[slot];

        const float* px = s->pos_x_.data();
        const float* py = s->pos_y_.data();
        const float* pz = s->pos_z_.data();
        const int32_t* pslot = s->proxy_slot_.data();
        const auto& fr = c->frustum;
        const float thresh = c->thresh;
        const float lx = fr.look_at_x, ly = fr.look_at_y;
        constexpr float kHysteresisBonusSq = 18000.0f;

        uint32_t i = begin;
#if CORONA_SWARM_CULL_HAS_AVX2
        if (c->use_avx2 && (end - i) >= 8u) {
            const __m256 vnx0 = _mm256_set1_ps(fr.nx[0]), vny0 = _mm256_set1_ps(fr.ny[0]), vnz0 = _mm256_set1_ps(fr.nz[0]), vd0 = _mm256_set1_ps(fr.d[0] + thresh);
            const __m256 vnx1 = _mm256_set1_ps(fr.nx[1]), vny1 = _mm256_set1_ps(fr.ny[1]), vnz1 = _mm256_set1_ps(fr.nz[1]), vd1 = _mm256_set1_ps(fr.d[1] + thresh);
            const __m256 vnx2 = _mm256_set1_ps(fr.nx[2]), vny2 = _mm256_set1_ps(fr.ny[2]), vnz2 = _mm256_set1_ps(fr.nz[2]), vd2 = _mm256_set1_ps(fr.d[2] + thresh);
            const __m256 vnx3 = _mm256_set1_ps(fr.nx[3]), vny3 = _mm256_set1_ps(fr.ny[3]), vnz3 = _mm256_set1_ps(fr.nz[3]), vd3 = _mm256_set1_ps(fr.d[3] + thresh);

            for (; i + 8u <= end; i += 8u) {
                const __m256 vx = _mm256_loadu_ps(px + i);
                const __m256 vy = _mm256_loadu_ps(py + i);
                const __m256 vz = _mm256_loadu_ps(pz + i);
                const __m256 p0 = _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(vnx0, vx), _mm256_mul_ps(vny0, vy)), _mm256_mul_ps(vnz0, vz));
                const __m256 p1 = _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(vnx1, vx), _mm256_mul_ps(vny1, vy)), _mm256_mul_ps(vnz1, vz));
                const __m256 p2 = _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(vnx2, vx), _mm256_mul_ps(vny2, vy)), _mm256_mul_ps(vnz2, vz));
                const __m256 p3 = _mm256_add_ps(_mm256_add_ps(_mm256_mul_ps(vnx3, vx), _mm256_mul_ps(vny3, vy)), _mm256_mul_ps(vnz3, vz));
                const __m256 m01 = _mm256_and_ps(_mm256_cmp_ps(p0, vd0, _CMP_LT_OQ), _mm256_cmp_ps(p1, vd1, _CMP_LT_OQ));
                const __m256 m23 = _mm256_and_ps(_mm256_cmp_ps(p2, vd2, _CMP_LT_OQ), _mm256_cmp_ps(p3, vd3, _CMP_LT_OQ));
                int bits = _mm256_movemask_ps(_mm256_and_ps(m01, m23));
                while (bits != 0) {
                    unsigned long lane = 0;
                    _BitScanForward(&lane, static_cast<unsigned long>(bits));
                    bits &= (bits - 1);
                    const uint32_t u = i + lane;
                    const float dx = px[u] - lx, dy = py[u] - ly;
                    float sc = dx * dx + dy * dy;
                    if (pslot[u] >= 0) sc -= kHysteresisBonusSq;
                    out.push_back(VisibleCandidate{u, sc});
                }
            }
        }
#endif
        for (; i < end; ++i) {
            if (cull_point_in_frustum(fr, px[i], py[i], pz[i], thresh)) {
                const float dx = px[i] - lx, dy = py[i] - ly;
                float sc = dx * dx + dy * dy;
                if (pslot[i] >= 0) sc -= kHysteresisBonusSq;
                out.push_back(VisibleCandidate{i, sc});
            }
        }
    };

    if (jobs && jobs->worker_count() > 0 && n > 4096u) {
        jobs->parallel_for(n, 4096u, cull_fn, &cctx);
    } else {
        base::PersistentArena dummy;
        cull_fn(0, 0, n, dummy, &cctx);
    }

    all_vis_.clear();
    size_t total_vis = 0;
    for (uint32_t w = 0; w < kMaxWorkerSlots; ++w) total_vis += chunk_vis_[w].size();
    all_vis_.reserve(total_vis);
    for (uint32_t w = 0; w < kMaxWorkerSlots; ++w) {
        all_vis_.insert(all_vis_.end(), chunk_vis_[w].begin(), chunk_vis_[w].end());
    }

    out_visible = static_cast<uint32_t>(total_vis);
    const uint32_t max_p = cfg_.max_proxies;
    const uint32_t take = std::min<uint32_t>(out_visible, max_p);

    base::CapacityLedger::instance().observe_usage(10u, out_visible, max_p);
    if (out_visible > max_p) {
        base::CapacityLedger::instance().record_fallback(base::FallbackEvent::SwarmProxyPoolOverflow, out_visible - max_p);
    }

    if (out_visible > take && take > 0) {
        std::nth_element(all_vis_.begin(), all_vis_.begin() + take, all_vis_.end(),
                         [](const VisibleCandidate& a, const VisibleCandidate& b) { return a.score < b.score; });
    }

    for (uint32_t k = 0; k < take; ++k) selected_mark_[all_vis_[k].unit_idx] = 1u;

    std::vector<uint32_t> free_slots;
    free_slots.reserve(max_p);
    for (uint32_t s = 0; s < max_p; ++s) {
        auto& slot = proxy_slots_[s];
        slot.just_bound = 0;
        if (slot.unit_index >= 0) {
            const uint32_t u = static_cast<uint32_t>(slot.unit_index);
            if (!selected_mark_[u]) {
                proxy_slot_[u] = -1;
                slot.unit_index = -1;
                slot.active = 0;
                free_slots.push_back(s);
            }
        } else {
            slot.active = 0;
            free_slots.push_back(s);
        }
    }

    uint32_t rebinds = 0;
    size_t free_cursor = 0;
    for (uint32_t k = 0; k < take; ++k) {
        const uint32_t u = all_vis_[k].unit_idx;
        if (proxy_slot_[u] < 0 && free_cursor < free_slots.size()) {
            const uint32_t s = free_slots[free_cursor++];
            proxy_slot_[u] = static_cast<int32_t>(s);
            auto& slot = proxy_slots_[s];
            slot.unit_index = static_cast<int32_t>(u);
            slot.template_variant = template_var_[u];
            slot.team_id = team_id_[u];
            slot.active = 1;
            slot.just_bound = 1;
            ++rebinds;
        }
    }

    uint32_t active_cnt = 0;
    const float inv_max_hp = 100.0f / std::max(1.0f, cfg_.max_hp);
    for (uint32_t s = 0; s < max_p; ++s) {
        auto& slot = proxy_slots_[s];
        if (slot.unit_index >= 0) {
            const uint32_t u = static_cast<uint32_t>(slot.unit_index);
            slot.x = pos_x_[u];
            slot.y = pos_y_[u];
            slot.z = pos_z_[u];
            slot.angle = angle_[u];
            slot.turret_yaw = turret_yaw_[u];
            slot.anim_flags = anim_flags_[u];
            slot.hp_pct = static_cast<uint8_t>(std::clamp(hp_[u] * inv_max_hp, 0.0f, 100.0f));
            slot.active = 1;
            ++active_cnt;
        }
    }
    for (uint32_t k = 0; k < take; ++k) selected_mark_[all_vis_[k].unit_idx] = 0u;

    out_active = active_cnt;
    out_rebinds = rebinds;
}

} // namespace corona::swarm

#include "core/spatial/aabb_broadphase.hpp"
#include "core/base/capacity_ledger.hpp"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

#if defined(CORONA_MT_AVX2_COMPILED)
#include <immintrin.h>
#endif

namespace corona::spatial {

namespace {

inline bool aabb_mask_compatible(uint16_t self_a, uint16_t ign_a,
                                 uint16_t self_b, uint16_t ign_b) noexcept {
    return (self_a != 0) && (self_b != 0) &&
           ((ign_a & self_b) == 0) && ((ign_b & self_a) == 0);
}

inline bool aabb_overlap_3d(float ax0, float ax1, float ay0, float ay1, float az0, float az1,
                            float bx0, float bx1, float by0, float by1, float bz0, float bz1) noexcept {
    return (ax0 <= bx1) && (ax1 >= bx0) &&
           (ay0 <= by1) && (ay1 >= by0) &&
           (az0 <= bz1) && (az1 >= bz0);
}

} // namespace

void ParallelAabbBroadphase::begin_frame(uint32_t reserve_hint) noexcept {
    min_x_.clear(); max_x_.clear();
    min_y_.clear(); max_y_.clear();
    min_z_.clear(); max_z_.clear();
    id_.clear();
    mask_self_.clear(); mask_ignore_.clear();
    user_ptr_.clear();

    if (reserve_hint > min_x_.capacity()) {
        min_x_.reserve(reserve_hint); max_x_.reserve(reserve_hint);
        min_y_.reserve(reserve_hint); max_y_.reserve(reserve_hint);
        min_z_.reserve(reserve_hint); max_z_.reserve(reserve_hint);
        id_.reserve(reserve_hint);
        mask_self_.reserve(reserve_hint); mask_ignore_.reserve(reserve_hint);
        user_ptr_.reserve(reserve_hint);
    }
}

void ParallelAabbBroadphase::push_entry(float min_x, float max_x,
                                        float min_y, float max_y,
                                        float min_z, float max_z,
                                        uint32_t id, uint16_t mask_self, uint16_t mask_ignore,
                                        void* user_ptr) noexcept {
    min_x_.push_back(min_x); max_x_.push_back(max_x);
    min_y_.push_back(min_y); max_y_.push_back(max_y);
    min_z_.push_back(min_z); max_z_.push_back(max_z);
    id_.push_back(id);
    mask_self_.push_back(mask_self);
    mask_ignore_.push_back(mask_ignore);
    user_ptr_.push_back(user_ptr);
}

void ParallelAabbBroadphase::detect_pairs(job::JobSystem* jobs,
                                          std::vector<AabbPair>& out_pairs,
                                          uint32_t max_pairs_per_entry_in_cell,
                                          bool sort_output) noexcept {
    out_pairs.clear();
    const uint32_t n = static_cast<uint32_t>(id_.size());
    if (n < 2) return;

    // 1. Compute 2D world bounds in X, Y for adaptive 128x128 grid
    float wx_min = min_x_[0], wx_max = max_x_[0];
    float wy_min = min_y_[0], wy_max = max_y_[0];
    for (uint32_t i = 1; i < n; ++i) {
        if (min_x_[i] < wx_min) wx_min = min_x_[i];
        if (max_x_[i] > wx_max) wx_max = max_x_[i];
        if (min_y_[i] < wy_min) wy_min = min_y_[i];
        if (max_y_[i] > wy_max) wy_max = max_y_[i];
    }
    const float span_x = std::max(128.0f, (wx_max - wx_min) + 16.0f);
    const float span_y = std::max(128.0f, (wy_max - wy_min) + 16.0f);
    const float inv_cx = static_cast<float>(kGridDim) / span_x;
    const float inv_cy = static_cast<float>(kGridDim) / span_y;

    auto clamp_cell = [](float v, float vmin, float inv) noexcept -> uint16_t {
        const float f = (v - vmin) * inv;
        if (f <= 0.0f) return 0;
        const uint32_t c = static_cast<uint32_t>(f);
        return static_cast<uint16_t>(c < kGridDim ? c : (kGridDim - 1));
    };

    std::memset(cell_counts_, 0, sizeof(cell_counts_));
    large_entries_.clear();
    obj_cx0_.resize(n); obj_cx1_.resize(n);
    obj_cy0_.resize(n); obj_cy1_.resize(n);

    uint32_t total_refs = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const uint16_t cx0 = clamp_cell(min_x_[i], wx_min, inv_cx);
        const uint16_t cx1 = clamp_cell(max_x_[i], wx_min, inv_cx);
        const uint16_t cy0 = clamp_cell(min_y_[i], wy_min, inv_cy);
        const uint16_t cy1 = clamp_cell(max_y_[i], wy_min, inv_cy);
        obj_cx0_[i] = cx0; obj_cx1_[i] = cx1;
        obj_cy0_[i] = cy0; obj_cy1_[i] = cy1;

        const uint32_t dx = static_cast<uint32_t>(cx1 - cx0) + 1u;
        const uint32_t dy = static_cast<uint32_t>(cy1 - cy0) + 1u;
        if (dx * dy > 16u) {
            large_entries_.push_back(i);
            continue;
        }
        for (uint32_t cy = cy0; cy <= cy1; ++cy) {
            const uint32_t row = cy * kGridDim;
            for (uint32_t cx = cx0; cx <= cx1; ++cx) {
                ++cell_counts_[row + cx];
                ++total_refs;
            }
        }
    }

    // 2. Prefix sum -> flat CSR cell_offsets_
    uint32_t sum = 0;
    for (uint32_t c = 0; c < kGridCells; ++c) {
        cell_offsets_[c] = sum;
        cell_cursors_[c] = sum;
        sum += cell_counts_[c];
    }
    cell_offsets_[kGridCells] = sum;

    // 3. Scatter cell-ordered SoA arrays for contiguous AVX2 streaming
    cell_entries_.resize(total_refs);
    s_min_x_.resize(total_refs); s_max_x_.resize(total_refs);
    s_min_y_.resize(total_refs); s_max_y_.resize(total_refs);
    s_min_z_.resize(total_refs); s_max_z_.resize(total_refs);
    s_id_.resize(total_refs); s_orig_idx_.resize(total_refs);
    s_mask_self_.resize(total_refs); s_mask_ignore_.resize(total_refs);
    s_cx0_.resize(total_refs); s_cy0_.resize(total_refs);

    for (uint32_t i = 0; i < n; ++i) {
        const uint16_t cx0 = obj_cx0_[i], cx1 = obj_cx1_[i];
        const uint16_t cy0 = obj_cy0_[i], cy1 = obj_cy1_[i];
        const uint32_t dx = static_cast<uint32_t>(cx1 - cx0) + 1u;
        const uint32_t dy = static_cast<uint32_t>(cy1 - cy0) + 1u;
        if (dx * dy > 16u) continue;
        for (uint32_t cy = cy0; cy <= cy1; ++cy) {
            const uint32_t row = cy * kGridDim;
            for (uint32_t cx = cx0; cx <= cx1; ++cx) {
                const uint32_t dst = cell_cursors_[row + cx]++;
                cell_entries_[dst] = i;
                s_min_x_[dst] = min_x_[i]; s_max_x_[dst] = max_x_[i];
                s_min_y_[dst] = min_y_[i]; s_max_y_[dst] = max_y_[i];
                s_min_z_[dst] = min_z_[i]; s_max_z_[dst] = max_z_[i];
                s_id_[dst] = id_[i];
                s_orig_idx_[dst] = i;
                s_mask_self_[dst] = mask_self_[i];
                s_mask_ignore_[dst] = mask_ignore_[i];
                s_cx0_[dst] = cx0;
                s_cy0_[dst] = cy0;
            }
        }
    }

    const uint32_t num_bufs = (jobs && jobs->worker_count() > 0)
        ? (jobs->worker_count() + 1u) : 1u;
    for (uint32_t w = 0; w < num_bufs; ++w) {
        worker_bufs_[w].pairs.clear();
    }

    const bool use_avx2 = base::detect_cpu_features().avx2;
    const uint32_t large_n = static_cast<uint32_t>(large_entries_.size());

    struct CellCtx {
        ParallelAabbBroadphase* self;
        uint32_t num_bufs;
        uint32_t pair_cap;
        bool use_avx2;
        std::atomic<uint64_t> capped_events{0};
    };
    CellCtx ctx{this, num_bufs, max_pairs_per_entry_in_cell, use_avx2, 0};

    auto cell_worker_fn = [](uint32_t worker_idx, uint32_t c_begin, uint32_t c_end,
                             base::PersistentArena& /*scratch*/, void* user_ctx) noexcept {
        auto* c = static_cast<CellCtx*>(user_ctx);
        auto* bp = c->self;
        const uint32_t cap = c->pair_cap;
        uint64_t local_capped = 0;
        auto& dst = bp->worker_bufs_[worker_idx < c->num_bufs ? worker_idx : 0u].pairs;
        for (uint32_t cell = c_begin; cell < c_end; ++cell) {
            const uint32_t start = bp->cell_offsets_[cell];
            const uint32_t end   = bp->cell_offsets_[cell + 1];
            const uint32_t cnt   = end - start;
            if (cnt < 2) continue;
            const uint16_t cell_x = static_cast<uint16_t>(cell & (kGridDim - 1u));
            const uint16_t cell_y = static_cast<uint16_t>(cell >> 7u);

            for (uint32_t a = start; a + 1 < end; ++a) {
                const float ax0 = bp->s_min_x_[a], ax1 = bp->s_max_x_[a];
                const float ay0 = bp->s_min_y_[a], ay1 = bp->s_max_y_[a];
                const float az0 = bp->s_min_z_[a], az1 = bp->s_max_z_[a];
                const uint32_t id_a = bp->s_id_[a];
                const uint32_t orig_a = bp->s_orig_idx_[a];
                const uint16_t self_a = bp->s_mask_self_[a];
                const uint16_t ign_a  = bp->s_mask_ignore_[a];
                const uint16_t cx0_a  = bp->s_cx0_[a];
                const uint16_t cy0_a  = bp->s_cy0_[a];

                uint32_t emitted_for_a = 0;
                uint32_t b = a + 1;
#if defined(CORONA_MT_AVX2_COMPILED)
                if (c->use_avx2 && (end - b) >= 8u) {
                    const __m256 v_ax0 = _mm256_set1_ps(ax0);
                    const __m256 v_ax1 = _mm256_set1_ps(ax1);
                    const __m256 v_ay0 = _mm256_set1_ps(ay0);
                    const __m256 v_ay1 = _mm256_set1_ps(ay1);
                    const __m256 v_az0 = _mm256_set1_ps(az0);
                    const __m256 v_az1 = _mm256_set1_ps(az1);

                    for (; b + 8u <= end; b += 8u) {
                        const __m256 bx0 = _mm256_loadu_ps(&bp->s_min_x_[b]);
                        const __m256 bx1 = _mm256_loadu_ps(&bp->s_max_x_[b]);
                        __m256 m = _mm256_and_ps(_mm256_cmp_ps(v_ax0, bx1, _CMP_LE_OQ),
                                                 _mm256_cmp_ps(v_ax1, bx0, _CMP_GE_OQ));
                        if (_mm256_movemask_ps(m) == 0) continue;

                        const __m256 by0 = _mm256_loadu_ps(&bp->s_min_y_[b]);
                        const __m256 by1 = _mm256_loadu_ps(&bp->s_max_y_[b]);
                        m = _mm256_and_ps(m, _mm256_cmp_ps(v_ay0, by1, _CMP_LE_OQ));
                        m = _mm256_and_ps(m, _mm256_cmp_ps(v_ay1, by0, _CMP_GE_OQ));
                        if (_mm256_movemask_ps(m) == 0) continue;

                        const __m256 bz0 = _mm256_loadu_ps(&bp->s_min_z_[b]);
                        const __m256 bz1 = _mm256_loadu_ps(&bp->s_max_z_[b]);
                        m = _mm256_and_ps(m, _mm256_cmp_ps(v_az0, bz1, _CMP_LE_OQ));
                        m = _mm256_and_ps(m, _mm256_cmp_ps(v_az1, bz0, _CMP_GE_OQ));
                        int mask = _mm256_movemask_ps(m);
                        while (mask != 0) {
                            unsigned long lane = 0;
                            _BitScanForward(&lane, static_cast<unsigned long>(mask));
                            mask &= (mask - 1);
                            const uint32_t j = b + static_cast<uint32_t>(lane);
                            // Canonical overlap cell rule: emit pair ONLY in its unique top-left shared cell!
                            const uint16_t max_cx0 = (cx0_a >= bp->s_cx0_[j]) ? cx0_a : bp->s_cx0_[j];
                            const uint16_t max_cy0 = (cy0_a >= bp->s_cy0_[j]) ? cy0_a : bp->s_cy0_[j];
                            if (max_cx0 != cell_x || max_cy0 != cell_y) continue;
                            const uint32_t id_b = bp->s_id_[j];
                            if (id_a == id_b) continue;
                            if (!aabb_mask_compatible(self_a, ign_a, bp->s_mask_self_[j], bp->s_mask_ignore_[j])) continue;
                            const uint32_t orig_b = bp->s_orig_idx_[j];
                            if (id_a < id_b) {
                                dst.push_back({orig_a, orig_b, id_a, id_b});
                            } else {
                                dst.push_back({orig_b, orig_a, id_b, id_a});
                            }
                            if (cap != 0 && ++emitted_for_a >= cap) {
                                ++local_capped;
                                goto next_entry_a;
                            }
                        }
                    }
                }
#endif
                for (; b < end; ++b) {
                    if (!aabb_overlap_3d(ax0, ax1, ay0, ay1, az0, az1,
                                         bp->s_min_x_[b], bp->s_max_x_[b], bp->s_min_y_[b], bp->s_max_y_[b],
                                         bp->s_min_z_[b], bp->s_max_z_[b])) {
                        continue;
                    }
                    const uint16_t max_cx0 = (cx0_a >= bp->s_cx0_[b]) ? cx0_a : bp->s_cx0_[b];
                    const uint16_t max_cy0 = (cy0_a >= bp->s_cy0_[b]) ? cy0_a : bp->s_cy0_[b];
                    if (max_cx0 != cell_x || max_cy0 != cell_y) continue;
                    const uint32_t id_b = bp->s_id_[b];
                    if (id_a == id_b) continue;
                    if (!aabb_mask_compatible(self_a, ign_a, bp->s_mask_self_[b], bp->s_mask_ignore_[b])) continue;
                    const uint32_t orig_b = bp->s_orig_idx_[b];
                    if (id_a < id_b) {
                        dst.push_back({orig_a, orig_b, id_a, id_b});
                    } else {
                        dst.push_back({orig_b, orig_a, id_b, id_a});
                    }
                    if (cap != 0 && ++emitted_for_a >= cap) {
                        ++local_capped;
                        break;
                    }
                }
            next_entry_a:;
            }
        }
        if (local_capped > 0) {
            c->capped_events.fetch_add(local_capped, std::memory_order_relaxed);
        }
    };

    if (jobs && jobs->worker_count() > 0 && n >= 256u) {
        jobs->parallel_for(kGridCells, 256u, cell_worker_fn, &ctx);
    } else {
        base::PersistentArena dummy;
        cell_worker_fn(0, 0, kGridCells, dummy, &ctx);
    }
    const uint64_t capped_total = ctx.capped_events.load(std::memory_order_relaxed);
    if (capped_total > 0) {
        base::CapacityLedger::instance().record_fallback(base::FallbackEvent::CollisionPairOverflow, capped_total);
    }

    // 4. Test oversized/large entries (if any) against all entries
    if (large_n > 0) {
        auto& dst = worker_bufs_[0].pairs;
        for (uint32_t li = 0; li < large_n; ++li) {
            const uint32_t a = large_entries_[li];
            const uint32_t id_a = id_[a];
            for (uint32_t b = 0; b < n; ++b) {
                if (b == a) continue;
                const uint32_t id_b = id_[b];
                if (id_a == id_b) continue;
                if (!aabb_mask_compatible(mask_self_[a], mask_ignore_[a], mask_self_[b], mask_ignore_[b])) continue;
                if (aabb_overlap_3d(min_x_[a], max_x_[a], min_y_[a], max_y_[a], min_z_[a], max_z_[a],
                                    min_x_[b], max_x_[b], min_y_[b], max_y_[b], min_z_[b], max_z_[b])) {
                    if (id_a < id_b) dst.push_back({a, b, id_a, id_b});
                    else dst.push_back({b, a, id_b, id_a});
                }
            }
        }
    }

    // 5. Merge + optional deterministic sort (canonical cell rule already prevents grid duplicates;
    //    only dedup if large_n > 0 or sort_output is requested)
    size_t total_pairs = 0;
    for (uint32_t w = 0; w < num_bufs; ++w) total_pairs += worker_bufs_[w].pairs.size();
    out_pairs.reserve(total_pairs);
    for (uint32_t w = 0; w < num_bufs; ++w) {
        const auto& wp = worker_bufs_[w].pairs;
        out_pairs.insert(out_pairs.end(), wp.begin(), wp.end());
    }
    if (sort_output || large_n > 0) {
        std::sort(out_pairs.begin(), out_pairs.end(), [](const AabbPair& lhs, const AabbPair& rhs) noexcept {
            if (lhs.id_a != rhs.id_a) return lhs.id_a < rhs.id_a;
            return lhs.id_b < rhs.id_b;
        });
        out_pairs.erase(std::unique(out_pairs.begin(), out_pairs.end(),
            [](const AabbPair& lhs, const AabbPair& rhs) noexcept {
                return lhs.id_a == rhs.id_a && lhs.id_b == rhs.id_b;
            }), out_pairs.end());
    }
}

void ParallelAabbBroadphase::detect_pairs_reference(std::vector<AabbPair>& out_pairs) const {
    out_pairs.clear();
    const uint32_t n = static_cast<uint32_t>(id_.size());
    for (uint32_t i = 0; i < n; ++i) {
        for (uint32_t j = i + 1; j < n; ++j) {
            if (!aabb_mask_compatible(mask_self_[i], mask_ignore_[i], mask_self_[j], mask_ignore_[j])) continue;
            if (aabb_overlap_3d(min_x_[i], max_x_[i], min_y_[i], max_y_[i], min_z_[i], max_z_[i],
                                min_x_[j], max_x_[j], min_y_[j], max_y_[j], min_z_[j], max_z_[j])) {
                if (id_[i] < id_[j]) out_pairs.push_back({i, j, id_[i], id_[j]});
                else out_pairs.push_back({j, i, id_[j], id_[i]});
            }
        }
    }
    std::sort(out_pairs.begin(), out_pairs.end(), [](const AabbPair& lhs, const AabbPair& rhs) noexcept {
        if (lhs.id_a != rhs.id_a) return lhs.id_a < rhs.id_a;
        return lhs.id_b < rhs.id_b;
    });
}

} // namespace corona::spatial

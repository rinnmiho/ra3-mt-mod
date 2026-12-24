#include "core/render_frame/point_light_grid.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

#if defined(_MSC_VER)
#include <intrin.h>
#endif
#if defined(__AVX2__) || defined(CORONA_MT_AVX2_COMPILED)
#include <immintrin.h>
#endif

namespace corona::render {

namespace {

bool detect_cpu_avx2() noexcept {
#if defined(_MSC_VER) && (defined(_M_IX86) || defined(_M_X64))
    int regs[4]{};
    __cpuid(regs, 0);
    if (regs[0] < 7) return false;
    __cpuid(regs, 1);
    const bool osxsave = (regs[2] & (1 << 27)) != 0;
    const bool avx = (regs[2] & (1 << 28)) != 0;
    if (!osxsave || !avx) return false;
    const unsigned long long xcr0 = _xgetbv(0);
    if ((xcr0 & 0x6ull) != 0x6ull) return false;
    __cpuidex(regs, 7, 0);
    return (regs[1] & (1 << 5)) != 0;
#else
    return false;
#endif
}

inline uint32_t ctz_nonzero(uint32_t mask) noexcept {
#if defined(_MSC_VER)
    unsigned long idx = 0;
    _BitScanForward(&idx, mask);
    return static_cast<uint32_t>(idx);
#else
    return static_cast<uint32_t>(__builtin_ctz(mask));
#endif
}

inline void init_empty_soa_block(PointLightSoa8& blk) noexcept {
    for (int i = 0; i < 8; ++i) {
        blk.lx[i] = 0.0f;
        blk.ly[i] = 0.0f;
        blk.lz[i] = 0.0f;
        blk.r_out[i] = -1e30f; // Never overlaps any finite sphere or AABB
        blk.r_in[i] = 0.0f;
        blk.inv_span[i] = 0.0f;
        blk.avg_rgb[i] = 0.0f;
        blk.orig_idx[i] = 0u;
    }
}

inline void store_lane(PointLightSoa8& blk, int lane, uint32_t idx, const PointLight32& l) noexcept {
    blk.lx[lane] = l.x;
    blk.ly[lane] = l.y;
    blk.lz[lane] = l.z;
    blk.r_out[lane] = l.outer_r;
    blk.r_in[lane] = l.inner_r;
    const float span = l.outer_r - l.inner_r;
    blk.inv_span[lane] = (std::fabs(span) > 1e-7f) ? (1.0f / span) : 0.0f;
    blk.avg_rgb[lane] = (l.r + l.g + l.b) * 0.33333334f;
    blk.orig_idx[lane] = idx;
}

inline float score_from_soa(const PointLightSoa8& blk, int lane, float cx, float cy, float cz) noexcept {
    const float dx = blk.lx[lane] - cx;
    const float dy = blk.ly[lane] - cy;
    const float dz = blk.lz[lane] - cz;
    const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
    float att = 0.0f;
    if (blk.inv_span[lane] != 0.0f) {
        att = 1.0f - (dist - blk.r_in[lane]) * blk.inv_span[lane];
    } else {
        att = (dist <= blk.r_out[lane]) ? 1.0f : 0.0f;
    }
    if (att < 0.0f) att = 0.0f;
    else if (att > 1.0f) att = 1.0f;
    return att * att * blk.avg_rgb[lane];
}

// Top-K light accumulator with lazy score evaluation and zero-sqrt brightness upper-bound pruning.
struct TopKState {
    uint32_t max_k = 0;
    uint32_t count = 0;
    bool scores_ready = false;
    uint32_t min_slot = 0;
    float min_score = 0.0f;
    float cx = 0.0f, cy = 0.0f, cz = 0.0f;
    const PointLight32* base_ptr = nullptr;
    uint32_t indices[PointLightGrid::kMaxQueryLights]{};
    float scores[PointLightGrid::kMaxQueryLights]{};

    inline void accept_hit(const PointLightSoa8& blk, int lane) noexcept {
        const uint32_t idx = blk.orig_idx[lane];
        if (count < max_k) {
            indices[count++] = idx;
            return;
        }
        if (!scores_ready) {
            min_slot = 0;
            min_score = std::numeric_limits<float>::max();
            for (uint32_t i = 0; i < count; ++i) {
                const float s = PointLightGrid::compute_score(base_ptr[indices[i]], cx, cy, cz);
                scores[i] = s;
                if (s < min_score) {
                    min_score = s;
                    min_slot = i;
                }
            }
            scores_ready = true;
        }
        // Upper-bound early-out: attenuation in [0, 1] -> score <= avg_rgb (ZERO sqrt!)
        if (blk.avg_rgb[lane] <= min_score) {
            return;
        }
        const float cand_score = score_from_soa(blk, lane, cx, cy, cz);
        if (cand_score > min_score) {
            indices[min_slot] = idx;
            scores[min_slot] = cand_score;
            // Recompute min_slot / min_score across tiny K (typically 2..8)
            uint32_t best_min_slot = 0;
            float best_min = scores[0];
            for (uint32_t i = 1; i < count; ++i) {
                if (scores[i] < best_min) {
                    best_min = scores[i];
                    best_min_slot = i;
                }
            }
            min_slot = best_min_slot;
            min_score = best_min;
        }
    }

    inline uint32_t finalize_sorted(const PointLight32** out_ptrs) const noexcept {
        // Canonical index-order insertion sort (tiny K <= 50) preserves & maximizes FUN_009a0510 batching!
        uint32_t sorted[PointLightGrid::kMaxQueryLights];
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t v = indices[i];
            uint32_t j = i;
            while (j > 0 && sorted[j - 1] > v) {
                sorted[j] = sorted[j - 1];
                --j;
            }
            sorted[j] = v;
        }
        for (uint32_t i = 0; i < count; ++i) {
            out_ptrs[i] = base_ptr + sorted[i];
        }
        return count;
    }
};

#if defined(__AVX2__) || defined(CORONA_MT_AVX2_COMPILED)
inline void test_block_sphere_avx2(const PointLightSoa8& blk,
                                   __m256 vsx, __m256 vsy, __m256 vsz, __m256 vsr,
                                   TopKState& st) noexcept {
    const __m256 dx = _mm256_sub_ps(vsx, _mm256_load_ps(blk.lx));
    const __m256 dy = _mm256_sub_ps(vsy, _mm256_load_ps(blk.ly));
    const __m256 dz = _mm256_sub_ps(vsz, _mm256_load_ps(blk.lz));
    const __m256 d2 = _mm256_fmadd_ps(dz, dz, _mm256_fmadd_ps(dy, dy, _mm256_mul_ps(dx, dx)));
    const __m256 rout = _mm256_load_ps(blk.r_out);
    const __m256 rsum = _mm256_add_ps(vsr, rout);
    const __m256 rsum2 = _mm256_mul_ps(rsum, rsum);
    const __m256 valid = _mm256_cmp_ps(rout, _mm256_set1_ps(-1e20f), _CMP_GT_OQ);
    const __m256 hit = _mm256_and_ps(valid, _mm256_cmp_ps(d2, rsum2, _CMP_LE_OQ));
    uint32_t mask = static_cast<uint32_t>(_mm256_movemask_ps(hit));
    while (mask != 0u) {
        const uint32_t lane = ctz_nonzero(mask);
        mask &= (mask - 1u);
        st.accept_hit(blk, static_cast<int>(lane));
    }
}

inline void test_block_aabb_avx2(const PointLightSoa8& blk,
                                 __m256 vcx, __m256 vcy, __m256 vcz,
                                 __m256 vex, __m256 vey, __m256 vez,
                                 TopKState& st) noexcept {
    const __m256 sign_mask = _mm256_set1_ps(-0.0f);
    const __m256 dx = _mm256_andnot_ps(sign_mask, _mm256_sub_ps(vcx, _mm256_load_ps(blk.lx)));
    const __m256 dy = _mm256_andnot_ps(sign_mask, _mm256_sub_ps(vcy, _mm256_load_ps(blk.ly)));
    const __m256 dz = _mm256_andnot_ps(sign_mask, _mm256_sub_ps(vcz, _mm256_load_ps(blk.lz)));
    const __m256 rout = _mm256_load_ps(blk.r_out);
    const __m256 hx = _mm256_cmp_ps(dx, _mm256_add_ps(vex, rout), _CMP_LE_OQ);
    const __m256 hy = _mm256_cmp_ps(dy, _mm256_add_ps(vey, rout), _CMP_LE_OQ);
    const __m256 hz = _mm256_cmp_ps(dz, _mm256_add_ps(vez, rout), _CMP_LE_OQ);
    const __m256 hit = _mm256_and_ps(_mm256_and_ps(hx, hy), hz);
    uint32_t mask = static_cast<uint32_t>(_mm256_movemask_ps(hit));
    while (mask != 0u) {
        const uint32_t lane = ctz_nonzero(mask);
        mask &= (mask - 1u);
        st.accept_hit(blk, static_cast<int>(lane));
    }
}
#endif

inline void test_block_sphere_scalar(const PointLightSoa8& blk,
                                     float sx, float sy, float sz, float sr,
                                     TopKState& st) noexcept {
    for (int i = 0; i < 8; ++i) {
        if (blk.r_out[i] < -1e20f) continue;
        const float dx = sx - blk.lx[i];
        const float dy = sy - blk.ly[i];
        const float dz = sz - blk.lz[i];
        const float rs = sr + blk.r_out[i];
        if (dx * dx + dy * dy + dz * dz <= rs * rs) {
            st.accept_hit(blk, i);
        }
    }
}

inline void test_block_aabb_scalar(const PointLightSoa8& blk,
                                   float cx, float cy, float cz,
                                   float ex, float ey, float ez,
                                   TopKState& st) noexcept {
    for (int i = 0; i < 8; ++i) {
        const float r = blk.r_out[i];
        if (r < -1e20f) continue;
        if (std::fabs(cx - blk.lx[i]) <= ex + r &&
            std::fabs(cy - blk.ly[i]) <= ey + r &&
            std::fabs(cz - blk.lz[i]) <= ez + r) {
            st.accept_hit(blk, i);
        }
    }
}

} // namespace

inline int32_t PointLightGrid::coord_to_cell(float v) noexcept {
    return static_cast<int32_t>(std::floor(v * kInvCellSize));
}

PointLightGrid::PointLightGrid() noexcept
    : has_avx2_(detect_cpu_avx2()),
      add_cell_gen_(kCellCount, 0u),
      add_cell_head_(kCellCount, -1),
      soa_cell_gen_(kCellCount, 0u),
      soa_cell_span_(kCellCount),
      scratch_cell_counts_(kCellCount, 0u),
      scratch_cell_offsets_(kCellCount, 0u) {
    add_next_.reserve(2048u);
    add_cell_of_.reserve(2048u);
    soa_blocks_.reserve(1024u);
    large_blocks_.reserve(16u);
    scratch_active_cells_.reserve(512u);
    scratch_large_idx_.reserve(64u);
}

void PointLightGrid::reset() noexcept {
    ++add_gen_;
    if (add_gen_ == 0u) {
        std::fill(add_cell_gen_.begin(), add_cell_gen_.end(), 0u);
        add_gen_ = 1u;
    }
    add_next_.clear();
    add_cell_of_.clear();
    last_base_ = nullptr;
    last_count_ = 0;
    query_dirty_ = true;
}

void PointLightGrid::insert_add_node(uint32_t idx, float x, float y) noexcept {
    const uint32_t cell = hash_cell(coord_to_cell(x), coord_to_cell(y));
    if (add_cell_gen_[cell] != add_gen_) {
        add_cell_gen_[cell] = add_gen_;
        add_cell_head_[cell] = -1;
    }
    if (idx >= add_next_.size()) {
        add_next_.resize(idx + 1u, -1);
        add_cell_of_.resize(idx + 1u, 0u);
    }
    add_next_[idx] = add_cell_head_[cell];
    add_cell_head_[cell] = static_cast<int32_t>(idx);
    add_cell_of_[idx] = static_cast<uint16_t>(cell);
}

void PointLightGrid::remove_add_node(uint32_t idx, uint16_t old_cell) noexcept {
    if (add_cell_gen_[old_cell] != add_gen_) return;
    int32_t cur = add_cell_head_[old_cell];
    int32_t prev = -1;
    while (cur >= 0) {
        if (static_cast<uint32_t>(cur) == idx) {
            if (prev < 0) add_cell_head_[old_cell] = add_next_[idx];
            else add_next_[static_cast<uint32_t>(prev)] = add_next_[idx];
            add_next_[idx] = -1;
            return;
        }
        prev = cur;
        cur = add_next_[static_cast<uint32_t>(cur)];
    }
}

void PointLightGrid::sync_add_index(const PointLight32* lights, size_t count) noexcept {
    if (count == 0u) {
        if (last_count_ != 0u) reset();
        last_base_ = lights;
        return;
    }
    if (lights == last_base_ && count == last_count_) {
        return;
    }
    // Fast path: vector reallocated during append, or caller appended externally without removing
    if (count > last_count_ && last_count_ > 0u && add_next_.size() == last_count_) {
        for (size_t i = last_count_; i < count; ++i) {
            insert_add_node(static_cast<uint32_t>(i), lights[i].x, lights[i].y);
        }
        last_base_ = lights;
        last_count_ = count;
        query_dirty_ = true;
        return;
    }
    // Full rebuild (e.g. new frame cleared vector and rebuilt)
    reset();
    add_next_.resize(count, -1);
    add_cell_of_.resize(count, 0u);
    for (size_t i = 0; i < count; ++i) {
        insert_add_node(static_cast<uint32_t>(i), lights[i].x, lights[i].y);
    }
    last_base_ = lights;
    last_count_ = count;
    query_dirty_ = true;
}

float PointLightGrid::compute_score(const PointLight32& l, float cx, float cy, float cz) noexcept {
    const float dx = l.x - cx;
    const float dy = l.y - cy;
    const float dz = l.z - cz;
    const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
    const float span = l.outer_r - l.inner_r;
    float att = (std::fabs(span) > 1e-7f) ? (1.0f - (dist - l.inner_r) / span)
                                          : (dist <= l.outer_r ? 1.0f : 0.0f);
    if (att < 0.0f) att = 0.0f;
    else if (att > 1.0f) att = 1.0f;
    return att * att * (l.r + l.g + l.b) * 0.33333334f;
}

float PointLightGrid::compute_merge_metric(const PointLight32& a, const PointLight32& b) noexcept {
    const float r_a = a.outer_r;
    const float r_b = b.outer_r;
    const float avg_r = std::fabs((r_b - r_a) * 0.5f + r_a);
    const float dx = a.x - b.x;
    const float dy = a.y - b.y;
    const float dz = a.z - b.z;
    const float d2 = dx * dx + dy * dy + dz * dz;
    return (d2 / (avg_r * avg_r) +
            std::fabs(r_a - r_b) / avg_r +
            std::fabs(a.inner_r / r_a - b.inner_r / r_b)) * 5.0f;
}

int32_t PointLightGrid::find_merge_target(const PointLight32* lights, size_t count,
                                          const PointLight32& cand, float& out_metric) const noexcept {
    out_metric = std::numeric_limits<float>::max();
    if (count == 0u || !lights) return -1;

    // Mathematical bound: metric <= 1.0 requires |r_old - r_new|/avg_r <= 0.2 -> r_old <= 1.223*r_new,
    // and dist <= sqrt(0.2)*avg_r <= 0.497*r_new. Search +/- 0.52*|cand.outer_r| guarantees ZERO misses!
    const float r_new = cand.outer_r;
    const float search_r = 0.52f * std::fabs(r_new);
    const int32_t cx0 = coord_to_cell(cand.x - search_r);
    const int32_t cx1 = coord_to_cell(cand.x + search_r);
    const int32_t cy0 = coord_to_cell(cand.y - search_r);
    const int32_t cy1 = coord_to_cell(cand.y + search_r);

    const float cand_ratio = (std::fabs(r_new) > 1e-7f) ? (cand.inner_r / r_new) : 0.0f;
    float best_m = 1.00001f; // Only care about candidates that could satisfy <= 1.0f!
    int32_t best_idx = -1;

    auto eval_idx = [&](uint32_t i) noexcept {
        const PointLight32& l = lights[i];
        const float r_old = l.outer_r;
        const float avg_r = std::fabs((r_new - r_old) * 0.5f + r_old);
        const float dx = l.x - cand.x;
        const float dy = l.y - cand.y;
        const float dz = l.z - cand.z;
        const float d2 = dx * dx + dy * dy + dz * dz;
        const float avg_r2 = avg_r * avg_r;
        if (d2 > 0.20001f * avg_r2) return; // Fast-reject before ANY division!
        const float m = (d2 / avg_r2 +
                         std::fabs(r_old - r_new) / avg_r +
                         std::fabs(l.inner_r / r_old - cand_ratio)) * 5.0f;
        if (m < best_m || (m == best_m && best_idx >= 0 && static_cast<int32_t>(i) < best_idx)) {
            best_m = m;
            best_idx = static_cast<int32_t>(i);
        }
    };

    if (static_cast<uint32_t>(cx1 - cx0 + 1) >= kGridDim ||
        static_cast<uint32_t>(cy1 - cy0 + 1) >= kGridDim ||
        count <= 16u) {
        for (size_t i = 0; i < count; ++i) {
            eval_idx(static_cast<uint32_t>(i));
        }
    } else {
        for (int32_t cy = cy0; cy <= cy1; ++cy) {
            const uint32_t row_off = (static_cast<uint32_t>(cy) & kGridMask) << 6u;
            for (int32_t cx = cx0; cx <= cx1; ++cx) {
                const uint32_t cell = row_off | (static_cast<uint32_t>(cx) & kGridMask);
                if (add_cell_gen_[cell] != add_gen_) continue;
                int32_t cur = add_cell_head_[cell];
                while (cur >= 0) {
                    eval_idx(static_cast<uint32_t>(cur));
                    cur = add_next_[static_cast<uint32_t>(cur)];
                }
            }
        }
    }

    if (best_idx >= 0) {
        out_metric = best_m;
    }
    return best_idx;
}

void PointLightGrid::notify_added(uint32_t idx, const PointLight32& l,
                                  const PointLight32* new_base, size_t new_count) noexcept {
    insert_add_node(idx, l.x, l.y);
    last_base_ = new_base;
    last_count_ = new_count;
    query_dirty_ = true;
}

void PointLightGrid::notify_merged(uint32_t idx, const PointLight32& old_l, const PointLight32& new_l) noexcept {
    (void)old_l;
    if (idx < add_cell_of_.size()) {
        const uint16_t old_cell = add_cell_of_[idx];
        const uint16_t new_cell = static_cast<uint16_t>(hash_cell(coord_to_cell(new_l.x), coord_to_cell(new_l.y)));
        if (old_cell != new_cell) {
            remove_add_node(idx, old_cell);
            insert_add_node(idx, new_l.x, new_l.y);
        }
    }
    query_dirty_ = true;
}

void PointLightGrid::build_query_soa(const PointLight32* lights, size_t count) noexcept {
    ++soa_gen_;
    if (soa_gen_ == 0u) {
        std::fill(soa_cell_gen_.begin(), soa_cell_gen_.end(), 0u);
        soa_gen_ = 1u;
    }
    soa_blocks_.clear();
    large_blocks_.clear();
    scratch_active_cells_.clear();
    scratch_large_idx_.clear();
    max_norm_r_ = 0.0f;

    if (count == 0u || !lights) {
        query_dirty_ = false;
        return;
    }

    // Pass 1: count lights per cell & collect large-radius lights
    for (size_t i = 0; i < count; ++i) {
        const PointLight32& l = lights[i];
        if (l.outer_r > kLargeRadiusThreshold) {
            scratch_large_idx_.push_back(static_cast<uint32_t>(i));
            continue;
        }
        if (l.outer_r > max_norm_r_) max_norm_r_ = l.outer_r;
        const uint32_t cell = hash_cell(coord_to_cell(l.x), coord_to_cell(l.y));
        if (soa_cell_gen_[cell] != soa_gen_) {
            soa_cell_gen_[cell] = soa_gen_;
            scratch_cell_counts_[cell] = 1u;
            scratch_active_cells_.push_back(cell);
        } else {
            ++scratch_cell_counts_[cell];
        }
    }

    // Pass 2: assign contiguous 8-wide SoA block spans to each active cell
    uint32_t total_blocks = 0u;
    for (uint32_t cell : scratch_active_cells_) {
        const uint32_t cnt = scratch_cell_counts_[cell];
        const uint32_t nb = (cnt + 7u) >> 3u;
        soa_cell_span_[cell] = CellSpan{total_blocks, nb};
        scratch_cell_offsets_[cell] = 0u;
        total_blocks += nb;
    }
    soa_blocks_.resize(total_blocks);
    for (uint32_t b = 0; b < total_blocks; ++b) {
        init_empty_soa_block(soa_blocks_[b]);
    }

    // Pass 3: scatter normal lights into their cell's padded 8-wide SoA blocks
    for (size_t i = 0; i < count; ++i) {
        const PointLight32& l = lights[i];
        if (l.outer_r > kLargeRadiusThreshold) continue;
        const uint32_t cell = hash_cell(coord_to_cell(l.x), coord_to_cell(l.y));
        const uint32_t pos = scratch_cell_offsets_[cell]++;
        const uint32_t blk_idx = soa_cell_span_[cell].block_start + (pos >> 3u);
        store_lane(soa_blocks_[blk_idx], static_cast<int>(pos & 7u), static_cast<uint32_t>(i), l);
    }

    // Pack large-radius lights into 8-wide SoA blocks
    if (!scratch_large_idx_.empty()) {
        const uint32_t lnb = static_cast<uint32_t>((scratch_large_idx_.size() + 7u) >> 3u);
        large_blocks_.resize(lnb);
        for (uint32_t b = 0; b < lnb; ++b) {
            init_empty_soa_block(large_blocks_[b]);
        }
        for (size_t k = 0; k < scratch_large_idx_.size(); ++k) {
            const uint32_t orig = scratch_large_idx_[k];
            store_lane(large_blocks_[k >> 3u], static_cast<int>(k & 7u), orig, lights[orig]);
        }
    }

    last_base_ = lights;
    last_count_ = count;
    query_dirty_ = false;
}

void PointLightGrid::ensure_query_soa(const PointLight32* lights, size_t count) noexcept {
    if (query_dirty_ || lights != last_base_ || count != last_count_) {
        build_query_soa(lights, count);
    }
}

uint32_t PointLightGrid::query_sphere(const float sphere[4], const PointLight32* base_ptr, size_t count,
                                      uint32_t max_lights, const PointLight32** out_ptrs) noexcept {
    if (!sphere || !base_ptr || count == 0u || max_lights == 0u || !out_ptrs) return 0u;
    ensure_query_soa(base_ptr, count);

    TopKState st{};
    st.max_k = std::min(max_lights, kMaxQueryLights);
    st.cx = sphere[0];
    st.cy = sphere[1];
    st.cz = sphere[2];
    st.base_ptr = base_ptr;
    const float sr = sphere[3];

    const float search_r = sr + max_norm_r_;
    const int32_t cx0 = coord_to_cell(st.cx - search_r);
    const int32_t cx1 = coord_to_cell(st.cx + search_r);
    const int32_t cy0 = coord_to_cell(st.cy - search_r);
    const int32_t cy1 = coord_to_cell(st.cy + search_r);
    const bool full_scan = (static_cast<uint32_t>(cx1 - cx0 + 1) >= kGridDim) ||
                           (static_cast<uint32_t>(cy1 - cy0 + 1) >= kGridDim);

#if defined(__AVX2__) || defined(CORONA_MT_AVX2_COMPILED)
    if (has_avx2_) {
        const __m256 vsx = _mm256_set1_ps(st.cx);
        const __m256 vsy = _mm256_set1_ps(st.cy);
        const __m256 vsz = _mm256_set1_ps(st.cz);
        const __m256 vsr = _mm256_set1_ps(sr);
        if (full_scan) {
            for (const auto& blk : soa_blocks_) {
                test_block_sphere_avx2(blk, vsx, vsy, vsz, vsr, st);
            }
        } else {
            for (int32_t cy = cy0; cy <= cy1; ++cy) {
                const uint32_t row_off = (static_cast<uint32_t>(cy) & kGridMask) << 6u;
                for (int32_t cx = cx0; cx <= cx1; ++cx) {
                    const uint32_t cell = row_off | (static_cast<uint32_t>(cx) & kGridMask);
                    if (soa_cell_gen_[cell] != soa_gen_) continue;
                    const CellSpan sp = soa_cell_span_[cell];
                    for (uint32_t b = 0; b < sp.block_count; ++b) {
                        test_block_sphere_avx2(soa_blocks_[sp.block_start + b], vsx, vsy, vsz, vsr, st);
                    }
                }
            }
        }
        for (const auto& blk : large_blocks_) {
            test_block_sphere_avx2(blk, vsx, vsy, vsz, vsr, st);
        }
        return st.finalize_sorted(out_ptrs);
    }
#endif

    if (full_scan) {
        for (const auto& blk : soa_blocks_) {
            test_block_sphere_scalar(blk, st.cx, st.cy, st.cz, sr, st);
        }
    } else {
        for (int32_t cy = cy0; cy <= cy1; ++cy) {
            const uint32_t row_off = (static_cast<uint32_t>(cy) & kGridMask) << 6u;
            for (int32_t cx = cx0; cx <= cx1; ++cx) {
                const uint32_t cell = row_off | (static_cast<uint32_t>(cx) & kGridMask);
                if (soa_cell_gen_[cell] != soa_gen_) continue;
                const CellSpan sp = soa_cell_span_[cell];
                for (uint32_t b = 0; b < sp.block_count; ++b) {
                    test_block_sphere_scalar(soa_blocks_[sp.block_start + b], st.cx, st.cy, st.cz, sr, st);
                }
            }
        }
    }
    for (const auto& blk : large_blocks_) {
        test_block_sphere_scalar(blk, st.cx, st.cy, st.cz, sr, st);
    }
    return st.finalize_sorted(out_ptrs);
}

uint32_t PointLightGrid::query_aabb(const float aabb[6], const PointLight32* base_ptr, size_t count,
                                    uint32_t max_lights, const PointLight32** out_ptrs) noexcept {
    if (!aabb || !base_ptr || count == 0u || max_lights == 0u || !out_ptrs) return 0u;
    ensure_query_soa(base_ptr, count);

    TopKState st{};
    st.max_k = std::min(max_lights, kMaxQueryLights);
    st.cx = aabb[0];
    st.cy = aabb[1];
    st.cz = aabb[2];
    st.base_ptr = base_ptr;
    const float ex = aabb[3];
    const float ey = aabb[4];
    const float ez = aabb[5];

    const int32_t cx0 = coord_to_cell(st.cx - (ex + max_norm_r_));
    const int32_t cx1 = coord_to_cell(st.cx + (ex + max_norm_r_));
    const int32_t cy0 = coord_to_cell(st.cy - (ey + max_norm_r_));
    const int32_t cy1 = coord_to_cell(st.cy + (ey + max_norm_r_));
    const bool full_scan = (static_cast<uint32_t>(cx1 - cx0 + 1) >= kGridDim) ||
                           (static_cast<uint32_t>(cy1 - cy0 + 1) >= kGridDim);

#if defined(__AVX2__) || defined(CORONA_MT_AVX2_COMPILED)
    if (has_avx2_) {
        const __m256 vcx = _mm256_set1_ps(st.cx);
        const __m256 vcy = _mm256_set1_ps(st.cy);
        const __m256 vcz = _mm256_set1_ps(st.cz);
        const __m256 vex = _mm256_set1_ps(ex);
        const __m256 vey = _mm256_set1_ps(ey);
        const __m256 vez = _mm256_set1_ps(ez);
        if (full_scan) {
            for (const auto& blk : soa_blocks_) {
                test_block_aabb_avx2(blk, vcx, vcy, vcz, vex, vey, vez, st);
            }
        } else {
            for (int32_t cy = cy0; cy <= cy1; ++cy) {
                const uint32_t row_off = (static_cast<uint32_t>(cy) & kGridMask) << 6u;
                for (int32_t cx = cx0; cx <= cx1; ++cx) {
                    const uint32_t cell = row_off | (static_cast<uint32_t>(cx) & kGridMask);
                    if (soa_cell_gen_[cell] != soa_gen_) continue;
                    const CellSpan sp = soa_cell_span_[cell];
                    for (uint32_t b = 0; b < sp.block_count; ++b) {
                        test_block_aabb_avx2(soa_blocks_[sp.block_start + b], vcx, vcy, vcz, vex, vey, vez, st);
                    }
                }
            }
        }
        for (const auto& blk : large_blocks_) {
            test_block_aabb_avx2(blk, vcx, vcy, vcz, vex, vey, vez, st);
        }
        return st.finalize_sorted(out_ptrs);
    }
#endif

    if (full_scan) {
        for (const auto& blk : soa_blocks_) {
            test_block_aabb_scalar(blk, st.cx, st.cy, st.cz, ex, ey, ez, st);
        }
    } else {
        for (int32_t cy = cy0; cy <= cy1; ++cy) {
            const uint32_t row_off = (static_cast<uint32_t>(cy) & kGridMask) << 6u;
            for (int32_t cx = cx0; cx <= cx1; ++cx) {
                const uint32_t cell = row_off | (static_cast<uint32_t>(cx) & kGridMask);
                if (soa_cell_gen_[cell] != soa_gen_) continue;
                const CellSpan sp = soa_cell_span_[cell];
                for (uint32_t b = 0; b < sp.block_count; ++b) {
                    test_block_aabb_scalar(soa_blocks_[sp.block_start + b], st.cx, st.cy, st.cz, ex, ey, ez, st);
                }
            }
        }
    }
    for (const auto& blk : large_blocks_) {
        test_block_aabb_scalar(blk, st.cx, st.cy, st.cz, ex, ey, ez, st);
    }
    return st.finalize_sorted(out_ptrs);
}

} // namespace corona::render

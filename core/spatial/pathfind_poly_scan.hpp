#pragma once

#include <cstdint>
#include <immintrin.h>

namespace corona::spatial {

// Bit-exact integer scanline polygon rasterizer matching RA3 1.12 PathfindGrid::scanPolygonCells (0x0068E960).
// Calls `row_visitor(y, x_start, x_end)` once per scanline so callers can clamp [x_start..x_end] and hoist
// row offsets once per scanline instead of once per cell. Returns immediately when `row_visitor` returns true.
// Returns -1 on degenerate polygon (< 3 unique vertices or min_y == max_y), 0 otherwise (matches EA exactly).
template <typename RowVisitor>
inline int scan_polygon_rows_exact(int32_t* xs, int32_t* ys, int32_t n_verts, RowVisitor&& row_visitor) noexcept {
    // Step 1: Dedup consecutive identical vertices (exact match to 0x0068E984..0x0068E9CB)
    int32_t n = 1;
    if (n_verts > 1) {
        int32_t prev = 0;
        for (int32_t i = 1; i < n_verts; ++i) {
            if (xs[i] != xs[prev] || ys[i] != ys[prev]) {
                xs[n] = xs[i];
                ys[n] = ys[i];
                ++n;
                ++prev;
            }
        }
    }
    // Step 2: Trim trailing vertices equal to vertex 0 while n > 2 (exact match to 0x0068E9CB..0x0068EA03)
    while (n > 2 && xs[n - 1] == xs[0] && ys[n - 1] == ys[0]) {
        --n;
    }
    if (n < 3) return -1;

    // Step 3: Find top vertex (min y, tie-break min x) and max_y (exact match to 0x0068EA0C..0x0068EA86)
    int32_t top_idx = 0;
    int32_t max_y = 0; // Note: EA initializes max_y = 0 at 0x0068EA15 (since grid y >= 0)
    for (int32_t i = 1; i < n; ++i) {
        const int32_t yi = ys[i];
        const int32_t yt = ys[top_idx];
        if (yi < yt || (yi == yt && xs[i] < xs[top_idx])) {
            top_idx = i;
        }
        if (yi > max_y) {
            max_y = yi;
        }
    }
    int32_t cur_y = ys[top_idx];
    if (cur_y == max_y) return -1;

    // Step 4: Initialize left edge (stepping backward: top_idx -> prev) (0x0068EA87..0x0068EADF)
    int32_t left_next = (top_idx != 0) ? (top_idx - 1) : (n - 1);
    int32_t left_dy = ys[left_next] - cur_y;
    int32_t left_x_fp = 0;
    int32_t left_dx_fp = 0;
    if (left_dy > 0) {
        const int32_t x0 = xs[top_idx];
        left_dx_fp = ((xs[left_next] - x0) << 8) / left_dy;
        left_x_fp = (x0 << 8) + (left_dx_fp / 2);
    }
    int32_t left_idx = left_next;

    // Step 5: Skip horizontal top edges on right side (0x0068EAE1..0x0068EB04)
    int32_t right_cur = top_idx;
    for (;;) {
        const int32_t rn = (right_cur + 1 < n) ? (right_cur + 1) : 0;
        if (ys[right_cur] != ys[rn]) break;
        right_cur = rn;
    }

    // Step 6: Initialize right edge (stepping forward: right_cur -> next) (0x0068EB04..0x0068EB5B)
    int32_t right_next = (right_cur + 1 < n) ? (right_cur + 1) : 0;
    int32_t right_dy = ys[right_next] - ys[right_cur];
    int32_t right_x_fp = 0;
    int32_t right_dx_fp = 0;
    if (right_dy > 0) {
        const int32_t x0 = xs[right_cur];
        right_dx_fp = ((xs[right_next] - x0) << 8) / right_dy;
        right_x_fp = (x0 << 8) + (right_dx_fp / 2);
    }
    int32_t right_idx = right_next;

    // Step 7: Scanline loop cur_y .. max_y inclusive (0x0068EB5B..0x0068EE3F)
    while (cur_y <= max_y) {
        // Exact EA rounding: ((x_fp + 0x80) / 256) with C signed division toward zero (cdq; and edx, 0xFF; add; sar 8)
        const int32_t x_start = (left_x_fp + 0x80) / 256;
        const int32_t x_end   = (right_x_fp + 0x80) / 256;

        if (x_start <= x_end && row_visitor(cur_y, x_start, x_end)) {
            return 0; // Immediate bit-exact early exit!
        }

        ++cur_y;
        left_x_fp += left_dx_fp;
        --left_dy;
        if (left_dy == 0) {
            for (;;) {
                const int32_t ln = (left_idx != 0) ? (left_idx - 1) : (n - 1);
                const int32_t dy = ys[ln] - ys[left_idx];
                if (dy < 0) break;
                const int32_t x0 = xs[left_idx];
                left_dy = dy;
                if (dy > 0) {
                    left_dx_fp = ((xs[ln] - x0) << 8) / dy;
                    left_x_fp = (x0 << 8) + (left_dx_fp / 2);
                }
                left_idx = ln;
                if (dy != 0) break;
            }
        }

        right_x_fp += right_dx_fp;
        --right_dy;
        if (right_dy == 0) {
            for (;;) {
                const int32_t rn = (right_idx + 1 < n) ? (right_idx + 1) : 0;
                const int32_t dy = ys[rn] - ys[right_idx];
                if (dy < 0) break;
                const int32_t x0 = xs[right_idx];
                right_dy = dy;
                if (dy > 0) {
                    right_dx_fp = ((xs[rn] - x0) << 8) / dy;
                    right_x_fp = (x0 << 8) + (right_dx_fp / 2);
                }
                right_idx = rn;
                if (dy != 0) break;
            }
        }
    }
    return 0;
}

template <typename CellVisitor>
inline int scan_polygon_cells_exact(int32_t* xs, int32_t* ys, int32_t n_verts, CellVisitor&& visitor) noexcept {
    return scan_polygon_rows_exact(xs, ys, n_verts, [&](int32_t y, int32_t x_start, int32_t x_end) noexcept -> bool {
        for (int32_t x = x_start; x <= x_end; ++x) {
            if (visitor(x, y)) return true;
        }
        return false;
    });
}

// Fast bit-exact non-null bucket scanner for 32-bit pointer hash tables (e.g. CollisionManager 1,171 buckets).
// Preserves 100% identical bucket order while skipping empty runs in 4- or 8-pointer SIMD chunks.
inline uint32_t find_next_nonnull_u32(const uint32_t* buckets, uint32_t start, uint32_t count, bool use_avx2) noexcept {
    uint32_t i = start;
#if defined(CORONA_MT_AVX2_COMPILED)
    if (use_avx2) {
        const __m256i z = _mm256_setzero_si256();
        while (i + 8u <= count) {
            const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(buckets + i));
            const int eq_mask = _mm256_movemask_epi8(_mm256_cmpeq_epi32(v, z));
            if (eq_mask != -1) {
                const uint32_t non_zero_bytes = static_cast<uint32_t>(~eq_mask);
                unsigned long bit_idx = 0;
                _BitScanForward(&bit_idx, non_zero_bytes);
                return i + (bit_idx >> 2u);
            }
            i += 8u;
        }
    }
#else
    (void)use_avx2;
#endif
    const __m128i z4 = _mm_setzero_si128();
    while (i + 4u <= count) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(buckets + i));
        const int eq_mask = _mm_movemask_epi8(_mm_cmpeq_epi32(v, z4));
        if (eq_mask != 0xFFFF) {
            const uint32_t non_zero_bytes = static_cast<uint32_t>(~eq_mask) & 0xFFFFu;
            unsigned long bit_idx = 0;
            _BitScanForward(&bit_idx, non_zero_bytes);
            return i + (bit_idx >> 2u);
        }
        i += 4u;
    }
    while (i < count) {
        if (buckets[i] != 0u) return i;
        ++i;
    }
    return count;
}

} // namespace corona::spatial

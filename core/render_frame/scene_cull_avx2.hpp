#pragma once

#include <cstddef>
#include <cstdint>
#include <immintrin.h>

namespace corona::render {

// 16-byte frustum plane matching EA W3D FrustumClass ([frustum+0x1EC..0x1F0]).
struct FrustumPlane4 {
    float nx, ny, nz, d;
};
static_assert(sizeof(FrustumPlane4) == 16u, "FrustumPlane4 must be 16 bytes");

// Exact EA RenderObj sphere/transform offsets verified from 0x009B5FF0..0x009B60F6:
//   +0x30..+0x3C: row0 (m00, m01, m02, m03)
//   +0x40..+0x4C: row1 (m10, m11, m12, m13)
//   +0x50..+0x5C: row2 (m20, m21, m22, m23)
//   +0x60:        float vis_flag (skip if == 0.0f)
//   +0x64..+0x6C: local sphere center (lx, ly, lz)
//   +0x70:        float radius
inline bool cull_sphere_scalar(const uint8_t* obj,
                               const FrustumPlane4* planes,
                               size_t num_planes) noexcept {
    const float vis = *reinterpret_cast<const float*>(obj + 0x60u);
    if (vis == 0.0f) return false;

    const float lx = *reinterpret_cast<const float*>(obj + 0x64u);
    const float ly = *reinterpret_cast<const float*>(obj + 0x68u);
    const float lz = *reinterpret_cast<const float*>(obj + 0x6Cu);
    const float r  = *reinterpret_cast<const float*>(obj + 0x70u);

    const auto* m = reinterpret_cast<const float*>(obj + 0x30u);
    const float wx = m[0] * lx + m[1] * ly + m[2] * lz + m[3];
    const float wy = m[4] * lx + m[5] * ly + m[6] * lz + m[7];
    const float wz = m[8] * lx + m[9] * ly + m[10] * lz + m[11];

    for (size_t p = 0; p < num_planes; ++p) {
        const float dist = planes[p].nx * wx + planes[p].ny * wy + planes[p].nz * wz - planes[p].d;
        // Exact EA comiss + ja: culled iff dist > r (not NaN)
        if (dist > r) return false;
    }
    return true;
}

// Tests 8 RenderObj* objects simultaneously against all frustum planes using AVX2.
// Returns an 8-bit mask where bit k == 1 iff objs[k] is visible.
inline uint32_t cull_spheres_8_avx2(const uint8_t* const objs[8],
                                    const FrustumPlane4* planes,
                                    size_t num_planes) noexcept {
    alignas(32) float vis_a[8];
    alignas(32) float wx_a[8];
    alignas(32) float wy_a[8];
    alignas(32) float wz_a[8];
    alignas(32) float rad_a[8];

    // Prefetch next cache lines & compute 3x4 transforms using SSE horizontal/FMA per object
    for (int k = 0; k < 8; ++k) {
        const uint8_t* o = objs[k];
        const float vis = *reinterpret_cast<const float*>(o + 0x60u);
        vis_a[k] = vis;
        if (vis == 0.0f) {
            wx_a[k] = wy_a[k] = wz_a[k] = rad_a[k] = 0.0f;
            continue;
        }
        const auto* m = reinterpret_cast<const float*>(o + 0x30u);
        const float lx = *reinterpret_cast<const float*>(o + 0x64u);
        const float ly = *reinterpret_cast<const float*>(o + 0x68u);
        const float lz = *reinterpret_cast<const float*>(o + 0x6Cu);
        rad_a[k] = *reinterpret_cast<const float*>(o + 0x70u);

        // SSE column broadcast: m_col0*lx + m_col1*ly + m_col2*lz + m_col3
        wx_a[k] = m[0] * lx + m[1] * ly + m[2] * lz + m[3];
        wy_a[k] = m[4] * lx + m[5] * ly + m[6] * lz + m[7];
        wz_a[k] = m[8] * lx + m[9] * ly + m[10] * lz + m[11];
    }

    const __m256 v_zero = _mm256_setzero_ps();
    // Alive mask: bit is 1 iff vis != 0.0f (exact match to ucomiss + jnp; NaN is treated as != 0.0f!)
    __m256 alive = _mm256_cmp_ps(_mm256_load_ps(vis_a), v_zero, _CMP_NEQ_UQ);
    if (_mm256_movemask_ps(alive) == 0) return 0u;

    const __m256 wx  = _mm256_load_ps(wx_a);
    const __m256 wy  = _mm256_load_ps(wy_a);
    const __m256 wz  = _mm256_load_ps(wz_a);
    const __m256 rad = _mm256_load_ps(rad_a);

    for (size_t p = 0; p < num_planes; ++p) {
        const __m256 nx = _mm256_broadcast_ss(&planes[p].nx);
        const __m256 ny = _mm256_broadcast_ss(&planes[p].ny);
        const __m256 nz = _mm256_broadcast_ss(&planes[p].nz);
        const __m256 d  = _mm256_broadcast_ss(&planes[p].d);

        __m256 dist = _mm256_mul_ps(nx, wx);
        dist = _mm256_add_ps(dist, _mm256_mul_ps(ny, wy));
        dist = _mm256_add_ps(dist, _mm256_mul_ps(nz, wz));
        dist = _mm256_sub_ps(dist, d);

        // Culled iff ordered greater-than (dist > rad); keep iff !(dist > rad) == _CMP_NGT_UQ
        const __m256 keep = _mm256_cmp_ps(dist, rad, _CMP_NGT_UQ);
        alive = _mm256_and_ps(alive, keep);
        if (_mm256_movemask_ps(alive) == 0) return 0u;
    }

    return static_cast<uint32_t>(_mm256_movemask_ps(alive));
}

// Exact bit-for-bit AVX2 replacement for EA 0x0099E5AD..0x0099E600 bone palette gather-copy.
// Copies `count` 32-byte bone blocks from `bone_base + indices[i] * 72 + 0x24` into `dst + i * 32`.
inline void copy_bone_palette_avx2(const uint8_t* bone_base,
                                   const uint16_t* indices,
                                   size_t count,
                                   uint8_t* dst) noexcept {
    for (size_t i = 0; i < count; ++i) {
        const size_t idx = static_cast<size_t>(indices[i]);
        const float* src = reinterpret_cast<const float*>(bone_base + idx * 72u + 0x24u);
        float* out = reinterpret_cast<float*>(dst + i * 32u);
        _mm256_storeu_ps(out, _mm256_loadu_ps(src));
    }
}

} // namespace corona::render

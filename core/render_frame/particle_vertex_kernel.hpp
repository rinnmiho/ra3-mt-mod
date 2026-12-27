#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <immintrin.h>

namespace corona::render {

// Compact 36-byte descriptor for a visible DefaultDraw sprite particle.
struct DefaultParticleDesc {
    float x, y, z;
    float rot;
    float size;
    float r, g, b, a;
};

// Exact 20-byte EA eastl::deque<StreakPoint> element (0x006BDE60).
struct StreakPointRaw {
    float x, y, z;
    float width;
    uint32_t color;
};
static_assert(sizeof(StreakPointRaw) == 20u, "EA StreakPoint must be 20 bytes");

// Exact 24-byte EA streak vertex output written to dynamic VB (0x006BE28C..0x006BE374).
struct StreakVertOut {
    float x, y, z;
    uint32_t color;
    float u, v;
};
static_assert(sizeof(StreakVertOut) == 24u, "EA StreakVertOut must be 24 bytes");

// Bit-exact match to EA 0x006B8850 (AABB center+extents vs sphere radius).
// aabb = {cx, cy, cz, ex, ey, ez}
inline bool aabb_sphere_visible(const float aabb[6], const float pos[3], float radius) noexcept {
    if (std::fabs(pos[0] - aabb[0]) > aabb[3] + radius) return false;
    if (std::fabs(pos[1] - aabb[1]) > aabb[4] + radius) return false;
    if (std::fabs(pos[2] - aabb[2]) > aabb[5] + radius) return false;
    return true;
}

// Expands N DefaultParticleDesc items into N*4 exact 40-byte EA particle vertices (N*160 bytes).
// Layout per vertex (10 floats): [x, y, z, corner_f, rot, size, r, g, b, a]
inline void expand_default_quads_sse(const DefaultParticleDesc* src, size_t count, float* dst) noexcept {
    const __m128 kCorner0 = _mm_set_ps(0.0f, 0.0f, 0.0f, 0.0f);
    const __m128 kCorner1 = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
    const __m128 kCorner2 = _mm_set_ps(2.0f, 0.0f, 0.0f, 0.0f);
    const __m128 kCorner3 = _mm_set_ps(3.0f, 0.0f, 0.0f, 0.0f);
    const __m128 kMaskXYZ = _mm_castsi128_ps(_mm_set_epi32(0, -1, -1, -1));

    for (size_t i = 0; i < count; ++i) {
        const DefaultParticleDesc& p = src[i];
        // Load [x, y, z, rot] and clear lane 3 to insert corner_f cleanly.
        const __m128 base_xyz = _mm_and_ps(_mm_loadu_ps(&p.x), kMaskXYZ);
        const __m128 v_tail0  = _mm_set_ps(p.g, p.r, p.size, p.rot); // [rot, size, r, g]
        const float  b_val    = p.b;
        const float  a_val    = p.a;

        const __m128 c0 = _mm_or_ps(base_xyz, kCorner0);
        const __m128 c1 = _mm_or_ps(base_xyz, kCorner1);
        const __m128 c2 = _mm_or_ps(base_xyz, kCorner2);
        const __m128 c3 = _mm_or_ps(base_xyz, kCorner3);

        // Vertex 0 (bytes 0..39)
        _mm_storeu_ps(dst + 0, c0);
        _mm_storeu_ps(dst + 4, v_tail0);
        dst[8] = b_val;
        dst[9] = a_val;

        // Vertex 1 (bytes 40..79)
        _mm_storeu_ps(dst + 10, c1);
        _mm_storeu_ps(dst + 14, v_tail0);
        dst[18] = b_val;
        dst[19] = a_val;

        // Vertex 2 (bytes 80..119)
        _mm_storeu_ps(dst + 20, c2);
        _mm_storeu_ps(dst + 24, v_tail0);
        dst[28] = b_val;
        dst[29] = a_val;

        // Vertex 3 (bytes 120..159)
        _mm_storeu_ps(dst + 30, c3);
        _mm_storeu_ps(dst + 34, v_tail0);
        dst[38] = b_val;
        dst[39] = a_val;

        dst += 40;
    }
}

// Fast zero-division ribbon builder matching EA 0x006BDE60 (FXParticleStreakDraw::emitRibbons).
// Walks eastl::deque 8-element contiguous chunks directly instead of computing imul/cdq/sar per point,
// uses SSE sqrtss instead of x87 fsqrt/fdivr, and precomputes 1/(count-1) outside the loop.
inline void build_streak_ribbon_sse(const StreakPointRaw* const* map_start,
                                    intptr_t chunk_idx,
                                    int elem_idx,
                                    int count,
                                    const float cam_pos[3],
                                    float u_offset,
                                    float u_width,
                                    float v_offset,
                                    float v_scale,
                                    StreakVertOut* out_verts,
                                    uint16_t* out_indices,
                                    uint16_t base_vert) noexcept {
    if (count < 2) return;

    constexpr float kLenSqEps = 0.0001f; // Exact EA constant 0x00C18F80
    const float cam_x = cam_pos[0];
    const float cam_y = cam_pos[1];
    const float cam_z = cam_pos[2];
    const float u_right = u_offset + u_width;
    const float v_step = v_scale / static_cast<float>(count - 1);

    // Direct deque chunk walker: each chunk holds 8 StreakPointRaw elements.
    const StreakPointRaw* cur_chunk = map_start[chunk_idx];
    const StreakPointRaw* cur_ptr = cur_chunk + elem_idx;
    const StreakPointRaw* prev_ptr = cur_ptr;

    intptr_t next_chunk_idx = chunk_idx;
    int next_elem_idx = elem_idx + 1;
    if (next_elem_idx >= 8) {
        next_elem_idx = 0;
        ++next_chunk_idx;
    }
    const StreakPointRaw* next_chunk = (count > 1) ? map_start[next_chunk_idx] : cur_chunk;

    const int last_i = count - 1;
    int rev = last_i;

    for (int i = 0; i < count; ++i, --rev) {
        const float px = cur_ptr->x;
        const float py = cur_ptr->y;
        const float pz = cur_ptr->z;
        const float half_w = cur_ptr->width * 0.5f;
        const uint32_t col = cur_ptr->color;

        float tx, ty, tz;
        const StreakPointRaw* next_ptr = nullptr;
        if (i != last_i) {
            next_ptr = next_chunk + next_elem_idx;
            tx = next_ptr->x - px;
            ty = next_ptr->y - py;
            tz = next_ptr->z - pz;
        } else {
            // Exact EA 0x006BE0B2: tangent = -(prev - cur) = cur - prev
            tx = -(prev_ptr->x - px);
            ty = -(prev_ptr->y - py);
            tz = -(prev_ptr->z - pz);
        }

        // Exact EA 0x006BE139..0x006BE189:
        // to_cam = cur - cam_pos
        // side = cross(tangent, to_cam)
        //   side.x = ty * (pz - cam_z) - tz * (py - cam_y)   (wait: check exact sign in 0x006BE153..0x006BE186!)
        //   0x006BE139: xmm2 = py - cam_y; xmm1 = pz - cam_z; xmm4 = px - cam_x
        //   0x006BE153: xmm0 = tz * (py - cam_y) - ty * (pz - cam_z)
        //   0x006BE176: xmm3 = ty * (px - cam_x) - tx * (py - cam_y)
        //   0x006BE182: xmm1 = tx * (pz - cam_z) - tz * (px - cam_x)
        const float vx = px - cam_x;
        const float vy = py - cam_y;
        const float vz = pz - cam_z;

        float sx = tz * vy - ty * vz; // xmm0
        float sy = tx * vz - tz * vx; // xmm1
        float sz = ty * vx - tx * vy; // xmm3

        const float len_sq = sz * sz + sy * sy + sx * sx;
        if (len_sq > kLenSqEps) {
            const float inv_len = 1.0f / _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(len_sq)));
            sx *= inv_len;
            sy *= inv_len;
            sz *= inv_len;
        }

        sx *= half_w;
        sy *= half_w;
        sz *= half_w;

        const float v_coord = static_cast<float>(rev) * v_step + v_offset;

        out_verts[0].x = px + sx;
        out_verts[0].y = py + sy;
        out_verts[0].z = pz + sz;
        out_verts[0].color = col;
        out_verts[0].u = u_offset;
        out_verts[0].v = v_coord;

        out_verts[1].x = px - sx;
        out_verts[1].y = py - sy;
        out_verts[1].z = pz - sz;
        out_verts[1].color = col;
        out_verts[1].u = u_right;
        out_verts[1].v = v_coord;
        out_verts += 2;

        if (i != last_i) {
            prev_ptr = cur_ptr;
            cur_ptr = next_ptr;
            if (++next_elem_idx >= 8) {
                next_elem_idx = 0;
                ++next_chunk_idx;
                if (i + 1 < last_i) {
                    next_chunk = map_start[next_chunk_idx];
                }
            }
        }
    }

    // Exact EA index pattern (0x006BE3AD..0x006BE3F6):
    // For each segment s in [0, count - 1): base = base_vert + 2*s
    // tris: (base, base+1, base+2), (base+2, base+1, base+3)
    uint16_t v = base_vert;
    for (int s = 0; s < last_i; ++s) {
        out_indices[0] = v;
        out_indices[1] = static_cast<uint16_t>(v + 1u);
        out_indices[2] = static_cast<uint16_t>(v + 2u);
        out_indices[3] = static_cast<uint16_t>(v + 2u);
        out_indices[4] = static_cast<uint16_t>(v + 1u);
        out_indices[5] = static_cast<uint16_t>(v + 3u);
        out_indices += 6;
        v = static_cast<uint16_t>(v + 2u);
    }
}

} // namespace corona::render

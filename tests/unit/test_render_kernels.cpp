#include "core/base/mouse_move_coalescer.hpp"
#include "core/spatial/pathfind_poly_scan.hpp"
#include "core/render_frame/flat_ptr_map.hpp"
#include "core/render_frame/particle_vertex_kernel.hpp"
#include "core/render_frame/scene_cull_avx2.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <random>
#include <unordered_map>
#include <vector>

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);       \
            std::exit(1);                                                                \
        }                                                                                \
    } while (0)

namespace {

void test_default_quad_expansion_parity() {
    using namespace corona::render;
    constexpr size_t kN = 137u;
    std::vector<DefaultParticleDesc> src(kN);
    std::mt19937 rng(12345u);
    std::uniform_real_distribution<float> dist(-500.0f, 500.0f);

    for (size_t i = 0; i < kN; ++i) {
        src[i] = DefaultParticleDesc{
            dist(rng), dist(rng), dist(rng),
            dist(rng), std::fabs(dist(rng)) + 0.1f,
            dist(rng), dist(rng), dist(rng), dist(rng)
        };
    }

    std::vector<float> dst(kN * 40u, -999.0f);
    expand_default_quads_sse(src.data(), kN, dst.data());

    for (size_t i = 0; i < kN; ++i) {
        const auto& p = src[i];
        for (int c = 0; c < 4; ++c) {
            const float* v = dst.data() + i * 40u + static_cast<size_t>(c) * 10u;
            CHECK(v[0] == p.x);
            CHECK(v[1] == p.y);
            CHECK(v[2] == p.z);
            CHECK(v[3] == static_cast<float>(c));
            CHECK(v[4] == p.rot);
            CHECK(v[5] == p.size);
            CHECK(v[6] == p.r);
            CHECK(v[7] == p.g);
            CHECK(v[8] == p.b);
            CHECK(v[9] == p.a);
        }
    }

    const float aabb[6] = {100.0f, 200.0f, 50.0f, 10.0f, 20.0f, 5.0f};
    const float p_in[3] = {112.0f, 218.0f, 53.0f};
    const float p_out[3] = {125.0f, 200.0f, 50.0f};
    CHECK(aabb_sphere_visible(aabb, p_in, 2.5f));
    CHECK(!aabb_sphere_visible(aabb, p_out, 2.5f));
    std::printf("  [PASS] DefaultParticle SSE quad expansion & AABB parity (%zu quads)\n", kN);
}

void test_streak_ribbon_deque_parity() {
    using namespace corona::render;
    std::mt19937 rng(77777u);
    std::uniform_real_distribution<float> dist(-200.0f, 200.0f);

    // Build an 8-element-per-chunk eastl::deque with non-zero starting element offset (5) spanning 4 chunks!
    constexpr int kChunks = 5;
    StreakPointRaw chunks[kChunks][8]{};
    const StreakPointRaw* map_arr[kChunks];
    for (int c = 0; c < kChunks; ++c) map_arr[c] = chunks[c];

    constexpr int kStartElem = 5;
    constexpr int kCount = 23; // crosses 3 chunk boundaries!
    std::vector<StreakPointRaw> flat(kCount);
    for (int i = 0; i < kCount; ++i) {
        StreakPointRaw pt{
            static_cast<float>(i) * 10.0f + dist(rng) * 0.1f,
            std::sin(static_cast<float>(i) * 0.3f) * 25.0f,
            50.0f + static_cast<float>(i) * 2.0f,
            4.0f + static_cast<float>(i % 5),
            0xFF000000u | (static_cast<uint32_t>(i) * 0x010203u)
        };
        flat[i] = pt;
        const int linear = kStartElem + i;
        chunks[linear / 8][linear % 8] = pt;
    }

    const float cam[3] = {120.0f, -80.0f, 300.0f};
    const float u_off = 0.25f, u_w = 0.5f, v_off = 0.125f, v_sc = 2.0f;
    const uint16_t base_v = 40u;

    std::vector<StreakVertOut> fast_v(static_cast<size_t>(kCount) * 2u);
    std::vector<uint16_t> fast_i(static_cast<size_t>(kCount - 1) * 6u);
    build_streak_ribbon_sse(map_arr, 0, kStartElem, kCount, cam, u_off, u_w, v_off, v_sc,
                            fast_v.data(), fast_i.data(), base_v);

    // Exact EA scalar reference (0x006BDFC9..0x006BE3F6)
    for (int i = 0; i < kCount; ++i) {
        const auto& c = flat[i];
        float tx, ty, tz;
        if (i != kCount - 1) {
            tx = flat[i + 1].x - c.x;
            ty = flat[i + 1].y - c.y;
            tz = flat[i + 1].z - c.z;
        } else {
            tx = -(flat[i - 1].x - c.x);
            ty = -(flat[i - 1].y - c.y);
            tz = -(flat[i - 1].z - c.z);
        }
        const float vx = c.x - cam[0], vy = c.y - cam[1], vz = c.z - cam[2];
        float sx = tz * vy - ty * vz;
        float sy = tx * vz - tz * vx;
        float sz = ty * vx - tx * vy;
        const float lsq = sz * sz + sy * sy + sx * sx;
        if (lsq > 0.0001f) {
            const float inv = 1.0f / std::sqrt(lsq);
            sx *= inv; sy *= inv; sz *= inv;
        }
        const float hw = c.width * 0.5f;
        sx *= hw; sy *= hw; sz *= hw;
        const float vc = (static_cast<float>(kCount - 1 - i) / static_cast<float>(kCount - 1)) * v_sc + v_off;

        const auto& v0 = fast_v[static_cast<size_t>(i) * 2u + 0u];
        const auto& v1 = fast_v[static_cast<size_t>(i) * 2u + 1u];
        CHECK(std::fabs(v0.x - (c.x + sx)) < 1e-4f);
        CHECK(std::fabs(v0.y - (c.y + sy)) < 1e-4f);
        CHECK(std::fabs(v0.z - (c.z + sz)) < 1e-4f);
        CHECK(v0.color == c.color);
        CHECK(std::fabs(v0.u - u_off) < 1e-6f);
        CHECK(std::fabs(v0.v - vc) < 1e-5f);

        CHECK(std::fabs(v1.x - (c.x - sx)) < 1e-4f);
        CHECK(std::fabs(v1.y - (c.y - sy)) < 1e-4f);
        CHECK(std::fabs(v1.z - (c.z - sz)) < 1e-4f);
        CHECK(v1.color == c.color);
        CHECK(std::fabs(v1.u - (u_off + u_w)) < 1e-6f);
        CHECK(std::fabs(v1.v - vc) < 1e-5f);
    }

    for (int s = 0; s < kCount - 1; ++s) {
        const uint16_t b = static_cast<uint16_t>(base_v + s * 2);
        const uint16_t* idx = fast_i.data() + static_cast<size_t>(s) * 6u;
        CHECK(idx[0] == b && idx[1] == b + 1 && idx[2] == b + 2);
        CHECK(idx[3] == b + 2 && idx[4] == b + 1 && idx[5] == b + 3);
    }
    std::printf("  [PASS] StreakRibbon SSE deque chunk-walk parity (%d points across %d chunks)\n", kCount, kChunks);
}

void test_avx2_frustum_cull_and_bone_copy_parity() {
    using namespace corona::render;
    std::mt19937 rng(424242u);
    std::uniform_real_distribution<float> pos_d(-400.0f, 400.0f);
    std::uniform_real_distribution<float> mat_d(-1.5f, 1.5f);

    const FrustumPlane4 planes[6] = {
        { 1.0f,  0.0f,  0.0f, 180.0f},
        {-1.0f,  0.0f,  0.0f, 180.0f},
        { 0.0f,  1.0f,  0.0f, 180.0f},
        { 0.0f, -1.0f,  0.0f, 180.0f},
        { 0.0f,  0.0f,  1.0f, 250.0f},
        { 0.0f,  0.0f, -1.0f, 250.0f},
    };

    struct alignas(16) FakeRenderObj {
        uint8_t bytes[0x80];
    };

    constexpr size_t kObjs = 1024u;
    std::vector<FakeRenderObj> objs(kObjs);
    for (size_t i = 0; i < kObjs; ++i) {
        std::memset(objs[i].bytes, 0, sizeof(objs[i].bytes));
        auto* m = reinterpret_cast<float*>(objs[i].bytes + 0x30u);
        for (int k = 0; k < 12; ++k) m[k] = mat_d(rng);
        m[3] = pos_d(rng); m[7] = pos_d(rng); m[11] = pos_d(rng);
        // Include vis=0.0f, vis=1.0f, and NaN edge cases
        float vis = (i % 9u == 0u) ? 0.0f : ((i == 17u) ? std::numeric_limits<float>::quiet_NaN() : 1.0f);
        *reinterpret_cast<float*>(objs[i].bytes + 0x60u) = vis;
        *reinterpret_cast<float*>(objs[i].bytes + 0x64u) = pos_d(rng) * 0.05f;
        *reinterpret_cast<float*>(objs[i].bytes + 0x68u) = pos_d(rng) * 0.05f;
        *reinterpret_cast<float*>(objs[i].bytes + 0x6Cu) = pos_d(rng) * 0.05f;
        *reinterpret_cast<float*>(objs[i].bytes + 0x70u) = (i == 23u) ? std::numeric_limits<float>::quiet_NaN() : (5.0f + std::fabs(mat_d(rng)) * 20.0f);
    }

    size_t vis_total = 0u;
    for (size_t i = 0; i < kObjs; i += 8u) {
        const uint8_t* ptrs[8];
        uint32_t ref_mask = 0u;
        for (int k = 0; k < 8; ++k) {
            ptrs[k] = objs[i + static_cast<size_t>(k)].bytes;
            if (cull_sphere_scalar(ptrs[k], planes, 6u)) {
                ref_mask |= (1u << k);
                ++vis_total;
            }
        }
        const uint32_t avx_mask = cull_spheres_8_avx2(ptrs, planes, 6u);
        CHECK(avx_mask == ref_mask);
    }

    // Test AVX2 bone palette gather-copy (72-byte stride, +0x24 offset -> 32-byte contiguous out)
    constexpr size_t kTotalBones = 96u;
    constexpr size_t kUsedBones = 48u;
    std::vector<uint8_t> bone_mem(kTotalBones * 72u);
    for (size_t i = 0; i < bone_mem.size(); ++i) bone_mem[i] = static_cast<uint8_t>((i * 37u + 13u) & 0xFFu);
    uint16_t indices[kUsedBones];
    for (size_t i = 0; i < kUsedBones; ++i) indices[i] = static_cast<uint16_t>((i * 7u + 3u) % kTotalBones);

    std::vector<uint8_t> dst_avx(kUsedBones * 32u, 0u);
    copy_bone_palette_avx2(bone_mem.data(), indices, kUsedBones, dst_avx.data());
    for (size_t i = 0; i < kUsedBones; ++i) {
        const uint8_t* expect = bone_mem.data() + static_cast<size_t>(indices[i]) * 72u + 0x24u;
        CHECK(std::memcmp(dst_avx.data() + i * 32u, expect, 32u) == 0);
    }

    std::printf("  [PASS] AVX2 FrustumCull (%zu/%zu visible, bit-exact) & BonePalette gather (%zu bones)\n",
                vis_total, kObjs, kUsedBones);
}

void test_mouse_move_coalescer() {
    struct Ev { void* m; uint32_t msg; uint32_t wp; uint32_t lp; uint32_t ts; };
    std::vector<Ev> out;
    auto emit = [&](void* m, uint32_t msg, uint32_t wp, uint32_t lp, uint32_t ts) {
        out.push_back(Ev{m, msg, wp, lp, ts});
    };

    corona::base::MouseMoveCoalescer c;
    void* mouse = reinterpret_cast<void*>(0x12345678u);
    constexpr uint32_t kMove = 0x0200u, kLDown = 0x0201u, kLUp = 0x0202u, kRDown = 0x0204u, kRUp = 0x0205u;

    // 1) 8000Hz burst: 500 moves + right-click order inside one message pump
    c.enter_pump();
    for (uint32_t i = 0; i < 500u; ++i) {
        c.on_event(mouse, kMove, 0u, (i << 16u) | i, 1000u + i, emit);
    }
    CHECK(out.empty());
    c.on_event(mouse, kRDown, 2u, (499u << 16u) | 499u, 1500u, emit);
    c.on_event(mouse, kRUp, 0u, (499u << 16u) | 499u, 1505u, emit);
    c.leave_pump(emit);
    CHECK(out.size() == 3u);
    CHECK(out[0].msg == kMove && out[0].lp == ((499u << 16u) | 499u) && out[0].ts == 1499u);
    CHECK(out[1].msg == kRDown && out[2].msg == kRUp);

    // 2) Box-select drag: LDown -> 200 moves -> LUp -> 100 hover moves (flushed before Mouse::flushState)
    out.clear();
    c.enter_pump();
    c.on_event(mouse, kLDown, 1u, (10u << 16u) | 10u, 2000u, emit);
    for (uint32_t i = 1; i <= 200u; ++i) {
        c.on_event(mouse, kMove, 1u, ((10u + i) << 16u) | (10u + i), 2000u + i, emit);
    }
    c.on_event(mouse, kLUp, 0u, (210u << 16u) | 210u, 2201u, emit);
    for (uint32_t i = 1; i <= 100u; ++i) {
        c.on_event(mouse, kMove, 0u, ((300u + i) << 16u) | (300u + i), 2300u + i, emit);
    }
    c.flush(emit); // simulates 0x00875C60 before leave_pump
    c.leave_pump(emit);
    CHECK(out.size() == 4u);
    CHECK(out[0].msg == kLDown && out[0].lp == ((10u << 16u) | 10u));
    CHECK(out[1].msg == kMove  && out[1].lp == ((210u << 16u) | 210u));
    CHECK(out[2].msg == kLUp   && out[2].lp == ((210u << 16u) | 210u));
    CHECK(out[3].msg == kMove  && out[3].lp == ((400u << 16u) | 400u));

    // 3) Outside pump (pump_depth == 0): direct lossless passthrough
    out.clear();
    c.on_event(mouse, kMove, 0u, 1u, 3000u, emit);
    c.on_event(mouse, kMove, 0u, 2u, 3001u, emit);
    CHECK(out.size() == 2u);
    CHECK(c.stats().moves_coalesced == (499u + 199u + 99u));

    std::printf("  [PASS] MouseMoveCoalescer lossless click/drag/hover parity (coalesced=%llu/802 moves)\n",
                static_cast<unsigned long long>(c.stats().moves_coalesced));
}

void test_pathfind_poly_scan_and_col_bucket_parity() {
    std::mt19937 rng(0x68E960u);
    std::uniform_real_distribution<float> u_cx(20.0f, 300.0f);
    std::uniform_real_distribution<float> u_sz(1.0f, 14.0f);
    std::uniform_real_distribution<float> u_ang(0.0f, 6.2831853f);

    uint64_t total_cells = 0u;
    uint64_t early_saved = 0u;
    for (int t = 0; t < 2000; ++t) {
        const float cx = u_cx(rng), cy = u_cx(rng);
        const float hx = u_sz(rng), hy = u_sz(rng);
        const float a = u_ang(rng), ca = std::cos(a), sa = std::sin(a);
        // Rotated 4-corner footprint matching 0x00693000 -> 0x0068E960
        const float dx[4] = {-hx, hx, hx, -hx};
        const float dy[4] = {-hy, -hy, hy, hy};
        int32_t xs1[4], ys1[4], xs2[4], ys2[4];
        for (int i = 0; i < 4; ++i) {
            xs1[i] = xs2[i] = static_cast<int32_t>(cx + dx[i] * ca - dy[i] * sa);
            ys1[i] = ys2[i] = static_cast<int32_t>(cy + dx[i] * sa + dy[i] * ca);
        }
        std::vector<std::pair<int32_t, int32_t>> full_cells;
        const int rc1 = corona::spatial::scan_polygon_cells_exact(xs1, ys1, 4, [&](int32_t x, int32_t y) noexcept {
            full_cells.emplace_back(x, y);
            return false;
        });
        total_cells += full_cells.size();
        if (!full_cells.empty()) {
            const auto target = full_cells[full_cells.size() / 3u];
            size_t visited = 0u;
            bool found = false;
            const int rc2 = corona::spatial::scan_polygon_cells_exact(xs2, ys2, 4, [&](int32_t x, int32_t y) noexcept {
                ++visited;
                if (x == target.first && y == target.second) { found = true; return true; }
                return false;
            });
            CHECK(rc1 == rc2 && found);
            CHECK(visited <= full_cells.size());
            early_saved += (full_cells.size() - visited);
        }
    }
    CHECK(total_cells > 10000u && early_saved > 5000u);

    // Verify 1,171-bucket CollisionManager SIMD/AVX2 non-null scanner exact parity
    constexpr uint32_t kBuckets = 0x493u;
    std::vector<uint32_t> buckets(kBuckets, 0u);
    std::uniform_int_distribution<uint32_t> u_coin(0u, 99u);
    for (int trial = 0; trial < 200; ++trial) {
        const uint32_t density = static_cast<uint32_t>(trial % 25);
        for (uint32_t i = 0u; i < kBuckets; ++i) {
            buckets[i] = (u_coin(rng) < density) ? (0x10000000u + i * 16u) : 0u;
        }
        std::vector<uint32_t> ref_idx, sse_idx, avx_idx;
        for (uint32_t i = 0u; i < kBuckets; ++i) if (buckets[i]) ref_idx.push_back(i);
        for (uint32_t b = 0u; b < kBuckets; ++b) {
            b = corona::spatial::find_next_nonnull_u32(buckets.data(), b, kBuckets, false);
            if (b >= kBuckets) break;
            sse_idx.push_back(b);
        }
        for (uint32_t b = 0u; b < kBuckets; ++b) {
            b = corona::spatial::find_next_nonnull_u32(buckets.data(), b, kBuckets, true);
            if (b >= kBuckets) break;
            avx_idx.push_back(b);
        }
        CHECK(sse_idx == ref_idx && avx_idx == ref_idx);
    }
    std::printf("  [PASS] PathfindPolyScan (2000 polys, %llu cells, %llu early-exit saved) & AVX2 ColBucket 1171-slot parity\n",
                static_cast<unsigned long long>(total_cells), static_cast<unsigned long long>(early_saved));
}

void test_flat_ptr_map_td_churn_parity() {
    corona::render::FlatPtrMap<size_t> fm;
    fm.reserve(256u);
    std::unordered_map<void*, size_t> ref;
    std::mt19937 rng(0x9AD2C0u);
    std::uniform_int_distribution<uintptr_t> u_key(1u, 4096u);
    std::uniform_int_distribution<int> u_op(0, 99);

    for (size_t step = 0u; step < 100000u; ++step) {
        void* k = reinterpret_cast<void*>(0x10000000u + (u_key(rng) << 4u));
        const int op = u_op(rng);
        if (op < 45) {
            fm.upsert(k, step);
            ref[k] = step;
        } else if (op < 85) {
            const bool e1 = fm.erase(k);
            const bool e2 = (ref.erase(k) > 0u);
            CHECK(e1 == e2);
        } else if (op < 99) {
            const size_t* p = fm.find(k);
            auto it = ref.find(k);
            if (it == ref.end()) {
                CHECK(p == nullptr);
            } else {
                CHECK(p != nullptr && *p == it->second);
            }
        } else {
            fm.clear();
            ref.clear();
        }
        CHECK(fm.size() == ref.size());
    }
    for (const auto& kv : ref) {
        const size_t* p = fm.find(kv.first);
        CHECK(p != nullptr && *p == kv.second);
    }
    std::printf("  [PASS] FlatPtrMap 100,000-op Tower-Defense churn & backward-shift parity (final_size=%zu cap=%zu)\n",
                fm.size(), fm.capacity());
}

} // namespace

int main() {
    std::printf("=== CoronaMT Render Kernel Unit & Parity Tests ===\n");
    test_default_quad_expansion_parity();
    test_streak_ribbon_deque_parity();
    test_avx2_frustum_cull_and_bone_copy_parity();
    test_mouse_move_coalescer();
    test_pathfind_poly_scan_and_col_bucket_parity();
    test_flat_ptr_map_td_churn_parity();
    std::printf("ALL RENDER KERNEL TESTS PASSED!\n");
    return 0;
}

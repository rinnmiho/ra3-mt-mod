#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace corona::render {

// Exact 32-byte layout matching RA3 / SAGE W3D dynamic point light record (in_ECX + 0x58 vector).
struct alignas(4) PointLight32 {
    float r, g, b;
    float x, y, z;
    float inner_r;
    float outer_r;
};
static_assert(sizeof(PointLight32) == 32, "PointLight32 must match 0x20-byte RA3 layout");

// 8-wide AVX2-aligned SoA block for branchless sphere/AABB light culling.
struct alignas(32) PointLightSoa8 {
    float lx[8];
    float ly[8];
    float lz[8];
    float r_out[8];
    float r_in[8];
    float inv_span[8];
    float avg_rgb[8];
    uint32_t orig_idx[8];
};

// High-performance 2D Spatial Hash Grid + AVX2 SoA Point-Light Index.
// Eliminates O(L^2) light merge scan (0x009AFB80) and O(M*L) per-mesh brute-force
// sphere/AABB light queries (0x009B1EB0 / 0x009B1CF0) with 100% visual parity.
class PointLightGrid {
public:
    static constexpr uint32_t kGridDim = 64u;
    static constexpr uint32_t kGridMask = kGridDim - 1u;
    static constexpr uint32_t kCellCount = kGridDim * kGridDim;
    static constexpr float kCellSize = 64.0f;
    static constexpr float kInvCellSize = 1.0f / kCellSize;
    static constexpr float kLargeRadiusThreshold = 192.0f;
    static constexpr uint32_t kMaxQueryLights = 64u;

    PointLightGrid() noexcept;

    // O(1) logical reset (generation bump; zero memory memset or heap frees).
    void reset() noexcept;

    // Synchronizes incremental add-index against an external light array (rebuilds only if reset/rebased).
    void sync_add_index(const PointLight32* lights, size_t count) noexcept;

    // O(1)-neighborhood search for the closest mergeable light matching FUN_009afb80 exact metric.
    // Returns index in [0, count) if a candidate exists, or -1 if none; writes best metric to out_metric.
    int32_t find_merge_target(const PointLight32* lights, size_t count,
                              const PointLight32& cand, float& out_metric) const noexcept;

    // Incremental updates after AddPointLight merges or appends a light.
    void notify_added(uint32_t idx, const PointLight32& l, const PointLight32* new_base, size_t new_count) noexcept;
    void notify_merged(uint32_t idx, const PointLight32& old_l, const PointLight32& new_l) noexcept;

    // Ensures contiguous 8-wide AVX2 SoA query blocks are up to date (lazy 1x/frame build).
    void ensure_query_soa(const PointLight32* lights, size_t count) noexcept;

    // AVX2-accelerated sphere-overlap top-K brightest light query (matches FUN_009b1eb0).
    // Writes up to min(max_lights, kMaxQueryLights) canonicalized pointers into out_ptrs; returns count.
    uint32_t query_sphere(const float sphere[4], const PointLight32* base_ptr, size_t count,
                          uint32_t max_lights, const PointLight32** out_ptrs) noexcept;

    // AVX2-accelerated AABB-overlap top-K brightest light query (matches FUN_009b1cf0 + FUN_00938b40).
    // aabb = {cx, cy, cz, ex, ey, ez}. Writes canonicalized pointers into out_ptrs; returns count.
    uint32_t query_aabb(const float aabb[6], const PointLight32* base_ptr, size_t count,
                        uint32_t max_lights, const PointLight32** out_ptrs) noexcept;

    // Exact light score formula matching FUN_0099e3c0.
    static float compute_score(const PointLight32& l, float cx, float cy, float cz) noexcept;
    // Exact merge metric formula matching FUN_009afb80.
    static float compute_merge_metric(const PointLight32& a, const PointLight32& b) noexcept;

    bool has_avx2() const noexcept { return has_avx2_; }
    size_t indexed_count() const noexcept { return last_count_; }

private:
    struct CellSpan {
        uint32_t block_start = 0;
        uint32_t block_count = 0;
    };

    static inline int32_t coord_to_cell(float v) noexcept;
    static inline uint32_t hash_cell(int32_t cx, int32_t cy) noexcept {
        return (static_cast<uint32_t>(cx) & kGridMask) |
               ((static_cast<uint32_t>(cy) & kGridMask) << 6u);
    }

    void insert_add_node(uint32_t idx, float x, float y) noexcept;
    void remove_add_node(uint32_t idx, uint16_t old_cell) noexcept;
    void build_query_soa(const PointLight32* lights, size_t count) noexcept;

    bool has_avx2_ = false;
    bool query_dirty_ = true;
    const PointLight32* last_base_ = nullptr;
    size_t last_count_ = 0;

    // Incremental AddPointLight hash-cell linked lists
    uint32_t add_gen_ = 1u;
    std::vector<uint32_t> add_cell_gen_;
    std::vector<int32_t> add_cell_head_;
    std::vector<int32_t> add_next_;
    std::vector<uint16_t> add_cell_of_;

    // Lazy 1x/frame AVX2 SoA query structure
    uint32_t soa_gen_ = 1u;
    float max_norm_r_ = 0.0f;
    std::vector<uint32_t> soa_cell_gen_;
    std::vector<CellSpan> soa_cell_span_;
    std::vector<PointLightSoa8> soa_blocks_;
    std::vector<PointLightSoa8> large_blocks_;

    // Scratch buffers for zero-allocation SoA build
    std::vector<uint32_t> scratch_cell_counts_;
    std::vector<uint32_t> scratch_cell_offsets_;
    std::vector<uint32_t> scratch_active_cells_;
    std::vector<uint32_t> scratch_large_idx_;
};

} // namespace corona::render

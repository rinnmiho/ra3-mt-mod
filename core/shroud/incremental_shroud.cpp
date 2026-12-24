#include "core/shroud/incremental_shroud.hpp"
#include "core/base/capacity_ledger.hpp"
#include <algorithm>
#include <cstring>
#include <immintrin.h>

namespace corona::shroud {

bool IncrementalShroudEngine::init(uint32_t width, uint32_t height, uint32_t player_count) noexcept {
    width_ = std::min(width, kMaxGridDim);
    height_ = std::min(height, kMaxGridDim);
    player_count_ = std::min(player_count, kMaxPlayers);
    const uint32_t cells = width_ * height_;
    if (cells == 0 || player_count_ == 0) return false;

    const uint32_t padded_cells = (cells + 31u) & ~31u;
    const size_t per_player = padded_cells * (sizeof(int16_t) + sizeof(uint8_t) * 2) + 256;
    const size_t total = per_player * player_count_ + sizeof(PrevState) * kMaxTrackedUnits + 4096;

    if (!storage_.init(total)) return false;

    for (uint32_t p = 0; p < player_count_; ++p) {
        refcounts_[p] = storage_.alloc_array<int16_t>(padded_cells, 64);
        visible_[p] = storage_.alloc_array<uint8_t>(padded_cells, 64);
        explored_[p] = storage_.alloc_array<uint8_t>(padded_cells, 64);
        std::memset(refcounts_[p], 0, padded_cells * sizeof(int16_t));
        std::memset(visible_[p], 0, padded_cells);
        std::memset(explored_[p], 0, padded_cells);
    }

    prev_states_ = storage_.alloc_array<PrevState>(kMaxTrackedUnits, 64);
    for (uint32_t i = 0; i < kMaxTrackedUnits; ++i) {
        prev_states_[i] = PrevState{};
    }
    return true;
}

void IncrementalShroudEngine::apply_circle_delta(
    int16_t* refcount_grid, int cx, int cy, int radius, int16_t delta) const noexcept {
    const int r2 = radius * radius;
    const int y0 = std::max(0, cy - radius);
    const int y1 = std::min(static_cast<int>(height_) - 1, cy + radius);
    const int x_min_clamp = 0;
    const int x_max_clamp = static_cast<int>(width_) - 1;

    for (int y = y0; y <= y1; ++y) {
        const int dy = y - cy;
        const int rem = r2 - dy * dy;
        int dx = 0;
        while ((dx + 1) * (dx + 1) <= rem) ++dx;
        const int x0 = std::max(x_min_clamp, cx - dx);
        const int x1 = std::min(x_max_clamp, cx + dx);
        int16_t* row = refcount_grid + static_cast<size_t>(y) * width_;
        for (int x = x0; x <= x1; ++x) {
            row[x] = static_cast<int16_t>(row[x] + delta);
        }
    }
}

void IncrementalShroudEngine::sync_visibility_simd(
    const int16_t* __restrict refcount_grid,
    uint8_t* __restrict vis,
    uint8_t* __restrict exp) const noexcept {
    const uint32_t n = width_ * height_;
    uint32_t i = 0;

#if defined(CORONA_MT_AVX2_COMPILED)
    if (base::detect_cpu_features().avx2) {
        const __m256i v_zero = _mm256_setzero_si256();
        const __m256i v_one = _mm256_set1_epi8(1);
        for (; i + 32 <= n; i += 32) {
            // Load 32 int16_t refcounts in two 256-bit loads -> compare > 0 -> pack to 32 uint8_t
            const __m256i r0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(refcount_grid + i));
            const __m256i r1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(refcount_grid + i + 16));
            const __m256i m0 = _mm256_cmpgt_epi16(r0, v_zero);
            const __m256i m1 = _mm256_cmpgt_epi16(r1, v_zero);
            // packs_epi16 interleaves 128-bit lanes; permute back to linear order!
            const __m256i packed = _mm256_packs_epi16(m0, m1);
            const __m256i ordered = _mm256_permute4x64_epi64(packed, 0xD8);
            const __m256i v_vis = _mm256_and_si256(ordered, v_one);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(vis + i), v_vis);

            const __m256i prev_exp = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(exp + i));
            const __m256i new_exp = _mm256_or_si256(prev_exp, v_vis);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(exp + i), new_exp);
        }
    }
#endif
    for (; i < n; ++i) {
        const uint8_t v = refcount_grid[i] > 0 ? 1u : 0u;
        vis[i] = v;
        exp[i] |= v;
    }
}

uint32_t IncrementalShroudEngine::update_incremental(
    const VisionUnit* units, uint32_t unit_count, job::JobSystem& jobs) noexcept {
    if (!units || unit_count == 0) return 0;

    const uint32_t n = std::min(unit_count, kMaxTrackedUnits);
    if (unit_count > kMaxTrackedUnits) {
        base::CapacityLedger::instance().record_fallback(base::FallbackEvent::ShroudDirtyOverflow);
    }

    // Partition dirty deltas per player so each player can update in parallel with ZERO locks!
    struct DirtyOp {
        uint16_t old_x, old_y;
        uint8_t old_r, had_old;
        uint16_t new_x, new_y;
        uint8_t new_r, has_new;
    };
    std::vector<DirtyOp> per_player[kMaxPlayers];
    uint32_t total_dirty = 0;

    for (uint32_t i = 0; i < n; ++i) {
        const auto& u = units[i];
        const uint32_t slot = u.unit_id < kMaxTrackedUnits ? u.unit_id : i;
        PrevState& prev = prev_states_[slot];

        const bool changed = (prev.active != u.active) ||
                             (u.active && (prev.cell_x != u.cell_x || prev.cell_y != u.cell_y ||
                                           prev.radius != u.vision_radius || prev.player_idx != u.player_idx));
        if (!changed) continue;

        ++total_dirty;
        if (prev.active && prev.player_idx < player_count_) {
            per_player[prev.player_idx].push_back(
                {prev.cell_x, prev.cell_y, prev.radius, 1, 0, 0, 0, 0});
        }
        if (u.active && u.player_idx < player_count_) {
            per_player[u.player_idx].push_back(
                {0, 0, 0, 0, u.cell_x, u.cell_y, u.vision_radius, 1});
        }
        prev.cell_x = u.cell_x;
        prev.cell_y = u.cell_y;
        prev.radius = u.vision_radius;
        prev.player_idx = u.player_idx;
        prev.active = u.active;
    }

    base::CapacityLedger::instance().observe_usage(4, total_dirty, kMaxTrackedUnits);
    if (total_dirty == 0) return 0;

    struct Ctx {
        IncrementalShroudEngine* self;
        std::vector<DirtyOp>* ops;
    } ctx{this, per_player};

    jobs.parallel_for(player_count_, 1, [](uint32_t, uint32_t begin, uint32_t end,
                                           base::PersistentArena&, void* raw_ctx) {
        auto* c = static_cast<Ctx*>(raw_ctx);
        for (uint32_t p = begin; p < end; ++p) {
            const auto& list = c->ops[p];
            if (list.empty()) continue;
            int16_t* rc = c->self->refcounts_[p];
            for (const auto& op : list) {
                if (op.had_old) {
                    c->self->apply_circle_delta(rc, op.old_x, op.old_y, op.old_r, -1);
                }
                if (op.has_new) {
                    c->self->apply_circle_delta(rc, op.new_x, op.new_y, op.new_r, +1);
                }
            }
            c->self->sync_visibility_simd(rc, c->self->visible_[p], c->self->explored_[p]);
        }
    }, &ctx);

    return total_dirty;
}

void IncrementalShroudEngine::compute_reference_player(
    const VisionUnit* units, uint32_t unit_count, uint32_t player_idx,
    std::vector<uint8_t>& out_visible, std::vector<uint8_t>& out_explored) const {
    const uint32_t cells = width_ * height_;
    out_visible.assign(cells, 0);
    if (out_explored.size() != cells) out_explored.assign(cells, 0);

    for (uint32_t i = 0; i < unit_count; ++i) {
        const auto& u = units[i];
        if (!u.active || u.player_idx != player_idx) continue;
        const int r = u.vision_radius;
        const int r2 = r * r;
        const int y0 = std::max(0, static_cast<int>(u.cell_y) - r);
        const int y1 = std::min(static_cast<int>(height_) - 1, static_cast<int>(u.cell_y) + r);
        const int x0_c = std::max(0, static_cast<int>(u.cell_x) - r);
        const int x1_c = std::min(static_cast<int>(width_) - 1, static_cast<int>(u.cell_x) + r);
        for (int y = y0; y <= y1; ++y) {
            const int dy = y - u.cell_y;
            for (int x = x0_c; x <= x1_c; ++x) {
                const int dx = x - u.cell_x;
                if (dx * dx + dy * dy <= r2) {
                    const uint32_t idx = static_cast<uint32_t>(y) * width_ + static_cast<uint32_t>(x);
                    out_visible[idx] = 1;
                    out_explored[idx] = 1;
                }
            }
        }
    }
}

} // namespace corona::shroud

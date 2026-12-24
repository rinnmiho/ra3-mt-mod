#include "core/spatial/spatial_collision.hpp"
#include "core/base/capacity_ledger.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <immintrin.h>

namespace corona::spatial {

bool SpatialCollisionEngine::init(float world_size) noexcept {
    world_size_ = world_size > 64.0f ? world_size : 8192.0f;
    cell_size_ = world_size_ / static_cast<float>(kGridDim);
    inv_cell_size_ = 1.0f / cell_size_;

    const size_t grid_bytes =
        sizeof(uint32_t) * (kGridCells * 3 + 1 + ObjectSnapshotSoA::kMaxObjects * 2);
    const size_t worker_bytes =
        sizeof(CollisionPair) * kMaxPairsPerWorker * (base::kMaxWorkers + 1);
    const size_t total_bytes = grid_bytes + worker_bytes + 64 * 1024;

    if (!storage_.init(total_bytes)) {
        return false;
    }

    cell_counts_ = storage_.alloc_array<uint32_t>(kGridCells);
    cell_offsets_ = storage_.alloc_array<uint32_t>(kGridCells + 1);
    cell_cursors_ = storage_.alloc_array<uint32_t>(kGridCells);
    sorted_indices_ = storage_.alloc_array<uint32_t>(ObjectSnapshotSoA::kMaxObjects);
    obj_cell_xy_ = storage_.alloc_array<uint32_t>(ObjectSnapshotSoA::kMaxObjects);

    for (uint32_t w = 0; w <= base::kMaxWorkers; ++w) {
        worker_bufs_[w].pairs = storage_.alloc_array<CollisionPair>(kMaxPairsPerWorker);
        worker_bufs_[w].count = 0;
    }
    return cell_counts_ && cell_offsets_ && sorted_indices_;
}

uint32_t SpatialCollisionEngine::world_to_cell_coord(float v) const noexcept {
    int c = static_cast<int>(v * inv_cell_size_);
    if (c < 0) return 0;
    if (c >= static_cast<int>(kGridDim)) return kGridDim - 1;
    return static_cast<uint32_t>(c);
}

void SpatialCollisionEngine::rebuild_grid(const ObjectSnapshotSoA& snap) noexcept {
    const uint32_t n = std::min(snap.count, ObjectSnapshotSoA::kMaxObjects);
    base::CapacityLedger::instance().observe_usage(1, snap.count, ObjectSnapshotSoA::kMaxObjects);
    if (snap.count > ObjectSnapshotSoA::kMaxObjects) {
        base::CapacityLedger::instance().record_fallback(base::FallbackEvent::SpatialCellOverflow);
    }

    std::memset(cell_counts_, 0, sizeof(uint32_t) * kGridCells);
    float max_r = 0.0f;

    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t cx = world_to_cell_coord(snap.pos_x[i]);
        const uint32_t cy = world_to_cell_coord(snap.pos_y[i]);
        obj_cell_xy_[i] = cx | (cy << 16);
        ++cell_counts_[cy * kGridDim + cx];
        if (snap.radius[i] > max_r) max_r = snap.radius[i];
    }
    max_radius_ = max_r;

    // Prefix sum -> CSR offsets
    uint32_t running = 0;
    for (uint32_t c = 0; c < kGridCells; ++c) {
        cell_offsets_[c] = running;
        cell_cursors_[c] = running;
        running += cell_counts_[c];
    }
    cell_offsets_[kGridCells] = running;

    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t packed = obj_cell_xy_[i];
        const uint32_t cell = (packed >> 16) * kGridDim + (packed & 0xFFFFu);
        sorted_indices_[cell_cursors_[cell]++] = i;
    }
}

void SpatialCollisionEngine::detect_collisions_parallel(
    const ObjectSnapshotSoA& snap,
    job::JobSystem& jobs,
    std::vector<CollisionPair>& out_pairs) noexcept {
    out_pairs.clear();
    const uint32_t n = std::min(snap.count, ObjectSnapshotSoA::kMaxObjects);
    if (n < 2) return;

    for (uint32_t w = 0; w <= base::kMaxWorkers; ++w) {
        worker_bufs_[w].count = 0;
    }

    const int search_cells = static_cast<int>(std::ceil((max_radius_ * 2.0f) * inv_cell_size_));
    const int span = std::max(1, std::min(search_cells, 8));
    const bool use_avx2 = base::detect_cpu_features().avx2;

    struct Ctx {
        const SpatialCollisionEngine* self;
        const ObjectSnapshotSoA* snap;
        WorkerPairBuf* bufs;
        int span;
        bool use_avx2;
    } ctx{this, &snap, worker_bufs_, span, use_avx2};

    jobs.parallel_for(n, 64, [](uint32_t widx, uint32_t begin, uint32_t end,
                                base::PersistentArena&, void* raw_ctx) {
        auto* c = static_cast<Ctx*>(raw_ctx);
        const auto* self = c->self;
        const auto& s = *c->snap;
        auto& wbuf = c->bufs[widx <= base::kMaxWorkers ? widx : base::kMaxWorkers];

        for (uint32_t i = begin; i < end; ++i) {
            const float ax = s.pos_x[i];
            const float ay = s.pos_y[i];
            const float ar = s.radius[i];
            const uint32_t id_a = s.object_id[i];

            const uint32_t packed = self->obj_cell_xy_[i];
            const int cx = static_cast<int>(packed & 0xFFFFu);
            const int cy = static_cast<int>(packed >> 16);
            const int min_x = std::max(0, cx - c->span);
            const int max_x = std::min(static_cast<int>(kGridDim) - 1, cx + c->span);
            const int min_y = std::max(0, cy - c->span);
            const int max_y = std::min(static_cast<int>(kGridDim) - 1, cy + c->span);

#if defined(CORONA_MT_AVX2_COMPILED)
            const __m256 v_ax = _mm256_set1_ps(ax);
            const __m256 v_ay = _mm256_set1_ps(ay);
            const __m256 v_ar = _mm256_set1_ps(ar);
#endif
            for (int gy = min_y; gy <= max_y; ++gy) {
                const uint32_t row = static_cast<uint32_t>(gy) * kGridDim;
                for (int gx = min_x; gx <= max_x; ++gx) {
                    const uint32_t cell = row + static_cast<uint32_t>(gx);
                    const uint32_t c_beg = self->cell_offsets_[cell];
                    const uint32_t c_end = self->cell_offsets_[cell + 1];

                    uint32_t k = c_beg;
#if defined(CORONA_MT_AVX2_COMPILED)
                    if (c->use_avx2) {
                        alignas(32) float bx[8], by[8], br[8], dsq[8];
                        for (; k + 8 <= c_end; k += 8) {
                            for (int lane = 0; lane < 8; ++lane) {
                                const uint32_t j = self->sorted_indices_[k + lane];
                                bx[lane] = s.pos_x[j];
                                by[lane] = s.pos_y[j];
                                br[lane] = s.radius[j];
                            }
                            const __m256 v_dx = _mm256_sub_ps(_mm256_load_ps(bx), v_ax);
                            const __m256 v_dy = _mm256_sub_ps(_mm256_load_ps(by), v_ay);
                            const __m256 v_d2 = _mm256_add_ps(_mm256_mul_ps(v_dx, v_dx), _mm256_mul_ps(v_dy, v_dy));
                            const __m256 v_rsum = _mm256_add_ps(v_ar, _mm256_load_ps(br));
                            const __m256 v_r2 = _mm256_mul_ps(v_rsum, v_rsum);
                            const int mask = _mm256_movemask_ps(_mm256_cmp_ps(v_d2, v_r2, _CMP_LT_OQ));
                            if (mask != 0) {
                                _mm256_store_ps(dsq, v_d2);
                                for (int lane = 0; lane < 8; ++lane) {
                                    if (!(mask & (1 << lane))) continue;
                                    const uint32_t j = self->sorted_indices_[k + lane];
                                    const uint32_t id_b = s.object_id[j];
                                    if (id_a < id_b) {
                                        if (wbuf.count < kMaxPairsPerWorker) {
                                            wbuf.pairs[wbuf.count++] = {id_a, id_b, dsq[lane]};
                                        } else {
                                            base::CapacityLedger::instance().record_fallback(
                                                base::FallbackEvent::CollisionPairOverflow);
                                        }
                                    }
                                }
                            }
                        }
                    }
#endif
                    for (; k < c_end; ++k) {
                        const uint32_t j = self->sorted_indices_[k];
                        const uint32_t id_b = s.object_id[j];
                        if (id_a >= id_b) continue;
                        const float dx = s.pos_x[j] - ax;
                        const float dy = s.pos_y[j] - ay;
                        const float d2 = dx * dx + dy * dy;
                        const float rsum = ar + s.radius[j];
                        if (d2 < rsum * rsum) {
                            if (wbuf.count < kMaxPairsPerWorker) {
                                wbuf.pairs[wbuf.count++] = {id_a, id_b, d2};
                            } else {
                                base::CapacityLedger::instance().record_fallback(
                                    base::FallbackEvent::CollisionPairOverflow);
                            }
                        }
                    }
                }
            }
        }
    }, &ctx);

    uint32_t total = 0;
    for (uint32_t w = 0; w <= base::kMaxWorkers; ++w) {
        total += worker_bufs_[w].count;
    }
    base::CapacityLedger::instance().observe_usage(2, total, kMaxPairsPerWorker * (base::kMaxWorkers + 1));

    out_pairs.reserve(total);
    for (uint32_t w = 0; w <= base::kMaxWorkers; ++w) {
        const auto& wb = worker_bufs_[w];
        out_pairs.insert(out_pairs.end(), wb.pairs, wb.pairs + wb.count);
    }

    // Deterministic canonical order (guarantees parity & future lockstep replayability)
    std::sort(out_pairs.begin(), out_pairs.end(), [](const CollisionPair& a, const CollisionPair& b) {
        return (a.id_a != b.id_a) ? (a.id_a < b.id_a) : (a.id_b < b.id_b);
    });
}

void SpatialCollisionEngine::batch_find_nearest_enemy(
    const ObjectSnapshotSoA& snap,
    const TargetQuery* queries,
    uint32_t query_count,
    job::JobSystem& jobs,
    TargetResult* out_results) noexcept {
    if (!queries || !out_results || query_count == 0) return;

    struct Ctx {
        const SpatialCollisionEngine* self;
        const ObjectSnapshotSoA* snap;
        const TargetQuery* queries;
        TargetResult* out;
    } ctx{this, &snap, queries, out_results};

    jobs.parallel_for(query_count, 32, [](uint32_t, uint32_t begin, uint32_t end,
                                          base::PersistentArena&, void* raw_ctx) {
        auto* c = static_cast<Ctx*>(raw_ctx);
        const auto* self = c->self;
        const auto& s = *c->snap;

        for (uint32_t qi = begin; qi < end; ++qi) {
            const auto& q = c->queries[qi];
            const uint32_t si = q.shooter_idx;
            if (si >= s.count) {
                c->out[qi] = {0, 0, 0.0f};
                continue;
            }
            const float sx = s.pos_x[si];
            const float sy = s.pos_y[si];
            const uint8_t my_team = s.team[si];
            const float max_d2 = q.range * q.range;
            const int span = std::max(1, static_cast<int>(std::ceil(q.range * self->inv_cell_size_)));

            const uint32_t packed = self->obj_cell_xy_[si];
            const int cx = static_cast<int>(packed & 0xFFFFu);
            const int cy = static_cast<int>(packed >> 16);
            const int min_x = std::max(0, cx - span);
            const int max_x = std::min(static_cast<int>(kGridDim) - 1, cx + span);
            const int min_y = std::max(0, cy - span);
            const int max_y = std::min(static_cast<int>(kGridDim) - 1, cy + span);

            uint32_t best_id = 0;
            float best_d2 = max_d2;

            for (int gy = min_y; gy <= max_y; ++gy) {
                const uint32_t row = static_cast<uint32_t>(gy) * kGridDim;
                for (int gx = min_x; gx <= max_x; ++gx) {
                    const uint32_t cell = row + static_cast<uint32_t>(gx);
                    const uint32_t cb = self->cell_offsets_[cell];
                    const uint32_t ce = self->cell_offsets_[cell + 1];
                    for (uint32_t k = cb; k < ce; ++k) {
                        const uint32_t j = self->sorted_indices_[k];
                        if (s.team[j] == my_team) continue;
                        if ((s.kind_mask[j] & q.required_kind_mask) != q.required_kind_mask) continue;
                        const float dx = s.pos_x[j] - sx;
                        const float dy = s.pos_y[j] - sy;
                        const float d2 = dx * dx + dy * dy;
                        const uint32_t tid = s.object_id[j];
                        if (d2 < best_d2 || (d2 == best_d2 && (best_id == 0 || tid < best_id))) {
                            best_d2 = d2;
                            best_id = tid;
                        }
                    }
                }
            }
            c->out[qi] = {s.object_id[si], best_id, best_id ? best_d2 : 0.0f};
        }
    }, &ctx);
}

void SpatialCollisionEngine::detect_collisions_reference(
    const ObjectSnapshotSoA& snap, std::vector<CollisionPair>& out_pairs) {
    out_pairs.clear();
    for (uint32_t i = 0; i < snap.count; ++i) {
        for (uint32_t j = i + 1; j < snap.count; ++j) {
            const float dx = snap.pos_x[j] - snap.pos_x[i];
            const float dy = snap.pos_y[j] - snap.pos_y[i];
            const float d2 = dx * dx + dy * dy;
            const float rsum = snap.radius[i] + snap.radius[j];
            if (d2 < rsum * rsum) {
                uint32_t a = snap.object_id[i], b = snap.object_id[j];
                if (a > b) std::swap(a, b);
                out_pairs.push_back({a, b, d2});
            }
        }
    }
    std::sort(out_pairs.begin(), out_pairs.end(), [](const CollisionPair& a, const CollisionPair& b) {
        return (a.id_a != b.id_a) ? (a.id_a < b.id_a) : (a.id_b < b.id_b);
    });
}

void SpatialCollisionEngine::batch_find_nearest_enemy_reference(
    const ObjectSnapshotSoA& snap,
    const TargetQuery* queries,
    uint32_t query_count,
    TargetResult* out_results) {
    for (uint32_t qi = 0; qi < query_count; ++qi) {
        const auto& q = queries[qi];
        const uint32_t si = q.shooter_idx;
        const float sx = snap.pos_x[si], sy = snap.pos_y[si];
        const uint8_t my_team = snap.team[si];
        float best_d2 = q.range * q.range;
        uint32_t best_id = 0;
        for (uint32_t j = 0; j < snap.count; ++j) {
            if (snap.team[j] == my_team) continue;
            if ((snap.kind_mask[j] & q.required_kind_mask) != q.required_kind_mask) continue;
            const float dx = snap.pos_x[j] - sx;
            const float dy = snap.pos_y[j] - sy;
            const float d2 = dx * dx + dy * dy;
            const uint32_t tid = snap.object_id[j];
            if (d2 < best_d2 || (d2 == best_d2 && (best_id == 0 || tid < best_id))) {
                best_d2 = d2;
                best_id = tid;
            }
        }
        out_results[qi] = {snap.object_id[si], best_id, best_id ? best_d2 : 0.0f};
    }
}

} // namespace corona::spatial

#include "core/render_frame/particle_batch_sorter.hpp"

#include <algorithm>

namespace corona::render {

ParticleBatchResult ParticleBatchSorter::batch_entries(std::vector<ParticleBucketEntry>& entries,
                                                       uint32_t max_per_template,
                                                       std::vector<void*>& out_render_ptrs,
                                                       std::vector<void*>& out_deferred_ptrs) noexcept {
    ParticleBatchResult res{};
    out_render_ptrs.clear();
    out_deferred_ptrs.clear();

    const size_t n = entries.size();
    if (n == 0u) return res;

    // Count original DrawCall/BeginDraw transitions (matches native 0x005BF0A0 template change check)
    uintptr_t prev_tmpl = 0;
    bool has_prev = false;
    for (size_t i = 0; i < n; ++i) {
        if (!has_prev || entries[i].tmpl_ptr != prev_tmpl) {
            ++res.batches_before;
            prev_tmpl = entries[i].tmpl_ptr;
            has_prev = true;
        }
    }

    // Group contiguously by (draw_vtable, tmpl_ptr) while keeping exact relative creation order
    // (orig_index ascending) inside every template group.
    std::sort(entries.begin(), entries.end(),
              [](const ParticleBucketEntry& a, const ParticleBucketEntry& b) noexcept {
                  if (a.draw_vtable != b.draw_vtable) return a.draw_vtable < b.draw_vtable;
                  if (a.tmpl_ptr != b.tmpl_ptr) return a.tmpl_ptr < b.tmpl_ptr;
                  return a.orig_index < b.orig_index;
              });

    out_render_ptrs.reserve(n);

    size_t i = 0;
    while (i < n) {
        const uintptr_t grp_vtbl = entries[i].draw_vtable;
        const uintptr_t grp_tmpl = entries[i].tmpl_ptr;
        size_t j = i + 1u;
        while (j < n && entries[j].draw_vtable == grp_vtbl && entries[j].tmpl_ptr == grp_tmpl) {
            ++j;
        }
        const size_t grp_len = j - i;
        ++res.batches_after;

        if (max_per_template > 0u && grp_len > static_cast<size_t>(max_per_template)) {
            // Keep the newest K emitters (highest orig_index) so newly fired explosions & muzzle
            // flashes stay responsive while redundant lingering emitters are capped in T_RENDER.
            const size_t skip = grp_len - static_cast<size_t>(max_per_template);
            for (size_t k = 0; k < skip; ++k) {
                out_deferred_ptrs.push_back(entries[i + k].sys);
            }
            for (size_t k = skip; k < grp_len; ++k) {
                out_render_ptrs.push_back(entries[i + k].sys);
            }
            res.capped_count += skip;
        } else {
            for (size_t k = i; k < j; ++k) {
                out_render_ptrs.push_back(entries[k].sys);
            }
        }
        i = j;
    }

    res.render_count = out_render_ptrs.size();
    return res;
}

} // namespace corona::render

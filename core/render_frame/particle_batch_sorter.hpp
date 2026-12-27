#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace corona::render {

struct ParticleBucketEntry {
    void* sys = nullptr;
    uintptr_t draw_vtable = 0;
    uintptr_t tmpl_ptr = 0;
    uint32_t orig_index = 0;
};

struct ParticleBatchResult {
    size_t render_count = 0;
    size_t batches_before = 0;
    size_t batches_after = 0;
    size_t capped_count = 0;
};

// Pure T_RENDER particle bucket batching algorithm (ZERO RA3 addresses, ZERO heap allocs per frame).
// Groups particle systems in a render bucket by (draw_vtable, tmpl_ptr) while preserving exact
// relative creation order within each template group so the engine's native batch loop merges
// all identical-template emitters into a single BeginDraw / Draw*N / EndDraw GPU submission.
class ParticleBatchSorter {
public:
    static ParticleBatchResult batch_entries(std::vector<ParticleBucketEntry>& entries,
                                             uint32_t max_per_template,
                                             std::vector<void*>& out_render_ptrs,
                                             std::vector<void*>& out_deferred_ptrs) noexcept;
};

} // namespace corona::render

#pragma once

#include "core/base/persistent_arena.hpp"
#include "core/base/sync_primitives.hpp"
#include <atomic>
#include <cstdint>
#include <functional>

namespace corona::job {

struct CcdTopology {
    uint32_t logical_cpus = 1;
    uint32_t l3_groups = 1;
    uint64_t ccd0_mask = 0; // Primary simulation / 3D V-Cache CCD
    uint64_t ccd1_mask = 0; // Render / DXVK / Audio / IO CCD
};

CcdTopology detect_ccd_topology() noexcept;

// ============================================================================
// CCD-Aware Fork-Join Job System
// - Uses kernelbase.dll!WaitOnAddress / WakeByAddressAll (never kernel32.dll!)
// - Explicit contiguous worker_idx (0..worker_count-1, max 32)
// - 256KB worker stack to conserve 32-bit VA space
// - Per-worker PersistentArena for zero hot-path malloc & small stack frames
// - seq_cst generation/running handshake for zero lost wakeups
// ============================================================================
class JobSystem {
public:
    using RangeFn = void (*)(uint32_t worker_idx, uint32_t begin, uint32_t end,
                             base::PersistentArena& scratch, void* user_ctx);

    JobSystem() noexcept = default;
    ~JobSystem() noexcept { shutdown(); }

    JobSystem(const JobSystem&) = delete;
    JobSystem& operator=(const JobSystem&) = delete;

    // Initializes `worker_count` background workers pinned to `affinity_mask` (0 = no pin).
    bool init(uint32_t worker_count, uint64_t affinity_mask = 0,
              size_t per_worker_arena_bytes = 2 * 1024 * 1024) noexcept;

    void shutdown() noexcept;

    bool is_initialized() const noexcept {
        return running_.load(std::memory_order_seq_cst);
    }

    uint32_t worker_count() const noexcept { return worker_count_; }
    bool using_wait_on_address() const noexcept { return has_wait_on_address_; }

    // Synchronous Fork-Join parallel_for over [0, count) in chunks of `grain`.
    // Calling thread participates as worker_idx = worker_count_ (index N) so even
    // 1-core fallback executes cleanly with zero deadlock.
    void parallel_for(uint32_t count, uint32_t grain, RangeFn fn, void* user_ctx) noexcept;

    base::PersistentArena& caller_arena() noexcept { return caller_arena_; }

private:
    static unsigned long __stdcall worker_entry(void* param) noexcept;
    void worker_loop(uint32_t worker_idx) noexcept;
    void execute_current_batch(uint32_t worker_idx, base::PersistentArena& arena) noexcept;
    void wait_for_epoch(uint32_t seen_epoch) noexcept;
    void wake_all_workers() noexcept;

    struct WorkerSlot {
        JobSystem* owner = nullptr;
        uint32_t worker_idx = 0;
        uint64_t pin_mask = 0;
        void* thread_handle = nullptr;
        base::PersistentArena arena;
    };

    alignas(base::kCacheLineSize) std::atomic<bool> running_{false};
    alignas(base::kCacheLineSize) std::atomic<uint32_t> batch_epoch_{0};
    alignas(base::kCacheLineSize) std::atomic<uint32_t> next_item_{0};
    alignas(base::kCacheLineSize) std::atomic<uint32_t> active_workers_{0};

    // Active batch descriptor (written before batch_epoch_ release, read after acquire)
    RangeFn cur_fn_ = nullptr;
    void* cur_ctx_ = nullptr;
    uint32_t cur_count_ = 0;
    uint32_t cur_grain_ = 1;

    uint32_t worker_count_ = 0;
    bool has_wait_on_address_ = false;
    void* wait_on_address_fn_ = nullptr;
    void* wake_all_fn_ = nullptr;

    WorkerSlot workers_[base::kMaxWorkers]{};
    base::PersistentArena caller_arena_;
    base::TtasSpinLock dispatch_lock_;
};

} // namespace corona::job

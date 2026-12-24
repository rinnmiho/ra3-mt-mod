#pragma once

#include "core/base/sync_primitives.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace corona::alloc {

// ============================================================================
// Lock-Free Per-Thread TLS Slab Allocator
// Replaces SAGE's single global CRITICAL_SECTION heap (0x00CD7598) for all
// small/medium blocks (<= 4096B) with zero cross-thread locks in hot path.
//
// Key properties:
// - O(1) ownership check (8KB L1D bitmap on 32-bit x86; range check on 64-bit)
//   so pre-hook / foreign / large blocks route cleanly to original allocator!
// - Local thread alloc/free: ZERO atomic ops, ZERO locks.
// - Remote thread free: single lock-free CAS push to superblock's MPSC stack.
// - Persistent virtual superblocks: zero VirtualFree UAF on teardown.
// ============================================================================
class TlsSlabAllocator {
public:
    static constexpr size_t kMaxSlabSize = 4096;
    static constexpr uint32_t kNumSizeClasses = 16;
    static constexpr size_t kSuperblockSize = 64 * 1024; // 64KB (Windows VirtualAlloc granularity)

    static TlsSlabAllocator& instance() noexcept;

    bool init(uint32_t max_superblocks = 4096) noexcept; // up to 256MB cap on demand

    // Returns nullptr if size > kMaxSlabSize or slab cap reached (caller falls back + logs ledger).
    void* alloc(size_t size) noexcept;
    void* alloc_aligned(size_t size, size_t alignment) noexcept;

    // Returns true if ptr belonged to this allocator and was freed; false if foreign!
    bool try_free(void* ptr) noexcept;

    // Returns usable block size (> 0) if owned, or 0 if foreign!
    size_t try_usable_size(const void* ptr) const noexcept;

    // O(1) lock-free ownership predicate.
    bool owns(const void* ptr) const noexcept;

    struct Stats {
        uint64_t local_allocs = 0;
        uint64_t local_frees = 0;
        uint64_t remote_frees = 0;
        uint32_t superblocks_allocated = 0;
        uint32_t max_superblocks = 0;
    };
    Stats snapshot_stats() const noexcept;

private:
    TlsSlabAllocator() noexcept = default;

    struct FreeNode {
        FreeNode* next;
    };

    struct alignas(64) Superblock {
        uint32_t magic;
        uint32_t owner_tid;
        uint32_t size_class;
        uint32_t block_size;
        uint32_t total_blocks;
        uint32_t local_free_count;
        FreeNode* local_free_head;
        Superblock* next_in_bin;
        alignas(64) std::atomic<FreeNode*> remote_free_head{nullptr};
    };

    struct ThreadCache {
        uint32_t tid = 0;
        FreeNode* bins[kNumSizeClasses]{};
        Superblock* active_blocks[kNumSizeClasses]{};
        uint64_t local_allocs = 0;
        uint64_t local_frees = 0;
    };

    static uint32_t size_to_class(size_t size) noexcept;
    static size_t class_to_size(uint32_t cls) noexcept;
    ThreadCache* get_thread_cache() noexcept;
    Superblock* allocate_superblock(uint32_t cls, uint32_t tid) noexcept;
    void mark_chunk_owned(void* base) noexcept;

    alignas(base::kCacheLineSize) std::atomic<bool> initialized_{false};
    alignas(base::kCacheLineSize) std::atomic<uint32_t> superblocks_allocated_{0};
    alignas(base::kCacheLineSize) std::atomic<uint64_t> remote_frees_{0};
    uint32_t max_superblocks_ = 4096;

#if defined(_M_IX86) || defined(__i386__)
    // Covers full 4GB 32-bit VA space at 64KB granularity: 65536 bits = 8KB (L1D resident!)
    static constexpr size_t kChunkWords = 65536 / 32;
    std::atomic<uint32_t> owned_chunks_[kChunkWords]{};
#else
    // On 64-bit, reserve a contiguous virtual arena so owns(ptr) stays O(1) 2-instruction range check
    uint8_t* arena_base_ = nullptr;
    size_t arena_size_ = 0;
    std::atomic<uint32_t> next_slot_{0};
#endif

    // Persistent pool of ThreadCache slots (avoids TLS destructor ordering hazards on exit)
    static constexpr uint32_t kMaxThreads = 128;
    std::atomic<uint32_t> thread_cache_count_{0};
    alignas(64) ThreadCache thread_caches_[kMaxThreads]{};
};

} // namespace corona::alloc

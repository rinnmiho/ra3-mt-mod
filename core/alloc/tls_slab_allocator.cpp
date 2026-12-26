#include "core/alloc/tls_slab_allocator.hpp"
#include "core/base/capacity_ledger.hpp"
#include <windows.h>

namespace corona::alloc {

namespace {
constexpr uint32_t kSuperblockMagic = 0xC051AB55u;
constexpr size_t kClassSizes[TlsSlabAllocator::kNumSizeClasses] = {
    16, 32, 48, 64, 96, 128, 192, 256,
    384, 512, 768, 1024, 1536, 2048, 3072, 4096
};
constexpr size_t kSuperblockHeaderBytes = 128; // >= sizeof(Superblock), 64B aligned
} // namespace

TlsSlabAllocator& TlsSlabAllocator::instance() noexcept {
    static TlsSlabAllocator* g_alloc = new TlsSlabAllocator();
    return *g_alloc;
}

bool TlsSlabAllocator::init(uint32_t max_superblocks) noexcept {
    bool expected = false;
    if (!initialized_.compare_exchange_strong(expected, true, std::memory_order_seq_cst)) {
        return true;
    }
    max_superblocks_ = max_superblocks > 0 ? max_superblocks : 4096;

#if !(defined(_M_IX86) || defined(__i386__))
    arena_size_ = static_cast<size_t>(max_superblocks_) * kSuperblockSize;
    void* mem = VirtualAlloc(nullptr, arena_size_, MEM_RESERVE, PAGE_READWRITE);
    if (!mem) {
        initialized_.store(false, std::memory_order_seq_cst);
        return false;
    }
    arena_base_ = static_cast<uint8_t*>(mem);
#endif
    return true;
}

uint32_t TlsSlabAllocator::size_to_class(size_t size) noexcept {
    if (size <= 16) return 0;
    for (uint32_t i = 0; i < kNumSizeClasses; ++i) {
        if (size <= kClassSizes[i]) return i;
    }
    return kNumSizeClasses;
}

size_t TlsSlabAllocator::class_to_size(uint32_t cls) noexcept {
    return cls < kNumSizeClasses ? kClassSizes[cls] : 0;
}

void TlsSlabAllocator::mark_chunk_owned(void* base) noexcept {
#if defined(_M_IX86) || defined(__i386__)
    const uint32_t chunk = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(base) >> 16);
    owned_chunks_[chunk >> 5].fetch_or(1u << (chunk & 31u), std::memory_order_release);
#else
    (void)base;
#endif
}

bool TlsSlabAllocator::owns(const void* ptr) const noexcept {
    if (!ptr || !initialized_.load(std::memory_order_acquire)) return false;
#if defined(_M_IX86) || defined(__i386__)
    const uint32_t chunk = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ptr) >> 16);
    return (owned_chunks_[chunk >> 5].load(std::memory_order_acquire) & (1u << (chunk & 31u))) != 0;
#else
    const uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
    const uintptr_t b = reinterpret_cast<uintptr_t>(arena_base_);
    return b != 0 && (p - b) < arena_size_;
#endif
}

TlsSlabAllocator::ThreadCache* TlsSlabAllocator::get_thread_cache() noexcept {
    static thread_local ThreadCache* tl_cache = nullptr;
    if (tl_cache) return tl_cache;

    const uint32_t idx = thread_cache_count_.fetch_add(1, std::memory_order_relaxed);
    if (idx >= kMaxThreads) {
        base::CapacityLedger::instance().record_fallback(base::FallbackEvent::AllocSlabExhausted);
        return nullptr;
    }
    ThreadCache* tc = &thread_caches_[idx];
    tc->tid = GetCurrentThreadId();
    tl_cache = tc;
    return tc;
}

TlsSlabAllocator::Superblock* TlsSlabAllocator::allocate_superblock(uint32_t cls, uint32_t tid) noexcept {
    const uint32_t sb_idx = superblocks_allocated_.fetch_add(1, std::memory_order_relaxed);
    base::CapacityLedger::instance().observe_usage(0, sb_idx + 1, max_superblocks_);
    if (sb_idx >= max_superblocks_) {
        superblocks_allocated_.fetch_sub(1, std::memory_order_relaxed);
        base::CapacityLedger::instance().record_fallback(base::FallbackEvent::AllocSlabExhausted);
        return nullptr;
    }

#if defined(_M_IX86) || defined(__i386__)
    void* raw = VirtualAlloc(nullptr, kSuperblockSize, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
    uint8_t* target = arena_base_ + static_cast<size_t>(sb_idx) * kSuperblockSize;
    void* raw = VirtualAlloc(target, kSuperblockSize, MEM_COMMIT, PAGE_READWRITE);
#endif
    if (!raw) {
        superblocks_allocated_.fetch_sub(1, std::memory_order_relaxed);
        base::CapacityLedger::instance().record_fallback(base::FallbackEvent::AllocSlabExhausted);
        return nullptr;
    }

    static_assert(sizeof(Superblock) <= kSuperblockHeaderBytes, "Superblock header exceeds 128B");
    auto* sb = new (raw) Superblock();
    sb->magic = kSuperblockMagic;
    sb->owner_tid = tid;
    sb->size_class = cls;
    sb->block_size = static_cast<uint32_t>(kClassSizes[cls]);
    sb->next_in_bin = nullptr;

    uint8_t* cursor = static_cast<uint8_t*>(raw) + kSuperblockHeaderBytes;
    const size_t usable = kSuperblockSize - kSuperblockHeaderBytes;
    const uint32_t count = static_cast<uint32_t>(usable / sb->block_size);
    sb->total_blocks = count;
    sb->local_free_count = count;

    FreeNode* head = nullptr;
    for (uint32_t i = count; i > 0; --i) {
        auto* node = reinterpret_cast<FreeNode*>(cursor + static_cast<size_t>(i - 1) * sb->block_size);
        node->next = head;
        head = node;
    }
    sb->local_free_head = head;
    mark_chunk_owned(raw);
    return sb;
}

void* TlsSlabAllocator::alloc(size_t size) noexcept {
    if (!initialized_.load(std::memory_order_acquire)) return nullptr;
    if (size == 0) size = 1;
    if (size > kMaxSlabSize) {
        base::CapacityLedger::instance().record_fallback(base::FallbackEvent::AllocLargeFallback);
        return nullptr;
    }

    const uint32_t cls = size_to_class(size);
    ThreadCache* tc = get_thread_cache();
    if (!tc) return nullptr;

    // Fast path: pure thread-local pop (ZERO locks, ZERO atomics!)
    // Clear intrusive freelist pointer in bytes [0..sizeof(void*)-1] so fresh OS-zeroed
    // superblock slots never leak ASLR heap pointers into uninitialized caller fields (lockstep CRC safe).
    FreeNode* node = tc->bins[cls];
    if (node) {
        tc->bins[cls] = node->next;
        node->next = nullptr;
        ++tc->local_allocs;
        return node;
    }

    // Reclaim remote frees from our active superblocks in this class before requesting a new OS page
    for (Superblock* sb = tc->active_blocks[cls]; sb != nullptr; sb = sb->next_in_bin) {
        FreeNode* remote = sb->remote_free_head.exchange(nullptr, std::memory_order_acquire);
        if (remote) {
            tc->bins[cls] = remote->next;
            remote->next = nullptr;
            ++tc->local_allocs;
            return remote;
        }
    }

    // Allocate a fresh 64KB superblock for this thread & size class
    Superblock* sb = allocate_superblock(cls, tc->tid);
    if (!sb) return nullptr;

    sb->next_in_bin = tc->active_blocks[cls];
    tc->active_blocks[cls] = sb;

    FreeNode* first = sb->local_free_head;
    sb->local_free_head = nullptr;
    tc->bins[cls] = first->next;
    first->next = nullptr;
    ++tc->local_allocs;
    return first;
}

void* TlsSlabAllocator::alloc_aligned(size_t size, size_t alignment) noexcept {
    if (alignment <= 16) {
        return alloc(size);
    }
    // Power-of-two alignments up to 4096 are naturally satisfied by block_size >= alignment
    // because kSuperblockHeaderBytes (128) is 128-byte aligned and kClassSizes >= 128 are multiples of 64/128/256/512/1024/2048/4096
    if ((alignment & (alignment - 1)) == 0 && alignment <= 128) {
        const size_t rounded = (size + alignment - 1) & ~(alignment - 1);
        const size_t req = rounded > alignment ? rounded : alignment;
        const uint32_t cls = size_to_class(req);
        if (cls < kNumSizeClasses && (kClassSizes[cls] % alignment) == 0) {
            return alloc(kClassSizes[cls]);
        }
    }
    base::CapacityLedger::instance().record_fallback(base::FallbackEvent::AllocAlignedFallback);
    return nullptr;
}

bool TlsSlabAllocator::try_free(void* ptr) noexcept {
    if (!ptr) return true;
    if (!owns(ptr)) {
        base::CapacityLedger::instance().record_fallback(base::FallbackEvent::AllocForeignFree);
        return false;
    }

    const uintptr_t base_addr = reinterpret_cast<uintptr_t>(ptr) & ~(kSuperblockSize - 1);
    auto* sb = reinterpret_cast<Superblock*>(base_addr);
    if (sb->magic != kSuperblockMagic) {
        return false;
    }

    const uint32_t tid = GetCurrentThreadId();
    auto* node = static_cast<FreeNode*>(ptr);

    if (sb->owner_tid == tid) {
        ThreadCache* tc = get_thread_cache();
        if (tc) {
            node->next = tc->bins[sb->size_class];
            tc->bins[sb->size_class] = node;
            ++tc->local_frees;
            return true;
        }
    }

    // Cross-thread free: lock-free MPSC push onto owning superblock
    FreeNode* old_head = sb->remote_free_head.load(std::memory_order_relaxed);
    do {
        node->next = old_head;
    } while (!sb->remote_free_head.compare_exchange_weak(
        old_head, node, std::memory_order_release, std::memory_order_relaxed));
    remote_frees_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

size_t TlsSlabAllocator::try_usable_size(const void* ptr) const noexcept {
    if (!owns(ptr)) return 0;
    const uintptr_t base_addr = reinterpret_cast<uintptr_t>(ptr) & ~(kSuperblockSize - 1);
    const auto* sb = reinterpret_cast<const Superblock*>(base_addr);
    return (sb->magic == kSuperblockMagic) ? sb->block_size : 0;
}

TlsSlabAllocator::Stats TlsSlabAllocator::snapshot_stats() const noexcept {
    Stats st{};
    const uint32_t n = thread_cache_count_.load(std::memory_order_relaxed);
    const uint32_t lim = n < kMaxThreads ? n : kMaxThreads;
    for (uint32_t i = 0; i < lim; ++i) {
        st.local_allocs += thread_caches_[i].local_allocs;
        st.local_frees += thread_caches_[i].local_frees;
    }
    st.remote_frees = remote_frees_.load(std::memory_order_relaxed);
    st.superblocks_allocated = superblocks_allocated_.load(std::memory_order_relaxed);
    st.max_superblocks = max_superblocks_;
    return st;
}

} // namespace corona::alloc

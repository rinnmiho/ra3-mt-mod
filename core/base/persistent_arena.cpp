#include "core/base/persistent_arena.hpp"
#include "core/base/capacity_ledger.hpp"
#include <windows.h>

namespace corona::base {

bool PersistentArena::init(size_t reserve_bytes) noexcept {
    if (base_ != nullptr) {
        return capacity_ >= reserve_bytes;
    }
    if (reserve_bytes == 0) {
        return false;
    }
    void* mem = VirtualAlloc(nullptr, reserve_bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!mem) {
        return false;
    }
    base_ = static_cast<uint8_t*>(mem);
    capacity_ = reserve_bytes;
    offset_ = 0;
    high_water_ = 0;
    return true;
}

void* PersistentArena::alloc(size_t bytes, size_t alignment) noexcept {
    if (!base_ || bytes == 0) return nullptr;
    if (alignment < 8) alignment = 8;
    const size_t mask = alignment - 1;
    const size_t aligned = (offset_ + mask) & ~mask;
    if (aligned + bytes > capacity_ || aligned < offset_) {
        return nullptr;
    }
    offset_ = aligned + bytes;
    if (offset_ > high_water_) {
        high_water_ = offset_;
    }
    return base_ + aligned;
}

VaSpaceSnapshot sample_va_space(uint32_t timeout_ms) noexcept {
    VaSpaceSnapshot snap{};
    SYSTEM_INFO si{};
    GetSystemInfo(&si);

    LARGE_INTEGER freq{}, t0{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    const int64_t deadline = t0.QuadPart + (freq.QuadPart * static_cast<int64_t>(timeout_ms)) / 1000;

    uintptr_t cur = reinterpret_cast<uintptr_t>(si.lpMinimumApplicationAddress);
    const uintptr_t max_addr = reinterpret_cast<uintptr_t>(si.lpMaximumApplicationAddress);

    while (cur < max_addr) {
        if ((snap.regions_scanned & 63u) == 63u) {
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            if (now.QuadPart >= deadline) {
                snap.timed_out = true;
                CapacityLedger::instance().record_fallback(FallbackEvent::VadSearchTimeout);
                break;
            }
        }
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi)) == 0) {
            break;
        }
        ++snap.regions_scanned;
        if (mbi.State == MEM_FREE) {
            snap.total_free_bytes += mbi.RegionSize;
            if (mbi.RegionSize > snap.largest_free_block) {
                snap.largest_free_block = mbi.RegionSize;
            }
        } else if (mbi.State == MEM_COMMIT) {
            snap.total_committed_bytes += mbi.RegionSize;
        } else if (mbi.State == MEM_RESERVE) {
            snap.total_reserved_bytes += mbi.RegionSize;
        }
        // Jump entire region cleanly (never 64KB fixed stepping!)
        const uintptr_t next = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (next <= cur) break;
        cur = next;
    }
    return snap;
}

} // namespace corona::base

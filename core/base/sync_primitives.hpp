#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <intrin.h>

namespace corona::base {

inline constexpr size_t kCacheLineSize = 64;
inline constexpr uint32_t kMaxWorkers = 32;

inline void cpu_pause() noexcept {
    _mm_pause();
}

// ============================================================================
// TTAS SpinLock (Test-and-Test-and-Set)
// Never use raw TAS; inner read loop stays relaxed + _mm_pause().
// ============================================================================
class alignas(kCacheLineSize) TtasSpinLock {
public:
    void lock() noexcept {
        for (;;) {
            if (!locked_.exchange(true, std::memory_order_acquire)) {
                return;
            }
            while (locked_.load(std::memory_order_relaxed)) {
                cpu_pause();
            }
        }
    }

    bool try_lock() noexcept {
        return !locked_.load(std::memory_order_relaxed) &&
               !locked_.exchange(true, std::memory_order_acquire);
    }

    void unlock() noexcept {
        locked_.store(false, std::memory_order_release);
    }

private:
    std::atomic<bool> locked_{false};
};

// ============================================================================
// Dekker seq_cst Shutdown Gate & FlightGuard
// Prevents x86 TSO Store-Load reordering between `enabled` and `in_flight`.
// Rule: ALWAYS increment `in_flight` (seq_cst) BEFORE checking `enabled` (seq_cst)!
// ============================================================================
class alignas(kCacheLineSize) ShutdownGate {
public:
    void enable() noexcept {
        enabled_.store(true, std::memory_order_seq_cst);
    }

    // Disables new entries and spins until all in-flight calls drain.
    // Bounded by optional spin yield; guarantees zero active readers on return.
    void disable_and_drain() noexcept {
        enabled_.store(false, std::memory_order_seq_cst);
        while (in_flight_.load(std::memory_order_seq_cst) > 0) {
            cpu_pause();
        }
    }

    bool is_enabled() const noexcept {
        return enabled_.load(std::memory_order_seq_cst);
    }

    int32_t in_flight_count() const noexcept {
        return in_flight_.load(std::memory_order_seq_cst);
    }

    class FlightGuard {
    public:
        explicit FlightGuard(ShutdownGate& gate) noexcept : gate_(gate) {
            gate_.in_flight_.fetch_add(1, std::memory_order_seq_cst);
            active_ = gate_.enabled_.load(std::memory_order_seq_cst);
        }

        ~FlightGuard() noexcept {
            gate_.in_flight_.fetch_sub(1, std::memory_order_seq_cst);
        }

        FlightGuard(const FlightGuard&) = delete;
        FlightGuard& operator=(const FlightGuard&) = delete;

        explicit operator bool() const noexcept { return active_; }

    private:
        ShutdownGate& gate_;
        bool active_;
    };

private:
    alignas(kCacheLineSize) std::atomic<bool> enabled_{false};
    alignas(kCacheLineSize) std::atomic<int32_t> in_flight_{0};
};

// Runtime CPU feature detection (cached once, safe on MSVC x86 & x64)
struct CpuFeatures {
    bool sse2 = false;
    bool avx2 = false;
    bool fma  = false;
    bool bmi2 = false;
};

inline const CpuFeatures& detect_cpu_features() noexcept {
    static const CpuFeatures features = []() {
        CpuFeatures f{};
        int info[4]{};
        __cpuid(info, 0);
        int max_leaf = info[0];
        if (max_leaf >= 1) {
            __cpuid(info, 1);
            f.sse2 = (info[3] & (1 << 26)) != 0;
            bool osxsave = (info[2] & (1 << 27)) != 0;
            bool avx = (info[2] & (1 << 28)) != 0;
            f.fma = (info[2] & (1 << 12)) != 0;
            bool xcr0_ymm = false;
            if (osxsave && avx) {
                unsigned long long xcr0 = _xgetbv(0);
                xcr0_ymm = (xcr0 & 0x6) == 0x6;
            }
            if (max_leaf >= 7 && xcr0_ymm) {
                __cpuidex(info, 7, 0);
                f.avx2 = (info[1] & (1 << 5)) != 0;
                f.bmi2 = (info[1] & (1 << 8)) != 0;
            }
        }
        return f;
    }();
    return features;
}

} // namespace corona::base

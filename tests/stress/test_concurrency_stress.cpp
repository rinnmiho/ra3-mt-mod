#include "core/alloc/tls_slab_allocator.hpp"
#include "core/base/capacity_ledger.hpp"
#include "core/base/persistent_arena.hpp"
#include "core/base/sync_primitives.hpp"
#include "core/job/job_system.hpp"
#include "core/render_frame/render_snapshot.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>
#include <windows.h>

#define CHECK(cond)                                                                         \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond);          \
            std::exit(1);                                                                   \
        }                                                                                   \
    } while (0)

namespace {

// 1. 16-thread Dekker seq_cst ShutdownGate & FlightGuard stress test
void test_dekker_shutdown_stress() {
    for (int round = 0; round < 40; ++round) {
        corona::base::ShutdownGate gate;
        gate.enable();
        std::atomic<bool> stop{false};
        std::atomic<uint64_t> entered{0};
        std::atomic<bool> resource_alive{true};

        std::vector<std::thread> threads;
        for (int t = 0; t < 16; ++t) {
            threads.emplace_back([&]() {
                while (!stop.load(std::memory_order_relaxed)) {
                    corona::base::ShutdownGate::FlightGuard fg(gate);
                    if (fg) {
                        // Must NEVER observe resource torn down while inside FlightGuard!
                        CHECK(resource_alive.load(std::memory_order_acquire));
                        entered.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            });
        }

        while (entered.load(std::memory_order_relaxed) == 0) {
            SwitchToThread();
        }
        Sleep(1);
        gate.disable_and_drain();
        // After disable_and_drain returns, ZERO threads may still be inside `if (fg)`!
        resource_alive.store(false, std::memory_order_release);
        Sleep(1);
        stop.store(true, std::memory_order_relaxed);
        for (auto& th : threads) th.join();
        CHECK(gate.in_flight_count() == 0);
        CHECK(entered.load() > 0);
    }
    std::printf("  [PASS] 16-thread Dekker seq_cst ShutdownGate stress (40 drain cycles, 0 UAF)\n");
}

// 2. 16-thread TLS Slab Allocator cross-thread alloc/free + alignment + foreign ownership check
void test_tls_slab_multithread_stress() {
    auto& alloc = corona::alloc::TlsSlabAllocator::instance();
    CHECK(alloc.init(2048)); // up to 128MB

    // Foreign pointer must NOT be claimed as owned
    int stack_dummy = 42;
    CHECK(!alloc.owns(&stack_dummy));
    CHECK(!alloc.try_free(&stack_dummy));
    CHECK(alloc.try_usable_size(&stack_dummy) == 0);

    // Alignment test
    void* p64 = alloc.alloc_aligned(48, 64);
    CHECK(p64 != nullptr);
    CHECK((reinterpret_cast<uintptr_t>(p64) & 63u) == 0);
    CHECK(alloc.owns(p64));
    CHECK(alloc.try_usable_size(p64) >= 64);
    CHECK(alloc.try_free(p64));

    // Large block fallback must increment explicit ledger counter
    const uint64_t before_large = corona::base::CapacityLedger::instance().get_fallback_count(
        corona::base::FallbackEvent::AllocLargeFallback);
    CHECK(alloc.alloc(8192) == nullptr);
    CHECK(corona::base::CapacityLedger::instance().get_fallback_count(
              corona::base::FallbackEvent::AllocLargeFallback) == before_large + 1);

    // Cross-thread producer -> consumer free stress (16 threads, 4000 blocks each = 64,000 blocks)
    constexpr int kThreads = 16;
    constexpr int kPerThread = 2000;
    std::vector<void*> shared_ptrs[kThreads];

    std::vector<std::thread> producers;
    for (int t = 0; t < kThreads; ++t) {
        shared_ptrs[t].resize(kPerThread);
        producers.emplace_back([&, t]() {
            for (int i = 0; i < kPerThread; ++i) {
                const size_t sz = 16u + ((i * 37u + t * 13u) % 2000u);
                void* p = alloc.alloc(sz);
                CHECK(p != nullptr);
                CHECK(alloc.owns(p));
                CHECK(alloc.try_usable_size(p) >= sz);
                std::memset(p, static_cast<int>((t + i) & 0xFF), sz);
                shared_ptrs[t][i] = p;
            }
        });
    }
    for (auto& th : producers) th.join();

    // Free on DIFFERENT threads (forces remote MPSC lock-free stack!)
    std::vector<std::thread> consumers;
    for (int t = 0; t < kThreads; ++t) {
        consumers.emplace_back([&, t]() {
            const int src = (t + 1) % kThreads;
            for (void* p : shared_ptrs[src]) {
                CHECK(alloc.try_free(p));
            }
            // Re-allocate on same thread to verify slab reuse
            for (int i = 0; i < 500; ++i) {
                void* q = alloc.alloc(64);
                CHECK(q != nullptr);
                CHECK(alloc.try_free(q));
            }
        });
    }
    for (auto& th : consumers) th.join();

    const auto st = alloc.snapshot_stats();
    CHECK(st.remote_frees >= static_cast<uint64_t>(kThreads * kPerThread));
    std::printf("  [PASS] 16-thread TlsSlabAllocator stress (local_allocs=%llu remote_frees=%llu sbs=%u)\n",
                static_cast<unsigned long long>(st.local_allocs),
                static_cast<unsigned long long>(st.remote_frees),
                st.superblocks_allocated);
}

// 3. Simulated large MEM_RESERVE VAD jump test (regression for 64KB-step hang on huge DXCache VADs!)
void test_vad_skip_with_large_reserve() {
    // Reserve 256MB (safe on both 32-bit and 64-bit) to verify sample_va_space jumps in O(regions), not O(pages)
    void* huge = VirtualAlloc(nullptr, 256ull * 1024 * 1024, MEM_RESERVE, PAGE_NOACCESS);
    CHECK(huge != nullptr);
    LARGE_INTEGER freq{}, t0{}, t1{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    const auto snap = corona::base::sample_va_space(150);
    QueryPerformanceCounter(&t1);
    VirtualFree(huge, 0, MEM_RELEASE);

    const double ms = static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
    CHECK(!snap.timed_out);
    CHECK(snap.total_reserved_bytes >= 256ull * 1024 * 1024);
    CHECK(ms < 50.0); // Must finish in < 1-5ms, NOT seconds!
    std::printf("  [PASS] VAD-skipping VA sampler with 256MB MEM_RESERVE (%.2f ms, %u regions)\n",
                ms, snap.regions_scanned);
}

// 4. Concurrent triple-buffered RenderSnapshotRing producer/consumer stress
void test_render_ring_stress() {
    corona::render_frame::RenderSnapshotRing ring;
    CHECK(ring.init(512));
    std::atomic<bool> consumer_ready{false};
    std::atomic<bool> done{false};
    std::atomic<uint64_t> consumed{0};

    std::thread consumer([&]() {
        consumer_ready.store(true, std::memory_order_release);
        uint64_t last_tick = 0;
        auto try_consume = [&]() {
            if (const auto* s = ring.acquire_latest()) {
                CHECK(s->sim_tick > last_tick);
                CHECK(s->drawable_count == 64);
                CHECK(s->drawables[0].drawable_id == static_cast<uint32_t>(s->sim_tick));
                last_tick = s->sim_tick;
                consumed.fetch_add(1, std::memory_order_relaxed);
            }
        };
        while (!done.load(std::memory_order_acquire)) {
            try_consume();
        }
        try_consume(); // Final drain guarantees at least the last published frame is observed
    });

    while (!consumer_ready.load(std::memory_order_acquire)) {
        corona::base::cpu_pause();
    }

    for (uint64_t tick = 1; tick <= 5000; ++tick) {
        auto& w = ring.begin_write();
        w.sim_tick = tick;
        w.drawable_count = 64;
        w.drawables[0].drawable_id = static_cast<uint32_t>(tick);
        ring.publish_write();
    }
    done.store(true, std::memory_order_release);
    consumer.join();
    CHECK(consumed.load() > 0);
    std::printf("  [PASS] Lock-free RenderSnapshotRing concurrent stress (5000 published, %llu consumed)\n",
                static_cast<unsigned long long>(consumed.load()));
}

} // namespace

int main() {
    std::printf("=== CoronaMT Concurrency & Stability Stress Tests (%zu-bit) ===\n", sizeof(void*) * 8);
    test_dekker_shutdown_stress();
    test_tls_slab_multithread_stress();
    test_vad_skip_with_large_reserve();
    test_render_ring_stress();
    std::printf("ALL CONCURRENCY & STRESS TESTS PASSED!\n");
    return 0;
}

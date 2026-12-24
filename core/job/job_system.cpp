#include "core/job/job_system.hpp"
#include <algorithm>
#include <vector>
#include <windows.h>

namespace corona::job {

namespace {
using WaitOnAddressFn = BOOL(WINAPI*)(volatile VOID*, PVOID, SIZE_T, DWORD);
using WakeByAddressAllFn = VOID(WINAPI*)(PVOID);
} // namespace

CcdTopology detect_ccd_topology() noexcept {
    CcdTopology topo{};
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    topo.logical_cpus = si.dwNumberOfProcessors > 0 ? si.dwNumberOfProcessors : 1;

    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationCache, nullptr, &len);
    if (len > 0) {
        std::vector<uint8_t> buf(len);
        if (GetLogicalProcessorInformationEx(
                RelationCache,
                reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()),
                &len)) {
            uint64_t l3_masks[8]{};
            uint32_t l3_sizes[8]{};
            uint32_t l3_count = 0;
            DWORD off = 0;
            while (off < len) {
                auto* info = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data() + off);
                if (info->Relationship == RelationCache && info->Cache.Level == 3) {
                    const uint64_t mask = static_cast<uint64_t>(info->Cache.GroupMask.Mask);
                    bool dup = false;
                    for (uint32_t i = 0; i < l3_count; ++i) {
                        if (l3_masks[i] == mask) { dup = true; break; }
                    }
                    if (!dup && l3_count < 8) {
                        l3_masks[l3_count] = mask;
                        l3_sizes[l3_count] = info->Cache.CacheSize;
                        ++l3_count;
                    }
                }
                if (info->Size == 0) break;
                off += info->Size;
            }
            if (l3_count > 0) {
                topo.l3_groups = l3_count;
                // Prefer the largest L3 group (e.g. 96MB 3D V-Cache CCD0 on 9955HX3D!) as ccd0_mask
                uint32_t best = 0;
                for (uint32_t i = 1; i < l3_count; ++i) {
                    if (l3_sizes[i] > l3_sizes[best]) best = i;
                }
                topo.ccd0_mask = l3_masks[best];
                for (uint32_t i = 0; i < l3_count; ++i) {
                    if (i != best) topo.ccd1_mask |= l3_masks[i];
                }
            }
        }
    }

    if (topo.ccd0_mask == 0) {
        const uint32_t half = std::max(1u, topo.logical_cpus / 2u);
        for (uint32_t i = 0; i < half && i < 64; ++i) topo.ccd0_mask |= (1ull << i);
        for (uint32_t i = half; i < topo.logical_cpus && i < 64; ++i) topo.ccd1_mask |= (1ull << i);
    }
    return topo;
}

bool JobSystem::init(uint32_t worker_count, uint64_t affinity_mask, size_t per_worker_arena_bytes) noexcept {
    if (running_.load(std::memory_order_seq_cst)) {
        return true;
    }
    if (worker_count >= base::kMaxWorkers) {
        worker_count = base::kMaxWorkers - 1;
    }

    // CRITICAL LESSON: WaitOnAddress / WakeByAddressAll live in kernelbase.dll (NOT kernel32.dll!)
    HMODULE h_kb = GetModuleHandleW(L"kernelbase.dll");
    if (!h_kb) {
        h_kb = LoadLibraryW(L"kernelbase.dll");
    }
    if (h_kb) {
        wait_on_address_fn_ = reinterpret_cast<void*>(GetProcAddress(h_kb, "WaitOnAddress"));
        wake_all_fn_ = reinterpret_cast<void*>(GetProcAddress(h_kb, "WakeByAddressAll"));
        has_wait_on_address_ = (wait_on_address_fn_ != nullptr && wake_all_fn_ != nullptr);
    }

    if (!caller_arena_.init(per_worker_arena_bytes)) {
        return false;
    }

    worker_count_ = worker_count;
    batch_epoch_.store(0, std::memory_order_seq_cst);
    running_.store(true, std::memory_order_seq_cst);

    // Collect individual core bits from affinity_mask for even distribution
    uint64_t core_bits[64]{};
    uint32_t core_cnt = 0;
    for (uint32_t b = 0; b < 64; ++b) {
        if (affinity_mask & (1ull << b)) {
            core_bits[core_cnt++] = (1ull << b);
        }
    }

    for (uint32_t i = 0; i < worker_count_; ++i) {
        auto& w = workers_[i];
        w.owner = this;
        w.worker_idx = i;
        w.pin_mask = (core_cnt > 0) ? affinity_mask : 0;
        if (!w.arena.init(per_worker_arena_bytes)) {
            shutdown();
            return false;
        }
        // Explicit 256KB stack to protect 32-bit virtual address space!
        HANDLE h = CreateThread(nullptr, 256 * 1024, &JobSystem::worker_entry, &w, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
        if (!h) {
            worker_count_ = i;
            shutdown();
            return false;
        }
        if (affinity_mask != 0) {
            SetThreadAffinityMask(h, static_cast<DWORD_PTR>(affinity_mask));
        }
        w.thread_handle = h;
    }
    return true;
}

void JobSystem::shutdown() noexcept {
    if (!running_.exchange(false, std::memory_order_seq_cst)) {
        return;
    }
    batch_epoch_.fetch_add(1, std::memory_order_seq_cst);
    wake_all_workers();

    for (uint32_t i = 0; i < worker_count_; ++i) {
        if (workers_[i].thread_handle) {
            WaitForSingleObject(static_cast<HANDLE>(workers_[i].thread_handle), 5000);
            CloseHandle(static_cast<HANDLE>(workers_[i].thread_handle));
            workers_[i].thread_handle = nullptr;
        }
    }
    worker_count_ = 0;
}

unsigned long __stdcall JobSystem::worker_entry(void* param) noexcept {
    auto* slot = static_cast<WorkerSlot*>(param);
    slot->owner->worker_loop(slot->worker_idx);
    return 0;
}

void JobSystem::wait_for_epoch(uint32_t seen_epoch) noexcept {
    if (has_wait_on_address_) {
        auto fn = reinterpret_cast<WaitOnAddressFn>(wait_on_address_fn_);
        uint32_t undesired = seen_epoch;
        fn(&batch_epoch_, &undesired, sizeof(uint32_t), 50);
    } else {
        SwitchToThread();
    }
}

void JobSystem::wake_all_workers() noexcept {
    if (has_wait_on_address_) {
        auto fn = reinterpret_cast<WakeByAddressAllFn>(wake_all_fn_);
        fn(&batch_epoch_);
    }
}

void JobSystem::execute_current_batch(uint32_t worker_idx, base::PersistentArena& arena) noexcept {
    const uint32_t total = cur_count_;
    const uint32_t grain = cur_grain_;
    RangeFn fn = cur_fn_;
    void* ctx = cur_ctx_;
    arena.reset();

    for (;;) {
        const uint32_t begin = next_item_.fetch_add(grain, std::memory_order_relaxed);
        if (begin >= total) break;
        const uint32_t end = (begin + grain < total) ? (begin + grain) : total;
        fn(worker_idx, begin, end, arena, ctx);
    }
}

void JobSystem::worker_loop(uint32_t worker_idx) noexcept {
    uint32_t seen_epoch = 0;
    auto& arena = workers_[worker_idx].arena;

    for (;;) {
        uint32_t cur_epoch = batch_epoch_.load(std::memory_order_seq_cst);
        if (cur_epoch == seen_epoch) {
            if (!running_.load(std::memory_order_seq_cst)) {
                break;
            }
            // Brief spin before kernel sleep for ultra-low fork latency (~2us)
            for (int spin = 0; spin < 128; ++spin) {
                base::cpu_pause();
                cur_epoch = batch_epoch_.load(std::memory_order_acquire);
                if (cur_epoch != seen_epoch || !running_.load(std::memory_order_seq_cst)) break;
            }
            if (cur_epoch == seen_epoch) {
                if (!running_.load(std::memory_order_seq_cst)) break;
                wait_for_epoch(seen_epoch);
                continue;
            }
        }
        seen_epoch = cur_epoch;
        if (!running_.load(std::memory_order_seq_cst)) {
            break;
        }
        execute_current_batch(worker_idx, arena);
        active_workers_.fetch_sub(1, std::memory_order_seq_cst);
    }
}

void JobSystem::parallel_for(uint32_t count, uint32_t grain, RangeFn fn, void* user_ctx) noexcept {
    if (count == 0 || !fn) return;
    if (grain == 0) grain = 1;

    if (!running_.load(std::memory_order_seq_cst) || worker_count_ == 0 || count <= grain) {
        caller_arena_.reset();
        fn(0, 0, count, caller_arena_, user_ctx);
        return;
    }

    dispatch_lock_.lock();
    cur_fn_ = fn;
    cur_ctx_ = user_ctx;
    cur_count_ = count;
    cur_grain_ = grain;
    next_item_.store(0, std::memory_order_relaxed);
    active_workers_.store(worker_count_, std::memory_order_seq_cst);

    batch_epoch_.fetch_add(1, std::memory_order_seq_cst);
    wake_all_workers();

    // Caller helps drain work on its own thread (worker_idx = worker_count_)
    execute_current_batch(worker_count_, caller_arena_);

    // Wait for all workers to finish current batch
    while (active_workers_.load(std::memory_order_seq_cst) > 0) {
        base::cpu_pause();
    }
    dispatch_lock_.unlock();
}

} // namespace corona::job

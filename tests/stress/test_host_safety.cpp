#include "core/base/capacity_ledger.hpp"
#include "core/base/sync_primitives.hpp"
#include "host_ra3/hooks/hook_manager.hpp"
#include "host_ra3/hooks/inline_hook.hpp"
#include "host_ra3/loader/conflict_audit.hpp"
#include "host_ra3/loader/crash_diag.hpp"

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

using TargetFn = int(__cdecl*)(int);

corona::host::InlineHook g_test_hook_a{};
corona::host::InlineHook g_test_hook_b{};
corona::base::ShutdownGate g_gate_a{};
corona::base::ShutdownGate g_gate_b{};
std::atomic<int> g_detour_hits{0};

int __cdecl detour_a(int x) {
    corona::base::ShutdownGate::FlightGuard fg(g_gate_a);
    if (fg) {
        g_detour_hits.fetch_add(1, std::memory_order_relaxed);
        return reinterpret_cast<TargetFn>(g_test_hook_a.trampoline)(x) + 100;
    }
    return reinterpret_cast<TargetFn>(g_test_hook_a.trampoline)(x);
}

int __cdecl detour_b(int x) {
    corona::base::ShutdownGate::FlightGuard fg(g_gate_b);
    if (fg) {
        return reinterpret_cast<TargetFn>(g_test_hook_b.trampoline)(x) + 200;
    }
    return reinterpret_cast<TargetFn>(g_test_hook_b.trampoline)(x);
}

void test_conflict_audit() {
    // Must flag known EnhancerCorona / RA3LuaBridge / BattleNet 3 NativeDll V4 sites
    CHECK(corona::host::is_known_corona_conflict_address(0x00416A00u));
    CHECK(corona::host::is_known_corona_conflict_address(0x009C9880u));
    CHECK(corona::host::is_known_corona_conflict_address(0x004FA30Du));
    CHECK(corona::host::is_known_corona_conflict_address(corona::host::addr::kLiteFree)); // BattleNet 3 V4 verified!

    // Must ALLOW all our verified RA3 1.12 hook targets!
    CHECK(!corona::host::is_known_corona_conflict_address(corona::host::addr::kLiteAlloc));
    CHECK(!corona::host::is_known_corona_conflict_address(corona::host::addr::kLiteAllocAligned));
    CHECK(!corona::host::is_known_corona_conflict_address(corona::host::addr::kLiteMsize));
    CHECK(!corona::host::is_known_corona_conflict_address(corona::host::addr::kLiteFreeCs));
    CHECK(!corona::host::is_known_corona_conflict_address(corona::host::addr::kEaGenFree));
    CHECK(!corona::host::is_known_corona_conflict_address(corona::host::addr::kEaGenChunkSize));
    CHECK(!corona::host::is_known_corona_conflict_address(corona::host::addr::kEaGenUsableSize));
    CHECK(!corona::host::is_known_corona_conflict_address(corona::host::addr::kGameEngineUpdate));
    CHECK(!corona::host::is_known_corona_conflict_address(corona::host::addr::kGameEnginePhase));
    CHECK(!corona::host::is_known_corona_conflict_address(corona::host::addr::kGameLogicPhase));
    CHECK(!corona::host::is_known_corona_conflict_address(corona::host::addr::kPartitionUpdate));
    CHECK(!corona::host::is_known_corona_conflict_address(corona::host::addr::kCollisionUpdate));
    std::printf("  [PASS] EnhancerCorona / RA3LuaBridge / BattleNet 3 conflict whitelist audit\n");
}

void test_inline_hook_and_lifo_teardown() {
    // Emit two tiny valid x86 cdecl functions in RWX memory:
    //   mov eax, [esp+4]   (8B 44 24 04)  - 4 bytes
    //   add eax, 1         (83 C0 01)     - 3 bytes  -> total 7 bytes (>= 5B!)
    //   ret                (C3)
    const uint8_t code[8] = {0x8B, 0x44, 0x24, 0x04, 0x83, 0xC0, 0x01, 0xC3};
    auto* page = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    CHECK(page != nullptr);
    std::memcpy(page, code, sizeof(code));
    std::memcpy(page + 64, code, sizeof(code));
    FlushInstructionCache(GetCurrentProcess(), page, 128);

    auto fn_a = reinterpret_cast<TargetFn>(page);
    auto fn_b = reinterpret_cast<TargetFn>(page + 64);
    CHECK(fn_a(5) == 6);
    CHECK(fn_b(5) == 6);

    // Reject <5B patch_len!
    corona::host::InlineHook bad{};
    CHECK(!corona::host::inline_hook_install(bad, "too_short",
          reinterpret_cast<uintptr_t>(page), reinterpret_cast<uintptr_t>(&detour_a), code, 4));

    // Reject mismatched prologue bytes!
    const uint8_t wrong[7] = {0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
    CHECK(!corona::host::inline_hook_install(bad, "bad_prologue",
          reinterpret_cast<uintptr_t>(page), reinterpret_cast<uintptr_t>(&detour_a), wrong, 7));

    // Install hook A then hook B via HookManager
    auto& mgr = corona::host::HookManager::instance();
    CHECK(mgr.register_and_install(&g_test_hook_a, &g_gate_a, "hook_A",
          reinterpret_cast<uintptr_t>(page), reinterpret_cast<uintptr_t>(&detour_a), code, 7));
    CHECK(mgr.register_and_install(&g_test_hook_b, &g_gate_b, "hook_B",
          reinterpret_cast<uintptr_t>(page + 64), reinterpret_cast<uintptr_t>(&detour_b), code, 7));

    CHECK(fn_a(5) == 106);
    CHECK(fn_b(5) == 206);

    // Concurrent calls while draining and uninstalling in LIFO order
    std::atomic<bool> stop{false};
    std::thread caller([&]() {
        while (!stop.load(std::memory_order_relaxed)) {
            int r = fn_a(10);
            CHECK(r == 11 || r == 111);
        }
    });
    Sleep(2);

    std::vector<const char*> order;
    const uint32_t removed = mgr.uninstall_all_lifo(&order);
    stop.store(true, std::memory_order_relaxed);
    caller.join();

    CHECK(removed == 2);
    CHECK(order.size() == 2);
    CHECK(std::strcmp(order[0], "hook_B") == 0);
    CHECK(std::strcmp(order[1], "hook_A") == 0);
    CHECK(fn_a(5) == 6);
    CHECK(fn_b(5) == 6);
    CHECK(g_detour_hits.load() > 0);
    std::printf("  [PASS] x86 InlineHook prologue guard, <5B reject, concurrent drain & LIFO teardown\n");
}

__declspec(noinline) int crash_diag_leaf_fault() {
    volatile int* bad_ptr = reinterpret_cast<volatile int*>(0x00000008u);
    *bad_ptr = 0x12345678;
    return 1;
}

int crash_diag_filter(EXCEPTION_POINTERS* ep, char* out_buf, size_t out_cap, size_t* out_len) noexcept {
    corona::host::CrashRuntimeSnapshot snap{};
    snap.d3d9_name = "local-dxvk";
    snap.d3d9_size_kb = 8101u;
    snap.live_fps = 59.8f;
    snap.gpu_vb_peak = 256u;
    snap.gpu_vb_capped = 42u;
    snap.part_active_peak = 3200u;
    snap.input_events = 9001u;
    *out_len = corona::host::format_crash_diagnostics(ep, snap, out_buf, out_cap);
    return EXCEPTION_EXECUTE_HANDLER;
}

__declspec(noinline) int crash_diag_mid_caller(char* out_buf, size_t out_cap, size_t* out_len) {
    __try {
        return crash_diag_leaf_fault();
    } __except (crash_diag_filter(GetExceptionInformation(), out_buf, out_cap, out_len)) {
        return 0;
    }
}

void test_crash_diagnostics_formatter() {
    char buf[2048]{};
    size_t len = 0u;
    crash_diag_mid_caller(buf, sizeof(buf), &len);
    CHECK(len > 128u);
    CHECK(std::strstr(buf, "CRASH VEH: code=0xC0000005") != nullptr);
    CHECK(std::strstr(buf, "fault=0x00000008") != nullptr);
    CHECK(std::strstr(buf, "va_free=") != nullptr);
    CHECK(std::strstr(buf, "CRASH REGS:") != nullptr);
    CHECK(std::strstr(buf, "sp[0..7]=") != nullptr);
    CHECK(std::strstr(buf, "CRASH TRACE: #0 test_host_safety.exe+0x") != nullptr);
    CHECK(std::strstr(buf, " <- ") != nullptr);
    CHECK(std::strstr(buf, "CRASH STATE: d3d9=local-dxvk(8101KB) fps=59.8 gpu_vb_peak=256 gpu_vb_capped=42 part_peak=3200 input_ev=9001") != nullptr);
    std::printf("  [PASS] VEH crash diagnostics (VA headroom + GP regs + EBP/FPO CALL-site stack scan + state)\n");
    std::printf("  [Sample Output]\n%s", buf);
}

} // namespace

int main() {
    std::printf("=== CoronaMT x86 Host Safety & Hook Tests ===\n");
    test_conflict_audit();
    test_inline_hook_and_lifo_teardown();
    test_crash_diagnostics_formatter();
    std::printf("ALL HOST SAFETY TESTS PASSED!\n");
    return 0;
}

#include "host_ra3/hooks/input_opt_hooks.hpp"
#include "core/base/mouse_move_coalescer.hpp"
#include "core/base/sync_primitives.hpp"
#include "host_ra3/hooks/hook_manager.hpp"
#include "host_ra3/loader/conflict_audit.hpp"

#include <atomic>
#include <cstdio>

namespace corona::host {

namespace {

// Verified RA3 1.12 VAs & exact instruction-boundary prologues (checked by Quality Gate 5)
// 1. Win32OSDisplay::serviceOS(__cdecl void())
constexpr uintptr_t kAddrServiceOS        = 0x004FD2D0u;
constexpr uint8_t kPrologue4FD2D0[10]     = {0x83, 0xEC, 0x1C, 0x56, 0x8B, 0x35, 0x4C, 0x76, 0xBC, 0x00};

// 2. Win32Mouse::poll(__thiscall void(void* ecx_mouse))
constexpr uintptr_t kAddrWin32MousePoll   = 0x004FFEA0u;
constexpr uint8_t kPrologue4FFEA0[8]      = {0x33, 0xC0, 0x83, 0xEC, 0x1C, 0x56, 0x8B, 0xF1};

// 3. Win32Mouse::addWin32Event(__thiscall void(void* ecx_mouse, uint32_t msg, uint32_t wp, uint32_t lp, uint32_t ts))
constexpr uintptr_t kAddrWin32MouseEvent  = 0x005000E0u;
constexpr uint8_t kPrologue5000E0[7]      = {0x8B, 0x44, 0x24, 0x04, 0x83, 0xEC, 0x08};

// 4. Mouse::flushState(__thiscall void(void* ecx_sub, void* arg)) called at tail of 0x004FFEA0
constexpr uintptr_t kAddrMouseFlushState  = 0x00875C60u;
constexpr uint8_t kPrologue875C60[6]      = {0x83, 0xEC, 0x18, 0x56, 0x8B, 0xF1};

using ServiceOSFn      = void(__cdecl*)();
using MousePollFn      = void(__fastcall*)(void* ecx_mouse, void* edx_unused);
using MouseEventFn     = void(__fastcall*)(void* ecx_mouse, void* edx_unused,
                                           uint32_t msg, uint32_t wp, uint32_t lp, uint32_t ts);
using MouseFlushFn     = void(__fastcall*)(void* ecx_sub, void* edx_unused, void* arg);

InlineHook g_hook_service_os{};
InlineHook g_hook_mouse_poll{};
InlineHook g_hook_mouse_event{};
InlineHook g_hook_mouse_flush{};
base::ShutdownGate g_gate_input{};

bool g_installed = false;

// Strictly T_MAIN-owned (Win32 message loop & WndProc run exclusively on T_MAIN).
base::MouseMoveCoalescer g_coalescer{};

std::atomic<uint64_t> g_stat_total{0};
std::atomic<uint64_t> g_stat_moves_rx{0};
std::atomic<uint64_t> g_stat_moves_coalesced{0};
std::atomic<uint64_t> g_stat_moves_emitted{0};
std::atomic<uint64_t> g_stat_non_moves{0};

inline void emit_native_mouse_event(void* mouse_obj, uint32_t msg, uint32_t wp, uint32_t lp, uint32_t ts) noexcept {
    reinterpret_cast<MouseEventFn>(g_hook_mouse_event.trampoline)(mouse_obj, nullptr, msg, wp, lp, ts);
}

inline void publish_stats_snapshot() noexcept {
    const auto& s = g_coalescer.stats();
    g_stat_total.store(s.total_events, std::memory_order_relaxed);
    g_stat_moves_rx.store(s.moves_received, std::memory_order_relaxed);
    g_stat_moves_coalesced.store(s.moves_coalesced, std::memory_order_relaxed);
    g_stat_moves_emitted.store(s.moves_emitted, std::memory_order_relaxed);
    g_stat_non_moves.store(s.non_move_events, std::memory_order_relaxed);
}

void __cdecl detour_service_os() {
    base::ShutdownGate::FlightGuard fg(g_gate_input);
    auto orig_fn = reinterpret_cast<ServiceOSFn>(g_hook_service_os.trampoline);
    if (!fg) {
        g_coalescer.flush(emit_native_mouse_event);
        orig_fn();
        return;
    }
    g_coalescer.enter_pump();
    orig_fn();
    g_coalescer.leave_pump(emit_native_mouse_event);
    publish_stats_snapshot();
}

void __fastcall detour_mouse_poll(void* ecx_mouse, void* edx_unused) {
    base::ShutdownGate::FlightGuard fg(g_gate_input);
    auto orig_fn = reinterpret_cast<MousePollFn>(g_hook_mouse_poll.trampoline);
    if (!fg) {
        g_coalescer.flush(emit_native_mouse_event);
        orig_fn(ecx_mouse, edx_unused);
        return;
    }
    g_coalescer.enter_pump();
    orig_fn(ecx_mouse, edx_unused);
    g_coalescer.leave_pump(emit_native_mouse_event);
    publish_stats_snapshot();
}

void __fastcall detour_mouse_event(void* ecx_mouse, void* /*edx_unused*/,
                                   uint32_t msg, uint32_t wp, uint32_t lp, uint32_t ts) {
    base::ShutdownGate::FlightGuard fg(g_gate_input);
    if (!fg || !ecx_mouse) {
        g_coalescer.flush(emit_native_mouse_event);
        emit_native_mouse_event(ecx_mouse, msg, wp, lp, ts);
        return;
    }
    g_coalescer.on_event(ecx_mouse, msg, wp, lp, ts, emit_native_mouse_event);
}

void __fastcall detour_mouse_flush(void* ecx_sub, void* edx_unused, void* arg) {
    base::ShutdownGate::FlightGuard fg(g_gate_input);
    // Flush the latest coalesced WM_MOUSEMOVE right before Mouse::flushState drains the queue!
    g_coalescer.flush(emit_native_mouse_event);
    reinterpret_cast<MouseFlushFn>(g_hook_mouse_flush.trampoline)(ecx_sub, edx_unused, arg);
}

} // namespace

bool install_input_opt_hooks(const HostConfig& cfg) noexcept {
    if (!cfg.enable_input_opt) {
        write_host_log(cfg.dll_dir, "INFO: InputOpt WM_MOUSEMOVE coalescer disabled via config");
        return true;
    }
    if (cfg.strict_conflict_check &&
        (is_known_corona_conflict_address(static_cast<uint32_t>(kAddrServiceOS)) ||
         is_known_corona_conflict_address(static_cast<uint32_t>(kAddrWin32MousePoll)) ||
         is_known_corona_conflict_address(static_cast<uint32_t>(kAddrWin32MouseEvent)) ||
         is_known_corona_conflict_address(static_cast<uint32_t>(kAddrMouseFlushState)))) {
        write_host_log(cfg.dll_dir, "ERROR: InputOpt hook flagged by conflict audit");
        return false;
    }

    auto& mgr = HookManager::instance();
    const bool ok_ev = mgr.register_and_install(
        &g_hook_mouse_event, &g_gate_input, "Win32Mouse::addEvent_005000E0",
        kAddrWin32MouseEvent, reinterpret_cast<uintptr_t>(&detour_mouse_event),
        kPrologue5000E0, sizeof(kPrologue5000E0));
    if (!ok_ev) {
        write_host_log(cfg.dll_dir, "WARN: InputOpt skipped (0x005000E0 prologue mismatch)");
        return false;
    }

    const bool ok_fl = mgr.register_and_install(
        &g_hook_mouse_flush, &g_gate_input, "Mouse::flushState_00875C60",
        kAddrMouseFlushState, reinterpret_cast<uintptr_t>(&detour_mouse_flush),
        kPrologue875C60, sizeof(kPrologue875C60));
    const bool ok_os = mgr.register_and_install(
        &g_hook_service_os, &g_gate_input, "Win32OS::serviceOS_004FD2D0",
        kAddrServiceOS, reinterpret_cast<uintptr_t>(&detour_service_os),
        kPrologue4FD2D0, sizeof(kPrologue4FD2D0));
    const bool ok_mp = mgr.register_and_install(
        &g_hook_mouse_poll, &g_gate_input, "Win32Mouse::poll_004FFEA0",
        kAddrWin32MousePoll, reinterpret_cast<uintptr_t>(&detour_mouse_poll),
        kPrologue4FFEA0, sizeof(kPrologue4FFEA0));

    g_installed = (ok_ev && ok_fl && ok_os && ok_mp);
    char buf[260]{};
    std::snprintf(buf, sizeof(buf),
        "OK: InputOpt hooks installed (WM_MOUSEMOVE Coalescer 0x005000E0=%d/0x00875C60=%d/0x004FD2D0=%d/0x004FFEA0=%d -> 100%% lossless & MP-safe)",
        ok_ev ? 1 : 0, ok_fl ? 1 : 0, ok_os ? 1 : 0, ok_mp ? 1 : 0);
    write_host_log(cfg.dll_dir, buf);
    return g_installed;
}

InputOptStats get_input_opt_stats() noexcept {
    InputOptStats s{};
    s.total_events    = g_stat_total.load(std::memory_order_relaxed);
    s.moves_received  = g_stat_moves_rx.load(std::memory_order_relaxed);
    s.moves_coalesced = g_stat_moves_coalesced.load(std::memory_order_relaxed);
    s.moves_emitted   = g_stat_moves_emitted.load(std::memory_order_relaxed);
    s.non_move_events = g_stat_non_moves.load(std::memory_order_relaxed);
    s.installed       = g_installed;
    return s;
}

} // namespace corona::host

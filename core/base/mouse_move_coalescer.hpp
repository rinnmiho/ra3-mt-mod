#pragma once

#include <cstdint>

namespace corona::base {

// Pure, zero-heap, 100% client-side WM_MOUSEMOVE coalescer for high-polling-rate mice
// (1000Hz-8000Hz) on the 2008 RA3 SAGE engine.
//
// Invariants:
// 1. NEVER drops, delays, or reorders any non-move mouse event (L/R/M down/up, double-click, wheel).
// 2. Always flushes the latest pending WM_MOUSEMOVE immediately before any click/wheel event,
//    before Mouse::flushState (0x00875C60), and before leaving the Win32 message pump.
// 3. Reentrancy-safe: clears pending state before invoking emit_fn.
// 4. Outside an active message pump (pump_depth == 0), passes all events straight through.
class MouseMoveCoalescer {
public:
    static constexpr uint32_t kWmMouseMove = 0x0200u;

    struct Stats {
        uint64_t total_events = 0u;
        uint64_t moves_received = 0u;
        uint64_t moves_coalesced = 0u;
        uint64_t moves_emitted = 0u;
        uint64_t non_move_events = 0u;
    };

    void enter_pump() noexcept {
        ++pump_depth_;
    }

    template <typename EmitFn>
    void leave_pump(EmitFn&& emit_fn) noexcept {
        if (pump_depth_ > 0u) {
            --pump_depth_;
        }
        if (pump_depth_ == 0u) {
            flush(emit_fn);
        }
    }

    template <typename EmitFn>
    void flush(EmitFn&& emit_fn) noexcept {
        if (!pending_active_) return;
        void* const m = pending_mouse_;
        const uint32_t wp = pending_wparam_;
        const uint32_t lp = pending_lparam_;
        const uint32_t ts = pending_time_;
        pending_active_ = false;
        pending_mouse_ = nullptr;
        ++stats_.moves_emitted;
        emit_fn(m, kWmMouseMove, wp, lp, ts);
    }

    template <typename EmitFn>
    void on_event(void* mouse_obj, uint32_t msg, uint32_t wparam, uint32_t lparam, uint32_t timestamp,
                  EmitFn&& emit_fn) noexcept {
        ++stats_.total_events;
        if (msg == kWmMouseMove) {
            ++stats_.moves_received;
            if (pump_depth_ > 0u) {
                if (pending_active_) {
                    if (pending_mouse_ == mouse_obj) {
                        pending_wparam_ = wparam;
                        pending_lparam_ = lparam;
                        pending_time_ = timestamp;
                        ++stats_.moves_coalesced;
                        return;
                    }
                    flush(emit_fn);
                }
                pending_mouse_ = mouse_obj;
                pending_wparam_ = wparam;
                pending_lparam_ = lparam;
                pending_time_ = timestamp;
                pending_active_ = true;
                return;
            }
            flush(emit_fn);
            ++stats_.moves_emitted;
            emit_fn(mouse_obj, msg, wparam, lparam, timestamp);
            return;
        }

        // Non-move event (button down/up, double-click, wheel):
        // Flush exact latest cursor position first, then emit immediately!
        flush(emit_fn);
        ++stats_.non_move_events;
        emit_fn(mouse_obj, msg, wparam, lparam, timestamp);
    }

    void reset() noexcept {
        pump_depth_ = 0u;
        pending_active_ = false;
        pending_mouse_ = nullptr;
        stats_ = Stats{};
    }

    bool has_pending_move() const noexcept { return pending_active_; }
    uint32_t pump_depth() const noexcept { return pump_depth_; }
    const Stats& stats() const noexcept { return stats_; }

private:
    uint32_t pump_depth_ = 0u;
    bool pending_active_ = false;
    void* pending_mouse_ = nullptr;
    uint32_t pending_wparam_ = 0u;
    uint32_t pending_lparam_ = 0u;
    uint32_t pending_time_ = 0u;
    Stats stats_{};
};

} // namespace corona::base

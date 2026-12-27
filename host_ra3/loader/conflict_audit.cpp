#include "host_ra3/loader/conflict_audit.hpp"
#include "core/base/capacity_ledger.hpp"
#include <cstring>
#include <windows.h>

namespace corona::host {

namespace {
// Key EnhancerCorona.dll (FUN_10070ab0) & RA3LuaBridge.dll (FUN_10041f80/100212b0)
// conflict addresses near our hook domains (allocator wrappers, render init, GameLogic mid-text).
constexpr uint32_t kKnownConflictAddrs[] = {
    0x00416830u,                           // RA3BattleNet NativeDll.dll V4 verified prologue (0x00416830)
    0x00416970u, 0x00416A00u, 0x00418270u, // EnhancerCorona allocator callers
    0x004FA30Du,                           // EnhancerCorona mid-GameLogic
    0x00602F50u, 0x0062C500u,              // EnhancerCorona engine hooks
    0x009C9880u, 0x009C9930u,              // EnhancerCorona D3D9 / render hooks
    0x006DD950u, 0x00717A60u, 0x0098ACB0u, // EnhancerCorona feature hooks
    0x009170C0u, 0x00919C30u,
    0x00521DC0u, 0x00539B20u, 0x005CCE80u,
    0x00403E30u, 0x0040A2B0u, 0x0040A830u, // RA3LuaBridge hooks
    0x0073C780u, 0x007C3640u, 0x00837E90u
};
} // namespace

bool is_known_corona_conflict_address(uint32_t va) noexcept {
    for (uint32_t c : kKnownConflictAddrs) {
        // Reject if within 8 bytes of a known EnhancerCorona / RA3LuaBridge hook site
        if (va >= c - 4 && va <= c + 7) {
            base::CapacityLedger::instance().record_fallback(base::FallbackEvent::HookConflictDetected);
            return true;
        }
    }
    return false;
}

bool verify_ra3_112_image() noexcept {
    HMODULE exe = GetModuleHandleW(nullptr);
    if (!exe) return false;
    const auto base = reinterpret_cast<uintptr_t>(exe);
    if (base != kRa3_112_ImageBase) return false;

    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    if (nt->FileHeader.TimeDateStamp == kRa3_112_Timestamp) return true;

    // Fallback for cracked / 60-FPS-patched / SecuROM-unpacked RA3 1.12 executables
    // whose PE timestamp differs from 0x4A53BB67 while preserving exact 1.12 .text layout.
    static constexpr uint8_t kAnchorBeginScene[6]    = {0x83, 0xEC, 0x30, 0x56, 0x8B, 0xF1}; // 0x009CCF40
    static constexpr uint8_t kAnchorAddPointLight[6] = {0x83, 0xEC, 0x3C, 0x8B, 0x51, 0x58}; // 0x009AFB80
    static constexpr uint8_t kAnchorRenderBucket[6]  = {0x83, 0xEC, 0x08, 0x53, 0x55, 0x57}; // 0x005BF050
    return verify_live_prologue(0x009CCF40u, kAnchorBeginScene, sizeof(kAnchorBeginScene)) &&
           verify_live_prologue(0x009AFB80u, kAnchorAddPointLight, sizeof(kAnchorAddPointLight)) &&
           verify_live_prologue(0x005BF050u, kAnchorRenderBucket, sizeof(kAnchorRenderBucket));
}

bool verify_live_prologue(uintptr_t va, const uint8_t* expected, size_t len) noexcept {
    if (!va || !expected || len < 5) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<LPCVOID>(va), &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT) return false;
    const auto* live = reinterpret_cast<const uint8_t*>(va);
    if (std::memcmp(live, expected, len) != 0) {
        base::CapacityLedger::instance().record_fallback(base::FallbackEvent::HookConflictDetected);
        return false;
    }
    return true;
}

} // namespace corona::host

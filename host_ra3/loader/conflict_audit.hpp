#pragma once

#include <cstddef>
#include <cstdint>

namespace corona::host {

// Verified RA3 1.12 PE fingerprint (ra3_1.12.game)
inline constexpr uint32_t kRa3_112_ImageBase = 0x00400000u;
inline constexpr uint32_t kRa3_112_Timestamp = 0x4A53BB67u;

// Verified RA3 1.12 target function addresses (zero collision with EnhancerCorona)
namespace addr {
inline constexpr uint32_t kLiteAlloc        = 0x00416720u; // 8B prologue, __cdecl(size_t)
inline constexpr uint32_t kLiteAllocAligned = 0x004167A0u; // 8B prologue, __cdecl(size_t, size_t, size_t)
inline constexpr uint32_t kLiteFree         = 0x00416830u; // 5B prologue, __cdecl(void*)
inline constexpr uint32_t kLiteMsize        = 0x00416880u; // 5B prologue, __cdecl(void*)
inline constexpr uint32_t kLiteFreeCs       = 0x00416C70u; // 7B prologue, __cdecl(void*, void*, size_t, CS*)
inline constexpr uint32_t kEaGenFree        = 0x00A6DDE0u; // 10B prologue, __thiscall(void*)
inline constexpr uint32_t kEaGenChunkSize   = 0x00A6D2A0u; // 7B prologue, __thiscall(void*, int)
inline constexpr uint32_t kEaGenUsableSize  = 0x00A6D230u; // 7B prologue, __thiscall(void*)
inline constexpr uint32_t kGlobalHeapCsPtr  = 0x00CD7598u; // LPCRITICAL_SECTION*
inline constexpr uint32_t kGameEngineUpdate = 0x006027D0u; // 5B prologue, __thiscall(void)
inline constexpr uint32_t kGameEnginePhase  = 0x00616130u; // 7B prologue, __thiscall(int)
inline constexpr uint32_t kGameLogicPhase   = 0x004F81F0u; // 6B prologue, __thiscall(int)
inline constexpr uint32_t kPartitionUpdate  = 0x00994E50u; // 7B prologue, __thiscall(void) inner impl (zero RA3LuaBridge conflict)
inline constexpr uint32_t kCollisionUpdate  = 0x00998880u; // 6B prologue, __thiscall(void) inner CollisionGridImpl (zero RA3LuaBridge 0x999000 conflict)
inline constexpr uint32_t kDrawableUpdate   = 0x0053A730u; // 8B prologue, __thiscall(uint8_t) Drawable::updateDrawable (zero Corona conflict)
} // namespace addr

// Checks whether a given RA3 1.12 address collides with known EnhancerCorona / RA3LuaBridge sites.
bool is_known_corona_conflict_address(uint32_t va) noexcept;

// Verifies the loaded main executable matches RA3 1.12 PE base & timestamp.
bool verify_ra3_112_image() noexcept;

// Checks whether live memory bytes at `va` still match expected untouched prologue bytes.
bool verify_live_prologue(uintptr_t va, const uint8_t* expected, size_t len) noexcept;

} // namespace corona::host

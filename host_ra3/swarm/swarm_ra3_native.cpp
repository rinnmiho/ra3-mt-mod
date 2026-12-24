#include "host_ra3/swarm/swarm_ra3_native.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <windows.h>

namespace corona::host::native_swarm {

namespace {

// 100% disassembly-verified RA3 1.12 native addresses (PE timestamp 0x4A53BB67)
constexpr uintptr_t kAddrFindThingTemplate     = 0x004A6BE0; // __cdecl(uint32_t typeHash, uint32_t instHash, void* zero)
constexpr uintptr_t kAddrCreateObject          = 0x004D8420; // __cdecl(CreateParams*)
constexpr uintptr_t kAddrCreateDrawable        = 0x00521DC0; // __cdecl(void* tmpl, void* obj, uint32_t flags, uint32_t id)
constexpr uintptr_t kAddrThingSetPos           = 0x007E3D00; // __thiscall(const float[3]) ret 4
constexpr uintptr_t kAddrThingSetOri           = 0x007E3170; // __thiscall(float radians)  ret 4
constexpr uintptr_t kAddrObjectFinalize        = 0x007451C0; // __thiscall(void)           ret
constexpr uintptr_t kAddrDrawableReplaceMCF    = 0x00528B00; // __thiscall(const uint32_t clear15[15], const uint32_t set15[15]) ret 8
constexpr uintptr_t kAddrDrawableSetColor      = 0x00528B40; // __thiscall(uint32_t argb)  ret 4
constexpr uintptr_t kAddrDrawableSetHidden     = 0x00529280; // __thiscall(uint8_t hidden) ret 4
constexpr uintptr_t kAddrTheGameClientPtr      = 0x00CDB750; // global W3DGameClient*
constexpr uintptr_t kAddrTheTacticalViewPtr    = 0x00CDB7B4; // global W3DView*
constexpr uintptr_t kAddrThePlayerListPtr      = 0x00CE8C9C; // global PlayerList*
constexpr uintptr_t kAddrGetNthPlayer          = 0x00838F60; // __thiscall(int idx)        ret 4
constexpr uintptr_t kAddrGetLocalPlayer        = 0x008393E0; // __thiscall(void)           ret
constexpr uintptr_t kAddrGetDefaultTeam        = 0x0083B300; // __thiscall(void)           ret

// Verified RA3 1.12 ModelConditionFlag enum bit indices (extracted from 0x00BD8400 table)
constexpr uint32_t kMcfDamaged             = 3u;
constexpr uint32_t kMcfReallyDamaged       = 4u;
constexpr uint32_t kMcfWeaponsetHero       = 24u;
constexpr uint32_t kMcfWeaponsetPlayerUpg  = 27u;
constexpr uint32_t kMcfWeaponsetSpecialUpg = 31u;
constexpr uint32_t kMcfFiringOrPreattackA  = 73u;
constexpr uint32_t kMcfFiringA             = 78u;
constexpr uint32_t kMcfUsingWeaponA        = 98u;
constexpr uint32_t kMcfMoving              = 143u;
constexpr uint32_t kMcfDying               = 144u;
constexpr uint32_t kMcfOverWater           = 208u;
constexpr uint32_t kMcfTurnLeft            = 238u;
constexpr uint32_t kMcfTurnRight           = 239u;
constexpr uint32_t kMcfUser1               = 283u;
constexpr uint32_t kMcfUser2               = 284u;
constexpr uint32_t kMcfTurretRotate        = 340u;
constexpr uint32_t kMcfUpgradedArmor       = 351u;
constexpr uint32_t kMcfLocomotorUpgraded   = 390u;

struct CreateParams {
    void* tmpl;
    void* team;
    uint32_t pad[6];
};

using FindThingTemplateFn   = void*(__cdecl*)(uint32_t type_hash, uint32_t inst_hash, void* zero);
using CreateObjectFn        = void*(__cdecl*)(CreateParams* params);
using CreateDrawableFn      = void*(__cdecl*)(void* tmpl, void* obj, uint32_t flags, uint32_t id);
using ThingSetPosFn         = void(__fastcall*)(void* thing, void* edx_unused, const float* pos);
using ThingSetOriFn         = void(__fastcall*)(void* thing, void* edx_unused, float radians);
using ObjectVoidFn          = void(__fastcall*)(void* obj, void* edx_unused);
using DrawableReplaceMcfFn  = void(__fastcall*)(void* drawable, void* edx_unused, const uint32_t* clear15, const uint32_t* set15);
using DrawableSetColorFn    = void(__fastcall*)(void* drawable, void* edx_unused, uint32_t argb);
using DrawableSetHiddenFn   = void(__fastcall*)(void* drawable, void* edx_unused, uint8_t hidden);
using GetNthPlayerFn        = void*(__fastcall*)(void* player_list, void* edx_unused, int idx);
using GetLocalPlayerFn      = void*(__fastcall*)(void* player_list, void* edx_unused);
using GetDefaultTeamFn      = void*(__fastcall*)(void* player, void* edx_unused);
using FxNuggetDoFn          = void(__fastcall*)(void* nugget, void* edx_unused, const float* pos3, const float* mtx3x4, void* obj_or_null, float val);

inline void set_bit_15(uint32_t bits[15], uint32_t idx) noexcept {
    const uint32_t word = idx >> 5u;
    if (word < 15u) bits[word] |= (1u << (idx & 31u));
}

} // namespace

uint32_t super_fast_hash(const char* data, uint32_t len) noexcept {
    if (!data || len == 0) return 0;
    uint32_t hash = len;
    const uint32_t rem = len & 3u;
    const uint32_t blocks = len >> 2u;
    const auto* p = reinterpret_cast<const uint8_t*>(data);
    for (uint32_t i = 0; i < blocks; ++i) {
        const uint16_t lo = static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
        const uint16_t hi = static_cast<uint16_t>(p[2] | (static_cast<uint16_t>(p[3]) << 8));
        p += 4;
        hash += lo;
        hash ^= (static_cast<uint32_t>(hi) ^ (hash << 5)) << 11;
        hash += hash >> 11;
    }
    if (rem == 3) {
        const uint16_t lo = static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
        hash += lo;
        const uint32_t c2 = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(p[2])));
        hash ^= ((c2 << 2) ^ hash) << 16;
        hash += hash >> 11;
    } else if (rem == 2) {
        const uint16_t lo = static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
        hash += lo;
        hash ^= hash << 11;
        hash += hash >> 17;
    } else if (rem == 1) {
        hash += static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(p[0])));
        hash ^= hash << 10;
        hash += hash >> 1;
    }
    hash ^= hash << 3;
    hash += hash >> 5;
    hash ^= hash << 2;
    hash += hash >> 15;
    hash ^= hash << 10;
    return hash;
}

uint32_t super_fast_hash_lower(const char* s) noexcept {
    char buf[128]{};
    uint32_t n = 0;
    while (s[n] != '\0' && n + 1 < sizeof(buf)) {
        char c = s[n];
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        buf[n++] = c;
    }
    return super_fast_hash(buf, n);
}

void build_mcf_masks(uint16_t anim_flags, uint32_t clear15[15], uint32_t set15[15]) noexcept {
    std::memset(clear15, 0, 15u * sizeof(uint32_t));
    std::memset(set15, 0, 15u * sizeof(uint32_t));
    const uint32_t controlled[] = {
        kMcfDamaged, kMcfReallyDamaged, kMcfWeaponsetHero, kMcfWeaponsetPlayerUpg,
        kMcfWeaponsetSpecialUpg, kMcfFiringOrPreattackA, kMcfFiringA,
        kMcfUsingWeaponA, kMcfMoving, kMcfDying, kMcfOverWater,
        kMcfTurnLeft, kMcfTurnRight, kMcfUser1, kMcfUser2,
        kMcfTurretRotate, kMcfUpgradedArmor, kMcfLocomotorUpgraded
    };
    for (uint32_t b : controlled) set_bit_15(clear15, b);

    if (anim_flags & corona::swarm::kAnimMoving)        set_bit_15(set15, kMcfMoving);
    if (anim_flags & corona::swarm::kAnimOverWater)     set_bit_15(set15, kMcfOverWater);
    if (anim_flags & corona::swarm::kAnimFiringA) {
        set_bit_15(set15, kMcfFiringA);
        set_bit_15(set15, kMcfFiringOrPreattackA);
        set_bit_15(set15, kMcfUsingWeaponA);
    }
    if (anim_flags & corona::swarm::kAnimDamaged)       set_bit_15(set15, kMcfDamaged);
    if (anim_flags & corona::swarm::kAnimReallyDamaged) set_bit_15(set15, kMcfReallyDamaged);
    if (anim_flags & corona::swarm::kAnimDying)         set_bit_15(set15, kMcfDying);
    if (anim_flags & corona::swarm::kAnimTurnLeft)      set_bit_15(set15, kMcfTurnLeft);
    if (anim_flags & corona::swarm::kAnimTurnRight)     set_bit_15(set15, kMcfTurnRight);
    if (anim_flags & corona::swarm::kAnimTurretRotate)  set_bit_15(set15, kMcfTurretRotate);
    if (anim_flags & corona::swarm::kAnimFullTech) {
        set_bit_15(set15, kMcfWeaponsetHero);
        set_bit_15(set15, kMcfWeaponsetPlayerUpg);
        set_bit_15(set15, kMcfWeaponsetSpecialUpg);
        set_bit_15(set15, kMcfUpgradedArmor);
        set_bit_15(set15, kMcfLocomotorUpgraded);
        set_bit_15(set15, kMcfUser1);
        set_bit_15(set15, kMcfUser2);
    }
}

bool read_live_w3d_frustum_seh(float water_z, corona::swarm::Frustum4Planes& out) noexcept {
    __try {
        const auto game_client = *reinterpret_cast<const uintptr_t*>(kAddrTheGameClientPtr);
        if (game_client < 0x00100000u || game_client > 0xFF000000u) return false;
        const auto job_arr = *reinterpret_cast<const uintptr_t*>(game_client + 0x120u);
        if (job_arr < 0x00100000u || job_arr > 0xFF000000u) return false;
        const auto frustum_ptr = *reinterpret_cast<const uintptr_t*>(job_arr + 0x18u);
        if (frustum_ptr < 0x00100000u || frustum_ptr > 0xFF000000u) return false;

        const auto* planes = reinterpret_cast<const float*>(frustum_ptr + 0x40u);
        for (int p = 0; p < 4; ++p) {
            const float nx = planes[p * 4 + 0];
            const float ny = planes[p * 4 + 1];
            const float nz = planes[p * 4 + 2];
            const float d  = planes[p * 4 + 3];
            if (!std::isfinite(nx) || !std::isfinite(ny) || !std::isfinite(nz) || !std::isfinite(d)) {
                return false;
            }
            const float len2 = nx * nx + ny * ny + nz * nz;
            if (len2 < 0.5f || len2 > 1.5f) return false;
            out.nx[p] = nx; out.ny[p] = ny; out.nz[p] = nz; out.d[p] = d;
        }

        float sum_x = 0.0f, sum_y = 0.0f;
        int valid_corners = 0;
        const int pairs[4][2] = {{0, 2}, {0, 3}, {1, 2}, {1, 3}};
        for (int k = 0; k < 4; ++k) {
            const int a = pairs[k][0], b = pairs[k][1];
            const float det = out.nx[a] * out.ny[b] - out.ny[a] * out.nx[b];
            if (std::fabs(det) < 1e-4f) continue;
            const float ra = out.d[a] - out.nz[a] * water_z;
            const float rb = out.d[b] - out.nz[b] * water_z;
            const float ix = (ra * out.ny[b] - out.ny[a] * rb) / det;
            const float iy = (out.nx[a] * rb - ra * out.nx[b]) / det;
            if (std::isfinite(ix) && std::isfinite(iy) &&
                ix > -250000.0f && ix < 250000.0f && iy > -250000.0f && iy < 250000.0f) {
                sum_x += ix; sum_y += iy; ++valid_corners;
            }
        }
        const auto view = *reinterpret_cast<const uintptr_t*>(kAddrTheTacticalViewPtr);
        if (view >= 0x00100000u && view < 0xFF000000u) {
            const float lx = *reinterpret_cast<const float*>(view + 0x0Cu);
            const float ly = *reinterpret_cast<const float*>(view + 0x10u);
            if (std::isfinite(lx) && std::isfinite(ly) && lx > 10.0f && ly > 10.0f && lx < 50000.0f && ly < 50000.0f) {
                out.look_at_x = lx;
                out.look_at_y = ly;
                out.look_at_z = water_z;
                out.valid = true;
                return true;
            }
        }
        if (valid_corners >= 2) {
            out.look_at_x = std::clamp(sum_x / static_cast<float>(valid_corners), 120.0f, 5880.0f);
            out.look_at_y = std::clamp(sum_y / static_cast<float>(valid_corners), 120.0f, 5880.0f);
            out.look_at_z = water_z;
            out.valid = true;
            return true;
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void* safe_find_asset(const char* type_name, const char* inst_name) noexcept {
    if (!type_name || !inst_name || inst_name[0] == '\0') return nullptr;
    const uint32_t type_h = super_fast_hash(type_name, static_cast<uint32_t>(std::strlen(type_name)));
    const uint32_t inst_h = super_fast_hash_lower(inst_name);
    __try {
        return reinterpret_cast<FindThingTemplateFn>(kAddrFindThingTemplate)(type_h, inst_h, nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

bool safe_probe_real_unit_stats(void* tmpl, float spawn_x, float spawn_y, float& out_max_hp) noexcept {
    __try {
        auto* pl = *reinterpret_cast<void**>(kAddrThePlayerListPtr);
        if (!pl) return false;
        void* player = reinterpret_cast<GetNthPlayerFn>(kAddrGetNthPlayer)(pl, nullptr, 0);
        if (!player) return false;
        void* team = reinterpret_cast<GetDefaultTeamFn>(kAddrGetDefaultTeam)(player, nullptr);
        if (!team) return false;

        CreateParams cp{};
        cp.tmpl = tmpl;
        cp.team = team;
        void* obj = reinterpret_cast<CreateObjectFn>(kAddrCreateObject)(&cp);
        if (!obj) return false;

        const float park[3] = {spawn_x, spawn_y, 200.0f};
        reinterpret_cast<ThingSetPosFn>(kAddrThingSetPos)(obj, nullptr, park);
        reinterpret_cast<ThingSetOriFn>(kAddrThingSetOri)(obj, nullptr, 0.0f);
        reinterpret_cast<ObjectVoidFn>(kAddrObjectFinalize)(obj, nullptr);

        const auto body = *reinterpret_cast<const uintptr_t*>(reinterpret_cast<uintptr_t>(obj) + 0x33Cu);
        if (body >= 0x00100000u && body < 0xFF000000u) {
            const float mhp = *reinterpret_cast<const float*>(body + 0x0Cu);
            if (std::isfinite(mhp) && mhp >= 25.0f && mhp <= 50000.0f) {
                out_max_hp = mhp;
                return true;
            }
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void* safe_spawn_real_local_unit(void* tmpl, float x, float y, float z, float yaw) noexcept {
    if (!tmpl) return nullptr;
    __try {
        auto* pl = *reinterpret_cast<void**>(kAddrThePlayerListPtr);
        if (!pl) return nullptr;
        void* player = reinterpret_cast<GetLocalPlayerFn>(kAddrGetLocalPlayer)(pl, nullptr);
        if (!player) {
            player = reinterpret_cast<GetNthPlayerFn>(kAddrGetNthPlayer)(pl, nullptr, 2);
        }
        if (!player) {
            player = reinterpret_cast<GetNthPlayerFn>(kAddrGetNthPlayer)(pl, nullptr, 0);
        }
        if (!player) return nullptr;
        void* team = reinterpret_cast<GetDefaultTeamFn>(kAddrGetDefaultTeam)(player, nullptr);
        if (!team) return nullptr;

        CreateParams cp{};
        cp.tmpl = tmpl;
        cp.team = team;
        void* obj = reinterpret_cast<CreateObjectFn>(kAddrCreateObject)(&cp);
        if (!obj) return nullptr;

        const float pos[3] = {x, y, z};
        reinterpret_cast<ThingSetPosFn>(kAddrThingSetPos)(obj, nullptr, pos);
        reinterpret_cast<ThingSetOriFn>(kAddrThingSetOri)(obj, nullptr, yaw);
        reinterpret_cast<ObjectVoidFn>(kAddrObjectFinalize)(obj, nullptr);
        return obj;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

bool safe_play_fxlist_pos(void* fx_list, float x, float y, float z) noexcept {
    if (!fx_list) return false;
    __try {
        const float pos[3] = {x, y, z};
        const float mtx[12] = {
            1.0f, 0.0f, 0.0f, 0.0f,
            0.0f, 1.0f, 0.0f, 0.0f,
            0.0f, 0.0f, 1.0f, 0.0f
        };
        auto* node = *reinterpret_cast<uintptr_t**>(reinterpret_cast<uintptr_t>(fx_list) + 4u);
        uint32_t guard = 0;
        while (node && guard < 16u) {
            void* nugget = reinterpret_cast<void*>(node[2]);
            if (!nugget) break;
            auto* vtbl = *reinterpret_cast<uintptr_t**>(nugget);
            if (vtbl && vtbl[1]) {
                reinterpret_cast<FxNuggetDoFn>(vtbl[1])(nugget, nullptr, pos, mtx, nullptr, 0.0f);
            }
            node = reinterpret_cast<uintptr_t*>(node[0]);
            ++guard;
        }
        return guard > 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void* safe_create_standalone_drawable(void* tmpl) noexcept {
    __try {
        void* d = reinterpret_cast<CreateDrawableFn>(kAddrCreateDrawable)(tmpl, nullptr, 0u, 0xFFFFFFFFu);
        if (d) {
            *reinterpret_cast<uint16_t*>(reinterpret_cast<uintptr_t>(d) + 0x154u) |= 0x10u;
        }
        return d;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

bool safe_sync_drawable_full(void* drawable, float x, float y, float z, float angle,
                             uint8_t hidden, bool set_hidden,
                             uint32_t team_argb, bool set_color,
                             const uint32_t* clear15, const uint32_t* set15, bool set_mcf) noexcept {
    __try {
        if (set_color) {
            reinterpret_cast<DrawableSetColorFn>(kAddrDrawableSetColor)(drawable, nullptr, team_argb);
        }
        if (!hidden) {
            const float pos[3] = {x, y, z};
            reinterpret_cast<ThingSetPosFn>(kAddrThingSetPos)(drawable, nullptr, pos);
            reinterpret_cast<ThingSetOriFn>(kAddrThingSetOri)(drawable, nullptr, angle);
            auto* flags_13f = reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(drawable) + 0x13Fu);
            *flags_13f = static_cast<uint8_t>(*flags_13f & ~0x04u);
            if (set_mcf) {
                reinterpret_cast<DrawableReplaceMcfFn>(kAddrDrawableReplaceMCF)(drawable, nullptr, clear15, set15);
            }
        }
        if (set_hidden) {
            reinterpret_cast<DrawableSetHiddenFn>(kAddrDrawableSetHidden)(drawable, nullptr, hidden);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

} // namespace corona::host::native_swarm

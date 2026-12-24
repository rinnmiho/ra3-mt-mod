#pragma once

#include "core/job/job_system.hpp"
#include <cstdint>
#include <vector>

namespace corona::swarm {

// Exact RA3 W3D camera frustum representation (4 clip planes: Left, Right, Top, Bottom).
// Matches FUN_00520490: point (x,y,z) with radius R is OUTSIDE when
//   nx*x + ny*y + nz*z - d >= R + margin.
struct Frustum4Planes {
    float nx[4]{};
    float ny[4]{};
    float nz[4]{};
    float d[4]{};
    float look_at_x = 2500.0f;
    float look_at_y = 2500.0f;
    float look_at_z = 200.0f;
    bool valid = false;
};

// Bit-packed animation state flags mapped directly to RA3/Corona ModelConditionFlags in host bridge:
//   MOVING(143), OVER_WATER(208), FIRING_A(78)+FIRING_OR_PREATTACK_A(73)+USING_WEAPON_A(98),
//   DAMAGED(3), REALLYDAMAGED(4), DYING(144), TURN_LEFT(238), TURN_RIGHT(239), TURRET_ROTATE(340)
enum AnimFlagBits : uint16_t {
    kAnimNone          = 0u,
    kAnimMoving        = 1u << 0,
    kAnimOverWater     = 1u << 1,
    kAnimFiringA       = 1u << 2,
    kAnimDamaged       = 1u << 3,
    kAnimReallyDamaged = 1u << 4,
    kAnimDying         = 1u << 5,
    kAnimTurnLeft      = 1u << 6,
    kAnimTurnRight     = 1u << 7,
    kAnimTurretRotate  = 1u << 8,
    kAnimFullTech      = 1u << 9, // WEAPONSET_HERO + PLAYER/SPECIAL_UPGRADE + UPGRADED_ARMOR + USER_1/2
};

enum class CombatFxKind : uint8_t {
    FireMuzzle = 0,
    ImpactSplash = 1,
    DeathExplosion = 2,
};

struct CombatFxEvent {
    CombatFxKind kind = CombatFxKind::FireMuzzle;
    uint8_t team_id = 0;
    uint16_t pad = 0;
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

struct PlayerCommandOrder {
    bool active = false;
    uint8_t team_id = 0;      // Which faction responds (0 = player faction)
    float target_x = 2500.0f;
    float target_y = 2500.0f;
    float radius = 900.0f;    // Rally radius around current target / fleet
};

struct SwarmConfig {
    uint32_t unit_count = 100000;
    uint32_t max_proxies = 512;           // Max live native RA3/Corona Drawable* slots
    uint32_t template_variants = 1;       // Supports mixed armies
    uint32_t team_count = 4;              // 4 warring factions across the ocean
    float map_min_x = 120.0f;
    float map_max_x = 4880.0f;
    float map_min_y = 120.0f;
    float map_max_y = 4880.0f;
    float water_z = 200.0f;
    float unit_radius = 12.0f;
    float unit_speed = 65.0f;             // Overridden at runtime from live Corona ThingTemplate/Object!
    float turn_rate = 3.2f;               // rad/sec
    float max_hp = 350.0f;                // Overridden at runtime from live Corona Object BodyModule!
    float weapon_range = 210.0f;          // Auto-acquire & engage enemy fleets within range
    float weapon_damage = 38.0f;          // Damage per salvo
    float weapon_cooldown = 1.15f;        // Seconds between salvos
    float shield_regen_per_sec = 0.0f;    // Full-tech quantum shield / heroic regeneration
    bool full_tech = false;               // Enables full-tech upgrade animations + heroic shield regen
    float frustum_margin = 35.0f;         // Extra margin beyond RA3's 25.0f
    uint32_t separation_neighbor_cap = 12;// Bounded per-unit neighbor scan cap (overflow -> CapacityLedger)
    uint32_t max_fx_events_per_tick = 16; // Bounded on-screen FXList trigger budget (overflow -> CapacityLedger)
    uint32_t seed = 0xC040A100u;
};

struct ProxySlotState {
    int32_t unit_index = -1;              // -1 = inactive/hidden slot
    uint16_t template_variant = 0;
    uint16_t anim_flags = 0;              // Bitmask of AnimFlagBits -> real ModelConditionFlags!
    uint8_t team_id = 0;
    uint8_t active = 0;
    uint8_t just_bound = 0;               // 1 if newly assigned this tick
    uint8_t hp_pct = 100;                 // 0..100
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    float angle = 0.0f;
    float turret_yaw = 0.0f;
};

struct SwarmTickStats {
    uint32_t total_units = 0;
    uint32_t alive_units = 0;
    uint32_t visible_units = 0;
    uint32_t active_proxies = 0;
    uint32_t proxy_rebinds = 0;
    uint32_t separation_contacts = 0;
    uint32_t separation_overflows = 0;
    uint32_t waypoints_reached = 0;
    uint32_t shots_fired = 0;
    uint32_t units_killed = 0;
    uint32_t units_respawned = 0;
    uint32_t fx_emitted = 0;
    uint32_t orders_applied = 0;
    double move_ms = 0.0;
    double sep_combat_ms = 0.0;
    double cull_ms = 0.0;
    double total_ms = 0.0;
};

// ============================================================================
// Route-C Stage-B Full-Featured 100k+ SoA Warfare & Animation Engine
// 100% host-independent (zero RA3 addresses, builds cleanly on x86 & x64).
// Simulates movement, turning, player orders, AVX2 crowd separation,
// multi-faction target acquisition, weapon fire, HP/damage/death/respawn,
// full animation state flags, on-screen FXList event generation, and
// AVX2 4-plane camera frustum proxy scheduling in ~7.2 MB (~76 B/unit).
// ============================================================================
class SwarmEngine {
public:
    SwarmEngine() noexcept = default;

    void init_non_uniform_ocean(const SwarmConfig& cfg);
    void clear() noexcept;

    // Steps all N units in parallel on CCD0 with full combat, animations, FX events, and optional player command.
    SwarmTickStats tick(float dt, const Frustum4Planes& frustum, job::JobSystem* jobs,
                        const PlayerCommandOrder* player_order = nullptr);

    uint32_t unit_count() const noexcept { return count_; }
    uint32_t max_proxies() const noexcept { return cfg_.max_proxies; }
    size_t approx_memory_bytes() const noexcept;
    const SwarmConfig& config() const noexcept { return cfg_; }

    const std::vector<ProxySlotState>& proxy_slots() const noexcept { return proxy_slots_; }
    const std::vector<CombatFxEvent>& fx_events() const noexcept { return fx_events_; }
    const float* pos_x() const noexcept { return pos_x_.data(); }
    const float* pos_y() const noexcept { return pos_y_.data(); }
    const float* pos_z() const noexcept { return pos_z_.data(); }
    const float* angle() const noexcept { return angle_.data(); }
    const float* hp() const noexcept { return hp_.data(); }
    const uint16_t* anim_flags() const noexcept { return anim_flags_.data(); }
    const uint8_t* team_id() const noexcept { return team_id_.data(); }
    const uint8_t* alive() const noexcept { return alive_.data(); }
    const int32_t* unit_proxy_slot() const noexcept { return proxy_slot_.data(); }

    static Frustum4Planes make_default_rts_frustum(float cx, float cy, float cz,
                                                   float half_w = 420.0f, float half_h = 280.0f) noexcept;

private:
    static constexpr uint32_t kGridDim = 128;
    static constexpr uint32_t kGridCells = kGridDim * kGridDim;
    static constexpr uint32_t kMaxWorkerSlots = 34;

    struct VisibleCandidate {
        uint32_t unit_idx;
        float score;
    };

    void step_movement_and_orders(float dt, const PlayerCommandOrder* order, job::JobSystem* jobs,
                                  uint32_t& out_waypoints, uint32_t& out_orders, uint32_t& out_respawned);
    void step_separation_and_combat(float dt, const Frustum4Planes& frustum, job::JobSystem* jobs,
                                    uint32_t& out_contacts, uint32_t& out_overflows,
                                    uint32_t& out_shots, uint32_t& out_kills, uint32_t& out_alive);
    void step_frustum_and_proxies(const Frustum4Planes& frustum, job::JobSystem* jobs,
                                  uint32_t& out_visible, uint32_t& out_active, uint32_t& out_rebinds);

    SwarmConfig cfg_{};
    uint32_t count_ = 0;

    // Cache-aligned SoA unit state (~76 bytes/unit = ~7.25 MB for 100,000 units)
    std::vector<float> pos_x_;
    std::vector<float> pos_y_;
    std::vector<float> pos_z_;
    std::vector<float> vel_x_;
    std::vector<float> vel_y_;
    std::vector<float> angle_;
    std::vector<float> turret_yaw_;
    std::vector<float> target_x_;
    std::vector<float> target_y_;
    std::vector<float> speed_;
    std::vector<float> hp_;
    std::vector<float> fire_cd_;
    std::vector<float> fire_flash_;
    std::vector<float> death_timer_;
    std::vector<uint32_t> rng_state_;
    std::vector<int32_t> proxy_slot_;
    std::vector<uint16_t> template_var_;
    std::vector<uint16_t> anim_flags_;
    std::vector<uint8_t> team_id_;
    std::vector<uint8_t> alive_;

    // Persistent scratch buffers (zero per-tick heap allocations)
    std::vector<uint32_t> unit_cell_;
    std::vector<uint32_t> cell_counts_;
    std::vector<uint32_t> cell_offsets_;
    std::vector<uint32_t> cell_cursor_;
    std::vector<uint32_t> sorted_idx_;
    std::vector<float> sorted_x_;
    std::vector<float> sorted_y_;
    std::vector<uint8_t> sorted_team_;
    std::vector<uint8_t> sorted_alive_;
    std::vector<float> sep_dx_;
    std::vector<float> sep_dy_;
    std::vector<int32_t> enemy_target_;
    std::vector<float> damage_inbox_;

    // Per-worker visible & FX gather buffers (zero lock contention)
    std::vector<VisibleCandidate> chunk_vis_[kMaxWorkerSlots];
    std::vector<CombatFxEvent> chunk_fx_[kMaxWorkerSlots];
    std::vector<VisibleCandidate> all_vis_;
    std::vector<CombatFxEvent> fx_events_;
    std::vector<uint8_t> selected_mark_;
    std::vector<ProxySlotState> proxy_slots_;
};

} // namespace corona::swarm

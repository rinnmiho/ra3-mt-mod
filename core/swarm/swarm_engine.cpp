#include "core/swarm/swarm_engine.hpp"
#include "core/base/capacity_ledger.hpp"
#include "core/base/sync_primitives.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

#if defined(CORONA_MT_AVX2_COMPILED) && (defined(_M_IX86) || defined(_M_X64) || defined(__x86_64__) || defined(__i386__))
#include <immintrin.h>
#include <intrin.h>
#define CORONA_SWARM_HAS_AVX2 1
#else
#define CORONA_SWARM_HAS_AVX2 0
#endif

namespace corona::swarm {

namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kTwoPi = 6.28318530717958647692f;
constexpr float kDeathDurationSec = 1.6f; // Time spent playing DYING anim before fleet reinforcement

inline uint32_t xorshift32(uint32_t& s) noexcept {
    uint32_t x = s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    s = x;
    return x;
}

inline float rand01(uint32_t& s) noexcept {
    return static_cast<float>(xorshift32(s) & 0x00FFFFFFu) * (1.0f / 16777216.0f);
}

inline float wrap_angle(float a) noexcept {
    while (a > kPi) a -= kTwoPi;
    while (a < -kPi) a += kTwoPi;
    return a;
}

inline double elapsed_ms(std::chrono::steady_clock::time_point t0,
                         std::chrono::steady_clock::time_point t1) noexcept {
    return std::chrono::duration<double, std::milli>(t1 - t0).count();
}

inline bool point_in_frustum(const Frustum4Planes& fr, float x, float y, float z, float thresh) noexcept {
    for (int p = 0; p < 4; ++p) {
        if ((fr.nx[p] * x + fr.ny[p] * y + fr.nz[p] * z) >= (fr.d[p] + thresh)) {
            return false;
        }
    }
    return true;
}

} // namespace

void SwarmEngine::clear() noexcept {
    count_ = 0;
    pos_x_.clear(); pos_y_.clear(); pos_z_.clear();
    vel_x_.clear(); vel_y_.clear(); angle_.clear(); turret_yaw_.clear();
    target_x_.clear(); target_y_.clear(); speed_.clear();
    hp_.clear(); fire_cd_.clear(); fire_flash_.clear(); death_timer_.clear();
    rng_state_.clear(); proxy_slot_.clear(); template_var_.clear();
    anim_flags_.clear(); team_id_.clear(); alive_.clear();
    proxy_slots_.clear(); fx_events_.clear();
}

size_t SwarmEngine::approx_memory_bytes() const noexcept {
    return pos_x_.capacity() * sizeof(float) * 14 +
           rng_state_.capacity() * sizeof(uint32_t) +
           proxy_slot_.capacity() * sizeof(int32_t) +
           template_var_.capacity() * sizeof(uint16_t) * 2 +
           team_id_.capacity() * sizeof(uint8_t) * 2 +
           proxy_slots_.capacity() * sizeof(ProxySlotState);
}

void SwarmEngine::init_non_uniform_ocean(const SwarmConfig& cfg) {
    cfg_ = cfg;
    if (cfg_.template_variants == 0) cfg_.template_variants = 1;
    if (cfg_.team_count == 0) cfg_.team_count = 1;
    if (cfg_.max_hp < 10.0f) cfg_.max_hp = 350.0f;
    count_ = cfg_.unit_count;

    // Pad by +8 for safe unaligned AVX2 8-wide loads
    const size_t alloc_n = static_cast<size_t>(count_) + 8u;
    pos_x_.assign(alloc_n, 0.0f);
    pos_y_.assign(alloc_n, 0.0f);
    pos_z_.assign(alloc_n, cfg_.water_z);
    vel_x_.assign(alloc_n, 0.0f);
    vel_y_.assign(alloc_n, 0.0f);
    angle_.assign(alloc_n, 0.0f);
    turret_yaw_.assign(alloc_n, 0.0f);
    target_x_.assign(alloc_n, 0.0f);
    target_y_.assign(alloc_n, 0.0f);
    speed_.assign(alloc_n, cfg_.unit_speed);
    hp_.assign(alloc_n, cfg_.max_hp);
    fire_cd_.assign(alloc_n, 0.0f);
    fire_flash_.assign(alloc_n, 0.0f);
    death_timer_.assign(alloc_n, 0.0f);
    rng_state_.assign(alloc_n, 1u);
    proxy_slot_.assign(alloc_n, -1);
    template_var_.assign(alloc_n, 0u);
    anim_flags_.assign(alloc_n, static_cast<uint16_t>(kAnimMoving | kAnimOverWater));
    team_id_.assign(alloc_n, 0u);
    alive_.assign(alloc_n, 1u);

    unit_cell_.assign(alloc_n, 0u);
    cell_counts_.assign(kGridCells, 0u);
    cell_offsets_.assign(kGridCells + 1u, 0u);
    cell_cursor_.assign(kGridCells, 0u);
    sorted_idx_.assign(alloc_n, 0u);
    sorted_x_.assign(alloc_n, 0.0f);
    sorted_y_.assign(alloc_n, 0.0f);
    sorted_team_.assign(alloc_n, 0u);
    sorted_alive_.assign(alloc_n, 1u);
    sep_dx_.assign(alloc_n, 0.0f);
    sep_dy_.assign(alloc_n, 0.0f);
    enemy_target_.assign(alloc_n, -1);
    damage_inbox_.assign(alloc_n, 0.0f);
    selected_mark_.assign(alloc_n, 0u);

    proxy_slots_.assign(cfg_.max_proxies, ProxySlotState{});
    all_vis_.reserve(std::min<size_t>(count_, 32768u));
    fx_events_.reserve(cfg_.max_fx_events_per_tick * 2u);

    // 12 non-uniform multi-scale naval battle groups across the ocean (sigma scales with map span)
    struct Cluster { float cx, cy, sigma, weight; };
    const float w = cfg_.map_max_x - cfg_.map_min_x;
    const float h = cfg_.map_max_y - cfg_.map_min_y;
    const float s_scale = std::max(1.0f, w / 5000.0f);
    const Cluster clusters[12] = {
        {cfg_.map_min_x + w * 0.14f, cfg_.map_min_y + h * 0.12f, 220.0f * s_scale, 0.10f}, // Camera spawn fleet clash
        {cfg_.map_min_x + w * 0.50f, cfg_.map_min_y + h * 0.50f, 420.0f * s_scale, 0.14f}, // Mega center naval battle
        {cfg_.map_min_x + w * 0.28f, cfg_.map_min_y + h * 0.30f, 260.0f * s_scale, 0.08f},
        {cfg_.map_min_x + w * 0.72f, cfg_.map_min_y + h * 0.25f, 320.0f * s_scale, 0.08f},
        {cfg_.map_min_x + w * 0.22f, cfg_.map_min_y + h * 0.76f, 290.0f * s_scale, 0.07f},
        {cfg_.map_min_x + w * 0.78f, cfg_.map_min_y + h * 0.74f, 350.0f * s_scale, 0.09f},
        {cfg_.map_min_x + w * 0.45f, cfg_.map_min_y + h * 0.18f, 180.0f * s_scale, 0.05f},
        {cfg_.map_min_x + w * 0.85f, cfg_.map_min_y + h * 0.48f, 240.0f * s_scale, 0.05f},
        {cfg_.map_min_x + w * 0.14f, cfg_.map_min_y + h * 0.48f, 210.0f * s_scale, 0.05f},
        {cfg_.map_min_x + w * 0.56f, cfg_.map_min_y + h * 0.84f, 260.0f * s_scale, 0.05f},
        {cfg_.map_min_x + w * 0.36f, cfg_.map_min_y + h * 0.62f, 190.0f * s_scale, 0.04f},
        {cfg_.map_min_x + w * 0.65f, cfg_.map_min_y + h * 0.42f, 210.0f * s_scale, 0.04f},
    };
    float cdf[12]{};
    float acc = 0.0f;
    for (int i = 0; i < 12; ++i) { acc += clusters[i].weight; cdf[i] = acc; }

    const uint32_t seed = cfg_.seed ? cfg_.seed : 0xC040A100u;
    for (uint32_t i = 0; i < count_; ++i) {
        uint32_t s = seed ^ ((i + 1u) * 2654435761u);
        if (s == 0) s = 0x9E3779B9u;

        float x = 0.0f, y = 0.0f;
        const float u = rand01(s);
        if (u < acc) {
            int ci = 0;
            while (ci < 11 && u > cdf[ci]) ++ci;
            const float gx = (rand01(s) + rand01(s) + rand01(s) + rand01(s) - 2.0f);
            const float gy = (rand01(s) + rand01(s) + rand01(s) + rand01(s) - 2.0f);
            x = clusters[ci].cx + gx * clusters[ci].sigma;
            y = clusters[ci].cy + gy * clusters[ci].sigma;
        } else {
            x = cfg_.map_min_x + rand01(s) * w;
            y = cfg_.map_min_y + rand01(s) * h;
        }
        pos_x_[i] = std::clamp(x, cfg_.map_min_x, cfg_.map_max_x);
        pos_y_[i] = std::clamp(y, cfg_.map_min_y, cfg_.map_max_y);
        pos_z_[i] = cfg_.water_z;

        const float ang = rand01(s) * kTwoPi - kPi;
        angle_[i] = ang;
        turret_yaw_[i] = ang;
        const float spd = cfg_.unit_speed * (0.85f + 0.30f * rand01(s));
        speed_[i] = spd;
        vel_x_[i] = std::cos(ang) * spd;
        vel_y_[i] = std::sin(ang) * spd;

        target_x_[i] = cfg_.map_min_x + rand01(s) * w;
        target_y_[i] = cfg_.map_min_y + rand01(s) * h;
        hp_[i] = cfg_.max_hp;
        fire_cd_[i] = rand01(s) * cfg_.weapon_cooldown; // Stagger initial salvos naturally
        fire_flash_[i] = 0.0f;
        death_timer_[i] = 0.0f;
        alive_[i] = 1u;

        template_var_[i] = static_cast<uint16_t>(i % cfg_.template_variants);
        team_id_[i] = static_cast<uint8_t>((i >> 2) % cfg_.team_count);
        anim_flags_[i] = static_cast<uint16_t>(kAnimMoving | kAnimOverWater);
        proxy_slot_[i] = -1;
        rng_state_[i] = s;
    }
}

void SwarmEngine::step_movement_and_orders(float dt, const PlayerCommandOrder* order, job::JobSystem* jobs,
                                           uint32_t& out_waypoints, uint32_t& out_orders, uint32_t& out_respawned) {
    const uint32_t n = count_;
    struct MoveCtx {
        SwarmEngine* self;
        PlayerCommandOrder ord;
        float dt;
        float span_x;
        float span_y;
        float max_turn;
        alignas(64) uint32_t wp[kMaxWorkerSlots];
        alignas(64) uint32_t ord_cnt[kMaxWorkerSlots];
        alignas(64) uint32_t resp_cnt[kMaxWorkerSlots];
    } ctx{
        this,
        order ? *order : PlayerCommandOrder{},
        dt,
        cfg_.map_max_x - cfg_.map_min_x,
        cfg_.map_max_y - cfg_.map_min_y,
        cfg_.turn_rate * dt,
        {}, {}, {}
    };

    auto move_fn = [](uint32_t wi, uint32_t begin, uint32_t end,
                      base::PersistentArena& /*scratch*/, void* uctx) noexcept {
        auto* c = static_cast<MoveCtx*>(uctx);
        SwarmEngine* s = c->self;
        const float min_x = s->cfg_.map_min_x, max_x = s->cfg_.map_max_x;
        const float min_y = s->cfg_.map_min_y, max_y = s->cfg_.map_max_y;
        const float span_x = c->span_x, span_y = c->span_y;
        const float max_turn = c->max_turn, ldt = c->dt;
        const float max_hp = s->cfg_.max_hp;
        const float ord_r2 = c->ord.radius * c->ord.radius;
        uint32_t wp = 0, oc = 0, rc = 0;

        float* px = s->pos_x_.data();
        float* py = s->pos_y_.data();
        float* pz = s->pos_z_.data();
        float* vx = s->vel_x_.data();
        float* vy = s->vel_y_.data();
        float* ang = s->angle_.data();
        float* tyaw = s->turret_yaw_.data();
        float* tx = s->target_x_.data();
        float* ty = s->target_y_.data();
        const float* spd = s->speed_.data();
        float* hp = s->hp_.data();
        float* fcd = s->fire_cd_.data();
        float* ffl = s->fire_flash_.data();
        float* dtm = s->death_timer_.data();
        uint32_t* rng = s->rng_state_.data();
        uint16_t* aflags = s->anim_flags_.data();
        const uint8_t* team = s->team_id_.data();
        uint8_t* alive = s->alive_.data();

        for (uint32_t i = begin; i < end; ++i) {
            if (!alive[i]) {
                // Playing DYING sinking animation before fleet reinforcement arrives
                float t = dtm[i] - ldt;
                pz[i] = std::max(s->cfg_.water_z - 22.0f, pz[i] - 12.0f * ldt);
                if (t <= 0.0f) {
                    uint32_t rs = rng[i];
                    // Reinforce at outer edge / battle perimeter so 100k naval warfare stays continuous
                    px[i] = min_x + rand01(rs) * span_x;
                    py[i] = min_y + rand01(rs) * span_y;
                    pz[i] = s->cfg_.water_z;
                    tx[i] = min_x + rand01(rs) * span_x;
                    ty[i] = min_y + rand01(rs) * span_y;
                    rng[i] = rs;
                    hp[i] = max_hp;
                    fcd[i] = rand01(rs) * s->cfg_.weapon_cooldown;
                    ffl[i] = 0.0f;
                    dtm[i] = 0.0f;
                    alive[i] = 1u;
                    aflags[i] = static_cast<uint16_t>(kAnimMoving | kAnimOverWater);
                    ++rc;
                } else {
                    dtm[i] = t;
                    aflags[i] = static_cast<uint16_t>(kAnimDying | kAnimOverWater);
                }
                continue;
            }

            // Apply live player rally / attack-move order to player's faction within radius
            if (c->ord.active && team[i] == c->ord.team_id) {
                const float odx = px[i] - c->ord.target_x;
                const float ody = py[i] - c->ord.target_y;
                if (odx * odx + ody * ody <= ord_r2) {
                    uint32_t rs = rng[i];
                    const float jitter = 180.0f;
                    tx[i] = std::clamp(c->ord.target_x + (rand01(rs) - 0.5f) * jitter, min_x, max_x);
                    ty[i] = std::clamp(c->ord.target_y + (rand01(rs) - 0.5f) * jitter, min_y, max_y);
                    rng[i] = rs;
                    ++oc;
                }
            }

            float x = px[i], y = py[i];
            float dx = tx[i] - x, dy = ty[i] - y;
            if (dx * dx + dy * dy < 6400.0f) {
                uint32_t rs = rng[i];
                tx[i] = min_x + rand01(rs) * span_x;
                ty[i] = min_y + rand01(rs) * span_y;
                rng[i] = rs;
                dx = tx[i] - x;
                dy = ty[i] - y;
                ++wp;
            }

            const float desired = std::atan2(dy, dx);
            float diff = wrap_angle(desired - ang[i]);
            uint16_t af = static_cast<uint16_t>(kAnimMoving | kAnimOverWater);
            if (diff > 0.14f) af |= kAnimTurnLeft;
            else if (diff < -0.14f) af |= kAnimTurnRight;

            if (diff > max_turn) diff = max_turn;
            else if (diff < -max_turn) diff = -max_turn;

            const float a = wrap_angle(ang[i] + diff);
            ang[i] = a;

            const float sp = spd[i];
            const float nvx = std::cos(a) * sp;
            const float nvy = std::sin(a) * sp;
            vx[i] = nvx; vy[i] = nvy;

            x += nvx * ldt;
            y += nvy * ldt;
            if (x < min_x || x > max_x) {
                x = std::clamp(x, min_x, max_x);
                uint32_t rs = rng[i];
                tx[i] = min_x + rand01(rs) * span_x;
                rng[i] = rs;
            }
            if (y < min_y || y > max_y) {
                y = std::clamp(y, min_y, max_y);
                uint32_t rs = rng[i];
                ty[i] = min_y + rand01(rs) * span_y;
                rng[i] = rs;
            }
            px[i] = x; py[i] = y; pz[i] = s->cfg_.water_z;

            // Update cooldowns, full-tech quantum shield regen, & damage condition flags
            if (s->cfg_.shield_regen_per_sec > 0.0f && hp[i] < max_hp) {
                hp[i] = std::min(max_hp, hp[i] + s->cfg_.shield_regen_per_sec * ldt);
            }
            if (fcd[i] > 0.0f) fcd[i] = std::max(0.0f, fcd[i] - ldt);
            if (ffl[i] > 0.0f) {
                ffl[i] = std::max(0.0f, ffl[i] - ldt);
                af |= kAnimFiringA;
            }
            const float hp_ratio = hp[i] / max_hp;
            if (hp_ratio <= 0.30f) af |= kAnimReallyDamaged;
            else if (hp_ratio <= 0.65f) af |= kAnimDamaged;
            if (std::fabs(wrap_angle(tyaw[i] - a)) > 0.25f) af |= kAnimTurretRotate;
            if (s->cfg_.full_tech) af |= kAnimFullTech;

            aflags[i] = af;
        }
        if (wi < kMaxWorkerSlots) {
            c->wp[wi] += wp;
            c->ord_cnt[wi] += oc;
            c->resp_cnt[wi] += rc;
        }
    };

    if (jobs && jobs->worker_count() > 0 && n > 4096u) {
        jobs->parallel_for(n, 4096u, move_fn, &ctx);
    } else {
        base::PersistentArena dummy;
        move_fn(0, 0, n, dummy, &ctx);
    }

    uint32_t twp = 0, to = 0, tr = 0;
    for (uint32_t i = 0; i < kMaxWorkerSlots; ++i) {
        twp += ctx.wp[i];
        to += ctx.ord_cnt[i];
        tr += ctx.resp_cnt[i];
    }
    out_waypoints = twp;
    out_orders = to;
    out_respawned = tr;
}

void SwarmEngine::step_separation_and_combat(float dt, const Frustum4Planes& frustum, job::JobSystem* jobs,
                                             uint32_t& out_contacts, uint32_t& out_overflows,
                                             uint32_t& out_shots, uint32_t& out_kills, uint32_t& out_alive) {
    (void)dt;
    const uint32_t n = count_;
    if (n < 2) {
        out_contacts = out_overflows = out_shots = out_kills = 0;
        out_alive = n;
        return;
    }

    const float min_x = cfg_.map_min_x, min_y = cfg_.map_min_y;
    const float inv_w = static_cast<float>(kGridDim) / std::max(1.0f, cfg_.map_max_x - min_x);
    const float inv_h = static_cast<float>(kGridDim) / std::max(1.0f, cfg_.map_max_y - min_y);

    // 1. Build 128x128 CSR grid (shared for BOTH AVX2 crowd separation AND multi-faction enemy targeting!)
    std::memset(cell_counts_.data(), 0, kGridCells * sizeof(uint32_t));
    std::memset(damage_inbox_.data(), 0, n * sizeof(float));
    const float* px = pos_x_.data();
    const float* py = pos_y_.data();
    const uint8_t* teams = team_id_.data();
    const uint8_t* alives = alive_.data();
    uint32_t* ucell = unit_cell_.data();
    uint32_t* counts = cell_counts_.data();

    for (uint32_t i = 0; i < n; ++i) {
        int gx = std::clamp(static_cast<int>((px[i] - min_x) * inv_w), 0, static_cast<int>(kGridDim - 1u));
        int gy = std::clamp(static_cast<int>((py[i] - min_y) * inv_h), 0, static_cast<int>(kGridDim - 1u));
        const uint32_t cell = static_cast<uint32_t>(gy) * kGridDim + static_cast<uint32_t>(gx);
        ucell[i] = cell;
        counts[cell] += 1u;
    }

    uint32_t running = 0;
    for (uint32_t c = 0; c < kGridCells; ++c) {
        cell_offsets_[c] = running;
        cell_cursor_[c] = running;
        running += counts[c];
    }
    cell_offsets_[kGridCells] = running;

    uint32_t* sidx = sorted_idx_.data();
    float* sx = sorted_x_.data();
    float* sy = sorted_y_.data();
    uint8_t* steam = sorted_team_.data();
    uint8_t* salive = sorted_alive_.data();
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t dst = cell_cursor_[ucell[i]]++;
        sidx[dst] = i;
        sx[dst] = px[i];
        sy[dst] = py[i];
        steam[dst] = teams[i];
        salive[dst] = alives[i];
    }

    for (uint32_t w = 0; w < kMaxWorkerSlots; ++w) chunk_fx_[w].clear();

    // 2. Parallel CCD0 AVX2 separation + nearest-enemy targeting + weapon firing!
    struct SepCombatCtx {
        SwarmEngine* self;
        Frustum4Planes frustum;
        float min_dist;
        float min_dist_sq;
        float max_push;
        float range_sq;
        float fx_thresh;
        uint32_t neighbor_cap;
        bool use_avx2;
        alignas(64) uint32_t row_contacts[kGridDim];
        alignas(64) uint32_t row_overflows[kGridDim];
        alignas(64) uint32_t row_shots[kGridDim];
    } sctx{
        this, frustum,
        cfg_.unit_radius * 2.0f,
        (cfg_.unit_radius * 2.0f) * (cfg_.unit_radius * 2.0f),
        cfg_.unit_radius * 0.75f,
        cfg_.weapon_range * cfg_.weapon_range,
        cfg_.unit_radius + cfg_.frustum_margin,
        cfg_.separation_neighbor_cap,
        (CORONA_SWARM_HAS_AVX2 != 0) && base::detect_cpu_features().avx2,
        {}, {}, {}
    };

    auto sep_combat_fn = [](uint32_t wi, uint32_t gy_begin, uint32_t gy_end,
                            base::PersistentArena& /*scratch*/, void* uctx) noexcept {
        auto* c = static_cast<SepCombatCtx*>(uctx);
        SwarmEngine* s = c->self;
        const uint32_t* offsets = s->cell_offsets_.data();
        const uint32_t* idx_arr = s->sorted_idx_.data();
        const float* x_arr = s->sorted_x_.data();
        const float* y_arr = s->sorted_y_.data();
        const uint8_t* t_arr = s->sorted_team_.data();
        const uint8_t* a_arr = s->sorted_alive_.data();
        float* out_dx = s->sep_dx_.data();
        float* out_dy = s->sep_dy_.data();
        int32_t* out_tgt = s->enemy_target_.data();
        float* tyaw = s->turret_yaw_.data();
        float* fcd = s->fire_cd_.data();
        float* ffl = s->fire_flash_.data();
        uint16_t* aflags = s->anim_flags_.data();

        const float min_dist = c->min_dist;
        const float min_dist_sq = c->min_dist_sq;
        const float max_push = c->max_push;
        const float max_push_sq = max_push * max_push;
        const float range_sq = c->range_sq;
        const uint32_t neighbor_cap = c->neighbor_cap;
        const bool use_avx2 = c->use_avx2;
        const uint32_t wslot = (wi < kMaxWorkerSlots) ? wi : (kMaxWorkerSlots - 1u);
        auto& fx_out = s->chunk_fx_[wslot];

        for (uint32_t gy = gy_begin; gy < gy_end; ++gy) {
            uint32_t local_contacts = 0, local_overflows = 0, local_shots = 0;
            const int y0 = (gy > 0) ? static_cast<int>(gy - 1u) : 0;
            const int y1 = (gy + 1u < kGridDim) ? static_cast<int>(gy + 1u) : static_cast<int>(kGridDim - 1u);

            for (uint32_t gx = 0; gx < kGridDim; ++gx) {
                const uint32_t cell = gy * kGridDim + gx;
                const uint32_t c_begin = offsets[cell];
                const uint32_t c_end = offsets[cell + 1u];
                if (c_begin == c_end) continue;

                const int x0 = (gx > 0) ? static_cast<int>(gx - 1u) : 0;
                const int x1 = (gx + 1u < kGridDim) ? static_cast<int>(gx + 1u) : static_cast<int>(kGridDim - 1u);

                for (uint32_t a = c_begin; a < c_end; ++a) {
                    const uint32_t u = idx_arr[a];
                    if (!a_arr[a]) {
                        out_dx[u] = 0.0f; out_dy[u] = 0.0f; out_tgt[u] = -1;
                        continue;
                    }
                    const float ax = x_arr[a], ay = y_arr[a];
                    const uint8_t my_team = t_arr[a];
                    const bool can_fire = (fcd[u] <= 0.0f);
                    float push_x = 0.0f, push_y = 0.0f;
                    uint32_t hits = 0;
                    int32_t best_enemy = -1;
                    float best_ed2 = range_sq;
                    float best_ex = 0.0f, best_ey = 0.0f;

                    for (int ny = y0; ny <= y1; ++ny) {
                        const uint32_t row_base = static_cast<uint32_t>(ny) * kGridDim;
                        const uint32_t nb_begin = offsets[row_base + static_cast<uint32_t>(x0)];
                        const uint32_t nb_end = offsets[row_base + static_cast<uint32_t>(x1) + 1u];
                        if (neighbor_cap > 0 && hits >= neighbor_cap && (!can_fire || best_enemy >= 0)) {
                            local_overflows += (nb_end - nb_begin);
                            continue;
                        }
                        uint32_t b = nb_begin;

#if CORONA_SWARM_HAS_AVX2
                        if (use_avx2 && (nb_end - b) >= 8u) {
                            const __m256 vax = _mm256_set1_ps(ax);
                            const __m256 vay = _mm256_set1_ps(ay);
                            const __m256 vmd2 = _mm256_set1_ps(min_dist_sq);
                            const __m256 vr2 = _mm256_set1_ps(range_sq);
                            const __m256 veps = _mm256_set1_ps(1e-4f);

                            for (; b + 8u <= nb_end; b += 8u) {
                                if (neighbor_cap > 0 && hits >= neighbor_cap && (!can_fire || best_enemy >= 0)) {
                                    local_overflows += (nb_end - b);
                                    b = nb_end;
                                    break;
                                }
                                const __m256 dx = _mm256_sub_ps(vax, _mm256_loadu_ps(x_arr + b));
                                const __m256 dy = _mm256_sub_ps(vay, _mm256_loadu_ps(y_arr + b));
                                const __m256 d2 = _mm256_add_ps(_mm256_mul_ps(dx, dx), _mm256_mul_ps(dy, dy));
                                // Check separation overlaps
                                const __m256 smask = _mm256_and_ps(
                                    _mm256_cmp_ps(d2, vmd2, _CMP_LT_OQ),
                                    _mm256_cmp_ps(d2, veps, _CMP_GT_OQ));
                                int sbits = _mm256_movemask_ps(smask);
                                while (sbits != 0) {
                                    unsigned long lane = 0;
                                    _BitScanForward(&lane, static_cast<unsigned long>(sbits));
                                    sbits &= (sbits - 1);
                                    const uint32_t j = b + lane;
                                    if (j == a || !a_arr[j]) continue;
                                    if (neighbor_cap > 0 && hits >= neighbor_cap) {
                                        ++local_overflows;
                                        break;
                                    }
                                    const float sdx = ax - x_arr[j];
                                    const float sdy = ay - y_arr[j];
                                    const float dist = std::sqrt(sdx * sdx + sdy * sdy);
                                    const float overlap = (min_dist - dist) * 0.25f / dist;
                                    push_x += sdx * overlap;
                                    push_y += sdy * overlap;
                                    ++hits;
                                    ++local_contacts;
                                }
                                // Check enemy weapon engagement within range (only when ready to fire & no enemy yet)
                                if (can_fire && best_enemy < 0) {
                                    int rbits = _mm256_movemask_ps(_mm256_cmp_ps(d2, vr2, _CMP_LT_OQ));
                                    while (rbits != 0) {
                                        unsigned long lane = 0;
                                        _BitScanForward(&lane, static_cast<unsigned long>(rbits));
                                        rbits &= (rbits - 1);
                                        const uint32_t j = b + lane;
                                        if (j != a && a_arr[j] && t_arr[j] != my_team) {
                                            const float ex = x_arr[j], ey = y_arr[j];
                                            const float ed2 = (ax - ex) * (ax - ex) + (ay - ey) * (ay - ey);
                                            if (ed2 < best_ed2) {
                                                best_ed2 = ed2;
                                                best_enemy = static_cast<int32_t>(idx_arr[j]);
                                                best_ex = ex; best_ey = ey;
                                            }
                                        }
                                    }
                                }
                            }
                        }
#else
                        (void)use_avx2;
#endif
                        for (; b < nb_end; ++b) {
                            if (b == a || !a_arr[b]) continue;
                            const float sdx = ax - x_arr[b];
                            const float sdy = ay - y_arr[b];
                            const float d2 = sdx * sdx + sdy * sdy;
                            if (d2 < min_dist_sq && d2 > 1e-4f) {
                                if (neighbor_cap > 0 && hits >= neighbor_cap) {
                                    ++local_overflows;
                                } else {
                                    const float dist = std::sqrt(d2);
                                    const float overlap = (min_dist - dist) * 0.25f / dist;
                                    push_x += sdx * overlap;
                                    push_y += sdy * overlap;
                                    ++hits;
                                    ++local_contacts;
                                }
                            }
                            if (can_fire && best_enemy < 0 && t_arr[b] != my_team && d2 < best_ed2) {
                                best_ed2 = d2;
                                best_enemy = static_cast<int32_t>(idx_arr[b]);
                                best_ex = x_arr[b]; best_ey = y_arr[b];
                            }
                        }
                    }

                    const float mag2 = push_x * push_x + push_y * push_y;
                    if (mag2 > max_push_sq) {
                        const float inv = max_push / std::sqrt(mag2);
                        push_x *= inv; push_y *= inv;
                    }
                    out_dx[u] = push_x;
                    out_dy[u] = push_y;
                    out_tgt[u] = best_enemy;

                    if (can_fire && best_enemy >= 0) {
                        // Rotate turret directly at target, trigger FIRING_A animation, and emit visible muzzle/impact FX!
                        tyaw[u] = std::atan2(best_ey - ay, best_ex - ax);
                        fcd[u] = s->cfg_.weapon_cooldown;
                        ffl[u] = 0.28f;
                        aflags[u] |= static_cast<uint16_t>(kAnimFiringA | kAnimTurretRotate);
                        ++local_shots;
                        if (fx_out.size() < 8u &&
                            point_in_frustum(c->frustum, ax, ay, s->cfg_.water_z, c->fx_thresh)) {
                            fx_out.push_back(CombatFxEvent{CombatFxKind::FireMuzzle, my_team, 0, ax, ay, s->cfg_.water_z + 6.0f});
                            fx_out.push_back(CombatFxEvent{CombatFxKind::ImpactSplash, my_team, 0, best_ex, best_ey, s->cfg_.water_z + 2.0f});
                        }
                    }
                }
            }
            c->row_contacts[gy] = local_contacts;
            c->row_overflows[gy] = local_overflows;
            c->row_shots[gy] = local_shots;
        }
    };

    if (jobs && jobs->worker_count() > 0) {
        jobs->parallel_for(kGridDim, 2u, sep_combat_fn, &sctx);
    } else {
        base::PersistentArena dummy;
        sep_combat_fn(0, 0, kGridDim, dummy, &sctx);
    }

    // 3. Apply separation + deterministic damage & death transitions (single linear pass: ~0.4 ms)
    float* mpx = pos_x_.data();
    float* mpy = pos_y_.data();
    const float* ddx = sep_dx_.data();
    const float* ddy = sep_dy_.data();
    const int32_t* tgts = enemy_target_.data();
    float* dmg = damage_inbox_.data();
    float* hp = hp_.data();
    float* dtm = death_timer_.data();
    uint8_t* alv = alive_.data();
    uint16_t* aflags = anim_flags_.data();
    const float max_x = cfg_.map_max_x, max_y = cfg_.map_max_y;
    const float w_dmg = cfg_.weapon_damage;

    for (uint32_t i = 0; i < n; ++i) {
        if (alv[i]) {
            mpx[i] = std::clamp(mpx[i] + ddx[i], min_x, max_x);
            mpy[i] = std::clamp(mpy[i] + ddy[i], min_y, max_y);
            const int32_t t = tgts[i];
            if (t >= 0 && static_cast<uint32_t>(t) < n) {
                dmg[t] += w_dmg;
            }
        }
    }

    fx_events_.clear();
    uint32_t kills = 0, alive_cnt = 0;
    uint32_t clipped_fx = 0;
    const uint32_t max_fx = cfg_.max_fx_events_per_tick;
    const float fx_thresh = cfg_.unit_radius + cfg_.frustum_margin;

    for (uint32_t i = 0; i < n; ++i) {
        if (!alv[i]) continue;
        if (dmg[i] > 0.0f) {
            hp[i] -= dmg[i];
            if (hp[i] <= 0.0f) {
                hp[i] = 0.0f;
                alv[i] = 0u;
                dtm[i] = kDeathDurationSec;
                aflags[i] = static_cast<uint16_t>(kAnimDying | kAnimOverWater);
                ++kills;
                if (point_in_frustum(frustum, mpx[i], mpy[i], cfg_.water_z, fx_thresh)) {
                    if (fx_events_.size() < max_fx) {
                        fx_events_.push_back(CombatFxEvent{CombatFxKind::DeathExplosion, teams[i], 0, mpx[i], mpy[i], cfg_.water_z + 4.0f});
                    } else {
                        ++clipped_fx;
                    }
                }
                continue;
            }
        }
        ++alive_cnt;
    }

    // Append worker muzzle/impact FX events up to budget (record any clipped count to CapacityLedger!)
    for (uint32_t w = 0; w < kMaxWorkerSlots; ++w) {
        for (const auto& ev : chunk_fx_[w]) {
            if (fx_events_.size() < max_fx) {
                fx_events_.push_back(ev);
            } else {
                ++clipped_fx;
            }
        }
    }
    if (clipped_fx > 0) {
        base::CapacityLedger::instance().record_fallback(base::FallbackEvent::ParticleBudgetClipped, clipped_fx);
    }

    uint32_t tot_c = 0, tot_ov = 0, tot_shots = 0;
    for (uint32_t gy = 0; gy < kGridDim; ++gy) {
        tot_c += sctx.row_contacts[gy];
        tot_ov += sctx.row_overflows[gy];
        tot_shots += sctx.row_shots[gy];
    }
    out_contacts = tot_c;
    out_overflows = tot_ov;
    out_shots = tot_shots;
    out_kills = kills;
    out_alive = alive_cnt;
    if (tot_ov > 0) {
        base::CapacityLedger::instance().record_fallback(base::FallbackEvent::CollisionPairOverflow, tot_ov);
    }
}

SwarmTickStats SwarmEngine::tick(float dt, const Frustum4Planes& frustum, job::JobSystem* jobs,
                                 const PlayerCommandOrder* player_order) {
    SwarmTickStats st{};
    st.total_units = count_;
    if (count_ == 0) return st;

    const Frustum4Planes eff_frustum = frustum.valid
        ? frustum
        : make_default_rts_frustum(
              (cfg_.map_min_x + cfg_.map_max_x) * 0.5f,
              (cfg_.map_min_y + cfg_.map_max_y) * 0.5f,
              cfg_.water_z);

    const auto t0 = std::chrono::steady_clock::now();
    step_movement_and_orders(dt, player_order, jobs, st.waypoints_reached, st.orders_applied, st.units_respawned);
    const auto t1 = std::chrono::steady_clock::now();
    step_separation_and_combat(dt, eff_frustum, jobs, st.separation_contacts, st.separation_overflows,
                               st.shots_fired, st.units_killed, st.alive_units);
    const auto t2 = std::chrono::steady_clock::now();
    step_frustum_and_proxies(eff_frustum, jobs, st.visible_units, st.active_proxies, st.proxy_rebinds);
    const auto t3 = std::chrono::steady_clock::now();

    st.fx_emitted = static_cast<uint32_t>(fx_events_.size());
    st.move_ms = elapsed_ms(t0, t1);
    st.sep_combat_ms = elapsed_ms(t1, t2);
    st.cull_ms = elapsed_ms(t2, t3);
    st.total_ms = elapsed_ms(t0, t3);
    return st;
}

} // namespace corona::swarm

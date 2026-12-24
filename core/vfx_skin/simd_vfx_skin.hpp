#pragma once

#include "core/base/sync_primitives.hpp"
#include "core/job/job_system.hpp"
#include <cstdint>

namespace corona::vfx_skin {

// ============================================================================
// SoA Parallel SIMD CPU Particle Stepper + Frustum Culling
// Replaces scalar x87 particle stepping in FXParticleSystemManager.
// ============================================================================
struct ParticlePoolSoA {
    static constexpr uint32_t kMaxParticles = 65536; // 4x S2 capacity ledger

    uint32_t count = 0;
    alignas(64) float pos_x[kMaxParticles]{};
    alignas(64) float pos_y[kMaxParticles]{};
    alignas(64) float pos_z[kMaxParticles]{};
    alignas(64) float vel_x[kMaxParticles]{};
    alignas(64) float vel_y[kMaxParticles]{};
    alignas(64) float vel_z[kMaxParticles]{};
    alignas(64) float age[kMaxParticles]{};
    alignas(64) float lifetime[kMaxParticles]{};
    alignas(64) float gravity[kMaxParticles]{};
    alignas(64) float drag[kMaxParticles]{};
    alignas(64) uint8_t visible[kMaxParticles]{};
};

struct FrustumAABB {
    float min_x, max_x;
    float min_y, max_y;
    float min_z, max_z;
};

// Steps particles in parallel using AVX2 (8-wide) / scalar fallback,
// computes frustum visibility flags, and enforces hard budget cap.
uint32_t step_particles_parallel(ParticlePoolSoA& pool,
                                 float dt,
                                 const FrustumAABB& frustum,
                                 uint32_t max_budget,
                                 job::JobSystem& jobs) noexcept;

// Scalar reference stepper for bit-exact differential testing.
uint32_t step_particles_reference(ParticlePoolSoA& pool,
                                  float dt,
                                  const FrustumAABB& frustum,
                                  uint32_t max_budget) noexcept;

// ============================================================================
// Parallel W3D 3x4 Affine Bone Matrix Skinning Kernel
// Computes world_mat[i] = parent_mat[i] * local_mat[i] (row-major 3x4 affine)
// across CCD1 Render Prep workers with SIMD vectorization.
// ============================================================================
struct alignas(16) Mat3x4 {
    float m[3][4];
};

void compose_bone_matrices_parallel(const Mat3x4* __restrict parents,
                                    const Mat3x4* __restrict locals,
                                    Mat3x4* __restrict out_world,
                                    uint32_t count,
                                    job::JobSystem& jobs) noexcept;

void compose_bone_matrices_reference(const Mat3x4* parents,
                                     const Mat3x4* locals,
                                     Mat3x4* out_world,
                                     uint32_t count) noexcept;

} // namespace corona::vfx_skin

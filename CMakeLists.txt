cmake_minimum_required(VERSION 3.24)
project(CoronaMT LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(CORONA_MT_BUILD_HOST_RA3 "Build x86 RA3 1.12 host adapter DLLs" ON)
option(CORONA_MT_BUILD_TESTS "Build offline unit & stress tests" ON)
option(CORONA_MT_ENABLE_AVX2 "Enable AVX2 dispatch kernels in corona_core" ON)

if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")
    add_compile_options(/W4 /WX /utf-8 /wd4324 /permissive- /Zc:__cplusplus /MP /EHsc)
    add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
endif()

# ============================================================================
# 1. Independent Multi-Threading Engine Core (corona_core)
#    ZERO RA3 addresses, ZERO hooks, builds cleanly for BOTH x86 and x64!
# ============================================================================
add_library(corona_core STATIC
    core/base/capacity_ledger.cpp
    core/base/persistent_arena.cpp
    core/job/job_system.cpp
    core/alloc/tls_slab_allocator.cpp
    core/spatial/aabb_broadphase.cpp
    core/spatial/spatial_collision.cpp
    core/swarm/swarm_engine.cpp
    core/swarm/swarm_cull.cpp
    core/pathfind/parallel_astar.cpp
    core/shroud/incremental_shroud.cpp
    core/vfx_skin/simd_vfx_skin.cpp
    core/render_frame/particle_batch_sorter.cpp
    core/render_frame/point_light_grid.cpp
    core/render_frame/render_snapshot.cpp
    core/telemetry/pipeline_profiler.cpp
)
target_include_directories(corona_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

# Compile SIMD-heavy kernels with /arch:AVX2 (x86/x64) when enabled, with runtime CPUID guard!
if(MSVC AND CORONA_MT_ENABLE_AVX2)
    set_source_files_properties(
        core/vfx_skin/simd_vfx_skin.cpp
        core/render_frame/point_light_grid.cpp
        core/shroud/incremental_shroud.cpp
        core/spatial/aabb_broadphase.cpp
        core/spatial/spatial_collision.cpp
        core/swarm/swarm_engine.cpp
        core/swarm/swarm_cull.cpp
        PROPERTIES COMPILE_OPTIONS "/arch:AVX2"
    )
    target_compile_definitions(corona_core PUBLIC CORONA_MT_AVX2_COMPILED=1)
endif()

# ============================================================================
# 2. RA3 1.12 x86 Host Adapter & Standalone Drop-In External DLLs
# ============================================================================
if(CORONA_MT_BUILD_HOST_RA3 AND CMAKE_SIZEOF_VOID_P EQUAL 4)
    add_library(CoronaMT SHARED
        host_ra3/loader/dllmain.cpp
        host_ra3/loader/config.cpp
        host_ra3/loader/conflict_audit.cpp
        host_ra3/loader/crash_diag.cpp
        host_ra3/hooks/inline_hook.cpp
        host_ra3/hooks/hook_manager.cpp
        host_ra3/hooks/alloc_hook.cpp
        host_ra3/hooks/bullfrog_bench.cpp
        host_ra3/hooks/d3d9_render_opt.cpp
        host_ra3/hooks/input_opt_hooks.cpp
        host_ra3/hooks/light_opt_hooks.cpp
        host_ra3/hooks/logic_opt_hooks.cpp
        host_ra3/hooks/particle_coalesce_opt.cpp
        host_ra3/hooks/particle_opt_hooks.cpp
        host_ra3/hooks/scene_opt_hooks.cpp
        host_ra3/hooks/pipeline_hooks.cpp
        host_ra3/hooks/subsystem_hooks.cpp
        host_ra3/swarm/swarm_proxy_bridge.cpp
        host_ra3/swarm/swarm_ra3_native.cpp
        host_ra3/compat/corona_compat.cpp
    )
    target_link_libraries(CoronaMT PRIVATE corona_core)
    target_include_directories(CoronaMT PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    set_target_properties(CoronaMT PROPERTIES OUTPUT_NAME "CoronaMT")

    # Local-only developer sandbox build (strictly isolated from production CoronaMT target and public git repo).
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/host_ra3/local_sandbox/camera_unlocker.cpp")
        add_library(CoronaMT_Local SHARED
            host_ra3/loader/dllmain.cpp
            host_ra3/loader/config.cpp
            host_ra3/loader/conflict_audit.cpp
            host_ra3/loader/crash_diag.cpp
            host_ra3/hooks/inline_hook.cpp
            host_ra3/hooks/hook_manager.cpp
            host_ra3/hooks/alloc_hook.cpp
            host_ra3/hooks/bullfrog_bench.cpp
            host_ra3/hooks/d3d9_render_opt.cpp
            host_ra3/hooks/input_opt_hooks.cpp
            host_ra3/hooks/light_opt_hooks.cpp
            host_ra3/hooks/logic_opt_hooks.cpp
            host_ra3/hooks/particle_coalesce_opt.cpp
            host_ra3/hooks/particle_opt_hooks.cpp
            host_ra3/hooks/scene_opt_hooks.cpp
            host_ra3/hooks/pipeline_hooks.cpp
            host_ra3/hooks/subsystem_hooks.cpp
            host_ra3/swarm/swarm_proxy_bridge.cpp
            host_ra3/swarm/swarm_ra3_native.cpp
            host_ra3/compat/corona_compat.cpp
            host_ra3/local_sandbox/camera_unlocker.cpp
            host_ra3/local_sandbox/frame_recorder.cpp
            host_ra3/local_sandbox/lossless_mesh_capture.cpp
            host_ra3/local_sandbox/gpu_swarm_renderer.cpp
            host_ra3/local_sandbox/sandbox_toolbar.cpp
        )
        target_compile_definitions(CoronaMT_Local PRIVATE CORONA_MT_LOCAL_SANDBOX=1)
        target_link_libraries(CoronaMT_Local PRIVATE corona_core user32 gdi32)
        target_include_directories(CoronaMT_Local PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        set_target_properties(CoronaMT_Local PROPERTIES OUTPUT_NAME "CoronaMT_Local")
    endif()

    # Zero-conflict drop-in proxy DLL (winmm.dll) -> forwards to SysWOW64\winmm.dll, loads CoronaMT.dll
    add_library(winmm_proxy SHARED
        host_ra3/loader/winmm_proxy.cpp
    )
    set_target_properties(winmm_proxy PROPERTIES OUTPUT_NAME "winmm")
endif()

# ============================================================================
# 3. Offline Unit, Parity, Capacity-Cliff & Concurrency Stress Tests
# ============================================================================
if(CORONA_MT_BUILD_TESTS)
    add_executable(test_corona_core tests/unit/test_corona_core.cpp)
    target_link_libraries(test_corona_core PRIVATE corona_core)

    add_executable(test_render_kernels tests/unit/test_render_kernels.cpp)
    target_link_libraries(test_render_kernels PRIVATE corona_core)

    add_executable(test_concurrency_stress tests/stress/test_concurrency_stress.cpp)
    target_link_libraries(test_concurrency_stress PRIVATE corona_core)

    add_executable(bench_corona_core tests/bench/bench_corona_core.cpp)
    target_link_libraries(bench_corona_core PRIVATE corona_core)

    if(CMAKE_SIZEOF_VOID_P EQUAL 4)
        add_executable(test_host_safety
            tests/stress/test_host_safety.cpp
            host_ra3/hooks/inline_hook.cpp
            host_ra3/hooks/hook_manager.cpp
            host_ra3/loader/conflict_audit.cpp
            host_ra3/loader/crash_diag.cpp
        )
        target_link_libraries(test_host_safety PRIVATE corona_core)
        target_include_directories(test_host_safety PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

        add_executable(test_winmm_proxy tests/stress/test_winmm_proxy.cpp)
    endif()
endif()

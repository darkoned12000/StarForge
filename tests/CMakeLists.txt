# T1: CPU-only unit tests (always run, no GPU required).
# T2/T3: Headless GPU tests (labeled `gpu`, skip with exit code 77 when no suitable GPU exists).

find_package(doctest CONFIG QUIET)

if(NOT doctest_FOUND)
    message(STATUS "doctest not installed; fetching v2.4.11")
    include(FetchContent)
    FetchContent_Declare(doctest
        GIT_REPOSITORY https://github.com/doctest/doctest.git
        GIT_TAG        v2.4.11
        GIT_SHALLOW    TRUE
    )
    FetchContent_MakeAvailable(doctest)
endif()

add_executable(starforge_tests
    main.cpp
    test_version.cpp
    test_asset_gltf.cpp
    test_asset_manager.cpp
    test_asset_hot_reload.cpp
    test_asset_material.cpp
    test_asset_lod.cpp
    test_asset_texture.cpp
    test_asset_content.cpp
    test_vulkan_version.cpp
    test_gpu_capabilities.cpp
    test_swapchain_selection.cpp
    test_precision_characterization.cpp
    test_math_conventions.cpp
    test_world_position.cpp
    test_camera_relative.cpp
    test_translation_invariance.cpp
    test_render_object.cpp
    test_sun_shadow.cpp
    test_invariance_proof.cpp
    test_statistics.cpp
    test_benchmark_result.cpp
    test_benchmark_compare.cpp
    test_budget_compare.cpp
    test_thread_scaling.cpp
    test_m5_baseline_comparison.cpp
    test_benchmark_scene.cpp
    test_cpu_timer.cpp
    test_content_generation.cpp
    test_content_streaming.cpp
    test_content_lod_transition.cpp
    test_content_budget.cpp
    test_content_cache.cpp
    test_content_flythrough.cpp
    test_content_overlay.cpp
    test_content_interstellar_flight.cpp
    test_content_integration.cpp
    test_planets.cpp
    test_planets_new.cpp
    test_job_scheduler.cpp
    test_job_determinism.cpp
    test_profiling.cpp
    test_instance_data.cpp
    test_instance_data_update.cpp
    test_ecs.cpp
    test_ai_components.cpp
    test_ai_perception.cpp
    test_ai_steering.cpp
    test_ai_behavior.cpp
    test_ai_combat.cpp
    test_ai_scheduler.cpp
    test_ai_exit_proof.cpp
    test_ai_traffic.cpp
    test_ai_physics.cpp
    test_physics.cpp
    test_audio.cpp
    test_audio_spatial.cpp
    test_audio_bridge.cpp
    test_platform.cpp
    test_game_controls.cpp
    test_gameplay.cpp
    test_game_simulation.cpp
    test_public_input_edges.cpp
    test_ui_text.cpp
    test_ui_state.cpp
    test_ui_targeting.cpp
    test_combat_fx_state.cpp
    test_targeting.cpp
    test_ui_radar.cpp
    test_ui_comms.cpp
    test_ui_station.cpp
    test_ui_map.cpp
    test_m16_exit_proof.cpp
    test_ui_menu.cpp
    ${PROJECT_SOURCE_DIR}/apps/game/game_bridge.cpp
    ${PROJECT_SOURCE_DIR}/apps/game/game_simulation.cpp
    ${PROJECT_SOURCE_DIR}/apps/game/combat_fx_state.cpp
    ${PROJECT_SOURCE_DIR}/apps/game/ui_state.cpp
    ${PROJECT_SOURCE_DIR}/apps/game/targeting.cpp
    ${PROJECT_SOURCE_DIR}/apps/game/ui_comms.cpp
    ${PROJECT_SOURCE_DIR}/apps/game/ui_station.cpp
    ${PROJECT_SOURCE_DIR}/apps/game/ui_map.cpp
    ${PROJECT_SOURCE_DIR}/apps/game/ui_menu.cpp
)

target_link_libraries(starforge_tests
    PRIVATE
        starforge_core
        starforge_asset
        starforge_bench
        starforge_content
        starforge_jobs
        starforge_planets
        starforge_math
        starforge_spatial
        starforge_stats
        starforge_vulkan_core
        starforge_ecs
        starforge_ai
        starforge_gameplay
        starforge_physics
        starforge_audio
        starforge_platform
        doctest::doctest
)

# M5 Phase 1: the CPU suite must not link the Vulkan loader. The public-API
# tests exercise real renderers and are kept in their own backend-linked target.
add_executable(starforge_public_api_tests
    main.cpp
    test_public_application.cpp
    test_public_asset.cpp
    test_public_audio.cpp
    test_public_math_world.cpp
    test_public_renderer.cpp
    test_public_starfield.cpp
    test_public_toon.cpp
)

target_link_libraries(starforge_public_api_tests
    PRIVATE
        starforge_public_api
        doctest::doctest
)

starforge_set_warnings(starforge_public_api_tests)

add_test(NAME starforge_public_api_tests COMMAND starforge_public_api_tests)

starforge_set_warnings(starforge_tests)

# M5 Phase 1 gate: the CPU suite must not need the Vulkan loader at runtime.
# starforge_bench propagates starforge_vulkan_queue (which links Vulkan) for
# its GPU harness, but no CPU test references a Vulkan symbol. Without
# --as-needed the linker records every shared library on the command line as
# DT_NEEDED anyway; with it the unused loader is dropped and
# check_cpu_tests_no_vulkan.py stays honest.
target_link_options(starforge_tests PRIVATE "LINKER:--as-needed")

target_include_directories(starforge_tests PRIVATE ${PROJECT_SOURCE_DIR}/apps/game)

target_compile_definitions(starforge_tests
    PRIVATE
        STARFORGE_BUDGETS_FILE="${PROJECT_SOURCE_DIR}/benchmarks/budgets.json"
        STARFORGE_M5_BASELINE_DIR="${PROJECT_SOURCE_DIR}/benchmarks/baselines"
        STARFORGE_M5_REPORT_FILE="${PROJECT_SOURCE_DIR}/benchmarks/m5-vs-budget.md"
        STARFORGE_ASSET_DIR="${PROJECT_SOURCE_DIR}/assets/models"
)

add_test(NAME starforge_tests COMMAND starforge_tests)

# 4.4b: the committed comparison can be regenerated by the report tool.
add_test(NAME budget_report_generation
    COMMAND starforge_bench_report
            ${PROJECT_SOURCE_DIR}/benchmarks/budgets.json
            ${PROJECT_SOURCE_DIR}/benchmarks/baselines/competent_10k.json
            ${CMAKE_CURRENT_BINARY_DIR}/baseline-vs-budget.md
)

# 5.5.6c: the scaling tool runs a reduced 1/2/4-thread workload as a smoke test.
add_test(NAME scaling_bench_smoke
    COMMAND starforge_scaling_bench
            --output ${CMAKE_CURRENT_BINARY_DIR}/scaling_smoke.json
            --threads 1,2,4
            --repeats 2
            --batches 4
            --cells-per-batch 8
)

add_executable(starforge_gpu_tests
    gpu_main.cpp
    test_headless_device.cpp
    test_gpu_resources_upload.cpp
    test_compute_dispatch.cpp
    test_resource_pooling.cpp
    test_clear_render.cpp
    test_asset_gltf.cpp
    test_image_readback.cpp
    test_image_layout_tracking.cpp
    test_depth_format.cpp
    test_offscreen_render.cpp
    test_mesh_render.cpp
    test_bda_simple.cpp
    test_cube_render.cpp
    test_toon_render.cpp
    test_shadow_render.cpp
    test_ecs_render.cpp
    test_gpu_cull_parity.cpp
    test_gpu_indirect_cull.cpp
    test_gpu_feature_fallback.cpp
    test_gpu_driven_benchmark.cpp
    test_depth_ordering.cpp
    test_starfield_render.cpp
    test_parallel_secondary.cpp
    test_planet_patch_render.cpp
    test_environment_render.cpp
    test_asteroid_render.cpp
    test_sun_render.cpp
    test_environment_effects.cpp
    test_golden_starfield.cpp
    test_golden_toon.cpp
    test_toon_showcase.cpp
    test_hdr_pipeline.cpp
    test_hdr_resolve.cpp
    test_toon_crease.cpp
    test_hud.cpp
    test_ui_render.cpp
    test_planet_render.cpp
    test_rock_field.cpp
    test_combat_fx.cpp
    test_faction_look.cpp
    test_nebula_optimized.cpp
    test_atmosphere_render.cpp
    test_vulkan_retirement.cpp
    test_naive_control.cpp
    test_gpu_timestamps.cpp
    test_vma_memory_snapshot.cpp
    test_benchmark_baseline.cpp
)

target_link_libraries(starforge_gpu_tests
    PRIVATE
        starforge_core
        starforge_asset
        starforge_bench
        starforge_gpu_driven_bench
        starforge_math
        starforge_planets
        starforge_spatial
        starforge_vulkan
        starforge_gpu
        starforge_environment
        starforge_ecs
        doctest::doctest
)

target_compile_definitions(starforge_gpu_tests
    PRIVATE
        STARFORGE_SHADER_DIR="${PROJECT_BINARY_DIR}/shaders"
        STARFORGE_BASELINE_DIR="${CMAKE_CURRENT_BINARY_DIR}/benchmarks/baselines"
        STARFORGE_GOLDEN_DIR="${PROJECT_SOURCE_DIR}/tests/goldens"
        STARFORGE_ASSET_DIR="${PROJECT_SOURCE_DIR}/assets/models"
        STARFORGE_GPU_TESTS=1
)

target_include_directories(starforge_gpu_tests SYSTEM
    PRIVATE
        ${PROJECT_SOURCE_DIR}/third_party/stb
)

# glm::glm linked via starforge_math (PUBLIC)

target_include_directories(starforge_tests SYSTEM
    PRIVATE
        ${PROJECT_SOURCE_DIR}/third_party
        ${PROJECT_SOURCE_DIR}/third_party/vma # instance_data.hpp includes vk_mem_alloc.h
        ${PROJECT_SOURCE_DIR}/include          # public facade headers (audio, math, world)
)

if(TARGET starforge_shaders)
    add_dependencies(starforge_gpu_tests starforge_shaders)
endif()

starforge_set_warnings(starforge_gpu_tests)

add_test(NAME starforge_gpu_tests COMMAND starforge_gpu_tests)
set_tests_properties(starforge_gpu_tests PROPERTIES
    LABELS "gpu"
    SKIP_RETURN_CODE 77
)

# M5 Phase 4: run the GPU suite with each optional feature forced off. The
# fallback tests assert the capability flags and the draw path actually used.
add_test(NAME gpu_tests_no_draw_indirect_count COMMAND starforge_gpu_tests)
set_tests_properties(gpu_tests_no_draw_indirect_count PROPERTIES
    LABELS "gpu"
    SKIP_RETURN_CODE 77
    ENVIRONMENT "STARFORGE_DISABLE_FEATURES=drawIndirectCount"
)

add_test(NAME gpu_tests_no_bindless COMMAND starforge_gpu_tests)
set_tests_properties(gpu_tests_no_bindless PROPERTIES
    LABELS "gpu"
    SKIP_RETURN_CODE 77
    ENVIRONMENT "STARFORGE_DISABLE_FEATURES=bindless"
)

if(NOT CMAKE_CROSSCOMPILING)
    add_custom_command(TARGET starforge_tests POST_BUILD
        COMMAND starforge_tests
        COMMENT "Running CPU unit tests"
    )
endif()

add_custom_target(check
    COMMAND ${CMAKE_CTEST_COMMAND} --output-on-failure
    DEPENDS starforge_tests starforge_gpu_tests
)

# M9.8 leakage gates: public headers must stay Vulkan/VMA/SDL/GLM-free,
# and an external consumer must compile against include/ alone.
find_program(STARFORGE_PYTHON3 NAMES python3)
if(STARFORGE_PYTHON3)
    add_test(NAME public_leakage_scan
        COMMAND ${STARFORGE_PYTHON3} ${CMAKE_CURRENT_SOURCE_DIR}/check_public_leakage.py
                ${PROJECT_SOURCE_DIR}/include/starforge)
    add_test(NAME public_leakage_selftest
        COMMAND ${STARFORGE_PYTHON3} ${CMAKE_CURRENT_SOURCE_DIR}/check_public_leakage.py --self-test)

    # M5 Phase 1 gates: CPU suite must be loader-free; render conventions hold.
    add_test(NAME cpu_tests_no_vulkan_runtime
        COMMAND ${STARFORGE_PYTHON3} ${CMAKE_CURRENT_SOURCE_DIR}/check_cpu_tests_no_vulkan.py
                $<TARGET_FILE:starforge_tests>)
    add_test(NAME render_conventions
        COMMAND ${STARFORGE_PYTHON3} ${CMAKE_CURRENT_SOURCE_DIR}/check_render_conventions.py
                ${PROJECT_SOURCE_DIR})
    add_test(NAME generate_assets_validation
        COMMAND ${STARFORGE_PYTHON3} ${CMAKE_CURRENT_SOURCE_DIR}/test_generate_assets.py)
endif()

add_test(NAME public_consumer_compile
    COMMAND ${CMAKE_CXX_COMPILER} -std=c++26 -fsyntax-only
            -I${PROJECT_SOURCE_DIR}/include
            ${CMAKE_CURRENT_SOURCE_DIR}/public_consumer.cpp)

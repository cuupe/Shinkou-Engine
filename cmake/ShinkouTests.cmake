function(shinkou_test target source)
    add_executable(${target} "${SHINKOU_TEST_ROOT}/${source}")
    target_link_libraries(${target} PRIVATE ${ARGN})
    add_test(NAME ${target} COMMAND ${target})
endfunction()

add_executable(shinkou_coroutine_tests
    "${SHINKOU_TEST_ROOT}/core/CoroutineTests.cpp"
    "${SHINKOU_ENGINE_ROOT}/src/jobs/JobSystem.cpp")
target_compile_features(shinkou_coroutine_tests PRIVATE cxx_std_20)
target_link_libraries(shinkou_coroutine_tests PRIVATE shinkou_coroutine_runtime)
add_test(NAME shinkou_coroutine_tests COMMAND shinkou_coroutine_tests)
set_tests_properties(shinkou_coroutine_tests PROPERTIES TIMEOUT 60)
shinkou_test(shinkou_engine_coroutine_tests core/EngineCoroutineTests.cpp ShinkouEngine::Coroutines)
set_tests_properties(shinkou_engine_coroutine_tests PROPERTIES TIMEOUT 30)
shinkou_test(shinkou_render_graph_tests render/RenderGraphTests.cpp shinkou_engine)

add_executable(shinkou_dynamic_resolution_tests "${SHINKOU_TEST_ROOT}/render/DynamicResolutionTests.cpp")
target_compile_features(shinkou_dynamic_resolution_tests PRIVATE cxx_std_17)
target_include_directories(shinkou_dynamic_resolution_tests PRIVATE "${SHINKOU_ENGINE_ROOT}/include")
add_test(NAME shinkou_dynamic_resolution_tests COMMAND shinkou_dynamic_resolution_tests)

add_executable(shinkou_skin_deformation_tests "${SHINKOU_TEST_ROOT}/animation/SkinDeformationTests.cpp")
target_compile_features(shinkou_skin_deformation_tests PRIVATE cxx_std_17)
target_include_directories(shinkou_skin_deformation_tests PRIVATE
    "${SHINKOU_ENGINE_ROOT}/include")
add_test(NAME shinkou_skin_deformation_tests COMMAND shinkou_skin_deformation_tests)

shinkou_test(shinkou_render_geometry_tests render/RenderGeometryTests.cpp shinkou_engine)
shinkou_test(shinkou_gpu_memory_allocator_tests render/GpuMemoryAllocatorTests.cpp shinkou_engine)
shinkou_test(shinkou_texture_model_tests render/TextureModelTests.cpp shinkou_engine)
shinkou_test(shinkou_texture_streaming_tests render/TextureStreamingTests.cpp shinkou_engine)
shinkou_test(shinkou_texture_backend_mapping_tests render/TextureBackendMappingTests.cpp shinkou_engine)
shinkou_test(shinkou_pbr_render_pipeline_tests render/PbrRenderPipelineTests.cpp shinkou_engine)
shinkou_test(shinkou_vfx_pipeline_tests render/VfxPipelineTests.cpp shinkou_engine)
add_test(NAME shinkou_vfx_pipeline_dx12_tests COMMAND shinkou_vfx_pipeline_tests dx12)
add_test(NAME shinkou_vfx_pipeline_vulkan_tests COMMAND shinkou_vfx_pipeline_tests vulkan)
set_tests_properties(shinkou_vfx_pipeline_tests shinkou_vfx_pipeline_dx12_tests
    shinkou_vfx_pipeline_vulkan_tests PROPERTIES SKIP_RETURN_CODE 77)
shinkou_test(shinkou_lighting_pipeline_tests render/LightingPipelineTests.cpp shinkou_engine)
shinkou_test(shinkou_lightmap_bake_tests render/LightmapBakeTests.cpp shinkou_engine)
shinkou_test(shinkou_offline_render_tests render/OfflineRenderTests.cpp shinkou_engine)
add_executable(shinkou_screen_effects_tests "${SHINKOU_TEST_ROOT}/render/ScreenEffectsTests.cpp")
target_link_libraries(shinkou_screen_effects_tests PRIVATE shinkou_engine)
foreach(screen_api IN ITEMS dx11 dx12 vulkan)
    add_test(NAME shinkou_screen_effects_${screen_api}_tests COMMAND shinkou_screen_effects_tests ${screen_api})
    set_tests_properties(shinkou_screen_effects_${screen_api}_tests PROPERTIES
        SKIP_RETURN_CODE 77 FAIL_REGULAR_EXPRESSION "Vulkan error:" TIMEOUT 90)
endforeach()
shinkou_test(shinkou_ray_lighting_scene_tests render/RayLightingSceneTests.cpp shinkou_engine)
shinkou_test(shinkou_static_mesh_page_tests render/StaticMeshPageTests.cpp shinkou_engine)
shinkou_test(shinkou_particles3d_tests render/Particles3DTests.cpp shinkou_engine)
foreach(api IN ITEMS dx11 dx12 vulkan)
    foreach(feature IN ITEMS particles3d texture_streaming)
        add_test(NAME shinkou_${feature}_${api}_tests COMMAND shinkou_${feature}_tests ${api})
        set_tests_properties(shinkou_${feature}_${api}_tests PROPERTIES SKIP_RETURN_CODE 77)
    endforeach()
endforeach()
shinkou_test(shinkou_forward_light_tiles_tests render/ForwardLightTilesTests.cpp shinkou_engine)
foreach(light_api IN ITEMS dx11 dx12 vulkan)
    add_test(NAME shinkou_forward_light_tiles_${light_api}_tests
        COMMAND shinkou_forward_light_tiles_tests --gpu-${light_api})
    set_tests_properties(shinkou_forward_light_tiles_${light_api}_tests PROPERTIES
        SKIP_RETURN_CODE 77 FAIL_REGULAR_EXPRESSION "Vulkan error:" TIMEOUT 90)
endforeach()
shinkou_test(shinkou_shader_pipeline_library_tests render/ShaderPipelineLibraryTests.cpp shinkou_engine)
shinkou_test(shinkou_render_capture_budget_tests render/RenderCaptureBudgetTests.cpp shinkou_engine)
shinkou_test(shinkou_advanced_render_features_tests render/AdvancedRenderFeaturesTests.cpp shinkou_engine)
shinkou_test(shinkou_render_feature_graph_builder_tests render/RenderFeatureGraphBuilderTests.cpp shinkou_engine)
shinkou_test(shinkou_render_pipeline_customization_tests render/RenderPipelineCustomizationTests.cpp shinkou_engine)

add_executable(shinkou_gpu_features_tests "${SHINKOU_TEST_ROOT}/render/GpuFeaturesTests.cpp")
target_link_libraries(shinkou_gpu_features_tests PRIVATE shinkou_engine)
foreach(api IN ITEMS dx11 dx12 vulkan)
    add_test(NAME shinkou_gpu_features_${api}_tests COMMAND shinkou_gpu_features_tests ${api})
    set_tests_properties(shinkou_gpu_features_${api}_tests PROPERTIES SKIP_RETURN_CODE 77
        FAIL_REGULAR_EXPRESSION "Vulkan error:" TIMEOUT 90)
endforeach()

add_executable(shinkou_render_pipeline_execution_tests "${SHINKOU_TEST_ROOT}/render/RenderPipelineExecutionTests.cpp")
target_link_libraries(shinkou_render_pipeline_execution_tests PRIVATE shinkou_engine)
target_compile_definitions(shinkou_render_pipeline_execution_tests PRIVATE
    SHINKOU_PIPELINE_TEST_SHADER="${SHINKOU_TEST_ROOT}/shaders/PipelineTransform.hlsl"
    SHINKOU_PIPELINE_TEST_SPIRV="${CMAKE_CURRENT_BINARY_DIR}/pipeline_transform.spv")
if(SHINKOU_WITH_VULKAN AND SHINKOU_BUILTIN_GLSLC)
    add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/pipeline_transform.spv"
        COMMAND "${SHINKOU_BUILTIN_GLSLC}" -x hlsl -fshader-stage=frag
            -fentry-point=main -DSHINKOU_SPIRV=1
            -o "${CMAKE_CURRENT_BINARY_DIR}/pipeline_transform.spv"
            "${SHINKOU_TEST_ROOT}/shaders/PipelineTransform.hlsl"
        DEPENDS "${SHINKOU_TEST_ROOT}/shaders/PipelineTransform.hlsl" VERBATIM)
    add_custom_target(shinkou_pipeline_test_shaders DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/pipeline_transform.spv")
    add_dependencies(shinkou_render_pipeline_execution_tests shinkou_pipeline_test_shaders)
endif()
add_test(NAME shinkou_render_pipeline_execution_tests COMMAND shinkou_render_pipeline_execution_tests)
set_tests_properties(shinkou_render_pipeline_execution_tests PROPERTIES SKIP_RETURN_CODE 77)
add_test(NAME shinkou_render_pipeline_dx12_tests COMMAND shinkou_render_pipeline_execution_tests dx12)
add_test(NAME shinkou_render_pipeline_vulkan_tests COMMAND shinkou_render_pipeline_execution_tests vulkan)
set_tests_properties(shinkou_render_pipeline_dx12_tests shinkou_render_pipeline_vulkan_tests PROPERTIES SKIP_RETURN_CODE 77)

option(SHINKOU_TEST_UPSCALERS "Check installed FSR and XeSS runtimes on DX12" OFF)
if(WIN32 AND SHINKOU_TEST_UPSCALERS)
    foreach(provider IN ITEMS fsr xess)
        add_test(NAME shinkou_${provider}_dx12_tests
            COMMAND shinkou_render_pipeline_execution_tests dx12 --${provider})
        set_tests_properties(shinkou_${provider}_dx12_tests PROPERTIES
            SKIP_RETURN_CODE 77 TIMEOUT 90 RUN_SERIAL TRUE)
    endforeach()
endif()
option(SHINKOU_TEST_DLSS "Exercise installed NGX runtime on a supported GPU" OFF)
if(SHINKOU_TEST_DLSS)
    if(WIN32)
        add_executable(shinkou_dlss_advanced_tests "${SHINKOU_TEST_ROOT}/render/DlssAdvancedTests.cpp")
        target_link_libraries(shinkou_dlss_advanced_tests PRIVATE shinkou_engine)
        foreach(effect IN ITEMS generation reconstruction)
            add_test(NAME shinkou_dlss_${effect}_tests COMMAND shinkou_dlss_advanced_tests ${effect})
            set_tests_properties(shinkou_dlss_${effect}_tests PROPERTIES
                SKIP_RETURN_CODE 77 TIMEOUT 90 RUN_SERIAL TRUE)
        endforeach()
    endif()
    foreach(render_api IN ITEMS dx11 dx12 vulkan)
        add_test(NAME shinkou_dlss_${render_api}_tests
            COMMAND shinkou_render_pipeline_execution_tests ${render_api} --dlss)
        set_tests_properties(shinkou_dlss_${render_api}_tests PROPERTIES
            SKIP_RETURN_CODE 77 TIMEOUT 45 RUN_SERIAL TRUE)
    endforeach()
endif()

add_executable(shinkou_environment_exposure_tests "${SHINKOU_TEST_ROOT}/render/EnvironmentExposureTests.cpp")
target_link_libraries(shinkou_environment_exposure_tests PRIVATE shinkou_engine)
foreach(render_api IN ITEMS dx11 dx12 vulkan)
    add_test(NAME shinkou_environment_exposure_${render_api}_tests COMMAND shinkou_environment_exposure_tests ${render_api})
    set_tests_properties(shinkou_environment_exposure_${render_api}_tests PROPERTIES SKIP_RETURN_CODE 77)
endforeach()

set_tests_properties(shinkou_render_pipeline_vulkan_tests shinkou_environment_exposure_vulkan_tests
    PROPERTIES FAIL_REGULAR_EXPRESSION "Vulkan error:")
if(SHINKOU_TEST_DLSS)
    set_tests_properties(shinkou_dlss_vulkan_tests PROPERTIES FAIL_REGULAR_EXPRESSION "Vulkan error:")
endif()

shinkou_test(shinkou_render_diagnostics_tests render/RenderDiagnosticsTests.cpp shinkou_engine)
shinkou_test(shinkou_renderer_diagnostics_service_tests render/RendererDiagnosticsServiceTests.cpp shinkou_engine)
shinkou_test(shinkou_render_graph_scheduler_tests render/RenderGraphSchedulerTests.cpp shinkou_engine)
shinkou_test(shinkou_queue_sync_tests render/QueueSyncTests.cpp shinkou_engine)
shinkou_test(shinkou_descriptor_allocator_tests render/DescriptorAllocatorTests.cpp shinkou_engine)
shinkou_test(shinkou_audio_tests audio/AudioSystemTests.cpp shinkou_engine)
shinkou_test(shinkou_audio_scene_system_tests audio/AudioSceneSystemTests.cpp shinkou_engine)
shinkou_test(shinkou_input_tests platform/InputSystemTests.cpp shinkou_engine)
shinkou_test(shinkou_game_object_tests ecs/GameObjectTests.cpp shinkou_engine)
shinkou_test(shinkou_ecs_store_tests ecs/EcsStoreTests.cpp shinkou_engine)
shinkou_test(shinkou_ecs_runtime_tests ecs/EcsRuntimeTests.cpp shinkou_engine)
shinkou_test(shinkou_world_transform_tests ecs/WorldTransformTests.cpp shinkou_engine)
shinkou_test(shinkou_reflection_tests ecs/ReflectionTests.cpp shinkou_engine)
shinkou_test(shinkou_animation_layer_tests animation/AnimationLayerTests.cpp shinkou_engine)
shinkou_test(shinkou_animation_asset_tests animation/AnimationAssetTests.cpp shinkou_engine)
shinkou_test(shinkou_avatar_tests animation/AvatarTests.cpp shinkou_engine)
shinkou_test(shinkou_animation_tests animation/AnimationTests.cpp shinkou_engine)
shinkou_test(shinkou_math_tests core/MathTests.cpp shinkou_engine)
shinkou_test(shinkou_physics_world_tests physics/PhysicsWorldTests.cpp shinkou_physics)
shinkou_test(shinkou_editor_ui_model_tests editor/EditorUiModelTests.cpp shinkou_engine)
shinkou_test(shinkou_transform_inspector_tests editor/TransformInspectorTests.cpp shinkou_engine)
shinkou_test(shinkou_editor_localization_tests editor/EditorLocalizationTests.cpp shinkou_engine)
shinkou_test(shinkou_file_system_tests editor/FileSystemTests.cpp shinkou_engine)

# The platform contract is tested against both backends: the Windows
# native kernel-object backend and the portable standard-library one.
# Linking the isolated platform library keeps this target independent of
# renderer/editor translation units.
shinkou_test(shinkou_frame_thread_tests platform/FrameThreadTests.cpp shinkou_engine)
shinkou_test(shinkou_platform_system_tests platform/PlatformSystemTests.cpp shinkou_platform_system)
set_tests_properties(shinkou_platform_system_tests PROPERTIES TIMEOUT 120)
if(MINGW)
    # The process contract relaunches this executable without PATH.
    target_link_options(shinkou_platform_system_tests PRIVATE -static)
endif()
if(WIN32)
    shinkou_test(shinkou_vfs_tests platform/VirtualFileSystemTests.cpp shinkou_platform_system)
    add_test(NAME shinkou_vfs_dpapi_tests COMMAND shinkou_vfs_tests --dpapi)
    set_tests_properties(shinkou_vfs_tests shinkou_vfs_dpapi_tests PROPERTIES TIMEOUT 60)
    shinkou_test(shinkou_asset_pack_tests assets/AssetPackTests.cpp ShinkouEngine::AssetPack)
    set_tests_properties(shinkou_asset_pack_tests PROPERTIES TIMEOUT 60)
    shinkou_test(shinkou_asset_update_tests assets/AssetUpdateTests.cpp ShinkouEngine::AssetPack bcrypt)
    set_tests_properties(shinkou_asset_update_tests PROPERTIES TIMEOUT 60)
endif()

shinkou_test(shinkou_window_file_drop_tests platform/WindowFileDropTests.cpp shinkou_engine)
shinkou_test(shinkou_asset_preview_tests editor/AssetPreviewTests.cpp shinkou_engine)
shinkou_test(shinkou_editor_asset_index_tests editor/EditorAssetIndexTests.cpp shinkou_engine)

add_executable(shinkou_editor_audio_preview_tests "${SHINKOU_TEST_ROOT}/editor/EditorAudioPreviewTests.cpp")
add_executable(shinkou_editor_asset_inspection_tests "${SHINKOU_TEST_ROOT}/editor/EditorAssetInspectionTests.cpp")
target_compile_definitions(shinkou_editor_asset_inspection_tests PRIVATE
    SHINKOU_EDITOR_TEST_FIXTURE_DIR="${SHINKOU_TEST_ROOT}/fixtures")
target_link_libraries(shinkou_editor_asset_inspection_tests PRIVATE shinkou_engine shinkou_asset_readers)
add_test(NAME shinkou_editor_asset_inspection_tests COMMAND shinkou_editor_asset_inspection_tests)
target_link_libraries(shinkou_editor_audio_preview_tests PRIVATE shinkou_engine)
add_test(NAME shinkou_editor_audio_preview_tests COMMAND shinkou_editor_audio_preview_tests)

shinkou_test(shinkou_editor_image_preview_tests editor/EditorImagePreviewTests.cpp shinkou_engine)

add_executable(shinkou_editor_video_preview_tests "${SHINKOU_TEST_ROOT}/editor/EditorVideoPreviewTests.cpp")
target_compile_definitions(shinkou_editor_video_preview_tests PRIVATE
    SHINKOU_EDITOR_TEST_FIXTURE_DIR="${SHINKOU_TEST_ROOT}/fixtures")
target_link_libraries(shinkou_editor_video_preview_tests PRIVATE shinkou_engine)
add_test(NAME shinkou_editor_video_preview_tests COMMAND shinkou_editor_video_preview_tests)

shinkou_test(shinkou_editor_model_preview_tests editor/EditorModelPreviewTests.cpp shinkou_engine)
shinkou_test(shinkou_editor_model_preview_scene_tests editor/EditorModelPreviewSceneTests.cpp shinkou_engine)
shinkou_test(shinkou_editor_model_preview_renderer_tests editor/EditorModelPreviewRendererTests.cpp shinkou_engine)
if(WIN32)
    foreach(api IN ITEMS dx11 dx12 vulkan)
        add_test(NAME shinkou_editor_model_preview_${api}_tests
            COMMAND shinkou_editor_model_preview_renderer_tests ${api} --require-native)
        set_tests_properties(shinkou_editor_model_preview_${api}_tests PROPERTIES
            SKIP_RETURN_CODE 77 FAIL_REGULAR_EXPRESSION "Vulkan error:" TIMEOUT 60 RUN_SERIAL TRUE)
    endforeach()
endif()
add_executable(shinkou_editor_world_viewport_tests "${SHINKOU_TEST_ROOT}/editor/EditorWorldViewportTests.cpp")
shinkou_test(shinkou_editor_controls_tests editor/EditorControlsTests.cpp shinkou_engine)
target_link_libraries(shinkou_editor_world_viewport_tests PRIVATE shinkou_engine)
add_test(NAME shinkou_editor_world_viewport_tests COMMAND shinkou_editor_world_viewport_tests)

shinkou_test(shinkou_editor_gltf_preview_tests editor/EditorGltfPreviewTests.cpp shinkou_engine)
shinkou_test(shinkou_editor_command_bus_tests editor/EditorCommandBusTests.cpp shinkou_engine)
shinkou_test(shinkou_editor_build_system_tests editor/EditorBuildSystemTests.cpp shinkou_engine)
shinkou_test(shinkou_editor_compile_commands_tests editor/EditorCompileCommandsTests.cpp shinkou_engine)
shinkou_test(shinkou_editor_project_integration_tests editor/EditorProjectIntegrationTests.cpp shinkou_engine)
shinkou_test(shinkou_editor_selection_tests editor/EditorSelectionTests.cpp shinkou_engine)
shinkou_test(shinkou_render_view_tests editor/RenderViewTests.cpp shinkou_engine)
shinkou_test(shinkou_ui_runtime_tests ui/UiRuntimeTests.cpp shinkou_engine)
shinkou_test(shinkou_input_bridge_tests ui/InputBridgeTests.cpp shinkou_engine)
shinkou_test(shinkou_theme_tests ui/ThemeTests.cpp shinkou_engine)
shinkou_test(shinkou_dock_layout_tests editor/DockLayoutTests.cpp shinkou_engine)
shinkou_test(shinkou_ui_render_tests ui/UiRenderTests.cpp shinkou_engine)
shinkou_test(shinkou_editor_interaction_tests editor/EditorInteractionTests.cpp shinkou_engine)
shinkou_test(shinkou_editor_asset_browser_tests editor/EditorAssetBrowserTests.cpp shinkou_engine)
shinkou_test(shinkou_editor_hierarchy_tests editor/EditorHierarchyTests.cpp shinkou_engine)
shinkou_test(shinkou_editor_presentation_tests editor/EditorPresentationTests.cpp shinkou_engine)
if(SHINKOU_WITH_IMGUI)
    target_compile_definitions(shinkou_editor_presentation_tests PRIVATE SHINKOU_TEST_GAME_DEBUG=1)
    target_link_libraries(shinkou_editor_presentation_tests PRIVATE shinkou_imgui)
endif()
shinkou_test(shinkou_editor_ui_performance_tests editor/EditorUiPerformanceTests.cpp shinkou_engine)
shinkou_test(shinkou_editor_scale_tests editor/EditorScaleTests.cpp shinkou_engine)

shinkou_test(shinkou_style_tests ui/StyleTests.cpp shinkou_engine)
shinkou_test(shinkou_media_tests ui/MediaTests.cpp shinkou_engine)

add_executable(shinkou_imgui_adapter_tests "${SHINKOU_TEST_ROOT}/ui/ImGuiAdapterTests.cpp")
target_link_libraries(shinkou_imgui_adapter_tests PRIVATE shinkou_engine)
if(SHINKOU_WITH_IMGUI)
    target_compile_definitions(shinkou_imgui_adapter_tests PRIVATE SHINKOU_WITH_IMGUI=1)
    target_include_directories(shinkou_imgui_adapter_tests PRIVATE "${IMGUI_INCLUDE_DIR}")
endif()
add_test(NAME shinkou_imgui_adapter_tests COMMAND shinkou_imgui_adapter_tests)

shinkou_test(shinkou_components_tests ui/ComponentsTests.cpp shinkou_engine)

# The job system is a leaf: it includes nothing from the engine, so this
# target compiles its translation unit directly instead of linking the
# multi-hundred-megabyte engine archive. That keeps the dependency honest
# (a stray engine include breaks the build immediately) and turns a
# several-minute link into a couple of seconds.
find_package(Threads REQUIRED)
add_executable(shinkou_jobs_tests
    "${SHINKOU_TEST_ROOT}/core/JobsTests.cpp"
    "${SHINKOU_ENGINE_ROOT}/src/jobs/JobSystem.cpp")
target_include_directories(shinkou_jobs_tests PRIVATE "${SHINKOU_ENGINE_ROOT}/include")
target_link_libraries(shinkou_jobs_tests PRIVATE Threads::Threads)
add_test(NAME shinkou_jobs_tests COMMAND shinkou_jobs_tests)

# The profiler is a leaf too: same reasoning as the job system above. Its
# test target deliberately links nothing from the engine.
add_executable(shinkou_profile_tests
    "${SHINKOU_TEST_ROOT}/core/ProfileTests.cpp"
    "${SHINKOU_ENGINE_ROOT}/src/profile/Profiler.cpp")
target_include_directories(shinkou_profile_tests PRIVATE "${SHINKOU_ENGINE_ROOT}/include")
target_link_libraries(shinkou_profile_tests PRIVATE Threads::Threads ShinkouEngine::Core)
add_test(NAME shinkou_profile_tests COMMAND shinkou_profile_tests)

shinkou_test(shinkou_math_parallel_tests core/MathParallelTests.cpp shinkou_engine)
shinkou_test(shinkou_math_advanced_tests core/MathAdvancedTests.cpp shinkou_engine)

if(SHINKOU_WITH_SPDLOG)
    shinkou_test(shinkou_logging_tests core/LoggingTests.cpp shinkou_logging)
    set_tests_properties(shinkou_logging_tests PROPERTIES TIMEOUT 60)
endif()

add_executable(shinkou_network_tests "${SHINKOU_TEST_ROOT}/platform/NetworkSystemTests.cpp")
target_link_libraries(shinkou_network_tests PRIVATE shinkou_engine)
if(WIN32)
    target_link_libraries(shinkou_network_tests PRIVATE ws2_32)
endif()
add_test(NAME shinkou_network_tests COMMAND shinkou_network_tests)


# Include subdirectory tests and multi-backend executables in the check target.
add_custom_target(shinkou_editor_checks)
function(shinkou_collect_tests directory)
    get_property(targets DIRECTORY "${directory}" PROPERTY BUILDSYSTEM_TARGETS)
    foreach(target IN LISTS targets)
        if(target MATCHES "^shinkou_.*_tests$" OR target STREQUAL "shinkou_physics_real_scene_test"
           OR target STREQUAL "shinkou_physics_example")
            add_dependencies(shinkou_editor_checks ${target})
            # Some tests use assert() for setup as well as verification.
            if(MSVC)
                target_compile_options(${target} PRIVATE /UNDEBUG)
            else()
                target_compile_options(${target} PRIVATE -UNDEBUG)
                if(MINGW AND SHINKOU_ENABLE_AVX2)
                    target_compile_options(${target} PRIVATE -mno-avx2 -mno-avx)
                endif()
            endif()
        endif()
    endforeach()
    get_property(children DIRECTORY "${directory}" PROPERTY SUBDIRECTORIES)
    foreach(child IN LISTS children)
        shinkou_collect_tests("${child}")
    endforeach()
endfunction()
shinkou_collect_tests("${CMAKE_CURRENT_SOURCE_DIR}")

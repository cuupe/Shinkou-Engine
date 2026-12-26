target_sources(shinkou_engine PRIVATE
    PropertyValue.cpp
    GameComponents.cpp
    AnimationComponents.cpp
    MotionComponents.cpp
    ConstraintComponents.cpp
    GameUiComponents.cpp
    IkComponents.cpp
    InputComponents.cpp
    ReverbComponents.cpp
    TimelineComponents.cpp
    PhysicsComponents.cpp
    RenderComponents.cpp
    SpriteComponents.cpp
    SpriteBatch.cpp)

if(SHINKOU_BUILD_TESTS AND BUILD_TESTING)
    add_custom_target(shinkou_component_checks)
    foreach(group Game Animation Physics Render Sprite Constraint GameUi Ik Input Timeline Reverb)
        string(TOLOWER "${group}" subsystem)
        set(target shinkou_${subsystem}_components_tests)
        shinkou_test(${target} components/${group}ComponentsTests.cpp shinkou_engine)
        add_dependencies(shinkou_component_checks ${target})
        set_tests_properties(${target} PROPERTIES LABELS components TIMEOUT 60)
    endforeach()
    shinkou_test(shinkou_component_mechanism_tests components/ComponentMechanismTests.cpp shinkou_engine)
    shinkou_test(shinkou_property_document_tests components/PropertyDocumentTests.cpp shinkou_engine)
    add_dependencies(shinkou_component_checks shinkou_component_mechanism_tests shinkou_property_document_tests)
    set_tests_properties(shinkou_component_mechanism_tests shinkou_property_document_tests
        PROPERTIES LABELS components TIMEOUT 60)
    shinkou_collect_tests("${CMAKE_CURRENT_SOURCE_DIR}")
    # Engine-backed tests use the same runtime DLL directory as the editor.
    set_target_properties(shinkou_physics_components_tests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
    add_test(NAME shinkou_component_engine_tests COMMAND shinkou_physics_components_tests engine)
    set_tests_properties(shinkou_component_engine_tests PROPERTIES LABELS components TIMEOUT 60)
    add_custom_target(shinkou_component_regressions)
    add_dependencies(shinkou_component_regressions shinkou_component_checks
        shinkou_game_object_tests shinkou_world_transform_tests shinkou_ecs_store_tests
        shinkou_ecs_runtime_tests shinkou_reflection_tests shinkou_math_tests
        shinkou_math_parallel_tests shinkou_animation_tests shinkou_audio_scene_system_tests
        shinkou_input_tests shinkou_ui_render_tests shinkou_ui_runtime_tests
        shinkou_editor_ui_performance_tests shinkou_editor_image_preview_tests
        shinkou_transform_inspector_tests shinkou_engine_coroutine_tests
        shinkou_editor_hierarchy_tests shinkou_editor_presentation_tests
        shinkou_editor_ui_model_tests shinkou_editor_project_integration_tests)
    if(SHINKOU_WITH_MINIAUDIO)
        add_dependencies(shinkou_component_regressions shinkou_editor_interaction_tests
            shinkou_editor_audio_preview_tests)
    endif()
endif()

if(SHINKOU_BUILD_BENCHMARKS)
    add_executable(shinkou_component_benchmarks
        "${SHINKOU_ENGINE_ROOT}/benchmarks/ComponentBenchmarks.cpp")
    target_link_libraries(shinkou_component_benchmarks PRIVATE shinkou_engine)
    add_executable(shinkou_gameplay_benchmarks
        "${SHINKOU_ENGINE_ROOT}/benchmarks/GameplayComponentBenchmarks.cpp"
        "${SHINKOU_ENGINE_ROOT}/benchmarks/GameUiComponentBenchmark.cpp"
        "${SHINKOU_ENGINE_ROOT}/benchmarks/IkComponentBenchmark.cpp"
        "${SHINKOU_ENGINE_ROOT}/benchmarks/TimelineComponentBenchmark.cpp"
        "${SHINKOU_ENGINE_ROOT}/benchmarks/ReverbComponentBenchmark.cpp")
    target_link_libraries(shinkou_gameplay_benchmarks PRIVATE shinkou_engine)
    add_executable(shinkou_gameplay_allocations
        "${SHINKOU_ENGINE_ROOT}/benchmarks/GameplayAllocationChecks.cpp")
    target_link_libraries(shinkou_gameplay_allocations PRIVATE shinkou_engine)
endif()

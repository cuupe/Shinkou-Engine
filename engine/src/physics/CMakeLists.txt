if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    cmake_minimum_required(VERSION 3.25)
    project(ShinkouPhysics VERSION 0.1.0 LANGUAGES CXX)
    set(SHINKOU_PHYSICS_STANDALONE_PROJECT ON)
    set(SHINKOU_ENGINE_ROOT "${CMAKE_CURRENT_LIST_DIR}/../..")
    set(CMAKE_CXX_STANDARD 17)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_CXX_EXTENSIONS OFF)

    option(SHINKOU_ENABLE_PHYSX "Enable PhysX integration when available" ON)
    set(SHINKOU_PHYSX_ROOT "" CACHE PATH "PhysX SDK root containing include and lib directories")
    set(SHINKOU_PHYSX_LIBRARY_DIR "" CACHE PATH "PhysX SDK library directory override")
    option(SHINKOU_BUILD_TESTS "Build standalone physics tests" ON)
    list(APPEND CMAKE_MODULE_PATH "${SHINKOU_ENGINE_ROOT}/../cmake")
    option(SHINKOU_BUILD_BENCHMARKS "Build physics microbenchmarks" OFF)
    include(ShinkouPhysX)
    include(ShinkouPhysicsRuntime)
    if(SHINKOU_BUILD_TESTS)
        include(CTest)
    endif()
endif()

if(NOT DEFINED SHINKOU_ENGINE_ROOT)
    get_filename_component(SHINKOU_ENGINE_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
endif()
if(NOT DEFINED SHINKOU_BUILD_PHYSICS_EXAMPLE)
    option(SHINKOU_BUILD_PHYSICS_EXAMPLE "Build the standalone physics library example" ON)
endif()
if(NOT DEFINED SHINKOU_BUILD_PHYSICS_PERFORMANCE_TEST)
    option(SHINKOU_BUILD_PHYSICS_PERFORMANCE_TEST "Build the PhysX dense performance test" ON)
endif()

# Bundle the engine job runtime once, including in standalone physics archives.
# shinkou_engine links this library publicly.
find_package(Threads REQUIRED)
set(SHINKOU_PHYSICS_SOURCES
    "${SHINKOU_ENGINE_ROOT}/src/jobs/JobSystem.cpp"
    "${SHINKOU_ENGINE_ROOT}/src/physics/ClothSelfCollision.cpp"
    "${SHINKOU_ENGINE_ROOT}/src/physics/ClothContinuous.cpp"
    "${SHINKOU_ENGINE_ROOT}/src/physics/ClothSurface.cpp"
    "${SHINKOU_ENGINE_ROOT}/src/physics/SimpleContinuous.cpp"
    "${SHINKOU_ENGINE_ROOT}/src/physics/SimpleContacts.cpp"
    "${SHINKOU_ENGINE_ROOT}/src/physics/SimpleJoints.cpp"
    "${SHINKOU_ENGINE_ROOT}/src/physics/SimpleSpin.cpp"
    "${SHINKOU_ENGINE_ROOT}/src/physics/SimpleIslands.cpp"
    "${SHINKOU_ENGINE_ROOT}/src/physics/PhysicsWorld.cpp"
    "${SHINKOU_ENGINE_ROOT}/src/physics/SimplePhysicsWorld.cpp"
    "${SHINKOU_ENGINE_ROOT}/src/physics/SpringRig.cpp"
    "${SHINKOU_ENGINE_ROOT}/src/physics/SpringProjection.cpp"
    "${SHINKOU_ENGINE_ROOT}/src/physics/PhysXPhysicsWorld.cpp")

add_library(shinkou_physics STATIC ${SHINKOU_PHYSICS_SOURCES})
target_link_libraries(shinkou_physics PUBLIC Threads::Threads)
if(SHINKOU_PROFILE_REALTIME AND NOT MSVC AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    set_property(SOURCE "${SHINKOU_ENGINE_ROOT}/src/physics/SpringRig.cpp"
        "${SHINKOU_ENGINE_ROOT}/src/jobs/JobSystem.cpp"
        "${SHINKOU_ENGINE_ROOT}/src/physics/ClothSelfCollision.cpp"
        "${SHINKOU_ENGINE_ROOT}/src/physics/ClothContinuous.cpp"
        "${SHINKOU_ENGINE_ROOT}/src/physics/SimpleContinuous.cpp"
        "${SHINKOU_ENGINE_ROOT}/src/physics/SimpleContacts.cpp"
        "${SHINKOU_ENGINE_ROOT}/src/physics/SimpleJoints.cpp"
        "${SHINKOU_ENGINE_ROOT}/src/physics/SimpleSpin.cpp"
        "${SHINKOU_ENGINE_ROOT}/src/physics/SimpleIslands.cpp"
        "${SHINKOU_ENGINE_ROOT}/src/physics/ClothSurface.cpp"
        "${SHINKOU_ENGINE_ROOT}/src/physics/SpringProjection.cpp"
        "${SHINKOU_ENGINE_ROOT}/src/physics/SimplePhysicsWorld.cpp"
        APPEND PROPERTY COMPILE_OPTIONS "$<$<CONFIG:Debug>:-O2>")
endif()
set_target_properties(shinkou_physics PROPERTIES OUTPUT_NAME shinkou_physics EXPORT_NAME Physics)
add_library(ShinkouEngine::Physics ALIAS shinkou_physics)
if(SHINKOU_BUILD_TESTS)
    add_executable(shinkou_cloth_tests "${SHINKOU_ENGINE_ROOT}/tests/physics/ClothSurfaceTests.cpp")
    target_link_libraries(shinkou_cloth_tests PRIVATE shinkou_physics)
    add_test(NAME shinkou_cloth_tests COMMAND shinkou_cloth_tests)
    add_executable(shinkou_spring_rig_tests "${SHINKOU_ENGINE_ROOT}/tests/physics/SpringRigTests.cpp")
    target_link_libraries(shinkou_spring_rig_tests PRIVATE shinkou_physics)
    shinkou_copy_physx_runtime(shinkou_spring_rig_tests)
    add_test(NAME shinkou_spring_rig_tests COMMAND shinkou_spring_rig_tests)
    add_executable(shinkou_simple_physics_tests "${SHINKOU_ENGINE_ROOT}/tests/physics/SimplePhysicsTests.cpp")
    target_link_libraries(shinkou_simple_physics_tests PRIVATE shinkou_physics)
    shinkou_copy_physx_runtime(shinkou_simple_physics_tests)
    add_test(NAME shinkou_simple_physics_tests COMMAND shinkou_simple_physics_tests)
    add_executable(shinkou_simple_sweep_tests "${SHINKOU_ENGINE_ROOT}/tests/physics/SimpleSweepTests.cpp")
    target_link_libraries(shinkou_simple_sweep_tests PRIVATE shinkou_physics)
    add_test(NAME shinkou_simple_sweep_tests COMMAND shinkou_simple_sweep_tests)
    add_executable(shinkou_simple_angular_sweep_tests "${SHINKOU_ENGINE_ROOT}/tests/physics/SimpleAngularSweepTests.cpp")
    target_link_libraries(shinkou_simple_angular_sweep_tests PRIVATE shinkou_physics)
    add_test(NAME shinkou_simple_angular_sweep_tests COMMAND shinkou_simple_angular_sweep_tests)
    add_executable(shinkou_physics_rotation_tests "${SHINKOU_ENGINE_ROOT}/tests/physics/RotatingBodyTests.cpp")
    target_link_libraries(shinkou_physics_rotation_tests PRIVATE shinkou_physics)
    shinkou_copy_physx_runtime(shinkou_physics_rotation_tests)
    add_test(NAME shinkou_physics_rotation_tests COMMAND shinkou_physics_rotation_tests)
    add_executable(shinkou_simple_manifold_tests "${SHINKOU_ENGINE_ROOT}/tests/physics/SimpleManifoldTests.cpp")
    target_link_libraries(shinkou_simple_manifold_tests PRIVATE shinkou_physics)
    add_test(NAME shinkou_simple_manifold_tests COMMAND shinkou_simple_manifold_tests)
    add_executable(shinkou_physics_solver_tests "${SHINKOU_ENGINE_ROOT}/tests/physics/PhysicsSolverTests.cpp")
    target_link_libraries(shinkou_physics_solver_tests PRIVATE shinkou_physics)
    shinkou_copy_physx_runtime(shinkou_physics_solver_tests)
    add_test(NAME shinkou_physics_solver_tests COMMAND shinkou_physics_solver_tests)
    add_executable(shinkou_physics_constraint_tests "${SHINKOU_ENGINE_ROOT}/tests/physics/PhysicsConstraintTests.cpp")
    target_link_libraries(shinkou_physics_constraint_tests PRIVATE shinkou_physics)
    shinkou_copy_physx_runtime(shinkou_physics_constraint_tests)
    add_test(NAME shinkou_physics_constraint_tests COMMAND shinkou_physics_constraint_tests)
    add_executable(shinkou_physics_dynamics_tests "${SHINKOU_ENGINE_ROOT}/tests/physics/RigidDynamicsTests.cpp")
    target_link_libraries(shinkou_physics_dynamics_tests PRIVATE shinkou_physics)
    shinkou_copy_physx_runtime(shinkou_physics_dynamics_tests)
    add_test(NAME shinkou_physics_dynamics_tests COMMAND shinkou_physics_dynamics_tests)
endif()

target_include_directories(shinkou_physics
    PUBLIC "${SHINKOU_ENGINE_ROOT}/include")
target_compile_features(shinkou_physics PUBLIC cxx_std_17)

if(MSVC)
    target_compile_options(shinkou_physics PRIVATE /W4 /permissive-)
else()
    target_compile_options(shinkou_physics PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(SHINKOU_WITH_PHYSX)
    target_include_directories(shinkou_physics PRIVATE "${PHYSX_INCLUDE_DIR}")
    target_link_libraries(shinkou_physics PRIVATE ${PHYSX_LIBRARIES})
    target_compile_definitions(shinkou_physics PRIVATE SHINKOU_WITH_PHYSX=1)
    # PhysX headers require exactly one of _DEBUG/NDEBUG. MSVC provides this
    # through its configuration, while MinGW does not consistently do so for
    # a Debug single-config build.
    target_compile_definitions(shinkou_physics PRIVATE
        "$<$<CONFIG:Debug>:_DEBUG=1>"
        "$<$<NOT:$<CONFIG:Debug>>:NDEBUG=1>")
    if(SHINKOU_WITH_PHYSX_EXTENSIONS)
        target_compile_definitions(shinkou_physics PRIVATE SHINKOU_WITH_PHYSX_EXTENSIONS=1)
    endif()
    if(SHINKOU_WITH_PHYSX_COOKING)
        target_compile_definitions(shinkou_physics PRIVATE SHINKOU_WITH_PHYSX_COOKING=1)
    endif()
endif()

if(SHINKOU_BUILD_PHYSICS_EXAMPLE)
    add_executable(shinkou_physics_example "${SHINKOU_ENGINE_ROOT}/samples/physics/PhysicsStandaloneExample.cpp")
    target_link_libraries(shinkou_physics_example PRIVATE shinkou_physics)
    set_target_properties(shinkou_physics_example PROPERTIES OUTPUT_NAME shinkou_physics_example)
    shinkou_copy_physx_runtime(shinkou_physics_example)
    if(BUILD_TESTING)
        add_test(NAME shinkou_physics_example COMMAND shinkou_physics_example)
    endif()
endif()

if(SHINKOU_PHYSICS_STANDALONE_PROJECT OR BUILD_TESTING)
    add_executable(shinkou_physics_real_scene_test "${SHINKOU_ENGINE_ROOT}/tests/physics/PhysicsRealSceneTest.cpp")
    target_link_libraries(shinkou_physics_real_scene_test PRIVATE shinkou_physics)
    shinkou_copy_physx_runtime(shinkou_physics_real_scene_test)
    if(BUILD_TESTING)
        add_test(NAME shinkou_physics_real_scene_test COMMAND shinkou_physics_real_scene_test)
    endif()
endif()

if(SHINKOU_BUILD_PHYSICS_PERFORMANCE_TEST)
    add_executable(shinkou_physics_dense_performance "${SHINKOU_ENGINE_ROOT}/benchmarks/PhysicsDensePerformanceTest.cpp")
    target_link_libraries(shinkou_physics_dense_performance PRIVATE shinkou_physics)
    shinkou_copy_physx_runtime(shinkou_physics_dense_performance)
endif()

if(SHINKOU_PHYSICS_STANDALONE_PROJECT AND BUILD_TESTING)
    add_executable(shinkou_physics_world_tests "${SHINKOU_ENGINE_ROOT}/tests/physics/PhysicsWorldTests.cpp")
    target_link_libraries(shinkou_physics_world_tests PRIVATE shinkou_physics)
    shinkou_copy_physx_runtime(shinkou_physics_world_tests)
    add_test(NAME shinkou_physics_world_tests COMMAND shinkou_physics_world_tests)
endif()

if(SHINKOU_PHYSICS_STANDALONE_PROJECT)
    if(SHINKOU_BUILD_BENCHMARKS)
        add_executable(shinkou_physics_benchmarks
            "${SHINKOU_ENGINE_ROOT}/benchmarks/PhysicsBenchmarks.cpp")
        target_link_libraries(shinkou_physics_benchmarks PRIVATE shinkou_physics)
        shinkou_copy_physx_runtime(shinkou_physics_benchmarks)
    endif()
    install(TARGETS shinkou_physics
        ARCHIVE DESTINATION lib
        RUNTIME DESTINATION bin)
    install(DIRECTORY "${SHINKOU_ENGINE_ROOT}/include/" DESTINATION include)
endif()

set(SHINKOU_PHYSICS_VISUALIZER_SHADER_ROOT
    "${SHINKOU_ENGINE_ROOT}/samples/physics/shaders")
set(SHINKOU_PHYSICS_VISUALIZER_SHADER_OUTPUT_DIR
    "${CMAKE_CURRENT_BINARY_DIR}/shinkou_physics_visualizer_shaders")
set(SHINKOU_PHYSICS_VISUALIZER_SHADER_OUTPUTS)
find_program(SHINKOU_PHYSICS_VISUALIZER_DXC_EXECUTABLE NAMES dxc dxc.exe)
find_program(SHINKOU_PHYSICS_VISUALIZER_GLSLC_EXECUTABLE NAMES glslc glslc.exe)
if(SHINKOU_PHYSICS_VISUALIZER_DXC_EXECUTABLE)
    add_custom_command(
        OUTPUT
            "${SHINKOU_PHYSICS_VISUALIZER_SHADER_OUTPUT_DIR}/physics_visualizer_mesh_vs.dxil"
            "${SHINKOU_PHYSICS_VISUALIZER_SHADER_OUTPUT_DIR}/physics_visualizer_mesh_ps.dxil"
            "${SHINKOU_PHYSICS_VISUALIZER_SHADER_OUTPUT_DIR}/physics_visualizer_present_vs.dxil"
            "${SHINKOU_PHYSICS_VISUALIZER_SHADER_OUTPUT_DIR}/physics_visualizer_present_ps.dxil"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${SHINKOU_PHYSICS_VISUALIZER_SHADER_OUTPUT_DIR}"
        COMMAND "${SHINKOU_PHYSICS_VISUALIZER_DXC_EXECUTABLE}" -E MeshVS -T vs_6_0
            -Fo "${SHINKOU_PHYSICS_VISUALIZER_SHADER_OUTPUT_DIR}/physics_visualizer_mesh_vs.dxil"
            "${SHINKOU_PHYSICS_VISUALIZER_SHADER_ROOT}/physics_visualizer.hlsl"
        COMMAND "${SHINKOU_PHYSICS_VISUALIZER_DXC_EXECUTABLE}" -E MeshPS -T ps_6_0
            -Fo "${SHINKOU_PHYSICS_VISUALIZER_SHADER_OUTPUT_DIR}/physics_visualizer_mesh_ps.dxil"
            "${SHINKOU_PHYSICS_VISUALIZER_SHADER_ROOT}/physics_visualizer.hlsl"
        COMMAND "${SHINKOU_PHYSICS_VISUALIZER_DXC_EXECUTABLE}" -E PresentVS -T vs_6_0
            -Fo "${SHINKOU_PHYSICS_VISUALIZER_SHADER_OUTPUT_DIR}/physics_visualizer_present_vs.dxil"
            "${SHINKOU_PHYSICS_VISUALIZER_SHADER_ROOT}/physics_visualizer.hlsl"
        COMMAND "${SHINKOU_PHYSICS_VISUALIZER_DXC_EXECUTABLE}" -E PresentPS -T ps_6_0
            -Fo "${SHINKOU_PHYSICS_VISUALIZER_SHADER_OUTPUT_DIR}/physics_visualizer_present_ps.dxil"
            "${SHINKOU_PHYSICS_VISUALIZER_SHADER_ROOT}/physics_visualizer.hlsl"
        DEPENDS "${SHINKOU_PHYSICS_VISUALIZER_SHADER_ROOT}/physics_visualizer.hlsl"
        VERBATIM)
    list(APPEND SHINKOU_PHYSICS_VISUALIZER_SHADER_OUTPUTS
        "${SHINKOU_PHYSICS_VISUALIZER_SHADER_OUTPUT_DIR}/physics_visualizer_mesh_vs.dxil"
        "${SHINKOU_PHYSICS_VISUALIZER_SHADER_OUTPUT_DIR}/physics_visualizer_mesh_ps.dxil"
        "${SHINKOU_PHYSICS_VISUALIZER_SHADER_OUTPUT_DIR}/physics_visualizer_present_vs.dxil"
        "${SHINKOU_PHYSICS_VISUALIZER_SHADER_OUTPUT_DIR}/physics_visualizer_present_ps.dxil")
endif()
if(SHINKOU_PHYSICS_VISUALIZER_GLSLC_EXECUTABLE)
    add_custom_command(
        OUTPUT
            "${SHINKOU_PHYSICS_VISUALIZER_SHADER_OUTPUT_DIR}/physics_visualizer_mesh_vs.spv"
            "${SHINKOU_PHYSICS_VISUALIZER_SHADER_OUTPUT_DIR}/physics_visualizer_mesh_ps.spv"
            "${SHINKOU_PHYSICS_VISUALIZER_SHADER_OUTPUT_DIR}/physics_visualizer_present_vs.spv"
            "${SHINKOU_PHYSICS_VISUALIZER_SHADER_OUTPUT_DIR}/physics_visualizer_present_ps.spv"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${SHINKOU_PHYSICS_VISUALIZER_SHADER_OUTPUT_DIR}"
        COMMAND "${SHINKOU_PHYSICS_VISUALIZER_GLSLC_EXECUTABLE}" -fshader-stage=vert
            -o "${SHINKOU_PHYSICS_VISUALIZER_SHADER_OUTPUT_DIR}/physics_visualizer_mesh_vs.spv"
            "${SHINKOU_PHYSICS_VISUALIZER_SHADER_ROOT}/physics_visualizer_mesh.vert"
        COMMAND "${SHINKOU_PHYSICS_VISUALIZER_GLSLC_EXECUTABLE}" -fshader-stage=frag
            -o "${SHINKOU_PHYSICS_VISUALIZER_SHADER_OUTPUT_DIR}/physics_visualizer_mesh_ps.spv"
            "${SHINKOU_PHYSICS_VISUALIZER_SHADER_ROOT}/physics_visualizer_mesh.frag"
        COMMAND "${SHINKOU_PHYSICS_VISUALIZER_GLSLC_EXECUTABLE}" -fshader-stage=vert
            -o "${SHINKOU_PHYSICS_VISUALIZER_SHADER_OUTPUT_DIR}/physics_visualizer_present_vs.spv"
            "${SHINKOU_PHYSICS_VISUALIZER_SHADER_ROOT}/physics_visualizer_present.vert"
        COMMAND "${SHINKOU_PHYSICS_VISUALIZER_GLSLC_EXECUTABLE}" -fshader-stage=frag
            -o "${SHINKOU_PHYSICS_VISUALIZER_SHADER_OUTPUT_DIR}/physics_visualizer_present_ps.spv"
            "${SHINKOU_PHYSICS_VISUALIZER_SHADER_ROOT}/physics_visualizer_present.frag"
        DEPENDS
            "${SHINKOU_PHYSICS_VISUALIZER_SHADER_ROOT}/physics_visualizer_mesh.vert"
            "${SHINKOU_PHYSICS_VISUALIZER_SHADER_ROOT}/physics_visualizer_mesh.frag"
            "${SHINKOU_PHYSICS_VISUALIZER_SHADER_ROOT}/physics_visualizer_present.vert"
            "${SHINKOU_PHYSICS_VISUALIZER_SHADER_ROOT}/physics_visualizer_present.frag"
        VERBATIM)
    list(APPEND SHINKOU_PHYSICS_VISUALIZER_SHADER_OUTPUTS
        "${SHINKOU_PHYSICS_VISUALIZER_SHADER_OUTPUT_DIR}/physics_visualizer_mesh_vs.spv"
        "${SHINKOU_PHYSICS_VISUALIZER_SHADER_OUTPUT_DIR}/physics_visualizer_mesh_ps.spv"
        "${SHINKOU_PHYSICS_VISUALIZER_SHADER_OUTPUT_DIR}/physics_visualizer_present_vs.spv"
        "${SHINKOU_PHYSICS_VISUALIZER_SHADER_OUTPUT_DIR}/physics_visualizer_present_ps.spv")
endif()
add_executable(shinkou_physics_visualizer
    "${SHINKOU_ENGINE_ROOT}/samples/physics/PhysicsVisualizer.cpp")
set_target_properties(shinkou_physics_visualizer PROPERTIES OUTPUT_NAME shinkou_physics_visualizer)
target_link_libraries(shinkou_physics_visualizer PRIVATE shinkou_engine)
target_compile_definitions(shinkou_physics_visualizer PRIVATE
    SHINKOU_PHYSICS_SHADER_DIR="${SHINKOU_PHYSICS_VISUALIZER_SHADER_OUTPUT_DIR}")
if(SHINKOU_WITH_IMGUI)
    # The standalone visualizer owns its ImGui context and input bridge;
    # keep this opt-in so the physics library remains UI-independent.
    target_include_directories(shinkou_physics_visualizer PRIVATE "${IMGUI_INCLUDE_DIR}")
    target_compile_definitions(shinkou_physics_visualizer PRIVATE SHINKOU_PHYSICS_VISUALIZER_WITH_IMGUI=1)
    if(TARGET shinkou_imgui)
        target_link_libraries(shinkou_physics_visualizer PRIVATE shinkou_imgui)
    elseif(IMGUI_LIBRARY)
        target_link_libraries(shinkou_physics_visualizer PRIVATE "${IMGUI_LIBRARY}")
    endif()
endif()
if(SHINKOU_PHYSICS_VISUALIZER_SHADER_OUTPUTS)
    add_custom_target(shinkou_physics_visualizer_shaders
        DEPENDS ${SHINKOU_PHYSICS_VISUALIZER_SHADER_OUTPUTS})
    add_dependencies(shinkou_physics_visualizer shinkou_physics_visualizer_shaders)
endif()
if(WIN32)
    target_link_libraries(shinkou_physics_visualizer PRIVATE ws2_32)
endif()
if(MINGW)
    target_link_options(shinkou_physics_visualizer PRIVATE
        -static-libgcc -static-libstdc++ -Wl,-Bstatic -lwinpthread -Wl,-Bdynamic)
    get_filename_component(SHINKOU_MINGW_BIN "${CMAKE_CXX_COMPILER}" DIRECTORY)
    foreach(SHINKOU_RUNTIME_DLL libwinpthread-1.dll)
        if(EXISTS "${SHINKOU_MINGW_BIN}/${SHINKOU_RUNTIME_DLL}")
            add_custom_command(TARGET shinkou_physics_visualizer POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${SHINKOU_MINGW_BIN}/${SHINKOU_RUNTIME_DLL}"
                    "$<TARGET_FILE_DIR:shinkou_physics_visualizer>/${SHINKOU_RUNTIME_DLL}"
                VERBATIM)
        endif()
    endforeach()
endif()
shinkou_copy_physx_runtime(shinkou_physics_visualizer)

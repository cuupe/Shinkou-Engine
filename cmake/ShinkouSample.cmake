find_program(SHINKOU_DXC_EXECUTABLE NAMES dxc dxc.exe)
find_program(SHINKOU_GLSLC_EXECUTABLE NAMES glslc glslc.exe)
if(NOT SHINKOU_GLSLC_EXECUTABLE AND SHINKOU_BUILTIN_GLSLC)
    set(SHINKOU_GLSLC_EXECUTABLE "${SHINKOU_BUILTIN_GLSLC}")
endif()
set(SHINKOU_SAMPLE_SHADER_OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/shinkou_sample_shaders")
set(SHINKOU_SAMPLE_SHADER_OUTPUTS)
if(SHINKOU_DXC_EXECUTABLE)
    add_custom_command(
        OUTPUT "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/sample_vs.dxil" "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/sample_mesh_vs.dxil" "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/sample_ps.dxil" "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/gpu_culling.dxil" "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/ocean_vs.dxil" "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/ocean_ps.dxil" "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/buoy_vs.dxil" "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/buoy_ps.dxil"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}"
        COMMAND "${SHINKOU_DXC_EXECUTABLE}" -E VSMain -T vs_6_0 -Fo "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/sample_vs.dxil" "${SHINKOU_SAMPLE_ROOT}/shaders/sample.hlsl"
        COMMAND "${SHINKOU_DXC_EXECUTABLE}" -E VSMain -T vs_6_0 -Fo "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/sample_mesh_vs.dxil" "${SHINKOU_SAMPLE_ROOT}/shaders/sample_mesh.hlsl"
        COMMAND "${SHINKOU_DXC_EXECUTABLE}" -E PSMain -T ps_6_0 -Fo "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/sample_ps.dxil" "${SHINKOU_SAMPLE_ROOT}/shaders/sample.hlsl"
        COMMAND "${SHINKOU_DXC_EXECUTABLE}" -E CSMain -T cs_6_0 -Fo "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/gpu_culling.dxil" "${SHINKOU_SAMPLE_ROOT}/shaders/gpu_culling.hlsl"
        COMMAND "${SHINKOU_DXC_EXECUTABLE}" -E VSMain -T vs_6_0 -Fo "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/ocean_vs.dxil" "${SHINKOU_SAMPLE_ROOT}/shaders/ocean.hlsl"
        COMMAND "${SHINKOU_DXC_EXECUTABLE}" -E PSMain -T ps_6_0 -Fo "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/ocean_ps.dxil" "${SHINKOU_SAMPLE_ROOT}/shaders/ocean.hlsl"
        COMMAND "${SHINKOU_DXC_EXECUTABLE}" -E VSMain -T vs_6_0 -Fo "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/buoy_vs.dxil" "${SHINKOU_SAMPLE_ROOT}/shaders/buoy.hlsl"
        COMMAND "${SHINKOU_DXC_EXECUTABLE}" -E PSMain -T ps_6_0 -Fo "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/buoy_ps.dxil" "${SHINKOU_SAMPLE_ROOT}/shaders/buoy.hlsl"
        DEPENDS "${SHINKOU_SAMPLE_ROOT}/shaders/sample.hlsl" "${SHINKOU_SAMPLE_ROOT}/shaders/sample_mesh.hlsl" "${SHINKOU_SAMPLE_ROOT}/shaders/gpu_culling.hlsl" "${SHINKOU_SAMPLE_ROOT}/shaders/ocean.hlsl" "${SHINKOU_SAMPLE_ROOT}/shaders/buoy.hlsl"
        VERBATIM
    )
    list(APPEND SHINKOU_SAMPLE_SHADER_OUTPUTS
        "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/sample_vs.dxil"
        "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/sample_mesh_vs.dxil"
        "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/sample_ps.dxil"
        "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/ocean_vs.dxil"
        "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/ocean_ps.dxil"
        "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/buoy_vs.dxil"
        "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/buoy_ps.dxil")
        list(APPEND SHINKOU_SAMPLE_SHADER_OUTPUTS "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/gpu_culling.dxil")
endif()
if(SHINKOU_GLSLC_EXECUTABLE)
    add_custom_command(
        OUTPUT "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/sample_vs.spv" "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/sample_mesh_vs.spv" "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/sample_ps.spv" "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/gpu_culling.spv" "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/ocean_vs.spv" "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/ocean_ps.spv" "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/buoy_vs.spv" "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/buoy_ps.spv"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}"
        COMMAND "${SHINKOU_GLSLC_EXECUTABLE}" -fshader-stage=vert -o "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/sample_vs.spv" "${SHINKOU_SAMPLE_ROOT}/shaders/sample.vert"
        COMMAND "${SHINKOU_GLSLC_EXECUTABLE}" -fshader-stage=vert -o "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/sample_mesh_vs.spv" "${SHINKOU_SAMPLE_ROOT}/shaders/sample_mesh.vert"
        COMMAND "${SHINKOU_GLSLC_EXECUTABLE}" -fshader-stage=frag -o "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/sample_ps.spv" "${SHINKOU_SAMPLE_ROOT}/shaders/sample.frag"
        COMMAND "${SHINKOU_GLSLC_EXECUTABLE}" -fshader-stage=comp -o "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/gpu_culling.spv" "${SHINKOU_SAMPLE_ROOT}/shaders/gpu_culling.comp"
        COMMAND "${SHINKOU_GLSLC_EXECUTABLE}" -fshader-stage=vert -o "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/ocean_vs.spv" "${SHINKOU_SAMPLE_ROOT}/shaders/ocean.vert"
        COMMAND "${SHINKOU_GLSLC_EXECUTABLE}" -fshader-stage=frag -o "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/ocean_ps.spv" "${SHINKOU_SAMPLE_ROOT}/shaders/ocean.frag"
        COMMAND "${SHINKOU_GLSLC_EXECUTABLE}" -fshader-stage=vert -o "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/buoy_vs.spv" "${SHINKOU_SAMPLE_ROOT}/shaders/buoy.vert"
        COMMAND "${SHINKOU_GLSLC_EXECUTABLE}" -fshader-stage=frag -o "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/buoy_ps.spv" "${SHINKOU_SAMPLE_ROOT}/shaders/buoy.frag"
        DEPENDS "${SHINKOU_SAMPLE_ROOT}/shaders/sample.vert" "${SHINKOU_SAMPLE_ROOT}/shaders/sample_mesh.vert" "${SHINKOU_SAMPLE_ROOT}/shaders/sample.frag" "${SHINKOU_SAMPLE_ROOT}/shaders/gpu_culling.comp" "${SHINKOU_SAMPLE_ROOT}/shaders/ocean.vert" "${SHINKOU_SAMPLE_ROOT}/shaders/ocean.frag" "${SHINKOU_SAMPLE_ROOT}/shaders/buoy.vert" "${SHINKOU_SAMPLE_ROOT}/shaders/buoy.frag"
        VERBATIM
    )
    list(APPEND SHINKOU_SAMPLE_SHADER_OUTPUTS
        "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/sample_vs.spv"
        "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/sample_mesh_vs.spv"
        "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/sample_ps.spv"
        "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/ocean_vs.spv"
        "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/ocean_ps.spv"
        "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/buoy_vs.spv"
        "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/buoy_ps.spv")
        list(APPEND SHINKOU_SAMPLE_SHADER_OUTPUTS "${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}/gpu_culling.spv")
endif()
if(SHINKOU_SAMPLE_SHADER_OUTPUTS)
    add_custom_target(shinkou_sample_shaders DEPENDS ${SHINKOU_SAMPLE_SHADER_OUTPUTS})
endif()
add_executable(shinkou_engine_sample "${SHINKOU_SAMPLE_ROOT}/EngineSample.cpp")
set_target_properties(shinkou_engine_sample PROPERTIES OUTPUT_NAME shinkou_engine_sample)
target_link_libraries(shinkou_engine_sample PRIVATE shinkou_engine)
if(WIN32)
    target_link_libraries(shinkou_engine_sample PRIVATE ws2_32)
endif()
target_compile_definitions(shinkou_engine_sample PRIVATE
    SHINKOU_SAMPLE_SHADER_DIR="${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}"
    SHINKOU_SAMPLE_PROJECT_ROOT="${CMAKE_CURRENT_SOURCE_DIR}")
add_executable(shinkou_ocean_demo "${SHINKOU_SAMPLE_ROOT}/OceanSample.cpp")
set_target_properties(shinkou_ocean_demo PROPERTIES OUTPUT_NAME shinkou_ocean_demo)
target_link_libraries(shinkou_ocean_demo PRIVATE shinkou_engine)
if(WIN32)
    target_link_libraries(shinkou_ocean_demo PRIVATE ws2_32)
endif()
target_compile_definitions(shinkou_ocean_demo PRIVATE
    SHINKOU_SAMPLE_SHADER_DIR="${SHINKOU_SAMPLE_SHADER_OUTPUT_DIR}"
    SHINKOU_SAMPLE_SOURCE_DIR="${SHINKOU_SAMPLE_ROOT}")
if(SHINKOU_WITH_IMGUI)
    target_include_directories(shinkou_ocean_demo PRIVATE "${IMGUI_INCLUDE_DIR}")
    target_compile_definitions(shinkou_ocean_demo PRIVATE SHINKOU_OCEAN_WITH_IMGUI=1)
    if(TARGET shinkou_imgui)
        target_link_libraries(shinkou_ocean_demo PRIVATE shinkou_imgui)
    elseif(IMGUI_LIBRARY)
        target_link_libraries(shinkou_ocean_demo PRIVATE "${IMGUI_LIBRARY}")
    endif()
endif()
if(MINGW)
    target_link_options(shinkou_engine_sample PRIVATE
        -static-libgcc -static-libstdc++ -Wl,-Bstatic -lwinpthread -Wl,-Bdynamic)
    target_link_options(shinkou_ocean_demo PRIVATE
        -static-libgcc -static-libstdc++ -Wl,-Bstatic -lwinpthread -Wl,-Bdynamic)
    get_filename_component(SHINKOU_MINGW_BIN "${CMAKE_CXX_COMPILER}" DIRECTORY)
    foreach(SHINKOU_RUNTIME_DLL libwinpthread-1.dll)
        if(EXISTS "${SHINKOU_MINGW_BIN}/${SHINKOU_RUNTIME_DLL}")
            add_custom_command(TARGET shinkou_engine_sample POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${SHINKOU_MINGW_BIN}/${SHINKOU_RUNTIME_DLL}"
                    "$<TARGET_FILE_DIR:shinkou_engine_sample>/${SHINKOU_RUNTIME_DLL}"
                VERBATIM)
            add_custom_command(TARGET shinkou_ocean_demo POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${SHINKOU_MINGW_BIN}/${SHINKOU_RUNTIME_DLL}"
                    "$<TARGET_FILE_DIR:shinkou_ocean_demo>/${SHINKOU_RUNTIME_DLL}"
                VERBATIM)
        endif()
    endforeach()
endif()
if(TARGET shinkou_sample_shaders)
    add_dependencies(shinkou_engine_sample shinkou_sample_shaders)
    add_dependencies(shinkou_ocean_demo shinkou_sample_shaders)
endif()

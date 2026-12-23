find_program(SHINKOU_SHADER_SCENE_DXC_EXECUTABLE NAMES dxc dxc.exe)
find_program(SHINKOU_SHADER_SCENE_GLSLC_EXECUTABLE NAMES glslc glslc.exe)
set(SHINKOU_SHADER_SCENE_OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/shinkou_shader_scene_shaders")
set(SHINKOU_SHADER_SCENE_OUTPUTS)
if(SHINKOU_SHADER_SCENE_DXC_EXECUTABLE)
    add_custom_command(
        OUTPUT
            "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/shader_scene_vs.dxil"
            "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/shader_scene_ps.dxil"
            "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/reference_post_b.dxil"
            "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/reference_blur_h.dxil"
            "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/reference_blur_v.dxil"
            "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/reference_image_pass.dxil"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}"
        COMMAND "${SHINKOU_SHADER_SCENE_DXC_EXECUTABLE}" -E VSMain -T vs_6_0 -Fo "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/shader_scene_vs.dxil" "${SHINKOU_SAMPLE_ROOT}/shaders/shader_scene.hlsl"
        COMMAND "${SHINKOU_SHADER_SCENE_DXC_EXECUTABLE}" -E PSMain -T ps_6_0 -Fo "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/shader_scene_ps.dxil" "${SHINKOU_SAMPLE_ROOT}/shaders/shader_scene.hlsl"
        COMMAND "${SHINKOU_SHADER_SCENE_DXC_EXECUTABLE}" -E PSMain -T ps_6_0 -Fo "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/reference_post_b.dxil" "${SHINKOU_SAMPLE_ROOT}/shaders/reference_post_b.hlsl"
        COMMAND "${SHINKOU_SHADER_SCENE_DXC_EXECUTABLE}" -E PSMain -T ps_6_0 -Fo "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/reference_blur_h.dxil" "${SHINKOU_SAMPLE_ROOT}/shaders/reference_blur_h.hlsl"
        COMMAND "${SHINKOU_SHADER_SCENE_DXC_EXECUTABLE}" -E PSMain -T ps_6_0 -Fo "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/reference_blur_v.dxil" "${SHINKOU_SAMPLE_ROOT}/shaders/reference_blur_v.hlsl"
        COMMAND "${SHINKOU_SHADER_SCENE_DXC_EXECUTABLE}" -E PSMain -T ps_6_0 -Fo "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/reference_image_pass.dxil" "${SHINKOU_SAMPLE_ROOT}/shaders/reference_image_pass.hlsl"
        DEPENDS
            "${SHINKOU_SAMPLE_ROOT}/shaders/shader_scene.hlsl"
            "${SHINKOU_SAMPLE_ROOT}/shaders/reference_post_b.hlsl"
            "${SHINKOU_SAMPLE_ROOT}/shaders/reference_blur_h.hlsl"
            "${SHINKOU_SAMPLE_ROOT}/shaders/reference_blur_v.hlsl"
            "${SHINKOU_SAMPLE_ROOT}/shaders/reference_image_pass.hlsl"
        VERBATIM
    )
    list(APPEND SHINKOU_SHADER_SCENE_OUTPUTS
        "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/shader_scene_vs.dxil"
        "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/shader_scene_ps.dxil"
        "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/reference_post_b.dxil"
        "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/reference_blur_h.dxil"
        "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/reference_blur_v.dxil"
        "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/reference_image_pass.dxil")
endif()
if(SHINKOU_SHADER_SCENE_GLSLC_EXECUTABLE)
    add_custom_command(
        OUTPUT
            "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/shader_scene_vs.spv"
            "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/shader_scene_ps.spv"
            "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/reference_post_b.spv"
            "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/reference_blur_h.spv"
            "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/reference_blur_v.spv"
            "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/reference_image_pass.spv"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}"
        COMMAND "${SHINKOU_SHADER_SCENE_GLSLC_EXECUTABLE}" -fshader-stage=vert -o "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/shader_scene_vs.spv" "${SHINKOU_SAMPLE_ROOT}/shaders/shader_scene.vert"
        COMMAND "${SHINKOU_SHADER_SCENE_GLSLC_EXECUTABLE}" -fshader-stage=frag -o "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/shader_scene_ps.spv" "${SHINKOU_SAMPLE_ROOT}/shaders/reference_blackhole.frag"
        COMMAND "${SHINKOU_SHADER_SCENE_GLSLC_EXECUTABLE}" -fshader-stage=frag -o "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/reference_post_b.spv" "${SHINKOU_SAMPLE_ROOT}/shaders/reference_post_b.frag"
        COMMAND "${SHINKOU_SHADER_SCENE_GLSLC_EXECUTABLE}" -fshader-stage=frag -o "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/reference_blur_h.spv" "${SHINKOU_SAMPLE_ROOT}/shaders/reference_blur_h.frag"
        COMMAND "${SHINKOU_SHADER_SCENE_GLSLC_EXECUTABLE}" -fshader-stage=frag -o "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/reference_blur_v.spv" "${SHINKOU_SAMPLE_ROOT}/shaders/reference_blur_v.frag"
        COMMAND "${SHINKOU_SHADER_SCENE_GLSLC_EXECUTABLE}" -fshader-stage=frag -o "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/reference_image_pass.spv" "${SHINKOU_SAMPLE_ROOT}/shaders/reference_image_pass.frag"
        DEPENDS
            "${SHINKOU_SAMPLE_ROOT}/shaders/shader_scene.vert"
            "${SHINKOU_SAMPLE_ROOT}/shaders/reference_blackhole.frag"
            "${SHINKOU_SAMPLE_ROOT}/shaders/reference_post_b.frag"
            "${SHINKOU_SAMPLE_ROOT}/shaders/reference_blur_h.frag"
            "${SHINKOU_SAMPLE_ROOT}/shaders/reference_blur_v.frag"
            "${SHINKOU_SAMPLE_ROOT}/shaders/reference_image_pass.frag"
        VERBATIM
    )
    list(APPEND SHINKOU_SHADER_SCENE_OUTPUTS
        "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/shader_scene_vs.spv"
        "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/shader_scene_ps.spv"
        "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/reference_post_b.spv"
        "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/reference_blur_h.spv"
        "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/reference_blur_v.spv"
        "${SHINKOU_SHADER_SCENE_OUTPUT_DIR}/reference_image_pass.spv")
endif()
if(SHINKOU_SHADER_SCENE_OUTPUTS)
    add_custom_target(shinkou_shader_scene_shaders
        DEPENDS ${SHINKOU_SHADER_SCENE_OUTPUTS}
        SOURCES
            "${SHINKOU_SAMPLE_ROOT}/shaders/reference_blackhole.frag"
            "${SHINKOU_SAMPLE_ROOT}/shaders/reference_buffer_b.frag"
            "${SHINKOU_SAMPLE_ROOT}/shaders/reference_buffer_c.frag"
            "${SHINKOU_SAMPLE_ROOT}/shaders/reference_buffer_d.frag"
            "${SHINKOU_SAMPLE_ROOT}/shaders/reference_image.frag"
            "${SHINKOU_SAMPLE_ROOT}/shaders/reference_post_b.frag"
            "${SHINKOU_SAMPLE_ROOT}/shaders/reference_blur_h.frag"
            "${SHINKOU_SAMPLE_ROOT}/shaders/reference_blur_v.frag"
            "${SHINKOU_SAMPLE_ROOT}/shaders/reference_image_pass.frag"
            "${SHINKOU_SAMPLE_ROOT}/shaders/reference_post_b.hlsl"
            "${SHINKOU_SAMPLE_ROOT}/shaders/reference_blur_h.hlsl"
            "${SHINKOU_SAMPLE_ROOT}/shaders/reference_blur_v.hlsl"
            "${SHINKOU_SAMPLE_ROOT}/shaders/reference_image_pass.hlsl")
endif()
add_executable(shinkou_shader_scene_test "${SHINKOU_TEST_ROOT}/render/ShaderSceneTest.cpp")
set_target_properties(shinkou_shader_scene_test PROPERTIES OUTPUT_NAME shinkou_shader_scene_test)
target_link_libraries(shinkou_shader_scene_test PRIVATE shinkou_engine)
target_compile_definitions(shinkou_shader_scene_test PRIVATE
    SHINKOU_SHADER_SCENE_ASSET_DIR="${SHINKOU_SHADER_SCENE_OUTPUT_DIR}"
    SHINKOU_SHADER_SCENE_SOURCE_DIR="${SHINKOU_SAMPLE_ROOT}/shaders")
if(TARGET shinkou_shader_scene_shaders)
    add_dependencies(shinkou_shader_scene_test shinkou_shader_scene_shaders)
endif()

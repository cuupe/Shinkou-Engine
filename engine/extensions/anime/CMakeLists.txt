add_library(shinkou_anime_pipeline STATIC AnimePipeline.cpp)
target_link_libraries(shinkou_anime_pipeline PUBLIC shinkou_engine)
target_include_directories(shinkou_anime_pipeline PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")

set(source "${CMAKE_CURRENT_SOURCE_DIR}/AnimeForward.hlsl")
shinkou_embed_forward_shader("${source}" ANIME_SOURCE)
configure_file(AnimeSource.h.in AnimeSource.h @ONLY)

if(SHINKOU_WITH_VULKAN AND SHINKOU_BUILTIN_GLSLC)
    target_compile_definitions(shinkou_anime_pipeline PRIVATE SHINKOU_ANIME_SPIRV=1)
    foreach(variant IN ITEMS Fragment Coverage LinearFragment LinearCoverage)
        set(flags "")
        if(variant MATCHES "Coverage$")
            list(APPEND flags -DSHINKOU_PBR_COVERAGE=1)
        endif()
        if(variant MATCHES "^Linear")
            list(APPEND flags -DSHINKOU_ANIME_LINEAR=1)
        endif()
        set(output "${CMAKE_CURRENT_BINARY_DIR}/Anime${variant}.inc")
        add_custom_command(OUTPUT "${output}"
            COMMAND "${SHINKOU_BUILTIN_GLSLC}" -x hlsl -fshader-stage=frag -fentry-point=main
                -I "${SHINKOU_SHADER_ROOT}" -DSHINKOU_SPIRV=1 ${flags} -mfmt=c
                -o "${output}" "${source}"
            DEPENDS "${source}" "${SHINKOU_SHADER_ROOT}/ForwardCommon.hlsli"
                "${SHINKOU_SHADER_ROOT}/Pbr.hlsli" "${SHINKOU_SHADER_ROOT}/VolumetricFog.hlsli"
                "${CMAKE_CURRENT_LIST_FILE}" VERBATIM)
        target_sources(shinkou_anime_pipeline PRIVATE "${output}")
    endforeach()
endif()

if(SHINKOU_BUILD_TESTS AND BUILD_TESTING)
    add_executable(shinkou_anime_pipeline_tests AnimePipelineTests.cpp)
    target_link_libraries(shinkou_anime_pipeline_tests PRIVATE shinkou_anime_pipeline)
    set(apis "")
    if(WIN32)
        list(APPEND apis dx11 dx12)
    endif()
    if(SHINKOU_WITH_VULKAN AND SHINKOU_BUILTIN_GLSLC)
        list(APPEND apis vulkan)
    endif()
    foreach(api IN LISTS apis)
        add_test(NAME shinkou_anime_${api} COMMAND shinkou_anime_pipeline_tests ${api})
        set_tests_properties(shinkou_anime_${api} PROPERTIES SKIP_RETURN_CODE 77)
    endforeach()
endif()

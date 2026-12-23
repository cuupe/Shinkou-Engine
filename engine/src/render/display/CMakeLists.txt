cmake_minimum_required(VERSION 3.20)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(ShinkouRender VERSION 0.1.0 LANGUAGES CXX)
    include(CTest)
    set(SHINKOU_BUILD_TESTS ON)
    set(SHINKOU_BUILD_SAMPLE ON)
endif()

option(SHINKOU_RENDER_BUILD_TESTS "Build ShinkouRender display tests" ON)
option(SHINKOU_RENDER_BUILD_EXAMPLE "Build the standalone display preview" ON)
option(SHINKOU_RENDER_BUILD_NATIVE_API "Build the C ABI shared library for managed tools" ON)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(shinkou_render STATIC
    DisplayList.cpp
    Renderer.cpp
    SoftwareDisplay.cpp
)
add_library(ShinkouEngine::Display ALIAS shinkou_render)
target_include_directories(shinkou_render PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../../../include>
    $<INSTALL_INTERFACE:include>
)
target_compile_features(shinkou_render PUBLIC cxx_std_17)
target_compile_definitions(shinkou_render PUBLIC SHINKOU_RENDER_VERSION="0.1.0")
if(MSVC)
    target_compile_options(shinkou_render PRIVATE /W4 /permissive-)
else()
    target_compile_options(shinkou_render PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(SHINKOU_BUILD_SAMPLE AND SHINKOU_RENDER_BUILD_EXAMPLE)
    add_executable(shinkou_render_preview ../../../samples/display/DisplayPreview.cpp)
    target_link_libraries(shinkou_render_preview PRIVATE shinkou_render)
endif()

function(shinkou_display_test name file library)
    if(NOT (SHINKOU_BUILD_TESTS AND BUILD_TESTING AND SHINKOU_RENDER_BUILD_TESTS))
        return()
    endif()
    add_executable(${name} ../../../tests/render/display/${file})
    target_link_libraries(${name} PRIVATE ${library})
    # Initialization runs inside assert(). Root builds enable assertions
    # centrally, but standalone builds have no parent to set these flags.
    if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
        if(MSVC)
            target_compile_options(${name} PRIVATE /UNDEBUG)
        else()
            target_compile_options(${name} PRIVATE -UNDEBUG)
        endif()
    endif()
    add_test(NAME ${name} COMMAND ${name})
endfunction()

shinkou_display_test(shinkou_render_display_tests DisplayTests.cpp shinkou_render)

if(SHINKOU_RENDER_BUILD_NATIVE_API)
    set_property(TARGET shinkou_render PROPERTY POSITION_INDEPENDENT_CODE ON)
    add_library(shinkou_render_native SHARED CAPI.cpp)
    target_link_libraries(shinkou_render_native PRIVATE shinkou_render)
    target_include_directories(shinkou_render_native PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../../../include>
    )
    target_compile_features(shinkou_render_native PUBLIC cxx_std_17)
    target_compile_definitions(shinkou_render_native PRIVATE SHINKOU_RENDER_BUILD_SHARED=1)
    set_target_properties(shinkou_render_native PROPERTIES PREFIX "" OUTPUT_NAME "shinkou_render_native")
    if(MSVC)
        target_compile_options(shinkou_render_native PRIVATE /W4 /permissive-)
    else()
        target_compile_options(shinkou_render_native PRIVATE -Wall -Wextra -Wpedantic)
        if(MINGW)
            target_link_options(shinkou_render_native PRIVATE -static-libgcc -static-libstdc++)
        endif()
    endif()
    shinkou_display_test(shinkou_render_capi_tests CapiTests.cpp shinkou_render_native)
endif()

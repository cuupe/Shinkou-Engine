include(ShinkouFetchDependency)

# Source revisions and archive checksums are centralized in dependencies.json.
shinkou_fetch_dependency(ufbx ufbx_SOURCE_DIR)
shinkou_fetch_dependency(pugixml pugixml_SOURCE_DIR)
shinkou_fetch_dependency(miniz miniz_SOURCE_DIR)
set(SHINKOU_MINIZ_INCLUDE_DIR "${CMAKE_CURRENT_BINARY_DIR}/shinkou_dependency_include")
file(MAKE_DIRECTORY "${SHINKOU_MINIZ_INCLUDE_DIR}")
# Keep the timestamp stable when reconfiguring an unchanged build.
file(CONFIGURE OUTPUT "${SHINKOU_MINIZ_INCLUDE_DIR}/miniz_export.h"
    CONTENT "#pragma once\n#define MINIZ_EXPORT\n")
add_library(shinkou_asset_readers STATIC
    "${ufbx_SOURCE_DIR}/ufbx.c"
    "${pugixml_SOURCE_DIR}/src/pugixml.cpp"
    "${miniz_SOURCE_DIR}/miniz.c"
    "${miniz_SOURCE_DIR}/miniz_zip.c"
    "${miniz_SOURCE_DIR}/miniz_tinfl.c"
    "${miniz_SOURCE_DIR}/miniz_tdef.c")
target_include_directories(shinkou_asset_readers SYSTEM PUBLIC
    "${ufbx_SOURCE_DIR}" "${pugixml_SOURCE_DIR}/src"
    "${miniz_SOURCE_DIR}" "${SHINKOU_MINIZ_INCLUDE_DIR}")
target_compile_features(shinkou_asset_readers PRIVATE c_std_99 cxx_std_17)
foreach(reader IN ITEMS ufbx pugixml miniz)
    shinkou_install_dependency_licenses(${reader} "${${reader}_SOURCE_DIR}")
endforeach()

set(SHINKOU_WITH_SDL3 OFF)
set(SHINKOU_WITH_VULKAN OFF)
set(SHINKOU_WITH_IMGUI OFF)
set(SHINKOU_WITH_MINIAUDIO OFF)
set(SHINKOU_WITH_LUA OFF)
set(SHINKOU_WITH_PYTHON OFF)
set(SHINKOU_WITH_CSHARP OFF)
set(SHINKOU_WITH_SPDLOG OFF)

shinkou_fetch_dependency(spdlog spdlog_SOURCE_DIR)
find_package(Threads REQUIRED)
add_library(shinkou_spdlog_header_only INTERFACE)
target_include_directories(shinkou_spdlog_header_only SYSTEM INTERFACE "${spdlog_SOURCE_DIR}/include")
target_link_libraries(shinkou_spdlog_header_only INTERFACE Threads::Threads)
set(SHINKOU_SPDLOG_TARGET shinkou_spdlog_header_only)
set(SHINKOU_WITH_SPDLOG ON)
shinkou_install_dependency_licenses(spdlog "${spdlog_SOURCE_DIR}")

find_package(Vulkan QUIET)
if(TARGET Vulkan::Vulkan)
    set(SHINKOU_WITH_VULKAN ON)
endif()

include(ShinkouPhysX)

if(SHINKOU_ENABLE_IMGUI)
    shinkou_fetch_dependency(imgui imgui_SOURCE_DIR)
    set(IMGUI_INCLUDE_DIR "${imgui_SOURCE_DIR}")
    add_library(shinkou_imgui STATIC
        "${imgui_SOURCE_DIR}/imgui_demo.cpp"
        "${imgui_SOURCE_DIR}/imgui.cpp"
        "${imgui_SOURCE_DIR}/imgui_draw.cpp"
        "${imgui_SOURCE_DIR}/imgui_tables.cpp"
        "${imgui_SOURCE_DIR}/imgui_widgets.cpp")
    target_include_directories(shinkou_imgui SYSTEM PUBLIC "${imgui_SOURCE_DIR}")
    target_include_directories(shinkou_imgui PRIVATE "${imgui_SOURCE_DIR}/backends")
    if(WIN32)
        target_sources(shinkou_imgui PRIVATE
            "${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp"
            "${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp"
            "${imgui_SOURCE_DIR}/backends/imgui_impl_dx12.cpp")
        target_compile_definitions(shinkou_imgui PRIVATE VK_USE_PLATFORM_WIN32_KHR=1)
        target_link_libraries(shinkou_imgui PUBLIC d3d11 dxgi dwmapi)
    endif()
    if(TARGET Vulkan::Vulkan)
        target_sources(shinkou_imgui PRIVATE "${imgui_SOURCE_DIR}/backends/imgui_impl_vulkan.cpp")
        target_link_libraries(shinkou_imgui PUBLIC Vulkan::Vulkan)
    endif()
    set(IMGUI_LIBRARY shinkou_imgui)
    set(SHINKOU_WITH_IMGUI ON)
    shinkou_install_dependency_licenses(imgui "${imgui_SOURCE_DIR}")
endif()

if(SHINKOU_ENABLE_MINIAUDIO)
    shinkou_fetch_dependency(miniaudio miniaudio_SOURCE_DIR)
    set(MINIAUDIO_INCLUDE_DIR "${miniaudio_SOURCE_DIR}")
    set(SHINKOU_WITH_MINIAUDIO ON)
    shinkou_install_dependency_licenses(miniaudio "${miniaudio_SOURCE_DIR}")
endif()

if(SHINKOU_ENABLE_LUA)
    find_package(Lua QUIET)
    if(LUA_FOUND)
        set(SHINKOU_WITH_LUA ON)
    endif()
endif()

if(SHINKOU_ENABLE_PYTHON)
    find_package(Python3 COMPONENTS Development QUIET)
    if(Python3_Development_FOUND)
        set(SHINKOU_WITH_PYTHON ON)
    endif()
endif()

if(SHINKOU_ENABLE_CSHARP)
    find_program(SHINKOU_DOTNET_EXECUTABLE dotnet)
    if(SHINKOU_DOTNET_EXECUTABLE)
        set(SHINKOU_WITH_CSHARP ON)
    endif()
endif()

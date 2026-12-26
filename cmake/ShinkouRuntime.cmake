add_library(shinkou_engine STATIC)
include("${SHINKOU_ENGINE_ROOT}/src/Sources.cmake")
if(MINGW AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    # EditorLayer's debug template instantiations exceed the COFF section limit.
    set_property(SOURCE engine/src/editor/EditorLayer.cpp APPEND PROPERTY
        COMPILE_OPTIONS -Wa,-mbig-obj)
endif()
if(SHINKOU_PROFILE_REALTIME AND NOT MSVC AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    # Keep debug symbols and assertions, but include the CPU side of frame
    # construction and command playback in the real-time profiling configuration.
    set_property(SOURCE
        engine/src/render/Renderer.cpp engine/src/render/RenderCommandList.cpp
        engine/src/render/RenderScene.cpp engine/src/render/StaticMeshPage.cpp engine/src/render/RenderGraph.cpp
        engine/src/render/RenderGraphScheduler.cpp engine/src/render/RenderFeatureGraphBuilder.cpp
        engine/src/render/StandardRenderPipeline.cpp engine/src/render/BuiltinRenderFeatures.cpp
        engine/src/render/ScreenEffects.cpp
        engine/src/render/PbrRenderPipeline.cpp engine/src/render/LightingPipeline.cpp
        engine/src/render/backends/DirectX11Backend.cpp engine/src/render/backends/DxrLighting.cpp
        APPEND PROPERTY COMPILE_OPTIONS "$<$<CONFIG:Debug>:-O2>")
endif()
add_library(shinkou_logging STATIC "${SHINKOU_ENGINE_ROOT}/src/log/Log.cpp")
target_include_directories(shinkou_logging PUBLIC "${SHINKOU_ENGINE_ROOT}/include")
target_compile_features(shinkou_logging PUBLIC cxx_std_17)
target_link_libraries(shinkou_engine PUBLIC shinkou_logging ShinkouEngine::Core)
file(GLOB_RECURSE SHINKOU_PLATFORM_SYSTEM_SOURCES CONFIGURE_DEPENDS
    "${SHINKOU_ENGINE_ROOT}/src/platform/system/*.cpp")
# The native backends live in platform-specific directories; CMake selects the
# one that matches the host so the same glob works on every target.
if(WIN32)
    list(FILTER SHINKOU_PLATFORM_SYSTEM_SOURCES EXCLUDE REGEX "/platform/system/posix/")
elseif(UNIX AND NOT ANDROID AND NOT EMSCRIPTEN)
    list(FILTER SHINKOU_PLATFORM_SYSTEM_SOURCES EXCLUDE REGEX "/platform/system/windows/")
else()
    list(FILTER SHINKOU_PLATFORM_SYSTEM_SOURCES EXCLUDE REGEX "/platform/system/(posix|windows)/")
endif()
add_library(shinkou_platform_system STATIC ${SHINKOU_PLATFORM_SYSTEM_SOURCES})
add_library(ShinkouEngine::PlatformSystem ALIAS shinkou_platform_system)
target_include_directories(shinkou_platform_system PUBLIC "${SHINKOU_ENGINE_ROOT}/include")
target_compile_features(shinkou_platform_system PUBLIC cxx_std_17)
target_link_libraries(shinkou_platform_system PUBLIC Threads::Threads ShinkouEngine::Core)
if(WIN32)
    shinkou_fetch_dependency(lz4 lz4_SOURCE_DIR)
    add_library(shinkou_lz4 STATIC "${lz4_SOURCE_DIR}/lib/lz4.c")
    target_include_directories(shinkou_lz4 SYSTEM PUBLIC "${lz4_SOURCE_DIR}/lib")
    shinkou_install_dependency_licenses(lz4 "${lz4_SOURCE_DIR}")
    target_link_libraries(shinkou_platform_system PRIVATE bcrypt crypt32 shinkou_asset_readers shinkou_lz4)
    add_library(shinkou_asset_pack STATIC
        "${SHINKOU_ENGINE_ROOT}/src/assets/AssetPack.cpp"
        "${SHINKOU_ENGINE_ROOT}/src/assets/AssetUpdater.cpp")
    add_library(ShinkouEngine::AssetPack ALIAS shinkou_asset_pack)
    target_compile_features(shinkou_asset_pack PUBLIC cxx_std_17)
    target_link_libraries(shinkou_asset_pack PUBLIC ShinkouEngine::PlatformSystem ShinkouEngine::Assets
        PRIVATE bcrypt winhttp)
    target_link_libraries(shinkou_engine PUBLIC ShinkouEngine::AssetPack)
endif()
if(UNIX AND NOT ANDROID AND NOT EMSCRIPTEN)
    # The POSIX backend uses dlopen and the portable fallback uses it when no
    # native backend exists.
    target_link_libraries(shinkou_platform_system PUBLIC ${CMAKE_DL_LIBS})
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # shm_open lives in librt on glibc before 2.34; the stub library is
        # harmless on newer glibc.
        find_library(SHINKOU_PLATFORM_RT_LIBRARY rt)
        if(SHINKOU_PLATFORM_RT_LIBRARY)
            target_link_libraries(shinkou_platform_system PUBLIC ${SHINKOU_PLATFORM_RT_LIBRARY})
        endif()
    endif()
    if(APPLE)
        target_compile_definitions(shinkou_platform_system PRIVATE _DARWIN_C_SOURCE=1)
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # pthread_setname_np / pthread_setaffinity_np and ucontext need the GNU
        # interface on Linux.
        target_compile_definitions(shinkou_platform_system PRIVATE _GNU_SOURCE=1)
    else()
        target_compile_definitions(shinkou_platform_system PRIVATE _XOPEN_SOURCE=700)
    endif()
endif()
if(MSVC)
    target_compile_options(shinkou_platform_system PRIVATE /W4 /permissive-)
else()
    target_compile_options(shinkou_platform_system PRIVATE -Wall -Wextra -Wpedantic)
endif()

# Keep C++20 coroutine machinery behind a C++17 scheduler facade, so existing
# engine clients do not need a language-standard migration.
add_library(shinkou_coroutine_runtime STATIC "${SHINKOU_ENGINE_ROOT}/src/coroutines/Scheduler.cpp")
target_include_directories(shinkou_coroutine_runtime PUBLIC "${SHINKOU_ENGINE_ROOT}/include")
target_compile_features(shinkou_coroutine_runtime PRIVATE cxx_std_20 PUBLIC cxx_std_17)
target_link_libraries(shinkou_coroutine_runtime PUBLIC Threads::Threads)
if(MSVC)
    target_compile_options(shinkou_coroutine_runtime PRIVATE /W4 /permissive-)
else()
    target_compile_options(shinkou_coroutine_runtime PRIVATE -Wall -Wextra -Wpedantic)
endif()
add_library(shinkou_coroutines INTERFACE)
add_library(ShinkouEngine::Coroutines ALIAS shinkou_coroutines)
target_compile_features(shinkou_coroutines INTERFACE cxx_std_20)
target_link_libraries(shinkou_coroutines INTERFACE shinkou_engine)
set_target_properties(shinkou_engine PROPERTIES OUTPUT_NAME shinkou_engine EXPORT_NAME Engine)
add_library(ShinkouEngine::Engine ALIAS shinkou_engine)
target_link_libraries(shinkou_engine PUBLIC shinkou_assets shinkou_render shinkou_physics shinkou_coroutine_runtime shinkou_platform_system PRIVATE shinkou_asset_readers)
if(WIN32)
    target_link_libraries(shinkou_engine PRIVATE comdlg32 shell32 comctl32 d2d1 dwrite ole32)
endif()
target_include_directories(shinkou_engine PUBLIC
    "${SHINKOU_ENGINE_ROOT}/include"
)
target_compile_features(shinkou_engine PUBLIC cxx_std_17)

# Keep the opt-in flags private to the engine and MMD implementation.
function(shinkou_apply_avx2 target)
    if(NOT SHINKOU_ENABLE_AVX2)
        return()
    endif()
    if(MSVC)
        target_compile_options(${target} PRIVATE /arch:AVX2)
    else()
        # AVX2 spills can require 32-byte alignment on the Win64 ABI.
        target_compile_options(${target} PRIVATE -mavx2 -mstackrealign)
    endif()
endfunction()
shinkou_apply_avx2(shinkou_engine)

if(SHINKOU_WITH_SPDLOG)
    target_link_libraries(shinkou_logging PUBLIC ${SHINKOU_SPDLOG_TARGET})
    target_compile_definitions(shinkou_logging PUBLIC SHINKOU_WITH_SPDLOG=1)
else()
    target_compile_definitions(shinkou_logging PUBLIC SHINKOU_WITH_SPDLOG=0)
endif()

if(MSVC)
    target_compile_options(shinkou_engine PRIVATE /W4 /permissive-)
    target_compile_options(shinkou_logging PRIVATE /W4 /permissive-)
else()
    target_compile_options(shinkou_engine PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(shinkou_logging PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(SHINKOU_ENABLE_SDL3_INPUT)
    target_link_libraries(shinkou_engine PRIVATE ShinkouInput::ShinkouInput)
    target_compile_definitions(shinkou_engine PRIVATE SHINKOU_WITH_INPUT=1)
endif()

if(SHINKOU_WITH_VULKAN)
    target_link_libraries(shinkou_engine PUBLIC Vulkan::Vulkan)
    target_compile_definitions(shinkou_engine PUBLIC SHINKOU_WITH_VULKAN=1)
    if(WIN32)
        target_compile_definitions(shinkou_engine PRIVATE VK_USE_PLATFORM_WIN32_KHR=1)
    endif()
endif()

if(SHINKOU_WITH_IMGUI)
    target_include_directories(shinkou_engine PRIVATE "${IMGUI_INCLUDE_DIR}")
    if(IMGUI_LIBRARY)
        target_link_libraries(shinkou_engine PRIVATE "${IMGUI_LIBRARY}")
    endif()
    target_compile_definitions(shinkou_engine PRIVATE SHINKOU_WITH_IMGUI=1)
    if(WIN32)
        add_library(shinkou_game_debug STATIC engine/src/debug/GameDebugOverlay.cpp)
        add_library(ShinkouEngine::GameDebug ALIAS shinkou_game_debug)
        target_link_libraries(shinkou_game_debug PUBLIC shinkou_engine shinkou_imgui)
    endif()
endif()

if(SHINKOU_WITH_MINIAUDIO)
    target_include_directories(shinkou_engine PRIVATE "${MINIAUDIO_INCLUDE_DIR}")
    target_compile_definitions(shinkou_engine PRIVATE SHINKOU_WITH_MINIAUDIO=1)
endif()

if(SHINKOU_WITH_LUA)
    target_include_directories(shinkou_engine PRIVATE "${LUA_INCLUDE_DIR}")
    target_link_libraries(shinkou_engine PRIVATE ${LUA_LIBRARIES})
    target_compile_definitions(shinkou_engine PRIVATE SHINKOU_WITH_LUA=1)
endif()

if(SHINKOU_WITH_PYTHON)
    target_include_directories(shinkou_engine PRIVATE ${Python3_INCLUDE_DIRS})
    target_link_libraries(shinkou_engine PRIVATE Python3::Python)
    target_compile_definitions(shinkou_engine PRIVATE SHINKOU_WITH_PYTHON=1)
endif()

if(SHINKOU_WITH_CSHARP)
    target_compile_definitions(shinkou_engine PRIVATE SHINKOU_WITH_CSHARP=1)
    set(SHINKOU_CSHARP_SOLUTION "${SHINKOU_ENGINE_ROOT}/scripting/Shinkou.Scripting.sln")
    add_custom_target(shinkou_csharp
        COMMAND "${SHINKOU_DOTNET_EXECUTABLE}" build "${SHINKOU_CSHARP_SOLUTION}" --configuration Release --nologo
        WORKING_DIRECTORY "${SHINKOU_ENGINE_ROOT}/scripting"
        COMMENT "Building Shinkou C# scripting runtime and compiler"
        VERBATIM
    )
endif()
if(WIN32)
    target_link_libraries(shinkou_engine PUBLIC d3d11 d3d12 dxgi d3dcompiler dxguid windowscodecs mfplat mfreadwrite mfuuid propsys gdi32 ws2_32)
    # Keep the Windows SDK from defining min/max macros in the engine's
    # portable C++ sources. This is especially important for the editor
    # translation units, which are also compiled into non-editor tools such as
    # the physics visualizer.
    target_compile_definitions(shinkou_engine PRIVATE
        SHINKOU_PLATFORM_WINDOWS=1
        NOMINMAX=1
        WIN32_LEAN_AND_MEAN=1)
endif()

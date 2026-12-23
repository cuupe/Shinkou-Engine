if(WIN32)
    add_executable(shinkou_asset_pack_tool "${CMAKE_CURRENT_SOURCE_DIR}/Tools/AssetPack/Main.cpp")
    target_link_libraries(shinkou_asset_pack_tool PRIVATE ShinkouEngine::AssetPack)
    if(MINGW)
        target_link_options(shinkou_asset_pack_tool PRIVATE -municode)
    endif()

    if(SHINKOU_BUILD_AUDIO_MIXER_TEST)
        # This executable owns a normal Win32 window and uses only the
        # AudioSystem API. It intentionally does not create an Engine window,
        # renderer, swap chain, or any DX11/DX12/Vulkan presentation surface.
        add_executable(shinkou_audio_mixer_test WIN32
            "${CMAKE_CURRENT_SOURCE_DIR}/Tools/AudioMixerTest/AudioMixerTest.cpp")
        target_compile_features(shinkou_audio_mixer_test PRIVATE cxx_std_17)
        target_compile_definitions(shinkou_audio_mixer_test PRIVATE
            NOMINMAX=1
            WIN32_LEAN_AND_MEAN=1)
        target_link_libraries(shinkou_audio_mixer_test PRIVATE
            shinkou_engine comctl32 comdlg32 gdi32 user32 ole32 avrt winmm)
        set_target_properties(shinkou_audio_mixer_test PROPERTIES
            OUTPUT_NAME shinkou_audio_mixer_test)
    endif()

    # Native capture is part of the UI QA workflow. It intentionally has no
    # engine dependency so it can diagnose a broken editor window as well as
    # validate a working one.
    add_executable(shinkou_ui_capture "${CMAKE_CURRENT_SOURCE_DIR}/Tools/UiCapture/WindowCapture.cpp")
    target_compile_features(shinkou_ui_capture PRIVATE cxx_std_17)
    target_link_libraries(shinkou_ui_capture PRIVATE user32 gdi32 dwmapi shell32)
    set_target_properties(shinkou_ui_capture PROPERTIES OUTPUT_NAME shinkou_ui_capture)
endif()

if(SHINKOU_BUILD_EDITOR)
    add_executable(shinkou_editor WIN32 "${CMAKE_CURRENT_SOURCE_DIR}/engine/editor/EditorMain.cpp")
    target_link_libraries(shinkou_editor PRIVATE shinkou_engine)
    if(TARGET ShinkouEngine::GameDebug)
        target_compile_definitions(shinkou_editor PRIVATE SHINKOU_GAME_DEBUG_COMPONENT=1)
        target_link_libraries(shinkou_editor PRIVATE ShinkouEngine::GameDebug)
    endif()
    if(TARGET shinkou_vrm_preview)
        target_link_libraries(shinkou_editor PRIVATE shinkou_vrm_preview)
        target_compile_definitions(shinkou_editor PRIVATE SHINKOU_EDITOR_VRM=1)
    endif()
    if(TARGET shinkou_stage)
        target_sources(shinkou_editor PRIVATE engine/extensions/mmd/editor/StageEditor.cpp)
        target_include_directories(shinkou_editor PRIVATE engine/extensions/mmd/editor)
        target_compile_definitions(shinkou_editor PRIVATE SHINKOU_EDITOR_STAGE=1)
        target_link_libraries(shinkou_editor PRIVATE shinkou_stage)
        if(MSVC)
            target_compile_options(shinkou_editor PRIVATE /utf-8)
        endif()
    endif()
    target_compile_definitions(shinkou_editor PRIVATE SHINKOU_EDITOR_DEFAULT_PROJECT="${CMAKE_CURRENT_SOURCE_DIR}")
    if(WIN32)
        target_link_libraries(shinkou_editor PRIVATE shell32)
    endif()
    if(MINGW)
        target_link_options(shinkou_editor PRIVATE -static-libgcc -static-libstdc++ -Wl,-Bstatic -lwinpthread -Wl,-Bdynamic)
    endif()
endif()

# PhysX is a shared runtime on the supported native builds. Keep executable
# output directories self-contained so examples and tools run directly after
# a build, without requiring the user to edit PATH manually.
function(shinkou_copy_physx_runtime target_name)
    if(NOT WIN32 OR NOT SHINKOU_WITH_PHYSX OR NOT SHINKOU_PHYSX_ROOT OR NOT TARGET ${target_name})
        return()
    endif()
    file(GLOB_RECURSE SHINKOU_PHYSX_RUNTIME_DLLS LIST_DIRECTORIES false
        "${SHINKOU_PHYSX_ROOT}/bin/*.dll"
        "${SHINKOU_PHYSX_ROOT}/lib/*.dll")
    foreach(SHINKOU_PHYSX_RUNTIME_DLL IN LISTS SHINKOU_PHYSX_RUNTIME_DLLS)
        get_filename_component(SHINKOU_PHYSX_RUNTIME_NAME
            "${SHINKOU_PHYSX_RUNTIME_DLL}" NAME)
        add_custom_command(TARGET ${target_name} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${SHINKOU_PHYSX_RUNTIME_DLL}"
                "$<TARGET_FILE_DIR:${target_name}>/${SHINKOU_PHYSX_RUNTIME_NAME}"
            VERBATIM)
    endforeach()
endfunction()

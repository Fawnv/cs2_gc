add_executable(cs2_gc_gui WIN32 main.cpp session.cpp tools.cpp mods.cpp gui.rc)
set_target_properties(cs2_gc_gui PROPERTIES OUTPUT_NAME cs2_gc_launcher)
set(version_file "${PROJECT_SOURCE_DIR}/ver.txt")
set(version_header "${CMAKE_CURRENT_BINARY_DIR}/release_version.h")
set(version_script "${CMAKE_CURRENT_SOURCE_DIR}/generate_version.cmake")
add_custom_command(OUTPUT "${version_header}"
    COMMAND "${CMAKE_COMMAND}" "-Dversion_file=${version_file}" "-Dversion_header=${version_header}"
        -P "${version_script}"
    DEPENDS "${version_file}" "${version_script}"
    VERBATIM)
add_custom_target(cs2_gc_gui_version DEPENDS "${version_header}")
add_dependencies(cs2_gc_gui cs2_gc_gui_version)
target_include_directories(cs2_gc_gui PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
set_source_files_properties(gui.rc PROPERTIES OBJECT_DEPENDS "${version_header}")
target_compile_definitions(cs2_gc_gui PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(cs2_gc_gui PRIVATE cs2_gc comctl32 gdiplus shell32 ole32 uuid iphlpapi ws2_32)
if(OUTDIR)
    add_custom_command(TARGET cs2_gc_gui POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory ${OUTDIR}
        COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:cs2_gc_gui> ${OUTDIR}/
        VERBATIM)
endif()

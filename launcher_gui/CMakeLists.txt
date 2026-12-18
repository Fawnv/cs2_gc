add_executable(cs2_gc_gui WIN32 main.cpp session.cpp tools.cpp gui.rc)
set_target_properties(cs2_gc_gui PROPERTIES OUTPUT_NAME cs2_gc_launcher)
target_compile_definitions(cs2_gc_gui PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(cs2_gc_gui PRIVATE gdiplus shell32 ole32 uuid iphlpapi ws2_32)
if(OUTDIR)
    add_custom_command(TARGET cs2_gc_gui POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory ${OUTDIR}
        COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:cs2_gc_gui> ${OUTDIR}/
        VERBATIM)
endif()

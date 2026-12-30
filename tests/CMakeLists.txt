project(tests)

find_package(Protobuf REQUIRED)

# offline self test, never starts the game: cs2_gc_selftest <cs2 dir> <data dir>
add_executable(cs2_gc_selftest selftest.cpp)

if (CMAKE_SYSTEM_NAME STREQUAL "Windows")
    target_link_libraries(cs2_gc_selftest PRIVATE cs2_gc protobuf::libprotobuf-lite steam_api)
else()
    target_link_libraries(cs2_gc_selftest PRIVATE cs2_gc protobuf::libprotobuf-lite steam_api dl pthread)
endif()

if (MSVC)
    target_compile_definitions(cs2_gc_selftest PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

# the mods that ship with cs2_gc (mods\upgrader) are built from the repo in the test
target_compile_definitions(cs2_gc_selftest PRIVATE CS2GC_SOURCE_DIR="${CMAKE_SOURCE_DIR}")

# isolated native mod ABI v1 contract test: fixture DLLs implement only the public header
add_executable(cs2_gc_native_abi_test native_abi_test.cpp native_abi_c_check.c)
target_include_directories(cs2_gc_native_abi_test PRIVATE "${CMAKE_SOURCE_DIR}/cs2_gc")
if (CMAKE_SYSTEM_NAME STREQUAL "Windows")
    find_package(MbedTLS CONFIG REQUIRED)
    target_link_libraries(cs2_gc_native_abi_test PRIVATE cs2_gc MbedTLS::mbedcrypto protobuf::libprotobuf-lite steam_api)
    target_compile_definitions(cs2_gc_native_abi_test PRIVATE _CRT_SECURE_NO_WARNINGS)

    add_library(cs2_gc_native_abi_fixture SHARED native_mod_abi_fixture.cpp)
    target_include_directories(cs2_gc_native_abi_fixture PRIVATE "${CMAKE_SOURCE_DIR}/cs2_gc")
    set_target_properties(cs2_gc_native_abi_fixture PROPERTIES
        PREFIX ""
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")

    add_library(cs2_gc_native_legacy_fixture SHARED native_legacy_fixture.c)
    set_target_properties(cs2_gc_native_legacy_fixture PROPERTIES
        PREFIX ""
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
else()
    target_link_libraries(cs2_gc_native_abi_test PRIVATE cs2_gc protobuf::libprotobuf-lite steam_api dl pthread)
endif()

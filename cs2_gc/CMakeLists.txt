project(cs2_gc)

include(FetchContent)
set(FETCHCONTENT_QUIET FALSE)

if (CMAKE_SYSTEM_NAME STREQUAL "Windows")
    find_package(MbedTLS CONFIG REQUIRED)
    find_package(Protobuf CONFIG REQUIRED)
    find_package(libwebsockets CONFIG REQUIRED)
else()
    list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/../cmake")
    list(APPEND CMAKE_PREFIX_PATH "/usr/lib/x86_64-linux-gnu/cmake" "/usr/lib64/cmake" "/usr/lib/cmake")

    # Fetch and statically link MbedTLS 3.6 LTS to avoid system version conflicts (e.g. MbedTLS 4.x on Arch)
    set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
    set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
    set(USE_SHARED_MBEDTLS_LIBRARY OFF CACHE BOOL "" FORCE)
    set(USE_STATIC_MBEDTLS_LIBRARY ON CACHE BOOL "" FORCE)
    set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)

    FetchContent_Declare(mbedtls
        GIT_REPOSITORY https://github.com/Mbed-TLS/mbedtls.git
        GIT_TAG v3.6.2
        GIT_SHALLOW TRUE)
    FetchContent_MakeAvailable(mbedtls)

    if (NOT TARGET MbedTLS::mbedcrypto)
        add_library(MbedTLS::mbedcrypto ALIAS mbedcrypto)
    endif()

    find_package(Protobuf REQUIRED)
    find_package(libwebsockets QUIET)
    if (NOT TARGET websockets AND NOT TARGET websockets_shared)
        find_package(libwebsockets CONFIG QUIET)
    endif()
    if (NOT TARGET websockets AND NOT TARGET websockets_shared)
        find_path(WEBSOCKETS_INCLUDE_DIR NAMES libwebsockets.h PATHS /usr/include /usr/local/include)
        find_library(WEBSOCKETS_LIB NAMES websockets PATHS /usr/lib /usr/lib64 /usr/lib/x86_64-linux-gnu /usr/local/lib)
        if (WEBSOCKETS_INCLUDE_DIR AND WEBSOCKETS_LIB)
            add_library(websockets UNKNOWN IMPORTED)
            set_target_properties(websockets PROPERTIES
                IMPORTED_LOCATION "${WEBSOCKETS_LIB}"
                INTERFACE_INCLUDE_DIRECTORIES "${WEBSOCKETS_INCLUDE_DIR}")
        else()
            message(FATAL_ERROR "Could not find libwebsockets. Please install libwebsockets-dev.")
        endif()
    elseif (NOT TARGET websockets AND TARGET websockets_shared)
        add_library(websockets INTERFACE IMPORTED)
        target_link_libraries(websockets INTERFACE websockets_shared)
    endif()
endif()

# funchook and its deps get pulled in via FetchContent
# FIXME: consider alternatives!!! funchook is no longer
# maintained, and our hooks won't work reliably on x86_64
# macOS when using it
option(FUNCHOOK_BUILD_SHARED "build shared library" OFF)
option(FUNCHOOK_BUILD_TESTS "Build tests" OFF)
option(FUNCHOOK_INSTALL "Install Funchook" OFF)

FetchContent_Declare(funchook
	GIT_REPOSITORY https://github.com/kubo/funchook
	GIT_SHALLOW TRUE)

FetchContent_MakeAvailable(funchook)

# Lua 5.4 for CSForge's GC-side scripts (the repo has no CMakeLists, we pick the library sources)
FetchContent_Declare(lua
	GIT_REPOSITORY https://github.com/lua/lua.git
	GIT_TAG v5.4.8
	GIT_SHALLOW TRUE)

FetchContent_MakeAvailable(lua)

add_library(lua54 STATIC
    ${lua_SOURCE_DIR}/lapi.c
    ${lua_SOURCE_DIR}/lauxlib.c
    ${lua_SOURCE_DIR}/lbaselib.c
    ${lua_SOURCE_DIR}/lcode.c
    ${lua_SOURCE_DIR}/lcorolib.c
    ${lua_SOURCE_DIR}/lctype.c
    ${lua_SOURCE_DIR}/ldblib.c
    ${lua_SOURCE_DIR}/ldebug.c
    ${lua_SOURCE_DIR}/ldo.c
    ${lua_SOURCE_DIR}/ldump.c
    ${lua_SOURCE_DIR}/lfunc.c
    ${lua_SOURCE_DIR}/lgc.c
    ${lua_SOURCE_DIR}/linit.c
    ${lua_SOURCE_DIR}/liolib.c
    ${lua_SOURCE_DIR}/llex.c
    ${lua_SOURCE_DIR}/lmathlib.c
    ${lua_SOURCE_DIR}/lmem.c
    ${lua_SOURCE_DIR}/loadlib.c
    ${lua_SOURCE_DIR}/lobject.c
    ${lua_SOURCE_DIR}/lopcodes.c
    ${lua_SOURCE_DIR}/loslib.c
    ${lua_SOURCE_DIR}/lparser.c
    ${lua_SOURCE_DIR}/lstate.c
    ${lua_SOURCE_DIR}/lstring.c
    ${lua_SOURCE_DIR}/lstrlib.c
    ${lua_SOURCE_DIR}/ltable.c
    ${lua_SOURCE_DIR}/ltablib.c
    ${lua_SOURCE_DIR}/ltm.c
    ${lua_SOURCE_DIR}/lundump.c
    ${lua_SOURCE_DIR}/lutf8lib.c
    ${lua_SOURCE_DIR}/lvm.c
    ${lua_SOURCE_DIR}/lzio.c)

target_include_directories(lua54 PUBLIC ${lua_SOURCE_DIR})

add_library(cs2_gc STATIC
    appid.cpp
    case_opening.cpp
    config.cpp
    editor_catalog.cpp
    gc_bridge.cpp
    gc_client.cpp
    gc_events.cpp
    gc_lua.cpp
    gc_message.cpp
    gc_mod_events.cpp
    gc_server.cpp
    gc_shared.cpp
    graffiti.cpp
    inventory.cpp
    inventory_editor.cpp
    inventory_modify.cpp
    inventory_terminal.cpp
    inventory_upgrade.cpp
    inventory_xp.cpp
    item.cpp
    item_schema.cpp
    keyvalue.cpp
    main.cpp
    match_tracker.cpp
    message.cpp
    networking_client.cpp
    networking_server.cpp
    random.cpp
    skin_prices.cpp
    steam_callbacks.cpp
    steam_hook.cpp
    steamfriendsproxy.cpp
    steamgamecoordinatorproxy.cpp
    steamgameserverproxy.cpp
    steammatchmakingserversproxy.cpp
    steampipecontext.cpp
    steamuserproxy.cpp
    steamutilsproxy.cpp
    vpk.cpp
    mod_build.cpp
    mod_install.cpp
    mod_json.cpp
    mod_keyvalue.cpp
    mod_manifest.cpp
    mod_mount.cpp
    mod_panorama.cpp
    mod_upgrader.cpp
    mod_util.cpp
    mod_version.cpp)

target_sources(cs2_gc PRIVATE native_mods.cpp)

if (CMAKE_SYSTEM_NAME STREQUAL "Windows")
    target_sources(cs2_gc PRIVATE platform_windows.cpp native_mod_trust_win.cpp)
else()
    target_sources(cs2_gc PRIVATE platform_unix.cpp)
endif()

target_precompile_headers(cs2_gc PRIVATE stdafx.h)

set_target_properties(cs2_gc PROPERTIES PREFIX "")

if (MSVC)
    target_compile_options(cs2_gc PRIVATE /W4 /wd4244)
    target_compile_definitions(cs2_gc PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
    target_compile_options(cs2_gc PRIVATE -Wall -Wextra)
endif()

set(PROTO_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../protobufs)
file(GLOB PROTOS ${PROTO_DIR}/*.proto)
set(PROTOC_OUT_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)

# public so the self test can use the gc headers and generated protos
target_include_directories(cs2_gc PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${PROTOC_OUT_DIR})

# bruhhhhhh
file(MAKE_DIRECTORY ${PROTOC_OUT_DIR})

protobuf_generate(
    TARGET cs2_gc
    PROTOS ${PROTOS}
    IMPORT_DIRS ${PROTO_DIR}
    PROTOC_OUT_DIR ${PROTOC_OUT_DIR})

source_group("Protobufs" REGULAR_EXPRESSION "\\.pb\\.(cc|h)$")

if (CMAKE_SYSTEM_NAME STREQUAL "Windows")
    target_link_libraries(cs2_gc PRIVATE
        MbedTLS::mbedcrypto
        protobuf::libprotobuf-lite
        funchook-static
        lua54
        steam_api
        websockets
        winhttp)
else()
    target_link_libraries(cs2_gc PRIVATE
        MbedTLS::mbedcrypto
        protobuf::libprotobuf-lite
        funchook-static
        lua54
        steam_api
        websockets
        dl
        pthread)
endif()

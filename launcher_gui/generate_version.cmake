cmake_minimum_required(VERSION 3.20)

# Windows uses a numeric version tuple even when the displayed tag has a suffix.
set(number "(0|[1-9][0-9]*)")
set(identifiers "[0-9A-Za-z-]+(\\.[0-9A-Za-z-]+)*")
set(version_pattern "^v?${number}\\.${number}(\\.${number})?(-${identifiers})?(\\+${identifiers})?$")

file(STRINGS "${version_file}" release_version ENCODING UTF-8)
string(STRIP "${release_version}" release_version)
if(NOT release_version MATCHES "${version_pattern}")
    message(FATAL_ERROR "Invalid version in ${version_file}: ${release_version}")
endif()

set(major "${CMAKE_MATCH_1}")
set(minor "${CMAKE_MATCH_2}")
set(patch "${CMAKE_MATCH_4}")
if(patch STREQUAL "")
    set(patch 0)
endif()
foreach(component IN ITEMS "${major}" "${minor}" "${patch}")
    if(component GREATER 65535)
        message(FATAL_ERROR "Version component ${component} is too large for Windows resources")
    endif()
endforeach()
string(REGEX REPLACE "^v" "" release_version "${release_version}")
set(windows_version "${major},${minor},${patch},0")

file(CONFIGURE OUTPUT "${version_header}" CONTENT [=[
#pragma once
#define CS2_GC_VERSION "@release_version@"
#define CS2_GC_VERSION_WIDE L"@release_version@"
#define CS2_GC_WINDOWS_VERSION @windows_version@
]=] @ONLY)

# SPDX-License-Identifier: MIT
# Standalone WDK + MSVC hardened build for SatelliteDisplay.dll (UMDF 2.33 / IddCx 1.10).
# Compiles Protocol 1.2 directly from this repository's src/core/screen/satdisplay_protocol.cpp
# with zero external repository paths.
cmake_minimum_required(VERSION 3.24)
project(SatelliteDisplay LANGUAGES CXX)

if(NOT MSVC)
    message(FATAL_ERROR "SatelliteDisplay builds only with MSVC + Windows Driver Kit")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")

option(SATDISPLAY_BUILD_CAT "Generate .cat via Inf2Cat (disabled by default in CI; InfVerif validates the INF)" OFF)
set(SATDISPLAY_DRIVER_VERSION "1.2.0.0" CACHE STRING "4-part DriverVer version")

set(WDK_ROOT "$ENV{WDKContentRoot}" CACHE PATH "Windows Driver Kit content root")
set(WDK_VERSION "10.0.26100.0" CACHE STRING "Windows Kits version")
set(WDK_UMDF_INC "${WDK_ROOT}/Include/wdf/umdf/2.33" CACHE PATH "UMDF 2.33 include directory")
set(WDK_IDDCX_INC "${WDK_ROOT}/Include/${WDK_VERSION}/um/iddcx/1.10" CACHE PATH "IddCx 1.10 include directory")
set(WDK_UMDF_LIB "${WDK_ROOT}/Lib/wdf/umdf/x64/2.33" CACHE PATH "UMDF 2.33 x64 lib directory")
set(WDK_IDDCX_LIB "${WDK_ROOT}/Lib/${WDK_VERSION}/um/x64/iddcx/1.10" CACHE PATH "IddCx 1.10 x64 lib directory")

set(_satdisplay_iddcx_lib "${WDK_IDDCX_LIB}/IddCxStub.lib")
set(_satdisplay_wdf_lib "${WDK_UMDF_LIB}/WdfDriverStubUm.lib")
foreach(_req IN ITEMS "${_satdisplay_iddcx_lib}" "${_satdisplay_wdf_lib}"
        "${WDK_UMDF_INC}/wdf.h" "${WDK_IDDCX_INC}/IddCx.h")
    if(NOT EXISTS "${_req}")
        message(FATAL_ERROR "Missing required WDK asset: ${_req}")
    endif()
endforeach()

set(_repo_src "${CMAKE_CURRENT_SOURCE_DIR}/../../src")

add_library(SatelliteDisplay SHARED
    "${_repo_src}/core/screen/satdisplay_protocol.cpp"
    core/edid.cpp
    core/identity.cpp
    core/lease_book.cpp
    core/modes.cpp
    core/published.cpp
    frames/frame_ring.cpp
    frames/ring_mailbox.cpp
    frames/ring_publisher.cpp
    frames/ring_writer.cpp
    driver/contexts.cpp
    driver/device.cpp
    driver/display_stack.cpp
    driver/entry.cpp
    driver/modes.cpp
    driver/monitor.cpp
    driver/swapchain.cpp
    driver/trace.cpp
)

target_include_directories(SatelliteDisplay PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${_repo_src}"
)
target_include_directories(SatelliteDisplay SYSTEM PRIVATE
    "${WDK_UMDF_INC}"
    "${WDK_IDDCX_INC}"
)

target_compile_definitions(SatelliteDisplay PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    UMDF_DRIVER
    UMDF_VERSION_MAJOR=2
    UMDF_VERSION_MINOR=33
    UMDF_MINIMUM_VERSION_REQUIRED=25
    IDDCX_VERSION_MAJOR=1
    IDDCX_VERSION_MINOR=10
    IDDCX_MINIMUM_VERSION_REQUIRED=4
)

# Hardened MSVC flags (CFG + Spectre + SDL + W4/WX; /Zc:strictStrings- is required by WDK
# TraceLogging/IddCx headers when compiling as C++20).
target_compile_options(SatelliteDisplay PRIVATE
    /W4
    /WX
    /external:anglebrackets
    /external:W0
    /permissive-
    /Zc:strictStrings-
    /GS
    /guard:cf
    /Qspectre
    /sdl
)

target_link_options(SatelliteDisplay PRIVATE
    /GUARD:CF
    /CETCOMPAT
    /DYNAMICBASE
    /HIGHENTROPYVA
    /NXCOMPAT
)

target_link_libraries(SatelliteDisplay PRIVATE
    d3d11
    dxgi
    avrt
    ntdll
    "${_satdisplay_iddcx_lib}"
    "${_satdisplay_wdf_lib}"
)

set_target_properties(SatelliteDisplay PROPERTIES
    PREFIX ""
    OUTPUT_NAME "SatelliteDisplay"
)

string(TIMESTAMP SATDISPLAY_DRIVER_DATE "%m/%d/%Y" UTC)
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/SatelliteDisplay.inf.in"
    "${CMAKE_CURRENT_BINARY_DIR}/SatelliteDisplay.inf"
    @ONLY
    NEWLINE_STYLE CRLF
)

if(SATDISPLAY_BUILD_CAT)
    set(_inf2cat "${WDK_ROOT}/bin/${WDK_VERSION}/x86/Inf2Cat.exe")
    set(_pkg_dir "${CMAKE_CURRENT_BINARY_DIR}/package")
    add_custom_command(
        OUTPUT "${_pkg_dir}/satellitedisplay.cat"
        COMMAND ${CMAKE_COMMAND} -E rm -rf "${_pkg_dir}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${_pkg_dir}"
        COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_CURRENT_BINARY_DIR}/SatelliteDisplay.inf" "${_pkg_dir}/"
        COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:SatelliteDisplay>" "${_pkg_dir}/"
        COMMAND "${_inf2cat}" "/driver:${_pkg_dir}" /os:10_X64
        DEPENDS SatelliteDisplay "${CMAKE_CURRENT_BINARY_DIR}/SatelliteDisplay.inf"
        VERBATIM
    )
    add_custom_target(SatelliteDisplayPackage ALL DEPENDS "${_pkg_dir}/satellitedisplay.cat")
endif()

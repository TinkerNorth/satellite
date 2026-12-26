# SPDX-License-Identifier: LGPL-3.0-or-later
#
# Standalone CMake entry point for building SatelliteVDisplay.dll when the
# Windows Driver Kit (WDK 10.0.26100.0+, UMDF 2.33, IddCx 1.10) is installed.
# Intentionally NOT included from the root CMakeLists.txt so standard PR CI
# lanes (windows-msvc-ci.yml / windows-ci.yml) stay fast and carry zero WDK
# build requirements. Built automatically by .github/workflows/windows-driver-ci.yml.

cmake_minimum_required(VERSION 3.21)
project(SatelliteVDisplay LANGUAGES CXX)

if(NOT WIN32 OR NOT MSVC)
    message(FATAL_ERROR "SatelliteVDisplay requires Windows + MSVC + Windows Driver Kit (WDK).")
endif()

set(WDK_ROOT "$ENV{WDKContentRoot}" CACHE PATH "Root directory of the Windows Driver Kit (WDK)")
if(NOT WDK_ROOT)
    set(WDK_ROOT "C:/Program Files (x86)/Windows Kits/10")
endif()

set(WDK_VERSION "10.0.26100.0" CACHE STRING "Windows Driver Kit version")

set(WDK_UMDF_INC "${WDK_ROOT}/Include/wdf/umdf/2.33")
set(WDK_IDDCX_INC "${WDK_ROOT}/Include/um/iddcx/1.10")
set(WDK_UMDF_LIB "${WDK_ROOT}/Lib/wdf/umdf/x64/2.33")
set(WDK_IDDCX_LIB "${WDK_ROOT}/Lib/${WDK_VERSION}/um/x64")

if(NOT EXISTS "${WDK_IDDCX_INC}/iddcx.h")
    message(FATAL_ERROR
        "IddCx 1.10 headers not found at ${WDK_IDDCX_INC}/iddcx.h. "
        "Install Microsoft.Windows.WDK.x64 (NuGet) or WDK ${WDK_VERSION} and set -DWDK_ROOT=...")
endif()

add_library(SatelliteVDisplay SHARED
    Driver.cpp
    Adapter.cpp
    Monitor.cpp
    SharedMemoryBridge.cpp
    HardwareCursor.cpp
    InDriverEncode.cpp
    SwapChain.cpp
    ../../src/core/screen/vdisplay_wire.cpp
    ../../src/core/screen/vdisplay_mode_policy.cpp
    ../../src/core/screen/display_strategy_policy.cpp
)

target_compile_features(SatelliteVDisplay PRIVATE cxx_std_20)
target_include_directories(SatelliteVDisplay PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src
    ${CMAKE_CURRENT_SOURCE_DIR}/../../lib
    ${WDK_UMDF_INC}
    ${WDK_IDDCX_INC}
)
target_compile_definitions(SatelliteVDisplay PRIVATE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UMDF_USING_NTSTATUS
    IDDCX_VERSION_MAJOR=1
    IDDCX_VERSION_MINOR=10
)
target_compile_options(SatelliteVDisplay PRIVATE
    /W4 /WX /permissive- /GS /guard:cf /Qspectre /sdl
)
target_link_directories(SatelliteVDisplay PRIVATE
    ${WDK_UMDF_LIB}
    ${WDK_IDDCX_LIB}
)
target_link_libraries(SatelliteVDisplay PRIVATE
    IddCxStub
    WdfDriverStubUm
    dxguid
    onecoreuap
)
target_link_options(SatelliteVDisplay PRIVATE
    /DYNAMICBASE /HIGHENTROPYVA /NXCOMPAT /GUARD:CF /CETCOMPAT
)

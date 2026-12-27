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

# Normalize if caller passed .../Include/<ver> instead of the kit root.
if(WDK_ROOT MATCHES "/Include/[0-9]+\\.[0-9]+\\.[0-9]+\\.[0-9]+/?$")
    get_filename_component(WDK_ROOT "${WDK_ROOT}/../.." ABSOLUTE)
elseif(WDK_ROOT MATCHES "/Include/?$")
    get_filename_component(WDK_ROOT "${WDK_ROOT}/.." ABSOLUTE)
endif()

set(WDK_VERSION "10.0.26100.0" CACHE STRING "Windows Driver Kit version")

set(WDK_UMDF_INC "" CACHE PATH "WDK UMDF 2.33 include directory containing wdf.h")
set(WDK_IDDCX_INC "" CACHE PATH "WDK IddCx 1.10 include directory containing iddcx.h")
set(WDK_UMDF_LIB "" CACHE PATH "WDK UMDF 2.33 x64 library directory containing WdfDriverStubUm.lib")
set(WDK_IDDCX_LIB "" CACHE PATH "WDK IddCx 1.10 x64 library directory containing IddCxStub.lib")

if(NOT WDK_UMDF_INC)
    find_path(WDK_UMDF_INC NAMES wdf.h
        PATHS
            "${WDK_ROOT}/Include/wdf/umdf/2.33"
            "${WDK_ROOT}/Include/${WDK_VERSION}/wdf/umdf/2.33"
        NO_DEFAULT_PATH
    )
endif()
if(NOT WDK_IDDCX_INC)
    find_path(WDK_IDDCX_INC NAMES iddcx.h
        PATHS
            "${WDK_ROOT}/Include/${WDK_VERSION}/um/iddcx/1.10"
            "${WDK_ROOT}/Include/um/iddcx/1.10"
        NO_DEFAULT_PATH
    )
endif()
if(NOT WDK_UMDF_LIB)
    find_path(WDK_UMDF_LIB NAMES WdfDriverStubUm.lib
        PATHS
            "${WDK_ROOT}/Lib/wdf/umdf/x64/2.33"
            "${WDK_ROOT}/Lib/${WDK_VERSION}/wdf/umdf/x64/2.33"
        NO_DEFAULT_PATH
    )
endif()
if(NOT WDK_IDDCX_LIB)
    find_path(WDK_IDDCX_LIB NAMES IddCxStub.lib
        PATHS
            "${WDK_ROOT}/Lib/${WDK_VERSION}/um/x64/iddcx/1.10"
            "${WDK_ROOT}/Lib/um/x64/iddcx/1.10"
            "${WDK_ROOT}/Lib/${WDK_VERSION}/um/x64"
        NO_DEFAULT_PATH
    )
endif()

if(NOT WDK_IDDCX_INC OR NOT EXISTS "${WDK_IDDCX_INC}/iddcx.h")
    message(FATAL_ERROR
        "IddCx 1.10 headers not found under WDK_ROOT=${WDK_ROOT} (version ${WDK_VERSION}). "
        "Install Microsoft.Windows.WDK.x64 (NuGet) or WDK ${WDK_VERSION} and set -DWDK_ROOT=...")
endif()
if(NOT WDK_UMDF_INC OR NOT EXISTS "${WDK_UMDF_INC}/wdf.h")
    message(FATAL_ERROR
        "UMDF 2.33 headers not found under WDK_ROOT=${WDK_ROOT}.")
endif()
if(NOT WDK_IDDCX_LIB OR NOT EXISTS "${WDK_IDDCX_LIB}/IddCxStub.lib")
    message(FATAL_ERROR
        "IddCxStub.lib not found under WDK_ROOT=${WDK_ROOT} (checked ${WDK_IDDCX_LIB}).")
endif()
if(NOT WDK_UMDF_LIB OR NOT EXISTS "${WDK_UMDF_LIB}/WdfDriverStubUm.lib")
    message(FATAL_ERROR
        "WdfDriverStubUm.lib not found under WDK_ROOT=${WDK_ROOT} (checked ${WDK_UMDF_LIB}).")
endif()

set(_wdk_extra_inc "")
if(EXISTS "${WDK_ROOT}/Include/${WDK_VERSION}/um")
    list(APPEND _wdk_extra_inc "${WDK_ROOT}/Include/${WDK_VERSION}/um")
endif()
if(EXISTS "${WDK_ROOT}/Include/${WDK_VERSION}/shared")
    list(APPEND _wdk_extra_inc "${WDK_ROOT}/Include/${WDK_VERSION}/shared")
endif()
set(_wdk_extra_lib "")
if(EXISTS "${WDK_ROOT}/Lib/${WDK_VERSION}/um/x64")
    list(APPEND _wdk_extra_lib "${WDK_ROOT}/Lib/${WDK_VERSION}/um/x64")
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

set_property(TARGET SatelliteVDisplay PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")
target_compile_features(SatelliteVDisplay PRIVATE cxx_std_20)
target_include_directories(SatelliteVDisplay PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src
    ${CMAKE_CURRENT_SOURCE_DIR}/../../lib
)
target_include_directories(SatelliteVDisplay SYSTEM PRIVATE
    ${WDK_UMDF_INC}
    ${WDK_IDDCX_INC}
    ${_wdk_extra_inc}
)
target_compile_definitions(SatelliteVDisplay PRIVATE
    UNICODE
    _UNICODE
    _WIN32_WINNT=0x0A00
    WINVER=0x0A00
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UMDF_USING_NTSTATUS
    UMDF_VERSION_MAJOR=2
    UMDF_VERSION_MINOR=33
    IDDCX_VERSION_MAJOR=1
    IDDCX_VERSION_MINOR=10
)
# WDK's WDF_DECLARE_CONTEXT_TYPE_WITH_NAME macro initializes PCHAR ContextName
# with a string literal, requiring /Zc:strictStrings- under C++20 /permissive-.
# /external:W0 isolates Microsoft WDK system headers while keeping /W4 /WX on
# all driver sources.
target_compile_options(SatelliteVDisplay PRIVATE
    /W4 /WX /external:W0 /permissive- /Zc:strictStrings- /GS /guard:cf /Qspectre /sdl
)
target_link_directories(SatelliteVDisplay PRIVATE
    ${WDK_UMDF_LIB}
    ${WDK_IDDCX_LIB}
    ${_wdk_extra_lib}
)
target_link_libraries(SatelliteVDisplay PRIVATE
    IddCxStub
    WdfDriverStubUm
    dxguid
    ntdll
    onecoreuap
)
target_link_options(SatelliteVDisplay PRIVATE
    /DYNAMICBASE /HIGHENTROPYVA /NXCOMPAT /GUARD:CF /CETCOMPAT
)

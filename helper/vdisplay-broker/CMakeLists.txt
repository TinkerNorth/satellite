# SPDX-License-Identifier: LGPL-3.0-or-later
#
# Native C++20 LocalSystem Virtual Display Broker Service
# (`satellite-vdisplay-broker.exe`). Zero .NET dependency; compiled directly
# alongside satellite.exe on Windows MSVC and MinGW CI lanes with full hardening.

if(WIN32)
    add_executable(satellite-vdisplay-broker
        main.cpp
        broker_protocol.cpp
        pipe_server.cpp
        swdevice_owner.cpp
        topology_guard.cpp
        audio_guard.cpp
        ${CMAKE_SOURCE_DIR}/src/core/screen/display_strategy_policy.cpp
        ${CMAKE_SOURCE_DIR}/src/core/screen/display_topology_journal.cpp
        ${CMAKE_SOURCE_DIR}/src/core/screen/vdisplay_mode_policy.cpp
        ${CMAKE_SOURCE_DIR}/src/core/screen/vdisplay_wire.cpp
        ${CMAKE_SOURCE_DIR}/src/platform/windows/audio_default_guard.cpp
    )

    target_compile_features(satellite-vdisplay-broker PRIVATE cxx_std_20)
    target_include_directories(satellite-vdisplay-broker PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/drivers/vdisplay
    )
    target_include_directories(satellite-vdisplay-broker SYSTEM PRIVATE
        ${CMAKE_SOURCE_DIR}/lib
    )
    target_compile_definitions(satellite-vdisplay-broker PRIVATE
        _WIN32_WINNT=0x0A00
        UNICODE
        _UNICODE
    )
    target_link_libraries(satellite-vdisplay-broker PRIVATE
        advapi32
        cfgmgr32
        ole32
        setupapi
        user32
    )

    if(MINGW)
        target_compile_options(satellite-vdisplay-broker PRIVATE
            -Wall -Wextra
            -fstack-protector-strong
            $<$<NOT:$<CONFIG:Debug>>:-D_FORTIFY_SOURCE=2>
            -Wformat -Wformat-security
        )
        target_link_options(satellite-vdisplay-broker PRIVATE
            -static -municode
            -Wl,--dynamicbase
            -Wl,--high-entropy-va
            -Wl,--nxcompat
        )
    elseif(MSVC)
        target_compile_options(satellite-vdisplay-broker PRIVATE
            /W4 /permissive- /GS /guard:cf /Qspectre /sdl
        )
        target_link_options(satellite-vdisplay-broker PRIVATE
            /DYNAMICBASE /HIGHENTROPYVA /NXCOMPAT /GUARD:CF /CETCOMPAT
        )
        set_target_properties(satellite-vdisplay-broker PROPERTIES
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        )
    endif()

    set_target_properties(satellite-vdisplay-broker PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_SOURCE_DIR}"
        RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_SOURCE_DIR}"
        RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_SOURCE_DIR}"
    )
endif()

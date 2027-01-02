cmake_minimum_required(VERSION 3.20)

# /VERSION is the authoritative version string. src/core/version.h mirrors
# the same value as preprocessor macros so satellite.rc and C++ both see it
# without a generated header. The version-consistency CI gate fails if these
# drift.
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" SATELLITE_VERSION_FILE LIMIT_COUNT 1)
string(STRIP "${SATELLITE_VERSION_FILE}" SATELLITE_VERSION_FILE)

if(DEFINED SATELLITE_RELEASE_VERSION AND NOT "${SATELLITE_RELEASE_VERSION}" STREQUAL "")
    set(SATELLITE_VERSION_DISPLAY "${SATELLITE_RELEASE_VERSION}")
    string(REGEX REPLACE "^[vV]" "" SATELLITE_VERSION "${SATELLITE_RELEASE_VERSION}")
    string(REGEX REPLACE "[-+].*$" "" SATELLITE_VERSION "${SATELLITE_VERSION}")
else()
    set(SATELLITE_VERSION "${SATELLITE_VERSION_FILE}")
    set(SATELLITE_VERSION_DISPLAY "${SATELLITE_VERSION_FILE}-dev")
endif()

if(NOT SATELLITE_VERSION MATCHES "^([0-9]+)\\.([0-9]+)\\.([0-9]+)$")
    message(FATAL_ERROR "Resolved version '${SATELLITE_VERSION}' is not in MAJOR.MINOR.PATCH form.")
endif()
set(SATELLITE_VERSION_MAJOR "${CMAKE_MATCH_1}")
set(SATELLITE_VERSION_MINOR "${CMAKE_MATCH_2}")
set(SATELLITE_VERSION_PATCH "${CMAKE_MATCH_3}")
message(STATUS "satellite: building ${SATELLITE_VERSION} (display: ${SATELLITE_VERSION_DISPLAY})")

project(satellite VERSION ${SATELLITE_VERSION} LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

if(WIN32)
    add_compile_definitions(NOMINMAX CPPHTTPLIB_IDLE_INTERVAL_SECOND=0
                            CPPHTTPLIB_IDLE_INTERVAL_USECOND=500000)
endif()

# MSVC links the static CRT everywhere: vcpkg's x64-windows-static packages
# (libsodium, OpenSSL, opus) are built against it, and a target on the default
# DLL CRT that links them draws LNK4098 (defaultlib LIBCMT conflicts) at every
# link. The app target used to set this for itself only; the tests link the
# same packages.
if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    if(CMAKE_GENERATOR MATCHES "Visual Studio")
        add_compile_options(/MP)
    endif()
endif()

# ── Crash reporting (Sentry) ──────────────────────────────────────────────
#
# Two independent gates, on purpose.
#
# The ENVIRONMENT is a label. It is derived from SATELLITE_RELEASE_VERSION,
# which only .github/workflows/release.yml sets, so "production" is not a name
# a developer build reaches by accident. It is still only a label: anyone can
# pass -DSATELLITE_RELEASE_VERSION, and scripts/build-appimage.sh does exactly
# that when run by hand.
#
# The DSN is the real gate. It is empty here and is only ever filled in by
# release.yml from the SENTRY_DSN repository secret, so a local build, a PR
# build and a build from a fork (secrets are not exposed to forks) carry no
# DSN and physically cannot transmit, whatever label they wear. Labels drift;
# a missing DSN cannot.
#
# RELEASE uses the DISPLAY version, not SATELLITE_VERSION: the latter is
# stripped to bare MAJOR.MINOR.PATCH above, so a dev build would file itself
# against the real release and mix unsymbolicated frames into genuine data.
# DISPLAY carries the "-dev" suffix that keeps the two apart.
if(DEFINED SATELLITE_RELEASE_VERSION AND NOT "${SATELLITE_RELEASE_VERSION}" STREQUAL "")
    set(SATELLITE_SENTRY_ENVIRONMENT "production")
else()
    set(SATELLITE_SENTRY_ENVIRONMENT "development")
endif()

set(SATELLITE_SENTRY_DSN "" CACHE STRING
    "Sentry DSN. Empty (the default) disables crash reporting at compile time.")

option(SATELLITE_UIACCESS
    "Request the Windows UIAccess privilege in the embedded manifest (signed release installed under Program Files only)"
    OFF)

# Optional dependency, exactly like the tray: absent means the facade in
# core/crash_reporting.cpp compiles to inert stubs and everything else still
# builds. Windows (vcpkg) and macOS (Homebrew) resolve a packaged SDK through
# find_package. Linux has no distro package for sentry-native, so the release
# bundle is fetched and built from source, pinned by hash, and only when a DSN
# is present: a build that cannot transmit does not pay for an SDK it will
# never call. SENTRY_BACKEND=inproc there, so nothing extra has to ship in the
# .deb, the .rpm or the AppImage.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    if(NOT SATELLITE_SENTRY_DSN STREQUAL "")
        include(FetchContent)
        set(SENTRY_BACKEND inproc CACHE STRING "" FORCE)
        set(SENTRY_BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
        set(SENTRY_BUILD_TESTS OFF CACHE BOOL "" FORCE)
        set(SENTRY_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
        FetchContent_Declare(sentry
            URL https://github.com/getsentry/sentry-native/releases/download/0.17.6/sentry-native.zip
            URL_HASH SHA256=40b4b70cbada5bfae5b73f8267831dd023ec676d9676fb0d890878f31d2b5055
            DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
        # Third-party targets keep their own warning policy, the way the
        # vendored headers do behind SYSTEM includes: warnings-as-errors is
        # a gate on this repository's code, not on the SDK's.
        set(SATELLITE_SAVED_WARNING_AS_ERROR "${CMAKE_COMPILE_WARNING_AS_ERROR}")
        set(CMAKE_COMPILE_WARNING_AS_ERROR OFF)
        FetchContent_MakeAvailable(sentry)
        set(CMAKE_COMPILE_WARNING_AS_ERROR "${SATELLITE_SAVED_WARNING_AS_ERROR}")
        set(sentry_FOUND TRUE)
    else()
        set(sentry_FOUND FALSE)
    endif()
else()
    find_package(sentry CONFIG QUIET)
endif()
if(sentry_FOUND)
    message(STATUS "satellite: Sentry SDK available; crash reporting compiled in "
                   "(environment: ${SATELLITE_SENTRY_ENVIRONMENT})")
else()
    message(STATUS "satellite: Sentry SDK not available; crash reporting stubbed out")
endif()

# The presets' warnings-as-errors holds for the linker too. CMake knows the linker's flag from 4.0 on
# and the compiler's from 3.24 on; the Linux that the packages are built on has older ones.
# Behind the SDK above, which keeps its own policy.
set(CMAKE_LINK_WARNING_AS_ERROR "${CMAKE_COMPILE_WARNING_AS_ERROR}")
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_COMPILE_WARNING_AS_ERROR)
    if(CMAKE_VERSION VERSION_LESS 4.0)
        add_link_options(LINKER:--fatal-warnings)
    endif()
    if(CMAKE_VERSION VERSION_LESS 3.24)
        add_compile_options(-Werror)
    endif()
endif()

# Vendored single-header libraries (nlohmann/json, cpp-httplib) under lib/.
# SYSTEM keeps their internal warnings out of -Wall/-Wextra//W4, and every
# target (including pure-core tests) can include them.
include_directories(SYSTEM ${CMAKE_CURRENT_SOURCE_DIR}/lib)

# Pure launcher manifest / library parsers (backed by core/sha256.cpp).
set(SATELLITE_LAUNCHER_PARSER_SOURCES
    src/core/sha256.cpp
    src/core/screen/parsers/vdf_parser.cpp
    src/core/screen/parsers/playnite_parser.cpp
    src/core/screen/parsers/heroic_parser.cpp
    src/core/screen/parsers/store_manifests_parser.cpp
)

# The pure half of the PC's screen and sound.
set(SATELLITE_SCREEN_CORE_SOURCES
    src/core/screen/audio_mix_matrix.cpp
    src/core/screen/media_wire.cpp
    src/core/screen/frame_parity.cpp
    src/core/screen/path_estimator.cpp
    src/core/screen/path_wait.cpp
    src/core/screen/rate_control.cpp
    src/core/screen/send_controller.cpp
    src/core/screen/frame_schedule.cpp
    src/core/screen/stream_life.cpp
    src/core/screen/proven_address.cpp
    src/core/screen/viewer_pace.cpp
    src/core/screen/stream_params.cpp
    src/core/screen/display_catalog.cpp
    src/core/screen/app_session_state.cpp
    src/core/screen/input_governance.cpp
    src/core/screen/stream_negotiator.cpp
    src/core/screen/ended_stream_log.cpp
    src/core/screen/legacy_screen_bridge.cpp
    src/core/screen/host_capability_resolver.cpp
    src/core/screen/cast_target_enricher.cpp
    src/core/screen/screen_domain.cpp
    src/core/screen/screen_projections.cpp
    src/core/screen/encode_budget.cpp
    src/core/screen/app_table.cpp
    src/core/screen/app_close_policy.cpp
    ${SATELLITE_LAUNCHER_PARSER_SOURCES}
    src/core/screen/library_index.cpp
    src/core/screen/picture_link.cpp
    src/core/screen/stream_headers.cpp
    src/core/screen/bitstream_vui.cpp
    src/core/screen/win_apps_decision.cpp
    src/core/screen/win_picture_policy.cpp
    src/core/screen/win_vpl_lookup.cpp
    src/core/screen/win_color_math.cpp
    src/core/screen/linux_picture_policy.cpp
    src/core/screen/linux_apps_policy.cpp
    src/core/screen/display_strategy_policy.cpp
    src/core/screen/vdisplay_mode_policy.cpp
    src/core/screen/vdisplay_wire.cpp
    src/core/screen/vdisplay_recovery.cpp
    src/core/screen/display_topology_journal.cpp
    src/core/screen/satdisplay_protocol.cpp
    src/core/screen/linux_vdisplay_policy.cpp
    src/core/screen/linux_zerocopy_ladder.cpp
    src/core/screen/mac_vdisplay_policy.cpp
)

# Core domain (portable, no OS deps). The session's three have members of their own for
# tests (SATELLITE_BUILD_TESTS), so a test compiles them as it needs them.
set(SATELLITE_SESSION_SOURCES
    src/core/session_service.cpp
    src/core/session_service_topology.cpp
    src/core/session_service_queries.cpp
    src/core/session/serial_pool.cpp
    src/core/session/topology_planner.cpp
    src/core/session/backend_feedback_router.cpp
    src/core/session/outbound_audio_router.cpp
    src/core/session/hot_input_dispatcher.cpp
    src/core/pointer_worker.cpp
    src/core/mic_worker.cpp
)
set(SATELLITE_CORE_SOURCES
    ${SATELLITE_SESSION_SOURCES}
    src/core/config_store.cpp
    src/core/catalog.cpp
    src/core/controller_db.cpp
    src/core/controller_db_service.cpp
    src/core/feedback_test.cpp
    src/core/diagnostics_bundle.cpp
    src/core/connection_diagnostics.cpp
    src/core/backend_registry.cpp
    src/core/update_service.cpp
    src/core/github_release.cpp
    src/core/network_info.cpp
    src/core/crash_reporting.cpp
    src/core/log_writer.cpp
    src/core/event_broadcaster.cpp
    src/core/audio/polyphase_resampler.cpp
    src/core/screen_sign.cpp
)

# The media lane in motion. Its receive_wake.cpp is the 9876 lane's too.
set(SATELLITE_SCREEN_LANE_SOURCES
    src/net/screen_lanes.cpp
    src/net/screen_receiver.cpp
    src/net/screen_sender.cpp
    src/net/cast_rtp_sender.cpp
    src/net/udp_media_socket.cpp
)

# Cast WebRTC media subset referenced directly by screen_lanes / screen_sender /
# screen_receiver (kept separate so standalone lockstats targets compiling
# SATELLITE_SCREEN_LANE_SOURCES without satellite_test_shared link cleanly).
set(SATELLITE_CAST_MEDIA_SOURCES
    src/core/cast/cast_feedback.cpp
    src/core/cast/cast_meta_channel.cpp
    src/core/cast/ice_lite.cpp
    src/core/cast/rtcp_wire.cpp
    src/core/cast/rtp_packetizer.cpp
    src/core/cast/sctp_codec.cpp
    src/core/cast/sha1_hmac.cpp
    src/core/cast/srtp_math.cpp
    src/core/cast/stun_wire.cpp
    src/net/srtp_session.cpp
)

set(SATELLITE_SCREEN_JSON_SOURCES
    src/net/screen_json.cpp
    src/net/screen_request_json.cpp
    src/net/screen_client_json.cpp
    src/net/screen_admin_json.cpp
)
set(SATELLITE_ROUTES_ADMIN_SOURCES
    src/net/routes_admin.cpp
    src/net/routes_admin_system.cpp
    src/net/routes_admin_updates.cpp
    src/net/routes_admin_pairing.cpp
    src/net/routes_admin_screen.cpp
    src/net/routes_admin_events.cpp
)
set(SATELLITE_ROUTES_CLIENT_SOURCES
    src/net/routes_client.cpp
    src/net/routes_client_pair.cpp
    src/net/routes_client_sessions.cpp
    src/net/routes_client_catalog.cpp
    src/net/routes_client_screen.cpp
)

# Currently-shared infrastructure (to be ported to POSIX in Stage 3).
set(SATELLITE_NET_SOURCES
    src/net/receiver.cpp
    src/net/receiver_control.cpp
    src/net/receive_wake.cpp
    src/net/datagram_receiver.cpp
    src/net/inner_dispatch.cpp
    src/net/webserver.cpp
    src/net/routes_common.cpp
    ${SATELLITE_ROUTES_ADMIN_SOURCES}
    src/net/event_stream.cpp
    src/net/admin_json.cpp
    ${SATELLITE_ROUTES_CLIENT_SOURCES}
    ${SATELLITE_SCREEN_JSON_SOURCES}
    src/net/config_io.cpp
    src/net/machine_id.cpp
    src/net/pairing.cpp
    src/net/pairing_keys.cpp
    src/net/pairing_service.cpp
    src/net/session_crypto.cpp
    src/net/media_crypto.cpp
    src/net/pin_rotation.cpp
    src/net/discovery.cpp
    src/net/mdns_protocol.cpp
    src/net/mdns_responder.cpp
    src/net/local_iface.cpp
    ${SATELLITE_SCREEN_LANE_SOURCES}
)

set(SATELLITE_SCREEN_SERVICE_SOURCES
    src/app/audio_pipeline_supervisor.cpp
    src/app/cast_session_supervisor.cpp
    src/app/external_media_bridge.cpp
    src/app/physical_blanking_coordinator.cpp
    src/app/picture_pipeline_supervisor.cpp
    src/app/screen_lane_coordinator.cpp
    src/app/screen_library_catalog.cpp
    src/app/screen_projection_builder.cpp
    src/app/screen_self_check_runner.cpp
    src/app/screen_service.cpp
    src/app/screen_service_host.cpp
    src/app/screen_service_worker.cpp
)

set(SATELLITE_APP_SOURCES
    src/app/audio_settings.cpp
    src/app/cast_media_bridge.cpp
    src/app/patient_start.cpp
    src/app/runtime_host.cpp
    src/app/screen_host.cpp
    ${SATELLITE_SCREEN_SERVICE_SOURCES}
    src/app/screen_settings.cpp
    src/app/tray_screen.cpp
)

set(SATELLITE_SCREEN_ADAPTER_SOURCES
    src/adapters/screen/audio_capture_hub.cpp
    src/adapters/screen/encode_pipeline_pool.cpp
    src/adapters/screen/mac_bitstream.cpp
    src/adapters/screen/mac_pattern.cpp
    src/adapters/screen/mac_sound_resampler.cpp
    src/adapters/screen/pc_sound_encoder.cpp
    src/adapters/screen/pc_sound_feed.cpp
    src/adapters/screen/synthetic_picture.cpp
    src/adapters/screen/synthetic_sound.cpp
)

# Portable adapters (thin shims over platform-specific free functions).
set(SATELLITE_ADAPTER_SOURCES
    src/adapters/controller_db_adapter.cpp
    src/adapters/log_adapter.cpp
    src/adapters/client_adapter.cpp
    src/adapters/crash_adapter.cpp
    src/adapters/audio/opus_codec.cpp
    src/adapters/screen/gf_kernel.cpp
    ${SATELLITE_SCREEN_ADAPTER_SOURCES}
)

# Windows screen capture, GPU conversion, virtual display, and vendor-direct / MFT video encoders.
set(SATELLITE_WIN_PICTURE_SOURCES
    src/platform/windows/screen/win_bitstream.cpp
    src/platform/windows/screen/win_dll_loader.cpp
    src/platform/windows/screen/win_display_enum.cpp
    src/platform/windows/screen/win_display_probe.cpp
    src/platform/windows/screen/win_display_watcher.cpp
    src/platform/windows/screen/win_picture_support_adapter.cpp
    src/platform/windows/screen/third_party_vdd.cpp
    src/platform/windows/screen/satdisplay_control_device.cpp
    src/platform/windows/screen/satdisplay_ring_reader.cpp
    src/platform/windows/screen/win_virtual_display_pool.cpp
    src/platform/windows/screen/win_display_capture_hub.cpp
    src/platform/windows/screen/win_encode_pipeline.cpp
    src/platform/windows/screen/win_display_topology.cpp
    src/platform/windows/screen/d3d11_convert.cpp
    src/platform/windows/screen/dxgi_capture.cpp
    src/platform/windows/screen/wgc_capture.cpp
    src/platform/windows/screen/nvenc_encoder.cpp
    src/platform/windows/screen/amf_encoder.cpp
    src/platform/windows/screen/vpl_encoder.cpp
    src/platform/windows/screen/mft_encoder.cpp
)

function(satellite_link_win_picture name)
    if(WIN32)
        target_include_directories(${name} SYSTEM PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/lib
            ${CMAKE_CURRENT_SOURCE_DIR}/lib/vpl
        )
        # mfuuid is a pure GUID-only static archive (adds zero DLL imports;
        # mfplat.dll, d3d11.dll, dxgi.dll, d3dcompiler_47.dll, nvEncodeAPI64.dll,
        # amfrt64.dll, and Intel oneVPL are all loaded dynamically by full path).
        target_link_libraries(${name} PRIVATE
            mfuuid
            runtimeobject
            ole32
            oleaut32
            advapi32
            user32
            avrt
            setupapi
            cfgmgr32
            shell32
            propsys
            uuid
        )
    endif()
endfunction()

if(WIN32)
    set(SATELLITE_PLATFORM_SYS_SOURCES
        src/platform/windows/hot_thread_priority.cpp
        src/platform/windows/timed_semaphore.cpp
    )
elseif(APPLE)
    set(SATELLITE_PLATFORM_SYS_SOURCES
        src/platform/macos/hot_thread_priority.cpp
        src/platform/macos/timed_semaphore.cpp
    )
else()
    set(SATELLITE_PLATFORM_SYS_SOURCES
        src/platform/linux/hot_thread_priority.cpp
        src/platform/linux/timed_semaphore.cpp
    )
endif()

add_library(satellite_platform_sys STATIC
    ${SATELLITE_PLATFORM_SYS_SOURCES}
    src/net/atomic_file.cpp
    src/net/own_files.cpp
)
target_include_directories(satellite_platform_sys PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
if(WIN32)
    target_compile_definitions(satellite_platform_sys PRIVATE _WIN32_WINNT=0x0A00)
    target_link_libraries(satellite_platform_sys PUBLIC avrt)
elseif(NOT APPLE)
    find_package(Threads REQUIRED)
    target_link_libraries(satellite_platform_sys PUBLIC Threads::Threads)
endif()

# Windows-only infrastructure.
set(SATELLITE_WIN_SOURCES
    src/platform/windows/audio_default_guard.cpp
    src/platform/windows/audio_endpoint_com.cpp
    src/platform/windows/audio_guard_worker.cpp
    src/platform/windows/main.cpp
    src/platform/windows/globals.cpp
    src/platform/windows/config.cpp
    src/platform/windows/tray.cpp
    src/platform/windows/tray_icon.cpp
    src/platform/windows/toast.cpp
    src/platform/windows/vigem.cpp
    src/platform/windows/vigem_adapter.cpp
    src/platform/windows/hidmaestro_wire.cpp
    src/platform/windows/hidmaestro_audio_wire.cpp
    src/platform/windows/hidmaestro_adapter.cpp
    src/platform/windows/hidmaestro_helper_client.cpp
    src/platform/windows/gamepad_backend.cpp
    src/platform/windows/updater_adapter.cpp
    src/platform/windows/app_lifecycle.cpp
    src/platform/windows/run_entry.cpp
    src/platform/windows/single_instance.cpp
    src/platform/windows/file_log.cpp
    src/platform/windows/shell_integration.cpp
    src/platform/windows/win_clipboard_bridge.cpp
    src/platform/windows/screen/win_pcm_convert.cpp
    src/platform/windows/screen/win_virtual_audio.cpp
    src/platform/windows/screen/wasapi_sound.cpp
    src/platform/windows/screen/win_apps_port.cpp
    src/platform/windows/screen/win_keep_awake.cpp
    src/platform/windows/screen/win_screen_host.cpp
    ${SATELLITE_WIN_PICTURE_SOURCES}
)

# macOS-only infrastructure.
set(SATELLITE_MAC_SOURCES
    src/platform/macos/main.mm
    src/platform/macos/globals.cpp
    src/platform/macos/config.mm
    src/platform/macos/login_item.mm
    src/platform/posix/config_posix.cpp
    src/platform/posix/file_log.cpp
    src/platform/macos/tray.mm
    src/platform/macos/gamepad_backend.cpp
    src/platform/macos/mac_hid_gamepad_adapter.cpp
    src/platform/macos/updater_adapter.mm
    src/platform/macos/mac_clipboard_bridge.mm
    src/platform/macos/screen/mac_apps_port.mm
    src/platform/macos/screen/mac_display_topology.mm
    src/platform/macos/screen/mac_keep_awake_port.cpp
    src/platform/macos/screen/mac_picture_port.mm
    src/platform/macos/screen/mac_screen_host.mm
    src/platform/macos/screen/mac_sound_port.mm
    src/platform/macos/screen/mac_vdisplay.mm
    src/platform/macos/screen/mac_virtual_display_pool.mm
    src/platform/macos/screen/mac_display_capture_hub.mm
    src/platform/macos/screen/mac_encode_pipeline.mm
)

# Linux screen, sound, apps, keep-awake, and tray-less sign (100% runtime dlopen
# for PipeWire, PulseAudio, VA-API, NVENC/CUDA, Vulkan, X11, Wayland, OpenH264, and D-Bus).
set(SATELLITE_LINUX_SCREEN_SOURCES
    src/platform/linux/screen/dbus_runtime.cpp
    src/platform/linux/screen/dmabuf_fence.cpp
    src/platform/linux/screen/linux_apps.cpp
    src/platform/linux/screen/linux_bitstream.cpp
    src/platform/linux/screen/linux_display_topology.cpp
    src/platform/linux/screen/linux_gamescope_host.cpp
    src/platform/linux/screen/linux_keep_awake.cpp
    src/platform/linux/screen/linux_picture_port.cpp
    src/platform/linux/screen/linux_pixel_convert.cpp
    src/platform/linux/screen/linux_screen_host.cpp
    src/platform/linux/screen/linux_screen_sign.cpp
    src/platform/linux/screen/linux_sound.cpp
    src/platform/linux/screen/linux_vdisplay.cpp
    src/platform/linux/screen/linux_virtual_display_pool.cpp
    src/platform/linux/screen/linux_display_capture_hub.cpp
    src/platform/linux/screen/linux_encode_pipeline.cpp
    src/platform/linux/screen/linux_virtual_audio.cpp
    src/platform/linux/screen/nvenc_linux_encoder.cpp
    src/platform/linux/screen/openh264_linux_encoder.cpp
    src/platform/linux/screen/portal_pipewire_capture.cpp
    src/platform/linux/screen/vaapi_encoder.cpp
    src/platform/linux/screen/vulkan_video_encoder.cpp
    src/platform/linux/screen/wayland_image_copy_capture.cpp
    src/platform/linux/screen/x11_capture.cpp
)

# Linux-only infrastructure.
set(SATELLITE_LINUX_SOURCES
    src/platform/linux/main.cpp
    src/platform/linux/globals.cpp
    src/platform/linux/config.cpp
    src/platform/linux/autostart_entry.cpp
    src/platform/posix/config_posix.cpp
    src/platform/posix/file_log.cpp
    src/platform/linux/gamepad_backend.cpp
    src/platform/linux/gamepad_adapter.cpp
    src/platform/linux/linux_session_watcher.cpp
    src/platform/linux/tray.cpp
    src/platform/linux/updater_adapter.cpp
    src/platform/linux/linux_clipboard_bridge.cpp
    ${SATELLITE_LINUX_SCREEN_SOURCES}
)

# libopus: the controller-audio codec (src/adapters/audio/opus_codec.cpp).
# Required on every platform, like libsodium and OpenSSL: the codec sits on the
# data plane, so an optional one would mean a build where controller audio
# silently does not exist, and the Linux/macOS lanes are where a portability
# regression in the wrapper would surface.
#
# Resolution mirrors satellite_link_sodium: vcpkg's CONFIG package under MSVC
# (vcpkg.json lists opus), pkg-config everywhere else -- msys2, Debian/Fedora/
# Arch and Homebrew all ship opus.pc, and all of them put the headers under
# <prefix>/include/opus, which is what makes the bare #include <opus.h> work.
# Defined up here rather than beside satellite_link_sodium because the three
# app targets below call it.
# The seam of same-named headers, for a test that reaches one (timed_semaphore.h).
function(satellite_use_platform_headers name)
    if(WIN32)
        target_include_directories(${name} PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/windows)
        target_compile_definitions(${name} PRIVATE _WIN32_WINNT=0x0A00)
        target_link_libraries(${name} PRIVATE ws2_32 avrt)
    elseif(APPLE)
        target_include_directories(${name} PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/macos)
    else()
        target_include_directories(${name} PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/linux)
    endif()
endfunction()

function(satellite_link_opus name)
    set(scope PRIVATE)
    if(ARGC GREATER 1)
        set(scope "${ARGV1}")
    endif()
    if(MSVC)
        find_package(Opus CONFIG REQUIRED)
        target_link_libraries(${name} ${scope} Opus::opus)
        return()
    endif()
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(OPUS QUIET opus)
    endif()
    if(OPUS_FOUND)
        target_include_directories(${name} SYSTEM ${scope} ${OPUS_INCLUDE_DIRS})
        target_link_directories(${name} ${scope} ${OPUS_LIBRARY_DIRS})
        target_link_libraries(${name} ${scope} ${OPUS_LIBRARIES})
        return()
    endif()
    # No pkg-config: search for the header at both spellings so a manual
    # install (or -DOPUS_ROOT=<prefix>) still resolves.
    find_path(OPUS_INCLUDE_DIR opus.h
        HINTS ${OPUS_ROOT} ENV OPUS_ROOT
        PATH_SUFFIXES include/opus include
        PATHS /usr/local /opt/homebrew /opt/local /usr
    )
    find_library(OPUS_LIBRARY NAMES opus
        HINTS ${OPUS_ROOT} ENV OPUS_ROOT
        PATH_SUFFIXES lib lib64
        PATHS /usr/local /opt/homebrew /opt/local /usr
    )
    if(NOT OPUS_INCLUDE_DIR OR NOT OPUS_LIBRARY)
        message(FATAL_ERROR
            "libopus not found. Install libopus-dev (Debian/Ubuntu), opus-devel "
            "(Fedora/RHEL), opus (Arch / Homebrew / msys2), or build from source "
            "and set -DOPUS_ROOT=<prefix>.")
    endif()
    target_include_directories(${name} SYSTEM ${scope} ${OPUS_INCLUDE_DIR})
    target_link_libraries(${name} ${scope} ${OPUS_LIBRARY})
endfunction()

if(WIN32)
    set(SATELLITE_RC ${CMAKE_CURRENT_SOURCE_DIR}/satellite.rc)

    configure_file(
        ${CMAKE_CURRENT_SOURCE_DIR}/src/core/version_rc.h.in
        ${CMAKE_CURRENT_BINARY_DIR}/generated/version_rc.h
        @ONLY)

    if(SATELLITE_UIACCESS)
        set(SATELLITE_MANIFEST_UIACCESS true)
    else()
        set(SATELLITE_MANIFEST_UIACCESS false)
    endif()
    set(SATELLITE_MANIFEST ${CMAKE_CURRENT_BINARY_DIR}/generated/satellite.manifest)
    configure_file(
        ${CMAKE_CURRENT_SOURCE_DIR}/satellite.manifest.in
        ${SATELLITE_MANIFEST}
        @ONLY)
    file(READ ${SATELLITE_MANIFEST} SATELLITE_MANIFEST_TEXT)
    string(REGEX MATCHALL "uiAccess=\"[^\"]*\"" SATELLITE_MANIFEST_UIACCESS_ATTRS
        "${SATELLITE_MANIFEST_TEXT}")
    string(FIND "${SATELLITE_MANIFEST_TEXT}" "level=\"asInvoker\"" SATELLITE_MANIFEST_AS_INVOKER)
    if(NOT SATELLITE_MANIFEST_UIACCESS_ATTRS STREQUAL "uiAccess=\"${SATELLITE_MANIFEST_UIACCESS}\""
       OR SATELLITE_MANIFEST_AS_INVOKER EQUAL -1)
        message(FATAL_ERROR
            "${SATELLITE_MANIFEST} must carry exactly one uiAccess=\"${SATELLITE_MANIFEST_UIACCESS}\" "
            "and level=\"asInvoker\" (found: ${SATELLITE_MANIFEST_UIACCESS_ATTRS}); "
            "satellite.manifest.in no longer matches the SATELLITE_UIACCESS switch.")
    endif()
    if(SATELLITE_UIACCESS)
        message(STATUS "satellite: UIAccess requested in the embedded manifest; satellite.exe "
                       "must be Authenticode-signed and installed under Program Files, or "
                       "Windows will not start it")
    endif()
    set_source_files_properties(${SATELLITE_RC} PROPERTIES
        OBJECT_DEPENDS ${SATELLITE_MANIFEST}
        INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}"
    )

    add_executable(satellite WIN32
        ${SATELLITE_CORE_SOURCES}
        ${SATELLITE_SCREEN_CORE_SOURCES}
        ${SATELLITE_NET_SOURCES}
        ${SATELLITE_APP_SOURCES}
        ${SATELLITE_ADAPTER_SOURCES}
        ${SATELLITE_WIN_SOURCES}
        ${SATELLITE_RC}
    )

    # Platform headers (crypto.h, config.h, vigem.h, tray.h, globals.h) are
    # resolved via bare includes; add the windows platform dir to the search
    # path so net/*.cpp and adapters/*.cpp stay OS-agnostic.
    target_include_directories(satellite PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/windows
        ${CMAKE_CURRENT_BINARY_DIR}/generated
    )
    # SYSTEM suppresses warnings from inside vendored headers (cpp-httplib uses
    # its own deprecated APIs, which we don't control).
    target_include_directories(satellite SYSTEM PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/lib
        ${CMAKE_CURRENT_SOURCE_DIR}/vigem/include
    )

    target_compile_definitions(satellite PRIVATE
        _WIN32_WINNT=0x0A00
        CPPHTTPLIB_NO_EXCEPTIONS
        CPPHTTPLIB_OPENSSL_SUPPORT
    )

    # libsodium is resolved per-toolchain after the system-library list below:
    # the vendored MinGW archive for GCC, or vcpkg for MSVC (see the if(MINGW)
    # block further down).

    target_link_libraries(satellite PRIVATE
        setupapi
        ws2_32
        iphlpapi
        shell32
        ole32
        oleaut32
        # CM_Get_DevNode_PropertyW, for walking an audio endpoint's PnP parent
        # chain: setupapi forwards CM_Locate_DevNodeW but not the property API.
        cfgmgr32
        version
        # WinRT: RoActivateInstance / RoGetActivationFactory + HSTRING for the
        # actionable pairing toast (src/platform/windows/toast.cpp).
        runtimeobject
        advapi32
        bcrypt
        crypt32
        winmm
        # MMCSS (AvSetMmThreadCharacteristics) for the low-latency receiver thread.
        avrt
        # OTA updater: WinHTTP (HTTPS to api.github.com).
        winhttp
        # Authenticode signature check on OTA-downloaded installer.
        wintrust
        # IPropertyStore + PKEY_AppUserModel_ID for jump-list user tasks.
        propsys
        # TaskDialogIndirect / modern common controls.
        comctl32
        comdlg32
        # MiniDumpWriteDump for the crash filter.
        dbghelp
        # In-library GUID + PROPERTYKEY definitions (FOLDERID_*,
        # CLSID_ShellLink, PKEY_Title, etc.). Without -luuid the
        # KnownFolders/ShObjIdl headers' extern consts are unresolved.
        uuid
        # InitPropVariantFromString is an inline wrapper around SHStrDupW
        # (shlwapi). Missing this lib causes ld to fail silently.
        shlwapi
    )
    satellite_link_win_picture(satellite)

    # OpenSSL: the client API server speaks HTTPS (cpp-httplib SSLServer).
    # Provide via vcpkg, or set -DOPENSSL_ROOT_DIR=<prefix>.
    find_package(OpenSSL REQUIRED)
    target_link_libraries(satellite PRIVATE OpenSSL::SSL OpenSSL::Crypto)

    # libsodium: MinGW links the vendored prebuilt static archive; MSVC pulls an
    # ABI-matching static build from vcpkg (x64-windows-static → /MT, matching
    # MSVC_RUNTIME_LIBRARY below). The vcpkg path is what makes the hardened MSVC
    # build (CFG/CET) achievable without re-vendoring libsodium for MSVC by hand.
    if(MINGW)
        target_include_directories(satellite SYSTEM PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/lib/libsodium/libsodium-win64/include)
        target_link_directories(satellite PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/lib/libsodium/libsodium-win64/lib)
        target_link_libraries(satellite PRIVATE sodium)
    else()
        find_package(unofficial-sodium CONFIG REQUIRED)
        target_link_libraries(satellite PRIVATE unofficial-sodium::sodium)
    endif()

    satellite_link_opus(satellite)

    # Exploit-mitigation flags. CMake is the single source of truth for the
    # build (build-satellite.bat just drives CMake), so these apply to every
    # Windows build path.
    if(MINGW)
        target_compile_options(satellite PRIVATE
            -Wall -Wextra
            -fstack-protector-strong
            $<$<NOT:$<CONFIG:Debug>>:-D_FORTIFY_SOURCE=2>
            -Wformat -Wformat-security
        )
        target_link_options(satellite PRIVATE
            -static -mwindows
            -Wl,--dynamicbase
            -Wl,--high-entropy-va
            -Wl,--nxcompat
            -Wl,--disable-auto-image-base
        )
    elseif(MSVC)
        target_compile_options(satellite PRIVATE
            /W4 /permissive-
            /GS                # stack-buffer security check
            /guard:cf          # Control Flow Guard
            /Qspectre          # Spectre v1 mitigations
            /sdl               # Security Development Lifecycle checks
        )
        target_link_options(satellite PRIVATE
            /DYNAMICBASE
            /HIGHENTROPYVA
            /NXCOMPAT
            /GUARD:CF
            /CETCOMPAT         # Win11 hardware shadow stack
            # satellite.rc already embeds satellite.manifest as RT_MANIFEST id 1
            # (windres consumes the same source). MSVC's linker embeds its own
            # manifest by default, which collides (CVT1100 "duplicate resource").
            # Suppress the linker copy so the .rc stays the single manifest source.
            /MANIFEST:NO
        )
        set_target_properties(satellite PROPERTIES
            LINK_FLAGS "/SUBSYSTEM:WINDOWS"
        )
    endif()

    # Drop satellite.exe at the source root for BOTH single-config (MinGW
    # Makefiles / Ninja) and multi-config (Visual Studio) generators. The
    # per-config properties stop VS from nesting the binary under Release/, so
    # installer.iss and release.yml find it at the same path under either
    # toolchain.
    set_target_properties(satellite PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        RUNTIME_OUTPUT_DIRECTORY_RELEASE ${CMAKE_CURRENT_SOURCE_DIR}
        RUNTIME_OUTPUT_DIRECTORY_DEBUG ${CMAKE_CURRENT_SOURCE_DIR}
    )

elseif(APPLE)
    enable_language(OBJCXX)

    add_executable(satellite MACOSX_BUNDLE
        ${SATELLITE_CORE_SOURCES}
        ${SATELLITE_SCREEN_CORE_SOURCES}
        ${SATELLITE_NET_SOURCES}
        ${SATELLITE_APP_SOURCES}
        ${SATELLITE_ADAPTER_SOURCES}
        ${SATELLITE_MAC_SOURCES}
    )
    # Ahead of what both use (sodium, opus, OpenSSL, satellite_platform_sys): behind them it
    # would bring each a second time, and Apple's ld warns about a library it meets twice.
    target_link_libraries(satellite PRIVATE satellite_gamestream)
    # The Objective-C++ sources are written for ARC (block captures, no manual
    # retain/release), and CMake compiles OBJCXX without it unless told. Without
    # ARC the updater's completion handler stored reply pointers that were
    # released before the worker thread woke from its semaphore: objc_msgSend
    # on a freed object, 31 s after launch, at the first update check.
    set_source_files_properties(
        src/platform/macos/main.mm
        src/platform/macos/login_item.mm
        src/platform/macos/config.mm
        src/platform/macos/tray.mm
        src/platform/macos/updater_adapter.mm
        src/platform/macos/mac_clipboard_bridge.mm
        src/platform/macos/screen/mac_apps_port.mm
        src/platform/macos/screen/mac_display_topology.mm
        src/platform/macos/screen/mac_picture_port.mm
        src/platform/macos/screen/mac_screen_host.mm
        src/platform/macos/screen/mac_sound_port.mm
        src/platform/macos/screen/mac_vdisplay.mm
        src/platform/macos/screen/mac_virtual_display_pool.mm
        src/platform/macos/screen/mac_display_capture_hub.mm
        src/platform/macos/screen/mac_encode_pipeline.mm
        PROPERTIES COMPILE_OPTIONS "-fobjc-arc"
    )

    target_include_directories(satellite PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/macos
        ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/posix
    )
    # SYSTEM suppresses upstream deprecation warnings from cpp-httplib.
    target_include_directories(satellite SYSTEM PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/lib
    )

    target_compile_definitions(satellite PRIVATE
        CPPHTTPLIB_NO_EXCEPTIONS
        CPPHTTPLIB_OPENSSL_SUPPORT
    )

    # libsodium: prefer pkg-config (Homebrew / MacPorts), fall back to a plain
    # find_path / find_library search so builds work without pkg-config as long
    # as sodium.h and libsodium are reachable (e.g. /usr/local from a manual
    # `make install`, or a SODIUM_ROOT override).
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(SODIUM QUIET libsodium)
    endif()
    if(SODIUM_FOUND)
        target_include_directories(satellite PRIVATE ${SODIUM_INCLUDE_DIRS})
        target_link_directories(satellite PRIVATE ${SODIUM_LIBRARY_DIRS})
        target_link_libraries(satellite PRIVATE ${SODIUM_LIBRARIES})
    else()
        find_path(SODIUM_INCLUDE_DIR sodium.h
            HINTS ${SODIUM_ROOT} ENV SODIUM_ROOT
            PATH_SUFFIXES include
            PATHS /usr/local /opt/homebrew /opt/local /usr
        )
        find_library(SODIUM_LIBRARY NAMES sodium
            HINTS ${SODIUM_ROOT} ENV SODIUM_ROOT
            PATH_SUFFIXES lib
            PATHS /usr/local /opt/homebrew /opt/local /usr
        )
        if(NOT SODIUM_INCLUDE_DIR OR NOT SODIUM_LIBRARY)
            message(FATAL_ERROR
                "libsodium not found. Install via `brew install libsodium`, "
                "`port install libsodium`, or build from source and set "
                "-DSODIUM_ROOT=<prefix>.")
        endif()
        target_include_directories(satellite PRIVATE ${SODIUM_INCLUDE_DIR})
        target_link_libraries(satellite PRIVATE ${SODIUM_LIBRARY})
    endif()

    # OpenSSL: the client API server speaks HTTPS (cpp-httplib SSLServer).
    # Apple ships no OpenSSL development headers; use the Homebrew keg.
    if(NOT OPENSSL_ROOT_DIR)
        execute_process(COMMAND brew --prefix openssl@3
            OUTPUT_VARIABLE BREW_OPENSSL OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
        if(BREW_OPENSSL)
            set(OPENSSL_ROOT_DIR "${BREW_OPENSSL}")
        endif()
    endif()
    find_package(OpenSSL REQUIRED)
    target_link_libraries(satellite PRIVATE OpenSSL::SSL OpenSSL::Crypto)

    satellite_link_opus(satellite)

    target_link_libraries(satellite PRIVATE
        "-framework AppKit"
        "-framework Foundation"
        # Login item registration (src/platform/macos/login_item.mm):
        # SMAppService.mainApp for signed .app bundles on macOS 13+.
        "-framework ServiceManagement"
        "-framework Security"
        # Pairing-request banners (src/platform/macos/tray.mm): the
        # UNUserNotificationCenter API, which needs the bundle identifier the
        # MACOSX_BUNDLE properties below give the .app.
        "-framework UserNotifications"
        # Virtual-DS4 backend: IOHIDUserDevice + CF property dictionaries.
        "-framework IOKit"
        "-framework CoreFoundation"
        # Screen capture, hardware video encoding, and CoreAudio process tap.
        "-framework ScreenCaptureKit"
        "-framework VideoToolbox"
        "-framework CoreMedia"
        "-framework CoreVideo"
        "-framework CoreAudio"
        "-framework AudioToolbox"
        "-framework CoreGraphics"
        "-framework ApplicationServices"
    )

    target_compile_options(satellite PRIVATE -Wall -Wextra)

    # Keep the MACOSX_BUNDLE wrapper but drop the .app next to the source tree,
    # matching the Windows build's output convention.
    set_target_properties(satellite PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/packaging/macos/Info.plist.in"
        MACOSX_BUNDLE_BUNDLE_NAME "Satellite"
        MACOSX_BUNDLE_GUI_IDENTIFIER "com.tinkernorth.satellite"
        MACOSX_BUNDLE_BUNDLE_VERSION "${SATELLITE_VERSION}"
        MACOSX_BUNDLE_SHORT_VERSION_STRING "${SATELLITE_VERSION}"
        MACOSX_BUNDLE_COPYRIGHT "Copyright (c) 2026 TinkerNorth"
    )

    # Copy the web UI into the .app so the server can serve it from
    # <bundle>/Contents/Resources/web.
    add_custom_command(TARGET satellite POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E rm -rf
            "$<TARGET_BUNDLE_CONTENT_DIR:satellite>/Resources/web"
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/web"
            "$<TARGET_BUNDLE_CONTENT_DIR:satellite>/Resources/web"
        COMMENT "Staging web/ into the .app bundle"
    )

elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(satellite
        ${SATELLITE_CORE_SOURCES}
        ${SATELLITE_SCREEN_CORE_SOURCES}
        ${SATELLITE_NET_SOURCES}
        ${SATELLITE_APP_SOURCES}
        ${SATELLITE_ADAPTER_SOURCES}
        ${SATELLITE_LINUX_SOURCES}
    )

    target_include_directories(satellite PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/linux
        ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/posix
    )
    # SYSTEM suppresses upstream deprecation warnings from cpp-httplib.
    target_include_directories(satellite SYSTEM PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/lib
    )

    target_compile_definitions(satellite PRIVATE
        CPPHTTPLIB_NO_EXCEPTIONS
        CPPHTTPLIB_OPENSSL_SUPPORT
    )

    # The package this build is made for, so the updater names the right
    # upgrade command without reading a package manager's database (lintian
    # uses-dpkg-database-directly). scripts/build-deb.sh and build-rpm.sh set
    # it; every other build leaves it empty.
    set(SATELLITE_PACKAGE_FORMAT "" CACHE STRING
        "deb or rpm: the native package this Linux build is for (empty: none)")
    if(NOT SATELLITE_PACKAGE_FORMAT MATCHES "^(|deb|rpm)$")
        message(FATAL_ERROR "SATELLITE_PACKAGE_FORMAT is '${SATELLITE_PACKAGE_FORMAT}'; use deb, rpm or nothing")
    endif()
    target_compile_definitions(satellite PRIVATE
        SATELLITE_PACKAGE_FORMAT="${SATELLITE_PACKAGE_FORMAT}"
    )

    # libsodium: resolved via pkg-config (every distro ships libsodium-dev /
    # libsodium-devel with a .pc file). Fall back to a find_library search if
    # pkg-config is absent (e.g. bespoke build with -DSODIUM_ROOT=<prefix>).
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(SODIUM QUIET libsodium)
    endif()
    if(SODIUM_FOUND)
        target_include_directories(satellite PRIVATE ${SODIUM_INCLUDE_DIRS})
        target_link_directories(satellite PRIVATE ${SODIUM_LIBRARY_DIRS})
        target_link_libraries(satellite PRIVATE ${SODIUM_LIBRARIES})
    else()
        find_path(SODIUM_INCLUDE_DIR sodium.h
            HINTS ${SODIUM_ROOT} ENV SODIUM_ROOT
            PATH_SUFFIXES include
            PATHS /usr/local /usr
        )
        find_library(SODIUM_LIBRARY NAMES sodium
            HINTS ${SODIUM_ROOT} ENV SODIUM_ROOT
            PATH_SUFFIXES lib lib64
            PATHS /usr/local /usr
        )
        if(NOT SODIUM_INCLUDE_DIR OR NOT SODIUM_LIBRARY)
            message(FATAL_ERROR
                "libsodium not found. Install libsodium-dev (Debian/Ubuntu), "
                "libsodium-devel (Fedora/RHEL), libsodium (Arch), or build "
                "from source and set -DSODIUM_ROOT=<prefix>.")
        endif()
        target_include_directories(satellite PRIVATE ${SODIUM_INCLUDE_DIR})
        target_link_libraries(satellite PRIVATE ${SODIUM_LIBRARY})
    endif()

    # OpenSSL: the client API server speaks HTTPS (cpp-httplib SSLServer).
    find_package(OpenSSL REQUIRED)
    target_link_libraries(satellite PRIVATE OpenSSL::SSL OpenSSL::Crypto)

    satellite_link_opus(satellite)

    find_package(Threads REQUIRED)
    target_link_libraries(satellite PRIVATE Threads::Threads ${CMAKE_DL_LIBS})

    # libcurl for the OTA updater (HTTPS to api.github.com + asset CDN).
    # Universally present on desktop distros; we link it directly rather
    # than dlopen'ing because the updater is now a first-class feature.
    #   Debian/Ubuntu: libcurl4-openssl-dev
    #   Fedora/RHEL:   libcurl-devel
    #   Arch:          curl
    if(PkgConfig_FOUND)
        pkg_check_modules(CURL REQUIRED libcurl)
        target_include_directories(satellite PRIVATE ${CURL_INCLUDE_DIRS})
        target_link_directories(satellite PRIVATE ${CURL_LIBRARY_DIRS})
        target_link_libraries(satellite PRIVATE ${CURL_LIBRARIES})
    else()
        find_package(CURL REQUIRED)
        target_link_libraries(satellite PRIVATE CURL::libcurl)
    endif()

    # Status-tray icon via libayatana-appindicator (StatusNotifierItem over
    # D-Bus, plus GTK3 for the menu widgets). Optional: when disabled via
    # -DSATELLITE_ENABLE_TRAY=OFF or when the dev headers are absent the binary
    # is built headless and just runs a sigwait loop.
    # Debian/Ubuntu: libayatana-appindicator3-dev
    # Fedora/RHEL:   libayatana-appindicator-gtk3-devel
    # Arch:          libayatana-appindicator
    option(SATELLITE_ENABLE_TRAY
        "Enable Linux system tray icon (libayatana-appindicator + GTK3)" ON)
    if(NOT SATELLITE_ENABLE_TRAY)
        message(STATUS "satellite: tray disabled (-DSATELLITE_ENABLE_TRAY=OFF); "
                       "building headless (no tray icon).")
    elseif(PkgConfig_FOUND)
        pkg_check_modules(APPINDICATOR QUIET ayatana-appindicator3-0.1)
        if(NOT APPINDICATOR_FOUND)
            pkg_check_modules(APPINDICATOR QUIET appindicator3-0.1)
        endif()
        if(APPINDICATOR_FOUND)
            pkg_check_modules(GTK3 REQUIRED gtk+-3.0)
            target_compile_definitions(satellite PRIVATE SATELLITE_HAS_TRAY=1)
            target_sources(satellite PRIVATE src/platform/linux/tray_indicator.cpp)
            target_include_directories(satellite PRIVATE
                ${APPINDICATOR_INCLUDE_DIRS} ${GTK3_INCLUDE_DIRS})
            target_link_directories(satellite PRIVATE
                ${APPINDICATOR_LIBRARY_DIRS} ${GTK3_LIBRARY_DIRS})
            target_link_libraries(satellite PRIVATE
                ${APPINDICATOR_LIBRARIES} ${GTK3_LIBRARIES})
            message(STATUS "satellite: tray icon enabled (libayatana-appindicator + GTK3).")
            # libnotify (optional) drives the native reverse-pairing prompt with
            # Accept/Reject actions. Absent → the prompt falls back to the web
            # dashboard. Debian/Ubuntu: libnotify-dev; Fedora: libnotify-devel;
            # Arch: libnotify.
            pkg_check_modules(LIBNOTIFY QUIET libnotify)
            if(LIBNOTIFY_FOUND)
                target_compile_definitions(satellite PRIVATE SATELLITE_HAS_LIBNOTIFY=1)
                target_include_directories(satellite PRIVATE ${LIBNOTIFY_INCLUDE_DIRS})
                target_link_directories(satellite PRIVATE ${LIBNOTIFY_LIBRARY_DIRS})
                target_link_libraries(satellite PRIVATE ${LIBNOTIFY_LIBRARIES})
                message(STATUS "satellite: native pairing notifications enabled (libnotify).")
            else()
                message(STATUS "satellite: libnotify not found; reverse-pairing prompts use "
                               "the web dashboard only.")
            endif()
        else()
            message(STATUS "satellite: libayatana-appindicator not found; "
                           "building headless (no tray icon).")
        endif()
    else()
        message(STATUS "satellite: pkg-config missing; building headless (no tray icon).")
    endif()

    target_compile_options(satellite PRIVATE -Wall -Wextra)

    set_target_properties(satellite PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    )

    # Install rules (drives `make install` and CPack DEB staging).
    include(GNUInstallDirs)
    set(SATELLITE_PKG_DIR  "${CMAKE_CURRENT_SOURCE_DIR}/packaging/debian")

    # ON for Snap/Flatpak builds: skips the udev rule and modules-load.d
    # entry, which are inert inside a sandbox prefix. Native .deb/.rpm/AUR
    # builds leave this OFF so their postinst can wire up /dev/uinput.
    option(SATELLITE_SANDBOXED
           "Skip host-level udev/modules-load install (Snap/Flatpak builds)" OFF)

    install(TARGETS satellite RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    install(DIRECTORY web/  DESTINATION ${CMAKE_INSTALL_DATADIR}/satellite/web)
    install(FILES   ${SATELLITE_PKG_DIR}/satellite.desktop
            DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
    # AppStream metainfo drives GNOME Software / KDE Discover / App Center
    # listings. Basename must equal the component <id> inside the file, so
    # never RENAME it here.
    install(FILES   ${CMAKE_CURRENT_SOURCE_DIR}/packaging/io.github.tinkernorth.satellite.metainfo.xml
            DESTINATION ${CMAKE_INSTALL_DATADIR}/metainfo)
    install(FILES   web/icon.png
            DESTINATION ${CMAKE_INSTALL_DATADIR}/pixmaps RENAME satellite.png)
    # Snap and Flatpak builds must not stage host-level udev/modules-load
    # files: they land inside the sandbox prefix where neither udev nor
    # systemd ever reads them, so they are dead weight that also confuses
    # packaging linters. The host rule stays the user's responsibility on
    # those channels -- see docs/PACKAGING.md.
    if(NOT SATELLITE_SANDBOXED)
        install(FILES   ${SATELLITE_PKG_DIR}/70-satellite-uinput.rules
                DESTINATION lib/udev/rules.d)
        install(FILES   ${SATELLITE_PKG_DIR}/satellite-modules.conf
                DESTINATION lib/modules-load.d RENAME satellite.conf)
        # Where dh_lintian puts a package's overrides. The one tag it overrides
        # is held to that one line by scripts/check-package.sh.
        if(SATELLITE_PACKAGE_FORMAT STREQUAL "deb")
            install(FILES   ${SATELLITE_PKG_DIR}/satellite.lintian-overrides
                    DESTINATION ${CMAKE_INSTALL_DATADIR}/lintian/overrides
                    RENAME satellite)
        endif()
    endif()
    install(FILES   ${SATELLITE_PKG_DIR}/copyright
            DESTINATION ${CMAKE_INSTALL_DOCDIR})

    # CPack: build .deb (DEB generator) and/or .rpm (RPM generator).
    # Debian/Ubuntu host: `cpack -G DEB` (needs dpkg-dev for shlibdeps).
    # Any Linux host: `cpack -G RPM` (needs rpmbuild). Ubuntu's rpm package
    # ships rpmbuild too, so the release workflow builds both from one job.
    # lintian errors on a package without /usr/share/doc/<pkg>/changelog.gz
    # and parses that file as a DEBIAN changelog, so generate the Debian-shaped
    # one and point it at CHANGELOG.md. -n and the fixed date keep two builds
    # of the same source byte-identical. Same mechanism as dish-linux.
    find_program(SATELLITE_GZIP gzip)
    if(SATELLITE_GZIP)
        file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/packaging-src/changelog"
"satellite (${SATELLITE_VERSION}) unstable; urgency=medium

  * Release ${SATELLITE_VERSION}. See
    https://github.com/TinkerNorth/satellite/blob/main/CHANGELOG.md

 -- TinkerNorth <security@tinkernorth.com>  Thu, 01 Jan 2026 00:00:00 +0000
")
        set(_changelog_gz "${CMAKE_CURRENT_BINARY_DIR}/packaging-gz/changelog.gz")
        add_custom_command(
            OUTPUT "${_changelog_gz}"
            COMMAND ${CMAKE_COMMAND} -E make_directory
                    "${CMAKE_CURRENT_BINARY_DIR}/packaging-gz"
            COMMAND ${SATELLITE_GZIP} -9nc
                    "${CMAKE_CURRENT_BINARY_DIR}/packaging-src/changelog"
                    > "${_changelog_gz}"
            DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/packaging-src/changelog"
            VERBATIM)
        add_custom_target(satellite_gz_changelog ALL DEPENDS "${_changelog_gz}")
        install(FILES "${_changelog_gz}" DESTINATION "${CMAKE_INSTALL_DOCDIR}")
        # The manual page every packaged command carries (lintian
        # no-manual-page), compressed the same reproducible way.
        set(_manpage_gz "${CMAKE_CURRENT_BINARY_DIR}/packaging-gz/satellite.1.gz")
        add_custom_command(
            OUTPUT "${_manpage_gz}"
            COMMAND ${CMAKE_COMMAND} -E make_directory
                    "${CMAKE_CURRENT_BINARY_DIR}/packaging-gz"
            COMMAND ${SATELLITE_GZIP} -9nc "${SATELLITE_PKG_DIR}/satellite.1"
                    > "${_manpage_gz}"
            DEPENDS "${SATELLITE_PKG_DIR}/satellite.1"
            VERBATIM)
        add_custom_target(satellite_gz_manpage ALL DEPENDS "${_manpage_gz}")
        install(FILES "${_manpage_gz}" DESTINATION "${CMAKE_INSTALL_MANDIR}/man1")
    endif()

    set(CPACK_GENERATOR "DEB;RPM")
    set(SATELLITE_RPM_DIR "${CMAKE_CURRENT_SOURCE_DIR}/packaging/rpm")
    set(CPACK_PACKAGE_NAME                  "satellite")
    set(CPACK_PACKAGE_VERSION               "${SATELLITE_VERSION}")
    set(CPACK_PACKAGE_VENDOR                "TinkerNorth")
    set(CPACK_PACKAGE_DESCRIPTION_SUMMARY   "Low-latency Xbox controller forwarding over the network")
    set(CPACK_PACKAGE_HOMEPAGE_URL          "https://github.com/TinkerNorth/satellite")
    set(CPACK_PACKAGE_CONTACT               "TinkerNorth <security@tinkernorth.com>")
    set(CPACK_RESOURCE_FILE_LICENSE         "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE")
    set(CPACK_PACKAGE_DESCRIPTION
        "Captures physical Xbox controller input on one machine and injects\n it as a virtual Xbox 360 controller on another via /dev/uinput.\n Includes a system-tray icon and a web UI at http://localhost:9877\n for pairing, configuration, and status.")

    # lintian rejects a URL where the Maintainer field wants an email.
    set(CPACK_DEBIAN_PACKAGE_MAINTAINER     "TinkerNorth <security@tinkernorth.com>")
    # utils, not games: lintian errors on a games section with no game inside.
    set(CPACK_DEBIAN_PACKAGE_SECTION        "utils")
    set(CPACK_DEBIAN_PACKAGE_PRIORITY       "optional")
    set(CPACK_DEBIAN_PACKAGE_HOMEPAGE       "${CPACK_PACKAGE_HOMEPAGE_URL}")
    set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS      ON)
    # lintian errors on an unstripped /usr/bin/satellite; nothing ships debug
    # symbols anyway.
    set(CPACK_STRIP_FILES                   YES)

    set(CPACK_DEBIAN_PACKAGE_CONTROL_EXTRA
        "${SATELLITE_PKG_DIR}/postinst;${SATELLITE_PKG_DIR}/postrm")
    # The maintainer scripts get Debian's 0755 whatever mode the checkout
    # gave them (a container's umask left them 0775, which lintian rejects).
    set(CPACK_DEBIAN_PACKAGE_CONTROL_STRICT_PERMISSION TRUE)

    set(CPACK_DEBIAN_FILE_NAME              DEB-DEFAULT)

    # CPack/RPM autoreq picks up shared-library dependencies from the binary, so
    # we don't enumerate them. Group mirrors the .deb's utils section.
    # Architecture is auto-derived from CPACK_RPM_PACKAGE_ARCHITECTURE / uname -m.
    set(CPACK_RPM_PACKAGE_NAME              "satellite")
    set(CPACK_RPM_PACKAGE_LICENSE           "LGPLv3+")
    set(CPACK_RPM_PACKAGE_GROUP             "Applications/System")
    set(CPACK_RPM_PACKAGE_URL               "${CPACK_PACKAGE_HOMEPAGE_URL}")
    set(CPACK_RPM_PACKAGE_VENDOR            "TinkerNorth")
    set(CPACK_RPM_PACKAGE_SUMMARY           "${CPACK_PACKAGE_DESCRIPTION_SUMMARY}")
    set(CPACK_RPM_PACKAGE_DESCRIPTION       "${CPACK_PACKAGE_DESCRIPTION}")
    set(CPACK_RPM_PACKAGE_AUTOREQ           ON)
    # Scriptlets match the Debian postinst / postrm (udev reload, modprobe
    # uinput, best-effort input-group membership).
    set(CPACK_RPM_POST_INSTALL_SCRIPT_FILE
        "${SATELLITE_RPM_DIR}/postinst.sh")
    set(CPACK_RPM_POST_UNINSTALL_SCRIPT_FILE
        "${SATELLITE_RPM_DIR}/postuninst.sh")
    # Carve out files that overlap system-managed dirs, otherwise rpmbuild
    # refuses to claim ownership.
    set(CPACK_RPM_EXCLUDE_FROM_AUTO_FILELIST_ADDITION
        "/lib/udev"
        "/lib/udev/rules.d"
        "/lib/modules-load.d"
        "/usr/share/applications"
        "/usr/share/metainfo"
        "/usr/share/pixmaps"
        "/usr/share/satellite")
    set(CPACK_RPM_FILE_NAME                 RPM-DEFAULT)

    include(CPack)

else()
    message(STATUS "satellite: unsupported platform; configuring tests only.")
endif()

# Link-Time Optimization (IPO/LTO) for the shipped binary.
# Cross-TU inlining across the hot path (receiver → session_service →
# vigem_adapter → vigem). check_ipo_supported gates it so a toolchain that can't
# do LTO degrades gracefully instead of failing configure. Release-only: the
# test executables stay non-LTO for fast, debuggable builds. MSVC maps this to
# /GL + /LTCG (which also strengthens /guard:cf); GCC/Clang to -flto.
if(TARGET satellite)
    target_link_libraries(satellite PRIVATE satellite_platform_sys)
    target_compile_definitions(satellite PRIVATE
        SATELLITE_VERSION_RESOLVED="${SATELLITE_VERSION_DISPLAY}")

    # Crash reporting identity. Only the shipped binary carries these; the test
    # targets compile core/crash_reporting.cpp against the header's fallbacks,
    # which resolve to an empty DSN and so can never transmit from a test run.
    target_compile_definitions(satellite PRIVATE
        SATELLITE_SENTRY_DSN="${SATELLITE_SENTRY_DSN}"
        SATELLITE_SENTRY_ENVIRONMENT="${SATELLITE_SENTRY_ENVIRONMENT}"
        SATELLITE_SENTRY_RELEASE="satellite@${SATELLITE_VERSION_DISPLAY}")
    if(sentry_FOUND)
        target_compile_definitions(satellite PRIVATE SATELLITE_HAS_SENTRY=1)
        target_link_libraries(satellite PRIVATE sentry::sentry)
        # Debug information for the symbol upload in release.yml. The .deb,
        # the .rpm and the AppImage strip on packaging and the installer never
        # picks up a .pdb, so nothing shipped carries it.
        if(MSVC)
            target_compile_options(satellite PRIVATE /Z7)
            target_link_options(satellite PRIVATE /DEBUG:FULL /OPT:REF /OPT:ICF)
        else()
            target_compile_options(satellite PRIVATE -g)
        endif()
    endif()
    if(sentry_FOUND AND WIN32)
        # The vcpkg port builds sentry-native with the crashpad backend, whose
        # handler is a separate process kept under the port's tools directory.
        # Without it satellite starts, runs, and captures nothing, so it is
        # staged beside satellite.exe and the installer ships it.
        find_program(SATELLITE_CRASHPAD_HANDLER
            NAMES crashpad_handler
            HINTS "${sentry_DIR}/../../tools/sentry-native"
            NO_DEFAULT_PATH)
        if(NOT SATELLITE_CRASHPAD_HANDLER)
            message(FATAL_ERROR
                "sentry-native was found but crashpad_handler was not, so crashes "
                "would never be captured. Expected it under the Sentry package's "
                "tools/sentry-native.")
        endif()
        add_custom_command(TARGET satellite POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${SATELLITE_CRASHPAD_HANDLER}" "$<TARGET_FILE_DIR:satellite>"
            COMMENT "Staging crashpad_handler beside satellite.exe")
        find_file(SATELLITE_CRASHPAD_WER
            NAMES crashpad_wer.dll
            HINTS "${sentry_DIR}/../../bin" "${sentry_DIR}/../../tools/sentry-native"
            NO_DEFAULT_PATH)
        if(SATELLITE_CRASHPAD_WER)
            get_target_property(SATELLITE_SENTRY_TYPE sentry::sentry TYPE)
            get_target_property(SATELLITE_SENTRY_LIBRARY sentry::sentry IMPORTED_LOCATION_RELEASE)
            if(SATELLITE_SENTRY_TYPE STREQUAL "STATIC_LIBRARY" AND SATELLITE_SENTRY_LIBRARY)
                file(STRINGS "${SATELLITE_SENTRY_LIBRARY}" SATELLITE_SENTRY_REGISTERS_WER
                    REGEX "RegisterWerModule@CrashpadClient" LIMIT_COUNT 1)
                if(NOT SATELLITE_SENTRY_REGISTERS_WER)
                    message(FATAL_ERROR
                        "crashpad_wer.dll was found but sentry-native never registers it "
                        "with Windows Error Reporting, so a fast-fail crash (stack cookie, "
                        "CFG, CET) would never reach Sentry. The overlay port's "
                        "fix-wer-define.patch must define SENTRY_TRANSPORT_CRASHPAD_USE_WER "
                        "for the sentry target.")
                endif()
            endif()
            add_custom_command(TARGET satellite POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${SATELLITE_CRASHPAD_WER}" "$<TARGET_FILE_DIR:satellite>"
                COMMENT "Staging crashpad_wer.dll beside satellite.exe")
        elseif(NOT SATELLITE_SENTRY_DSN STREQUAL "")
            message(FATAL_ERROR
                "sentry-native was found but crashpad_wer.dll was not, so a fast-fail "
                "crash (stack cookie, CFG, CET, abort) would never reach Sentry. The "
                "overlay port under vcpkg/ports builds it for the static triplet.")
        else()
            message(STATUS "satellite: crashpad_wer.dll not found; fast-fail crashes "
                           "stay with Windows Error Reporting only")
        endif()
    endif()

    option(SATELLITE_ENABLE_IPO "Enable Link-Time Optimization (IPO/LTO) for Release builds" ON)
    if(SATELLITE_ENABLE_IPO)
        include(CheckIPOSupported)
        check_ipo_supported(RESULT SATELLITE_IPO_OK OUTPUT SATELLITE_IPO_MSG LANGUAGES CXX)
    else()
        set(SATELLITE_IPO_OK FALSE)
        set(SATELLITE_IPO_MSG "disabled via -DSATELLITE_ENABLE_IPO=OFF")
    endif()
    if(SATELLITE_IPO_OK)
        if(MINGW AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            # CMake's GNU IPO flag is -flto=auto, which sizes the LTRANS stage
            # from sched_getaffinity and drives it through a program it finds
            # as `make`. MinGW has neither: the count comes out as one job, and
            # no MinGW prefix ships a `make` (MSYS2 ships mingw32-make), so
            # lto-wrapper falls back to serial compilation and warns at every
            # link. The option set itself is replaced, because lto-wrapper
            # keeps `auto` once it has seen it and a later -flto=N would not
            # win: the count is taken here, and the link runs with MAKE
            # pointing at the make that is there.
            cmake_host_system_information(RESULT SATELLITE_LTO_JOBS QUERY NUMBER_OF_LOGICAL_CORES)
            if(NOT SATELLITE_LTO_JOBS GREATER 1)
                set(SATELLITE_LTO_JOBS 2)
            endif()
            find_program(SATELLITE_LTO_MAKE NAMES mingw32-make make)
            if(NOT SATELLITE_LTO_MAKE)
                message(FATAL_ERROR
                    "satellite: the Release link needs a make program for GCC's "
                    "parallel LTO (pacman -S mingw-w64-x86_64-make).")
            endif()
            set(CMAKE_CXX_COMPILE_OPTIONS_IPO -flto=${SATELLITE_LTO_JOBS} -fno-fat-lto-objects)
            set_target_properties(satellite PROPERTIES
                CXX_LINKER_LAUNCHER "${CMAKE_COMMAND};-E;env;MAKE=${SATELLITE_LTO_MAKE}")
        endif()
        set_target_properties(satellite PROPERTIES INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
        if(MSVC)
            # ccache cannot cache MSVC /GL (whole-program optimization) objects;
            # let satellite invoke cl.exe directly while every non-LTCG target
            # still uses the compiler launcher.
            set_target_properties(satellite PROPERTIES CXX_COMPILER_LAUNCHER "")
        endif()
        message(STATUS "satellite: LTO/IPO enabled for Release builds.")
    else()
        message(STATUS "satellite: LTO/IPO unavailable: ${SATELLITE_IPO_MSG}")
    endif()
endif()

# Tests (portable, core-only).
enable_testing()

# What a stuck test says before it is ended (tests/test_watch.h). On its own, so that no
# test includes the system headers it needs.
find_package(Threads REQUIRED)
add_library(satellite_test_watch STATIC tests/test_watch.cpp)
target_link_libraries(satellite_test_watch PUBLIC Threads::Threads ${CMAKE_DL_LIBS})
if(WIN32)
    target_link_libraries(satellite_test_watch PUBLIC dbghelp)
endif()

# What keeps a test program to itself (tests/hermetic.h). The end of this file links it into every
# one.
add_library(satellite_test_hermetic OBJECT tests/hermetic_account.cpp tests/hermetic_desktop.cpp)
target_include_directories(satellite_test_hermetic PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
if(WIN32)
    target_link_libraries(satellite_test_hermetic PUBLIC ws2_32)
endif()
# A sanitizer stands in for the network's calls itself, to learn from them. What its lanes run, the
# others run with this.
if(NOT CMAKE_CXX_FLAGS MATCHES "-fsanitize=")
    target_sources(satellite_test_hermetic PRIVATE tests/hermetic_network.cpp)
endif()

# Every first-party test compiles at the app's warning level on every lane:
# -Wall -Wextra for GCC and clang (Linux and macOS included, not only MinGW),
# /W4 for MSVC. Warnings-as-errors comes from the presets, as for the app. With MSVC it
# has a PDB beside it, for the watch to name functions and lines; /OPT keeps what the
# linker does without /DEBUG.
function(satellite_test_warnings name)
    if(MSVC)
        target_compile_options(${name} PRIVATE /W4 /Z7)
    else()
        target_compile_options(${name} PRIVATE -Wall -Wextra)
    endif()
endfunction()
function(satellite_test_target name)
    satellite_test_warnings(${name})
    if(MSVC)
        target_link_options(${name} PRIVATE /DEBUG:FULL /OPT:REF /OPT:ICF)
    elseif(MINGW)
        target_link_options(${name} PRIVATE -static)
    endif()
    target_link_libraries(${name} PRIVATE satellite_test_watch
        $<$<NOT:$<BOOL:$<TARGET_PROPERTY:SATELLITE_MEASURES_LOCKS>>>:satellite_test_shared>)
endfunction()
# SATELLITE_LOCK_STATS changes every lock, so such a target compiles all it uses itself and
# is not given satellite_test_shared: what it forgets does not link, instead of linking the
# plain locks. Set the definition only here.
function(satellite_measure_locks name)
    target_compile_definitions(${name} PRIVATE SATELLITE_LOCK_STATS)
    set_property(TARGET ${name} PROPERTY SATELLITE_MEASURES_LOCKS ON)
endfunction()
satellite_test_warnings(satellite_test_watch)
satellite_test_warnings(satellite_test_hermetic)

# The real Opus codec rides along (adapters/audio/opus_codec.cpp, from
# satellite_test_shared): the audio suites decode actual encoder output through
# the service rather than asserting against a fake codec that could agree with
# a wrong implementation.
add_executable(test_session_service
    tests/test_session_service.cpp
)
target_include_directories(test_session_service PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
# Enables the backdateForTest / audio test seams (see session_service.h).
target_compile_definitions(test_session_service PRIVATE SATELLITE_BUILD_TESTS)
target_link_libraries(test_session_service PRIVATE satellite_test_session_seams)
satellite_test_target(test_session_service)

add_test(NAME session_service COMMAND test_session_service)

add_executable(test_session_hot_path
    tests/test_session_hot_path.cpp
)
target_include_directories(test_session_hot_path PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_compile_definitions(test_session_hot_path PRIVATE SATELLITE_BUILD_TESTS)
find_package(Threads REQUIRED)
target_link_libraries(test_session_hot_path PRIVATE satellite_test_session_seams)
satellite_test_target(test_session_hot_path)
target_link_libraries(test_session_hot_path PRIVATE Threads::Threads)
add_test(NAME session_hot_path COMMAND test_session_hot_path)

add_executable(test_session_topology
    tests/test_session_topology.cpp
)
target_include_directories(test_session_topology PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_compile_definitions(test_session_topology PRIVATE SATELLITE_BUILD_TESTS)
target_link_libraries(test_session_topology PRIVATE satellite_test_session_seams)
satellite_test_target(test_session_topology)
target_link_libraries(test_session_topology PRIVATE Threads::Threads)
add_test(NAME session_topology COMMAND test_session_topology)

add_executable(test_session_collaborators
    tests/test_session_collaborators.cpp
)
target_include_directories(test_session_collaborators PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_compile_definitions(test_session_collaborators PRIVATE SATELLITE_BUILD_TESTS)
target_link_libraries(test_session_collaborators PRIVATE satellite_test_session_seams)
satellite_test_target(test_session_collaborators)
add_test(NAME session_collaborators COMMAND test_session_collaborators)

# Exercises net/inner_dispatch.cpp: the per-message length guards that reject
# truncated / oversized wire payloads before a decoder reads out of bounds.
# inner_dispatch.cpp is socket-free, so this builds cleanly on every platform.
add_executable(test_receiver
    tests/test_receiver.cpp
)
target_include_directories(test_receiver PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_compile_definitions(test_receiver PRIVATE SATELLITE_BUILD_TESTS)
target_link_libraries(test_receiver PRIVATE satellite_test_session_seams)
satellite_test_target(test_receiver)
target_link_libraries(test_receiver PRIVATE Threads::Threads)
add_test(NAME receiver COMMAND test_receiver)

# INPUT (MSG_GAMEPAD_DATA) and its protocol-4 extended-buttons tail, from the
# decoder through dispatch to the backend, plus the bit table docs/contract.md
# carries too.
add_executable(test_input_report
    tests/test_input_report.cpp
)
target_include_directories(test_input_report PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_compile_definitions(test_input_report PRIVATE
    CONTRACT_MD="${CMAKE_CURRENT_SOURCE_DIR}/docs/contract.md"
)
target_link_libraries(test_input_report PRIVATE satellite_test_session_plain)
satellite_test_target(test_input_report)
add_test(NAME input_report COMMAND test_input_report)

add_executable(test_mdns_protocol
    tests/test_mdns_protocol.cpp
)
target_include_directories(test_mdns_protocol PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
if(NOT TARGET satellite)
    target_sources(test_mdns_protocol PRIVATE src/net/mdns_protocol.cpp)
endif()
satellite_test_target(test_mdns_protocol)
add_test(NAME mdns_protocol COMMAND test_mdns_protocol)

# Exercises net/pairing.cpp: the Path-B (dish shows PIN, operator accepts)
# request lifecycle: submit, poll, PIN-matched accept, single-use key handback,
# deny, and refresh-in-place. Crypto-free, so it builds on every platform
# without libsodium.
add_executable(test_pairing
    tests/test_pairing.cpp
)
target_include_directories(test_pairing PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
satellite_test_target(test_pairing)
add_test(NAME pairing COMMAND test_pairing)

# Each pairs a pure unit (codec / parser / predicate) with its own test binary,
# mirroring the "pure core, separate from I/O" split the app itself uses.
function(satellite_add_pure_test name)
    add_executable(${name} ${ARGN})
    target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    satellite_test_target(${name})
    if(WIN32 AND MINGW)
        target_link_options(${name} PRIVATE -static)
    endif()
    add_test(NAME ${name} COMMAND ${name})
endfunction()

# Links libsodium into a test target, replicating whichever resolution the
# platform uses for the satellite binary: the vendored prebuilt archive on
# MinGW, vcpkg's config package on MSVC, pkg-config (with the find_path /
# find_library fallback) on Linux/macOS. The POSIX branches reuse the
# SODIUM_* variables the satellite block above already resolved.
function(satellite_link_sodium name)
    set(scope PRIVATE)
    if(ARGC GREATER 1)
        set(scope "${ARGV1}")
    endif()
    if(MINGW)
        target_include_directories(${name} SYSTEM ${scope}
            ${CMAKE_CURRENT_SOURCE_DIR}/lib/libsodium/libsodium-win64/include)
        target_link_directories(${name} ${scope}
            ${CMAKE_CURRENT_SOURCE_DIR}/lib/libsodium/libsodium-win64/lib)
        target_link_libraries(${name} ${scope} sodium)
    elseif(MSVC)
        find_package(unofficial-sodium CONFIG REQUIRED)
        target_link_libraries(${name} ${scope} unofficial-sodium::sodium)
    elseif(SODIUM_FOUND)
        target_include_directories(${name} SYSTEM ${scope} ${SODIUM_INCLUDE_DIRS})
        target_link_directories(${name} ${scope} ${SODIUM_LIBRARY_DIRS})
        target_link_libraries(${name} ${scope} ${SODIUM_LIBRARIES})
    elseif(SODIUM_INCLUDE_DIR AND SODIUM_LIBRARY)
        target_include_directories(${name} SYSTEM ${scope} ${SODIUM_INCLUDE_DIR})
        target_link_libraries(${name} ${scope} ${SODIUM_LIBRARY})
    else()
        message(FATAL_ERROR
            "libsodium not resolved for ${name}; install libsodium (dev headers) "
            "or set -DSODIUM_ROOT=<prefix>.")
    endif()
endfunction()

# What the tests share, compiled once for all of them: the core but for the session's
# three, and where there is a libsodium recipe the screen's lane in motion with its
# synthetic ends. Transitive library dependencies are declared PUBLIC so GNU ld on
# Linux and MinGW always places third-party/system libs after every static archive
# that references them, while unreferenced libs stay discarded by the linker. A target
# that has it (satellite_test_target gives it to each) names none of them again: Apple's
# ld warns about a library it meets twice.
set(SATELLITE_TEST_SHARED_SOURCES
    ${SATELLITE_CORE_SOURCES}
    ${SATELLITE_SCREEN_CORE_SOURCES}
    src/net/config_io.cpp
    src/net/pairing.cpp
    src/adapters/crash_adapter.cpp
    src/platform/windows/hidmaestro_wire.cpp
    src/platform/windows/hidmaestro_audio_wire.cpp
    src/platform/windows/audio_default_guard.cpp
)
list(REMOVE_ITEM SATELLITE_TEST_SHARED_SOURCES ${SATELLITE_SESSION_SOURCES})
add_library(satellite_test_shared STATIC ${SATELLITE_TEST_SHARED_SOURCES})
target_include_directories(satellite_test_shared PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
satellite_test_warnings(satellite_test_shared)
if(WIN32 OR APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_sources(satellite_test_shared PRIVATE
        ${SATELLITE_SCREEN_LANE_SOURCES}
        ${SATELLITE_SCREEN_ADAPTER_SOURCES}
        src/net/receive_wake.cpp
        src/net/media_crypto.cpp
        src/net/session_crypto.cpp
        src/adapters/audio/opus_codec.cpp
        src/adapters/screen/gf_kernel.cpp
        src/adapters/controller_db_adapter.cpp
        src/adapters/client_adapter.cpp
        src/app/audio_settings.cpp
        src/app/screen_settings.cpp
    )
    satellite_use_platform_headers(satellite_test_shared)
    satellite_link_opus(satellite_test_shared PUBLIC)
    satellite_link_sodium(satellite_test_shared PUBLIC)
    target_link_libraries(satellite_test_shared PUBLIC satellite_platform_sys Threads::Threads)
    if(WIN32)
        target_link_libraries(satellite_test_shared PUBLIC ws2_32 avrt winmm)
    endif()
endif()

# The session's three sources + inner_dispatch (+ screen_service where OpenSSL
# is resolved) have extra members under SATELLITE_BUILD_TESTS, so compile them
# once for each variant instead of per test executable.
add_library(satellite_test_session_plain STATIC
    ${SATELLITE_SESSION_SOURCES}
    src/net/inner_dispatch.cpp
)
target_include_directories(satellite_test_session_plain PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
satellite_test_warnings(satellite_test_session_plain)
if(TARGET satellite)
    target_sources(satellite_test_session_plain PRIVATE ${SATELLITE_SCREEN_SERVICE_SOURCES})
    satellite_use_platform_headers(satellite_test_session_plain)
    satellite_link_opus(satellite_test_session_plain)
    satellite_link_sodium(satellite_test_session_plain)
    target_include_directories(satellite_test_session_plain SYSTEM PRIVATE
        $<TARGET_PROPERTY:OpenSSL::SSL,INTERFACE_INCLUDE_DIRECTORIES>)
endif()
if(NOT APPLE)
    target_link_libraries(satellite_test_session_plain INTERFACE satellite_test_shared)
endif()

add_library(satellite_test_session_seams STATIC
    ${SATELLITE_SESSION_SOURCES}
    src/net/inner_dispatch.cpp
)
target_include_directories(satellite_test_session_seams PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(satellite_test_session_seams PRIVATE SATELLITE_BUILD_TESTS)
satellite_test_warnings(satellite_test_session_seams)
if(WIN32 OR APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_sources(satellite_test_session_seams PRIVATE src/net/pin_rotation.cpp)
    satellite_link_sodium(satellite_test_session_seams)
    if(TARGET satellite)
        target_sources(satellite_test_session_seams PRIVATE ${SATELLITE_SCREEN_SERVICE_SOURCES})
        satellite_use_platform_headers(satellite_test_session_seams)
        satellite_link_opus(satellite_test_session_seams)
        target_include_directories(satellite_test_session_seams SYSTEM PRIVATE
            $<TARGET_PROPERTY:OpenSSL::SSL,INTERFACE_INCLUDE_DIRECTORIES>)
    endif()
endif()
if(NOT APPLE)
    target_link_libraries(satellite_test_session_seams INTERFACE satellite_test_shared)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_library(satellite_test_linux_screen STATIC ${SATELLITE_LINUX_SCREEN_SOURCES})
    target_include_directories(satellite_test_linux_screen PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    satellite_use_platform_headers(satellite_test_linux_screen)
    satellite_test_warnings(satellite_test_linux_screen)
    if(TARGET satellite)
        target_include_directories(satellite_test_linux_screen SYSTEM PRIVATE
            $<TARGET_PROPERTY:OpenSSL::SSL,INTERFACE_INCLUDE_DIRECTORIES>)
    endif()
    target_link_libraries(satellite_test_linux_screen PUBLIC satellite_test_shared ${CMAKE_DL_LIBS})
elseif(WIN32)
    add_library(satellite_test_win_screen STATIC
        ${SATELLITE_WIN_PICTURE_SOURCES}
        src/platform/windows/screen/win_pcm_convert.cpp
        src/platform/windows/screen/win_virtual_audio.cpp
        src/platform/windows/screen/wasapi_sound.cpp
        src/platform/windows/screen/win_apps_port.cpp
        src/platform/windows/screen/win_keep_awake.cpp
        src/platform/windows/screen/win_screen_host.cpp
    )
    target_include_directories(satellite_test_win_screen PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    satellite_use_platform_headers(satellite_test_win_screen)
    satellite_link_win_picture(satellite_test_win_screen)
    satellite_link_sodium(satellite_test_win_screen PUBLIC)
    satellite_test_warnings(satellite_test_win_screen)
    target_link_libraries(satellite_test_win_screen PUBLIC
        satellite_test_shared
        mfuuid
        runtimeobject
        ole32
        oleaut32
        advapi32
        user32
        avrt
        cfgmgr32
        shell32
        propsys
        uuid
        ws2_32
    )
endif()

# Two tests that never end: the watch names the case and the function, and the exit code is
# a failure. MinGW has no PDB, so there the stack is offsets and only the case is held.
add_executable(test_stuck_on_purpose tests/test_stuck_on_purpose.cpp)
satellite_test_target(test_stuck_on_purpose)
if(MINGW)
    target_link_options(test_stuck_on_purpose PRIVATE -static)
endif()
foreach(stuck IN ITEMS computes waits holdsStdout holdsStderr)
    set(stuck_argument "")
    if(stuck STREQUAL "waits")
        set(stuck_argument --waiting)
    elseif(stuck STREQUAL "holdsStdout")
        set(stuck_argument --holds-stdout)
    elseif(stuck STREQUAL "holdsStderr")
        set(stuck_argument --holds-stderr)
    endif()
    add_test(NAME stuck_test_${stuck}_says_where COMMAND test_stuck_on_purpose ${stuck_argument})
    add_test(NAME stuck_test_${stuck}_fails COMMAND test_stuck_on_purpose ${stuck_argument})
    set(stuck_says "STUCK after 300 ms in .a case that never ends.")
    if(NOT MINGW)
        string(APPEND stuck_says ".*${stuck}ForEver.*3 of 3.*${stuck}ForEver")
    endif()
    set_tests_properties(stuck_test_${stuck}_says_where PROPERTIES
        PASS_REGULAR_EXPRESSION "${stuck_says}")
    set_tests_properties(stuck_test_${stuck}_fails PROPERTIES WILL_FAIL TRUE)
    set_tests_properties(stuck_test_${stuck}_says_where stuck_test_${stuck}_fails PROPERTIES
        ENVIRONMENT "SATELLITE_TEST_STUCK_AFTER_MS=300")
endforeach()
add_test(NAME stuck_test_counts_from_case_start COMMAND test_stuck_on_purpose --multi-case)
set_tests_properties(stuck_test_counts_from_case_start PROPERTIES
    ENVIRONMENT "SATELLITE_TEST_STUCK_AFTER_MS=300")

satellite_add_pure_test(test_pointer_frame tests/test_pointer_frame.cpp)
satellite_add_pure_test(test_tray_status tests/test_tray_status.cpp)
satellite_add_pure_test(test_screen_sign tests/test_screen_sign.cpp)
target_compile_definitions(test_screen_sign PRIVATE
    WEB_LANG_DIR="${CMAKE_CURRENT_SOURCE_DIR}/web/lang"
)
satellite_add_pure_test(test_file_notice tests/test_file_notice.cpp)
target_compile_definitions(test_file_notice PRIVATE
    WEB_LANG_DIR="${CMAKE_CURRENT_SOURCE_DIR}/web/lang"
)
satellite_add_pure_test(test_media_wire tests/test_media_wire.cpp)
satellite_add_pure_test(test_audio_mix_matrix tests/test_audio_mix_matrix.cpp)
# The sender's decisions against a viewer that follows the contract, over a
# simulated path (tests/screen_viewer_model.h). Uses the SIMD parity kernel from
# satellite_test_shared so MSVC /Qspectre builds do not spend minutes on scalar
# table lookups.
satellite_add_pure_test(test_send_controller tests/test_send_controller.cpp)
satellite_add_pure_test(test_path_wait tests/test_path_wait.cpp)
satellite_add_pure_test(test_stream_life tests/test_stream_life.cpp)
satellite_add_pure_test(test_sound_route tests/test_sound_route.cpp)
satellite_add_pure_test(test_media_reasons tests/test_media_reasons.cpp)
satellite_add_pure_test(test_linux_picture_policy tests/test_linux_picture_policy.cpp)
satellite_add_pure_test(test_linux_apps_policy tests/test_linux_apps_policy.cpp)
satellite_add_pure_test(test_linux_bitstream tests/test_linux_bitstream.cpp)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(test_linux_bitstream PRIVATE satellite_test_linux_screen)
else()
    target_sources(test_linux_bitstream PRIVATE src/platform/linux/screen/linux_bitstream.cpp)
endif()
satellite_add_pure_test(test_linux_pixel_convert tests/test_linux_pixel_convert.cpp)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(test_linux_pixel_convert PRIVATE satellite_test_linux_screen)
else()
    target_sources(test_linux_pixel_convert PRIVATE src/platform/linux/screen/linux_pixel_convert.cpp)
endif()
satellite_add_pure_test(test_atomic_file tests/test_atomic_file.cpp)
satellite_add_pure_test(test_autostart_policy tests/test_autostart_policy.cpp)
satellite_add_pure_test(test_own_file_policy tests/test_own_file_policy.cpp)
satellite_add_pure_test(test_own_files tests/test_own_files.cpp)
satellite_add_pure_test(test_patient_start tests/test_patient_start.cpp src/app/patient_start.cpp)
satellite_add_pure_test(test_proven_address tests/test_proven_address.cpp)
satellite_add_pure_test(test_frame_pace tests/test_frame_pace.cpp)
satellite_add_pure_test(test_picture_link tests/test_picture_link.cpp)
satellite_add_pure_test(test_stream_headers tests/test_stream_headers.cpp)
satellite_add_pure_test(test_bitstream_vui tests/test_bitstream_vui.cpp)
satellite_add_pure_test(test_mac_bitstream tests/test_mac_bitstream.cpp)
satellite_add_pure_test(test_mac_pattern tests/test_mac_pattern.cpp)
satellite_add_pure_test(test_mac_sound_resampler tests/test_mac_sound_resampler.cpp)
satellite_add_pure_test(test_win_picture_policy tests/test_win_picture_policy.cpp)
satellite_add_pure_test(test_win_vpl_lookup tests/test_win_vpl_lookup.cpp)
satellite_add_pure_test(test_win_color_math tests/test_win_color_math.cpp)
satellite_add_pure_test(test_display_strategy_policy tests/test_display_strategy_policy.cpp)
satellite_add_pure_test(test_vdisplay_mode_policy tests/test_vdisplay_mode_policy.cpp)
satellite_add_pure_test(test_vdisplay_wire tests/test_vdisplay_wire.cpp)
satellite_add_pure_test(test_vdisplay_recovery tests/test_vdisplay_recovery.cpp)
satellite_add_pure_test(test_display_topology_journal tests/test_display_topology_journal.cpp)
satellite_add_pure_test(test_journal_file tests/test_journal_file.cpp)
satellite_add_pure_test(test_linux_vdisplay_policy tests/test_linux_vdisplay_policy.cpp)
satellite_add_pure_test(test_mac_vdisplay_policy tests/test_mac_vdisplay_policy.cpp)
satellite_add_pure_test(test_win_bitstream tests/test_win_bitstream.cpp)
if(WIN32)
    target_link_libraries(test_win_bitstream PRIVATE satellite_test_win_screen)
else()
    target_sources(test_win_bitstream PRIVATE src/platform/windows/screen/win_bitstream.cpp)
endif()

satellite_add_pure_test(test_screen_domain tests/test_screen_domain.cpp)
satellite_add_pure_test(test_screen_subdomains tests/test_screen_subdomains.cpp)
satellite_add_pure_test(test_screen_pure_helpers tests/test_screen_pure_helpers.cpp
                        src/core/cast/cast_meta_channel.cpp)
satellite_add_pure_test(test_screen_app_close_reliability tests/test_screen_app_close_reliability.cpp)
satellite_add_pure_test(test_app_table tests/test_app_table.cpp)
satellite_add_pure_test(test_steam_vdf tests/test_steam_vdf.cpp)
satellite_add_pure_test(test_library_index tests/test_library_index.cpp)
target_link_libraries(test_library_index PRIVATE Threads::Threads)
satellite_add_pure_test(test_library_index_lockstats tests/test_library_index.cpp
                        src/core/screen/library_index.cpp
                        ${SATELLITE_LAUNCHER_PARSER_SOURCES}
                        src/core/screen/app_table.cpp)
satellite_link_sodium(test_library_index_lockstats)
satellite_measure_locks(test_library_index_lockstats)
target_link_libraries(test_library_index_lockstats PRIVATE Threads::Threads)
satellite_add_pure_test(test_protocol7_steamos tests/test_protocol7_steamos.cpp)
satellite_add_pure_test(test_ipv4_util tests/test_ipv4_util.cpp)
satellite_add_pure_test(test_semver tests/test_semver.cpp)
satellite_add_pure_test(test_mdns_rejoin tests/test_mdns_rejoin.cpp)
satellite_add_pure_test(test_firewall_status tests/test_firewall_status.cpp)
satellite_add_pure_test(test_codecs tests/test_codecs.cpp)
satellite_add_pure_test(test_discovery tests/test_discovery.cpp)
satellite_add_pure_test(test_github_release tests/test_github_release.cpp)
satellite_add_pure_test(test_update_service tests/test_update_service.cpp)
satellite_add_pure_test(test_json tests/test_json.cpp)
satellite_add_pure_test(test_config_json tests/test_config_json.cpp)
satellite_add_pure_test(test_crash_reporting tests/test_crash_reporting.cpp)
satellite_add_pure_test(test_network_info tests/test_network_info.cpp)
satellite_add_pure_test(test_origin_guard tests/test_origin_guard.cpp)
satellite_add_pure_test(test_status_json tests/test_status_json.cpp)
satellite_add_pure_test(test_config_patch tests/test_config_patch.cpp)
satellite_add_pure_test(test_log_ring tests/test_log_ring.cpp)
satellite_add_pure_test(test_descriptor_json tests/test_descriptor_json.cpp)
satellite_add_pure_test(test_byte_order tests/test_byte_order.cpp)
satellite_add_pure_test(test_hex tests/test_hex.cpp)
satellite_add_pure_test(test_sony_buttons tests/test_sony_buttons.cpp)
satellite_add_pure_test(test_wire_stats tests/test_wire_stats.cpp)
satellite_add_pure_test(test_xdg_base_dir tests/test_xdg_base_dir.cpp)
satellite_add_pure_test(test_unknown_token_log tests/test_unknown_token_log.cpp)
satellite_add_pure_test(test_bits tests/test_bits.cpp)
satellite_add_pure_test(test_byte_boundaries tests/test_byte_boundaries.cpp)
satellite_add_pure_test(test_package_format tests/test_package_format.cpp)
satellite_add_pure_test(test_linux_upgrade_commands tests/test_linux_upgrade_commands.cpp)
target_compile_definitions(test_linux_upgrade_commands PRIVATE
    PACKAGING_MD="${CMAKE_CURRENT_SOURCE_DIR}/docs/PACKAGING.md"
)
satellite_add_pure_test(test_pause_detector tests/test_pause_detector.cpp)
target_include_directories(test_pause_detector PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/tools/bench
)
satellite_add_pure_test(test_hot_table tests/test_hot_table.cpp)
find_package(Threads REQUIRED)
target_link_libraries(test_hot_table PRIVATE Threads::Threads)
target_link_libraries(test_log_ring PRIVATE Threads::Threads)
satellite_add_pure_test(test_log_queue tests/test_log_queue.cpp)
target_link_libraries(test_log_queue PRIVATE Threads::Threads)
satellite_add_pure_test(test_log_writer tests/test_log_writer.cpp)
target_link_libraries(test_log_writer PRIVATE Threads::Threads)
satellite_add_pure_test(test_tracked_mutex tests/test_tracked_mutex.cpp)
satellite_measure_locks(test_tracked_mutex)
target_link_libraries(test_tracked_mutex PRIVATE Threads::Threads)
satellite_add_pure_test(test_tracked_mutex_plain tests/test_tracked_mutex.cpp)
target_link_libraries(test_tracked_mutex_plain PRIVATE Threads::Threads)
satellite_add_pure_test(test_config_store tests/test_config_store.cpp src/core/config_store.cpp
                        src/core/screen/display_strategy_policy.cpp)
satellite_measure_locks(test_config_store)
target_link_libraries(test_config_store PRIVATE Threads::Threads)
satellite_add_pure_test(test_config_store_plain tests/test_config_store.cpp)
target_link_libraries(test_config_store_plain PRIVATE Threads::Threads)
satellite_add_pure_test(test_config_effects tests/test_config_effects.cpp
                        src/core/config_store.cpp
                        src/core/screen/display_strategy_policy.cpp)
satellite_measure_locks(test_config_effects)
target_link_libraries(test_config_effects PRIVATE Threads::Threads)
satellite_add_pure_test(test_config_effects_plain tests/test_config_effects.cpp)
target_link_libraries(test_config_effects_plain PRIVATE Threads::Threads)
satellite_add_pure_test(test_event_broadcaster tests/test_event_broadcaster.cpp
                        src/core/event_broadcaster.cpp)
satellite_measure_locks(test_event_broadcaster)
target_link_libraries(test_event_broadcaster PRIVATE Threads::Threads)
satellite_add_pure_test(test_event_broadcaster_plain tests/test_event_broadcaster.cpp)
target_link_libraries(test_event_broadcaster_plain PRIVATE Threads::Threads)
satellite_add_pure_test(test_backend_registry tests/test_backend_registry.cpp)
satellite_add_pure_test(test_backend_probe_cache tests/test_backend_probe_cache.cpp)
target_link_libraries(test_backend_probe_cache PRIVATE Threads::Threads)
satellite_add_pure_test(test_driver_inf tests/test_driver_inf.cpp)
satellite_add_pure_test(test_driver_install tests/test_driver_install.cpp)
satellite_add_pure_test(test_gamepad_mux tests/test_gamepad_mux.cpp)

# The audio reorder window (core/audio/audio_jitter.h) is header-only and
# dependency-free by design, so its suite links nothing at all and runs on every
# lane whether or not that lane has a codec.
satellite_add_pure_test(test_audio_jitter tests/test_audio_jitter.cpp)

# The controller-audio rational resampler (core/audio/audio_resampler.h, backed
# by core/audio/polyphase_resampler.cpp). It exists because an emulated pad's
# own endpoints do not all run at the wire rate (the DualShock 4 v2 persona is
# 32 kHz out / 16 kHz in), and a resampler that is subtly wrong sounds like a
# chipmunk or an aliasing mess rather than failing, so the suite asserts
# spectral behaviour and not just sample counts.
satellite_add_pure_test(test_audio_resampler tests/test_audio_resampler.cpp)
satellite_add_pure_test(test_polyphase_resampler tests/test_polyphase_resampler.cpp)

# The haptic-waveform-to-motor-strength reduction (core/audio/haptic_envelope.h),
# header-only. It is what a client with plain motors feels from a game that only
# ever speaks DualSense haptics, so the scale, the lane mapping and the floor
# are pinned here rather than discovered on someone's pad.
satellite_add_pure_test(test_haptic_envelope tests/test_haptic_envelope.cpp)

# The libopus wrapper (adapters/audio/opus_codec.cpp, from satellite_test_shared):
# round-trips, concealment and FEC recovery against real encoder output, so a
# drifting encoder setting (bitrate, application, FEC) fails here rather than
# in someone's headset.
satellite_add_pure_test(test_opus_codec tests/test_opus_codec.cpp)
if(NOT (WIN32 OR APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux"))
    target_sources(test_opus_codec PRIVATE src/adapters/audio/opus_codec.cpp)
    satellite_link_opus(test_opus_codec)
endif()

# HIDMaestro shared-memory codec + per-profile report packers: pure byte /
# seqlock logic, verified on every platform even though the live backend is
# Windows-only.
satellite_add_pure_test(test_hidmaestro_wire tests/test_hidmaestro_wire.cpp)
satellite_add_pure_test(test_hidmaestro_report tests/test_hidmaestro_report.cpp)

# The version section and the policy that decides whether Satellite writes a
# HIDMaestro controller at all. check-sdk holds its constants, and the helper's
# own reader's, to the pinned SDK's.
satellite_add_pure_test(test_hidmaestro_version tests/test_hidmaestro_version.cpp)

# The helper's device watch block, and the policy that holds a pad Windows has
# disabled and gives up one it has lost. The helper's own test holds its writer
# to this header's constants.
satellite_add_pure_test(test_hidmaestro_device_watch tests/test_hidmaestro_device_watch.cpp)

# The controller-audio rings between the helper and satellite. Same rule as the
# driver's rings: no version field, so the suite pins the SIZES and the seqlock
# protocol the C# producer on the other side reimplements.
satellite_add_pure_test(test_hidmaestro_audio_wire tests/test_hidmaestro_audio_wire.cpp)
satellite_add_pure_test(test_audio_default_guard tests/test_audio_default_guard.cpp)
satellite_add_pure_test(test_audio_guard_worker tests/test_audio_guard_worker.cpp
    src/platform/windows/audio_guard_worker.cpp)
target_link_libraries(test_audio_guard_worker PRIVATE Threads::Threads)
satellite_add_pure_test(test_win_pcm_convert tests/test_win_pcm_convert.cpp)
if(WIN32)
    target_link_libraries(test_win_pcm_convert PRIVATE satellite_test_win_screen)
else()
    target_sources(test_win_pcm_convert PRIVATE src/platform/windows/screen/win_pcm_convert.cpp)
endif()
satellite_add_pure_test(test_win_apps_decision tests/test_win_apps_decision.cpp)
satellite_add_pure_test(test_udp_send_batch tests/test_udp_send_batch.cpp)
if(NOT CMAKE_CXX_FLAGS MATCHES "-fsanitize=") # which has the calls that these have refused
    foreach(socket_test IN ITEMS test_net_compat test_udp_media_socket)
        satellite_add_pure_test(${socket_test} tests/${socket_test}.cpp)
        satellite_use_platform_headers(${socket_test})
    endforeach()
endif()

# Portable session-crypto interop suite (net/session_crypto.cpp): the pinned
# RFC 5869 HKDF vector, the HMAC-proof vector, and the AEAD direction/counter/
# AAD bindings run on EVERY lane (Linux, MinGW, MSVC, macOS), so a cross-end
# crypto drift fails all CIs, not just Windows. Gated on the three platforms
# that have a libsodium recipe; an unsupported host still configures the
# sodium-free tests above.
if(WIN32 OR APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    satellite_add_pure_test(test_session_crypto
        tests/test_session_crypto.cpp
    )

    satellite_add_pure_test(test_sha256_util tests/test_sha256_util.cpp)

    # The media lane's bytes against the shared vectors: keys and seals, whole
    # flights, and every form of the parity kernel the lane's CPU runs.
    satellite_add_pure_test(test_media_crypto
        tests/test_media_crypto.cpp
    )
    satellite_add_pure_test(test_frame_parity
        tests/test_frame_parity.cpp
    )

    # Pure-core self-wiping secret value types (core/secret.h): destruction, move,
    # overwrite, and reallocation wiping verified via GivenBackMemory.
    satellite_add_pure_test(test_secret
        tests/test_secret.cpp
        tests/given_back_memory.cpp
    )

    # Portable PIN-rotation + shared-crypto-helper suite (net/pin_rotation.cpp,
    # the D11 hoist): runs on every lane so no platform can drift its own copy
    # again. SATELLITE_BUILD_TESTS gates the backdateClockForTest seam.
    satellite_add_pure_test(test_pin_rotation
        tests/test_pin_rotation.cpp
        tests/given_back_memory.cpp
    )
    target_compile_definitions(test_pin_rotation PRIVATE SATELLITE_BUILD_TESTS)
    target_link_libraries(test_pin_rotation PRIVATE satellite_test_session_seams)

    # The shipped controller database held to its manifest with the real
    # SHA-256, and the flat-file cache.
    satellite_add_pure_test(test_controller_db_adapter
        tests/test_controller_db_adapter.cpp
    )
    target_compile_definitions(test_controller_db_adapter PRIVATE
        WEB_DIR="${CMAKE_CURRENT_SOURCE_DIR}/web")

    # The future-reader set through the production check, index, catalog and
    # mirror, with the real SHA-256 its manifest pins.
    satellite_add_pure_test(test_controller_db_future
        tests/test_controller_db_future.cpp
    )
    target_compile_definitions(test_controller_db_future PRIVATE
        WEB_DIR="${CMAKE_CURRENT_SOURCE_DIR}/web"
        FUTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/controller-db-future")
    find_package(Threads REQUIRED)
    target_link_libraries(test_controller_db_future PRIVATE Threads::Threads)

    satellite_add_pure_test(test_client_adapter
        tests/test_client_adapter.cpp
    )
    satellite_use_platform_headers(test_client_adapter)
    find_package(Threads REQUIRED)
    target_link_libraries(test_client_adapter PRIVATE Threads::Threads)
    if(WIN32)
        target_compile_definitions(test_client_adapter PRIVATE _WIN32_WINNT=0x0A00)
        target_link_libraries(test_client_adapter PRIVATE ws2_32)
    endif()

    # The lane over real sockets on loopback, with its real threads, and its send thread
    # on a socket whose network the test holds.
    foreach(lane_test IN ITEMS test_screen_lanes test_screen_sender)
        satellite_add_pure_test(${lane_test}
            tests/${lane_test}.cpp
        )
        target_link_libraries(${lane_test} PRIVATE satellite_test_session_plain)
        satellite_use_platform_headers(${lane_test})
        if(WIN32)
            target_link_libraries(${lane_test} PRIVATE winmm)
        endif()
    endforeach()

    # The screen's owner over the same lane, with the real session service; and the lane's
    # two threads under it, counted.
    foreach(service_test IN ITEMS test_screen_service test_screen_hot_threads)
        satellite_add_pure_test(${service_test}
            tests/${service_test}.cpp
        )
        target_link_libraries(${service_test} PRIVATE satellite_test_session_plain)
        if(WIN32)
            target_link_libraries(${service_test} PRIVATE satellite_test_win_screen)
            satellite_link_win_picture(${service_test})
            target_link_libraries(${service_test} PRIVATE
                ole32 cfgmgr32 shell32 advapi32 user32 propsys uuid
            )
        elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            target_link_libraries(${service_test} PRIVATE satellite_test_linux_screen ${CMAKE_DL_LIBS})
        endif()
        satellite_use_platform_headers(${service_test})
    endforeach()
    target_sources(test_screen_service PRIVATE src/app/tray_screen.cpp ${SATELLITE_SCREEN_JSON_SOURCES})

    if(WIN32)
        satellite_add_pure_test(test_win_d3d11_warp
            tests/test_win_d3d11_warp.cpp
        )
        target_link_libraries(test_win_d3d11_warp PRIVATE satellite_test_win_screen)
        satellite_use_platform_headers(test_win_d3d11_warp)
        satellite_link_win_picture(test_win_d3d11_warp)

        satellite_add_pure_test(test_win_capture_encode_unit
            tests/test_win_capture_encode_unit.cpp
        )
        target_link_libraries(test_win_capture_encode_unit PRIVATE satellite_test_win_screen)
        satellite_use_platform_headers(test_win_capture_encode_unit)
        satellite_link_win_picture(test_win_capture_encode_unit)

        add_executable(bench_win_capture_latency
            tools/bench/bench_win_capture_latency.cpp
        )
        target_link_libraries(bench_win_capture_latency PRIVATE
            satellite_test_shared
            satellite_test_win_screen
            satellite_platform_sys
            winmm
        )
        target_include_directories(bench_win_capture_latency PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src
        )
        satellite_use_platform_headers(bench_win_capture_latency)
        satellite_link_win_picture(bench_win_capture_latency)
    endif()

    add_executable(test_idle_wakeups
        tests/test_idle_wakeups.cpp
        src/net/receiver.cpp
        src/net/receiver_control.cpp
        src/net/datagram_receiver.cpp
        src/net/discovery.cpp
    )
    target_link_libraries(test_idle_wakeups PRIVATE satellite_test_session_seams)
    if(WIN32)
        target_include_directories(test_idle_wakeups PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src
            ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/windows
        )
        target_include_directories(test_idle_wakeups SYSTEM PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/lib
            ${CMAKE_CURRENT_SOURCE_DIR}/vigem/include
        )
        target_compile_definitions(test_idle_wakeups PRIVATE
            _WIN32_WINNT=0x0A00
            CPPHTTPLIB_NO_EXCEPTIONS
            SATELLITE_BUILD_TESTS
        )
        if(MINGW)
            target_link_options(test_idle_wakeups PRIVATE -static)
        endif()
    else()
        if(APPLE)
            set(SATELLITE_IDLE_TEST_PLATFORM macos)
        else()
            set(SATELLITE_IDLE_TEST_PLATFORM linux)
        endif()
        target_include_directories(test_idle_wakeups PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src
            ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/${SATELLITE_IDLE_TEST_PLATFORM}
            ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/posix
        )
        target_include_directories(test_idle_wakeups SYSTEM PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/lib
        )
        target_compile_definitions(test_idle_wakeups PRIVATE
            CPPHTTPLIB_NO_EXCEPTIONS
            SATELLITE_BUILD_TESTS
        )
    endif()
    satellite_test_target(test_idle_wakeups)
    find_package(Threads REQUIRED)
    target_link_libraries(test_idle_wakeups PRIVATE Threads::Threads)
    if(WIN32)
        target_link_libraries(test_idle_wakeups PRIVATE ws2_32 avrt)
    endif()
    add_test(NAME idle_wakeups COMMAND test_idle_wakeups)
endif()

if(WIN32 OR APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    if(WIN32)
        # Shared SATELLITE_LOCK_STATS objects for test_lock_laws and
        # bench_frame_path_lockstats: every unit here is compiled with
        # SATELLITE_LOCK_STATS and carries no SATELLITE_BUILD_TESTS variance,
        # so the two Windows lock-stats targets compile them once instead of twice.
        set(SATELLITE_LOCKSTATS_SHARED_SOURCES
            ${SATELLITE_CORE_SOURCES}
            ${SATELLITE_SCREEN_CORE_SOURCES}
            ${SATELLITE_SCREEN_LANE_SOURCES}
            ${SATELLITE_CAST_MEDIA_SOURCES}
            ${SATELLITE_SCREEN_ADAPTER_SOURCES}
            src/adapters/audio/opus_codec.cpp
            src/adapters/screen/gf_kernel.cpp
            src/app/audio_settings.cpp
            src/app/screen_settings.cpp
            src/net/config_io.cpp
            src/net/media_crypto.cpp
            src/net/pairing.cpp
            src/net/pairing_service.cpp
            src/net/receive_wake.cpp
            src/net/session_crypto.cpp
            src/platform/windows/config.cpp
            src/platform/windows/globals.cpp
            src/platform/windows/vigem_adapter.cpp
        )
        list(REMOVE_ITEM SATELLITE_LOCKSTATS_SHARED_SOURCES ${SATELLITE_SESSION_SOURCES})
        add_library(satellite_test_lockstats_shared STATIC ${SATELLITE_LOCKSTATS_SHARED_SOURCES})
        target_include_directories(satellite_test_lockstats_shared PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src
            ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/windows
        )
        target_include_directories(satellite_test_lockstats_shared SYSTEM PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/lib
            ${CMAKE_CURRENT_SOURCE_DIR}/vigem/include
            $<TARGET_PROPERTY:OpenSSL::SSL,INTERFACE_INCLUDE_DIRECTORIES>
        )
        target_compile_definitions(satellite_test_lockstats_shared PRIVATE
            _WIN32_WINNT=0x0A00
            CPPHTTPLIB_NO_EXCEPTIONS
        )
        satellite_measure_locks(satellite_test_lockstats_shared)
        satellite_test_warnings(satellite_test_lockstats_shared)
        satellite_link_sodium(satellite_test_lockstats_shared PUBLIC)
        satellite_link_opus(satellite_test_lockstats_shared PUBLIC)
        target_link_libraries(satellite_test_lockstats_shared PUBLIC
            satellite_platform_sys
            OpenSSL::SSL
            OpenSSL::Crypto
            Threads::Threads
            ws2_32
            avrt
            advapi32
            user32
            setupapi
            shell32
            ole32
            winmm
        )
    endif()

    set(SATELLITE_LOCK_LAW_SOURCES
        tests/test_lock_laws.cpp
        src/adapters/client_adapter.cpp
        src/adapters/log_adapter.cpp
        src/net/admin_json.cpp
        src/net/inner_dispatch.cpp
        src/app/cast_media_bridge.cpp
        ${SATELLITE_SCREEN_SERVICE_SOURCES}
        ${SATELLITE_SESSION_SOURCES}
    )
    if(WIN32)
        add_executable(test_lock_laws
            ${SATELLITE_LOCK_LAW_SOURCES}
            ${SATELLITE_WIN_PICTURE_SOURCES}
            src/platform/windows/audio_default_guard.cpp
            src/platform/windows/screen/win_pcm_convert.cpp
            src/platform/windows/screen/win_virtual_audio.cpp
            src/platform/windows/screen/wasapi_sound.cpp
            src/platform/windows/hidmaestro_adapter.cpp
            src/platform/windows/hidmaestro_wire.cpp
            src/platform/windows/hidmaestro_audio_wire.cpp
            src/platform/windows/hidmaestro_helper_client.cpp
            src/platform/windows/tray_icon.cpp
        )
        target_include_directories(test_lock_laws PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src
            ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/windows
        )
        target_include_directories(test_lock_laws SYSTEM PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/lib
            ${CMAKE_CURRENT_SOURCE_DIR}/vigem/include
        )
        satellite_link_win_picture(test_lock_laws)
        target_compile_definitions(test_lock_laws PRIVATE _WIN32_WINNT=0x0A00)
        target_link_libraries(test_lock_laws PRIVATE
            satellite_test_lockstats_shared
            mfuuid
            runtimeobject
            oleaut32
            cfgmgr32
            propsys
            uuid
            ws2_32
            user32
            shell32
            ole32
            advapi32
            bcrypt
            setupapi
            winmm
            avrt
        )
        if(MINGW)
            target_link_options(test_lock_laws PRIVATE -static)
        endif()
    else()
        if(APPLE)
            set(SATELLITE_LOCK_LAW_PLATFORM macos)
            set(SATELLITE_LOCK_LAW_CONFIG_SOURCE src/platform/macos/config.mm)
        else()
            set(SATELLITE_LOCK_LAW_PLATFORM linux)
            set(SATELLITE_LOCK_LAW_CONFIG_SOURCE src/platform/linux/config.cpp)
        endif()
        set(SATELLITE_LOCK_LAW_EXTRA_SOURCES
            ${SATELLITE_CORE_SOURCES}
            ${SATELLITE_SCREEN_CORE_SOURCES}
            ${SATELLITE_SCREEN_LANE_SOURCES}
            ${SATELLITE_SCREEN_ADAPTER_SOURCES}
            src/adapters/audio/opus_codec.cpp
            src/adapters/screen/gf_kernel.cpp
            src/app/audio_settings.cpp
            src/app/screen_settings.cpp
            src/net/config_io.cpp
            src/net/media_crypto.cpp
            src/net/pairing.cpp
            src/net/pairing_service.cpp
            src/net/receive_wake.cpp
            src/net/session_crypto.cpp
            src/platform/${SATELLITE_LOCK_LAW_PLATFORM}/globals.cpp
            ${SATELLITE_LOCK_LAW_CONFIG_SOURCE}
            src/platform/posix/config_posix.cpp
        )
        list(REMOVE_ITEM SATELLITE_LOCK_LAW_EXTRA_SOURCES ${SATELLITE_SESSION_SOURCES})
        add_executable(test_lock_laws
            ${SATELLITE_LOCK_LAW_SOURCES}
            ${SATELLITE_LOCK_LAW_EXTRA_SOURCES}
        )
        if(APPLE)
            target_sources(test_lock_laws PRIVATE
                src/platform/macos/login_item.mm
                src/platform/macos/screen/mac_display_topology.mm
                src/platform/macos/screen/mac_picture_port.mm
                src/platform/macos/screen/mac_sound_port.mm
                src/platform/macos/screen/mac_vdisplay.mm
            )
            set_source_files_properties(
                src/platform/macos/config.mm
                src/platform/macos/login_item.mm
                src/platform/macos/screen/mac_display_topology.mm
                src/platform/macos/screen/mac_picture_port.mm
                src/platform/macos/screen/mac_sound_port.mm
                src/platform/macos/screen/mac_vdisplay.mm
                PROPERTIES COMPILE_OPTIONS "-fobjc-arc"
            )
            target_link_libraries(test_lock_laws PRIVATE
                "-framework ServiceManagement"
                "-framework AppKit"
                "-framework AudioToolbox"
                "-framework CoreAudio"
                "-framework Foundation"
                "-framework CoreFoundation"
                "-framework ScreenCaptureKit"
                "-framework VideoToolbox"
                "-framework CoreMedia"
                "-framework CoreVideo"
                "-framework CoreGraphics"
            )
        elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            target_sources(test_lock_laws PRIVATE
                ${SATELLITE_LINUX_SCREEN_SOURCES}
            )
            target_link_libraries(test_lock_laws PRIVATE ${CMAKE_DL_LIBS})
        endif()
        target_include_directories(test_lock_laws PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src
            ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/${SATELLITE_LOCK_LAW_PLATFORM}
            ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/posix
        )
        target_include_directories(test_lock_laws SYSTEM PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/lib
        )
    endif()
    target_compile_definitions(test_lock_laws PRIVATE
        CPPHTTPLIB_NO_EXCEPTIONS
        SATELLITE_BUILD_TESTS
    )
    satellite_measure_locks(test_lock_laws)
    satellite_test_target(test_lock_laws)
    satellite_link_sodium(test_lock_laws)
    satellite_link_opus(test_lock_laws)
    find_package(Threads REQUIRED)
    target_link_libraries(test_lock_laws PRIVATE satellite_platform_sys Threads::Threads)
    add_test(NAME lock_laws COMMAND test_lock_laws)
endif()

if(WIN32)
    function(satellite_add_frame_path_bench name use_lockstats)
        if(use_lockstats)
            add_executable(${name}
                tools/bench/frame_path_bench.cpp
                tools/bench/fake_vigem_driver.cpp
                ${SATELLITE_SESSION_SOURCES}
                src/net/admin_json.cpp
                src/net/inner_dispatch.cpp
                src/platform/windows/file_log.cpp
            )
            satellite_measure_locks(${name})
            target_link_libraries(${name} PRIVATE satellite_test_lockstats_shared)
        else()
            add_executable(${name}
                tools/bench/frame_path_bench.cpp
                tools/bench/fake_vigem_driver.cpp
                src/net/admin_json.cpp
                src/net/pairing_service.cpp
                src/platform/windows/config.cpp
                src/platform/windows/file_log.cpp
                src/platform/windows/globals.cpp
                src/platform/windows/vigem_adapter.cpp
            )
            target_link_libraries(${name} PRIVATE satellite_test_session_plain)
        endif()
        target_include_directories(${name} PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src
            ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/windows
        )
        target_include_directories(${name} SYSTEM PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/lib
            ${CMAKE_CURRENT_SOURCE_DIR}/vigem/include
        )
        target_compile_definitions(${name} PRIVATE
            _WIN32_WINNT=0x0A00
            CPPHTTPLIB_NO_EXCEPTIONS
            BENCH_BUILD_TYPE="$<CONFIG>"
        )
        satellite_test_target(${name})
        target_link_libraries(${name} PRIVATE
            advapi32
            avrt
            ws2_32
            user32
            setupapi
            shell32
            ole32
            OpenSSL::SSL
            OpenSSL::Crypto
        )
        if(MINGW)
            target_link_options(${name} PRIVATE -static)
        endif()
    endfunction()

    satellite_add_frame_path_bench(bench_frame_path FALSE)
    satellite_add_frame_path_bench(bench_frame_path_lockstats TRUE)
    add_test(NAME frame_path_bench_smoke COMMAND bench_frame_path --smoke)
    add_test(NAME frame_path_bench_lockstats_smoke COMMAND bench_frame_path_lockstats --smoke
        --json ${CMAKE_CURRENT_BINARY_DIR}/frame_path_bench_lockstats_smoke.json)

    add_executable(xinput_monitor tools/bench/xinput_monitor.cpp)
    target_include_directories(xinput_monitor PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/bench
    )
    target_compile_definitions(xinput_monitor PRIVATE _WIN32_WINNT=0x0A00)
    satellite_test_target(xinput_monitor)
    if(MINGW)
        target_link_options(xinput_monitor PRIVATE -static)
    endif()

    add_executable(dish_bench tools/bench/dish_bench.cpp)
    target_include_directories(dish_bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(dish_bench PRIVATE _WIN32_WINNT=0x0A00 CPPHTTPLIB_OPENSSL_SUPPORT)
    satellite_link_sodium(dish_bench)
    satellite_test_target(dish_bench)
    target_link_libraries(dish_bench PRIVATE OpenSSL::SSL OpenSSL::Crypto crypt32 winmm ws2_32)
    add_test(NAME dish_bench_selftest COMMAND dish_bench selftest)
endif()

# macOS DS4 v2 report codec (platform/macos/ds4_report.h): descriptor pins,
# input packing, output parsing, feature blobs, and the probe-status seam.
# Pure/IOKit-free, but APPLE-gated: it exercises macOS platform headers.
if(APPLE)
    satellite_add_pure_test(test_macos_ds4_report tests/test_macos_ds4_report.cpp)
endif()

# In-process route tests (D10 payoff): registerAdminRoutes/registerClientRoutes
# put the PRODUCTION route tables on a loopback httplib::Server and the suites
# drive them with httplib::Client — auth machine codes, the 409 version gate,
# both pairing paths, session CRUD, the admin guard, and SSE presence. They
# link the real net/pairing/session layers against the per-OS platform
# adapters (config/crypto/globals/backend); only the gamepad bus is a stub
# inside the test. Gated to the lanes whose platform sources are desktop-free
# (the Windows list would drag tray/toast/COM surface into a test binary).
if(APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(SATELLITE_ROUTE_TEST_COMMON_SOURCES
        # Beside the platform's configPath(), which it asks for: a linker goes through this
        # archive once, and through the shared one after it.
        src/net/config_io.cpp
        src/net/routes_common.cpp
        src/net/event_stream.cpp
        src/net/admin_json.cpp
        src/net/machine_id.cpp
        src/net/pairing_keys.cpp
        src/net/pairing_service.cpp
        src/net/local_iface.cpp
        ${SATELLITE_SCREEN_JSON_SOURCES}
    )
    if(APPLE)
        set(SATELLITE_ROUTE_TEST_PLATFORM_SOURCES
            src/platform/macos/config.mm
            src/platform/macos/login_item.mm
            src/platform/posix/config_posix.cpp
            src/platform/macos/globals.cpp
            src/platform/macos/gamepad_backend.cpp
            src/platform/macos/mac_hid_gamepad_adapter.cpp
        )
        set_source_files_properties(src/platform/macos/config.mm src/platform/macos/login_item.mm
            PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        set(SATELLITE_ROUTE_TEST_PLATFORM_DIR
            ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/macos)
    else()
        set(SATELLITE_ROUTE_TEST_PLATFORM_SOURCES
            src/platform/linux/config.cpp
            src/platform/linux/autostart_entry.cpp
            src/platform/posix/config_posix.cpp
            src/platform/linux/globals.cpp
            src/platform/linux/gamepad_backend.cpp
            src/platform/linux/gamepad_adapter.cpp
        )
        set(SATELLITE_ROUTE_TEST_PLATFORM_DIR
            ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/linux)
    endif()

    add_library(satellite_test_route_common STATIC
        ${SATELLITE_ROUTE_TEST_COMMON_SOURCES}
        ${SATELLITE_ROUTE_TEST_PLATFORM_SOURCES}
    )
    target_include_directories(satellite_test_route_common PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${SATELLITE_ROUTE_TEST_PLATFORM_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/posix
    )
    target_include_directories(satellite_test_route_common SYSTEM PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/lib
        $<TARGET_PROPERTY:OpenSSL::SSL,INTERFACE_INCLUDE_DIRECTORIES>
    )
    target_compile_definitions(satellite_test_route_common PRIVATE
        CPPHTTPLIB_NO_EXCEPTIONS
        SATELLITE_BUILD_TESTS
    )
    satellite_test_warnings(satellite_test_route_common)
    satellite_link_sodium(satellite_test_route_common PUBLIC)
    satellite_link_opus(satellite_test_route_common PUBLIC)
    if(APPLE)
        target_link_libraries(satellite_test_route_common PUBLIC
            satellite_platform_sys
            satellite_test_session_seams
            OpenSSL::SSL
            OpenSSL::Crypto
            Threads::Threads
            # login_item.mm: SMAppService, and the signature it asks for.
            "-framework ServiceManagement"
            "-framework Security"
            # probeBackend -> MacHidGamepadAdapter (IOHIDUserDevice probe).
            "-framework IOKit"
            "-framework Foundation"
            "-framework CoreFoundation"
            "-framework CoreGraphics"
            "-framework ApplicationServices"
        )
    else()
        target_link_libraries(satellite_test_route_common PUBLIC
            satellite_platform_sys
            satellite_test_session_seams
            satellite_test_shared
            OpenSSL::SSL
            OpenSSL::Crypto
            Threads::Threads
        )
    endif()

    function(satellite_add_route_test name routes_src test_src)
        add_executable(${name}
            ${test_src}
            ${routes_src}
        )
        target_include_directories(${name} PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src
            ${SATELLITE_ROUTE_TEST_PLATFORM_DIR}
            ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/posix
        )
        target_include_directories(${name} SYSTEM PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/lib
        )
        # No CPPHTTPLIB_OPENSSL_SUPPORT: the tests exercise the route table on
        # a plain loopback server (TLS wrapping stays webserver.cpp's job).
        # SATELLITE_BUILD_TESTS gates the backdateClockForTest seam.
        target_compile_definitions(${name} PRIVATE
            CPPHTTPLIB_NO_EXCEPTIONS
            SATELLITE_BUILD_TESTS
            WEB_DIR="${CMAKE_CURRENT_SOURCE_DIR}/web"
        )
        target_link_libraries(${name} PRIVATE satellite_test_route_common)
        satellite_test_target(${name})
        add_test(NAME ${name} COMMAND ${name})
    endfunction()

    satellite_add_route_test(test_routes_client
        "${SATELLITE_ROUTES_CLIENT_SOURCES}" tests/test_routes_client.cpp)
    satellite_add_route_test(test_routes_admin
        "${SATELLITE_ROUTES_ADMIN_SOURCES}" tests/test_routes_admin.cpp)
    satellite_add_route_test(test_routes_screen
        "${SATELLITE_ROUTES_CLIENT_SOURCES};${SATELLITE_ROUTES_ADMIN_SOURCES}" tests/test_routes_screen.cpp)
endif()

# The settings, and what lies beside them, over the system's own configPath().
function(satellite_add_settings_test name)
    add_executable(${name} tests/${name}.cpp ${ARGN})
    target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    if(WIN32)
        target_sources(${name} PRIVATE src/platform/windows/config.cpp)
        target_include_directories(${name} SYSTEM PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/vigem/include)
        target_link_libraries(${name} PRIVATE shell32 ole32 advapi32)
        if(MINGW)
            target_link_options(${name} PRIVATE -static)
        endif()
    else()
        target_link_libraries(${name} PRIVATE satellite_test_route_common)
    endif()
    satellite_use_platform_headers(${name})
    satellite_test_target(${name})
    add_test(NAME ${name} COMMAND ${name})
endfunction()
if(TARGET satellite)
    satellite_add_settings_test(test_config_io)
    satellite_add_settings_test(test_machine_id src/net/machine_id.cpp)
    satellite_add_settings_test(test_tls src/net/tls.cpp tests/given_back_memory.cpp)
endif()
if(WIN32)
    satellite_add_settings_test(test_run_entry src/platform/windows/run_entry.cpp)
endif()

# Catalog builder + the locale completeness gate: WEB_LANG_DIR points the test
# at the real web/lang catalogs so every controller-type string is asserted
# present in every supported locale (mirror of Android's MissingTranslation).
# WEB_IMG_CATALOG_DIR does the same for the artwork gate.
satellite_add_pure_test(test_catalog tests/test_catalog.cpp)
target_compile_definitions(test_catalog PRIVATE
    WEB_DIR="${CMAKE_CURRENT_SOURCE_DIR}/web"
    WEB_LANG_DIR="${CMAKE_CURRENT_SOURCE_DIR}/web/lang"
    WEB_IMG_CATALOG_DIR="${CMAKE_CURRENT_SOURCE_DIR}/web/img/catalog"
    WEB_IMG_ICONS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/web/img/icons"
)

# The controller database parser against fixtures and against the copy
# web/controllers/v1 ships (WEB_DIR), which every lane bundles.
satellite_add_pure_test(test_controller_db tests/test_controller_db.cpp)
target_compile_definitions(test_controller_db PRIVATE
    WEB_DIR="${CMAKE_CURRENT_SOURCE_DIR}/web"
)
satellite_add_pure_test(test_controller_db_service tests/test_controller_db_service.cpp)
target_link_libraries(test_controller_db_service PRIVATE Threads::Threads)
satellite_add_pure_test(test_controller_activity tests/test_controller_activity.cpp)
satellite_add_pure_test(test_connection_diagnostics tests/test_connection_diagnostics.cpp)
target_link_libraries(test_connection_diagnostics PRIVATE Threads::Threads)
satellite_add_pure_test(test_diagnostics_bundle tests/test_diagnostics_bundle.cpp)
target_link_libraries(test_diagnostics_bundle PRIVATE Threads::Threads)

satellite_add_pure_test(test_update_ui_contract tests/test_update_ui_contract.cpp)
target_compile_definitions(test_update_ui_contract PRIVATE
    WEB_DIR="${CMAKE_CURRENT_SOURCE_DIR}/web"
)

satellite_add_pure_test(test_debug_ui_contract tests/test_debug_ui_contract.cpp)
target_compile_definitions(test_debug_ui_contract PRIVATE
    WEB_DIR="${CMAKE_CURRENT_SOURCE_DIR}/web"
)

satellite_add_pure_test(test_web_tokens_contract tests/test_web_tokens_contract.cpp)
target_compile_definitions(test_web_tokens_contract PRIVATE
    WEB_DIR="${CMAKE_CURRENT_SOURCE_DIR}/web"
)

satellite_add_pure_test(test_screen_words tests/test_screen_words.cpp)
target_compile_definitions(test_screen_words PRIVATE
    REPO_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
)

satellite_add_pure_test(test_dashboard_contract tests/test_dashboard_contract.cpp)
target_compile_definitions(test_dashboard_contract PRIVATE
    WEB_DIR="${CMAKE_CURRENT_SOURCE_DIR}/web"
)
target_link_libraries(test_dashboard_contract PRIVATE Threads::Threads)

find_program(SATELLITE_NODE node)
if(SATELLITE_NODE)
    add_test(NAME web_ui_perf
             COMMAND ${SATELLITE_NODE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_web_ui_perf.mjs)
    add_test(NAME web_screen_ui
             COMMAND ${SATELLITE_NODE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_web_screen_ui.mjs)
    add_test(NAME web_unit_tests
             COMMAND ${SATELLITE_NODE} --test
                 ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/format_and_qr.test.mjs
                 ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/client.test.mjs
                 ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/models.test.mjs
                 ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/boot_and_lifecycle.test.mjs
                 ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/file_notices.test.mjs
                 ${CMAKE_CURRENT_SOURCE_DIR}/tests/web/web_hygiene.test.mjs)
endif()

satellite_add_pure_test(test_httplib_idle tests/test_httplib_idle.cpp)
target_compile_definitions(test_httplib_idle PRIVATE CPPHTTPLIB_NO_EXCEPTIONS)
target_link_libraries(test_httplib_idle PRIVATE Threads::Threads)
if(WIN32)
    target_compile_definitions(test_httplib_idle PRIVATE _WIN32_WINNT=0x0A00)
    target_link_libraries(test_httplib_idle PRIVATE ws2_32 winmm)
endif()

satellite_add_pure_test(test_event_stream tests/test_event_stream.cpp
                        src/net/event_stream.cpp)
target_compile_definitions(test_event_stream PRIVATE CPPHTTPLIB_NO_EXCEPTIONS)
target_link_libraries(test_event_stream PRIVATE Threads::Threads)
if(WIN32)
    target_compile_definitions(test_event_stream PRIVATE _WIN32_WINNT=0x0A00)
    target_link_libraries(test_event_stream PRIVATE ws2_32)
endif()

# UpdateService spawns worker/timer threads, so this suite needs pthreads on
# Linux/macOS (MinGW links winpthread implicitly).
find_package(Threads REQUIRED)
target_link_libraries(test_update_service PRIVATE Threads::Threads)

# Exercises the Linux-only adapters that don't need root/uinput/D-Bus:
# JSON helpers, config persistence, XDG autostart .desktop file handling,
# and path utilities.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(test_linux_platform
        tests/test_linux_platform.cpp
        src/platform/posix/file_log.cpp
    )
    target_include_directories(test_linux_platform PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/linux
        ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/posix
    )
    target_include_directories(test_linux_platform SYSTEM PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/lib
    )
    # SATELLITE_BUILD_TESTS gates test-only seams (e.g. the synthetic
    # invokeLightbarForTest entrypoint); the symbol is elided from
    # production builds, which don't define this macro.
    target_compile_definitions(test_linux_platform PRIVATE
        CPPHTTPLIB_NO_EXCEPTIONS
        SATELLITE_BUILD_TESTS
    )
    target_link_libraries(test_linux_platform PRIVATE satellite_test_route_common)
    satellite_test_target(test_linux_platform)
    find_package(Threads REQUIRED)
    target_link_libraries(test_linux_platform PRIVATE Threads::Threads)
    add_test(NAME linux_platform COMMAND test_linux_platform)
    satellite_add_settings_test(test_autostart_entry)

    # Linux screen runtime suite: runtime dlopen loader, D-Bus sender sanitizer,
    # graceful headless probing of picture/sound/apps/keep-awake ports (zero
    # crashes or unsolicited portal dialogs), ActiveScreenSign extraction, and
    # live OpenH264 encode + whatReordering() == SaysNone + Again tiny frames
    # when libopenh264 is present.
    satellite_add_pure_test(test_linux_screen_runtime
        tests/test_linux_screen_runtime.cpp
    )
    target_link_libraries(test_linux_screen_runtime PRIVATE satellite_test_linux_screen)
    satellite_use_platform_headers(test_linux_screen_runtime)
    target_link_libraries(test_linux_screen_runtime PRIVATE OpenSSL::SSL OpenSSL::Crypto Threads::Threads ${CMAKE_DL_LIBS})

    # Linux virtual display, topology journal recovery, DMA-BUF fence, gamescope,
    # ext-image-copy-capture-v1, and PipeWire 5 ms null-sink test suite.
    satellite_add_pure_test(test_linux_vdisplay
        tests/test_linux_vdisplay.cpp
    )
    target_link_libraries(test_linux_vdisplay PRIVATE satellite_test_linux_screen)
    satellite_use_platform_headers(test_linux_vdisplay)
    target_link_libraries(test_linux_vdisplay PRIVATE OpenSSL::SSL OpenSSL::Crypto Threads::Threads ${CMAKE_DL_LIBS})

    # The tray's indicator factory, built only where the tray is: it is the one
    # place the AppIndicator constructor is named, so a library whose
    # constructor is deprecated fails this target under -Werror.
    if(SATELLITE_ENABLE_TRAY AND APPINDICATOR_FOUND)
        add_executable(test_tray_indicator
            tests/test_tray_indicator.cpp
            src/platform/linux/tray_indicator.cpp
        )
        target_include_directories(test_tray_indicator PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src
            ${APPINDICATOR_INCLUDE_DIRS} ${GTK3_INCLUDE_DIRS}
        )
        target_link_directories(test_tray_indicator PRIVATE
            ${APPINDICATOR_LIBRARY_DIRS} ${GTK3_LIBRARY_DIRS})
        target_link_libraries(test_tray_indicator PRIVATE
            ${APPINDICATOR_LIBRARIES} ${GTK3_LIBRARIES})
        satellite_test_target(test_tray_indicator)
        add_test(NAME tray_indicator COMMAND test_tray_indicator)
    endif()

    # Real-kernel uinput smoke test: plugs virtual pads through the production
    # adapter and reads them back from /dev/input as a game would, including
    # the FF_RUMBLE upload → rumble-callback round trip. A desktop takes them for
    # the person's own, so it waits to be asked (SATELLITE_TEST_REAL_DEVICES) and
    # exits 77 until then, which ctest reports as "skipped". CI asks, via sudo
    # after `modprobe uinput`: it needs a writable /dev/uinput plus permission
    # to open the created event nodes.
    add_executable(test_uinput_smoke
        tests/test_uinput_smoke.cpp
    )
    target_include_directories(test_uinput_smoke PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/linux
        ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/posix
    )
    target_include_directories(test_uinput_smoke SYSTEM PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/lib
    )
    target_compile_definitions(test_uinput_smoke PRIVATE
        CPPHTTPLIB_NO_EXCEPTIONS
        SATELLITE_BUILD_TESTS
    )
    target_link_libraries(test_uinput_smoke PRIVATE satellite_test_route_common)
    satellite_test_target(test_uinput_smoke)
    target_link_libraries(test_uinput_smoke PRIVATE Threads::Threads)
    add_test(NAME uinput_smoke COMMAND test_uinput_smoke)
    set_tests_properties(uinput_smoke PROPERTIES SKIP_RETURN_CODE 77)
endif()

# Exercises the macOS-only adapters that don't need an entitled process or a
# desktop session: config persistence under ~/Library/Application Support,
# LaunchAgent autostart plist handling, path utilities, and PIN rotation
# semantics. HOME is redirected into a per-test tmpdir by the harness, and what
# launchctl would be told is written down instead (StartedPrograms), so the
# suite never touches real user state.
if(APPLE)
    add_executable(test_macos_platform
        tests/test_macos_platform.cpp
        src/platform/posix/file_log.cpp
    )
    target_include_directories(test_macos_platform PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/macos
        ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/posix
    )
    target_include_directories(test_macos_platform SYSTEM PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/lib
    )
    # SATELLITE_BUILD_TESTS gates the backdateClockForTest seam.
    target_compile_definitions(test_macos_platform PRIVATE
        CPPHTTPLIB_NO_EXCEPTIONS
        SATELLITE_BUILD_TESTS
        MACOS_INFO_PLIST_IN="${CMAKE_CURRENT_SOURCE_DIR}/packaging/macos/Info.plist.in"
    )
    target_link_libraries(test_macos_platform PRIVATE satellite_test_route_common)
    satellite_test_target(test_macos_platform)
    find_package(Threads REQUIRED)
    target_link_libraries(test_macos_platform PRIVATE Threads::Threads)
    add_test(NAME macos_platform COMMAND test_macos_platform)
endif()

# Real-kernel IOHIDUserDevice smoke test: drives the production macOS adapter.
# The probe-fallback contract and the rumble/lightbar callback fan-out run on
# ANY Mac; actual kernel-device creation additionally needs the
# com.apple.developer.hid.virtual.device entitlement, so an unentitled process
# (CI runners, dev machines) exits 77 after the fallback assertions — wired to
# SKIP_RETURN_CODE so ctest reports "skipped", never a silent pass (mirrors
# the uinput smoke above).
if(APPLE)
    add_executable(test_mac_hid_smoke
        tests/test_mac_hid_smoke.cpp
    )
    target_include_directories(test_mac_hid_smoke PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/macos
    )
    # Gates the injectOutputReportForTest seam, like the linux platform suite.
    target_compile_definitions(test_mac_hid_smoke PRIVATE SATELLITE_BUILD_TESTS)
    target_link_libraries(test_mac_hid_smoke PRIVATE satellite_test_route_common)
    satellite_test_target(test_mac_hid_smoke)
    add_test(NAME mac_hid_smoke COMMAND test_mac_hid_smoke)
    set_tests_properties(mac_hid_smoke PROPERTIES SKIP_RETURN_CODE 77)

    # Non-skipping lock-law guardrail for macOS: pins zero tracked mutex
    # acquisitions on the Receive role across MacHidGamepadAdapter's fixed
    # slot table without requiring the virtual HID entitlement.
    add_executable(test_mac_hid_lockfree
        tests/test_mac_hid_lockfree.cpp
        src/platform/macos/mac_hid_gamepad_adapter.cpp
    )
    target_include_directories(test_mac_hid_lockfree PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/macos
    )
    target_compile_definitions(test_mac_hid_lockfree PRIVATE
        SATELLITE_BUILD_TESTS
    )
    satellite_measure_locks(test_mac_hid_lockfree)
    satellite_test_target(test_mac_hid_lockfree)
    find_package(Threads REQUIRED)
    target_link_libraries(test_mac_hid_lockfree PRIVATE
        Threads::Threads
        "-framework IOKit"
        "-framework CoreFoundation"
        "-framework CoreGraphics"
        "-framework ApplicationServices"
    )
    add_test(NAME mac_hid_lockfree COMMAND test_mac_hid_lockfree)

    add_executable(test_mac_screen_ports
        tests/test_mac_screen_ports.mm
        src/platform/macos/screen/mac_apps_port.mm
        src/platform/macos/screen/mac_display_topology.mm
        src/platform/macos/screen/mac_keep_awake_port.cpp
        src/platform/macos/screen/mac_picture_port.mm
        src/platform/macos/screen/mac_sound_port.mm
        src/platform/macos/screen/mac_vdisplay.mm
    )
    set_source_files_properties(
        tests/test_mac_screen_ports.mm
        src/platform/macos/screen/mac_apps_port.mm
        src/platform/macos/screen/mac_display_topology.mm
        src/platform/macos/screen/mac_picture_port.mm
        src/platform/macos/screen/mac_sound_port.mm
        src/platform/macos/screen/mac_vdisplay.mm
        PROPERTIES COMPILE_OPTIONS "-fobjc-arc"
    )
    target_include_directories(test_mac_screen_ports PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/macos
    )
    satellite_test_target(test_mac_screen_ports)
    target_link_libraries(test_mac_screen_ports PRIVATE
        "-framework AppKit"
        "-framework Foundation"
        "-framework IOKit"
        "-framework CoreFoundation"
        "-framework ScreenCaptureKit"
        "-framework VideoToolbox"
        "-framework CoreMedia"
        "-framework CoreVideo"
        "-framework CoreAudio"
        "-framework AudioToolbox"
        "-framework CoreGraphics"
    )
    add_test(NAME mac_screen_ports COMMAND test_mac_screen_ports)

    add_executable(test_mac_vdisplay
        tests/test_mac_vdisplay.mm
        src/platform/macos/screen/mac_display_topology.mm
        src/platform/macos/screen/mac_picture_port.mm
        src/platform/macos/screen/mac_sound_port.mm
        src/platform/macos/screen/mac_vdisplay.mm
    )
    set_source_files_properties(
        tests/test_mac_vdisplay.mm
        src/platform/macos/screen/mac_display_topology.mm
        src/platform/macos/screen/mac_picture_port.mm
        src/platform/macos/screen/mac_sound_port.mm
        src/platform/macos/screen/mac_vdisplay.mm
        PROPERTIES COMPILE_OPTIONS "-fobjc-arc"
    )
    target_include_directories(test_mac_vdisplay PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/macos
    )
    satellite_test_target(test_mac_vdisplay)
    target_link_libraries(test_mac_vdisplay PRIVATE
        "-framework AppKit"
        "-framework Foundation"
        "-framework CoreFoundation"
        "-framework ScreenCaptureKit"
        "-framework VideoToolbox"
        "-framework CoreMedia"
        "-framework CoreVideo"
        "-framework CoreAudio"
        "-framework AudioToolbox"
        "-framework CoreGraphics"
    )
    add_test(NAME mac_vdisplay COMMAND test_mac_vdisplay)
endif()

# Exercises the Windows-only adapters that don't need a desktop session,
# ViGEm bus driver, or paired client: JSON helpers, config persistence,
# HKCU\...\Run autostart, the TLS certificate pair, and path utilities. The
# suite writes to a config directory and an HKCU of its own, so it is safe to
# run on a developer machine with a Satellite installed as well as in CI.
if(WIN32)
    add_executable(test_windows_platform
        tests/test_windows_platform.cpp
        src/platform/windows/config.cpp
        src/platform/windows/globals.cpp
        src/platform/windows/app_lifecycle.cpp
        src/platform/windows/single_instance.cpp
        src/platform/windows/file_log.cpp
        src/net/pin_rotation.cpp
        src/net/pairing_keys.cpp
    )
    target_include_directories(test_windows_platform PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/windows
    )
    target_include_directories(test_windows_platform SYSTEM PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/lib
        ${CMAKE_CURRENT_SOURCE_DIR}/vigem/include
    )
    target_compile_definitions(test_windows_platform PRIVATE
        _WIN32_WINNT=0x0A00
        CPPHTTPLIB_NO_EXCEPTIONS
    )
    target_link_libraries(test_windows_platform PRIVATE satellite_test_session_plain)
    satellite_test_target(test_windows_platform)
    target_link_libraries(test_windows_platform PRIVATE
        ws2_32
        shell32
        ole32
        advapi32
        bcrypt
        crypt32
        winmm
        dbghelp
    )
    add_test(NAME windows_platform COMMAND test_windows_platform)
endif()

# A launch that finds another Satellite: the singleton mutex, the tap on the
# other one's tray window, and the wait for one on its way out, each "other
# Satellite" a thread of the test that holds the mutex.
if(WIN32)
    add_executable(test_single_instance
        tests/test_single_instance.cpp
        src/platform/windows/single_instance.cpp
    )
    target_include_directories(test_single_instance PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/windows
    )
    target_compile_definitions(test_single_instance PRIVATE
        _WIN32_WINNT=0x0A00
    )
    target_link_libraries(test_single_instance PRIVATE
        user32
        Threads::Threads
    )
    satellite_test_target(test_single_instance)
    if(MINGW)
        target_link_options(test_single_instance PRIVATE -static)
    endif()
    add_test(NAME single_instance COMMAND test_single_instance)
endif()

# Links the real vigem_adapter.cpp against an in-test fake ViGEmBus driver
# layer (the free functions from vigem.cpp) so the submit IO path can be
# exercised without the driver. Pins that submits use the SYNCHRONOUS helpers
# (never fire-and-forget) and that a DS4 EX rejection falls back to the basic
# DS4 report (the regression that silently killed PlayStation input).
if(WIN32)
    add_executable(test_vigem_adapter
        tests/test_vigem_adapter.cpp
        src/platform/windows/vigem_adapter.cpp
    )
    target_include_directories(test_vigem_adapter PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/windows
    )
    target_include_directories(test_vigem_adapter SYSTEM PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/lib
        ${CMAKE_CURRENT_SOURCE_DIR}/vigem/include
    )
    target_compile_definitions(test_vigem_adapter PRIVATE
        _WIN32_WINNT=0x0A00
    )
    target_link_libraries(test_vigem_adapter PRIVATE
        ws2_32
        user32
        setupapi
        avrt
    )
    satellite_test_target(test_vigem_adapter)
    if(MINGW)
        target_link_options(test_vigem_adapter PRIVATE -static)
    endif()
    add_test(NAME vigem_adapter COMMAND test_vigem_adapter)
endif()

# Drives the real hidmaestro_adapter.cpp against a fake provisioner whose
# "sections" are in-process anonymous file mappings, so the seqlock submit
# path, per-profile packing, the output-ring rumble/lightbar/mic-LED workers
# and the controller-audio pump in both directions are exercised without the
# driver, the helper, or elevation. Deliberately NEVER creates a real composite
# persona: doing that would install a kernel USB transport.
if(WIN32)
    add_executable(test_hidmaestro_adapter
        tests/test_hidmaestro_adapter.cpp
        src/platform/windows/hidmaestro_adapter.cpp
    )
    target_include_directories(test_hidmaestro_adapter PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/windows
    )
    target_include_directories(test_hidmaestro_adapter SYSTEM PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/lib
    )
    target_compile_definitions(test_hidmaestro_adapter PRIVATE
        _WIN32_WINNT=0x0A00
        SATELLITE_BUILD_TESTS
    )
    satellite_test_target(test_hidmaestro_adapter)
    target_link_libraries(test_hidmaestro_adapter PRIVATE
        ws2_32
        user32
    )
    if(MINGW)
        target_link_options(test_hidmaestro_adapter PRIVATE -static)
    endif()
    add_test(NAME hidmaestro_adapter COMMAND test_hidmaestro_adapter)
endif()

if(WIN32)
    add_executable(test_hidmaestro_helper_client
        tests/test_hidmaestro_helper_client.cpp
        src/platform/windows/hidmaestro_helper_client.cpp
    )
    target_include_directories(test_hidmaestro_helper_client PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/windows
    )
    target_include_directories(test_hidmaestro_helper_client SYSTEM PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/lib
    )
    target_compile_definitions(test_hidmaestro_helper_client PRIVATE
        _WIN32_WINNT=0x0A00
        CPPHTTPLIB_NO_EXCEPTIONS
        SATELLITE_BUILD_TESTS
    )
    satellite_measure_locks(test_hidmaestro_helper_client)
    target_link_libraries(test_hidmaestro_helper_client PRIVATE
        ws2_32
        user32
        shell32
        advapi32
        bcrypt
        Threads::Threads
    )
    satellite_test_target(test_hidmaestro_helper_client)
    if(MINGW)
        target_link_options(test_hidmaestro_helper_client PRIVATE -static)
    endif()
    add_test(NAME hidmaestro_helper_client COMMAND test_hidmaestro_helper_client)
endif()

# The Plug and Play behaviour the helper's device watch reads, probed with two
# software devices and no HIDMaestro driver. They are real, so it skips until it
# is asked (SATELLITE_TEST_REAL_DEVICES), as CI and scripts/hardware-selftest.ps1
# do, and then needs elevation.
if(WIN32)
    satellite_add_pure_test(test_win_registry tests/test_win_registry.cpp)
    satellite_add_pure_test(test_windows_devnode_probe tests/test_windows_devnode_probe.cpp)
    target_compile_definitions(test_windows_devnode_probe PRIVATE _WIN32_WINNT=0x0A00)
    target_link_libraries(test_windows_devnode_probe PRIVATE cfgmgr32 setupapi advapi32)
    set_tests_properties(test_windows_devnode_probe PROPERTIES SKIP_RETURN_CODE 77)
endif()

if(WIN32)
    add_executable(test_udp_receive
        tests/test_udp_receive.cpp
        src/net/datagram_receiver.cpp
        src/net/receive_wake.cpp
    )
    target_include_directories(test_udp_receive PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_compile_definitions(test_udp_receive PRIVATE
        _WIN32_WINNT=0x0A00
    )
    target_link_libraries(test_udp_receive PRIVATE
        ws2_32
        winmm
    )
    satellite_test_target(test_udp_receive)
    if(MINGW)
        target_link_options(test_udp_receive PRIVATE -static)
    endif()
    add_test(NAME udp_receive COMMAND test_udp_receive)
    add_test(NAME udp_receive_legacy COMMAND test_udp_receive --legacy)
    set_tests_properties(udp_receive_legacy PROPERTIES SKIP_RETURN_CODE 77)

    satellite_add_pure_test(test_win_screen_ports
        tests/test_win_screen_ports.cpp
    )
    target_link_libraries(test_win_screen_ports PRIVATE satellite_test_win_screen)
    satellite_use_platform_headers(test_win_screen_ports)
    target_link_libraries(test_win_screen_ports PRIVATE
        ole32 cfgmgr32 shell32 advapi32 user32 propsys uuid Threads::Threads
    )
endif()

# Robustness fuzzing (opt-in, D-series fuzz harness): drives the receiver's
# decrypt -> inner_dispatch pipeline (net/session_crypto + net/inner_dispatch
# + core SessionService) with attacker-controlled datagram bytes, asserting
# "malformed datagrams never crash or read out of bounds". Clang-only. When
# the toolchain ships the libFuzzer runtime the target is a real fuzzer
# (ASan+UBSan+fuzzer); where it doesn't (e.g. Apple Command Line Tools) it
# degrades to a corpus-replay + deterministic-sweep driver under the same
# sanitizers, so the harness still executes everywhere. The linux lane runs
# the libFuzzer build bounded (see .github/workflows/linux-ci.yml).
option(SATELLITE_FUZZ
    "Build the decrypt->dispatch fuzz harness (clang; libFuzzer when available)" OFF)
if(SATELLITE_FUZZ)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR
            "SATELLITE_FUZZ requires clang (libFuzzer/sanitizer flags); "
            "configure with CC=clang CXX=clang++.")
    endif()

    include(CheckCXXSourceCompiles)
    set(CMAKE_REQUIRED_FLAGS "-fsanitize=fuzzer")
    check_cxx_source_compiles(
        "extern \"C\" int LLVMFuzzerTestOneInput(const unsigned char*, unsigned long) { return 0; }"
        SATELLITE_HAVE_LIBFUZZER)
    unset(CMAKE_REQUIRED_FLAGS)

    add_executable(fuzz_receiver_dispatch
        tests/fuzz/fuzz_receiver_dispatch.cpp
        src/net/inner_dispatch.cpp
        src/net/session_crypto.cpp
        src/adapters/audio/opus_codec.cpp
        src/core/screen/display_strategy_policy.cpp
        src/core/screen/stream_params.cpp
        ${SATELLITE_CORE_SOURCES}
    )
    target_include_directories(fuzz_receiver_dispatch PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    # The real codec is on the harness's mic path, so attacker-chosen bytes
    # reach opus_decode rather than stopping at the reorder window; the test
    # seam is what keeps the rate limiter from closing that path after the
    # first second of fuzzing (see the harness).
    target_compile_definitions(fuzz_receiver_dispatch PRIVATE SATELLITE_BUILD_TESTS)
    satellite_link_sodium(fuzz_receiver_dispatch)
    satellite_link_opus(fuzz_receiver_dispatch)
    target_compile_options(fuzz_receiver_dispatch PRIVATE -Wall -Wextra)
    if(SATELLITE_HAVE_LIBFUZZER)
        target_compile_options(fuzz_receiver_dispatch PRIVATE
            -g -O1 -fno-omit-frame-pointer -fsanitize=fuzzer,address,undefined)
        target_link_options(fuzz_receiver_dispatch PRIVATE
            -fsanitize=fuzzer,address,undefined)
    else()
        message(STATUS "satellite: libFuzzer runtime unavailable; building the "
                       "standalone corpus-replay fuzz driver (ASan/UBSan).")
        target_compile_definitions(fuzz_receiver_dispatch PRIVATE
            SATELLITE_FUZZ_STANDALONE)
        target_compile_options(fuzz_receiver_dispatch PRIVATE
            -g -O1 -fno-omit-frame-pointer -fsanitize=address,undefined)
        target_link_options(fuzz_receiver_dispatch PRIVATE
            -fsanitize=address,undefined)
    endif()
    # The standalone driver's main runs under the tests' watch, and what ends a run is there.
    target_link_libraries(fuzz_receiver_dispatch PRIVATE satellite_test_watch)

    # Corpus regression rides ctest whenever the harness is configured:
    # libFuzzer's -runs=0 executes each seed exactly once; the standalone
    # driver replays the corpus and then its deterministic sweep.
    if(SATELLITE_HAVE_LIBFUZZER)
        add_test(NAME fuzz_receiver_dispatch_corpus COMMAND fuzz_receiver_dispatch
            -runs=0 ${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/corpus)
    else()
        add_test(NAME fuzz_receiver_dispatch_corpus COMMAND fuzz_receiver_dispatch
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/corpus)
    endif()

    # The media lane: one harness for each decoder a network peer reaches, each
    # with its own seeds, cut from tests/fixtures/screen-vectors.
    function(satellite_add_media_fuzz name seeds)
        add_executable(${name} tests/fuzz/${name}.cpp ${ARGN})
        target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_compile_options(${name} PRIVATE -Wall -Wextra -g -O1 -fno-omit-frame-pointer)
        if(SATELLITE_HAVE_LIBFUZZER)
            target_compile_options(${name} PRIVATE -fsanitize=fuzzer,address,undefined)
            target_link_options(${name} PRIVATE -fsanitize=fuzzer,address,undefined)
            set(replay_once -runs=0)
        else()
            target_compile_definitions(${name} PRIVATE SATELLITE_FUZZ_STANDALONE)
            target_compile_options(${name} PRIVATE -fsanitize=address,undefined)
            target_link_options(${name} PRIVATE -fsanitize=address,undefined)
            set(replay_once "")
        endif()
        target_link_libraries(${name} PRIVATE satellite_test_watch)
        add_test(NAME ${name}_corpus COMMAND ${name} ${replay_once}
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/media_corpus/${seeds})
    endfunction()
    satellite_add_media_fuzz(fuzz_media_open open
        src/core/screen/media_wire.cpp src/net/media_crypto.cpp)
    satellite_link_sodium(fuzz_media_open)
    satellite_add_media_fuzz(fuzz_media_ping ping src/core/screen/media_wire.cpp)
    satellite_add_media_fuzz(fuzz_media_probe_ack probe_ack
        src/core/screen/media_wire.cpp src/core/screen/stream_life.cpp
        src/core/screen/proven_address.cpp)
    satellite_add_media_fuzz(fuzz_media_report report
        src/core/screen/media_wire.cpp src/core/screen/path_estimator.cpp
        src/core/screen/path_wait.cpp src/core/screen/rate_control.cpp
        src/core/screen/send_controller.cpp src/core/screen/viewer_pace.cpp
        src/core/screen/frame_schedule.cpp)
    # Not a peer's bytes but an encoder's, read by the picture adapters' tests.
    satellite_add_media_fuzz(fuzz_media_headers headers
        src/core/screen/stream_headers.cpp src/core/screen/bitstream_vui.cpp)
endif()

# Command-line reference viewer for the media lane (development builds only).
if(SATELLITE_VERSION_DISPLAY MATCHES "-dev$")
    add_executable(screen_viewer
        tools/screen_viewer/main.cpp
        src/core/screen/media_wire.cpp
        src/core/screen/frame_parity.cpp
        src/core/screen/bitstream_vui.cpp
        src/core/screen/stream_headers.cpp
        src/net/media_crypto.cpp
        src/net/session_crypto.cpp
        src/adapters/screen/gf_kernel.cpp
        src/adapters/screen/mac_bitstream.cpp
        src/adapters/screen/mac_pattern.cpp
    )
    target_include_directories(screen_viewer PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_include_directories(screen_viewer SYSTEM PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/lib
    )
    target_compile_definitions(screen_viewer PRIVATE
        CPPHTTPLIB_OPENSSL_SUPPORT
    )
    if(WIN32)
        target_compile_definitions(screen_viewer PRIVATE _WIN32_WINNT=0x0A00)
        target_link_libraries(screen_viewer PRIVATE ws2_32 crypt32 avrt)
    elseif(APPLE)
        target_link_libraries(screen_viewer PRIVATE
            "-framework CoreFoundation"
            "-framework Security"
        )
    endif()
    satellite_test_warnings(screen_viewer)
    satellite_link_sodium(screen_viewer)
    target_link_libraries(screen_viewer PRIVATE
        satellite_platform_sys
        OpenSSL::SSL
        OpenSSL::Crypto
        Threads::Threads
    )
endif()

# The Cast sender: finding Cast devices, proving that one is genuine, and speaking to the
# receiver on it. Added here to the app, to what the tests share and to the target that
# measures the locks. Where there is no app nothing has looked for OpenSSL.
if(TARGET satellite)
    set(SATELLITE_CAST_SOURCES
        ${SATELLITE_CAST_MEDIA_SOURCES}
        src/core/cast/proto_wire.cpp
        src/core/cast/cast_message.cpp
        src/core/cast/cast_session.cpp
        src/core/cast/device_auth.cpp
        src/core/cast/platform_messages.cpp
        src/core/cast/receiver_messages.cpp
        src/core/cast/webrtc_sdp.cpp
        src/net/cast_certificates.cpp
        src/net/cast_development.cpp
        src/net/cast_device_auth.cpp
        src/net/cast_directory.cpp
        src/net/cast_link.cpp
        src/net/cast_querier.cpp
        src/net/cast_roots.cpp
        src/net/cast_roster.cpp
        src/net/cast_search.cpp
        src/net/cast_visit.cpp
        src/net/dtls_transport.cpp
        src/net/mdns_records.cpp
        src/net/screen_crypto_adapter.cpp
        src/net/socket_wait.cpp
        src/adapters/cast/cast_control.cpp
    )
    target_sources(satellite PRIVATE ${SATELLITE_CAST_SOURCES} src/app/cast_host.cpp)
    target_sources(satellite_test_shared PRIVATE
        ${SATELLITE_CAST_SOURCES}
        src/net/mdns_protocol.cpp
        src/app/cast_media_bridge.cpp
        src/app/screen_host.cpp
    )
    target_link_libraries(satellite_test_shared PUBLIC OpenSSL::SSL OpenSSL::Crypto)
    if(WIN32)
        # SATELLITE_CAST_MEDIA_SOURCES are already compiled into
        # satellite_test_lockstats_shared; compile only the remaining Cast
        # control sources into test_lock_laws.
        set(SATELLITE_LOCK_LAW_CAST_EXTRA ${SATELLITE_CAST_SOURCES})
        list(REMOVE_ITEM SATELLITE_LOCK_LAW_CAST_EXTRA ${SATELLITE_CAST_MEDIA_SOURCES})
        target_sources(test_lock_laws PRIVATE
            ${SATELLITE_LOCK_LAW_CAST_EXTRA} src/net/mdns_protocol.cpp)
    else()
        target_sources(test_lock_laws PRIVATE
            ${SATELLITE_CAST_SOURCES} src/net/mdns_protocol.cpp)
    endif()

    add_library(satellite_test_fake_cast STATIC tests/fake_cast_device.cpp)
    target_include_directories(satellite_test_fake_cast PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/tests
    )
    satellite_use_platform_headers(satellite_test_fake_cast)
    satellite_test_warnings(satellite_test_fake_cast)
    if(NOT APPLE)
        target_link_libraries(satellite_test_fake_cast INTERFACE
            $<$<NOT:$<BOOL:$<TARGET_PROPERTY:SATELLITE_MEASURES_LOCKS>>>:satellite_test_shared>)
        if(WIN32)
            target_link_libraries(satellite_test_fake_cast INTERFACE
                $<$<BOOL:$<TARGET_PROPERTY:SATELLITE_MEASURES_LOCKS>>:satellite_test_lockstats_shared>)
        endif()
    endif()
    target_link_libraries(satellite_test_fake_cast PUBLIC
        OpenSSL::SSL
        OpenSSL::Crypto
        Threads::Threads
    )
    if(WIN32)
        target_link_libraries(satellite_test_fake_cast PUBLIC ws2_32)
    endif()

    set(SATELLITE_CAST_TESTS
        test_cast_message test_cast_auth_messages test_cast_certificates test_cast_device_auth
        test_cast_development test_mdns_records test_cast_directory test_cast_roster
        test_cast_platform_messages test_cast_receiver_messages test_cast_session
        test_socket_wait test_cast_querier test_cast_search test_cast_link test_cast_visit
        test_cast_control test_cast_host test_webrtc_sdp test_stun_ice
        test_rtp_packetizer test_rtcp_wire test_cast_feedback test_srtp test_dtls_transport
    )
    foreach(cast_test IN LISTS SATELLITE_CAST_TESTS)
        satellite_add_pure_test(${cast_test} tests/${cast_test}.cpp)
        satellite_use_platform_headers(${cast_test})
    endforeach()
    target_sources(test_cast_host PRIVATE src/app/cast_host.cpp)
    # The screen's owner with this port, as test_screen_service has it with the others.
    foreach(cast_svc_test IN ITEMS test_screen_cast test_cast_media)
        satellite_add_pure_test(${cast_svc_test} tests/${cast_svc_test}.cpp)
        target_link_libraries(${cast_svc_test} PRIVATE satellite_test_session_plain)
        satellite_use_platform_headers(${cast_svc_test})
    endforeach()
    foreach(cast_test IN ITEMS test_cast_search test_cast_link test_cast_visit test_cast_control
            test_screen_cast test_cast_media test_lock_laws test_idle_wakeups
            test_screen_hot_threads)
        target_link_libraries(${cast_test} PRIVATE satellite_test_fake_cast)
    endforeach()
    foreach(cast_test IN ITEMS test_cast_certificates test_mdns_records test_cast_directory
            test_webrtc_sdp)
        target_compile_definitions(${cast_test} PRIVATE
            CAST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/cast")
    endforeach()
endif()
if(SATELLITE_FUZZ AND TARGET satellite)
    satellite_add_media_fuzz(fuzz_cast_message ../cast_corpus/message
        src/core/cast/proto_wire.cpp src/core/cast/cast_message.cpp)
    satellite_add_media_fuzz(fuzz_cast_auth ../cast_corpus/auth
        src/core/cast/proto_wire.cpp src/core/cast/device_auth.cpp
        src/net/cast_certificates.cpp src/net/cast_device_auth.cpp src/net/cast_roots.cpp)
    satellite_add_media_fuzz(fuzz_cast_records ../cast_corpus/records
        src/net/cast_directory.cpp src/net/mdns_protocol.cpp src/net/mdns_records.cpp)
    satellite_add_media_fuzz(fuzz_cast_words ../cast_corpus/words
        src/core/cast/proto_wire.cpp src/core/cast/cast_message.cpp src/core/cast/device_auth.cpp
        src/core/cast/platform_messages.cpp src/core/cast/receiver_messages.cpp
        src/core/cast/cast_session.cpp)
    satellite_add_media_fuzz(fuzz_webrtc_sdp ../cast_corpus/sdp
        src/core/cast/webrtc_sdp.cpp)
    satellite_add_media_fuzz(fuzz_stun_wire ../cast_corpus/stun
        src/core/cast/sha1_hmac.cpp src/core/cast/stun_wire.cpp src/core/cast/ice_lite.cpp)
    satellite_add_media_fuzz(fuzz_rtcp_wire ../cast_corpus/rtcp
        src/core/cast/rtcp_wire.cpp)
    satellite_add_media_fuzz(fuzz_srtp_unprotect ../cast_corpus/srtp
        src/core/cast/rtcp_wire.cpp src/core/cast/sha1_hmac.cpp
        src/core/cast/srtp_math.cpp src/net/srtp_session.cpp)
    satellite_add_media_fuzz(fuzz_sctp_codec ../cast_corpus/sctp
        src/core/cast/sha1_hmac.cpp src/core/cast/sctp_codec.cpp)
    foreach(cast_fuzz IN ITEMS fuzz_cast_message fuzz_cast_auth fuzz_cast_records fuzz_cast_words
            fuzz_webrtc_sdp fuzz_stun_wire fuzz_rtcp_wire fuzz_srtp_unprotect fuzz_sctp_codec)
        target_link_libraries(${cast_fuzz} PRIVATE OpenSSL::Crypto)
    endforeach()
    satellite_link_sodium(fuzz_cast_auth)
endif()

# Parallel ctest scheduling metadata: tests that touch OS-global state, run
# real-time 60 fps media-lane pacing / congestion loops, or assert strict
# idle/scheduling timing run serially; isolated unit, codec, route and UI
# suites run in parallel with COST hints so longer ones start first.
foreach(serial_test IN ITEMS
    windows_platform
    single_instance
    test_windows_devnode_probe
    uinput_smoke
    idle_wakeups
    test_screen_lanes
    test_screen_sender
    test_screen_service
    test_screen_hot_threads
    test_screen_cast
    test_cast_media
    test_picture_link
    lock_laws
    frame_path_bench_smoke
    frame_path_bench_lockstats_smoke
    test_httplib_idle
    test_audio_guard_worker
    stuck_test_computes_says_where
    stuck_test_computes_fails
    stuck_test_waits_says_where
    stuck_test_waits_fails
    stuck_test_holdsStdout_says_where
    stuck_test_holdsStdout_fails
    stuck_test_holdsStderr_says_where
    stuck_test_holdsStderr_fails
    stuck_test_counts_from_case_start
)
    if(TEST ${serial_test})
        set_tests_properties(${serial_test} PROPERTIES RUN_SERIAL TRUE)
    endif()
endforeach()
if(TEST hidmaestro_helper_client)
    set_tests_properties(hidmaestro_helper_client PROPERTIES COST 30)
endif()
if(TEST hidmaestro_adapter)
    set_tests_properties(hidmaestro_adapter PROPERTIES COST 10)
endif()
if(TEST test_send_controller)
    set_tests_properties(test_send_controller PROPERTIES COST 10)
endif()
if(TEST web_screen_ui)
    set_tests_properties(web_screen_ui PROPERTIES COST 8)
endif()
if(TEST test_cast_control)
    set_tests_properties(test_cast_control PROPERTIES COST 8)
endif()

# ── Clean-room GameStream / Sunshine / Apollo / Vibepollo host front end ─────
if(TARGET satellite)
    set(SATELLITE_GAMESTREAM_SOURCES
        src/gamestream/gs_trust_store.cpp
        src/gamestream/gs_pairing.cpp
        src/gamestream/gs_mdns.cpp
        src/gamestream/gs_http_server.cpp
        src/gamestream/gs_rtsp_server.cpp
        src/gamestream/gs_video_sender.cpp
        src/gamestream/gs_audio_sender.cpp
        src/gamestream/gs_control_server.cpp
        src/gamestream/gs_host.cpp
        src/net/tls.cpp
    )
    add_library(satellite_gamestream STATIC ${SATELLITE_GAMESTREAM_SOURCES})
    target_link_libraries(satellite_gamestream PUBLIC satellite_platform_sys)
    target_include_directories(satellite_gamestream PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(satellite_gamestream PRIVATE
        CPPHTTPLIB_NO_EXCEPTIONS
        CPPHTTPLIB_OPENSSL_SUPPORT
    )
    if(WIN32)
        target_compile_definitions(satellite_gamestream PRIVATE _WIN32_WINNT=0x0A00)
    endif()
    satellite_test_warnings(satellite_gamestream)
    satellite_link_opus(satellite_gamestream PUBLIC)
    satellite_link_sodium(satellite_gamestream PUBLIC)
    target_link_libraries(satellite_gamestream PUBLIC OpenSSL::SSL OpenSSL::Crypto Threads::Threads)
    if(WIN32)
        target_link_libraries(satellite_gamestream PUBLIC ws2_32 crypt32 avrt)
    elseif(APPLE)
        target_link_libraries(satellite_gamestream PUBLIC
            "-framework CoreFoundation" "-framework Security")
    endif()

    target_sources(satellite PRIVATE src/gamestream/gs_satellite_adapter.cpp)
    if(NOT APPLE)
        target_link_libraries(satellite PRIVATE satellite_gamestream)
    endif()

    if(TARGET test_lock_laws)
        # Compile GameStream sources directly into test_lock_laws so TrackedMutex
        # carries SATELLITE_LOCK_STATS instrumentation without ODR mismatch.
        target_sources(test_lock_laws PRIVATE
            ${SATELLITE_GAMESTREAM_SOURCES}
            src/gamestream/gs_satellite_adapter.cpp
        )
        target_compile_definitions(test_lock_laws PRIVATE
            CPPHTTPLIB_OPENSSL_SUPPORT
        )
        if(WIN32)
            target_link_libraries(test_lock_laws PRIVATE crypt32)
        elseif(APPLE)
            target_link_libraries(test_lock_laws PRIVATE "-framework Security")
        endif()
    endif()

    foreach(gs_test IN ITEMS
        test_gamestream_trust_store
        test_gamestream_pairing
        test_gamestream_http
        test_gamestream_rtsp
        test_gamestream_media
        test_gamestream_control
    )
        add_executable(${gs_test}
            tests/${gs_test}.cpp
            src/net/mdns_protocol.cpp
        )
        if(gs_test STREQUAL "test_gamestream_pairing")
            target_sources(${gs_test} PRIVATE tests/given_back_memory.cpp)
        endif()
        if(gs_test STREQUAL "test_gamestream_http")
            target_sources(${gs_test} PRIVATE src/net/mdns_records.cpp)
            target_compile_definitions(${gs_test} PRIVATE
                CPPHTTPLIB_NO_EXCEPTIONS
                CPPHTTPLIB_OPENSSL_SUPPORT
            )
        endif()
        if(WIN32)
            target_compile_definitions(${gs_test} PRIVATE _WIN32_WINNT=0x0A00)
            if(MINGW)
                target_link_options(${gs_test} PRIVATE -static)
            endif()
        endif()
        target_include_directories(${gs_test} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_link_libraries(${gs_test} PRIVATE satellite_gamestream)
        satellite_test_target(${gs_test})
        add_test(NAME ${gs_test} COMMAND ${gs_test})
    endforeach()

    add_executable(test_gamestream_adapter
        tests/test_gamestream_adapter.cpp
        src/gamestream/gs_satellite_adapter.cpp
        src/net/mdns_protocol.cpp
    )
    target_compile_definitions(test_gamestream_adapter PRIVATE
        CPPHTTPLIB_NO_EXCEPTIONS
        CPPHTTPLIB_OPENSSL_SUPPORT
    )
    if(WIN32)
        target_compile_definitions(test_gamestream_adapter PRIVATE _WIN32_WINNT=0x0A00)
        if(MINGW)
            target_link_options(test_gamestream_adapter PRIVATE -static)
        endif()
    endif()
    target_include_directories(test_gamestream_adapter PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    satellite_use_platform_headers(test_gamestream_adapter)
    target_link_libraries(test_gamestream_adapter PRIVATE
        satellite_gamestream
        satellite_test_session_plain
    )
    satellite_test_target(test_gamestream_adapter)
    add_test(NAME test_gamestream_adapter COMMAND test_gamestream_adapter)

    # ── Protocol v8 Multi-Stream, Cast SCTP, SAT-P0-5, Protocol v7 Golden & satdisplay Tests ──
    add_executable(test_multistream_fanout
        tests/test_multistream_fanout.cpp
        src/adapters/screen/encode_pipeline_pool.cpp
        src/adapters/screen/audio_capture_hub.cpp
        src/adapters/screen/pc_sound_encoder.cpp
        src/adapters/audio/opus_codec.cpp
        src/core/screen/encode_budget.cpp
        src/core/screen/stream_params.cpp
        src/core/screen/display_strategy_policy.cpp
        src/core/screen/media_wire.cpp
        src/platform/windows/screen/win_pcm_convert.cpp
    )
    target_include_directories(test_multistream_fanout PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    satellite_use_platform_headers(test_multistream_fanout)
    satellite_test_target(test_multistream_fanout)
    add_test(NAME test_multistream_fanout COMMAND test_multistream_fanout)

    foreach(sup_test IN ITEMS
        test_audio_pipeline_supervisor
        test_picture_pipeline_supervisor
        test_cast_session_supervisor
        test_screen_self_check_runner
        test_screen_collaborators
    )
        add_executable(${sup_test}
            tests/${sup_test}.cpp
            src/app/audio_pipeline_supervisor.cpp
            src/app/cast_media_bridge.cpp
            src/app/cast_session_supervisor.cpp
            src/app/external_media_bridge.cpp
            src/app/physical_blanking_coordinator.cpp
            src/app/picture_pipeline_supervisor.cpp
            src/app/screen_lane_coordinator.cpp
            src/app/screen_library_catalog.cpp
            src/app/screen_projection_builder.cpp
            src/app/screen_self_check_runner.cpp
            src/core/cast/cast_meta_channel.cpp
            src/core/cast/cast_feedback.cpp
            src/core/cast/sctp_codec.cpp
            src/core/cast/sha1_hmac.cpp
            src/core/cast/webrtc_sdp.cpp
        )
        target_include_directories(${sup_test} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        satellite_use_platform_headers(${sup_test})
        if(WIN32)
            target_compile_definitions(${sup_test} PRIVATE _WIN32_WINNT=0x0A00)
            if(MINGW)
                target_link_options(${sup_test} PRIVATE -static)
            endif()
        endif()
        satellite_test_target(${sup_test})
        add_test(NAME ${sup_test} COMMAND ${sup_test})
    endforeach()

    add_executable(test_satdisplay_protocol
        tests/test_satdisplay_protocol.cpp
        src/core/screen/satdisplay_protocol.cpp
        drivers/satdisplay/core/edid.cpp
        drivers/satdisplay/core/identity.cpp
        drivers/satdisplay/core/modes.cpp
        drivers/satdisplay/core/published.cpp
        drivers/satdisplay/core/lease_book.cpp
    )
    target_include_directories(test_satdisplay_protocol PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/drivers/satdisplay
    )
    satellite_test_target(test_satdisplay_protocol)
    add_test(NAME test_satdisplay_protocol COMMAND test_satdisplay_protocol)

    add_executable(test_sctp_codec
        tests/test_sctp_codec.cpp
        src/core/cast/sctp_codec.cpp
        src/core/cast/sha1_hmac.cpp
    )
    target_include_directories(test_sctp_codec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    satellite_test_target(test_sctp_codec)
    add_test(NAME test_sctp_codec COMMAND test_sctp_codec)

    add_executable(test_display_rect_mailbox
        tests/test_display_rect_mailbox.cpp
    )
    target_include_directories(test_display_rect_mailbox PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    satellite_test_target(test_display_rect_mailbox)
    add_test(NAME test_display_rect_mailbox COMMAND test_display_rect_mailbox)

    add_executable(test_protocol7_golden_vectors
        tests/test_protocol7_golden_vectors.cpp
        src/core/screen/media_wire.cpp
    )
    target_include_directories(test_protocol7_golden_vectors PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    satellite_test_target(test_protocol7_golden_vectors)
    add_test(NAME test_protocol7_golden_vectors COMMAND test_protocol7_golden_vectors)

    # ERR-R4-05: exclude test_allocation_laws on ASan/TSan builds where the
    # sanitizer runtime owns global operator new/delete.
    if(NOT CMAKE_CXX_FLAGS MATCHES "fsanitize=(address|thread)")
        add_executable(test_allocation_laws
            tests/test_allocation_laws.cpp
        )
        target_include_directories(test_allocation_laws PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_compile_definitions(test_allocation_laws PRIVATE SATELLITE_BUILD_TESTS)
        satellite_use_platform_headers(test_allocation_laws)
        if(WIN32)
            target_compile_definitions(test_allocation_laws PRIVATE _WIN32_WINNT=0x0A00)
            if(MINGW)
                target_link_options(test_allocation_laws PRIVATE -static)
            endif()
        endif()
        target_link_libraries(test_allocation_laws PRIVATE
            satellite_test_session_seams
        )
        satellite_test_target(test_allocation_laws)
        add_test(NAME test_allocation_laws COMMAND test_allocation_laws)
    endif()

    if(WIN32)
        add_executable(test_satdisplay_ring
            tests/test_satdisplay_ring.cpp
            src/core/screen/satdisplay_protocol.cpp
            src/platform/windows/screen/satdisplay_ring_reader.cpp
            drivers/satdisplay/frames/frame_ring.cpp
            drivers/satdisplay/frames/ring_writer.cpp
        )
        target_include_directories(test_satdisplay_ring PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src
            ${CMAKE_CURRENT_SOURCE_DIR}/drivers/satdisplay
        )
        target_compile_definitions(test_satdisplay_ring PRIVATE _WIN32_WINNT=0x0A00)
        # d3d11/dxgi linked ONLY on this WARP test target, never on satellite.exe!
        target_link_libraries(test_satdisplay_ring PRIVATE d3d11 dxgi)
        if(MINGW)
            target_link_options(test_satdisplay_ring PRIVATE -static)
        endif()
        satellite_test_target(test_satdisplay_ring)
        add_test(NAME test_satdisplay_ring COMMAND test_satdisplay_ring)
    endif()
endif()

find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    add_test(NAME architecture_laws
        COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_architecture_laws.py)
endif()

# Every program made here keeps to itself (tests/hermetic.h), and a new one cannot forget to, but
#   satellite                  is the product,
#   screen_viewer              is a tool that plays what any Satellite sends,
#   xinput_monitor             is a tool that reads the pads of the PC,
#   dish_bench                 is a tool that plays a paired dish to the Satellite that runs here;
#                              CTest has it check its own encryption only,
#   bench_win_capture_latency  measures the PC's own screen, by hand,
#   test_stuck_on_purpose      has none of the product in it, and is killed, which would leave its
#                              folder behind.
function(satellite_keep_programs_to_themselves)
    get_property(programs DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
    list(REMOVE_ITEM programs satellite screen_viewer xinput_monitor dish_bench
        bench_win_capture_latency test_stuck_on_purpose)
    foreach(program IN LISTS programs)
        get_target_property(kind ${program} TYPE)
        if(kind STREQUAL "EXECUTABLE" AND APPLE)
            # There the link line alone says whose static objects are made first, and options come
            # first on it.
            target_link_options(${program} PRIVATE $<TARGET_OBJECTS:satellite_test_hermetic>)
            set_property(TARGET ${program} APPEND PROPERTY
                LINK_DEPENDS $<TARGET_OBJECTS:satellite_test_hermetic>)
            add_dependencies(${program} satellite_test_hermetic)
        elseif(kind STREQUAL "EXECUTABLE")
            target_link_libraries(${program} PRIVATE satellite_test_hermetic)
        endif()
    endforeach()
endfunction()
# Once the whole file is read, so that it reaches a program wherever one is added.
cmake_language(DEFER CALL satellite_keep_programs_to_themselves)

# Behind that call, to fail if it ever misses what comes last.
satellite_add_pure_test(test_hermetic tests/test_hermetic.cpp)
# What a person's environment may hold, to be gone in the test.
set_tests_properties(test_hermetic PROPERTIES ENVIRONMENT "DISPLAY=:0;WAYLAND_DISPLAY=wayland-0;\
SWAYSOCK=/nowhere/sway-ipc.sock;HYPRLAND_INSTANCE_SIGNATURE=theirs;SATELLITE_CONFIG_DIR=theirs")
satellite_add_pure_test(test_hermetic_refusals tests/test_hermetic_refusals.cpp)
if(WIN32)
    target_link_libraries(test_hermetic_refusals PRIVATE cfgmgr32 ole32 runtimeobject shell32 uuid winhttp)
elseif(APPLE)
    target_link_libraries(test_hermetic_refusals PRIVATE "-framework AppKit" "-framework CoreGraphics"
        "-framework ServiceManagement" "-framework UserNotifications" objc)
endif()
add_test(NAME hermetic_refusals_each COMMAND ${CMAKE_COMMAND}
    -DPROGRAM=$<TARGET_FILE:test_hermetic_refusals>
    -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/try_refusals.cmake)
if(CMAKE_CXX_FLAGS MATCHES "-fsanitize=")
    target_compile_definitions(test_hermetic PRIVATE SATELLITE_TEST_SANITIZED)
    target_compile_definitions(test_hermetic_refusals PRIVATE SATELLITE_TEST_SANITIZED)
endif()

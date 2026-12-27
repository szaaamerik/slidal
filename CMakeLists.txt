cmake_minimum_required(VERSION 3.21)
project(slidal LANGUAGES C CXX)

set(SLIDAL_BUILD_VERSION "" CACHE STRING "Version shown in the About dialog")
option(SLIDAL_RELEASE_BUILD "Show the version as a release" OFF)

set_property(SOURCE src/main.cpp PROPERTY COMPILE_DEFINITIONS
    "SLIDAL_BUILD_VERSION=\"${SLIDAL_BUILD_VERSION}\""
    "SLIDAL_RELEASE_BUILD=$<BOOL:${SLIDAL_RELEASE_BUILD}>"
)

option(SLIDAL_STATIC_CRT "Link the Windows CRT statically for distribution" OFF)
if(SLIDAL_STATIC_CRT)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
else()
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(BUILD_TESTING OFF CACHE INTERNAL "" FORCE)

include(third_party/CMakeLists.txt)

add_executable(slidal WIN32
    src/main.cpp
    src/controllers/app-window-controller.cpp
    src/controllers/collaboration_controller.cpp
    src/controllers/connect_controller.cpp
    src/core/connect/receiver.cpp
    src/core/tidal/auth.cpp
    src/core/last_fm/auth.cpp
    src/core/last_fm/playback_reporter.cpp
    src/core/last_fm/reporting.cpp
    src/core/last_fm/request.cpp
    src/core/tidal/token_store.cpp
    src/core/tidal/url_policy.cpp
    src/core/tidal/share_link.cpp
    src/core/tidal/json_api.cpp
    src/core/tidal/models.cpp
    src/core/tidal/credits.cpp
    src/core/tidal/client.cpp
    src/core/tidal/response_cache.cpp
    src/core/tidal/favorites.cpp
    src/core/tidal/collaboration.cpp
    src/core/tidal/lyrics.cpp
    src/core/tidal/playback.cpp
    src/core/tidal/radio.cpp
    src/core/audio/stream_source.cpp
    src/core/audio/dash_stream.cpp
    src/core/audio/flac_decoder.cpp
    src/core/audio/equalizer.cpp
    src/core/audio/audio_engine.cpp
    src/core/audio/audio_output.cpp
    src/core/image/image_store.cpp
    src/controllers/cover_loader.cpp
    src/controllers/card_rows.cpp
    src/controllers/dynamic_feed_loader.cpp
    src/controllers/feed_module_controller.cpp
    src/controllers/personal_mixes_loader.cpp
    src/controllers/library_controller.cpp
    src/controllers/library_pages_controller.cpp
    src/controllers/album_controller.cpp
    src/controllers/artist_controller.cpp
    src/controllers/artist_credits_controller.cpp
    src/controllers/search_controller.cpp
    src/controllers/equalizer_controller.cpp
    src/controllers/audio_output_controller.cpp
    src/controllers/player/kawarp.cpp
    src/controllers/player_controller.cpp
    src/controllers/player/audio_playback.cpp
    src/controllers/player/connect_mirror.cpp
    src/controllers/player/connect_queue.cpp
    src/controllers/player/playback_queue.cpp
    src/controllers/player/queue_model.cpp
    src/controllers/player/queue_metadata_loader.cpp
    src/controllers/player/system_media_controller.cpp
    src/controllers/player/video_playback.cpp
    src/core/tidal/activity.cpp
    src/controllers/activity_controller.cpp
    src/controllers/radio_controller.cpp
    src/controllers/credits_controller.cpp
    src/controllers/lyrics_controller.cpp
    src/controllers/playlist_controller.cpp
    src/controllers/settings_controller.cpp
    src/controllers/update_controller.cpp
    src/core/audio/aac_decoder.cpp
    src/core/audio/fmp4_demux.cpp
    src/core/audio/fmp4_decoder.cpp
    src/core/settings/settings_store.cpp
    src/core/recents_store.cpp
    src/core/updates.cpp)

cmake_host_system_information(RESULT HOST_LOGICAL_CORES QUERY NUMBER_OF_LOGICAL_CORES)

if(NOT HOST_LOGICAL_CORES OR HOST_LOGICAL_CORES LESS 1)
    set(HOST_LOGICAL_CORES 4)
endif()

set(SLIDAL_UI_COMPILATION_UNITS "${HOST_LOGICAL_CORES}" CACHE STRING "Number of generated Slint C++ compilation units")
option(SLIDAL_PRECOMPILE_WINDOW_HEADER "Precompile the generated window header for multi-file UI builds" ON)

set(slidal_slint_target slidal)
if(SLIDAL_UI_COMPILATION_UNITS GREATER 1)
    set(slidal_slint_target slidal_window)
    add_library(slidal_window OBJECT)
    target_link_libraries(slidal_window PUBLIC Slint::Slint)
    set_property(TARGET slidal_window PROPERTY LINKER_LANGUAGE CXX)
    target_link_libraries(slidal PRIVATE slidal_window)
    target_precompile_headers(slidal_window PRIVATE <slint.h>)
    if(SLIDAL_PRECOMPILE_WINDOW_HEADER)
        target_precompile_headers(slidal_window PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/app-window.h")
    endif()
    if(MSVC)
        target_compile_definitions(slidal_window PRIVATE NOMINMAX)
        target_compile_options(slidal_window PRIVATE /utf-8 /permissive- /bigobj)
    endif()
endif()

set_target_properties(${slidal_slint_target} PROPERTIES
    SLINT_TRANSLATION_DOMAIN slidal
    SLINT_BUNDLE_TRANSLATIONS "${CMAKE_CURRENT_SOURCE_DIR}/translations"
    SLINT_NO_DEFAULT_TRANSLATION_CONTEXT TRUE
    SLINT_EMBED_RESOURCES embed-files)
slint_target_sources(${slidal_slint_target} slint-project.json COMPILATION_UNITS ${SLIDAL_UI_COMPILATION_UNITS})

target_precompile_headers(slidal PRIVATE
    <algorithm>
    <chrono>
    <memory>
    <string>
    <unordered_map>
    <vector>
    <slint.h>
    <cpr/cpr.h>
    <simdjson.h>)

if (MSVC)
    target_compile_definitions(slidal PRIVATE NOMINMAX)
    target_compile_options(slidal PRIVATE /utf-8 /permissive- /MP)
endif()
target_include_directories(slidal PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/third_party ${CMAKE_CURRENT_SOURCE_DIR}/resources)

target_link_libraries(slidal PRIVATE Slint::Slint saucer::saucer ap4 cpr::cpr ada::ada simdjson::simdjson keychain mbedtls pugixml::pugixml faad)
corrosion_import_crate(MANIFEST_PATH "${CMAKE_CURRENT_SOURCE_DIR}/crates/connect_receiver/Cargo.toml" LOCKED)
if (WIN32 AND SLIDAL_STATIC_CRT)
    corrosion_add_target_rustflags(slidal_connect_receiver "-Ctarget-feature=+crt-static")
endif()
target_link_libraries(slidal PRIVATE slidal_connect_receiver)

# On Windows, copy the Slint DLL next to the application binary so that it's found.
if (WIN32)
    add_custom_target(slidal_slint_runtime
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:slint_cpp-shared>" "$<TARGET_FILE_DIR:slidal>"
        DEPENDS slint_cpp-shared
        VERBATIM)
    add_dependencies(slidal slidal_slint_runtime)
    target_include_directories(slidal PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/platform/windows")
    target_sources(slidal PRIVATE platform/windows/slidal.rc src/core/autostart_win.cpp src/core/clipboard_win.cpp src/core/app_paths_win.cpp src/core/text_collation_win.cpp src/core/text_initials_win.cpp src/core/file_picker_win.cpp src/core/webview_runtime_win.cpp src/core/media/media_controls_win.cpp src/core/media/taskbar_toolbar_win.cpp src/core/power/power_monitor_win.cpp src/core/audio/default_device_monitor_win.cpp src/core/video/video_engine_win.cpp src/core/video/frame_swizzle.cpp src/core/single_instance_win.cpp)
    target_link_libraries(slidal PRIVATE comctl32 dwmapi shell32 advapi32 windowsapp powrprof gdi32 user32 ole32 mfplat mfuuid d3d11 dxgi)
elseif (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    corrosion_import_crate(MANIFEST_PATH "${CMAKE_CURRENT_SOURCE_DIR}/crates/clipboard_bridge/Cargo.toml" LOCKED)
    target_sources(slidal PRIVATE src/core/autostart_linux.cpp src/core/clipboard_linux.cpp src/core/app_paths_linux.cpp src/core/text_collation_linux.cpp src/core/text_initials_linux.cpp src/core/webview_runtime_linux.cpp src/core/single_instance_linux.cpp
        src/core/power/power_monitor_linux.cpp src/core/audio/default_device_monitor_linux.cpp
        src/core/video/video_engine_linux.cpp src/core/file_picker_linux.cpp src/core/portal_request.cpp
        src/core/media/media_controls_linux.cpp src/core/tray_host_linux.cpp)
    target_link_libraries(slidal PRIVATE slidal_clipboard_bridge PkgConfig::SLIDAL_GLIB PkgConfig::SLIDAL_GIO PkgConfig::SLIDAL_WEBVIEW)
    if (SLIDAL_PULSE_FOUND)
        target_compile_definitions(slidal PRIVATE SLIDAL_HAVE_PULSE)
        target_link_libraries(slidal PRIVATE PkgConfig::SLIDAL_PULSE)
    endif()
    if (SLIDAL_GSTREAMER_FOUND)
        target_compile_definitions(slidal PRIVATE SLIDAL_HAVE_GSTREAMER)
        target_link_libraries(slidal PRIVATE PkgConfig::SLIDAL_GSTREAMER)
    endif()

    include(platform/linux/install.cmake)
endif()

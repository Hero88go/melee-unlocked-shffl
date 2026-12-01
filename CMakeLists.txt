# SHFFL for Melee Unlocked: a plugin (MU_PLUGIN_API 1) the game loads from Mods/Plugins/SHFFL.
# Builds mu_media.dll (the panel, the media thread, Together), MeleeUnlockedMedia.exe (the media window),
# MeleeUnlockedStream.exe (Library streaming, peer to peer) and the Together and stream wire unit tests. Windows, Visual Studio 2022, x64.
# SPDX-License-Identifier: GPL-2.0-or-later
cmake_minimum_required(VERSION 3.20)
project(melee_unlocked_music_video LANGUAGES C CXX)

if(NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "SHFFL builds with Visual Studio 2022 for x64 (the game's Windows build)")
endif()

# The game's CPU baseline (AVX2 or SSE2). The plugin runs on both games; SSE2 is the safe default.
set(MU_CPU_BASELINE "SSE2" CACHE STRING "AVX2 or SSE2")
set(MU_ARCH_FLAG "")
if(MU_CPU_BASELINE STREQUAL "AVX2")
  set(MU_ARCH_FLAG "/arch:AVX2")
endif()
# Test builds only: an exported interface version or a Dear ImGui version other than the game's (refusal tests).
set(MU_MEDIA_TEST_API "" CACHE STRING "test only: the exported mu_plugin_api")
set(MU_MEDIA_TEST_IMGUI "" CACHE STRING "test only: the Dear ImGui version the plugin claims")

# Same sources, same bytes: no time stamps in the binaries (the release zip's SHA-256 is pinned in the catalog).
add_compile_options(/Brepro)
add_link_options(/Brepro)

set(SDK "${CMAKE_CURRENT_SOURCE_DIR}/sdk")
set(TP "${CMAKE_CURRENT_SOURCE_DIR}/third_party")
set(SRC "${CMAKE_CURRENT_SOURCE_DIR}/src")

# The plugin: the feature's code with its own copy of Dear ImGui (the game's exact version; it draws in the game's
# context with the game's allocator).
add_library(mu_media SHARED
  "${SRC}/plugin_main.cpp" "${SRC}/media_control.cpp" "${SRC}/media_panel.cpp" "${SRC}/media_lyrics.cpp" "${SRC}/media_art.cpp"
  "${SRC}/media_system.cpp" "${SRC}/media_sync.cpp" "${SRC}/stream_control.cpp" "${SRC}/stream_wire.cpp"
  "${TP}/imgui/imgui.cpp" "${TP}/imgui/imgui_draw.cpp" "${TP}/imgui/imgui_tables.cpp" "${TP}/imgui/imgui_widgets.cpp")
target_include_directories(mu_media PRIVATE "${SRC}" "${SDK}/host" "${SDK}/gx" "${TP}/imgui" "${TP}")
target_compile_features(mu_media PRIVATE cxx_std_17)
target_compile_definitions(mu_media PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS UNICODE _UNICODE)
if(MU_MEDIA_TEST_API)
  target_compile_definitions(mu_media PRIVATE MU_MEDIA_TEST_API=${MU_MEDIA_TEST_API})
endif()
if(MU_MEDIA_TEST_IMGUI)
  target_compile_definitions(mu_media PRIVATE MU_MEDIA_TEST_IMGUI="${MU_MEDIA_TEST_IMGUI}")
endif()
target_compile_options(mu_media PRIVATE /EHsc /utf-8 ${MU_ARCH_FLAG})
target_link_libraries(mu_media PRIVATE ole32 shell32 user32 winhttp windowsapp)

# The media window (WebView2, the native players).
add_executable(MeleeUnlockedMedia WIN32 "${SRC}/media_exe.cpp" "${SRC}/media_window.cpp" "${SRC}/media_native.cpp"
  "${SRC}/media_native_video.cpp" "${SRC}/media_sync.cpp")
target_include_directories(MeleeUnlockedMedia PRIVATE "${SRC}" "${SDK}/host" "${TP}/webview2/include" "${TP}")
target_compile_features(MeleeUnlockedMedia PRIVATE cxx_std_17)
target_compile_definitions(MeleeUnlockedMedia PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS UNICODE _UNICODE)
target_compile_options(MeleeUnlockedMedia PRIVATE /EHsc /utf-8)
target_link_libraries(MeleeUnlockedMedia PRIVATE "${TP}/webview2/x64/WebView2LoaderStatic.lib"
  ole32 shlwapi version advapi32 user32 mfplat mfuuid urlmon d3d11 dxgi)

# The Library stream: the one process that touches streamed audio (the game process only carries the 190-byte
# rendezvous). Started hidden by the plugin with pipes for its stdin and stdout; no console, no window.
add_executable(MeleeUnlockedStream WIN32 "${SRC}/stream_exe.cpp" "${SRC}/stream_wire.cpp")
target_include_directories(MeleeUnlockedStream PRIVATE "${SRC}" "${TP}")
target_compile_features(MeleeUnlockedStream PRIVATE cxx_std_17)
target_compile_definitions(MeleeUnlockedStream PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS UNICODE _UNICODE)
target_compile_options(MeleeUnlockedStream PRIVATE /EHsc /utf-8)
target_link_libraries(MeleeUnlockedStream PRIVATE ws2_32 winmm)

# Together's state machine, by itself.
enable_testing()
add_executable(port_media_sync_test "${CMAKE_CURRENT_SOURCE_DIR}/tests/media_sync_test.cpp" "${SRC}/media_sync.cpp")
target_include_directories(port_media_sync_test PRIVATE "${SRC}")
target_compile_features(port_media_sync_test PRIVATE cxx_std_17)
target_compile_options(port_media_sync_test PRIVATE /EHsc)
add_test(NAME port_media_sync COMMAND port_media_sync_test)

# The stream's wire formats and checks, by themselves.
add_executable(port_stream_wire_test "${CMAKE_CURRENT_SOURCE_DIR}/tests/stream_wire_test.cpp" "${SRC}/stream_wire.cpp")
target_include_directories(port_stream_wire_test PRIVATE "${SRC}")
target_compile_features(port_stream_wire_test PRIVATE cxx_std_17)
target_compile_options(port_stream_wire_test PRIVATE /EHsc)
add_test(NAME port_stream_wire COMMAND port_stream_wire_test)

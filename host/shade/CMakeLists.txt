# SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
# SPDX-License-Identifier: GPL-3.0-only

# shade, the Windows host (README.md). Built only on Windows, with
# -DGHOST_BUILD_SHADE=ON and packaging/windows/shade/vcpkg.json as the
# vcpkg manifest.

find_package(OpenSSL REQUIRED)

# vcpkg's x264 port ships a pkg-config module, no CMake package.
find_path(X264_INCLUDE_DIR x264.h REQUIRED)
find_library(X264_LIBRARY NAMES libx264 x264 REQUIRED)

# The session's audio is Opus (gdp-spec.md §10).
find_package(Opus CONFIG REQUIRED)

# What every shade process shares.
add_library(shade_common STATIC
  common/log.cpp
  common/win_util.cpp
)
target_include_directories(shade_common PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(shade_common PUBLIC
  WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE
  _WIN32_WINNT=0x0A00 # Windows 10 / Server 2016 and later
)
target_compile_options(shade_common PUBLIC /W4 /permissive- /utf-8)

# The service <-> session channel (proto/shade_control.proto). shade.exe
# compiles its own copy (service/build.rs).
set(SHADE_PROTO_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/proto")
file(MAKE_DIRECTORY "${SHADE_PROTO_GEN_DIR}")
add_custom_command(
  OUTPUT "${SHADE_PROTO_GEN_DIR}/shade_control.pb.cc" "${SHADE_PROTO_GEN_DIR}/shade_control.pb.h"
  COMMAND "${Protobuf_PROTOC_EXECUTABLE}" "--cpp_out=${SHADE_PROTO_GEN_DIR}"
    "--proto_path=${CMAKE_CURRENT_SOURCE_DIR}/proto" "${CMAKE_CURRENT_SOURCE_DIR}/proto/shade_control.proto"
  DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/proto/shade_control.proto"
  COMMENT "Generating shade_control.pb.{h,cc}"
)
# shade-session <-> its clipboard helper (proto/shade_files.proto).
add_custom_command(
  OUTPUT "${SHADE_PROTO_GEN_DIR}/shade_files.pb.cc" "${SHADE_PROTO_GEN_DIR}/shade_files.pb.h"
  COMMAND "${Protobuf_PROTOC_EXECUTABLE}" "--cpp_out=${SHADE_PROTO_GEN_DIR}"
    "--proto_path=${CMAKE_CURRENT_SOURCE_DIR}/proto" "${CMAKE_CURRENT_SOURCE_DIR}/proto/shade_files.proto"
  DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/proto/shade_files.proto"
  COMMENT "Generating shade_files.pb.{h,cc}"
)

# The token verifier on its own, so the test links it without the rest.
add_library(shade_token STATIC session/token.cpp)
target_link_libraries(shade_token PUBLIC shade_common OpenSSL::Crypto)

# Lossless refinement's host side (session/refine/), on its own so the test
# links it without the rest.
add_library(shade_refine STATIC
  session/refine/refiner.cpp
  session/refine/tile_source.cpp
  session/refine/tile_tracker.cpp
)
target_link_libraries(shade_refine PUBLIC shade_common gdp)

# Rate control and FEC policy (session/rate/), pure logic, on its own so the
# tests link it without the rest.
add_library(shade_rate STATIC
  session/rate/fec_controller.cpp
  session/rate/path_rate_estimator.cpp
  session/rate/rate_controller.cpp
)
target_link_libraries(shade_rate PUBLIC shade_common gdp)

add_executable(shade-session
  session/main.cpp
  session/service_channel.cpp
  session/session_server.cpp
  session/session_cert.cpp
  session/video_pipeline.cpp
  "${SHADE_PROTO_GEN_DIR}/shade_control.pb.cc"
  "${SHADE_PROTO_GEN_DIR}/shade_files.pb.cc"
  session/audio/audio_pipeline.cpp
  session/audio/microphone.cpp
  session/capture/cursor_convert.cpp
  session/capture/dxgi_duplication.cpp
  session/clipboard/user_clipboard.cpp
  session/capture/gdi_capture.cpp
  session/encode/color_convert.cpp
  session/encode/x264_encoder.cpp
  session/files/client_files.cpp
  session/files/clipboard_helper.cpp
  session/files/client_file_reads.cpp
  session/files/client_file_tree.cpp
  session/files/file_receiver.cpp
  session/files/file_sender.cpp
  session/files/files_helper.cpp
  session/files/helper_pipe.cpp
  session/files/session_files.cpp
  session/files/user_token.cpp
  session/report/report_cli.cpp
  session/report/report_server.cpp
  session/input/input_injector.cpp
)
target_include_directories(shade-session PRIVATE "${X264_INCLUDE_DIR}" "${SHADE_PROTO_GEN_DIR}")
target_link_libraries(shade-session PRIVATE
  shade_common
  shade_token
  shade_refine
  shade_rate
  gdp
  OpenSSL::Crypto
  "${X264_LIBRARY}"
  Opus::opus
  d3d11 dxgi shcore winmm wtsapi32 ole32 shell32 userenv powrprof
)

# A headless session client for testing shade-session where spectre can't
# run (tools/shade_probe.cpp).
add_executable(shade-probe tools/shade_probe.cpp)
target_link_libraries(shade-probe PRIVATE shade_common gdp)

add_executable(shade_token_test tests/token_test.cpp)
target_link_libraries(shade_token_test PRIVATE shade_token)
add_test(NAME shade_token_test COMMAND shade_token_test)

add_executable(shade_refine_test tests/refine_test.cpp)
target_link_libraries(shade_refine_test PRIVATE shade_refine)
add_test(NAME shade_refine_test COMMAND shade_refine_test)

foreach(t rate_controller path_rate_estimator fec_controller)
  add_executable(shade_${t}_test tests/${t}_test.cpp)
  target_link_libraries(shade_${t}_test PRIVATE shade_rate)
  add_test(NAME shade_${t}_test COMMAND shade_${t}_test)
endforeach()

# The viewer's copied files as Explorer's file descriptors want them
# (session/files/client_file_tree.*), on their own.
add_executable(shade_client_file_tree_test tests/client_file_tree_test.cpp session/files/client_file_tree.cpp)
target_link_libraries(shade_client_file_tree_test PRIVATE shade_common gdp)
add_test(NAME shade_client_file_tree_test COMMAND shade_client_file_tree_test)

# ghost-wrds.dll, the RDS protocol provider (wrds/dllmain.cpp). It loads
# into TermService's svchost, so it takes nothing from shade_common or
# vcpkg: system libraries and the static CRT only.
add_library(ghost-wrds SHARED
  wrds/dllmain.cpp
  wrds/config.cpp
  wrds/connection.cpp
  wrds/input_devices.cpp
  wrds/license.cpp
  wrds/pipe_link.cpp
  wrds/protocol_manager.cpp
  wrds/wrds_log.cpp
  wrds/ghost-wrds.def
)
target_compile_definitions(ghost-wrds PRIVATE
  WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE _WIN32_WINNT=0x0A00
)
target_compile_options(ghost-wrds PRIVATE /W4 /permissive- /utf-8)
set_property(TARGET ghost-wrds PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
target_link_libraries(ghost-wrds PRIVATE ole32 advapi32 bcrypt cfgmgr32 swdevice)

# ghost-audio.dll, the audio devices of GDP sessions (audio/dllmain.cpp): a
# Remote Desktop audio endpoint enumerator. It loads into the session's
# programs and the audio engine, so, like ghost-wrds, system libraries and
# the static CRT only.
add_library(ghost-audio SHARED
  audio/dllmain.cpp
  audio/audio_log.cpp
  audio/capture_endpoint.cpp
  audio/devices.cpp
  audio/render_endpoint.cpp
  audio/ghost-audio.def
)
target_compile_definitions(ghost-audio PRIVATE
  WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE _WIN32_WINNT=0x0A00
)
target_compile_options(ghost-audio PRIVATE /W4 /permissive- /utf-8)
set_property(TARGET ghost-audio PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
target_link_libraries(ghost-audio PRIVATE ole32 advapi32)

# The provider against a stand-in for TermService (tests/wrds_test.cpp),
# built from the same sources with a test pipe of its own.
add_executable(wrds_test
  tests/wrds_test.cpp
  wrds/config.cpp
  wrds/connection.cpp
  wrds/input_devices.cpp
  wrds/license.cpp
  wrds/pipe_link.cpp
  wrds/protocol_manager.cpp
  wrds/wrds_log.cpp
)
target_include_directories(wrds_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(wrds_test PRIVATE
  WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE _WIN32_WINNT=0x0A00
)
target_compile_options(wrds_test PRIVATE /W4 /permissive- /utf-8
  "/FI${CMAKE_CURRENT_SOURCE_DIR}/tests/wrds_test_config.h")
set_property(TARGET wrds_test PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
target_link_libraries(wrds_test PRIVATE ole32 advapi32 bcrypt crypt32 cfgmgr32 swdevice)
add_test(NAME wrds_test COMMAND wrds_test)

# ghost-idd.dll, the display of GDP sessions (idd/driver.cpp, ghost-idd.inf):
# a UMDF indirect display driver. It needs the WDK, which CMake fetches
# into the build directory as Microsoft's NuGet package, pinned; or name an
# unpacked one (its c directory) with GHOST_WDK_DIR.
set(GHOST_WDK_VERSION 10.0.26100.6584)
set(GHOST_WDK_SHA256 c393d03dfb640b5c92f546b32f6770ef68cd3aaf691956e7d66d8e2c28a1b55e)
set(GHOST_WDK_DIR "${CMAKE_BINARY_DIR}/packages/wdk.x64/c" CACHE PATH "The WDK: an unpacked Microsoft.Windows.WDK.x64 package's c directory")
if(NOT EXISTS "${GHOST_WDK_DIR}/Include/wdf")
  set(_wdk_pkg "${CMAKE_BINARY_DIR}/packages/wdk.x64.${GHOST_WDK_VERSION}.zip")
  message(STATUS "Fetching the WDK ${GHOST_WDK_VERSION} (NuGet, about 100 MB)")
  file(DOWNLOAD
    "https://api.nuget.org/v3-flatcontainer/microsoft.windows.wdk.x64/${GHOST_WDK_VERSION}/microsoft.windows.wdk.x64.${GHOST_WDK_VERSION}.nupkg"
    "${_wdk_pkg}" EXPECTED_HASH SHA256=${GHOST_WDK_SHA256} SHOW_PROGRESS)
  file(ARCHIVE_EXTRACT INPUT "${_wdk_pkg}" DESTINATION "${CMAKE_BINARY_DIR}/packages/wdk.x64")
endif()
set(_wdk_kit "10.0.26100.0")
add_library(ghost-idd SHARED idd/driver.cpp)
target_include_directories(ghost-idd PRIVATE
  "${GHOST_WDK_DIR}/Include/wdf/umdf/2.25"
  "${GHOST_WDK_DIR}/Include/${_wdk_kit}/um/iddcx/1.4"
)
# IddCx 1.4, the first with remote session drivers (Windows 10 1903 and
# later), on UMDF 2.25, the oldest whose headers today's IddCx headers build
# with (Windows 10 1809 and later).
target_compile_definitions(ghost-idd PRIVATE
  UNICODE _UNICODE _WIN32_WINNT=0x0A00
  UMDF_VERSION_MAJOR=2 UMDF_VERSION_MINOR=25
  IDDCX_VERSION_MAJOR=1 IDDCX_VERSION_MINOR=4 IDDCX_MINIMUM_VERSION_REQUIRED=4
)
# C4471, C4324: in the WDF headers.
target_compile_options(ghost-idd PRIVATE /W4 /permissive- /utf-8 /wd4471 /wd4324)
set_property(TARGET ghost-idd PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
target_link_libraries(ghost-idd PRIVATE
  "${GHOST_WDK_DIR}/Lib/wdf/umdf/x64/2.25/WdfDriverStubUm.lib"
  "${GHOST_WDK_DIR}/Lib/${_wdk_kit}/um/x64/iddcx/1.4/iddcxstub.lib"
  d3d11 dxgi avrt ole32 ntdll
)
# The driver package beside it: the INF, for shade to sign and install.
add_custom_command(TARGET ghost-idd POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/idd/ghost-idd.inf" "$<TARGET_FILE_DIR:ghost-idd>/ghost-idd.inf")

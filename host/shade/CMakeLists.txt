# SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
# SPDX-License-Identifier: GPL-3.0-only

# shade, the Windows host (README.md). Built only on Windows, with
# -DGHOST_BUILD_SHADE=ON and packaging/windows/shade/vcpkg.json as the
# vcpkg manifest.

find_package(OpenSSL REQUIRED)

# vcpkg's x264 port ships a pkg-config module, no CMake package.
find_path(X264_INCLUDE_DIR x264.h REQUIRED)
find_library(X264_LIBRARY NAMES libx264 x264 REQUIRED)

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

# The token verifier on its own, so the test links it without the rest.
add_library(shade_token STATIC session/token.cpp)
target_link_libraries(shade_token PUBLIC shade_common OpenSSL::Crypto)

add_executable(shade-session
  session/main.cpp
  session/service_channel.cpp
  session/session_server.cpp
  session/session_cert.cpp
  session/video_pipeline.cpp
  "${SHADE_PROTO_GEN_DIR}/shade_control.pb.cc"
  session/capture/cursor_convert.cpp
  session/capture/dxgi_duplication.cpp
  session/capture/gdi_capture.cpp
  session/encode/color_convert.cpp
  session/encode/x264_encoder.cpp
  session/input/input_injector.cpp
)
target_include_directories(shade-session PRIVATE "${X264_INCLUDE_DIR}" "${SHADE_PROTO_GEN_DIR}")
target_link_libraries(shade-session PRIVATE
  shade_common
  shade_token
  gdp
  OpenSSL::Crypto
  "${X264_LIBRARY}"
  d3d11 dxgi winmm
)

# A headless session client for testing shade-session where spectre can't
# run (tools/shade_probe.cpp).
add_executable(shade-probe tools/shade_probe.cpp)
target_link_libraries(shade-probe PRIVATE shade_common gdp)

add_executable(shade_token_test tests/token_test.cpp)
target_link_libraries(shade_token_test PRIVATE shade_token)
add_test(NAME shade_token_test COMMAND shade_token_test)

# ghost-wrds.dll, the RDS protocol provider (wrds/dllmain.cpp). It loads
# into TermService's svchost, so it takes nothing from shade_common or
# vcpkg: system libraries and the static CRT only.
add_library(ghost-wrds SHARED
  wrds/dllmain.cpp
  wrds/config.cpp
  wrds/connection.cpp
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
target_link_libraries(ghost-wrds PRIVATE ole32 advapi32 bcrypt)

# The provider against a stand-in for TermService (tests/wrds_test.cpp),
# built from the same sources with a test pipe of its own.
add_executable(wrds_test
  tests/wrds_test.cpp
  wrds/config.cpp
  wrds/connection.cpp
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
target_link_libraries(wrds_test PRIVATE ole32 advapi32 bcrypt crypt32)
add_test(NAME wrds_test COMMAND wrds_test)

cmake_minimum_required(VERSION 3.20)
project(TailRemotePve LANGUAGES C)

# tailremote-pve: the TailRemote Linux host (HTTP API, WebRTC sessions, encoders, web viewer)
# built against VM framebuffer capture/input instead of Wayland. Host sources are compiled
# straight from ../linux; only the platform seams below are replaced at link time.

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

set(TR_LINUX_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../linux")
set(TR_SHARED_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../shared")

set(TAILRTC_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(TAILRTC_CRYPTO_BACKEND "openssl" CACHE STRING "" FORCE)
set(TAILRTC_DTLS_SERVER_ONLY ON CACHE BOOL "" FORCE)
add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../tailrtc" "${CMAKE_CURRENT_BINARY_DIR}/tailrtc")

find_package(PkgConfig REQUIRED)
find_package(OpenSSL 3 REQUIRED COMPONENTS Crypto)
pkg_check_modules(X264 IMPORTED_TARGET x264)
pkg_check_modules(GIO REQUIRED IMPORTED_TARGET gio-2.0 gio-unix-2.0)

if(NOT DEFINED TAILREMOTE_VERSION)
  set(TAILREMOTE_VERSION "0.3.3")
endif()

set(CMAKE_C_FLAGS_RELEASE "-O2 -DNDEBUG")

set(TR_WARN -Wall -Wextra -Werror $<$<C_COMPILER_ID:GNU>:-Wno-format-truncation>)

add_library(pve_tailopus STATIC "${TR_SHARED_DIR}/TailOpus.c")
target_include_directories(pve_tailopus PUBLIC "${TR_SHARED_DIR}")

add_library(pve_tailhttp STATIC
  "${TR_LINUX_DIR}/src/tailhttp/tailhttp.c"
  "${TR_LINUX_DIR}/src/tailhttp/tailhttp_request.c"
  "${TR_LINUX_DIR}/src/tailhttp/tailhttp_response.c"
)
target_include_directories(pve_tailhttp
  PUBLIC "${TR_LINUX_DIR}/src"
  PRIVATE "${TR_SHARED_DIR}"
)
target_compile_definitions(pve_tailhttp PRIVATE _GNU_SOURCE)
target_compile_options(pve_tailhttp PRIVATE ${TR_WARN})
target_link_libraries(pve_tailhttp PRIVATE pthread)

# Reused unchanged from the Linux host.
set(TR_REUSED_SOURCES
  ${TR_LINUX_DIR}/src/tr_json.c
  ${TR_LINUX_DIR}/src/tr_proc.c
  ${TR_LINUX_DIR}/src/tr_settings.c
  ${TR_LINUX_DIR}/src/tr_tailscale.c
  ${TR_LINUX_DIR}/src/wol/tr_wol.c
  ${TR_LINUX_DIR}/src/wol/tr_wol_cache.c
  ${TR_LINUX_DIR}/src/wol/tr_wol_relay.c
  ${TR_LINUX_DIR}/src/host/tr_host.c
  ${TR_LINUX_DIR}/src/host/tr_host_http.c
  ${TR_LINUX_DIR}/src/host/tr_host_status.c
  ${TR_LINUX_DIR}/src/host/tr_host_media.c
  ${TR_LINUX_DIR}/src/host/tr_host_offer.c
  ${TR_LINUX_DIR}/src/host/tr_host_sessions.c
  ${TR_LINUX_DIR}/src/encoder/tr_encoder.c
  ${TR_LINUX_DIR}/src/encoder/tr_encoder_nvenc.c
  ${TR_LINUX_DIR}/src/encoder/tr_encoder_nvenc_probe.c
  ${TR_LINUX_DIR}/src/encoder/tr_encoder_vaapi.c
  ${TR_LINUX_DIR}/src/encoder/tr_vaapi_device.c
  ${TR_LINUX_DIR}/src/encoder/tr_vaapi_upload.c
  ${TR_LINUX_DIR}/src/encoder/tr_vaapi_bitstream.c
  ${TR_LINUX_DIR}/src/encoder/tr_vaapi_buffers.c
)
# GCC 13 + _FORTIFY_SOURCE=3 (Ubuntu default) false positive on the bounded read() loop in
# tr_host_generate_random_hex (length is clamped to the buffer two lines earlier).
set_source_files_properties(${TR_LINUX_DIR}/src/host/tr_host.c PROPERTIES COMPILE_OPTIONS "-Wno-stringop-overflow")
# Software encode path: x264 glue + RGB->I420 converter/scaler (scalar, SSE2, runtime-dispatched
# AVX2; the AVX2 file selects its ISA with a target pragma, so no global -m flags are needed).
set(TR_X264_SOURCES
  ${TR_LINUX_DIR}/src/encoder/tr_encoder_x264.c
  ${TR_LINUX_DIR}/src/encoder/tr_rgb2yuv.c
  ${TR_LINUX_DIR}/src/encoder/tr_rgb2yuv_sse2.c
  ${TR_LINUX_DIR}/src/encoder/tr_rgb2yuv_avx2.c
)
if(X264_FOUND)
  list(APPEND TR_REUSED_SOURCES ${TR_X264_SOURCES})
  # The colour converter is the hot loop of the software path.
  set_source_files_properties(${TR_X264_SOURCES} PROPERTIES COMPILE_OPTIONS "-O3")
else()
  message(WARNING "libx264 not found: GPU-less nodes will have no video encoder")
endif()

# VM backend: replaces Wayland capture/input, PipeWire audio and desktop integrations.
set(PVE_CORE_SOURCES
  src/rfb.c
  src/damage.c
  src/qmp.c
  src/qdbus.c
  src/vm.c
  src/keymap.c
)
set(PVE_SEAM_SOURCES
  src/vm_capture.c
  src/vm_input.c
  src/vm_audio.c
  src/vm_transfer.c
  src/pve_stubs.c
)

add_library(pve_core STATIC ${PVE_CORE_SOURCES})
target_include_directories(pve_core PUBLIC src)
target_compile_definitions(pve_core PRIVATE _GNU_SOURCE)
target_compile_options(pve_core PRIVATE ${TR_WARN})
target_link_libraries(pve_core PUBLIC OpenSSL::Crypto PkgConfig::GIO pthread)

add_executable(tailremote-pve ${TR_REUSED_SOURCES} ${PVE_SEAM_SOURCES} src/pve_main.c)
target_include_directories(tailremote-pve PRIVATE
  src
  "${TR_LINUX_DIR}/include"
  "${TR_LINUX_DIR}/src"
  "${TR_SHARED_DIR}"
)
target_compile_definitions(tailremote-pve PRIVATE
  TAILREMOTE_VERSION="${TAILREMOTE_VERSION}"
  TAILREMOTE_HAS_VAAPI=1
  _GNU_SOURCE
)
if(X264_FOUND)
  target_compile_definitions(tailremote-pve PRIVATE TAILREMOTE_HAS_X264=1)
  target_link_libraries(tailremote-pve PRIVATE PkgConfig::X264)
endif()
target_compile_options(tailremote-pve PRIVATE ${TR_WARN})
target_link_libraries(tailremote-pve PRIVATE
  pve_core tailrtc pve_tailopus pve_tailhttp dl pthread m
)

install(TARGETS tailremote-pve RUNTIME DESTINATION bin)
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/../web/" DESTINATION share/tailremote-pve/web)
install(FILES packaging/tailremote-pve.service DESTINATION lib/systemd/system)

include(CTest)
if(BUILD_TESTING)
  add_executable(test_pve_keymap tests/test_keymap.c)
  target_link_libraries(test_pve_keymap PRIVATE pve_core)
  target_compile_options(test_pve_keymap PRIVATE ${TR_WARN})
  add_test(NAME pve_keymap COMMAND test_pve_keymap)

  add_executable(test_pve_rfb tests/test_rfb.c)
  target_link_libraries(test_pve_rfb PRIVATE pve_core)
  target_compile_definitions(test_pve_rfb PRIVATE _GNU_SOURCE)
  target_compile_options(test_pve_rfb PRIVATE ${TR_WARN})
  add_test(NAME pve_rfb COMMAND test_pve_rfb)

  add_executable(test_pve_qdbus tests/test_qdbus.c)
  target_link_libraries(test_pve_qdbus PRIVATE pve_core)
  target_compile_definitions(test_pve_qdbus PRIVATE _GNU_SOURCE)
  target_compile_options(test_pve_qdbus PRIVATE ${TR_WARN})
  add_test(NAME pve_qdbus COMMAND test_pve_qdbus)

  if(X264_FOUND)
    add_executable(test_pve_x264 tests/test_x264.c ${TR_X264_SOURCES})
    target_include_directories(test_pve_x264 PRIVATE "${TR_LINUX_DIR}/include")
    target_compile_definitions(test_pve_x264 PRIVATE _GNU_SOURCE)
    target_compile_options(test_pve_x264 PRIVATE ${TR_WARN})
    target_link_libraries(test_pve_x264 PRIVATE PkgConfig::X264 pthread m)
    add_test(NAME pve_x264 COMMAND test_pve_x264)

    # Sizing benchmark (not a test): ./bench_pve_x264 [frames]
    add_executable(bench_pve_x264 tests/bench_x264.c ${TR_X264_SOURCES})
    target_include_directories(bench_pve_x264 PRIVATE "${TR_LINUX_DIR}/include" "${TR_LINUX_DIR}/src/encoder")
    target_compile_definitions(bench_pve_x264 PRIVATE _GNU_SOURCE)
    target_compile_options(bench_pve_x264 PRIVATE ${TR_WARN} -O3) # reference code as built originally
    target_link_libraries(bench_pve_x264 PRIVATE PkgConfig::X264 pthread m)
  endif()

  # Converter/scaler exactness: every SIMD path against the original scalar code (no x264 needed).
  add_executable(test_pve_rgb2yuv tests/test_rgb2yuv.c
    ${TR_LINUX_DIR}/src/encoder/tr_rgb2yuv.c
    ${TR_LINUX_DIR}/src/encoder/tr_rgb2yuv_sse2.c
    ${TR_LINUX_DIR}/src/encoder/tr_rgb2yuv_avx2.c)
  target_include_directories(test_pve_rgb2yuv PRIVATE "${TR_LINUX_DIR}/src/encoder")
  target_compile_definitions(test_pve_rgb2yuv PRIVATE _GNU_SOURCE)
  target_compile_options(test_pve_rgb2yuv PRIVATE ${TR_WARN})
  target_link_libraries(test_pve_rgb2yuv PRIVATE pthread)
  add_test(NAME pve_rgb2yuv COMMAND test_pve_rgb2yuv)
endif()

cmake_minimum_required(VERSION 3.16)
project(playos-compositor C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

# ── Find dependencies ──────────────────────────────────────────
find_package(PkgConfig REQUIRED)

pkg_check_modules(WAYLAND_SERVER wayland-server REQUIRED)
pkg_check_modules(WLROOTS wlroots-0.20 REQUIRED)
# wlroots 0.20 — use add_definitions for unstable API access
add_definitions(-DWLR_USE_UNSTABLE)
pkg_check_modules(PIXMAN pixman-1 REQUIRED)
pkg_check_modules(XKBCOMMON xkbcommon REQUIRED)
pkg_check_modules(WAYLAND_PROTOCOLS wayland-protocols REQUIRED)
pkg_check_modules(LIBDRM libdrm REQUIRED)
pkg_check_modules(EGL egl REQUIRED)
pkg_check_modules(GLES2 glesv2 REQUIRED)

# Device profile API (Sprint 88/S89) — reserved input action mapping.
find_library(PLAYOS_LIB playos HINTS
    ${CMAKE_SYSROOT}/usr/lib
    ${CMAKE_CURRENT_SOURCE_DIR}/../playos-platform-api/build
    ${CMAKE_CURRENT_SOURCE_DIR}/../playos-platform-api/install/lib)
if(NOT PLAYOS_LIB)
    message(FATAL_ERROR "libplayos not found — build playos-platform-api first")
endif()
find_path(PLAYOS_INCLUDE_DIR playos/playos_device.h HINTS
    ${CMAKE_SYSROOT}/usr/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../playos-platform-api/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../playos-platform-api/install/include)
if(NOT PLAYOS_INCLUDE_DIR)
    message(FATAL_ERROR "playos headers not found — build playos-platform-api first")
endif()

# ── Wayland scanner for protocols ──────────────────────────────
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)

set(PROTOCOL_DIR "${CMAKE_CURRENT_SOURCE_DIR}/protocols")
set(PROTOCOL_XML  "${PROTOCOL_DIR}/playos-v1.xml")

# System xdg-shell protocol
pkg_get_variable(WAYLAND_PROTOCOLS_DIR wayland-protocols pkgdatadir)
set(XDG_SHELL_XML "${WAYLAND_PROTOCOLS_DIR}/stable/xdg-shell/xdg-shell.xml")

set(GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/gen")
file(MAKE_DIRECTORY ${GEN_DIR})

# Generate server headers and code from playos-v1.xml
add_custom_command(
    OUTPUT ${GEN_DIR}/playos-v1-protocol.h ${GEN_DIR}/playos-v1-protocol.c
    COMMAND ${WAYLAND_SCANNER} server-header ${PROTOCOL_XML} ${GEN_DIR}/playos-v1-protocol.h
    COMMAND ${WAYLAND_SCANNER} private-code  ${PROTOCOL_XML} ${GEN_DIR}/playos-v1-protocol.c
    DEPENDS ${PROTOCOL_XML}
    COMMENT "Generating Wayland protocol code from playos-v1.xml"
)

# Generate xdg-shell protocol header (wlroots requires it)
add_custom_command(
    OUTPUT ${GEN_DIR}/xdg-shell-protocol.h ${GEN_DIR}/xdg-shell-protocol.c
    COMMAND ${WAYLAND_SCANNER} server-header ${XDG_SHELL_XML} ${GEN_DIR}/xdg-shell-protocol.h
    COMMAND ${WAYLAND_SCANNER} private-code  ${XDG_SHELL_XML} ${GEN_DIR}/xdg-shell-protocol.c
    DEPENDS ${XDG_SHELL_XML}
    COMMENT "Generating xdg-shell protocol code"
)

# ── Compositor source files ────────────────────────────────────
set(COMPOSITOR_SOURCES
    src/main.c
    src/compositor.c
    src/trusted_client.c
    src/playos_manager.c
    src/state_machine.c
    src/compositor_ipc.c
    src/overlay_manager.c
    src/text_input.c
    src/system_button.c
    src/input.c
    src/readiness.c
    src/diagnostics.c
    src/gpu_discovery.c
    src/gpu_score.c
    src/drm_backend.c
    src/output_modes.c
    src/renderer_gbm_egl.c
    src/perf_stats.c
    ${GEN_DIR}/playos-v1-protocol.h
    ${GEN_DIR}/playos-v1-protocol.c
    ${GEN_DIR}/xdg-shell-protocol.h
    ${GEN_DIR}/xdg-shell-protocol.c
)

add_executable(playos-compositor ${COMPOSITOR_SOURCES})

target_include_directories(playos-compositor PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${PLAYOS_INCLUDE_DIR}
    ${GEN_DIR}
    ${WAYLAND_SERVER_INCLUDE_DIRS}
    ${WLROOTS_INCLUDE_DIRS}
    ${PIXMAN_INCLUDE_DIRS}
    ${XKBCOMMON_INCLUDE_DIRS}
    ${WAYLAND_PROTOCOLS_INCLUDE_DIRS}
    ${LIBDRM_INCLUDE_DIRS}
    ${EGL_INCLUDE_DIRS}
    ${GLES2_INCLUDE_DIRS}
)

target_link_directories(playos-compositor PRIVATE
    ${WLROOTS_LIBRARY_DIRS}
    ${WAYLAND_SERVER_LIBRARY_DIRS}
    ${PIXMAN_LIBRARY_DIRS}
    ${XKBCOMMON_LIBRARY_DIRS}
    ${LIBDRM_LIBRARY_DIRS}
    ${EGL_LIBRARY_DIRS}
    ${GLES2_LIBRARY_DIRS}
)

target_link_libraries(playos-compositor PRIVATE
    ${PLAYOS_LIB}
    ${WLROOTS_LIBRARIES}
    ${WAYLAND_SERVER_LIBRARIES}
    ${PIXMAN_LIBRARIES}
    ${XKBCOMMON_LIBRARIES}
    ${LIBDRM_LIBRARIES}
    ${EGL_LIBRARIES}
    ${GLES2_LIBRARIES}
)

target_compile_definitions(playos-compositor PRIVATE
    _POSIX_C_SOURCE=199309L
    _DEFAULT_SOURCE
)

# ── Compiler flags ─────────────────────────────────────────────
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(playos-compositor PRIVATE -Wall -Wextra)
endif()

# ── Installation ───────────────────────────────────────────────
install(TARGETS playos-compositor RUNTIME DESTINATION bin)

# ── Tests ──────────────────────────────────────────────────────
option(BUILD_TESTS "Build test programs" ON)

if(BUILD_TESTS)
    enable_testing()
    add_subdirectory(tools/test-client)

    # GPU-selection scoring unit test (Sprint 13 T1): synthetic vendor data,
    # no DRM/Wayland dependencies.
    add_executable(gpu-select-test
        tests/test_gpu_select.c
        src/gpu_score.c
    )
    target_include_directories(gpu-select-test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(gpu-select-test PRIVATE -Wall -Wextra)
    endif()
    add_test(NAME gpu-select COMMAND gpu-select-test)

    # Sprint 62: pure PERF stats golden vectors (no wlroots link)
    add_executable(perf-stats-test
        tests/test_perf_stats.c
        src/perf_stats.c
    )
    target_include_directories(perf-stats-test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_compile_definitions(perf-stats-test PRIVATE
        _POSIX_C_SOURCE=199309L
        _DEFAULT_SOURCE
    )
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(perf-stats-test PRIVATE -Wall -Wextra)
    endif()
    add_test(NAME perf-stats COMMAND perf-stats-test)

    # Headless integration test
    add_executable(compositor-headless-test
        tests/headless/test_headless.c
        src/compositor.c
        src/trusted_client.c
        src/playos_manager.c
        src/state_machine.c
        src/compositor_ipc.c
        src/overlay_manager.c
        src/text_input.c
        src/system_button.c
        src/input.c
        src/readiness.c
        src/diagnostics.c
        src/gpu_discovery.c
        src/gpu_score.c
        src/drm_backend.c
        src/output_modes.c
        src/renderer_gbm_egl.c
        src/perf_stats.c
        ${GEN_DIR}/playos-v1-protocol.h
        ${GEN_DIR}/playos-v1-protocol.c
        ${GEN_DIR}/xdg-shell-protocol.h
        ${GEN_DIR}/xdg-shell-protocol.c
    )
    target_include_directories(compositor-headless-test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${PLAYOS_INCLUDE_DIR}
        ${GEN_DIR}
        ${WAYLAND_SERVER_INCLUDE_DIRS}
        ${WLROOTS_INCLUDE_DIRS}
        ${PIXMAN_INCLUDE_DIRS}
        ${XKBCOMMON_INCLUDE_DIRS}
        ${WAYLAND_PROTOCOLS_INCLUDE_DIRS}
        ${LIBDRM_INCLUDE_DIRS}
        ${EGL_INCLUDE_DIRS}
        ${GLES2_INCLUDE_DIRS}
    )
    target_link_directories(compositor-headless-test PRIVATE
        ${WLROOTS_LIBRARY_DIRS}
        ${WAYLAND_SERVER_LIBRARY_DIRS}
        ${PIXMAN_LIBRARY_DIRS}
    )
    target_link_libraries(compositor-headless-test PRIVATE
        ${PLAYOS_LIB}
        ${WLROOTS_LIBRARIES}
        ${WAYLAND_SERVER_LIBRARIES}
        ${PIXMAN_LIBRARIES}
        ${XKBCOMMON_LIBRARIES}
        ${LIBDRM_LIBRARIES}
        ${EGL_LIBRARIES}
        ${GLES2_LIBRARIES}
    )
    target_compile_definitions(compositor-headless-test PRIVATE
        _POSIX_C_SOURCE=199309L
        _DEFAULT_SOURCE
    )

    # Nested Wayland validation test (developer iteration)
    add_executable(compositor-nested-test
        tests/nested/test_nested.c
        src/compositor.c
        src/trusted_client.c
        src/playos_manager.c
        src/state_machine.c
        src/compositor_ipc.c
        src/overlay_manager.c
        src/text_input.c
        src/system_button.c
        src/input.c
        src/readiness.c
        src/diagnostics.c
        src/gpu_discovery.c
        src/gpu_score.c
        src/drm_backend.c
        src/output_modes.c
        src/renderer_gbm_egl.c
        src/perf_stats.c
        ${GEN_DIR}/playos-v1-protocol.h
        ${GEN_DIR}/playos-v1-protocol.c
        ${GEN_DIR}/xdg-shell-protocol.h
        ${GEN_DIR}/xdg-shell-protocol.c
    )
    target_include_directories(compositor-nested-test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${PLAYOS_INCLUDE_DIR}
        ${GEN_DIR}
        ${WAYLAND_SERVER_INCLUDE_DIRS}
        ${WLROOTS_INCLUDE_DIRS}
        ${PIXMAN_INCLUDE_DIRS}
        ${XKBCOMMON_INCLUDE_DIRS}
        ${WAYLAND_PROTOCOLS_INCLUDE_DIRS}
        ${LIBDRM_INCLUDE_DIRS}
        ${EGL_INCLUDE_DIRS}
        ${GLES2_INCLUDE_DIRS}
    )
    target_link_directories(compositor-nested-test PRIVATE
        ${WLROOTS_LIBRARY_DIRS}
        ${WAYLAND_SERVER_LIBRARY_DIRS}
        ${PIXMAN_LIBRARY_DIRS}
    )
    target_link_libraries(compositor-nested-test PRIVATE
        ${PLAYOS_LIB}
        ${WLROOTS_LIBRARIES}
        ${WAYLAND_SERVER_LIBRARIES}
        ${PIXMAN_LIBRARIES}
        ${XKBCOMMON_LIBRARIES}
        ${LIBDRM_LIBRARIES}
        ${EGL_LIBRARIES}
        ${GLES2_LIBRARIES}
    )
    target_compile_definitions(compositor-nested-test PRIVATE
        _POSIX_C_SOURCE=199309L
        _DEFAULT_SOURCE
    )
endif()

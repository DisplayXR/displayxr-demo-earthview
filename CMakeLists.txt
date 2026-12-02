# Copyright 2026, The DisplayXR Project and its contributors
# SPDX-License-Identifier: Apache-2.0
#
# Top-level CMakeLists.txt for the displayxr-demo-earthview standalone repo.
# Orchestrates the shared `common` and `tiles_common` libraries plus the
# cesium-native streaming engine, then dispatches to macos/ or windows/ for
# the platform-specific executable. (android/ is M3.)
#
# The headless M0 spike (spike/) is a standalone project and is deliberately
# NOT added here — build it from spike/ directly (see spike/CMakeLists.txt).

# CMake floor: 3.25 is a HARD requirement on Linux, not an aspiration.
# cesium-native v0.61.0's cmake/detect-vcpkg-triplet.cmake selects its vcpkg
# triplet with `elseif(LINUX)`, and the LINUX variable was introduced in CMake
# 3.25 — with an older cmake it falls through to
# "Cannot guess an appropriate value for VCPKG_TRIPLET". Ubuntu 22.04 ships
# 3.22.1, so a jammy box needs a newer cmake; scripts/build_linux.sh checks
# the version and provisions a pinned Kitware build when the host's is older.
cmake_minimum_required(VERSION 3.25)
project(displayxr-demo-earthview LANGUAGES C CXX)

if(APPLE)
    enable_language(OBJCXX)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# cesium-native pinned at v0.61.0 (clone per README; ezvcpkg bootstraps deps —
# first configure downloads/builds Draco/KTX/TLS, ~11 min cold, cached after).
set(CESIUM_TESTS_ENABLED OFF CACHE BOOL "" FORCE)
add_subdirectory(
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/cesium-native
    cesium-native EXCLUDE_FROM_ALL)

# The keyless Paris sample (fetched + checked here, copied next to the exe by
# each platform's CMakeLists via earthview_copy_paris_sample()).
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/ParisSample.cmake)

# Shared libraries (built once, linked by the platform executable).
add_subdirectory(common)
add_subdirectory(tiles_common)

# Headless tests (the keyless sample's offline guarantee). Needs the sample.
option(EARTHVIEW_BUILD_TESTS "Build the headless scene-layer tests" ON)
if(EARTHVIEW_BUILD_TESTS AND EARTHVIEW_PARIS_SAMPLE_DIR)
    enable_testing()
    add_subdirectory(tests)
endif()

# Platform-specific executable.
if(APPLE)
    add_subdirectory(macos)
elseif(WIN32)
    add_subdirectory(windows)
elseif(UNIX)
    # Linux (M8 Linux epic, issue #19): hosted-NULL Vulkan+OpenXR harness.
    # BUILD-GREEN — compiles the cross-platform scene layer on CI; on-screen
    # validation is Phase-3 hardware-gated. See linux/CMakeLists.txt.
    add_subdirectory(linux)
else()
    message(FATAL_ERROR "displayxr-demo-earthview supports macOS, Windows, and Linux (Android = M3).")
endif()

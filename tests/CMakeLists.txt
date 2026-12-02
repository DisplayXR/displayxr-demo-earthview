# Copyright 2026, The DisplayXR Project and its contributors
# SPDX-License-Identifier: Apache-2.0
#
# Headless checks for the scene layer (no GPU, window or OpenXR runtime).
#
# earthview_sample_offline_test: the keyless Paris sample loads with zero
# network requests, and a keyed launch with Google unreachable falls back to
# it. CI runs it with outbound networking removed; see the workflows.

add_executable(earthview_sample_offline_test sample_offline_test.cpp)
target_link_libraries(earthview_sample_offline_test PRIVATE tile_renderer)
if(WIN32)
    target_link_libraries(earthview_sample_offline_test PRIVATE ws2_32)
endif()
# paris_sample/ next to the exe, exactly as the installed app finds it.
earthview_copy_paris_sample(earthview_sample_offline_test)

add_test(NAME sample_offline COMMAND earthview_sample_offline_test)

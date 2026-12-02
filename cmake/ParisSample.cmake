# Copyright 2026, The DisplayXR Project and its contributors
# SPDX-License-Identifier: Apache-2.0
#
# The keyless Paris sample: a small local 3D Tiles tileset (IGN open data,
# Licence Ouverte 2.0) that EarthView opens when no Google key is set.
#
# The data is NOT in git. It is built once by scripts/paris_sample/
# make_paris_sample.py, zipped, attached to a GitHub release of this repo,
# and fetched here from the URL pinned in paris_sample.lock with a SHA-256
# check.
#
#   EARTHVIEW_BUNDLE_SAMPLE=OFF         build without the sample (the app then
#                                       falls back to asking for a key)
#   EARTHVIEW_PARIS_SAMPLE_ZIP=<path>   use a local zip (offline / new data);
#                                       it must still match the pinned hash
#                                       unless -DEARTHVIEW_PARIS_SAMPLE_SHA256
#                                       overrides it too.
#
# Result: EARTHVIEW_PARIS_SAMPLE_DIR (cache-internal) = the extracted
# paris_sample/ directory holding tileset.json, or "" when disabled.

option(EARTHVIEW_BUNDLE_SAMPLE "Bundle the keyless Paris sample" ON)

# url= / sha256= from the repo's paris_sample.lock (shared with Android).
file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/../paris_sample.lock" _ps_lock REGEX "^(url|sha256)=")
foreach(_l IN LISTS _ps_lock)
    if(_l MATCHES "^url=(.*)$")
        set(_ps_lock_url "${CMAKE_MATCH_1}")
    elseif(_l MATCHES "^sha256=(.*)$")
        set(_ps_lock_sha "${CMAKE_MATCH_1}")
    endif()
endforeach()
# A -D on the command line wins; otherwise the lock file (re-read on every
# configure, so a lock bump takes effect without a fresh cache).
if(NOT DEFINED CACHE{EARTHVIEW_PARIS_SAMPLE_URL})
    set(EARTHVIEW_PARIS_SAMPLE_URL "${_ps_lock_url}")
endif()
if(NOT DEFINED CACHE{EARTHVIEW_PARIS_SAMPLE_SHA256})
    set(EARTHVIEW_PARIS_SAMPLE_SHA256 "${_ps_lock_sha}")
endif()
set(EARTHVIEW_PARIS_SAMPLE_ZIP "" CACHE FILEPATH "Local Paris sample zip (skips the download)")

set(EARTHVIEW_PARIS_SAMPLE_DIR "" CACHE INTERNAL "")

if(EARTHVIEW_BUNDLE_SAMPLE)
    set(_ps_root "${CMAKE_BINARY_DIR}/_paris_sample")
    set(_ps_zip "${_ps_root}/paris_sample.zip")
    set(_ps_dir "${_ps_root}/paris_sample")
    set(_ps_stamp "${_ps_root}/extracted.sha256")

    set(_ps_have "")
    if(EXISTS "${_ps_stamp}")
        file(READ "${_ps_stamp}" _ps_have)
    endif()

    if(NOT _ps_have STREQUAL EARTHVIEW_PARIS_SAMPLE_SHA256 OR NOT EXISTS "${_ps_dir}/tileset.json")
        file(MAKE_DIRECTORY "${_ps_root}")
        if(EARTHVIEW_PARIS_SAMPLE_ZIP)
            file(COPY_FILE "${EARTHVIEW_PARIS_SAMPLE_ZIP}" "${_ps_zip}")
        else()
            message(STATUS "Downloading the Paris sample: ${EARTHVIEW_PARIS_SAMPLE_URL}")
            file(DOWNLOAD "${EARTHVIEW_PARIS_SAMPLE_URL}" "${_ps_zip}"
                 STATUS _ps_status TLS_VERIFY ON)
            list(GET _ps_status 0 _ps_code)
            if(NOT _ps_code EQUAL 0)
                list(GET _ps_status 1 _ps_msg)
                message(FATAL_ERROR "Paris sample download failed (${_ps_msg}). Set "
                        "EARTHVIEW_PARIS_SAMPLE_ZIP to a local copy, or "
                        "-DEARTHVIEW_BUNDLE_SAMPLE=OFF to build without it.")
            endif()
        endif()
        file(SHA256 "${_ps_zip}" _ps_got)
        if(NOT _ps_got STREQUAL EARTHVIEW_PARIS_SAMPLE_SHA256)
            message(FATAL_ERROR "Paris sample SHA-256 mismatch:\n  expected ${EARTHVIEW_PARIS_SAMPLE_SHA256}\n"
                    "  got      ${_ps_got}")
        endif()
        file(REMOVE_RECURSE "${_ps_dir}")
        file(ARCHIVE_EXTRACT INPUT "${_ps_zip}" DESTINATION "${_ps_root}")
        if(NOT EXISTS "${_ps_dir}/tileset.json")
            message(FATAL_ERROR "Paris sample zip has no paris_sample/tileset.json")
        endif()
        file(WRITE "${_ps_stamp}" "${EARTHVIEW_PARIS_SAMPLE_SHA256}")
    endif()
    set(EARTHVIEW_PARIS_SAMPLE_DIR "${_ps_dir}" CACHE INTERNAL "")
    message(STATUS "Paris sample: ${_ps_dir}")
endif()

# Copy the sample next to `target`'s binary after every link (dev runs find it
# there; the installers package it from the same place). The extraction stamp
# is a link dependency, so new sample data relinks and so re-copies.
function(earthview_copy_paris_sample target)
    if(EARTHVIEW_PARIS_SAMPLE_DIR)
        set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS
                     "${CMAKE_BINARY_DIR}/_paris_sample/extracted.sha256")
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E rm -rf "$<TARGET_FILE_DIR:${target}>/paris_sample"
            COMMAND ${CMAKE_COMMAND} -E copy_directory "${EARTHVIEW_PARIS_SAMPLE_DIR}"
                    "$<TARGET_FILE_DIR:${target}>/paris_sample"
            COMMENT "Copying the Paris sample next to ${target}")
    endif()
endfunction()

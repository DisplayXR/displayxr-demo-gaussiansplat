# Copyright 2026, The DisplayXR Project and its contributors
# SPDX-License-Identifier: Apache-2.0
#
# Fetch the sample scenes listed in assets/remote_samples.json into the sample cache,
# verifying each one's sha256. The ONE fetcher every build path uses:
#   - desktop CMake configure (3dgs_common/browser/browser.cmake runs it),
#   - Android Gradle (android/build.gradle's fetchSampleSplats task, before preBuild),
#   - CI (each workflow runs it after restoring .sample-cache/ from actions/cache),
#   - by hand:  cmake -P scripts/fetch_samples.cmake
#
# Why not git or Git LFS: binaries in git bloat every clone forever, and LFS bandwidth is
# a metered org budget. They are assets of this repo's `sample-splats-v1` release instead
# (a pre-release, never Latest).
#
# Inputs (all optional, as -D before -P):
#   MANIFEST   the manifest            [<repo>/assets/remote_samples.json]
#   VARIANT    desktop | android       [desktop]
#   CACHE_DIR  where the scenes go     [$DXR_GS_SAMPLE_CACHE, else <repo>/.sample-cache;
#                                       the android variant adds /android to the default]
# A relative CACHE_DIR or DXR_GS_SAMPLE_CACHE is relative to the repository root (every
# consumer uses that rule: browser.cmake, android/build.gradle, the packaging scripts).
#
# Per-platform copies. An entry may carry an `android` object ({url, sha256, size}): the
# android variant fetches that file instead, under the SAME `file` name, so the app (which
# matches samples by file name: sample_splats.h, the thumbnails) cannot tell the two
# apart. It is how a large desktop scene ships a thinned copy in the APK. The android
# variant has its own folder (<cache>/android) so the two copies never evict each other.
#
# A file already in the cache with the right size and sha256 is kept, so a warm cache
# builds offline. A download whose sha256 does not match is deleted and the script FAILS:
# never build with a scene that is not the one the manifest names. Files in the cache the
# manifest no longer lists are removed (the Android build packages the whole folder).
#
# Concurrent runs (a desktop configure and a Gradle build sharing one cache) are
# serialised by a lock on <cache>/.lock, held for the whole run: the downloads in
# .partial/, the pruning and the cleanup never interleave. The OS drops the lock if a run
# dies, so a killed build never wedges the next one.
cmake_minimum_required(VERSION 3.19)  # string(JSON)

get_filename_component(_root "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
if(NOT MANIFEST)
    set(MANIFEST "${_root}/assets/remote_samples.json")
endif()
if(NOT VARIANT)
    set(VARIANT desktop)
endif()
if(NOT VARIANT STREQUAL "desktop" AND NOT VARIANT STREQUAL "android")
    message(FATAL_ERROR "fetch_samples.cmake: VARIANT must be desktop or android, not '${VARIANT}'")
endif()
if(NOT CACHE_DIR)
    if(DEFINED ENV{DXR_GS_SAMPLE_CACHE} AND NOT "$ENV{DXR_GS_SAMPLE_CACHE}" STREQUAL "")
        set(CACHE_DIR "$ENV{DXR_GS_SAMPLE_CACHE}")
    else()
        set(CACHE_DIR "${_root}/.sample-cache")
    endif()
    if(VARIANT STREQUAL "android")
        set(CACHE_DIR "${CACHE_DIR}/android")
    endif()
endif()
file(TO_CMAKE_PATH "${CACHE_DIR}" CACHE_DIR)
get_filename_component(CACHE_DIR "${CACHE_DIR}" ABSOLUTE BASE_DIR "${_root}")

file(READ "${MANIFEST}" _json)
string(JSON _n LENGTH "${_json}" files)
file(MAKE_DIRECTORY "${CACHE_DIR}")
file(LOCK "${CACHE_DIR}/.lock" GUARD PROCESS TIMEOUT 1800 RESULT_VARIABLE _lock_rc)
if(NOT _lock_rc EQUAL 0)
    message(FATAL_ERROR "sample scene cache: could not lock ${CACHE_DIR}/.lock (${_lock_rc}); "
                        "another build has held it for 30 minutes.")
endif()
file(MAKE_DIRECTORY "${CACHE_DIR}/.partial")

set(_listed "")
math(EXPR _last "${_n} - 1")
foreach(_i RANGE ${_last})
    string(JSON _file GET "${_json}" files ${_i} file)
    set(_src files ${_i})
    if(VARIANT STREQUAL "android")
        string(JSON _alt ERROR_VARIABLE _no_alt GET "${_json}" files ${_i} android)
        if(NOT _no_alt)
            set(_src files ${_i} android)
        endif()
    endif()
    string(JSON _url GET "${_json}" ${_src} url)
    string(JSON _sha GET "${_json}" ${_src} sha256)
    string(JSON _size GET "${_json}" ${_src} size)
    string(TOLOWER "${_sha}" _sha)
    list(APPEND _listed "${_file}")
    set(_dst "${CACHE_DIR}/${_file}")

    if(EXISTS "${_dst}")
        file(SIZE "${_dst}" _have_size)
        if(_have_size EQUAL _size)
            file(SHA256 "${_dst}" _have)
            if(_have STREQUAL _sha)
                message(STATUS "sample scene ${_file}: cached, sha256 ok")
                continue()
            endif()
        endif()
        message(STATUS "sample scene ${_file}: cached copy does not match the manifest, fetching again")
        file(REMOVE "${_dst}")
    endif()

    message(STATUS "sample scene ${_file}: downloading ${_size} bytes from ${_url}")
    set(_part "${CACHE_DIR}/.partial/${_file}")
    file(REMOVE "${_part}")
    file(DOWNLOAD "${_url}" "${_part}" STATUS _st TLS_VERIFY ON INACTIVITY_TIMEOUT 120)
    list(GET _st 0 _code)
    list(GET _st 1 _msg)
    if(NOT _code EQUAL 0)
        file(REMOVE "${_part}")
        message(FATAL_ERROR
            "sample scene ${_file}: download FAILED (${_code}: ${_msg}) from ${_url}\n"
            "Offline? Put a copy whose sha256 is ${_sha} at ${_dst}, or point "
            "DXR_GS_SAMPLE_CACHE at a folder that has one.\n"
            "A build without network cannot ship the Library's samples: it stops here instead.")
    endif()
    file(SHA256 "${_part}" _got)
    if(NOT _got STREQUAL _sha)
        file(REMOVE "${_part}")
        message(FATAL_ERROR
            "sample scene ${_file}: sha256 MISMATCH from ${_url}\n"
            "  expected ${_sha}\n  got      ${_got}\n"
            "The release asset no longer matches assets/remote_samples.json. Never update the "
            "manifest to whatever the URL serves now: find out why it changed.")
    endif()
    file(RENAME "${_part}" "${_dst}")
    message(STATUS "sample scene ${_file}: fetched, sha256 ok")
endforeach()

# The cache holds exactly what the manifest lists.
file(GLOB _present RELATIVE "${CACHE_DIR}" "${CACHE_DIR}/*")
foreach(_f ${_present})
    if(IS_DIRECTORY "${CACHE_DIR}/${_f}" OR _f STREQUAL ".lock")
        continue()
    endif()
    list(FIND _listed "${_f}" _at)
    if(_at EQUAL -1)
        message(STATUS "sample scene cache: removing ${_f} (not in the manifest)")
        file(REMOVE "${CACHE_DIR}/${_f}")
    endif()
endforeach()
file(REMOVE_RECURSE "${CACHE_DIR}/.partial")
file(LOCK "${CACHE_DIR}/.lock" RELEASE)

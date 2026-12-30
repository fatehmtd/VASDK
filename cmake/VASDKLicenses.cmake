# Gathers the license texts of the libraries this build puts into the C library or beside it, in
# <build>/licenses/<library>/, which an install copies to share/doc/vasdk/licenses. MIT, BSD and
# Apache 2.0 all ask that a copy of the library comes with its license.
#
# A library FetchContent downloaded needs nothing here: its LICENSE, COPYING or NOTICE files are found.
# Configuring stops when it has none, so a new library can't ship without its license. By hand:
#   - code of others inside a library, under a license file of its own: VASDK_NESTED_LICENSES_<library> below
#   - a license that is only in a source file: its text in cmake/licenses/<library>.txt
#   - a library that doesn't come through FetchContent: its call at the end of this file
# NeuTTS brings its own folder (cmake/VASDKInstall.cmake).

set(VASDK_LICENSES_DIR ${VASDK_ROOT_BINARY_DIR}/licenses)

# Fetched, never shipped (onnxruntime_nupkg: unpacked elsewhere, added below)
set(VASDK_UNSHIPPED_LIBRARIES gtest protoc_host onnxruntime_nupkg)

set(VASDK_NESTED_LICENSES_spdlog include/spdlog/fmt/bundled/fmt.license.rst)
set(VASDK_NESTED_LICENSES_protobuf third_party/utf8_range/LICENSE)
set(VASDK_NESTED_LICENSES_sentencepiece third_party/absl/LICENSE third_party/darts_clone/LICENSE
    third_party/esaxx/LICENSE third_party/protobuf-lite/LICENSE)
set(VASDK_NESTED_LICENSES_llamacpp vendor/hash/rotate-bits/LICENSE.md vendor/hash/sha256/LICENSE
    vendor/hash/xxhash/LICENSE vendor/wuffs/LICENSE)
set(VASDK_NESTED_LICENSES_tinyasrpp third_party/miniz/LICENSE)
set(VASDK_NESTED_LICENSES_libdatachannel deps/libjuice/LICENSE deps/libsrtp/LICENSE deps/usrsctp/LICENSE.md deps/plog/LICENSE)

# vasdk_gather_licenses(<library> <its folder, or empty> [<nested license file>...])
function(vasdk_gather_licenses _library _source)
    set(_files "")
    if(_source)
        file(GLOB _found LIST_DIRECTORIES false ${_source}/LICENSE* ${_source}/LICENCE* ${_source}/COPYING* ${_source}/NOTICE*
             ${_source}/ThirdPartyNotices*)
        list(APPEND _files ${_found})
    endif()
    if(EXISTS ${VASDK_ROOT_DIR}/cmake/licenses/${_library}.txt)
        list(APPEND _files ${VASDK_ROOT_DIR}/cmake/licenses/${_library}.txt)
    endif()
    if(NOT _files)
        if(PROJECT_IS_TOP_LEVEL)
            message(FATAL_ERROR "VASDK: ${_library} has no license file in ${_source}: add its text as cmake/licenses/${_library}.txt")
        endif()
        return()   # another project's own dependency
    endif()
    file(COPY ${_files} DESTINATION ${VASDK_LICENSES_DIR}/${_library})
    foreach(_nested IN LISTS ARGN)
        if(NOT EXISTS ${_source}/${_nested})
            message(FATAL_ERROR "VASDK: ${_library} has no ${_nested}: update cmake/VASDKLicenses.cmake")
        endif()
        get_filename_component(_folder ${_nested} DIRECTORY)
        file(COPY ${_source}/${_nested} DESTINATION ${VASDK_LICENSES_DIR}/${_library}/${_folder})
    endforeach()
endfunction()

file(REMOVE_RECURSE ${VASDK_LICENSES_DIR})
# FETCHCONTENT_BASE_DIR may hold a library an earlier configure used: only those of this one are POPULATED
file(GLOB _vasdk_fetched RELATIVE ${FETCHCONTENT_BASE_DIR} ${FETCHCONTENT_BASE_DIR}/*-src)
foreach(_library IN LISTS _vasdk_fetched)
    string(REGEX REPLACE "-src$" "" _library ${_library})
    FetchContent_GetProperties(${_library} SOURCE_DIR _vasdk_library_source POPULATED _vasdk_library_used)
    if(_vasdk_library_used AND NOT _library IN_LIST VASDK_UNSHIPPED_LIBRARIES)
        vasdk_gather_licenses(${_library} ${_vasdk_library_source} ${VASDK_NESTED_LICENSES_${_library}})
    endif()
endforeach()

# Not from FetchContent: prebuilt, a single header, or part of this repository
if(VASDK_ONNXRUNTIME_RUNTIME_FILES)
    list(GET VASDK_ONNXRUNTIME_RUNTIME_FILES 0 _vasdk_onnxruntime)
    get_filename_component(_vasdk_onnxruntime ${_vasdk_onnxruntime}/../.. ABSOLUTE)
    vasdk_gather_licenses(onnxruntime ${_vasdk_onnxruntime})
endif()
if(TARGET vasdk_headaudio)
    vasdk_gather_licenses(headaudio "")
endif()
if(TARGET vasdk_miniaudio_audio)
    vasdk_gather_licenses(miniaudio "")
endif()
if(WHISTLE_ENGINE_LIBRARY)
    vasdk_gather_licenses(needle "")
endif()
if(OPENSSL_INCLUDE_DIR)   # FindOpenSSL's cache entry: its targets stay in the folders that asked for it
    vasdk_gather_licenses(openssl "")
endif()

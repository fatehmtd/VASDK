#  libneutts
# Neuphonic's runtime (runtime/ of github.com/neuphonic/neutts), built in a CMake build of its own:
# it compiles a patched ggml at another commit than the one Phonon, llama.cpp and whisper.cpp share,
# and two ggml targets can't live in one tree. As a shared library it exports only neutts_*, so the
# two ggml copies never meet at link time either. Its usage report is compiled out
# (NEUTTS_TELEMETRY_DEFAULT -1, no URL): VASDK sends nothing.
include(ExternalProject)
if(POLICY CMP0135)   # its option, DOWNLOAD_EXTRACT_TIMESTAMP, is an error before CMake 3.24 (Gradle has 3.22)
    cmake_policy(SET CMP0135 NEW)
endif()

set(NEUTTS_COMMIT 4041ce56190932e061ba9103e3175ddc9f29e868)
set(_neutts_prefix ${CMAKE_CURRENT_BINARY_DIR}/neutts-runtime)
if(WIN32)
    set(_neutts_library ${_neutts_prefix}/bin/neutts.dll)
    set(_neutts_implib ${_neutts_prefix}/lib/neutts.lib)
else()
    set(_neutts_library ${_neutts_prefix}/lib/${CMAKE_SHARED_LIBRARY_PREFIX}neutts${CMAKE_SHARED_LIBRARY_SUFFIX})
    set(_neutts_implib "")
endif()

set(_neutts_arguments
    -DCMAKE_BUILD_TYPE=Release
    -DCMAKE_INSTALL_PREFIX=${_neutts_prefix}
    -DCMAKE_INSTALL_LIBDIR=lib
    -DCMAKE_INSTALL_BINDIR=bin
    -DCMAKE_INSTALL_INCLUDEDIR=include
    -DCMAKE_INSTALL_DATADIR=share
    -DNEUTTS_SHARED=ON
    -DNEUTTS_CLI=OFF
    -DNEUTTS_TESTS=OFF
    -DNEUTTS_TELEMETRY_DEFAULT=-1
    -DNEUTTS_TELEMETRY_URL=)
if(APPLE AND CMAKE_OSX_ARCHITECTURES)
    list(APPEND _neutts_arguments "-DCMAKE_OSX_ARCHITECTURES=${CMAKE_OSX_ARCHITECTURES}")
endif()
foreach(_setting CMAKE_C_COMPILER_LAUNCHER CMAKE_CXX_COMPILER_LAUNCHER GGML_NATIVE)   # as the providers in this build
    if(DEFINED ${_setting})
        list(APPEND _neutts_arguments "-D${_setting}=${${_setting}}")
    endif()
endforeach()
# ICU's data as a desktop build makes it (icu/UseIcuData.cmake)
file(ARCHIVE_EXTRACT INPUT ${CMAKE_CURRENT_SOURCE_DIR}/icu/icudt78l.tar.xz DESTINATION ${CMAKE_CURRENT_BINARY_DIR}/icu)
set(_neutts_patch "")
if(ANDROID)
    list(APPEND _neutts_arguments
        -DCMAKE_TOOLCHAIN_FILE=${CMAKE_TOOLCHAIN_FILE}
        -DCMAKE_MAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}   # Gradle's ninja isn't on the PATH
        -DANDROID_ABI=${ANDROID_ABI}
        -DANDROID_PLATFORM=${ANDROID_PLATFORM})
    if(ANDROID_ABI STREQUAL "arm64-v8a")
        list(APPEND _neutts_arguments -DGGML_CPU_ARM_ARCH=armv8.2-a+dotprod+fp16)   # as llama.cpp's ggml here
    endif()
    set(_neutts_patch PATCH_COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=<SOURCE_DIR>
        -DICU_DATA=${CMAKE_CURRENT_BINARY_DIR}/icu/icudt78l.dat -P ${CMAKE_CURRENT_SOURCE_DIR}/icu/UseIcuData.cmake)
endif()
set(_neutts_toolset "")
if(MSVC)
    # The engine is built with clang-cl (VASDK_3P_IMPL/CMakeLists.txt checks it is there).
    if(CMAKE_GENERATOR MATCHES "Visual Studio")
        set(_neutts_toolset CMAKE_GENERATOR_TOOLSET ClangCL)
    else()
        list(APPEND _neutts_arguments -DCMAKE_C_COMPILER=${VASDK_CLANG_CL} -DCMAKE_CXX_COMPILER=${VASDK_CLANG_CL})
    endif()
endif()

ExternalProject_Add(neutts_external
    URL               https://github.com/neuphonic/neutts/archive/${NEUTTS_COMMIT}.tar.gz
    URL_HASH          SHA256=b67ccac527ae4cd956670ad9f0be7b78fdad46a9f30aa3bd456d7f7991772e5f
    SOURCE_SUBDIR     runtime
    PREFIX            ${CMAKE_CURRENT_BINARY_DIR}/neutts-external
    INSTALL_DIR       ${_neutts_prefix}
    ${_neutts_patch}
    ${_neutts_toolset}
    CMAKE_ARGS        ${_neutts_arguments}
    BUILD_COMMAND     ${CMAKE_COMMAND} --build <BINARY_DIR> --config Release
    INSTALL_COMMAND   ${CMAKE_COMMAND} --install <BINARY_DIR> --config Release
    BUILD_BYPRODUCTS  ${_neutts_library} ${_neutts_implib}
)

file(MAKE_DIRECTORY ${_neutts_prefix}/include)
add_library(neutts_runtime SHARED IMPORTED GLOBAL)
set_target_properties(neutts_runtime PROPERTIES
    IMPORTED_LOCATION "${_neutts_library}"
    INTERFACE_INCLUDE_DIRECTORIES "${_neutts_prefix}/include")
if(WIN32)
    set_target_properties(neutts_runtime PROPERTIES IMPORTED_IMPLIB "${_neutts_implib}")
elseif(APPLE)
    # Its install name is @rpath/...: so CMake puts its folder on the build tree's rpath
    set_target_properties(neutts_runtime PROPERTIES IMPORTED_SONAME "@rpath/libneutts.dylib")
else()
    set_target_properties(neutts_runtime PROPERTIES IMPORTED_SONAME "libneutts.so")
endif()
add_dependencies(neutts_runtime neutts_external)
# Its license and those of what it's built from, which every copy of the library must come with
ExternalProject_Get_Property(neutts_external SOURCE_DIR)
set_target_properties(neutts_runtime PROPERTIES VASDK_LICENSE_DIR "${SOURCE_DIR}/runtime")


#  Library

add_library(vasdk_neutts ${VASDK_THIRDPARTY_LIB_TYPE}
    NeuttsVoiceSynthesisProvider.hpp
    NeuttsVoiceSynthesisProvider.cpp
    NeuttsTextSplitter.hpp
    NeuttsTextSplitter.cpp
)
add_dependencies(vasdk_neutts neutts_external)

target_include_directories(vasdk_neutts
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/..>
)

target_link_libraries(vasdk_neutts
    PUBLIC  spdlog::spdlog
    PUBLIC  VASDK
    PUBLIC  neutts_runtime
    PRIVATE nlohmann_json::nlohmann_json
)

# The text front-end's data (word lists, the Chinese pronunciation table), as libneutts's build made
# it: the default of NeuttsVoiceSynthesisOptions::dataDir where that folder exists.
target_compile_definitions(vasdk_neutts PRIVATE VASDK_NEUTTS_DATA_DIR="${_neutts_prefix}/share/neutts-data")

if(MSVC)
    target_compile_options(vasdk_neutts PRIVATE /utf-8)
endif()

#  Tests
if(VASDK_BUILD_TESTS)
    if(ANDROID)   # no download there: where run-tests-on-device.sh pushes the model
        set(NEUTTS_MODEL_DIR ${CMAKE_CURRENT_BINARY_DIR}/models/neutts_mini)
    else()
        add_test(NAME vasdk_neutts_icu_data COMMAND ${CMAKE_COMMAND} -E compare_files
            ${CMAKE_CURRENT_BINARY_DIR}/icu/icudt78l.dat
            ${CMAKE_CURRENT_BINARY_DIR}/neutts-external/src/neutts_external-build/icu/icudt78l.dat)
        vasdk_label_tests(packaging vasdk_neutts_icu_data)
    endif()
    vasdk_add_gtest(vasdk_neutts_synth LABEL model   # skipped without the model
        SOURCES tests/neutts_test.cpp LIBRARIES vasdk_neutts MODELS_DIR ${NEUTTS_MODEL_DIR})
    vasdk_add_gtest(vasdk_neutts_text_splitter LABEL unit SOURCES tests/text_splitter_test.cpp LIBRARIES vasdk_neutts)
endif()

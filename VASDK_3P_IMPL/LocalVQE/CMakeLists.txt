# LocalVQE (github.com/localai-org/LocalVQE): the assistant's own voice out of the microphone, on open
# speakers. Its library is built here from source, on the ggml VASDK's other providers use.

include(${CMAKE_CURRENT_LIST_DIR}/../cmake/FetchGgml.cmake)

# A commit after the release v0.1.0: it fixes echo no longer being removed after a long silence (their issue 17).
# Its folder has no CMakeLists.txt at the top, so FetchContent only unpacks it.
FetchContent_Declare(
    localvqe
    URL      https://github.com/localai-org/LocalVQE/archive/cf5bac96b3b1b49d6b0ca2ca2d75534785fc038c.tar.gz
    URL_HASH SHA256=7f07daacda93b8d666ef423065594aabf4dce16115c2c9cee0ec124ffa89a050
)
FetchContent_MakeAvailable(localvqe)
set(_localvqe ${localvqe_SOURCE_DIR}/ggml)

# Three changes for a library inside another program. Replacing twice changes nothing.
function(_vasdk_localvqe_replace file from to)
    file(READ ${_localvqe}/${file} _before)
    string(REPLACE "${from}" "${to}" _after "${_before}")
    if(NOT _after STREQUAL _before)
        file(WRITE ${_localvqe}/${file} "${_after}")
    endif()
endfunction()
# its functions stay inside: the C library exports vasdk_* only
_vasdk_localvqe_replace(localvqe_api.h "__attribute__((visibility(\"default\")))" "")
_vasdk_localvqe_replace(localvqe_api.h "__declspec(dllexport)" "")
# ggml is linked in: no search for ggml libraries in the program's folder and the current one
_vasdk_localvqe_replace(localvqe_graph.cpp "#ifdef __EMSCRIPTEN__" "#if 1")
# nothing on the program's standard output
_vasdk_localvqe_replace(localvqe_api.cpp "device_index, true, n_threads" "device_index, false, n_threads")

# Without its compact models (LOCALVQE_HAS_GTCRN), which need a patched ggml
add_library(localvqe STATIC
    ${_localvqe}/localvqe_api.cpp
    ${_localvqe}/localvqe_graph.cpp
    ${_localvqe}/daf_frontend.cpp
    ${_localvqe}/model_hash.cpp
)
target_include_directories(localvqe SYSTEM PUBLIC ${_localvqe})
target_compile_definitions(localvqe PUBLIC LOCALVQE_BUILD)   # no __declspec(dllimport) on Windows
target_link_libraries(localvqe PUBLIC ggml PRIVATE ${CMAKE_DL_LIBS})
target_compile_features(localvqe PUBLIC cxx_std_17)
set_target_properties(localvqe PROPERTIES POSITION_INDEPENDENT_CODE ON CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
if(MSVC)
    target_compile_definitions(localvqe PRIVATE _USE_MATH_DEFINES)   # M_PI
    target_compile_options(localvqe PRIVATE /utf-8)
else()
    # As upstream builds it: the adaptive filter's results depend on it
    set_source_files_properties(${_localvqe}/daf_frontend.cpp PROPERTIES COMPILE_OPTIONS "-ffp-contract=off")
endif()

add_library(vasdk_localvqe ${VASDK_THIRDPARTY_LIB_TYPE} LocalVqeEchoCancellationProvider.h LocalVqeEchoCancellationProvider.cpp)
target_include_directories(vasdk_localvqe PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/..>)
target_link_libraries(vasdk_localvqe PUBLIC VASDK spdlog::spdlog PRIVATE localvqe)
target_compile_features(vasdk_localvqe PUBLIC cxx_std_17)

if(VASDK_BUILD_TESTS AND NOT ANDROID)
    vasdk_add_gtest(vasdk_localvqe LABEL model SOURCES tests/localvqe_test.cpp LIBRARIES vasdk_localvqe
        MODELS_DIR ${CMAKE_CURRENT_BINARY_DIR}/../models)
endif()

# VASDK's own lip sync net: the assistant's speech in, 15 mouth shapes out, in any language. The model
# (lipsync_net.onnx) is trained by tools/lipsync-training.

add_library(vasdk_lipsync_net ${VASDK_THIRDPARTY_LIB_TYPE} NetLipSyncProvider.h NetLipSyncProvider.cpp)
target_include_directories(vasdk_lipsync_net PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/..>)
target_link_libraries(vasdk_lipsync_net PUBLIC VASDK spdlog::spdlog PRIVATE onnxruntime_lib)
target_compile_features(vasdk_lipsync_net PUBLIC cxx_std_17)

if(VASDK_BUILD_TESTS AND NOT ANDROID)
    vasdk_add_gtest(vasdk_lipsync_net LABEL model SOURCES tests/lipsync_net_test.cpp LIBRARIES vasdk_lipsync_net
        MODELS_DIR ${CMAKE_CURRENT_BINARY_DIR}/../models)
endif()

# HeadAudio's lip sync, ported to C++: the assistant's speech in, 15 mouth shapes out. The model is
# compiled in (HeadAudioModel.h, written by generate.mjs), so there is nothing to download.

# pffft: already fetched when SmartTurnV3 or PyannoteSpeaker is enabled
if(NOT TARGET PFFFT)
    include(FetchContent)
    fetchcontent_declare(
        pffft
        GIT_REPOSITORY https://github.com/marton78/pffft.git
        GIT_TAG        237ffa283b17e5ef88ef8198b465f41b0268011d   # no release tags: a commit, for reproducible builds
        ${VASDK_FETCH_EXCLUDE}   # its own install rules stay out of VASDK's
    )
    fetchcontent_makeavailable(pffft)
endif()

add_library(vasdk_headaudio ${VASDK_THIRDPARTY_LIB_TYPE} HeadAudioLipSyncProvider.h HeadAudioLipSyncProvider.cpp HeadAudioModel.h)
target_include_directories(vasdk_headaudio PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/..>)
target_link_libraries(vasdk_headaudio PUBLIC VASDK spdlog::spdlog PRIVATE PFFFT)
target_compile_features(vasdk_headaudio PUBLIC cxx_std_17)

if(VASDK_BUILD_TESTS AND NOT ANDROID)
    vasdk_add_gtest(vasdk_headaudio LABEL unit SOURCES tests/headaudio_test.cpp LIBRARIES vasdk_headaudio)
endif()

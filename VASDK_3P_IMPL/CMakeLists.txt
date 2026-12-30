#  Build Options 

# Allow FetchContent_Populate(<name>) with declared details (CMake 4.x CMP0169)
if(POLICY CMP0169)
    cmake_policy(SET CMP0169 OLD)
endif()

# vasdk_test_dlls (a program's DLLs beside it on Windows) and vasdk_add_gtest: cmake/VASDKTesting.cmake

# Audio 
option(VASDK_BUILD_FFMPEG_AUDIO "Build FFmpeg audio file provider" OFF)
option(VASDK_BUILD_MINIAUDIO "Build MiniAudio audio I/O provider" ON)
option(VASDK_BUILD_SDL "Build SDL audio I/O provider" OFF)
option(VASDK_BUILD_AAUDIO "Build the AAudio audio I/O provider (Android only)" ${ANDROID})
option(VASDK_BUILD_LIBDATACHANNEL_WEBRTC "Build libdatachannel WebRTC provider for WebRtcTransport (needs OpenSSL, or USE_MBEDTLS/USE_GNUTLS)" OFF)

# VAD
option(VASDK_BUILD_SILERO_VAD "Build Silero VAD provider" ON)
option(VASDK_BUILD_ENERGY_ZCR_VAD "Build Energy/ZCR VAD provider" OFF)

# Turn detection
option(VASDK_BUILD_SMART_TURN_V3 "Build SmartTurn v3 provider" ON)
option(VASDK_BUILD_TURN1MINI "Build turn-1-mini provider (p99lab streaming end-of-turn model)" ON)
option(VASDK_BUILD_MINILM_NLU "Build the MiniLM sentence encoder (agents understand paraphrases)" ON)
option(VASDK_BUILD_GLINER_NER "Build the GLiNER entity model (entity_model gliner; downloads 183 MB, 349 MB multilingual)" OFF)

# Speaker identification
option(VASDK_BUILD_PYANNOTE_SPEAKER "Build pyannote speaker embedding provider (speaker enrollment / identification)" ON)

# Lip sync
option(VASDK_BUILD_HEADAUDIO "Build HeadAudio lip sync provider (mouth shapes from the assistant's speech)" ON)
option(VASDK_BUILD_LIPSYNC_NET "Build VASDK's lip sync net (mouth shapes from the assistant's speech, any language)" ON)

# Transcription
option(VASDK_BUILD_GLADIAPP "Build Gladiapp transcription provider" OFF)
option(VASDK_BUILD_SONIOXPP_STT "Build SonioxPP transcription provider" OFF)
option(VASDK_BUILD_DEEPGRAMPP_STT "Build Deepgrampp transcription provider" OFF)
option(VASDK_BUILD_CARTESIAPP_STT "Build CartesiaPP transcription provider" OFF)
option(VASDK_BUILD_FISHAUDIOPP_STT "Build FishAudioPP transcription provider" OFF)
option(VASDK_BUILD_GRADIUMPP_STT "Build GradiumPP transcription provider" OFF)
option(VASDK_BUILD_PARAKEET "Build Parakeet transcription provider" OFF)
option(VASDK_BUILD_COHERE_TRANSCRIBE "Build Cohere Transcribe STT provider (14 languages, GGUF on llama.cpp; downloads 473 MB)" OFF)
option(VASDK_BUILD_MOONSHINE_STT "Build Moonshine STT provider" OFF)
option(VASDK_BUILD_WHISPERCPP "Build WhisperCpp transcription provider" OFF)
option(VASDK_BUILD_WHISTLE_STT "Build Whistle STT provider (Cactus Compute, prebuilt needle engine)" ON)
option(VASDK_BUILD_TINYASR "Build tinyasr STT provider (73 languages in packs of 30 to 40 MB; tinyasrpp, on the CPU)" ON)
option(VASDK_BUILD_VOZ_STT "Build Voz STT provider (Desert Ant Labs; needs a platform recognizer wrapping their SDK)" OFF)

# Voice Synthesis
option(VASDK_BUILD_DEEPGRAMPP_TTS "Build Deepgrampp voice synthesis provider" OFF)
option(VASDK_BUILD_CARTESIAPP_TTS "Build CartesiaPP voice synthesis provider" OFF)
option(VASDK_BUILD_FISHAUDIOPP_TTS "Build FishAudioPP voice synthesis provider" OFF)
option(VASDK_BUILD_GRADIUMPP_TTS "Build GradiumPP voice synthesis provider" OFF)
option(VASDK_BUILD_SONIOXPP_TTS "Build SonioxPP voice synthesis provider" OFF)
option(VASDK_BUILD_SUPERTONIC_TTS "Build Supertonic TTS provider" OFF)
option(VASDK_BUILD_POCKET_TTS "Build Pocket TTS provider (flow-matching ONNX TTS at 24 kHz)" ON)
option(VASDK_BUILD_PHONON_TTS "Build Phonon TTS provider (flow-matching GGUF TTS at 24 kHz on ggml)" OFF)
option(VASDK_BUILD_MOSS_TTS "Build MOSS-TTS-Nano provider (multilingual autoregressive ONNX TTS at 48 kHz, ~710 MB models)" OFF)
option(VASDK_BUILD_NEUTTS "Build NeuTTS Mini 1 provider (Neuphonic's GGUF TTS at 24 kHz on its own ggml runtime, nine languages)" ON)

# Echo cancellation
if(ANDROID)   # its devices cancel echo themselves (AAudio's voice-communication mode)
    option(VASDK_BUILD_LOCALVQE "Build LocalVQE echo cancellation provider (open speakers; GGUF model on ggml)" OFF)
else()
    option(VASDK_BUILD_LOCALVQE "Build LocalVQE echo cancellation provider (open speakers; GGUF model on ggml)" ON)
endif()

# Audio processing
option(VASDK_BUILD_RNNOISE "Build RNNoise noise-suppression DSP provider" ON)
option(VASDK_BUILD_VIZANIM "Build VizAnim audio features for live animations" ON)

# LLM inference
option(VASDK_BUILD_LLAMACPP "Build llama.cpp local LLM provider (offline GGUF inference)" OFF)
option(VASDK_DOWNLOAD_LLAMACPP_MODEL "Download the GGUF model file for llama.cpp during configure" OFF)

# NNAPI execution provider (Android only)
if(ANDROID)
    option(VASDK_USE_NNAPI "Enable NNAPI execution provider for ONNX Runtime on Android" OFF)
else()
    option(VASDK_USE_NNAPI "Enable NNAPI execution provider for ONNX Runtime on Android" OFF)
endif()


#  Dependencies 

# nlohmann_json is declared and made available in the top-level CMakeLists.txt

# Check if ONNX Runtime is needed by any enabled module
set(VASDK_NEEDS_ONNXRUNTIME OFF)
if(VASDK_BUILD_SILERO_VAD OR VASDK_BUILD_PARAKEET OR VASDK_BUILD_MOONSHINE_STT OR VASDK_BUILD_SUPERTONIC_TTS OR VASDK_BUILD_SMART_TURN_V3 OR VASDK_BUILD_TURN1MINI OR VASDK_BUILD_POCKET_TTS OR VASDK_BUILD_MOSS_TTS OR VASDK_BUILD_PYANNOTE_SPEAKER OR VASDK_BUILD_LIPSYNC_NET OR VASDK_BUILD_MINILM_NLU OR VASDK_BUILD_GLINER_NER)
    set(VASDK_NEEDS_ONNXRUNTIME ON)
endif()

# ONNX Runtime (SileroVAD, Parakeet, SupertonicTTS)
if(VASDK_NEEDS_ONNXRUNTIME)
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/FindONNXRuntime.cmake)
endif()

# Model downloads, at configure time. VASDK_DOWNLOAD_MODELS off (a project that embeds VASDK, a
# package): none, each provider's own switch follows it, and models come at run time instead
# (docs/integrating.md, "Models"). The scripts still run: they set the paths the tests use.
set(_vasdk_fetch_models ON)
if(DEFINED VASDK_DOWNLOAD_MODELS AND NOT VASDK_DOWNLOAD_MODELS)
    set(_vasdk_fetch_models OFF)
    foreach(_switch COHERE_TRANSCRIBE_MODEL LLAMACPP_MODEL MOONSHINE_MODEL MOSS_TTS_MODELS NEUTTS_MODELS PARAKEET_MODEL PHONON_TTS_MODEL
                    POCKET_TTS_MODELS SUPERTONIC_MODELS WHISPERCPP_MODEL WHISTLE_STT_MODEL SMARTTURN_V3_MODEL TINYASR_MODEL TURN1MINI_MODEL
                    LIPSYNC_NET_MODEL LOCALVQE_MODEL)
        set(VASDK_DOWNLOAD_${_switch} OFF)
    endforeach()
    message(STATUS "VASDK: VASDK_DOWNLOAD_MODELS is off: no model is downloaded at configure time")
endif()
# Every Download*.cmake below fetches from the model manifest, as the model store does at run time
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/VASDKModels.cmake)

if(VASDK_BUILD_SILERO_VAD AND _vasdk_fetch_models)
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/DownloadSileroVADModel.cmake)
endif()

# Platform gaps: off there, with a warning (AGENTS.md, "Third-party integrations", rule 4)
if(ANDROID AND VASDK_BUILD_FFMPEG_AUDIO)
    message(WARNING "FFmpegAudio: not supported on Android: the build doesn't fetch FFmpeg for the NDK; turning VASDK_BUILD_FFMPEG_AUDIO off")
    set(VASDK_BUILD_FFMPEG_AUDIO OFF CACHE BOOL "Build FFmpeg audio file provider" FORCE)
endif()
if(MSVC AND VASDK_BUILD_NEUTTS)
    # libneutts builds only with clang-cl; a Visual Studio generator gets it as the ClangCL toolset,
    # which its "C++ Clang tools" component installs
    if(CMAKE_GENERATOR MATCHES "Visual Studio")
        file(GLOB _vasdk_clang_cl "${CMAKE_GENERATOR_INSTANCE}/MSBuild/Microsoft/VC/*/Platforms/*/PlatformToolsets/ClangCL")
    else()
        find_program(VASDK_CLANG_CL clang-cl)
        set(_vasdk_clang_cl ${VASDK_CLANG_CL})
    endif()
    if(NOT _vasdk_clang_cl)
        message(WARNING "NeuTTS: not supported on Windows without clang-cl: libneutts builds only with it (Visual Studio's C++ Clang tools); turning VASDK_BUILD_NEUTTS off")
        set(VASDK_BUILD_NEUTTS OFF CACHE BOOL "Build NeuTTS Mini 1 provider" FORCE)
    endif()
endif()
if(ANDROID AND VASDK_BUILD_RNNOISE)
    message(WARNING "RNNoise: not supported on Android: its fetch builds for desktop only; turning VASDK_BUILD_RNNOISE off")
    set(VASDK_BUILD_RNNOISE OFF CACHE BOOL "Build RNNoise noise-suppression DSP provider" FORCE)
endif()

# FFmpeg (audio file decoding for FFmpegAudioSource)
if(VASDK_BUILD_FFMPEG_AUDIO AND NOT ANDROID)
    list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
    find_package(FFmpeg)
    if(NOT FFmpeg_FOUND)
        message(WARNING "FFmpeg not found - disabling FFmpeg audio provider")
        set(VASDK_BUILD_FFMPEG_AUDIO OFF CACHE BOOL "Build FFmpeg audio file provider" FORCE)
    endif()
endif()

# RNNoise noise-suppression provider
if(VASDK_BUILD_RNNOISE AND NOT ANDROID)
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/FetchRNNoise.cmake)
endif()

# VizAnim
if(VASDK_BUILD_VIZANIM)
    include(${CMAKE_CURRENT_SOURCE_DIR}/VizAnim/CMakeLists.txt)
endif()

if(VASDK_BUILD_PARAKEET AND NOT ANDROID)
    set(VASDK_DOWNLOAD_PARAKEET_MODEL ON CACHE BOOL "Download Parakeet ONNX model files")
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/DownloadParakeetModel.cmake)
endif()

if(VASDK_BUILD_COHERE_TRANSCRIBE AND NOT ANDROID)
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/DownloadCohereTranscribeModel.cmake)
endif()

if(VASDK_BUILD_SUPERTONIC_TTS AND NOT ANDROID)
    set(VASDK_DOWNLOAD_SUPERTONIC_MODELS ON CACHE BOOL "Download Supertonic 3 TTS model files")
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/DownloadSupertonicModels.cmake)
endif()

if(VASDK_BUILD_POCKET_TTS AND NOT ANDROID)
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/DownloadPocketTTSModels.cmake)
endif()

if(VASDK_BUILD_PHONON_TTS AND NOT ANDROID)
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/DownloadPhononTTSModel.cmake)
endif()

if(VASDK_BUILD_MOSS_TTS AND NOT ANDROID)
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/DownloadMossTTSModels.cmake)
endif()

if(VASDK_BUILD_NEUTTS AND NOT ANDROID)
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/DownloadNeuttsModels.cmake)
endif()

if(VASDK_BUILD_MOONSHINE_STT)
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/DownloadMoonshineModel.cmake)
endif()

if(VASDK_BUILD_WHISPERCPP AND NOT ANDROID)
    set(VASDK_DOWNLOAD_WHISPERCPP_MODEL ON CACHE BOOL "Download whisper.cpp GGML model file")
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/DownloadWhisperCppModel.cmake)
endif()

if(VASDK_BUILD_WHISTLE_STT)
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/DownloadWhistleSTT.cmake)
endif()

if(VASDK_BUILD_TINYASR AND NOT ANDROID)
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/DownloadTinyAsrModel.cmake)
endif()

if(VASDK_BUILD_MINILM_NLU AND NOT ANDROID)
    if(_vasdk_fetch_models)
        include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/DownloadMiniLmModel.cmake)
    else()
        set(MINILM_MODEL_DIR "${CMAKE_CURRENT_BINARY_DIR}/models/minilm")
    endif()
endif()

if(VASDK_BUILD_GLINER_NER AND NOT ANDROID)
    if(_vasdk_fetch_models)
        include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/DownloadGlinerModel.cmake)
    else()
        set(GLINER_MODEL_DIR "${CMAKE_CURRENT_BINARY_DIR}/models/gliner")
    endif()
endif()

if(VASDK_BUILD_SMART_TURN_V3 AND NOT ANDROID AND _vasdk_fetch_models)
    set(VASDK_DOWNLOAD_SMARTTURN_V3_MODEL ON CACHE BOOL "Download SmartTurn V3 ONNX model file")
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/DownloadSmartTurnModel.cmake)
endif()

if(VASDK_BUILD_TURN1MINI AND NOT ANDROID AND _vasdk_fetch_models)
    set(VASDK_DOWNLOAD_TURN1MINI_MODEL ON CACHE BOOL "Download the turn-1-mini ONNX model file")
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/DownloadTurn1MiniModel.cmake)
endif()

if(VASDK_BUILD_LIPSYNC_NET AND NOT ANDROID AND _vasdk_fetch_models)
    set(VASDK_DOWNLOAD_LIPSYNC_NET_MODEL ON CACHE BOOL "Download the LipSyncNet ONNX model file")
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/DownloadLipSyncNetModel.cmake)
endif()

if(VASDK_BUILD_LOCALVQE AND NOT ANDROID AND _vasdk_fetch_models)
    set(VASDK_DOWNLOAD_LOCALVQE_MODEL ON CACHE BOOL "Download the LocalVQE GGUF model file")
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/DownloadLocalVqeModel.cmake)
endif()

if(VASDK_BUILD_PYANNOTE_SPEAKER AND NOT ANDROID AND _vasdk_fetch_models)
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/DownloadPyannoteEmbeddingModel.cmake)
endif()

if(VASDK_BUILD_LLAMACPP AND NOT ANDROID)
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/DownloadLlamaCppModel.cmake)
endif()

# miniaudio (single-header cross-platform audio I/O)
# Download only the single header - no git clone needed.
if(VASDK_BUILD_MINIAUDIO)
    set(_miniaudio_header "${VASDK_ROOT_BINARY_DIR}/_deps/miniaudio-src/miniaudio.h")
    if(NOT EXISTS "${_miniaudio_header}")
        message(STATUS "Downloading miniaudio.h 0.11.21")
        file(MAKE_DIRECTORY "${VASDK_ROOT_BINARY_DIR}/_deps/miniaudio-src")
        vasdk_download_file(
            "https://raw.githubusercontent.com/mackron/miniaudio/0.11.21/miniaudio.h"
            "${_miniaudio_header}"
            _miniaudio_status
            SHOW_PROGRESS
        )
        list(GET _miniaudio_status 0 _miniaudio_code)
        if(NOT _miniaudio_code EQUAL 0)
            file(REMOVE "${_miniaudio_header}")   # else the next configure takes it for the header
            message(FATAL_ERROR "miniaudio.h not downloaded: ${_miniaudio_status}")
        endif()
    endif()
    set(miniaudio_SOURCE_DIR "${VASDK_ROOT_BINARY_DIR}/_deps/miniaudio-src" CACHE PATH "" FORCE)
endif()

# SDL3 (audio I/O)
if(VASDK_BUILD_SDL)
    fetchcontent_declare(
        SDL3
        GIT_REPOSITORY https://github.com/libsdl-org/SDL.git
        GIT_TAG "release-3.2.16"
        ${VASDK_FETCH_EXCLUDE}   # its own install rules stay out of VASDK's
    )
    fetchcontent_makeavailable(SDL3)
endif()

# gladiapp (Gladia STT WebSocket client)
if(VASDK_BUILD_GLADIAPP)
    fetchcontent_declare(
        gladiapp
        GIT_REPOSITORY https://github.com/fatehmtd/gladiapp.git
        GIT_TAG        bae8f608f8547d55b8304253bf074b14deea49be   # no release tags: a commit, for reproducible builds
        ${VASDK_FETCH_EXCLUDE}   # its own install rules stay out of VASDK's
    )
    fetchcontent_makeavailable(gladiapp)
endif()

# libwebsockets, once, before the cloud clients that would otherwise bring their own on mbedTLS
if(VASDK_BUILD_DEEPGRAMPP_STT OR VASDK_BUILD_DEEPGRAMPP_TTS OR VASDK_BUILD_SONIOXPP_STT OR VASDK_BUILD_SONIOXPP_TTS
   OR VASDK_BUILD_CARTESIAPP_STT OR VASDK_BUILD_CARTESIAPP_TTS OR VASDK_BUILD_FISHAUDIOPP_STT OR VASDK_BUILD_FISHAUDIOPP_TTS
   OR VASDK_BUILD_GRADIUMPP_STT OR VASDK_BUILD_GRADIUMPP_TTS OR VASDK_BUILD_GLADIAPP)
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/FetchLibwebsockets.cmake)
endif()

# deepgrampp (Deepgram STT/TTS WebSocket client)
if(VASDK_BUILD_DEEPGRAMPP_STT OR VASDK_BUILD_DEEPGRAMPP_TTS)
    set(DEEPGRAMPP_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    fetchcontent_declare(
        deepgrampp
        GIT_REPOSITORY https://github.com/fatehmtd/deepgrampp.git
        GIT_TAG        d8a47447b0fbd5fe6b7c86455bc320db31173c51   # no release tags: a commit, for reproducible builds
        ${VASDK_FETCH_EXCLUDE}   # its own install rules stay out of VASDK's
    )
    fetchcontent_makeavailable(deepgrampp)
endif()

# sonioxpp (Soniox STT/TTS WebSocket clients)
if(VASDK_BUILD_SONIOXPP_STT OR VASDK_BUILD_SONIOXPP_TTS)
    set(SONIOX_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    fetchcontent_declare(
        sonioxpp
        GIT_REPOSITORY https://github.com/fatehmtd/SonioxPP.git
        GIT_TAG        60959d861cf45a25e9d0f84d716b2b49e69752c5   # no release tags: a commit, for reproducible builds
        ${VASDK_FETCH_EXCLUDE}   # its own install rules stay out of VASDK's
    )
    fetchcontent_makeavailable(sonioxpp)

    fetchcontent_declare(
        cppcodec
        GIT_REPOSITORY https://github.com/tplgy/cppcodec.git
        GIT_TAG        8019b8b580f8573c33c50372baec7039dfe5a8ce   # no release tags: a commit, for reproducible builds
        ${VASDK_FETCH_EXCLUDE}   # its own install rules stay out of VASDK's
    )
    fetchcontent_getproperties(cppcodec)
    if(NOT cppcodec_POPULATED)
        fetchcontent_populate(cppcodec)
    endif()
endif()

# cartesiapp (Cartesia STT/TTS REST + WebSocket client)
if(VASDK_BUILD_CARTESIAPP_STT OR VASDK_BUILD_CARTESIAPP_TTS)
    set(CARTESIAPP_BUILD_SAMPLES OFF CACHE BOOL "" FORCE)
    fetchcontent_declare(
        cartesiapp
        GIT_REPOSITORY https://github.com/fatehmtd/CartesiaPP.git
        GIT_TAG        77573b692cf60a743cbebeb71382e6ae37a1f4f0   # no release tags: a commit, for reproducible builds
        ${VASDK_FETCH_EXCLUDE}   # its own install rules stay out of VASDK's
    )
    fetchcontent_makeavailable(cartesiapp)
endif()

# fishaudiopp (Fish Audio STT/TTS REST + WebSocket client)
if(VASDK_BUILD_FISHAUDIOPP_STT OR VASDK_BUILD_FISHAUDIOPP_TTS)
    set(FISHAUDIOPP_BUILD_SAMPLES OFF CACHE BOOL "" FORCE)
    fetchcontent_declare(
        fishaudiopp
        GIT_REPOSITORY https://github.com/fatehmtd/fishaudiopp.git
        GIT_TAG        f699a1dc21670b75194d9b72e871896c19a040ac   # no release tags: a commit, for reproducible builds
        ${VASDK_FETCH_EXCLUDE}   # its own install rules stay out of VASDK's
    )
    fetchcontent_makeavailable(fishaudiopp)
endif()

# gradiumpp (Gradium STT/TTS REST + WebSocket client)
# NOTE: placed after cartesiapp/sonioxpp/fishaudiopp on purpose. GradiumPP's own
# CMakeLists.txt unconditionally fetches curl/libwebsockets/spdlog/nlohmann_json
# under the same FetchContent names those libraries use; when one of them (or
# FetchLibwebsockets.cmake) runs first, GradiumPP's fetch calls become no-ops
# that reuse the already-populated targets instead of building a second copy.
if(VASDK_BUILD_GRADIUMPP_STT OR VASDK_BUILD_GRADIUMPP_TTS)
    set(GRADIUM_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    fetchcontent_declare(
        gradiumpp
        GIT_REPOSITORY https://github.com/fatehmtd/GradiumPP.git
        GIT_TAG        ac05df7e4de39be77e7880a7a12b38ef2cd29965   # no release tags: a commit, for reproducible builds
        ${VASDK_FETCH_EXCLUDE}   # its own install rules stay out of VASDK's
    )
    fetchcontent_makeavailable(gradiumpp)
endif()

# Moonshine core sources: streaming model, ORT utils, tokenizer (source-only - compiled into MoonshineSTT)
if(VASDK_BUILD_MOONSHINE_STT)
    fetchcontent_declare(
        moonshine_core
        GIT_REPOSITORY https://github.com/moonshine-ai/moonshine.git
        GIT_TAG        234f60faa0eb388b01cdf7e60aca232af37aefda
        ${VASDK_FETCH_EXCLUDE}   # its own install rules stay out of VASDK's
    )
    fetchcontent_getproperties(moonshine_core)
    if(NOT moonshine_core_POPULATED)
        fetchcontent_populate(moonshine_core)
    endif()
endif()

# supertonic TTS helper sources (source-only, no CMake)
if(VASDK_BUILD_SUPERTONIC_TTS)
    # Pinned to the final commit before upstream archived the repo; helper.cpp here matches Supertonic 3.
    fetchcontent_declare(
        supertonic
        GIT_REPOSITORY https://github.com/supertone-inc/supertonic.git
        GIT_TAG        1e9799e964ea4c0dad7cde993b65c3c813a7b373
        ${VASDK_FETCH_EXCLUDE}   # its own install rules stay out of VASDK's
    )
    fetchcontent_getproperties(supertonic)
    if(NOT supertonic_POPULATED)
        fetchcontent_populate(supertonic)
    endif()
endif()

# ggml, once, before the two projects that would otherwise bring their own
if(VASDK_BUILD_LLAMACPP OR VASDK_BUILD_COHERE_TRANSCRIBE OR VASDK_BUILD_WHISPERCPP OR VASDK_BUILD_PHONON_TTS OR VASDK_BUILD_LOCALVQE)
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/FetchGgml.cmake)
endif()

# llama.cpp (local LLM inference via GGUF models; Cohere Transcribe, with its audio library mtmd)
# Force static so llama is bundled into the provider libraries.
if(VASDK_BUILD_LLAMACPP OR VASDK_BUILD_COHERE_TRANSCRIBE)
    if(VASDK_BUILD_COHERE_TRANSCRIBE)
        set(LLAMA_BUILD_MTMD  ON  CACHE BOOL "" FORCE)
        set(MTMD_VIDEO        OFF CACHE BOOL "" FORCE)   # it runs ffmpeg
    endif()
    set(LLAMA_BUILD_TESTS     OFF CACHE BOOL "" FORCE)
    set(LLAMA_BUILD_EXAMPLES  OFF CACHE BOOL "" FORCE)
    set(LLAMA_BUILD_SERVER    OFF CACHE BOOL "" FORCE)
    fetchcontent_declare(
        llamacpp
        GIT_REPOSITORY https://github.com/ggml-org/llama.cpp.git
        GIT_TAG        d525f61eb8e29a431dcc4581c58bab40225d1fcb  # 2026-12-16, what ggml v1.3.0 was synced from (cmake/FetchGgml.cmake)
        ${VASDK_FETCH_EXCLUDE}   # its own install rules stay out of VASDK's
    )

    fetchcontent_getproperties(llamacpp)
    if(NOT llamacpp_POPULATED)
        fetchcontent_populate(llamacpp)
    endif()

    # Force static builds so llama is linked into the provider libraries
    # rather than emitting separate DLLs that must be distributed alongside
    # the executable.  Set this immediately before add_subdirectory so it
    # only affects llama.cpp and its sub-dependencies, not any
    # previously configured targets such as SDL3.
    # A normal variable, saved and put back, so the outer project's cache is left alone.
    set(_vasdk_saved_shared_libs ${BUILD_SHARED_LIBS})
    set(BUILD_SHARED_LIBS OFF)
    add_subdirectory(${llamacpp_SOURCE_DIR} ${llamacpp_BINARY_DIR} EXCLUDE_FROM_ALL)   # its own install rules stay out of VASDK's
    set(BUILD_SHARED_LIBS ${_vasdk_saved_shared_libs})
endif()

# tinyasrpp (tinyasr's speech recognition). Static, so that it links into the provider library.
if(VASDK_BUILD_TINYASR)
    set(_vasdk_saved_shared_libs ${BUILD_SHARED_LIBS})
    set(BUILD_SHARED_LIBS OFF)
    fetchcontent_declare(
        tinyasrpp
        GIT_REPOSITORY https://github.com/fatehmtd/tiny-asr-pp.git
        GIT_TAG        9319cb61aef26159d7e74121009676e2dc6252d5   # after v0.1.0: loads the .gz packs
        ${VASDK_FETCH_EXCLUDE}   # its own install rules stay out of VASDK's
    )
    fetchcontent_makeavailable(tinyasrpp)
    set(BUILD_SHARED_LIBS ${_vasdk_saved_shared_libs})
endif()

# whisper.cpp (local Whisper STT)
# Pin to a specific release for reproducible builds; update as needed.
# Force static so whisper is linked into vasdk_whispercpp rather than
# emitting separate DLLs that would need to be distributed alongside the exe.
# BUILD_SHARED_LIBS may be ON at this point (e.g. set by SDL3), so we
# override it explicitly for whisper.cpp's configuration.
if(VASDK_BUILD_WHISPERCPP)
    set(_vasdk_saved_shared_libs ${BUILD_SHARED_LIBS})
    set(BUILD_SHARED_LIBS OFF)
    set(WHISPER_BUILD_TESTS   OFF CACHE BOOL "" FORCE)
    set(WHISPER_BUILD_SERVER  OFF CACHE BOOL "" FORCE)
    fetchcontent_declare(
        whispercpp
        GIT_REPOSITORY https://github.com/ggml-org/whisper.cpp.git
        GIT_TAG        v1.9.6  # the first on ggml 1.x (cmake/FetchGgml.cmake)
        ${VASDK_FETCH_EXCLUDE}   # its own install rules stay out of VASDK's
    )
    fetchcontent_makeavailable(whispercpp)
    set(BUILD_SHARED_LIBS ${_vasdk_saved_shared_libs})
endif()

# Propagate key variables to parent scope for DLL copy steps in consumer targets
if(VASDK_NEEDS_ONNXRUNTIME)
    set(onnxruntime_SOURCE_DIR "${onnxruntime_SOURCE_DIR}" PARENT_SCOPE)
endif()

if(VASDK_BUILD_LLAMACPP AND DEFINED VASDK_LLAMACPP_MODEL_FILENAME)
    set(VASDK_LLAMACPP_MODEL_FILENAME "${VASDK_LLAMACPP_MODEL_FILENAME}" PARENT_SCOPE)
endif()

if(VASDK_ENABLE_CTRACK AND TARGET vasdk_ctrack_iface)
    foreach(_tgt
        vasdk_vizanim
        vasdk_silero_vad
        vasdk_parakeet
        vasdk_pocket_tts
        vasdk_moss_tts
        vasdk_smartturn_v3
        vasdk_turn1mini
    )
        if(TARGET ${_tgt})
            # Header-only: its headers and defines, no link (kept out of the C++ package's link interface)
            target_include_directories(${_tgt} PRIVATE $<TARGET_PROPERTY:vasdk_ctrack_iface,INTERFACE_INCLUDE_DIRECTORIES>)
            target_compile_definitions(${_tgt} PRIVATE $<TARGET_PROPERTY:vasdk_ctrack_iface,INTERFACE_COMPILE_DEFINITIONS>)
        endif()
    endforeach()
endif()

#  Provider libraries 

# Determine library type based on user option
if(VASDK_THIRDPARTY_SHARED_LIBS)
    set(VASDK_THIRDPARTY_LIB_TYPE SHARED)
else()
    set(VASDK_THIRDPARTY_LIB_TYPE STATIC)
endif()

if(VASDK_BUILD_FFMPEG_AUDIO)
    add_subdirectory(FFmpegAudio)
endif()

if(VASDK_BUILD_MINIAUDIO)
    add_subdirectory(MiniAudio)
endif()

if(VASDK_BUILD_SDL)
    add_subdirectory(SDL)
endif()

if(VASDK_BUILD_AAUDIO)
    if(ANDROID)
        add_subdirectory(AAudio)
    else()
        message(WARNING "AAudio: not supported on ${CMAKE_SYSTEM_NAME}: AAudio is Android's audio API; use miniaudio there")
    endif()
endif()

if(VASDK_BUILD_LIBDATACHANNEL_WEBRTC)
    add_subdirectory(LibDataChannelWebRtc)
endif()

if(VASDK_BUILD_SILERO_VAD)
    add_subdirectory(SileroVAD)
endif()

if(VASDK_BUILD_ENERGY_ZCR_VAD)
    add_subdirectory(EnergyZCRVAD)
endif()

if(VASDK_BUILD_GLADIAPP)
    add_subdirectory(GladiappTranscription)
endif()

if(VASDK_BUILD_SONIOXPP_STT)
    add_subdirectory(SonioxppTranscription)
endif()

if(VASDK_BUILD_DEEPGRAMPP_STT)
    add_subdirectory(DeepgramppTranscription)
endif()

if(VASDK_BUILD_CARTESIAPP_STT)
    add_subdirectory(CartesiappTranscription)
endif()

if(VASDK_BUILD_FISHAUDIOPP_STT)
    add_subdirectory(FishaudioppTranscription)
endif()

if(VASDK_BUILD_GRADIUMPP_STT)
    add_subdirectory(GradiumppTranscription)
endif()

if(VASDK_BUILD_PARAKEET)
    add_subdirectory(Parakeet)
endif()

if(VASDK_BUILD_COHERE_TRANSCRIBE)
    add_subdirectory(CohereTranscribe)
endif()

if(VASDK_BUILD_WHISPERCPP)
    add_subdirectory(WhisperCpp)
endif()

if(VASDK_BUILD_MOONSHINE_STT)
    add_subdirectory(MoonshineSTT)
endif()

if(VASDK_BUILD_WHISTLE_STT)
    add_subdirectory(WhistleSTT)
endif()

if(VASDK_BUILD_TINYASR)
    add_subdirectory(TinyASR)
endif()

if(VASDK_BUILD_VOZ_STT)
    add_subdirectory(VozSTT)
endif()

if(VASDK_BUILD_DEEPGRAMPP_TTS)
    add_subdirectory(DeepgramppVoiceSynthesis)
endif()

if(VASDK_BUILD_CARTESIAPP_TTS)
    add_subdirectory(CartesiappVoiceSynthesis)
endif()

if(VASDK_BUILD_FISHAUDIOPP_TTS)
    add_subdirectory(FishaudioppVoiceSynthesis)
endif()

if(VASDK_BUILD_GRADIUMPP_TTS)
    add_subdirectory(GradiumppVoiceSynthesis)
endif()

if(VASDK_BUILD_SONIOXPP_TTS)
    add_subdirectory(SonioxppVoiceSynthesis)
endif()

if(VASDK_BUILD_SUPERTONIC_TTS)
    add_subdirectory(SupertonicTTS)
endif()

if(VASDK_BUILD_POCKET_TTS)
    add_subdirectory(PocketTTS)
endif()

if(VASDK_BUILD_PHONON_TTS)
    add_subdirectory(PhononTTS)
endif()

if(VASDK_BUILD_MOSS_TTS)
    add_subdirectory(MossTTS)
endif()

if(VASDK_BUILD_NEUTTS)
    add_subdirectory(NeuTTS)
endif()

if(VASDK_BUILD_LOCALVQE)
    add_subdirectory(LocalVQE)
endif()

if(VASDK_BUILD_RNNOISE)
    add_subdirectory(RNNoise)
endif()

if(VASDK_BUILD_MINILM_NLU AND VASDK_ENABLE_ENGINE_CONFIG)
    add_subdirectory(MiniLmNlu)
endif()

if(VASDK_BUILD_GLINER_NER AND VASDK_ENABLE_ENGINE_CONFIG)
    add_subdirectory(GlinerNer)
endif()

if(VASDK_BUILD_SMART_TURN_V3)
    add_subdirectory(SmartTurnV3)
endif()

if(VASDK_BUILD_TURN1MINI)
    add_subdirectory(Turn1Mini)
endif()

if(VASDK_BUILD_PYANNOTE_SPEAKER)
    add_subdirectory(PyannoteSpeaker)
endif()

if(VASDK_BUILD_HEADAUDIO)
    add_subdirectory(HeadAudio)
endif()

if(VASDK_BUILD_LIPSYNC_NET)
    add_subdirectory(LipSyncNet)
endif()

if(VASDK_BUILD_LLAMACPP)
    add_subdirectory(LlamaCpp)
endif()

# Where SonioxPP's libwebsockets isn't the one of FetchLibwebsockets.cmake, it runs on mbedTLS with an
# OpenSSL-compatible wrapper (X509_new, SSL_CTX_new, ...); linked beside libdatachannel, which uses OpenSSL, those names take over some of its calls
# and its DTLS handshake crashes. Pick one per build until SonioxPP stops exporting them.
if(NOT VASDK_LIBWEBSOCKETS_ON_OPENSSL AND TARGET vasdk_libdatachannel_webrtc AND (TARGET vasdk_sonioxpp_stt OR TARGET vasdk_sonioxpp_tts))
    message(WARNING "LibDataChannelWebRtc: not usable beside SonioxPP: its libwebsockets exports OpenSSL's "
                    "X509/SSL names, which break libdatachannel's DTLS. Turn off VASDK_BUILD_SONIOXPP_STT/TTS "
                    "or VASDK_BUILD_LIBDATACHANNEL_WEBRTC.")
endif()

# Provider catalog (engine config ids -> providers); needs the protobuf-based engine config
if(VASDK_ENABLE_ENGINE_CONFIG)
    add_subdirectory(ProviderCatalog)
    # Provider evaluation on real speech (docs/evaluation.md): a tool and its ctests
    if(VASDK_BUILD_TESTS AND NOT ANDROID)
        add_subdirectory(Evaluation)
    endif()
endif()

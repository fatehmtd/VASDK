# The one ggml of VASDK's tree, static: llama.cpp, Cohere Transcribe, whisper.cpp, Phonon and LocalVQE all use it, whichever are built.
# llama.cpp and whisper.cpp bring a ggml of their own and skip it when the target exists, so this runs before them.
# Its version and llama.cpp's commit (VASDK_3P_IMPL/CMakeLists.txt) move together: a ggml release names the llama.cpp
# commit it was synced from in scripts/sync-llama.last. NeuTTS keeps a patched one inside its own shared library.
if(TARGET ggml)
    get_property(_vasdk_owns_ggml GLOBAL PROPERTY VASDK_OWNS_GGML)
    if(NOT _vasdk_owns_ggml)
        message(FATAL_ERROR "ggml is already in this build, from outside VASDK: VASDK's providers need its own (ggml v1.3.0). "
            "Turn off VASDK_BUILD_LLAMACPP, VASDK_BUILD_COHERE_TRANSCRIBE, VASDK_BUILD_WHISPERCPP, VASDK_BUILD_PHONON_TTS and VASDK_BUILD_LOCALVQE, or use an installed VASDK C library, which keeps its ggml inside")
    endif()
    return()
endif()

include(FetchContent)
set(GGML_BUILD_TESTS    OFF CACHE BOOL "" FORCE)
set(GGML_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(GGML_LLAMAFILE_DEFAULT ON)   # its faster matrix products, as llama.cpp turns them on for its own copy
if(ANDROID)
    set(GGML_OPENMP   ON  CACHE BOOL "" FORCE)
    set(GGML_NATIVE   OFF CACHE BOOL "" FORCE)  # toolchain already sets -march=armv8-a
    # Force-enable NEON/dotprod/fp16 that NDK clang supports but ggml doesn't auto-detect
    set(GGML_CPU_ARM_ARCH "armv8.2-a+dotprod+fp16" CACHE STRING "" FORCE)
endif()
if(DEFINED VASDK_ENABLE_AVX2 AND NOT VASDK_ENABLE_AVX2 AND NOT ANDROID)
    # A binary for other machines than this one (the release presets): ggml would build for this CPU
    foreach(_instructions NATIVE SSE42 AVX AVX2 BMI2 FMA F16C)
        set(GGML_${_instructions} OFF CACHE BOOL "Off with VASDK_ENABLE_AVX2")
    endforeach()
endif()
FetchContent_Declare(
    ggml
    GIT_REPOSITORY https://github.com/ggml-org/ggml.git
    GIT_TAG        v1.3.0
    GIT_SHALLOW    ON
    ${VASDK_FETCH_EXCLUDE}   # its own install rules stay out of VASDK's
)
# Static (no DLLs to ship). A normal variable, saved and put back, so the outer project's cache is left alone.
set(_vasdk_saved_shared_libs ${BUILD_SHARED_LIBS})
set(BUILD_SHARED_LIBS OFF)
FetchContent_MakeAvailable(ggml)
set(BUILD_SHARED_LIBS ${_vasdk_saved_shared_libs})
set_property(GLOBAL PROPERTY VASDK_OWNS_GGML ON)

# Phonon checkpoints have tensor names longer than ggml's default 64 characters.
# GGML_MAX_NAME sizes ggml_tensor::name, so ggml and everything that includes ggml.h must agree on it:
# PUBLIC on ggml-base, which reaches ggml itself and every consumer.
target_compile_definitions(ggml-base PUBLIC GGML_MAX_NAME=128)

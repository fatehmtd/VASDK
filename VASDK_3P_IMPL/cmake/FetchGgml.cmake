# ggml (PhononTTS and LocalVQE share it), static.
# Reuse the ggml llama.cpp / whisper.cpp already build so the binary links one ggml;
# fetch a pinned release (static) only when neither is enabled.
if(NOT TARGET ggml)
    include(FetchContent)
    set(GGML_BUILD_TESTS    OFF CACHE BOOL "" FORCE)
    set(GGML_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    if(ANDROID)
        # Arm KleidiAI GEMM kernels: much faster Q8_0 matmuls on Cortex CPUs.
        set(GGML_CPU_KLEIDIAI ON CACHE BOOL "" FORCE)
    endif()
    # Static ggml (no DLLs to ship), without touching the cache value other providers see.
    set(BUILD_SHARED_LIBS OFF)
    FetchContent_Declare(
        ggml
        GIT_REPOSITORY https://github.com/ggml-org/ggml.git
        GIT_TAG        v0.27.0
        GIT_SHALLOW    ON
        ${VASDK_FETCH_EXCLUDE}   # its own install rules stay out of VASDK's
    )
    FetchContent_MakeAvailable(ggml)
endif()

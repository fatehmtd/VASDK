# --- Cohere Transcribe 2.0 Nano (manifest id cohere_transcribe), GGUF Q8_0, 473 MB ---
# The decoder and the audio encoder (mmproj), from ggml-org/cohere-transcribe-2.0-nano-GGUF at the manifest's revision.
# -DVASDK_DOWNLOAD_COHERE_TRANSCRIBE_MODEL=OFF skips the download.
option(VASDK_DOWNLOAD_COHERE_TRANSCRIBE_MODEL "Download the Cohere Transcribe GGUF model files" ON)
set(COHERE_TRANSCRIBE_MODEL_DIR "${CMAKE_CURRENT_BINARY_DIR}/models/cohere_transcribe" CACHE PATH "Directory to store the Cohere Transcribe model files")
if(VASDK_DOWNLOAD_COHERE_TRANSCRIBE_MODEL)
    vasdk_download_model(cohere_transcribe DIRECTORY "${COHERE_TRANSCRIBE_MODEL_DIR}" STRIP cohere_transcribe/)
else()
    message(STATUS "Cohere Transcribe model download disabled. Place model files in: ${COHERE_TRANSCRIBE_MODEL_DIR}/")
endif()

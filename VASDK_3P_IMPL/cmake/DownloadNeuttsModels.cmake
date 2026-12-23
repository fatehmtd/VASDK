# --- NeuTTS Mini 1 (manifest id neutts_mini), GGUF, ~80 MB ---
# The backbone and decoder (neuphonic/neutts-mini-1, gated: accept its terms on Hugging Face and set
# HF_TOKEN) and the 22 stock voices with voices.json (github.com/neuphonic/neutts). NeuTTS Open
# License 1.1: commercial use only under 1 million USD of yearly revenue (docs/providers/neutts.md).
# Not downloaded: the voice encoder (cloning) and the Japanese dictionary.
# -DVASDK_DOWNLOAD_NEUTTS_MODELS=OFF skips the download; -DNEUTTS_MODEL_DIR moves it.
option(VASDK_DOWNLOAD_NEUTTS_MODELS
    "Download NeuTTS Mini 1 model files and voices during CMake configure" ON)
set(NEUTTS_MODEL_DIR
    "${CMAKE_CURRENT_BINARY_DIR}/models/neutts_mini"
    CACHE PATH "Directory to store NeuTTS Mini 1 model files")
if(VASDK_DOWNLOAD_NEUTTS_MODELS)
    vasdk_download_model(neutts_mini DIRECTORY "${NEUTTS_MODEL_DIR}" STRIP neutts_mini/)
else()
    message(STATUS "[NeuTTS] Model download disabled. Place model files in: ${NEUTTS_MODEL_DIR}/")
endif()
set(NEUTTS_MODEL_DIR "${NEUTTS_MODEL_DIR}" PARENT_SCOPE)

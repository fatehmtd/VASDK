# --- NeuTTS Mini 1 (manifest id neutts_mini), GGUF, ~80 MB ---
# The backbone and decoder (neuphonic/neutts-mini-1, gated: accept its terms on Hugging Face and set
# HF_TOKEN) and the 22 stock voices with voices.json (github.com/neuphonic/neutts). NeuTTS Open
# License 1.1: commercial use only under 1 million USD of yearly revenue (docs/providers/neutts.md).
# Opt-in extras, into the same folder: -DVASDK_DOWNLOAD_NEUTTS_JAPANESE=ON (neutts_japanese, Open JTalk's
# dictionary, 107 MB, BSD-3-Clause) for the Japanese voices, and -DVASDK_DOWNLOAD_NEUTTS_CLONING=ON
# (neutts_voice_encoder, 49 MB, Apache-2.0) to make a voice from a recording (clone_audio).
# -DVASDK_DOWNLOAD_NEUTTS_MODELS=OFF skips the download; -DNEUTTS_MODEL_DIR moves it.
option(VASDK_DOWNLOAD_NEUTTS_MODELS
    "Download NeuTTS Mini 1 model files and voices during CMake configure" ON)
option(VASDK_DOWNLOAD_NEUTTS_JAPANESE "Also download the Japanese dictionary NeuTTS needs for Japanese (107 MB)" OFF)
option(VASDK_DOWNLOAD_NEUTTS_CLONING "Also download the NeuTTS voice encoder, to clone a voice (49 MB)" OFF)
set(NEUTTS_MODEL_DIR
    "${CMAKE_CURRENT_BINARY_DIR}/models/neutts_mini"
    CACHE PATH "Directory to store NeuTTS Mini 1 model files")
if(VASDK_DOWNLOAD_NEUTTS_MODELS)
    vasdk_download_model(neutts_mini DIRECTORY "${NEUTTS_MODEL_DIR}" STRIP neutts_mini/)
    if(VASDK_DOWNLOAD_NEUTTS_JAPANESE)
        vasdk_download_model(neutts_japanese DIRECTORY "${NEUTTS_MODEL_DIR}" STRIP neutts_mini/)
    endif()
    if(VASDK_DOWNLOAD_NEUTTS_CLONING)
        vasdk_download_model(neutts_voice_encoder DIRECTORY "${NEUTTS_MODEL_DIR}" STRIP neutts_mini/)
    endif()
else()
    message(STATUS "[NeuTTS] Model download disabled. Place model files in: ${NEUTTS_MODEL_DIR}/")
endif()
set(NEUTTS_MODEL_DIR "${NEUTTS_MODEL_DIR}" PARENT_SCOPE)

# --- LipSyncNet model (manifest id lipsync_net), at configure time: VASDKModels.cmake ---
if(VASDK_DOWNLOAD_LIPSYNC_NET_MODEL)
    vasdk_download_model(lipsync_net DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/models" REQUIRED)
endif()

# --- LocalVQE model (manifest id localvqe), at configure time: VASDKModels.cmake ---
if(VASDK_DOWNLOAD_LOCALVQE_MODEL)
    vasdk_download_model(localvqe DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/models" REQUIRED)
endif()

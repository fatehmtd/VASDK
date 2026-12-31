# --- tinyasr packs: manifest id tinyasr (en-es-it-pt) or tinyasr_<pack>, 30 to 40 MB each ---
# -DTINYASR_MODELS picks them, by file name without .tzf.gz; docs/providers/tinyasr.md lists the languages of each:
#   -DTINYASR_MODELS="en-es-it-pt;fr-de"   English (the default, with Spanish, Italian and Portuguese), French and German
#   -DTINYASR_MODELS=all                   every pack (1.4 GB)
# A pack taken off the list stays on disk. -DVASDK_DOWNLOAD_TINYASR_MODEL=OFF downloads none.
option(VASDK_DOWNLOAD_TINYASR_MODEL "Download the tinyasr packs that TINYASR_MODELS lists" ON)
set(TINYASR_MODEL_DIR "${CMAKE_CURRENT_BINARY_DIR}/models/tinyasr" CACHE PATH "Directory to store the tinyasr packs")
set(TINYASR_MODELS "en-es-it-pt" CACHE STRING "tinyasr packs to download (a list), or all")
set(_vasdk_tinyasr_packs
    am ar be bg-sr-hr-bs-sl-mk bn el en-es-it-pt en-fa en-km en-ru-uk fa fr-de gu-bn-pa-si-or-as he hi-mr-ur hu-fi-et id-ms
    ja ka-hy kk-ky ko ku lt-lv mn my nl-sv-no-da-is-af pl-cs-sk ro-sq ta-te-kn-ml tg th-lo tk tr-az tt-ba uz vi yue zh)
if(VASDK_DOWNLOAD_TINYASR_MODEL)
    set(_packs ${TINYASR_MODELS})
    if(_packs STREQUAL "all")
        set(_packs ${_vasdk_tinyasr_packs})
    endif()
    foreach(_pack IN LISTS _packs)
        if(NOT _pack IN_LIST _vasdk_tinyasr_packs)
            string(REPLACE ";" ", " _known "${_vasdk_tinyasr_packs}")
            message(FATAL_ERROR "TINYASR_MODELS: no pack '${_pack}'. There are: ${_known}; or all")
        endif()
        set(_id tinyasr)
        if(NOT _pack STREQUAL "en-es-it-pt")
            string(REPLACE "-" "_" _id "tinyasr_${_pack}")
        endif()
        vasdk_download_model(${_id} DIRECTORY "${TINYASR_MODEL_DIR}" STRIP tinyasr/)
    endforeach()
else()
    message(STATUS "tinyasr model download disabled. Place .tzf.gz packs in: ${TINYASR_MODEL_DIR}/")
endif()

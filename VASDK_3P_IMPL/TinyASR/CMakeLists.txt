add_library(vasdk_tinyasr ${VASDK_THIRDPARTY_LIB_TYPE}
    TinyAsrTranscriptionProvider.h
    TinyAsrTranscriptionProvider.cpp
)

include(GenerateExportHeader)
generate_export_header(vasdk_tinyasr
    BASE_NAME VASDK_TINYASR
    EXPORT_FILE_NAME vasdk_tinyasr_export.h
)

target_include_directories(vasdk_tinyasr PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/..>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}>
    $<INSTALL_INTERFACE:include>
)

target_link_libraries(vasdk_tinyasr
    PUBLIC  VASDK
    PUBLIC  spdlog::spdlog
    PRIVATE tinyasrpp::tinyasrpp
    PRIVATE nlohmann_json::nlohmann_json
)

install(TARGETS vasdk_tinyasr COMPONENT vasdk_cpp_development EXCLUDE_FROM_ALL
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

install(FILES TinyAsrTranscriptionProvider.h ${CMAKE_CURRENT_BINARY_DIR}/vasdk_tinyasr_export.h
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/TinyASR
    COMPONENT vasdk_cpp_development EXCLUDE_FROM_ALL
)

if(VASDK_BUILD_TESTS)
    # On clips of the evaluation set (VASDK_DOWNLOAD_EVAL_DATA); skipped without them or the pack
    vasdk_add_gtest(vasdk_tinyasr LABEL model TIMEOUT 300 SOURCES tests/tinyasr_test.cpp
                    LIBRARIES vasdk_tinyasr MODELS_DIR ${CMAKE_CURRENT_BINARY_DIR}/../models)
    target_compile_definitions(vasdk_tinyasr_test PRIVATE
        VASDK_TEST_CLIPS_DIR="${CMAKE_CURRENT_BINARY_DIR}/../eval/vasdk_eval_v1/clips")
endif()

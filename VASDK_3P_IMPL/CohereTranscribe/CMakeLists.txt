add_library(vasdk_cohere_transcribe ${VASDK_THIRDPARTY_LIB_TYPE}
    CohereTranscribeProvider.h
    CohereTranscribeProvider.cpp
)

include(GenerateExportHeader)
generate_export_header(vasdk_cohere_transcribe
    BASE_NAME VASDK_COHERE_TRANSCRIBE
    EXPORT_FILE_NAME vasdk_cohere_transcribe_export.h
)

target_include_directories(vasdk_cohere_transcribe PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/..>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}>
    $<INSTALL_INTERFACE:include>
)

target_link_libraries(vasdk_cohere_transcribe
    PUBLIC  VASDK
    PUBLIC  spdlog::spdlog
    PRIVATE mtmd                         # llama.cpp's audio encoder (pulls in llama and ggml)
)

install(TARGETS vasdk_cohere_transcribe COMPONENT vasdk_cpp_development EXCLUDE_FROM_ALL
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

install(FILES CohereTranscribeProvider.h ${CMAKE_CURRENT_BINARY_DIR}/vasdk_cohere_transcribe_export.h
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/CohereTranscribe
    COMPONENT vasdk_cpp_development EXCLUDE_FROM_ALL
)

if(VASDK_BUILD_TESTS)
    # On clips of the evaluation set (VASDK_DOWNLOAD_EVAL_DATA); skipped without them or the model
    vasdk_add_gtest(vasdk_cohere_transcribe LABEL model TIMEOUT 300 SOURCES tests/cohere_transcribe_test.cpp
                    LIBRARIES vasdk_cohere_transcribe MODELS_DIR ${CMAKE_CURRENT_BINARY_DIR}/../models)
    target_compile_definitions(vasdk_cohere_transcribe_test PRIVATE
        VASDK_TEST_CLIPS_DIR="${CMAKE_CURRENT_BINARY_DIR}/../eval/vasdk_eval_v1/clips")
endif()

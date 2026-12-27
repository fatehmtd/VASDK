#  ggml
# Shared with llama.cpp, whisper.cpp and LocalVQE when they are enabled.
include(${CMAKE_CURRENT_LIST_DIR}/../cmake/FetchGgml.cmake)

# Phonon checkpoints have tensor names longer than ggml's default 64 characters.
# GGML_MAX_NAME sizes ggml_tensor::name, so ggml and everything that includes ggml.h
# must agree on it: put it on ggml-base as a PUBLIC definition, which reaches ggml
# itself and every consumer (llama.cpp included), instead of on this target alone.
target_compile_definitions(ggml-base PUBLIC GGML_MAX_NAME=128)

#  SentencePiece
# Shared with PocketTTS when both are enabled.
include(${CMAKE_CURRENT_LIST_DIR}/../cmake/FetchSentencepiece.cmake)


#  Library

add_library(vasdk_phonon_tts ${VASDK_THIRDPARTY_LIB_TYPE}
    PhononVoiceSynthesisProvider.hpp
    PhononVoiceSynthesisProvider.cpp
    impl/phonon.h
    impl/phonon.cpp
    impl/mimi.h
    impl/mimi.cpp
    impl/model_types.h
    impl/ops.h
    impl/normalize.h
    impl/normalize.cpp
    impl/normalize_tables.inc
    impl/unicode_props.inc
    impl/chunk.h
    impl/chunk.cpp
)

include(GenerateExportHeader)
generate_export_header(vasdk_phonon_tts
    BASE_NAME VASDK_PHONON_TTS
    EXPORT_FILE_NAME vasdk_phonon_tts_export.h
)

target_include_directories(vasdk_phonon_tts
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/..>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/impl
        ${sentencepiece_SOURCE_DIR}/src
)

target_link_libraries(vasdk_phonon_tts
    PUBLIC  spdlog::spdlog
    PUBLIC  VASDK
    PRIVATE ggml
    PRIVATE sentencepiece-static
)

# The engine's conv/attention loops are plain C++; let the compiler vectorise them.
if(MSVC)
    # /utf-8: the normalizer spells non-ASCII characters as literals.
    target_compile_options(vasdk_phonon_tts PRIVATE /utf-8 /fp:fast $<$<NOT:$<CONFIG:Debug>>:/O2>)
else()
    target_compile_options(vasdk_phonon_tts PRIVATE $<$<NOT:$<CONFIG:Debug>>:-O3>)
endif()

#  Tests
# Parity of the text normalizer with the reference (see tests/golden-gen/README.md).
if(VASDK_BUILD_TESTS)
    add_executable(phonon_normalize_test tests/normalize_test.cpp impl/normalize.cpp)
    target_include_directories(phonon_normalize_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/impl)
    target_link_libraries(phonon_normalize_test PRIVATE nlohmann_json::nlohmann_json)
    if(MSVC)
        target_compile_options(phonon_normalize_test PRIVATE /utf-8)
    endif()
    add_test(NAME phonon_normalize_parity
             COMMAND phonon_normalize_test ${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/normalize_golden.jsonl)
    vasdk_label_tests(unit phonon_normalize_parity)

    # Parity of the text planner (sentence grouping and cutting). The golden half needs the
    # checkpoint's tokenizer.model and reports "skipped" when it has not been downloaded.
    add_executable(phonon_chunk_test tests/chunk_test.cpp impl/chunk.cpp impl/normalize.cpp)
    target_include_directories(phonon_chunk_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/impl ${sentencepiece_SOURCE_DIR}/src)
    target_link_libraries(phonon_chunk_test PRIVATE nlohmann_json::nlohmann_json sentencepiece-static)
    if(MSVC)
        target_compile_options(phonon_chunk_test PRIVATE /utf-8)
    endif()
    add_test(NAME phonon_chunk_unit COMMAND phonon_chunk_test)
    vasdk_label_tests(unit phonon_chunk_unit)
    add_test(NAME phonon_chunk_parity
             COMMAND phonon_chunk_test ${PHONON_TTS_MODEL_DIR}/tokenizer.model
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/chunk_golden.jsonl)
    vasdk_label_tests(model phonon_chunk_parity)
    set_tests_properties(phonon_chunk_parity PROPERTIES SKIP_RETURN_CODE 77)
endif()

#  Install

install(TARGETS vasdk_phonon_tts COMPONENT vasdk_cpp_development EXCLUDE_FROM_ALL
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

install(FILES PhononVoiceSynthesisProvider.hpp
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/PhononTTS
    COMPONENT vasdk_cpp_development EXCLUDE_FROM_ALL
)

install(FILES ${CMAKE_CURRENT_BINARY_DIR}/vasdk_phonon_tts_export.h
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/PhononTTS
    COMPONENT vasdk_cpp_development EXCLUDE_FROM_ALL
)

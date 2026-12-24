# Patches libneutts's ICU build (runtime/cmake/icu/CMakeLists.txt) to take its data ready-made:
#   cmake -DSOURCE_DIR=<libneutts's source> -DICU_DATA=<icudt78l.dat> -P UseIcuData.cmake
# Upstream makes that file with ICU's icupkg, compiled for the target, which a cross-build (Android)
# can't run. The file is the same for every little-endian platform, so icudt78l.tar.xz here is the one
# a desktop build made; the vasdk_neutts_icu_data test compares the two.
set(_file ${SOURCE_DIR}/runtime/cmake/icu/CMakeLists.txt)
file(READ ${_file} _text)
if(_text MATCHES "vasdk: ready-made")   # the patch step may run again on the same source
    return()
endif()
string(REGEX REPLACE
    "    COMMAND neutts_icupkg -x [^\n]*\n    COMMAND neutts_icupkg -tl [^\n]*\n    DEPENDS neutts_icupkg data.lst VERBATIM"
    "    COMMAND \${CMAKE_COMMAND} -E copy \"${ICU_DATA}\" \${NEUTTS_ICU_DATA}   # vasdk: ready-made\n    DEPENDS \"${ICU_DATA}\" VERBATIM"
    _patched "${_text}")
if(_patched STREQUAL _text)
    message(FATAL_ERROR "NeuTTS: ${_file} no longer makes its data as UseIcuData.cmake expects: update it for this libneutts commit")
endif()
file(WRITE ${_file} "${_patched}")

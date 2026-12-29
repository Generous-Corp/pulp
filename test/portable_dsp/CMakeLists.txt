cmake_minimum_required(VERSION 3.24)

# Also buildable without the desktop test tree or its UI dependencies.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(PulpPortableDspCorpus LANGUAGES CXX)
    enable_testing()
    include("${CMAKE_CURRENT_LIST_DIR}/../../tools/cmake/PulpFloatingPointContraction.cmake")
    add_subdirectory("${CMAKE_CURRENT_LIST_DIR}/../../core/simd" simd)
endif()

get_filename_component(_corpus_root "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
add_executable(pulp-dsp-corpus corpus.cpp
    "${_corpus_root}/tools/audio/analysis/src/audio_signal_generators.cpp")
target_compile_features(pulp-dsp-corpus PRIVATE cxx_std_20)
target_include_directories(pulp-dsp-corpus PRIVATE
    "${_corpus_root}/core/signal/include"
    "${_corpus_root}/core/runtime/include"
    "${_corpus_root}/core/audio/include"
    "${_corpus_root}/tools/audio/analysis/include")
target_link_libraries(pulp-dsp-corpus PRIVATE pulp::simd)
target_compile_definitions(pulp-dsp-corpus PRIVATE
    PULP_CORPUS_SYSTEM="${CMAKE_SYSTEM_NAME}"
    PULP_CORPUS_ARCH="${CMAKE_SYSTEM_PROCESSOR}")

add_test(NAME pulp-dsp-corpus COMMAND pulp-dsp-corpus)
# Pass the emulator as a list for cross-compiled command-line runners.
add_test(NAME pulp-dsp-corpus-rejects-errors COMMAND "${CMAKE_COMMAND}"
    "-DRUNNER=$<TARGET_FILE:pulp-dsp-corpus>"
    "-DEMULATOR=${CMAKE_CROSSCOMPILING_EMULATOR}"
    -P "${CMAKE_CURRENT_LIST_DIR}/verify_failure.cmake")
set_tests_properties(pulp-dsp-corpus pulp-dsp-corpus-rejects-errors PROPERTIES
    LABELS "signal;portable-dsp" TIMEOUT 60)
unset(_corpus_root)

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
set(_corpus_arch "${CMAKE_SYSTEM_PROCESSOR}")
# Emscripten uses x86 as a CMake compatibility value, not the emitted architecture.
if(EMSCRIPTEN)
    math(EXPR _corpus_bits "${CMAKE_SIZEOF_VOID_P} * 8")
    set(_corpus_arch "wasm${_corpus_bits}")
endif()
target_compile_definitions(pulp-dsp-corpus PRIVATE
    PULP_CORPUS_SYSTEM="${CMAKE_SYSTEM_NAME}"
    PULP_CORPUS_ARCH="${_corpus_arch}"
    PULP_FFT_FORCE_PORTABLE=1 PULP_FFT_FORCE_BUILTIN=1)

if(EMSCRIPTEN)
    find_program(PULP_CORPUS_NODE NAMES node REQUIRED)
    set_target_properties(pulp-dsp-corpus PROPERTIES SUFFIX ".js"
        CROSSCOMPILING_EMULATOR "${PULP_CORPUS_NODE}")
    target_compile_options(pulp-dsp-corpus PRIVATE -fexceptions)
    target_link_options(pulp-dsp-corpus PRIVATE -fexceptions
        -sENVIRONMENT=node -sEXIT_RUNTIME=1 -sALLOW_MEMORY_GROWTH=1)
    set(PULP_CORPUS_NATIVE "" CACHE FILEPATH "Native scalar corpus for sample parity")
    if(PULP_CORPUS_NATIVE)
        add_test(NAME pulp-dsp-corpus-node-parity COMMAND "${PULP_CORPUS_NODE}"
            "${CMAKE_CURRENT_LIST_DIR}/compare_samples.mjs"
            "${PULP_CORPUS_NATIVE}" "$<TARGET_FILE:pulp-dsp-corpus>")
        set_tests_properties(pulp-dsp-corpus-node-parity PROPERTIES
            LABELS "signal;portable-dsp" TIMEOUT 60)
    else()
        message(STATUS "Native/Wasm sample parity not registered: set PULP_CORPUS_NATIVE")
    endif()
endif()

add_test(NAME pulp-dsp-corpus COMMAND pulp-dsp-corpus)
# Pass the emulator as a list for cross-compiled command-line runners.
add_test(NAME pulp-dsp-corpus-rejects-errors COMMAND "${CMAKE_COMMAND}"
    "-DRUNNER=$<TARGET_FILE:pulp-dsp-corpus>"
    "-DEMULATOR=$<TARGET_PROPERTY:pulp-dsp-corpus,CROSSCOMPILING_EMULATOR>"
    -P "${CMAKE_CURRENT_LIST_DIR}/verify_failure.cmake")
set_tests_properties(pulp-dsp-corpus pulp-dsp-corpus-rejects-errors PROPERTIES
    LABELS "signal;portable-dsp" TIMEOUT 60)
unset(_corpus_root)
unset(_corpus_arch)
unset(_corpus_bits)

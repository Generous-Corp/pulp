# Browser build of the SuperConvolver editor — Pulp's own View tree, painted by
# Skia Ganesh on WebGL2, in a canvas element.
#
# The module is DSP-FREE: it links no Processor, no core/audio, no core/format,
# no core/gpu_audio. It talks to whatever host mounted it over the web-player
# HostAdapter seam, so the SAME .wasm serves the WAM demo and the WebCLAP demo.
#
# It compiles the plugin's REAL editor (examples/super-convolver/
# super_convolver_ui.hpp) — hence that directory on the include path. What it must
# NEVER reach for there is super_convolver.hpp: that is the Processor, and it drags
# in the convolver, the FFT and the audio thread. The editor depends only on
# super_convolver_ui_host.hpp (parameter ids, spectrum bus, the four host calls),
# which is exactly why the split exists. If a build of this target ever needs
# super_convolver.hpp, the decoupling has regressed — fix that, don't add the include.
#
# Build:
#   source ~/emsdk/emsdk_env.sh
#   emcmake cmake -S examples/web-demos/super-convolver-ui -B build-webui \
#       -DCMAKE_BUILD_TYPE=Release \
#       -DSKIA_DIR=<wasm Skia slice root> \
#       -DPULP_WEBUI_CHOC_INCLUDE=<dir containing choc/>
#   cmake --build build-webui
#
# Output: build-webui/PulpSuperConvolverUi.{js,wasm,data}
#
# The source subset, link flags, and export table live in
# tools/cmake/PulpWebUi.cmake — this file only declares the target.

cmake_minimum_required(VERSION 3.20)
project(pulp-super-convolver-ui LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(PULP_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../..")
include(${PULP_ROOT}/tools/cmake/PulpWebUi.cmake)
if(NOT PULP_WEB_UI)
    return()
endif()

pulp_add_web_ui(PulpSuperConvolverUi
    ENTRY    ${CMAKE_CURRENT_SOURCE_DIR}/ui_entry.cpp
    INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}
             ${PULP_ROOT}/examples/super-convolver)

option(PULP_WEBUI_GANESH_TEST "Build the Ganesh recovery browser test" OFF)
if(PULP_WEBUI_GANESH_TEST AND PULP_WEB_UI_FROM_VELLUM)
    message(FATAL_ERROR "PULP_WEBUI_GANESH_TEST tests Pulp's own WebGL surface, which this build does not use.")
elseif(PULP_WEBUI_GANESH_TEST)
    target_compile_definitions(PulpSuperConvolverUi PRIVATE PULP_WEBUI_GANESH_TEST=1)
endif()

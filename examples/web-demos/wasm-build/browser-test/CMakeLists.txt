cmake_minimum_required(VERSION 3.20)
project(pulp-webui-raster-benchmark LANGUAGES CXX)

include(../../../../tools/cmake/PulpWebUi.cmake)
if(NOT PULP_WEB_UI)
    return()
endif()
set(_PULP_WEBUI_EXPORTED_FUNCTIONS "[]")
pulp_add_web_ui(PulpRasterBenchmark ENTRY raster_benchmark.cpp)

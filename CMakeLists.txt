cmake_minimum_required(VERSION 3.16.0)
# The native renderer (tesserae-native) is a component of its own, a submodule
# under external/. An env that builds the native UI passes -D TESSERAE_NATIVE=1
# (platformio.ini). To build against another checkout of the renderer, name it
# in the environment variable TESSERAE_NATIVE_DIR.
if(TESSERAE_NATIVE)
    if(DEFINED ENV{TESSERAE_NATIVE_DIR} AND NOT "$ENV{TESSERAE_NATIVE_DIR}" STREQUAL "")
        set(TESSERAE_NATIVE_ROOT "$ENV{TESSERAE_NATIVE_DIR}")
    else()
        set(TESSERAE_NATIVE_ROOT "${CMAKE_CURRENT_LIST_DIR}/external/tesserae-native")
    endif()
    if(NOT EXISTS "${TESSERAE_NATIVE_ROOT}/third_party/lvgl/lvgl.h")
        message(FATAL_ERROR "The native UI needs the renderer and its LVGL: run "
                            "`git submodule update --init --recursive external/tesserae-native` "
                            "(looked in ${TESSERAE_NATIVE_ROOT}).")
    endif()
    list(APPEND EXTRA_COMPONENT_DIRS "${TESSERAE_NATIVE_ROOT}/targets/esp")
endif()
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(tesserae-device-firmware)

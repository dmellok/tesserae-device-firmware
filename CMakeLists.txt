cmake_minimum_required(VERSION 3.16.0)
# The native renderer (tesserae-native) is a component outside this tree. An env
# that builds it passes -D TESSERAE_NATIVE_DIR=<checkout> (platformio.ini).
if(TESSERAE_NATIVE_DIR)
    list(APPEND EXTRA_COMPONENT_DIRS "${TESSERAE_NATIVE_DIR}/targets/esp")
endif()
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(tesserae-device-firmware)

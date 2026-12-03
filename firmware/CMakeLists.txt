# Liahona ball firmware (ESP32-P4, Waveshare ESP32-P4-WIFI6-Touch-LCD-4C or -3.4C)
#
# Version: edit version.txt (one line, e.g. 0.5.8). Raise it for every build you
# upload to the Manager: a ball only installs a version different from its own.
#
# Board: put a file board.txt next to this one containing 3.4C for the 160 mm
# ball (800x800 screen). No file, or 4C, builds for the 175 mm ball (720x720).
# Each board keeps its own settings file (sdkconfig / sdkconfig.3.4c) and its
# own .bin name (liahona_fw.bin / liahona_fw_34c.bin, which is how the Manager
# tells them apart). After switching board, run a full clean before building.
cmake_minimum_required(VERSION 3.16)

set(LIAHONA_BOARD "4C")
if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/board.txt")
    file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/board.txt" _board LIMIT_COUNT 1)
    string(STRIP "${_board}" _board)
    string(TOUPPER "${_board}" _board)
    if(_board STREQUAL "3.4C" OR _board STREQUAL "34C" OR _board STREQUAL "3.4")
        set(LIAHONA_BOARD "3.4C")
    endif()
endif()

if(LIAHONA_BOARD STREQUAL "3.4C")
    set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;sdkconfig.defaults.3.4c")
    set(SDKCONFIG "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.3.4c")
    set(_proj liahona_fw_34c)
else()
    set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;sdkconfig.defaults.4c")
    set(_proj liahona_fw)
endif()
message(STATUS "Liahona board: ${LIAHONA_BOARD} (${_proj})")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(${_proj})

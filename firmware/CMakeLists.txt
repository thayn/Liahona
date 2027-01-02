# Liahona ball firmware (ESP32-P4, Waveshare ESP32-P4-WIFI6-Touch-LCD-4C or -3.4C)
#
# Version: version.txt (one line, e.g. 0.5.8) is the repo's version. To number your own
# builds without touching it (and without it blocking a git pull), put your number in
# version.local.txt next to it: that file is not tracked by git and wins when present.
# Raise it for every build you upload to the Manager: a ball only installs a version
# different from its own.
#
# Board: put a file board.txt next to this one containing 3.4C for the 160 mm
# ball (800x800 screen). No file, or 4C, builds for the 175 mm ball (720x720).
# Each board keeps its own settings file (sdkconfig / sdkconfig.3.4c) and its
# own .bin name (liahona_fw.bin / liahona_fw_34c.bin, which is how the Manager
# tells them apart). After switching board, run a full clean before building.
cmake_minimum_required(VERSION 3.16)

set(LIAHONA_BOARD "4C")
set(_board_file "${CMAKE_CURRENT_LIST_DIR}/board.txt")
# re-run the configuration whenever board.txt is created or edited
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_board_file}")
if(EXISTS "${_board_file}")
    # read loosely: Notepad may add an invisible byte-order mark, spaces or a newline
    file(READ "${_board_file}" _board)
    if(_board MATCHES "3[.,]?4")
        set(LIAHONA_BOARD "3.4C")
    endif()
else()
    message(STATUS "No firmware/board.txt: building for the 4C (175 mm ball)")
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

set(_ver_local "${CMAKE_CURRENT_LIST_DIR}/version.local.txt")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_ver_local}")
if(EXISTS "${_ver_local}")
    file(STRINGS "${_ver_local}" _v LIMIT_COUNT 1)
    string(STRIP "${_v}" PROJECT_VER)
    message(STATUS "Version ${PROJECT_VER} (from version.local.txt)")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(${_proj})

cmake_minimum_required(VERSION 3.16)
# The app version (esp_app_desc_t.version, in the image header and the boot log): the commit hash
# (at least 10 characters) + "-dirty" with uncommitted changes, never a tag. Without this IDF uses
# git describe --tags, so any local tag (pushed or not) named the build. tools/build_version.py runs
# the same command to know when to reconfigure. The firmware characteristic (ble.c) shows it as "git:" + it and adds " elf:" + the
# start of the ELF hash, which only exists once the image is made.
execute_process(COMMAND git describe --always --dirty --abbrev=10 --exclude=*
                WORKING_DIRECTORY ${CMAKE_CURRENT_LIST_DIR}
                OUTPUT_VARIABLE GIT_VER OUTPUT_STRIP_TRAILING_WHITESPACE RESULT_VARIABLE GIT_RC)
if(GIT_RC EQUAL 0 AND GIT_VER)
    set(PROJECT_VER "${GIT_VER}")
else()
    set(PROJECT_VER "nogit")
endif()
# The board (src/board.h): -DBOARD=<name> picks boards/<name>.defaults, read after sdkconfig.defaults when an
# sdkconfig is first made (PlatformIO passes it per env in platformio.ini). Without it: b43.
if(NOT DEFINED BOARD)
    set(BOARD b43)
endif()
set(SDKCONFIG_DEFAULTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults;${CMAKE_CURRENT_LIST_DIR}/boards/${BOARD}.defaults")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(capture_button)

cmake_minimum_required(VERSION 3.16)
# The version: the last commit that touched the loader (or what it shares with the app), "-dirty" with changes since.
set(LOADER_FILES . ../src/board.h ../src/board.c ../src/sense.h ../src/sense.c ../src/display.h ../src/display.c ../src/update_desc.h ../src/Kconfig.projbuild)
execute_process(COMMAND git log -1 --format=%h --abbrev=10 -- ${LOADER_FILES}
                WORKING_DIRECTORY ${CMAKE_CURRENT_LIST_DIR}
                OUTPUT_VARIABLE GIT_VER OUTPUT_STRIP_TRAILING_WHITESPACE)
execute_process(COMMAND git status --porcelain -- ${LOADER_FILES}
                WORKING_DIRECTORY ${CMAKE_CURRENT_LIST_DIR}
                OUTPUT_VARIABLE GIT_CHANGED OUTPUT_STRIP_TRAILING_WHITESPACE)
if(NOT GIT_VER)
    set(GIT_VER "nogit")
endif()
if(GIT_CHANGED)
    set(GIT_VER "${GIT_VER}-dirty")
endif()
set(PROJECT_VER "${GIT_VER}")
if(NOT DEFINED BOARD)
    set(BOARD b43)
endif()
# The board and flash size as the app's, then the loader's own settings (last, so they win).
set(SDKCONFIG_DEFAULTS "${CMAKE_CURRENT_LIST_DIR}/../boards/${BOARD}.defaults;${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(button_loader)

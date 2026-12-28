# doa4 - ReXGlue Recompiled Project
#
# SDK boilerplate lives in generated/rexglue.cmake.

cmake_minimum_required(VERSION 3.25)
project(doa4 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(generated/rexglue.cmake)

# Sources
set(DOA4_SOURCES
    src/main.cpp
    src/cheats.cpp
    src/input_defaults.cpp
    src/crash_trace.cpp
    src/frame_capture.cpp
    src/game_fixes.cpp
    src/save_trace.cpp
    src/user_data.cpp
    src/renderer_select.cpp
    src/stage_message.cpp
    src/stage_message_texture.cpp
)

if(WIN32)
    add_executable(doa4 WIN32 ${DOA4_SOURCES})
else()
    add_executable(doa4 ${DOA4_SOURCES})
endif()

rexglue_setup_target(doa4)

# The font of the custom arena message, embedded as an array.
set(ROBOTO_FONT "${CMAKE_CURRENT_SOURCE_DIR}/assets/Roboto-Bold.ttf")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ROBOTO_FONT}")
file(READ "${ROBOTO_FONT}" ROBOTO_HEX HEX)
string(REGEX REPLACE "(................................)" "\\1\n" ROBOTO_HEX "${ROBOTO_HEX}")
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," ROBOTO_HEX "${ROBOTO_HEX}")
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/embedded/roboto_bold.h"
    CONTENT "static const unsigned char kRobotoBold[] = {\n@ROBOTO_HEX@};\n" @ONLY)
target_include_directories(doa4 PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/embedded")

# Experimental native renderer (Plume), selected with --renderer=plume.
option(HAJINMON_PLUME_RENDERER "Build the experimental native Plume renderer" ON)
if(HAJINMON_PLUME_RENDERER)
    add_subdirectory(../renderer renderer)
    target_link_libraries(doa4 PRIVATE hajinmon_plume)
    target_compile_definitions(doa4 PRIVATE HAJINMON_PLUME_RENDERER=1)
endif()

# "doa4" is the internal project name; players see the game as HajinmonGame.exe
# (started by the Hajinmon.exe launcher).
set_target_properties(doa4 PROPERTIES OUTPUT_NAME HajinmonGame)

if(WIN32)
    target_link_libraries(doa4 PRIVATE dbghelp)  # crash_trace.cpp
endif()

# The GPU plugin (Xenos emulation) is loaded at runtime with --gpu_plugin=xenos
# and is looked up next to the executable: rexglue_setup_target does not copy it.
add_custom_command(TARGET doa4 POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:rex::gpu-xenos> $<TARGET_FILE_DIR:doa4>
    COMMENT "Copying the Xenos GPU plugin next to HajinmonGame.exe")

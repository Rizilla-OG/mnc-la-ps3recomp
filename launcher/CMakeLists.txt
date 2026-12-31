# The launcher: a small window with the game's settings. install.sh builds it. It knows nothing of the game's code.
cmake_minimum_required(VERSION 3.20)
project(mnc_la_launcher LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
	set(CMAKE_BUILD_TYPE Release)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(SDL2 REQUIRED IMPORTED_TARGET sdl2)

set(IMGUI "${CMAKE_CURRENT_SOURCE_DIR}/third_party/imgui")
add_library(imgui STATIC ${IMGUI}/imgui.cpp ${IMGUI}/imgui_draw.cpp ${IMGUI}/imgui_tables.cpp ${IMGUI}/imgui_widgets.cpp
	${IMGUI}/backends/imgui_impl_sdl2.cpp ${IMGUI}/backends/imgui_impl_sdlrenderer2.cpp)
target_include_directories(imgui SYSTEM PUBLIC ${IMGUI} ${IMGUI}/backends)
target_link_libraries(imgui PUBLIC PkgConfig::SDL2)

# The font goes into the program, as an array of its bytes.
set(FONT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/karla/Karla-Regular.ttf")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${FONT}")
file(READ "${FONT}" FONT_BYTES HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," FONT_BYTES "${FONT_BYTES}")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/font.h" "inline constexpr unsigned char FontBytes[] = {${FONT_BYTES}};\n")

add_library(settings_files STATIC settings_files.cpp)
target_compile_options(settings_files PRIVATE -Wall -Wextra)

add_executable(mnc-la-ps3recomp-launcher launcher.cpp settings.cpp graphics_cards.cpp)
target_compile_options(mnc-la-ps3recomp-launcher PRIVATE -Wall -Wextra)
target_include_directories(mnc-la-ps3recomp-launcher PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(mnc-la-ps3recomp-launcher PRIVATE imgui settings_files ${CMAKE_DL_LIBS})

# ctest --test-dir <build folder>
enable_testing()
add_executable(test_settings_files EXCLUDE_FROM_ALL test_settings_files.cpp)
target_link_libraries(test_settings_files PRIVATE settings_files)
add_test(NAME settings_files COMMAND test_settings_files)

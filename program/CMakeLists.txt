# NAOMI recompilation base: the program (window, OpenGL / Vulkan, sound, controls, menus, save
# states, cheats, online play, updater) with the runtime and the game's profile linked in.
#
# From a game's repository (base/ is this folder):
#   cmake -S base/program -B build -DNAOMI_GAME_DIR=<game folder> -DCMAKE_BUILD_TYPE=Release
#   cmake --build build          -> <GAME_EXE> (.exe on Windows), named in the game's game.env
cmake_minimum_required(VERSION 3.16)
project(naomi_program CXX C)
set(CMAKE_CXX_STANDARD 17)
get_filename_component(ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)	# base/
include(${ROOT}/cmake/naomi_game.cmake)

option(VNBA_BUNDLED_SDL "Link the SDL2 bundled with the sources statically (portable binary)" ON)
if(VNBA_BUNDLED_SDL)
	set(SDL_SHARED OFF CACHE BOOL "" FORCE)
	set(SDL_STATIC ON CACHE BOOL "" FORCE)
	set(SDL_TEST OFF CACHE BOOL "" FORCE)
	add_subdirectory(${ROOT}/core/deps/SDL ${CMAKE_BINARY_DIR}/SDL EXCLUDE_FROM_ALL)
	set(SDL_LIBS SDL2::SDL2main SDL2::SDL2-static)
else()
	find_package(SDL2 REQUIRED)
	set(SDL_LIBS SDL2::SDL2)
endif()

set(PROGRAM naomi_program)
add_executable(${PROGRAM} WIN32 main.cpp vk_present.cpp d3d_present.cpp netplay.cpp updater.cpp ${ROOT}/core/ui/vnba/vnba_menu.cpp)
set_target_properties(${PROGRAM} PROPERTIES OUTPUT_NAME "${NAOMI_GAME_EXE}")

# the emulated NAOMI and the game's profile
add_subdirectory(${ROOT}/runtime ${CMAKE_BINARY_DIR}/runtime EXCLUDE_FROM_ALL)
target_link_libraries(${PROGRAM} PRIVATE vnba_runtime)
target_compile_definitions(${PROGRAM} PRIVATE VNBA_STATIC_RUNTIME VNBA_NETPLAY)
# online play compresses the starting state with the runtime's zlib
target_include_directories(${PROGRAM} PRIVATE ${ROOT}/core/deps/libchdr/deps/zlib-1.3.1 ${CMAKE_BINARY_DIR}/runtime/zlib)
if(WIN32)
	target_link_libraries(${PROGRAM} PRIVATE ws2_32 iphlpapi winhttp)
endif()
target_include_directories(${PROGRAM} PRIVATE ${ROOT}/core ${ROOT}/core/ui/vnba ${ROOT}/core/deps/libretro-common/include ${ROOT}/core/deps/Vulkan-Headers/include)
target_link_libraries(${PROGRAM} PRIVATE ${SDL_LIBS} ${CMAKE_DL_LIBS})
# the release this program belongs to (the GitHub tag, set by the release workflow); empty: a local build
set(VNBA_VERSION "$ENV{VNBA_VERSION}" CACHE STRING "Release tag")
target_compile_definitions(${PROGRAM} PRIVATE VNBA_RELEASE_TAG="${VNBA_VERSION}")
if(WIN32)
	if(EXISTS "${NAOMI_GAME_DIR}/res/game.rc")
		target_sources(${PROGRAM} PRIVATE "${NAOMI_GAME_DIR}/res/game.rc")
	endif()
	target_link_options(${PROGRAM} PRIVATE -static)
else()
	target_link_options(${PROGRAM} PRIVATE -static-libstdc++ -static-libgcc)
endif()
# a board with its own engine, in the game's repository (see core/vnba/game/vnba_machine.h)
if(EXISTS "${NAOMI_GAME_DIR}/game.cmake")
	set(NAOMI_PROGRAM ${PROGRAM})
	set(NAOMI_BASE ${ROOT})
	include("${NAOMI_GAME_DIR}/game.cmake")
endif()

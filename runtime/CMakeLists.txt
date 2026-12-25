# NAOMI recompilation base: the runtime (the emulated NAOMI) with the game's profile.
#
# Built as a static library for the program (base/program) and as a libretro core (vnba_core,
# for the test host base/tools/host/lr_headless.cpp). It lists exactly what it is made of: the
# project's own code (core/vnba, core/hw/sh4/aot) plus what is still Flycast's (its SH-4 opcode
# table and some headers).
#
#   cmake -S base/runtime -B build-runtime -DNAOMI_GAME_DIR=<game folder> -DCMAKE_BUILD_TYPE=Release
#   cmake --build build-runtime
cmake_minimum_required(VERSION 3.16)
project(vnba_runtime C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
get_filename_component(ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)	# base/
set(CORE "${ROOT}/core")
set(DEPS "${CORE}/deps")

# the sources once; vnba_core: shared library (libretro core, test host), vnba_runtime: static
# library linked into the program (base/program)
add_library(vnba_runtime_objs OBJECT)

# the game: its profile and patches (core/vnba/game/vnba_game.h), names from its game.env
include(${ROOT}/cmake/naomi_game.cmake)
target_sources(vnba_runtime_objs PRIVATE ${NAOMI_GAME_SOURCES})
set_source_files_properties(${NAOMI_GAME_SOURCES} PROPERTIES COMPILE_DEFINITIONS "${NAOMI_GAME_DEFINITIONS}")

target_sources(vnba_runtime_objs PRIVATE
	# ---- the project's own code ----
	${CORE}/vnba/front/vnba_libretro.cpp		# entry point, controls, sound, options, paths
	${CORE}/vnba/front/vnba_emulator.cpp		# lifecycle, save states
	${CORE}/vnba/front/vnba_loader.cpp			# ROM sets, BIOS, EEPROM defaults
	${CORE}/vnba/front/vnba_options.cpp			# settings
	${CORE}/vnba/front/vnba_util.cpp			# events, memory regions, clock
	${CORE}/vnba/platform/vnba_platform.cpp	# page protection, fault handler, threads
	${CORE}/vnba/gen/vnba_gen.cpp				# builder: the game module's sources
	${CORE}/vnba/game/vnba_game.cpp			# the game's option values
	${CORE}/vnba/cpu/vnba_sh4_isa.cpp			# SH-4
	${CORE}/vnba/cpu/vnba_sh4_cpu.cpp
	${CORE}/vnba/cpu/vnba_sh4_mmr.cpp
	${CORE}/vnba/cpu/vnba_sh4_sched.cpp
	${CORE}/vnba/cpu/vnba_mem.cpp
	${CORE}/vnba/cpu/vnba_mmu.cpp
	${CORE}/vnba/cpu/vnba_sh4_rom.cpp
	${CORE}/vnba/cpu/vnba_block.cpp
	${CORE}/vnba/board/vnba_bus.cpp				# NAOMI board
	${CORE}/vnba/board/vnba_dmac.cpp
	${CORE}/vnba/board/vnba_holly.cpp
	${CORE}/vnba/board/vnba_intc.cpp
	${CORE}/vnba/board/vnba_nvmem.cpp
	${CORE}/vnba/board/vnba_tmu.cpp
	${CORE}/vnba/naomi/vnba_naomi.cpp
	${CORE}/vnba/naomi/vnba_5881.cpp
	${CORE}/vnba/naomi/vnba_atomiswave.cpp
	${CORE}/vnba/naomi/vnba_maple.cpp
	${CORE}/vnba/dc/vnba_dc.cpp				# Dreamcast: BIOS calls, disc drive, controller
	${CORE}/vnba/dc/vnba_dc_maple.cpp
	${CORE}/vnba/dc/vnba_disc.cpp
	${CORE}/vnba/sound/vnba_aica.cpp			# sound
	${CORE}/vnba/sound/vnba_aica_channels.cpp
	${CORE}/vnba/sound/vnba_aica_dsp.cpp
	${CORE}/vnba/sound/vnba_aica_if.cpp
	${CORE}/vnba/sound/vnba_aica_survey.cpp
	${CORE}/vnba/sound/vnba_arm7.cpp
	${CORE}/vnba/render/vnba_pvr.cpp			# video
	${CORE}/vnba/render/vnba_pvr_mem.cpp
	${CORE}/vnba/render/vnba_spg.cpp
	${CORE}/vnba/render/vnba_ta_fifo.cpp
	${CORE}/vnba/render/vnba_renderer_if.cpp
	${CORE}/vnba/render/vnba_gl.cpp
	${CORE}/vnba/render/vnba_vk.cpp
	${CORE}/vnba/render/vnba_d3d11.cpp
	${CORE}/vnba/render/vnba_ta.cpp
	${CORE}/vnba/render/vnba_tex.cpp
	${CORE}/vnba/render/vnba_view.cpp
	${CORE}/vnba/render/vnba_pvr_survey.cpp
	${CORE}/hw/sh4/aot/aot_boot.cpp				# recompiled game module: loading, running
	${CORE}/hw/sh4/aot/aot_executor.cpp
	${CORE}/hw/sh4/aot/aot_module.cpp
	${CORE}/hw/sh4/aot/aot_table_stub.cpp

	# ---- Flycast, until the step that replaces it ----
	# SH-4 opcode table (decode information for the interpreter and the block analysis): the
	# own block generator (last step) replaces it
	${CORE}/hw/sh4/sh4_opcode_list.cpp
	# libretro's OpenGL loader
	${DEPS}/libretro-common/glsm/glsm.c
	${DEPS}/libretro-common/glsym/glsym_gl.c
	${DEPS}/libretro-common/glsym/rglgen.c
	${DEPS}/libretro-common/compat/compat_strl.c
	${DEPS}/xxHash/xxhash.c
)

target_include_directories(vnba_runtime_objs BEFORE PRIVATE ${DEPS}/libchdr/include)	# (before libretro-common, which has older copies)
target_include_directories(vnba_runtime_objs PRIVATE
	${CORE} ${DEPS} ${ROOT}/shell/libretro
	${DEPS}/libretro-common/include
	${DEPS}/xxHash
	${DEPS}/nowide/include
	${DEPS}/xbyak
	${DEPS}/glm
	${DEPS}/stb
	${DEPS}/Vulkan-Headers/include)
target_compile_definitions(vnba_runtime_objs PRIVATE
	LIBRETRO HAVE_OPENGL HAVE_OIT USE_OPENGL NDEBUG
	VNBA_OWN_BOARD VNBA_OWN_MAPLE VNBA_OWN_NAOMI VNBA_OWN_RENDERER VNBA_OWN_FRONT
	TARGET_NO_REC	# no JIT: the game runs from its recompiled module, the rest is interpreted
	XXH_INLINE_ALL)
if(MSVC)
	target_compile_options(vnba_runtime_objs PRIVATE /O2)
else()
	target_compile_options(vnba_runtime_objs PRIVATE -fno-strict-aliasing $<$<CONFIG:Release>:-O3>)
endif()

# zlib (zip archives) and nowide (UTF-8 file names on Windows)
set(ZLIB_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
add_subdirectory(${DEPS}/libchdr/deps/zlib-1.3.1 zlib EXCLUDE_FROM_ALL)
set_target_properties(zlibstatic PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(vnba_runtime_objs PRIVATE ${DEPS}/libchdr/deps/zlib-1.3.1 ${CMAKE_CURRENT_BINARY_DIR}/zlib)
add_subdirectory(${DEPS}/nowide nowide EXCLUDE_FROM_ALL)
target_link_libraries(vnba_runtime_objs PRIVATE zlibstatic nowide::nowide)	# their headers and definitions

# libchdr (CHD disc images) with its LZMA and the decoder part of Zstandard
set(CHDR ${DEPS}/libchdr)
file(GLOB ZSTD_DEC ${CHDR}/deps/zstd-1.5.6/lib/common/*.c ${CHDR}/deps/zstd-1.5.6/lib/decompress/*.c)
add_library(vnba_chdr STATIC EXCLUDE_FROM_ALL
	${CHDR}/src/libchdr_bitstream.c ${CHDR}/src/libchdr_cdrom.c ${CHDR}/src/libchdr_chd.c ${CHDR}/src/libchdr_flac.c ${CHDR}/src/libchdr_huffman.c
	${CHDR}/deps/lzma-24.05/src/LzmaDec.c ${CHDR}/deps/lzma-24.05/src/LzmaEnc.c ${CHDR}/deps/lzma-24.05/src/LzFind.c
	${CHDR}/deps/lzma-24.05/src/Alloc.c ${CHDR}/deps/lzma-24.05/src/CpuArch.c
	${ZSTD_DEC})
target_compile_definitions(vnba_chdr PRIVATE Z7_ST ZSTD_DISABLE_ASM ZSTD_LEGACY_SUPPORT=0)
target_include_directories(vnba_chdr PUBLIC ${CHDR}/include PRIVATE ${CHDR}/deps/lzma-24.05/include ${CHDR}/deps/zstd-1.5.6/lib)
target_link_libraries(vnba_chdr PRIVATE zlibstatic)
set_target_properties(vnba_chdr PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(vnba_runtime_objs PRIVATE vnba_chdr)

add_library(vnba_core SHARED $<TARGET_OBJECTS:vnba_runtime_objs>)
set_target_properties(vnba_core PROPERTIES PREFIX "" OUTPUT_NAME "vnba_core")
add_library(vnba_runtime STATIC $<TARGET_OBJECTS:vnba_runtime_objs>)
target_link_libraries(vnba_core PRIVATE vnba_chdr zlibstatic nowide::nowide)
target_link_libraries(vnba_runtime PUBLIC vnba_chdr zlibstatic nowide::nowide)

if(WIN32)
	target_link_options(vnba_core PRIVATE -static)
else()
	find_package(Threads REQUIRED)
	target_link_libraries(vnba_core PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
	target_link_libraries(vnba_runtime PUBLIC Threads::Threads ${CMAKE_DL_LIBS})
	if(NOT APPLE)
		target_link_options(vnba_core PRIVATE -Wl,--no-undefined
			"-Wl,--version-script,${ROOT}/shell/libretro/link.T")
	endif()
endif()

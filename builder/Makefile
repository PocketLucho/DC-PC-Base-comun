# Builds @GAME_ID@_game.dll (the recompiled game code) from the sources generated from YOUR ROM.
# Used by build_game.ps1; needs llvm-mingw (downloaded automatically by the script).
CXX = x86_64-w64-mingw32-clang++
ID = @GAME_ID@
# a board with its own engine has its headers and its part of the module in sdk_<id>
ifneq ($(wildcard sdk_$(ID)),)
INCLUDES = -Isdk_$(ID)
SHIM = $(wildcard sdk_$(ID)/*.cpp)
else
INCLUDES = -Isdk/core -Isdk/core/deps -Isdk/core/deps/nowide/include
SHIM = sdk/core/hw/sh4/aot/aot_dll_shim.cpp
endif
CXXFLAGS = -std=c++17 -O2 -fno-strict-aliasing -ffp-contract=off -w -DNDEBUG $(INCLUDES)
SRCS = $(sort $(wildcard gen/aot_gen_*.cpp)) $(SHIM)
OBJS = $(addprefix obj/,$(notdir $(SRCS:.cpp=.o)))
OUT = ../$(ID)_game.dll

vpath %.cpp gen $(sort $(dir $(SHIM)))

all: $(OUT)

obj/%.o: %.cpp
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OUT): $(OBJS)
	$(CXX) -shared -static -o $@ $(OBJS) -Wl,--exclude-all-symbols -s

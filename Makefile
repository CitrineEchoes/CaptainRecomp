# CaptainRecomp build
# Windows: MSYS2 UCRT64 (see docs/BUILD-windows.md), clang + Vulkan renderer: `make gen`, then `make -j16`.
# Linux: clang + Vulkan renderer; macOS: Homebrew clang/SDL3/FFmpeg, Metal renderer (both untested with Captain Toad).
UNAME := $(shell uname -s)
comma := ,
ifneq ($(filter MINGW% MSYS% CYGWIN% Windows_NT,$(UNAME) $(OS)),)
PLATFORM := windows
else ifeq ($(UNAME),Linux)
PLATFORM := linux
else
PLATFORM := macos
endif

# Linux: ARCH (x86_64 / aarch64, default this machine's) picks the target, separately from PLATFORM. The generated code
# differs per arch (AArch64 hosts run the guest's FP/SIMD as inline asm, others use the portable C of simd.h), so a
# cross build has its own generated-<arch>/ and build/<arch>/; SYSROOT is the target's root filesystem (headers, libs).
GEN      ?= generated
ifeq ($(PLATFORM),linux)
HOSTARCH := $(patsubst arm64,aarch64,$(shell uname -m))
ARCH     ?= $(HOSTARCH)
ifneq ($(ARCH),$(HOSTARCH))
CROSS    := --target=$(ARCH)-linux-gnu $(if $(SYSROOT),--sysroot=$(SYSROOT))
GEN      := generated-$(ARCH)
B        ?= build/$(ARCH)
endif
GENSIMD  := --simd $(if $(filter aarch64,$(ARCH)),asm,c)
endif

# B: build dir. MACOS_MIN: oldest macOS to run on (default: this one). DEPS: prefix with SDL3 / FFmpeg instead of the
# system's.
B         ?= build
MACOS_MIN ?=
DEPS      ?=
MINFLAG  := $(if $(MACOS_MIN),-mmacosx-version-min=$(MACOS_MIN))
# Windows (MSYS2 UCRT64): clang.exe, clang++.exe, clang-cl.exe and clang-cpp.exe in /ucrt64/bin are one hard-linked file,
# and on Windows the name clang comes up as can be another link's: the driver takes its mode from that name (clang++'s
# C++), and a C build then stops at "error: invalid argument '-std=c11' not allowed with 'C++'" (CI run 46704930641). Say
# the mode instead; an explicit --driver-mode wins over the program name (clang's Driver::ParseDriverMode). Linux, macOS
# and the Linux -> Windows cross build pass no flag: their command lines are the same as before.
CLANG    := clang$(if $(filter windows,$(PLATFORM)), --driver-mode=gcc)
CLANGXX  := clang++$(if $(filter windows,$(PLATFORM)), --driver-mode=g++)
CC       := $(CLANG) $(MINFLAG) $(CROSS)
CXX      := $(CLANGXX) $(MINFLAG) $(CROSS)
IMGUI    := third_party/imgui
GENFLAGS := -O1 -fno-strict-aliasing -Wno-return-type -Wno-unused-label -fvisibility=hidden -Iruntime

# The game code (made by `make gen` from your own game files) is its own library next to the app (runtime/gamelib.h);
# the app itself holds none of it
GEN_SRC  := $(wildcard $(GEN)/main/*.c) $(wildcard $(GEN)/subsdk0/*.c) $(wildcard $(GEN)/sdk/*.c)
GEN_OBJ  := $(patsubst %.c,$(B)/obj/%.o,$(patsubst $(GEN)/%,%,$(GEN_SRC))) $(B)/obj/tools/gamelib_entry.o
# the modules made by `make gen`, in load order: their tables go into the library (tools/gamelib_entry.c)
GEN_MODS := $(foreach m,main subsdk0 sdk,$(if $(wildcard $(GEN)/$(m)/*.c),$(m)))

RT_SRC   := $(wildcard runtime/*.c) $(wildcard runtime/hle/*.c) $(wildcard runtime/services/*.c) \
            $(wildcard runtime/nvn/*.c) $(wildcard runtime/nvn/maxwell/*.c) runtime/platform/$(PLATFORM).c \
            $(if $(filter windows,$(PLATFORM)),runtime/platform/windows_mem.c)
RT_HDRS  := $(wildcard runtime/*.h) $(wildcard runtime/hle/*.h) $(wildcard runtime/platform/*.h) $(wildcard runtime/nvn/*.h) \
            $(wildcard runtime/nvn/maxwell/*.h) $(wildcard runtime/nvn/vulkan/*.h) $(wildcard runtime/ui/*.h)
UI_SRC   := $(wildcard runtime/ui/*.mm)
UI_OBJ   := $(patsubst runtime/%.mm,$(B)/rt/%.o,$(UI_SRC))
IMGUI_OBJ := $(B)/imgui/imgui.o $(B)/imgui/imgui_draw.o $(B)/imgui/imgui_tables.o $(B)/imgui/imgui_widgets.o \
             $(B)/imgui/imgui_impl_sdl3.o

ifeq ($(PLATFORM),macos)
SDL      := $(or $(DEPS),/opt/homebrew/opt/sdl3)
FFMPEG   := $(or $(DEPS),/opt/homebrew/opt/ffmpeg)
EXE      := $(B)/CaptainToadRecomp
DEPINC   := -I$(SDL)/include -I$(FFMPEG)/include
LDFLAGS  := -L$(SDL)/lib -lSDL3 -Wl,-rpath,$(SDL)/lib -L$(FFMPEG)/lib -lavformat -lavcodec -lavutil -lswscale -Wl,-rpath,$(FFMPEG)/lib \
            -framework CoreFoundation -framework Foundation -framework Metal -framework MetalFX -framework QuartzCore -framework AppKit -framework ImageIO -framework CoreGraphics -framework UniformTypeIdentifiers
BACKEND_SRC := $(wildcard runtime/nvn/*.m)
BACKEND_OBJ := $(patsubst runtime/%.m,$(B)/rt/%.o,$(BACKEND_SRC))
IMGUI_OBJ += $(B)/imgui/imgui_impl_metal.o
UIFLAGS  := -fobjc-arc
GAMELIB  := $(B)/ctoad_game.dylib
GAMELIB_LDFLAGS := -dynamiclib -undefined dynamic_lookup  # (the runtime functions it calls: the app's own)
GAMELIB_SHARED := -shared -Wl,-undefined,dynamic_lookup  # (the same, for the setup page's build: runtime/gamebuild.c)
else ifeq ($(PLATFORM),linux)
EXE      := $(B)/CaptainToadRecomp
DEPINC   := $(if $(DEPS),-I$(DEPS)/include)
ifeq ($(ARCH),x86_64)
GENARCH  ?= -march=x86-64-v3  # as on Windows: AVX2 + FMA for the lifted FP/SIMD code (checked at startup)
endif
GENFLAGS += $(GENARCH) -fPIC
OSFLAGS  := -Wno-format  # (%llx for uint64_t, which is unsigned long here: the same size)
SHADERC  ?= -lshaderc  # (Debian / Ubuntu's libshaderc.so; a shaderc built from source: -lshaderc_shared)
# -rdynamic: crash backtraces name host functions (runtime/platform/linux.c)
LDFLAGS  := -fuse-ld=lld -rdynamic $(if $(DEPS),-L$(DEPS)/lib) -lSDL3 -lavformat -lavcodec -lavutil -lswscale \
            -lvulkan $(SHADERC) -l:libzstd.a -lpthread -ldl -lm  # (zstd: the shader cache pack, nvn/vulkan/shaders.c)
BACKEND_SRC := $(wildcard runtime/nvn/vulkan/*.c) $(wildcard runtime/nvn/vulkan/*.cpp)
BACKEND_OBJ := $(patsubst runtime/%.cpp,$(B)/rt/%.o,$(patsubst runtime/%.c,$(B)/rt/%.o,$(BACKEND_SRC)))
IMGUI_OBJ += $(B)/imgui/imgui_impl_vulkan.o
UIFLAGS  := -x c++  # the .mm UI sources are plain C++ apart from __APPLE__ blocks
GAMELIB  := $(B)/ctoad_game.so
GAMELIB_LDFLAGS := -shared -fuse-ld=lld  # (the runtime functions it calls: the app's own, -rdynamic)
GAMELIB_SHARED := -shared -fuse-ld=lld
else
EXE      := $(B)/CaptainToadRecomp.exe
DEPINC   := $(if $(DEPS),-I$(DEPS)/include)
OSFLAGS  := -D_FILE_OFFSET_BITS=64 -D_POSIX_THREAD_SAFE_FUNCTIONS -D_CRT_RAND_S -DWIN32_LEAN_AND_MEAN -DNOMINMAX
GENARCH  ?= -march=x86-64-v3  # AVX2 + FMA for the lifted FP/SIMD code (simd.h); override for older CPUs
GENFLAGS += -D_FILE_OFFSET_BITS=64 $(GENARCH)
LDFLAGS  := -fuse-ld=lld -Wl,--stack,16777216 $(if $(DEPS),-L$(DEPS)/lib) -lSDL3 -lavformat -lavcodec -lavutil -lswscale \
            -lvulkan-1 -lwinmm -lole32 -lruntimeobject -lshell32 -lcomdlg32 -luuid -lshaderc_shared -l:libzstd.a -lpdh -lbcrypt -lwinhttp -lwintrust -lcrypt32 -lws2_32 \
            $(if $(CONSOLE),,-Wl$(comma)--subsystem$(comma)windows)  # no console window (log -> CaptainToadRecomp.log); CONSOLE=1: one
BACKEND_SRC := $(wildcard runtime/nvn/vulkan/*.c) $(wildcard runtime/nvn/vulkan/*.cpp)
BACKEND_OBJ := $(patsubst runtime/%.cpp,$(B)/rt/%.o,$(patsubst runtime/%.c,$(B)/rt/%.o,$(BACKEND_SRC)))
BACKEND_OBJ += $(B)/rt/platform/windows_rc.o  # the .exe's icon (Explorer, taskbar)
WINDRES  ?= windres
IMGUI_OBJ += $(B)/imgui/imgui_impl_vulkan.o
UIFLAGS  := -x c++ $(OSFLAGS)  # the .mm UI sources are plain C++ apart from __APPLE__ blocks
GAMELIB  := $(B)/ctoad_game.dll
# the runtime functions it calls: exported by the .exe, linked through its import library
LDFLAGS  += -Wl,--export-all-symbols -Wl,--out-implib,$(B)/CaptainToadRecomp.dll.a
GAMELIB_LDFLAGS := -shared -fuse-ld=lld $(B)/CaptainToadRecomp.dll.a
GAMELIB_SHARED := -shared -fuse-ld=lld  # (+ the import library: runtime/gamebuild.c)
endif

# GAMELIB_ID: what the game code library is built from (the generator, the headers it is compiled against, the
# flags, and on Windows releases the compiler runtime it is linked with: tools/zig_slim.sh). A library with another id
# is never loaded (`make gen`, then `make` again; players' setup builds it again).
GAMELIB_SRCS := tools/gen.py tools/lifter.py tools/analyze.py tools/nso.py tools/passes.py \
                tools/simd_c.py tools/gamelib_entry.c runtime/hle/hle_symbols.txt runtime/hle/hot_functions.txt \
                runtime/cpu.h runtime/simd.h runtime/simd_fp.h runtime/gamelib.h
# (the compiler runtime's script only where it is used: its change for #87 made every Linux player's
# game code rebuild too - about 25 minutes on a handheld - for a library that was the same. runtime/gamelib.c same_as
# keeps the Linux libraries built before this.)
ifeq ($(PLATFORM),windows)
GAMELIB_SRCS += tools/zig_slim.sh
endif
# (line endings don't count: a Windows checkout with CRLF and GitHub's LF one make the same library)
GAMELIB_ID := $(shell (cat $(GAMELIB_SRCS); echo '$(GENFLAGS)') | tr -d '\015' | (shasum -a 256 2>/dev/null || sha256sum) | cut -c1-16)

RT_OBJ   := $(patsubst runtime/%.c,$(B)/rt/%.o,$(RT_SRC))
# (Windows: library headers' own paths, e.g. an assert's __FILE__ in vk_mem_alloc.h, name MSYS2's folder - which can be
# in the builder's user folder: written as /msys64 instead; tools/dist_check_paths.sh checks the release)
PREFIX_MAP := $(if $(filter windows,$(PLATFORM)),-ffile-prefix-map=$(shell cygpath -m / 2>/dev/null)=/msys64)
RTFLAGS  := -O2 -g -fno-strict-aliasing -Wall -Wno-unused-function -Iruntime -Iruntime/nvn $(DEPINC) $(OSFLAGS) $(PREFIX_MAP)
CXXFLAGS := -O2 -g -std=c++17 -I$(IMGUI) -I$(IMGUI)/backends -Iruntime -Iruntime/nvn $(DEPINC) $(PREFIX_MAP)

all: $(EXE) $(if $(strip $(GEN_SRC)),$(GAMELIB))  # (strip: with no game code yet GEN_SRC is " ", which $(if) counts as set)

# The C compiler's command line as the build runs it (the CI's guard: a Windows host's clang must come up in C mode -
# see CLANG above; .github/workflows/build.yml compiles a C file with exactly this, before anything else is built)
print-cc:
	@echo $(CC)
# (tools/wincross/build.sh: the game code's flags, for tools/zig_slim.sh)
print-genflags:
	@echo $(strip $(filter-out -Iruntime,$(GENFLAGS)))

$(B)/obj/%.o: $(GEN)/%.c runtime/cpu.h
	@mkdir -p $(dir $@)
	@$(CC) $(GENFLAGS) -c $< -o $@

$(B)/obj/tools/gamelib_entry.o: tools/gamelib_entry.c $(GAMELIB_SRCS) $(wildcard $(GEN)/*/*_table.c)
	@mkdir -p $(dir $@)
	$(CC) $(GENFLAGS) -DGAMELIB_ID='"$(GAMELIB_ID)"' -DGAMELIB_MODULES='$(foreach m,$(GEN_MODS),X($(m)))' -c $< -o $@
$(B)/rt/gamelib.o: $(GAMELIB_SRCS) Makefile  # (GAMELIB_ID is computed there)
# PREP_ID: what a prepared shader cache is made by - the shader translator, the SPIR-V compile and its pack
# (runtime/nvn/vulkan/device.c prep_identity, with its own PREP_REV): the preparation is due again only when one of
# them changes, not after every update.
PREP_SRCS := runtime/nvn/maxwell/translate.c runtime/nvn/maxwell/shader.h runtime/nvn/vulkan/shaders.c
PREP_ID := $(shell cat $(PREP_SRCS) | tr -d '\015' | (shasum -a 256 2>/dev/null || sha256sum) | cut -c1-12)
$(B)/rt/nvn/vulkan/device.o: $(PREP_SRCS)
$(B)/rt/nvn/vulkan/device.o: RTFLAGS += -DPREP_ID='"$(PREP_ID)"'
# (the same hash labels the game's saved translations - maxwell_translator_stamp: a build's own date and time made every
# release's players translate thousands of shaders again in their first kingdom, setup not being due)
$(B)/rt/nvn/maxwell/translate.o: $(PREP_SRCS)
$(B)/rt/nvn/maxwell/translate.o: RTFLAGS += -DTRANSLATOR_ID='"$(PREP_ID)"'
$(B)/rt/gamelib.o: RTFLAGS += -DGAMELIB_ID='"$(GAMELIB_ID)"'
# the setup page's build of it on the player's machine (runtime/gamebuild.c) uses the same flags
$(B)/rt/gamebuild.o: $(GAMELIB_SRCS) Makefile
$(B)/rt/gamebuild.o: RTFLAGS += -DGAMELIB_ID='"$(GAMELIB_ID)"' -DGAMELIB_CFLAGS='"$(strip $(filter-out -Iruntime,$(GENFLAGS)))"' \
                                -DGAMELIB_SHARED='"$(GAMELIB_SHARED)"'
$(B)/rt/%.o: runtime/%.c $(RT_HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(RTFLAGS) -c $< -o $@

# SMAA (third_party/smaa, MIT): the reference shader as a C string for runtime/nvn/smaa_data.c (both backends build
# their passes from it); the non-ASCII bytes in its comments become '?', and its CRLF line ends plain LF (a CR left in
# the string literals ends them early on macOS clang)
$(B)/inc/smaa_hlsl.inc: third_party/smaa/SMAA.hlsl
	@mkdir -p $(dir $@)
	LC_ALL=C tr -d '\r' < $< | LC_ALL=C tr '\200-\377' '?' | sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/^/"/' -e 's/$$/\\n"/' > $@
$(B)/rt/nvn/smaa_data.o: $(B)/inc/smaa_hlsl.inc
$(B)/rt/nvn/smaa_data.o: RTFLAGS += -I$(B)/inc -Ithird_party/smaa/Textures
$(B)/rt/nvn/vulkan/fsr3_sdk.o: $(wildcard third_party/fsr3_sdk/api/include/*.h) \
    $(wildcard third_party/fsr3_sdk/api/include/vk/*.h) $(wildcard third_party/fsr3_sdk/upscalers/include/*.h)
$(B)/rt/nvn/vulkan/xess_sdk.o: $(wildcard third_party/xess/include/*.h)

$(B)/rt/%.o: runtime/%.cpp $(RT_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(OSFLAGS) -c $< -o $@

$(B)/rt/%.o: runtime/%.m $(RT_HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(RTFLAGS) -fobjc-arc -c $< -o $@

# linked to a temp file, then renamed over: a copy of the game still running keeps its (old) file - relinking in
# place gets running copies killed by macOS (code signature of the changed pages). The temp file keeps the real name
# (in a folder of its own): on Windows the import library records the name the game code library loads it by.
$(EXE): $(RT_OBJ) $(BACKEND_OBJ) $(UI_OBJ) $(IMGUI_OBJ)
	@mkdir -p $(dir $@)link
	$(CXX) -o $(dir $@)link/$(notdir $@) $^ $(LDFLAGS)
	mv -f $(dir $@)link/$(notdir $@) $@

# its id file (<library>.id) says what it was built from without loading it (runtime/gamelib.c)
$(GAMELIB): $(GEN_OBJ) | $(EXE)
	$(CC) $(GAMELIB_LDFLAGS) -o $@.tmp $^
	mv -f $@.tmp $@
	echo $(GAMELIB_ID) > $@.id

$(B)/rt/ui/%.o: runtime/ui/%.mm $(RT_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(UIFLAGS) -c $< -o $@

$(B)/imgui/%.o: $(IMGUI)/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/imgui/imgui_impl_%.o: $(IMGUI)/backends/imgui_impl_%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/imgui/imgui_impl_metal.o: $(IMGUI)/backends/imgui_impl_metal.mm
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -fobjc-arc -c $< -o $@

# Python: tools/venv (macOS, Linux: bin/python, Windows: Scripts/python.exe)
PY := $(firstword $(wildcard tools/venv/bin/python) $(wildcard tools/venv/Scripts/python.exe))

gen:
	cd tools && ../$(PY) gen.py sdk ../extracted/exefs/sdk 0x7004000000 ../$(GEN)/sdk --hle ../runtime/hle/hle_symbols.txt $(GENSIMD)
	cd tools && ../$(PY) gen.py main ../extracted/exefs/main 0x7000000000 ../$(GEN)/main --hle ../runtime/hle/hle_symbols.txt $(GENSIMD)
	$(if $(wildcard extracted/exefs/subsdk0),cd tools && ../$(PY) gen.py subsdk0 ../extracted/exefs/subsdk0 0x7003000000 ../$(GEN)/subsdk0 $(GENSIMD))  # (a game's multimedia library, if it has one)

gen-objs: $(GEN_OBJ)

# Runtime objects only (no generated code, no link): quick compile check
runtime-objs: $(RT_OBJ) $(BACKEND_OBJ) $(UI_OBJ)

# The BSD (bsd:u / bsd:s) and sfdnsres services on host sockets: tests/bsd_test.c drives the handlers directly against
# an in-process TCP and UDP echo server (the kernel is linked for g_rt_unwind, no guest threads). No game files needed.
BSD_TEST_SRC := tests/bsd_test.c tests/bsd_test_stubs.c runtime/services/bsd.c runtime/services/sfdnsres.c runtime/kernel.c
BSD_TEST := $(B)/test_bsd$(if $(filter windows,$(PLATFORM)),.exe)
$(BSD_TEST): $(BSD_TEST_SRC) runtime/hle.h runtime/ipc.h runtime/kernel.h runtime/cpu.h runtime/rt.h runtime/platform.h \
		runtime/settings.h runtime/services/sfdnsres.h tests/host_netdb.h
	@mkdir -p $(dir $@)
	$(CC) -O2 -g -fno-strict-aliasing -Wall -Wno-unused-function -Wno-format -DBSD_TEST_NO_HOST_NETDB -Itests -Iruntime -Iruntime/nvn $(OSFLAGS) \
		-o $@ $(BSD_TEST_SRC) $(if $(filter windows,$(PLATFORM)),-lws2_32,) -lpthread

.PHONY: test-bsd
test-bsd: $(BSD_TEST)
	$(BSD_TEST)
# ssl's IPC trace (runtime/services/ssl.c, CTOAD_SSL_TRACE): tests/ssl_trace_test.c drives ISslService, ISslContext
# and ISslConnection directly - the objects, what the commands set, the trace stub's handshake error, and (in a forked
# child, because the switch is read once) the generic stub's answer with the trace off. No game files, no network.
SSL_TRACE_TEST := $(B)/test_ssl_trace$(if $(filter windows,$(PLATFORM)),.exe)
$(SSL_TRACE_TEST): tests/ssl_trace_test.c runtime/services/ssl.c runtime/ipc.c runtime/nxcrypto.c runtime/ipc.h \
		runtime/kernel.h runtime/hle.h runtime/rt.h runtime/cpu.h runtime/platform.h runtime/nxcrypto.h
	@mkdir -p $(dir $@)
	$(CC) -O2 -g -fno-strict-aliasing -Wall -Wno-unused-function -Wno-format -Iruntime -Iruntime/nvn $(OSFLAGS) \
		-o $@ tests/ssl_trace_test.c runtime/services/ssl.c runtime/ipc.c runtime/nxcrypto.c -lpthread

.PHONY: test-ssl-trace
test-ssl-trace: $(SSL_TRACE_TEST)
	$(SSL_TRACE_TEST)

# The host-folder filesystem (runtime/services/fs.c: fsp-srv's IFile / IDirectory on the SD card and save data):
# tests/fs_hostfs_test.c drives service_lookup's fsp-srv entry on a temporary folder - an object's last guest reference
# (runtime/ipc.c service_release -> on_close) must close its host fd / DIR, or Windows can't delete a file still open
# (one the game read once) and a session leaks one fd per file it opens. POSIX host (/proc/self/fd, fcntl); no game
# files.
.PHONY: test-fs-hostfs
ifeq ($(PLATFORM),windows)
test-fs-hostfs:
	@echo "test-fs-hostfs: a POSIX host (a temporary folder, /proc/self/fd)"; exit 2
else
FS_HOSTFS_TEST := $(B)/test_fs_hostfs
$(FS_HOSTFS_TEST): tests/fs_hostfs_test.c runtime/services/fs.c runtime/ipc.c runtime/ipc.h runtime/kernel.h \
		runtime/hle.h runtime/rt.h runtime/cpu.h runtime/platform.h runtime/paths.h runtime/romfs_read.h
	@mkdir -p $(dir $@)
	$(CC) -O2 -g -fno-strict-aliasing -Wall -Wno-unused-function -Wno-format -Iruntime -Iruntime/nvn $(OSFLAGS) \
		-o $@ tests/fs_hostfs_test.c runtime/services/fs.c runtime/ipc.c -lpthread

test-fs-hostfs: $(FS_HOSTFS_TEST)
	$(FS_HOSTFS_TEST)
endif

# The account nickname setting (runtime/settings.c settings_player_name; the menu's Mods tab, Player name):
# tests/settings_player_name_test.c includes settings.c itself (its read-once values started over between checks) -
# the 32-byte UTF-8 cut, CTOAD_PLAYER_NAME > the setting > Link, the ini line's round trip. Writes in a temporary folder.
SETTINGS_NAME_TEST := $(B)/test_settings_player_name$(if $(filter windows,$(PLATFORM)),.exe)
$(SETTINGS_NAME_TEST): tests/settings_player_name_test.c runtime/settings.c runtime/settings.h runtime/input_bind.h runtime/platform.h
	@mkdir -p $(dir $@)
	$(CC) -O2 -g -fno-strict-aliasing -Wall -Wno-unused-function -Wno-format -Iruntime -Iruntime/nvn $(DEPINC) $(OSFLAGS) \
		-o $@ tests/settings_player_name_test.c -lSDL3 -lm

.PHONY: test-settings-player-name
test-settings-player-name: $(SETTINGS_NAME_TEST)
	$(SETTINGS_NAME_TEST)

# The Windows runtime's own tests: plain console programs over the real runtime files (no game, no SDL), each printing
# ok/FAIL and exiting non-zero on a FAIL. `make test-win-native` builds and runs all four: on a Windows host with the
# build's own compiler (the CI's windows-2022 runner: MSYS2 UCRT64 clang), on a Linux host with clang's MinGW target
# under Wine (WINE=... for Proton-GE's, WIN_PREFIX=<a throwaway prefix>).
#   1. tests/win_alias_test.c       the guest window: placeholders, a section at a module's address and again as a code
#                                   mod's RW alias, the reboot's reset (runtime/platform/windows_mem.c)
#   2. tests/win_bsd_reboot_test.c  bsd:u / bsd:s: a blocking Recv and a blocking Accept return when a reboot's stop
#                                   runs (bsd_reboot_stop), as tests/bsd_test.c's reboot section does on Linux
#   3. tests/win_fs_test.c          fsp-srv: a file / folder opened through it can be deleted once the guest closes it,
#                                   and after a reboot (tests/fs_hostfs_test.c's Windows counterpart)
#   4. tests/win_wine_test.c        Wine detection is off on real Windows (runtime/gamebuild.c's zig_clang); under Wine
#                                   the check is skipped, with a note
WINE       ?= wine
WIN_PREFIX ?= $(CURDIR)/build/wineprefix
ifeq ($(PLATFORM),windows)
WIN_CC        ?= $(CC) $(OSFLAGS)
WIN_TEST_RUN  :=
WIN_TEST_LIBS := -lws2_32 -lpthread
else
# clang's MinGW target: runtime/cpu.h uses clang's builtins (__builtin_bitreverse64, simd_fp.h's vector vocabulary),
# which mingw-w64's GCC has not. libwinpthread linked in, so Wine needs no libwinpthread-1.dll beside the program.
WIN_CC        ?= clang --target=x86_64-w64-mingw32 -D_FILE_OFFSET_BITS=64 -D_POSIX_THREAD_SAFE_FUNCTIONS -D_CRT_RAND_S \
	-DWIN32_LEAN_AND_MEAN -DNOMINMAX
WIN_TEST_RUN  := WINEPREFIX="$(WIN_PREFIX)" WINEDEBUG=-all "$(WINE)"
WIN_TEST_LIBS := -lws2_32 -Wl,-Bstatic -lwinpthread -Wl,-Bdynamic
endif

WIN_ALIAS_TEST := $(B)/win_alias_test.exe
$(WIN_ALIAS_TEST): tests/win_alias_test.c runtime/platform/windows_mem.c runtime/platform.h
	@mkdir -p $(dir $@)
	$(WIN_CC) -O1 -g -std=c11 -Iruntime -Iruntime/nvn -o $@ tests/win_alias_test.c runtime/platform/windows_mem.c

WIN_BSD_TEST := $(B)/win_bsd_reboot_test.exe
$(WIN_BSD_TEST): tests/win_bsd_reboot_test.c tests/bsd_test_stubs.c runtime/services/bsd.c runtime/services/sfdnsres.c \
		runtime/kernel.c runtime/hle.h runtime/ipc.h runtime/kernel.h runtime/cpu.h runtime/rt.h runtime/platform.h \
		runtime/settings.h runtime/services/sfdnsres.h
	@mkdir -p $(dir $@)
	$(WIN_CC) -O2 -g -fno-strict-aliasing -Wall -Wno-unused-function -Wno-format -Itests -Iruntime -Iruntime/nvn \
		-o $@ tests/win_bsd_reboot_test.c tests/bsd_test_stubs.c runtime/services/bsd.c runtime/services/sfdnsres.c \
		runtime/kernel.c $(WIN_TEST_LIBS)

WIN_FS_TEST := $(B)/win_fs_test.exe
$(WIN_FS_TEST): tests/win_fs_test.c runtime/services/fs.c runtime/ipc.c runtime/ipc.h runtime/kernel.h runtime/hle.h \
		runtime/rt.h runtime/cpu.h runtime/platform.h runtime/paths.h runtime/romfs_read.h
	@mkdir -p $(dir $@)
	$(WIN_CC) -O2 -g -fno-strict-aliasing -Wall -Wno-unused-function -Wno-format -Iruntime -Iruntime/nvn \
		-o $@ tests/win_fs_test.c runtime/services/fs.c runtime/ipc.c $(WIN_TEST_LIBS)

WIN_WINE_TEST := $(B)/win_wine_test.exe
$(WIN_WINE_TEST): tests/win_wine_test.c
	@mkdir -p $(dir $@)
	$(WIN_CC) -O2 -g -Wall -o $@ tests/win_wine_test.c

ifeq ($(PLATFORM),macos)
.PHONY: test-win-native test-win-alias
test-win-native test-win-alias:
	@echo "test-win-native: a Windows host, or a Linux host with clang's MinGW target and Wine"; exit 2
else
.PHONY: test-win-native
test-win-native: $(WIN_ALIAS_TEST) $(WIN_BSD_TEST) $(WIN_FS_TEST) $(WIN_WINE_TEST)
	@mkdir -p "$(WIN_PREFIX)"  # (Wine refuses a prefix folder that isn't there; it fills it on the first run)
	$(WIN_TEST_RUN) $(WIN_ALIAS_TEST)
	$(WIN_TEST_RUN) $(WIN_BSD_TEST)
	$(WIN_TEST_RUN) $(WIN_FS_TEST)
	$(WIN_TEST_RUN) $(WIN_WINE_TEST)

.PHONY: test-win-alias
test-win-alias: $(WIN_ALIAS_TEST)
	$(WIN_TEST_RUN) $(WIN_ALIAS_TEST)
endif

# The macOS runtime's own test: plain console program over the real memory code (no game, no SDL), printing ok/FAIL and
# exiting non-zero on a FAIL - the guest window and the code mod's rtld slot below it, plat_share, plat_alias at a
# page-congruent address, the refusal of one that isn't, plat_unalias and the reboot's reset (runtime/platform/macos.c;
# tests/mac_alias_test.c). A macOS host only
# (Apple Silicon: 16 KB pages; Intel Macs: 4 KB).
MAC_ALIAS_TEST := $(B)/mac_alias_test
$(MAC_ALIAS_TEST): tests/mac_alias_test.c runtime/platform/macos.c runtime/platform.h runtime/rt.h
	@mkdir -p $(dir $@)
	$(CC) -O1 -g -std=gnu11 -Wall -Wno-unused-function -Iruntime -Iruntime/nvn $(OSFLAGS) -o $@ tests/mac_alias_test.c \
		runtime/platform/macos.c

ifeq ($(PLATFORM),macos)
.PHONY: test-mac-native
test-mac-native: $(MAC_ALIAS_TEST)
	$(MAC_ALIAS_TEST)
else
.PHONY: test-mac-native
test-mac-native:
	@echo "test-mac-native: a macOS host (platform/macos.c's Mach VM pages and aliases)"; exit 2
endif

$(B)/rt/platform/windows_rc.o: runtime/platform/windows.rc runtime/platform/app.manifest docs/icon/icon.ico
	@mkdir -p $(dir $@)
	$(WINDRES) -I docs/icon -O coff $< -o $@

# Windows: Captain Toad Configuration.exe - the settings without the game (runtime/platform/configure_launcher.c starts
# the exe with --configure). Built as CaptainToadConfiguration.exe (make and spaces), shipped under its real name.
$(B)/rt/platform/configure_rc.o: runtime/platform/configure.rc runtime/platform/app.manifest docs/icon/icon.ico
	@mkdir -p $(dir $@)
	$(WINDRES) -I docs/icon -O coff $< -o $@
$(B)/CaptainToadConfiguration.exe: runtime/platform/configure_launcher.c $(B)/rt/platform/configure_rc.o
	$(CC) -O2 -municode -mwindows -fuse-ld=lld -o $@ $^
configure-exe: $(B)/CaptainToadConfiguration.exe

# Windows: the DLLs the exe loads (MSYS2 UCRT64's SDL3, FFmpeg, shaderc and what they pull in) copied next to it, so
# CaptainToadRecomp.exe starts from Explorer or a shortcut without MSYS2 on the PATH. vulkan-1.dll is the system's.
dlls: $(EXE)
	ldd $(EXE) | awk '/ucrt64/ && !/vulkan-1/ {print $$3}' | sort -u | xargs -I{} cp -u {} $(dir $(EXE))

# ---------------------------------------------------------------- release (Windows)
# build/dist/CaptainRecomp-<version>-windows.zip, top folder "CaptainRecomp/": the exe and the DLLs it loads (runs
# without MSYS2), what the setup page builds the game code with on the player's machine (runtime/gamebuild.c) - the
# generator (make gen-helper), zig (tools/fetch_zig.sh, slimmed by tools/zig_slim.sh: its runtime built ahead of time),
# gamelib-src/ and the exe's import library - the shader list, the menu font, README and LICENSE. No game code and no
# game files: the setup page (runtime/ui/setup.mm) builds them from the player's own. The exe is built in $(WIN_B)
# against the LGPL FFmpeg from `make deps-windows` (MSYS2's is a GPLv3 build); vulkan-1.dll is the system's.
# Also the vendors' upscaler runtimes (tools/fetch_upscalers.sh: DLSS, FSR 3.1 / 4, XeSS) and the pipeline seed.
# Order: make deps-windows; make gen-helper; tools/fetch_zig.sh; tools/fetch_upscalers.sh; tools/fetch_renhdrum.sh; make dist
# (all from a clean checkout: .github/workflows/build.yml does exactly this).
# On Linux: tools/wincross/build.sh, the same package with clang's MinGW target (WINCROSS=1 and the variables it sets).
VERSION  := $(shell grep 'APP_VERSION' runtime/version.h | cut -d'"' -f2)
RC_VERSION := $(shell grep 'ProductVersion' runtime/platform/windows.rc | cut -d'"' -f4)
DIST     := build/dist/CaptainRecomp
WIN_B    := build/win-release
ZIG_DIR  ?= build/zig
STRIP    ?= strip
ifeq ($(PLATFORM),windows)
PY312    ?= py -3.12
GEN_VPY  := build/gen-venv/Scripts/python.exe
else  # (macOS: the relocatable Python from `make deps`, so the helper runs on the app's oldest macOS)
PY312    ?= $(firstword $(wildcard build/deps/python/bin/python3.12) python3.12)
GEN_VPY  := build/gen-venv/bin/python
endif
deps-windows:
	tools/build_deps_windows.sh

# The game code generator as a standalone helper (tools/ctoadgen.spec, PyInstaller, its own venv build/gen-venv):
# build/helper/ctoadgen/, shipped as ctoadgen/ next to the exe (macOS: in the .app's Resources). PyInstaller only
# builds for the OS it runs on (Linux: tools/linux/gen_helper.sh in the AppImage's build container).
# Windows: Python's own signed interpreter with the generator's sources and packages (tools/pyembed.py: a PyInstaller
# bundle was taken for a trojan by Windows Defender); macOS, Linux: frozen with PyInstaller (tools/ctoadgen.spec).
ifeq ($(PLATFORM),windows)
gen-helper: build/gen-venv/.ok
	$(GEN_VPY) tools/pyembed.py build/helper/ctoadgen
	@du -sh build/helper/ctoadgen
else
gen-helper: build/gen-venv/.ok
	$(GEN_VPY) -m PyInstaller --noconfirm --clean --log-level WARN --distpath build/helper --workpath build/pyinstaller \
	    tools/ctoadgen.spec
	@du -sh build/helper/ctoadgen
endif
build/gen-venv/.ok:
	$(PY312) -m venv build/gen-venv
	$(GEN_VPY) -m pip install -q capstone==5.0.9 unicorn==2.1.4 lz4==4.4.5 pyinstaller==6.22.3
	touch $@

# ---------------------------------------------------------------- release (macOS, Linux)
# macOS: make deps (SDL3, LGPL FFmpeg, a relocatable Python - for macOS APP_MIN+), make gen-helper, tools/fetch_zig.sh,
# make dmg -> build/dist/CaptainRecomp-<version>-macOS.dmg (Apple Silicon, ad-hoc signed).
# Linux: make appimage (podman, Ubuntu 22.04 containers: tools/linux/appimage.sh) -> build/dist/...-linux-x86_64.AppImage.
APP_MIN  := 15.0
APP_B    := build/mac15
deps:
	MACOS_MIN=$(APP_MIN) tools/build_deps_macos.sh
app:
	@[ -f build/deps/lib/libSDL3.0.dylib ] || { echo "make deps first"; exit 1; }
	$(MAKE) B=$(APP_B) MACOS_MIN=$(APP_MIN) DEPS=$(CURDIR)/build/deps $(APP_B)/CaptainToadRecomp
	MACOS_MIN=$(APP_MIN) tools/bundle_macos.sh $(APP_B)/CaptainToadRecomp
dmg: app
	tools/make_dmg.sh
appimage:
	tools/linux/appimage.sh $(or $(ARCH),x86_64)

dist:
	@[ "$(VERSION)" = "$(RC_VERSION)" ] || { echo "runtime/version.h ($(VERSION)) and windows.rc ($(RC_VERSION)) differ"; exit 1; }
	@[ -f build/deps-win/lib/libavcodec.dll.a ] || { echo "make deps-windows first (LGPL FFmpeg)"; exit 1; }
	@[ -d build/helper/ctoadgen ] || { echo "make gen-helper first (the game code generator)"; exit 1; }
	@[ -x $(ZIG_DIR)/zig.exe ] || { echo "tools/fetch_zig.sh first (the compiler)"; exit 1; }
	@[ -f build/upscalers/libxess.dll ] || { echo "tools/fetch_upscalers.sh first (DLSS, FSR, XeSS runtimes)"; exit 1; }
	@[ -f build/renhdrum/renhdrum.dll ] || { echo "tools/fetch_renhdrum.sh first (RenHDrum: the controllers' HD rumble)"; exit 1; }
	$(MAKE) B=$(WIN_B) DEPS=$(CURDIR)/build/deps-win $(WIN_B)/CaptainToadRecomp.exe
	! nm $(WIN_B)/CaptainToadRecomp.exe | grep ' f_70' >/dev/null  # (no game code inside)
	$(GEN_VPY) tools/check_cpu_baseline.py $(WIN_B)/CaptainToadRecomp.exe --dispatched "$$($(CC) -print-file-name=libzstd.a)"  # (runs on AVX without AVX2: docs/CPU-BASELINE.md)
	rm -rf build/dist && mkdir -p "$(DIST)/gamelib-src"
	$(MAKE) B=$(WIN_B) $(WIN_B)/CaptainToadConfiguration.exe
	cp $(WIN_B)/CaptainToadRecomp.exe $(WIN_B)/CaptainToadRecomp.dll.a "$(DIST)/"
	cp $(WIN_B)/CaptainToadConfiguration.exe "$(DIST)/Captain Toad Configuration.exe"
	$(STRIP) --strip-debug "$(DIST)/CaptainToadRecomp.exe"  # (its debug info names the build folder; exports stay)
	$(if $(WINCROSS),@[ -f build/zig-slim/rt/link.rsp ] || { echo "tools/wincross/build.sh makes build/zig-slim (Wine)"; exit 1; },\
	    tools/zig_slim.sh $(strip $(filter-out -Iruntime,$(GENFLAGS))))  # (zig with its runtime built ahead of time)
	cp -R build/helper/ctoadgen "$(DIST)/"
	cp -R build/zig-slim "$(DIST)/zig"
	cp runtime/cpu.h runtime/simd.h runtime/simd_fp.h runtime/gamelib.h tools/gamelib_entry.c runtime/hle/hle_symbols.txt \
	    runtime/hle/hot_functions.txt "$(DIST)/gamelib-src/"
	cp third_party/imgui/misc/fonts/Roboto-Medium.ttf README.md LICENSE "$(DIST)/"
	mkdir -p "$(DIST)/lang" && cp runtime/ui/lang/*.txt "$(DIST)/lang/"  # (the menu's translations: runtime/ui/i18n.mm)
	mkdir -p "$(DIST)/prompts" && cp runtime/ui/prompts/* "$(DIST)/prompts/"  # (the menu's button prompts, Kenney CC0: menu.mm)
	mkdir -p "$(DIST)/fsr2" && cp third_party/fsr2/shaders/* third_party/fsr2/LICENSE.txt "$(DIST)/fsr2/"  # (FSR 2: runtime/nvn/vulkan/fsr2.c)
	for f in data/pipeline-seed.bin.zst data/pipeline-seed-mesa.bin.zst data/shader-variants.bin data/shader-fills.bin; do [ ! -f "$$f" ] || cp "$$f" "$(DIST)/"; done  # (the pipeline seed: tools/make_pipeline_seed.py)
	cp build/upscalers/*.dll "$(DIST)/"  # (loaded only when chosen in the menu)
	cp build/renhdrum/renhdrum.dll "$(DIST)/"  # (RenHDrum: a DualSense's HD rumble, Xbox rumble - runtime/hle/renhdrum.c; as the AppImage)
	mkdir -p "$(DIST)/licenses/renhdrum" && cp third_party/renhdrum/LICENSE-MIT third_party/renhdrum/LICENSE-APACHE third_party/renhdrum/NOTICE "$(DIST)/licenses/renhdrum/"
	ZIG_DIR=$(ZIG_DIR) tools/dist_licenses.sh "$(DIST)"  # (every shipped component's licence and source: licenses/README.txt)
	$(if $(WINCROSS),tools/wincross/dlls.sh $(WIN_B)/CaptainToadRecomp.exe build/deps-win/bin $(WINCROSS_SYSROOT)/bin,\
	    PATH="$(CURDIR)/build/deps-win/bin:$$PATH" ldd $(WIN_B)/CaptainToadRecomp.exe | awk '(/ucrt64/ || /deps-win/) && !/vulkan-1/ {print $$3}') | \
	    sort -u | xargs -I{} cp -u {} "$(DIST)/"
	! ls "$(DIST)" | grep -iE 'x264|x265|xvid|postproc'  # (no GPL codec libraries in the release)
	tools/dist_check_paths.sh "$(DIST)"  # (no path of this machine inside: debug info, caches, logs)
	cd build/dist && $(if $(WINCROSS),python3 -m zipfile -c,/c/Windows/System32/tar.exe -a -cf) "CaptainRecomp-$(VERSION)-windows.zip" "CaptainRecomp"
	@echo "build/dist/CaptainRecomp-$(VERSION)-windows.zip"

.PHONY: all gen gen-objs runtime-objs dlls configure-exe deps-windows gen-helper dist deps app dmg appimage print-cc print-genflags

build/test_shaders: tools/test_shaders.m runtime/nvn/maxwell/translate.c runtime/nvn/maxwell/shader.h
	$(CLANG) -O1 -fobjc-arc -framework Metal -framework Foundation -o $@ tools/test_shaders.m runtime/nvn/maxwell/translate.c

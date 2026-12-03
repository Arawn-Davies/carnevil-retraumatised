# Build the recompiled game (docs/tools.md, "make"). GNU make 3.81 or later.
#
#   make recomp      python3 -m carnevil_tools recompile $(GAME_EXE) into $(GENERATED)
#   make linkcheck   compile the generated C in parallel and link it with the runtime and the
#                    stub runtime into $(BUILD)/game_stub; refuses a folder without
#                    manifest.toml. Nothing is rebuilt when nothing changed.
#   make smoke       the same objects with the runtime and runtime/stub/smoke.c into
#                    $(BUILD)/smoke: GAME.EXE from its entry to the first loader call
#   make replay      ... with runtime/stub/replay.c into $(BUILD)/replay: one function
#                    from a state captured in MAME (tools/mame/README.md)
#   make carnevil    the program (runtime/main/carnevil.c): the same objects with the whole
#                    runtime into $(BUILD)/carnevil, with $(GENERATED)/boot_state.h written
#                    from config/boot_state.toml first; refuses a folder whose manifest
#                    names another recompiler format or another functions file than
#                    $(FUNCTIONS) (checkgenerated), saying to run make recomp
#   make carnevil-ubsan
#                    the same with -fsanitize=undefined -fno-sanitize-recover=undefined on
#                    every file, into $(BUILD)/ubsan/carnevil
#   make run         $(BUILD)/carnevil --disk $(DISK) --seconds $(SECONDS), and --overlay,
#                    --nvram and --trace when OVERLAY, NVRAM or TRACE is set
#   make test        the unit tests
#   make test-parallel
#                    the same tests, one process per test module, TEST_JOBS at a time
#                    (default: the CPU count) through tools/run_tests.py, with each module's
#                    output in module order and a summary of every module's counts
#
# Generated C and objects never go in this repository: by default they are on the share.

ROOT := $(patsubst %/,%,$(dir $(abspath $(lastword $(MAKEFILE_LIST)))))

CARNEVIL_WORK ?= /Volumes/archive/reincarnevilation/work
GAME_EXE ?= $(CARNEVIL_WORK)/part0_files/GAME.EXE
FUNCTIONS ?= $(ROOT)/config/game.functions.toml
GENERATED ?= $(CARNEVIL_WORK)/generated
BUILD ?= $(CARNEVIL_WORK)/build/$(shell uname -s)-$(shell uname -m)
PYTHON ?= python3
JOBS ?= $(shell getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)

# make splits target and prerequisite names at spaces, so these paths must not contain one
ifneq ($(words $(CARNEVIL_WORK)) $(words $(GENERATED)) $(words $(BUILD)),1 1 1)
$(error CARNEVIL_WORK, GENERATED and BUILD must not contain a space; use a path without one)
endif

C_FLAGS := -std=c11 -O2 -ffp-contract=off -frounding-math -fno-strict-aliasing -fwrapv
RUNTIME_WARNINGS := -Wall -Wextra -Werror
GENERATED_WARNINGS := -Wall -Werror -Wno-unused-label -Wno-unused-variable \
                      -Wno-unused-but-set-variable
INCLUDE := $(ROOT)/runtime/include

CORE_SRCS := $(ROOT)/runtime/core/call.c $(ROOT)/runtime/core/fpu.c \
             $(ROOT)/runtime/interp/interp.c
CORE_OBJS := $(patsubst $(ROOT)/runtime/%.c,$(BUILD)/runtime/%.o,$(CORE_SRCS))
# the disk image, its overlay and the file system (runtime/disk/disk.h), for the runtime
DISK_SRCS := $(ROOT)/runtime/disk/image.c $(ROOT)/runtime/disk/fs.c \
             $(ROOT)/runtime/disk/sha256.c
DISK_OBJS := $(patsubst $(ROOT)/runtime/%.c,$(BUILD)/runtime/%.o,$(DISK_SRCS))
# the virtual clock, interrupt and exception dispatch (runtime/include/machine.h), for the
# runtime
MACHINE_SRCS := $(ROOT)/runtime/core/clock.c $(ROOT)/runtime/core/irq.c \
                $(ROOT)/runtime/core/exc.c
MACHINE_OBJS := $(patsubst $(ROOT)/runtime/%.c,$(BUILD)/runtime/%.o,$(MACHINE_SRCS))
# the host contexts of the game's tasks and the glue rt_host_switch (runtime/core/tasks.h),
# for the runtime; compiled with -pthread, and a program linking them links with -pthread
TASKS_SRCS := $(ROOT)/runtime/core/tasks.c
TASKS_OBJS := $(patsubst $(ROOT)/runtime/%.c,$(BUILD)/runtime/%.o,$(TASKS_SRCS))
# the loader's stand-ins: descriptors, files, console, CMOS, PIC, timers, IOASIC, the
# GT64010 and its DMA channel 0, the PCI and disk slots and the handler registrations
# (runtime/loader/loader.h), for the runtime; they need DISK_OBJS, MACHINE_OBJS and HW_OBJS
LOADER_SRCS := $(addprefix $(ROOT)/runtime/loader/,slots.c fd.c dev_file.c dev_con.c \
               dev_cmos.c dev_pic.c dev_timer.c dev_ioasic.c dev_sysctrl.c diskslots.c)
LOADER_OBJS := $(patsubst $(ROOT)/runtime/%.c,$(BUILD)/runtime/%.o,$(LOADER_SRCS))
# the bus and the hardware GAME.EXE touches directly: the Voodoo (registers and FIFOs, video
# timing, PCI configuration, frame buffer, texture unit), the gun, the sound FIFO and
# 0x17F00000, the DCS sound board's responder (runtime/hw/hw.h), for the runtime; they need
# LOADER_OBJS (cmos_byte) and MACHINE_OBJS
# adsp2115.c is the DCS board's ADSP-2115 CPU core (M5 Task 2), self-contained over its own
# headers and the adsp_bus vtable; it is built here so the main build enforces -Werror on it,
# but nothing calls it yet (the SDRC wiring is Task 5), so the run is unchanged.
HW_SRCS := $(addprefix $(ROOT)/runtime/hw/,bus.c voodoo.c voodoo_video.c voodoo_pci.c \
           voodoo_fb.c voodoo_pix.c voodoo_tmu.c voodoo_screen.c voodoo_hd.c voodoo_upscale.c \
           vdraw.c gun.c misc.c dcs.c adsp2115.c)
HW_OBJS := $(patsubst $(ROOT)/runtime/%.c,$(BUILD)/runtime/%.o,$(HW_SRCS))
# the program's main: options, loading, start-up and the observers and trace
# (runtime/main/carnevil.c, trace.c); they include $(GENERATED)/boot_state.h. pace.c (the
# window's real-time pacing) is linked always; carnevil.c only uses it under --window.
MAIN_SRCS := $(ROOT)/runtime/main/carnevil.c $(ROOT)/runtime/main/trace.c \
             $(ROOT)/runtime/main/frames.c $(ROOT)/runtime/main/pace.c
MAIN_OBJS := $(patsubst $(ROOT)/runtime/%.c,$(BUILD)/runtime/%.o,$(MAIN_SRCS))
# the window (runtime/ui/ui.h). With WINDOW=1 the program links the SDL2 window (window.c) and
# defines HAVE_WINDOW; without it, the no-SDL stub (window_none.c), so a build with no SDL has no
# SDL symbol. SDL2 is built project-local by `make sdl` into $(BUILD)/sdl (never a system
# install); the sources come from third_party/SDL2-*/ (tools/fetch_sdl.py), which is
# .gitignore'd. sdl2-config carries the (static) cflags and link flags SDL's own build recorded.
ifeq ($(WINDOW),1)
SDL_PREFIX := $(BUILD)/sdl
SDL_CONFIG := $(SDL_PREFIX)/bin/sdl2-config
ifneq ($(wildcard $(SDL_CONFIG)),)
SDL_CFLAGS := -DHAVE_WINDOW $(shell "$(SDL_CONFIG)" --cflags)
# the carnevil link already passes -lm; drop sdl2-config's copy so ld gets no duplicate
SDL_LIBS := $(filter-out -lm,$(shell "$(SDL_CONFIG)" --static-libs))
endif
# the GPU renderer backend (runtime/ui/gpu/): GL through SDL's context, its entry points loaded
# with SDL_GL_GetProcAddress; macOS's GL is the OpenGL framework
ifeq ($(shell uname -s),Darwin)
SDL_LIBS += -framework OpenGL
endif
UI_SRCS := $(ROOT)/runtime/ui/window.c $(ROOT)/runtime/ui/audio.c $(ROOT)/runtime/ui/dither_filter.c \
           $(ROOT)/runtime/ui/gpu/gl.c $(ROOT)/runtime/ui/gpu/gpu.c \
           $(ROOT)/runtime/ui/gpu/texcache.c $(ROOT)/runtime/ui/gpu/shaders.c
else
UI_SRCS := $(ROOT)/runtime/ui/window_none.c
endif
UI_OBJS := $(patsubst $(ROOT)/runtime/%.c,$(BUILD)/runtime/%.o,$(UI_SRCS))
SANITIZE := -fsanitize=undefined -fno-sanitize-recover=undefined
DISK ?= $(CARNEVIL_WORK)/carnevil.raw
SECONDS ?= 150
GENERATED_SRCS := $(sort $(wildcard $(GENERATED)/funcs_*.c)) $(GENERATED)/func_table.c
GENERATED_OBJS := $(patsubst $(GENERATED)/%.c,$(BUILD)/generated/%.o,$(GENERATED_SRCS))

.PHONY: recomp linkcheck smoke replay carnevil carnevil-ubsan run test test-parallel sdl
.DELETE_ON_ERROR:

recomp:
	cd "$(ROOT)" && $(PYTHON) -m carnevil_tools recompile "$(GAME_EXE)" -o "$(GENERATED)" \
	    --functions "$(FUNCTIONS)"

# Build SDL2 as a static library, project-local, into $(BUILD)/sdl (NOT a system install):
# tools/fetch_sdl.py downloads and verifies the pinned source into third_party/SDL2-*/, then
# SDL's own configure/make build it out-of-tree. `make carnevil WINDOW=1` links the result.
sdl:
	cd "$(ROOT)" && $(PYTHON) tools/fetch_sdl.py
	@set -e; \
	 src=$$(echo "$(ROOT)"/third_party/SDL2-*/); \
	 test -f "$$src/configure" || { echo "no SDL2 source in third_party/ (fetch_sdl failed)" >&2; \
	     exit 1; }; \
	 mkdir -p "$(BUILD)/sdl/build"; \
	 cd "$(BUILD)/sdl/build"; \
	 "$$src/configure" --prefix="$(BUILD)/sdl" --disable-shared --enable-static --quiet; \
	 $(MAKE) -j $(JOBS); \
	 $(MAKE) install
	@echo "sdl: built $(BUILD)/sdl/lib/libSDL2.a (use: make carnevil WINDOW=1)"

linkcheck smoke replay:
	@test -f "$(GENERATED)/manifest.toml" || { \
	    echo "error: $(GENERATED)/manifest.toml not found: $(GENERATED) is not a complete" \
	         "recompile output (run make recomp)" >&2; exit 1; }
	@$(MAKE) --no-print-directory -f "$(ROOT)/Makefile" -j $(JOBS) \
	    "$(BUILD)/$(if $(filter linkcheck,$@),game_stub,$@)"

carnevil carnevil-ubsan:
	@test -f "$(GENERATED)/manifest.toml" || { \
	    echo "error: $(GENERATED)/manifest.toml not found: $(GENERATED) is not a complete" \
	         "recompile output (run make recomp)" >&2; exit 1; }
ifeq ($(WINDOW),1)
	@test -x "$(SDL_CONFIG)" || { \
	    echo "error: WINDOW=1 needs SDL2 built first: run make sdl" >&2; exit 1; }
endif
	@cd "$(ROOT)" && $(PYTHON) -m carnevil_tools checkgenerated "$(GENERATED)" \
	    --functions "$(FUNCTIONS)"
	@$(MAKE) --no-print-directory -f "$(ROOT)/Makefile" "$(GENERATED)/boot_state.h"
	@$(MAKE) --no-print-directory -f "$(ROOT)/Makefile" -j $(JOBS) \
	    $(if $(filter carnevil-ubsan,$@),BUILD="$(BUILD)/ubsan" CC="$(CC) $(SANITIZE)") \
	    "$(BUILD)/$(if $(filter carnevil-ubsan,$@),ubsan/)carnevil"

run: carnevil
	"$(BUILD)/carnevil" --disk "$(DISK)" --seconds $(SECONDS) \
	    $(if $(OVERLAY),--overlay "$(OVERLAY)") $(if $(NVRAM),--nvram "$(NVRAM)") \
	    $(if $(TRACE),--trace "$(TRACE)")

test:
	cd "$(ROOT)" && $(PYTHON) -W error -m unittest

test-parallel:
	cd "$(ROOT)" && $(PYTHON) tools/run_tests.py $(if $(TEST_JOBS),-j $(TEST_JOBS))

$(BUILD)/game_stub: $(GENERATED_OBJS) $(CORE_OBJS) $(BUILD)/runtime/stub/stub.o
	$(CC) $^ -lm -o $@

$(BUILD)/smoke: $(GENERATED_OBJS) $(CORE_OBJS) $(BUILD)/runtime/stub/smoke.o
	$(CC) $^ -lm -o $@

# replay provides rt_call and rt_jump itself (its --interp mode), in place of call.c
$(BUILD)/replay: $(GENERATED_OBJS) $(filter-out %/call.o,$(CORE_OBJS)) $(BUILD)/runtime/stub/replay.o
	$(CC) $^ -lm -o $@

# tasks.c's threads end with pthread_exit, so the program links with -pthread; with WINDOW=1 it
# also links the static SDL2 (and the host libraries sdl2-config names)
$(BUILD)/carnevil: $(GENERATED_OBJS) $(CORE_OBJS) $(MACHINE_OBJS) $(TASKS_OBJS) $(DISK_OBJS) \
                   $(LOADER_OBJS) $(HW_OBJS) $(MAIN_OBJS) $(UI_OBJS)
	$(CC) -pthread $^ -lm $(SDL_LIBS) -o $@

$(GENERATED)/boot_state.h: $(ROOT)/config/boot_state.toml $(ROOT)/carnevil_tools/bootstate.py
	cd "$(ROOT)" && $(PYTHON) -m carnevil_tools bootstate "$(ROOT)/config/boot_state.toml" \
	    -o "$@"

$(BUILD)/runtime/stub/smoke.o $(BUILD)/runtime/stub/replay.o: $(ROOT)/runtime/stub/common.h
$(DISK_OBJS): $(ROOT)/runtime/disk/disk.h $(INCLUDE)/le.h
$(MACHINE_OBJS): $(INCLUDE)/machine.h
$(TASKS_OBJS): $(INCLUDE)/machine.h $(ROOT)/runtime/core/tasks.h
$(TASKS_OBJS): C_FLAGS += -pthread
$(LOADER_OBJS): $(ROOT)/runtime/loader/loader.h $(INCLUDE)/machine.h $(ROOT)/runtime/disk/disk.h \
                $(ROOT)/runtime/hw/hw.h $(INCLUDE)/le.h
$(HW_OBJS): $(ROOT)/runtime/hw/hw.h $(ROOT)/runtime/hw/vdraw.h $(INCLUDE)/machine.h
# vdraw.c's queue and render thread (vdraw.h) use pthreads
$(BUILD)/runtime/hw/vdraw.o: C_FLAGS += -pthread
# the ADSP core depends only on its own headers (not hw.h/machine.h)
$(BUILD)/runtime/hw/adsp2115.o: $(ROOT)/runtime/hw/adsp2115.h $(ROOT)/runtime/hw/adsp2115_ops.h
$(MAIN_OBJS): $(GENERATED)/boot_state.h $(ROOT)/runtime/main/trace.h $(INCLUDE)/machine.h \
              $(ROOT)/runtime/core/tasks.h $(ROOT)/runtime/disk/disk.h \
              $(ROOT)/runtime/loader/loader.h $(ROOT)/runtime/hw/hw.h \
              $(ROOT)/runtime/hw/vdraw.h $(INCLUDE)/le.h
$(MAIN_OBJS): C_FLAGS += -I "$(GENERATED)"
# carnevil.c puts the build on the game's boot screen (patch_boot_screen): $(BUILD)/buildinfo.h
# holds the short commit hash, the build date and the port's version. It is regenerated on every
# make but rewritten only when its text changes, so carnevil.o rebuilds only for a new commit or
# a new day. Outside a git checkout the commit is UNKNOWN.
# Semantic versioning: MAJOR.MINOR.PATCH, one release tag (vX.Y.Z) per release.
CARNEVIL_VERSION ?= 1.1.1
$(BUILD)/buildinfo.h: FORCE
	@mkdir -p "$(BUILD)"
	@{ printf '#define BUILD_COMMIT "%s"\n' \
	       "$$(git -C "$(ROOT)" rev-parse --short HEAD 2>/dev/null | tr a-f A-F | cut -c1-12 || true)"; \
	   printf '#define BUILD_DATE "%s"\n' "$$(date +%Y/%m/%d)"; \
	   printf '#define BUILD_VERSION "%s"\n' "$(CARNEVIL_VERSION)"; } > "$@.tmp"
	@if cmp -s "$@.tmp" "$@"; then rm -f "$@.tmp"; else mv "$@.tmp" "$@"; fi
$(BUILD)/runtime/main/carnevil.o: $(BUILD)/buildinfo.h
$(BUILD)/runtime/main/carnevil.o: C_FLAGS += -I "$(BUILD)"
.PHONY: FORCE
FORCE:
# the window object: ui.h, and (window.c) the SDL cflags sdl2-config records
$(UI_OBJS): $(ROOT)/runtime/ui/ui.h $(ROOT)/runtime/ui/gpu/gpu.h $(ROOT)/runtime/ui/gpu/gl.h \
            $(ROOT)/runtime/ui/gpu/texcache.h $(ROOT)/runtime/ui/gpu/shaders.h \
            $(ROOT)/runtime/hw/hw.h $(ROOT)/runtime/hw/vdraw.h
$(UI_OBJS): C_FLAGS += $(SDL_CFLAGS)
$(BUILD)/runtime/main/carnevil.o: $(ROOT)/runtime/ui/gpu/gpu.h $(ROOT)/runtime/hw/hw.h \
                                  $(ROOT)/runtime/hw/vdraw.h

$(BUILD)/generated/%.o: $(GENERATED)/%.c $(GENERATED)/funcs.h $(INCLUDE)/recomp.h
	@mkdir -p "$(@D)"
	$(CC) $(C_FLAGS) $(GENERATED_WARNINGS) -I "$(INCLUDE)" -I "$(GENERATED)" -c $< -o $@

$(BUILD)/runtime/%.o: $(ROOT)/runtime/%.c $(INCLUDE)/recomp.h
	@mkdir -p "$(@D)"
	$(CC) $(C_FLAGS) $(RUNTIME_WARNINGS) -I "$(INCLUDE)" -c $< -o $@

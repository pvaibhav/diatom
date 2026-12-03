# Diatom.
#
# Port selection is COMPILE-TIME: one binary per device, the port linked in.
# No plugin mechanism -- nobody swaps a device backend at runtime on a handheld,
# and an abstraction with no consumer is a tax (register §0).
#
#   make                 desktop build (SDL2), the development target
#   make PORT=gkd        device build for the GKD 350H Ultra (tools/fetch-gkd-sysroot.sh)
#   make PORT=brick      device build for the TrimUI Brick (TG3040); needs the
#                        cross toolchain, so run it as  tools/brick-make.sh
#   make PORT=rotate     device build for the Anbernic RG Rotate on Armbian
#                        (tools/fetch-rotate-sysroot.sh); PORT=rotate tools/brick-make.sh
#   make PORT=h700       device build for Anbernic H700 on BaseOS (tools/fetch-h700-sysroot.sh);
#                        same toolchain:  PORT=h700 tools/brick-make.sh

PORT ?= desktop

CC      ?= cc
CFLAGS  += -std=gnu11 -Wall -Wextra -Wno-unused-parameter -O2
CFLAGS  += -Iinclude -Isrc -Ivendor/rcheevos/include -Ivendor/lz4 -Ivendor/stb
# Header dependency tracking. Without it, changing a struct in diatom.h leaves
# stale objects calling through old member offsets - which on 2026-08-26 turned
# serialize_size() into a call to a different function entirely and made state
# saving report "no state" while every freshly built file was correct.
CFLAGS  += -MMD -MP
LDFLAGS +=

# Objects live under build/$(PORT)/ so host and cross builds cannot collide:
# a leftover x86 main.o in a device link fails late and confusingly.
BUILD := build/$(PORT)
# A port's own second file: the GL present path (plorpos-gkd.72), which the
# Brick uses too while a shader is set (plorpos-reo.4).
PORT_EXTRA_gkd   := port/gkd_gl.c
PORT_EXTRA_brick := port/gkd_gl.c
# The MagicX Zero 40 on oakMOSS (TortOS plorpos-auv): the Brick's port file, DIATOM_PORT_ZERO40.
PORT_SRC_zero40  := port/brick.c
PORT_EXTRA_zero40 := port/gkd_gl.c
# The MagicX Zero 28 on oakMOSS (TortOS plorpos-08c): the same, DIATOM_PORT_ZERO28.
PORT_SRC_zero28  := port/brick.c
PORT_EXTRA_zero28 := port/gkd_gl.c
# The GL window while a shader is set, as the Brick (port/h700.c).
PORT_EXTRA_h700  := port/gkd_gl.c
# The Flip's CPU scaling (ADR-9001) and its Look (ADR-9002), their own files for
# the host tests, scalebench and lookshot.
PORT_EXTRA_miyoo := port/miyoo_scale.c port/miyoo_look.c
# The Rotate is the GKD's session (sway, PipeWire): the same port file.
PORT_SRC_rotate  := port/gkd.c
PORT_EXTRA_rotate := port/gkd_gl.c
# The RG DS runs ROCKNIX as the GKD does: the same port file.
PORT_SRC_rgds    := port/gkd.c
PORT_EXTRA_rgds  := port/gkd_gl.c
SRC   := src/main.c src/cheevos.c src/core.c src/env.c src/scale.c src/audio.c src/save.c src/proto.c src/options.c src/zip.c src/rewind.c src/hotkeys.c src/stylus.c src/shot.c $(or $(PORT_SRC_$(PORT)),port/$(PORT).c) $(PORT_EXTRA_$(PORT))
OBJ   := $(SRC:%.c=$(BUILD)/%.o)
BIN   := $(BUILD)/diatom
CONFORM := $(BUILD)/diatom-conform

# rcheevos, vendored under ADR-0025. Listed rather than wildcarded: a file
# appearing in vendor/ should be a decision recorded in its README, not
# something the build picks up because it happens to be on disk.
RC_DIR := vendor/rcheevos
RC_SRC := \
  $(RC_DIR)/src/rc_compat.c $(RC_DIR)/src/rc_util.c $(RC_DIR)/src/rc_version.c \
  $(RC_DIR)/src/rhash/md5.c \
  $(RC_DIR)/src/rcheevos/alloc.c $(RC_DIR)/src/rcheevos/condition.c \
  $(RC_DIR)/src/rcheevos/condset.c $(RC_DIR)/src/rcheevos/consoleinfo.c \
  $(RC_DIR)/src/rcheevos/format.c $(RC_DIR)/src/rcheevos/lboard.c \
  $(RC_DIR)/src/rcheevos/memref.c $(RC_DIR)/src/rcheevos/operand.c \
  $(RC_DIR)/src/rcheevos/rc_validate.c $(RC_DIR)/src/rcheevos/richpresence.c \
  $(RC_DIR)/src/rcheevos/runtime.c $(RC_DIR)/src/rcheevos/runtime_progress.c \
  $(RC_DIR)/src/rcheevos/trigger.c $(RC_DIR)/src/rcheevos/value.c
RC_OBJ := $(RC_SRC:%.c=$(BUILD)/%.o)

# Someone else's code, compiled on its own terms. -Wall -Wextra is a rule this
# project holds itself to; applying it to a dependency only produces noise that
# cannot be fixed here, because vendor/rcheevos/README.md forbids patching -
# a local fix there goes invisible at the next update.
#
# -DRC_DISABLE_LUA is not a preference: rich presence is the only thing that
# wants Lua, Diatom has no Lua, and upstream's own package sets the same define.
RC_CFLAGS := -std=gnu11 -O2 -MMD -MP -DRC_DISABLE_LUA \
             -I$(RC_DIR)/include -I$(RC_DIR)/src
$(RC_OBJ): CFLAGS := $(RC_CFLAGS)

# lz4 (vendor/lz4/README.md): the rewind ring's compressor. Same terms as
# rcheevos above - compiled on its own flags, never patched.
LZ4_DIR := vendor/lz4
LZ4_OBJ := $(BUILD)/$(LZ4_DIR)/lz4.o
$(LZ4_OBJ): CFLAGS := -std=gnu11 -O2 -MMD -MP

# stb_image_write (vendor/stb/README.md): the screenshot hotkey's PNG encoder.
# Same terms - its own flags, the header never patched.
STB_DIR := vendor/stb
STB_OBJ := $(BUILD)/$(STB_DIR)/stb_image_write.o
# stb_image: the Flip's bezel images (ADR-9002), and lookshot's frames. Only
# the Flip links it.
STB_IMG_OBJ := $(BUILD)/$(STB_DIR)/stb_image.o
$(STB_OBJ) $(STB_IMG_OBJ): CFLAGS := -std=gnu11 -O2 -MMD -MP -I$(STB_DIR)
ifeq ($(PORT),miyoo)
  STB_OBJ += $(STB_IMG_OBJ)
endif

ifeq ($(PORT),desktop)
  # sdl2-config ships with SDL2 itself; pkg-config is a separate install and is
  # not always present. Prefer the one that comes with the dependency.
  SDL_CFLAGS := $(shell sdl2-config --cflags 2>/dev/null || pkg-config --cflags sdl2 2>/dev/null)
  SDL_LIBS   := $(shell sdl2-config --libs   2>/dev/null || pkg-config --libs   sdl2 2>/dev/null)
  ifeq ($(strip $(SDL_LIBS)),)
    $(error SDL2 not found: install it, or put sdl2-config/pkg-config on PATH)
  endif
  CFLAGS  += $(SDL_CFLAGS)
  LDFLAGS += $(SDL_LIBS) -lm
  # dlopen lives in libc on macOS and on modern glibc; -ldl is harmless where
  # it exists and absent where it does not.
  ifeq ($(shell uname -s),Linux)
    LDFLAGS += -ldl -lpthread
  endif
endif

ifeq ($(PORT),h700)
  # The SDL2 TortOS ships on the card, built from source with its mali
  # driver and gamepad patch: TortOS mk/fetch-h700-sysroot.sh, which
  # tools/fetch-h700-sysroot.sh runs into sysroot/h700.
  CROSS   ?= aarch64-linux-gnu-
  CC       = $(CROSS)gcc
  SYSROOT ?= sysroot/h700
  ifeq ($(wildcard $(SYSROOT)/usr/lib/libSDL2.so),)
    $(error h700 sysroot missing: run tools/fetch-h700-sysroot.sh)
  endif
  CFLAGS  += -I$(SYSROOT)/usr/include/SDL2 -D_REENTRANT
  # Resident cores: 32 on every premapping port (TortOS plorpos-881.6). The
  # cards reached 17 (gambatte + armgba defaults, PokeDaisy GBA/GBC/DS): the
  # 17th was refused, and its games fell back to a one-shot diatom - no
  # hotkeys, no autostop. An entry is a dlopen handle and a path; the mapped
  # pages are page cache.
  CFLAGS  += -DDIATOM_MAX_RESIDENT=32
  CFLAGS  += -DDIATOM_REWIND_BUDGET_BYTES='(128u * 1024 * 1024)' \
             -DDIATOM_REWIND_CAPTURE_EVERY=0 -DDIATOM_REWIND_MAX_DEPTH=1800
  # The SP's panel runs at ~59.6 Hz, below most cores: play is paced by the
  # panel (every frame shown, ~0.8% slow) - diatom_port_pace.
  CFLAGS  += -DDIATOM_PORT_PACED
  # A heavy scene (DS 3D) can need core + 6 ms blit > the panel's 16.8 ms: skip
  # the blit then (main.c, TortOS plorpos-reo.21.7).
  CFLAGS  += -DDIATOM_PORT_FRAMESKIP
  LDFLAGS += -L$(SYSROOT)/usr/lib -Wl,-rpath-link,$(SYSROOT)/usr/lib
  LDFLAGS += -lSDL2 -lm -ldl -lpthread
endif
ifeq ($(PORT),miyoo)
  # Miyoo Mini Flip (TortOS plorpos-f1p): 32-bit ARM, glibc 2.28, 128 MB, no
  # GPU. Built in TortOS's miyoo-toolchain image (Debian buster armhf). No SDL:
  # fb0 and MI_AO directly (port/miyoo.c). Resident cores and rewind are cut to
  # what 101 MB shared with the launcher and Muse allows - G2 measures it.
  CROSS   ?= arm-linux-gnueabihf-
  CC       = $(CROSS)gcc
  CFLAGS  += -marm -mcpu=cortex-a7 -mfpu=neon-vfpv4 -mfloat-abi=hard
  CFLAGS  += -DDIATOM_MAX_RESIDENT=16 -DDIATOM_NO_PREMAP
  # plorpos-f1p.96: a locked frame with no new picture waits for a vsync in the port, not in a sleep.
  CFLAGS  += -DDIATOM_PORT_DUPE_VSYNC
  # plorpos-f1p.45: re-exec the resident between games when it retains more
  # than this much anon (core .bss that malloc_trim cannot return).
  CFLAGS  += -DDIATOM_RECYCLE_ANON_KB=4096
  # plorpos-f1p.45: no rewind for a core whose state is bigger than this (PS1).
  CFLAGS  += -DDIATOM_REWIND_MAX_STATE_BYTES='(2u * 1024 * 1024)'
  CFLAGS  += -DDIATOM_REWIND_BUDGET_BYTES='(8u * 1024 * 1024)'
  # Rewind starts OFF, as on every other port: the launcher's rewindspeed
  # defaults to 0 but its SETREWINDSPEED follows RUN and did not always win, so
  # PS1 ran with a 15-frame capture, +27 MB, and was OOM-killed after a big
  # shelf browse (plorpos-f1p.40).
  CFLAGS  += -DDIATOM_REWIND_CAPTURE_EVERY=0
  # Tell a core its frame is late (and skip the blit) when the loop is more
  # than 14 ms behind: snes9x2010's frameskip=auto reads that signal, so Star
  # Fox's Super FX scenes drop draws without touching emulation timing
  # (plorpos-f1p.28). Measured on the Flip: 8 ms skipped 6% of Donkey Kong
  # Country's draws although it held speed; 14 ms skips none there and still
  # holds Star Fox at 60.09 fps (4% of draws skipped).
  CFLAGS  += -DDIATOM_PORT_FRAMESKIP -DDIATOM_FRAMESKIP_DEFAULT_MS=14.0
  # Vertical arcade games: turn the frame when the core asks (SET_ROTATION), plorpos-f1p.33.
  CFLAGS  += -DDIATOM_PORT_SOFTROTATE
  LDFLAGS += -lm -ldl -lpthread
endif
ifneq ($(filter brick zero40 zero28,$(PORT)),)
  # The MagicX boards on oakMOSS: same A133P, GE8300, disp2 fbdev and TrimUI
  # SDL2 (oakMOSS ships it in /usr/magicx/lib); the pad, the sticks and the
  # panel differ (port/brick.c).
  ifeq ($(PORT),zero40)
    CFLAGS += -DDIATOM_PORT_OAKMOSS -DDIATOM_PORT_ZERO40
  endif
  ifeq ($(PORT),zero28)
    CFLAGS += -DDIATOM_PORT_OAKMOSS -DDIATOM_PORT_ZERO28
  endif
  # TrimUI Brick (TG3040) - ADR-0012. Stock Debian cross-compiler; SDL2 is the
  # device's own library plus version-matched upstream headers, assembled into
  # sysroot/brick by tools/fetch-brick-sysroot.sh and never committed.
  # Its GL swap waits for vsync and its blit is ~2 ms: in FF only frames the
  # panel can show are drawn and presented (main.c DIATOM_FF_SHOW_US).
  CFLAGS  += -DDIATOM_PORT_FF_SKIP
  # A busy frame can miss its deadline by the 5 ms blit; skip the blit then
  # (main.c, TortOS plorpos-reo.21). Only measured on this port.
  CFLAGS  += -DDIATOM_PORT_FRAMESKIP
  CROSS   ?= aarch64-linux-gnu-
  CC       = $(CROSS)gcc
  SYSROOT ?= sysroot/brick
  ifeq ($(wildcard $(SYSROOT)/usr/trimui/lib/libSDL2.so),)
    $(error brick sysroot missing: run tools/fetch-brick-sysroot.sh)
  endif
  CFLAGS  += -I$(SYSROOT)/usr/include/SDL2 -D_REENTRANT
  # Resident cores: 16, as on the GKD. Since plorpos-reo the Brick ships all
  # nine cores, and the ninth was refused at 8 (plorpos-gkd.83.12).
  CFLAGS  += -DDIATOM_MAX_RESIDENT=32
  # Rewind as on the GKD - a snapshot every 5 frames, 1800 entries, ~30 s of
  # hold - on half its budget (plorpos-gkd.38). 128 MiB against ~600 MB free
  # in a game; only PlayStation (~110 KB a delta) reaches it, at ~1160
  # entries, ~19 s. The ring is freed at the end of every game.
  CFLAGS  += -DDIATOM_REWIND_BUDGET_BYTES='(128u * 1024 * 1024)' \
             -DDIATOM_REWIND_CAPTURE_EVERY=0 -DDIATOM_REWIND_MAX_DEPTH=1800
  LDFLAGS += -L$(SYSROOT)/usr/trimui/lib -Wl,-rpath-link,$(SYSROOT)/usr/trimui/lib
  # Explicit -ldl/-lpthread: the toolchain's glibc 2.31 predates their merge
  # into libc proper (2.34).
  LDFLAGS += -lSDL2 -lm -ldl -lpthread
endif

ifeq ($(PORT),gkd)
  # GKD 350H Ultra on vendor ROCKNIX. Same toolchain as the Brick (its glibc
  # 2.31 is the floor; the device runs 2.40); SDL2 2.32.6 from the device via
  # tools/fetch-gkd-sysroot.sh. Built with tools/brick-make.sh, PORT=gkd.
  CROSS   ?= aarch64-linux-gnu-
  CC       = $(CROSS)gcc
  SYSROOT ?= sysroot/gkd
  ifeq ($(wildcard $(SYSROOT)/usr/lib/libSDL2.so),)
    $(error gkd sysroot missing: run tools/fetch-gkd-sysroot.sh)
  endif
  CFLAGS  += -I$(SYSROOT)/usr/include/SDL2 -D_REENTRANT
  # Rewind (ADR-0034, revisited): 256 MiB of compressed history against
  # ~1.5 GB free in a game (plorpos-gkd.38), a snapshot every 5 frames so
  # rewind plays at 5x. Since LZ4 (plorpos-gkd.59) the 1800-entry cap binds
  # first for every system: ~30 s of hold, ~150 s of play. PlayStation comes
  # closest to the budget (~180 MB at the cap, measured in flight). The build
  # default is off (plorpos-3yv.93): the launcher's SETREWINDSPEED turns it on
  # per run (5 = 5x), and a one-shot run (a PortMaster port) has no rewind.
  CFLAGS  += -DDIATOM_REWIND_BUDGET_BYTES='(256u * 1024 * 1024)' \
             -DDIATOM_REWIND_CAPTURE_EVERY=0 -DDIATOM_REWIND_MAX_DEPTH=1800
  # Resident cores: 16, not the Brick's 8. The GKD has nine cores today and
  # PICO-8's fake08 was the one refused at 8 (plorpos-gkd.50.2). Each stays
  # mapped once played; FBNeo, the largest, is ~38 MB against ~1.5 GB free.
  CFLAGS  += -DDIATOM_MAX_RESIDENT=32
  LDFLAGS += -L$(SYSROOT)/usr/lib -Wl,-rpath-link,$(SYSROOT)/usr/lib
  # The device's libSDL2 was built against glibc 2.40 and references 2.34+
  # symbols (dlerror@GLIBC_2.34) that this toolchain's 2.31 cannot resolve.
  # Those are SDL's own needs, met by the device at runtime; diatom's own
  # references are still checked against 2.31.
  LDFLAGS += -Wl,--allow-shlib-undefined
  LDFLAGS += -lSDL2 -lm -ldl -lpthread
endif

ifeq ($(PORT),rgds)
  # Anbernic RG DS (RK3566-class, 4x A55, 3 GB) on ROCKNIX (TortOS
  # plorpos-rgds): port/gkd.c built with DIATOM_PORT_RGDS, against the RG DS's
  # own SDL2 (TortOS mk/fetch-rgds-sysroot.sh, copied to sysroot/rgds). The
  # GKD's budgets: ~2.5 GB free idle.
  CROSS   ?= aarch64-linux-gnu-
  CC       = $(CROSS)gcc
  SYSROOT ?= sysroot/rgds
  ifeq ($(wildcard $(SYSROOT)/usr/lib/libSDL2.so),)
    $(error rgds sysroot missing: copy TortOS's sysroot-rgds/usr to sysroot/rgds/usr)
  endif
  CFLAGS  += -I$(SYSROOT)/usr/include/SDL2 -D_REENTRANT -DDIATOM_PORT_RGDS
  CFLAGS  += -DDIATOM_REWIND_BUDGET_BYTES='(256u * 1024 * 1024)' \
             -DDIATOM_REWIND_CAPTURE_EVERY=0 -DDIATOM_REWIND_MAX_DEPTH=1800
  CFLAGS  += -DDIATOM_MAX_RESIDENT=32
  LDFLAGS += -L$(SYSROOT)/usr/lib -Wl,-rpath-link,$(SYSROOT)/usr/lib
  LDFLAGS += -Wl,--allow-shlib-undefined
  LDFLAGS += -lSDL2 -lm -ldl -lpthread
endif

ifeq ($(PORT),rotate)
  # Anbernic RG Rotate (Unisoc T618, 2x A75 + 6x A55, 2.3 GB) on Armbian
  # trixie: port/gkd.c built with DIATOM_PORT_ROTATE, against trixie's own
  # SDL2 (tools/fetch-rotate-sysroot.sh). Same toolchain as the Brick.
  CROSS   ?= aarch64-linux-gnu-
  CC       = $(CROSS)gcc
  SYSROOT ?= sysroot/rotate
  ifeq ($(wildcard $(SYSROOT)/usr/lib/libSDL2.so),)
    $(error rotate sysroot missing: run tools/fetch-rotate-sysroot.sh)
  endif
  CFLAGS  += -I$(SYSROOT)/usr/include/SDL2 -idirafter $(SYSROOT)/usr/include -D_REENTRANT
  CFLAGS  += -DDIATOM_PORT_ROTATE
  # The GKD's budgets: ~2 GB free idle (sway and PipeWire included).
  CFLAGS  += -DDIATOM_REWIND_BUDGET_BYTES='(256u * 1024 * 1024)' \
             -DDIATOM_REWIND_CAPTURE_EVERY=0 -DDIATOM_REWIND_MAX_DEPTH=1800
  CFLAGS  += -DDIATOM_MAX_RESIDENT=32
  LDFLAGS += -L$(SYSROOT)/usr/lib -Wl,-rpath-link,$(SYSROOT)/usr/lib
  LDFLAGS += -Wl,--allow-shlib-undefined
  LDFLAGS += -lSDL2 -lm -ldl -lpthread
  LDFLAGS += -lasound   # the mic thread, through PipeWire's ALSA plugin
endif

# Sanitizers for the host tests, where the host has their runtimes: a machine
# without libasan/libubsan/libtsan (Fedora ships them as separate packages)
# links nothing at all, and `make check` stopped at the first test. There the
# tests build and run unsanitized, and `make check` says so.
SAN_AU := $(shell echo 'int main(void){return 0;}' | cc -x c -fsanitize=address,undefined -o /dev/null - 2>/dev/null && echo -fsanitize=address,undefined)
SAN_T  := $(shell echo 'int main(void){return 0;}' | cc -x c -fsanitize=thread -o /dev/null - 2>/dev/null && echo -fsanitize=thread)
$(if $(findstring check,$(MAKECMDGOALS)),$(if $(and $(SAN_AU),$(SAN_T)),,$(info note: host lacks sanitizer runtime(s); tests that use them run unsanitized)))

.PHONY: all clean check check-seam check-proto check-port check-register check-register-diff \
        check-corefacts check-cheevos stub run-stub tools probes hooks

all: $(BIN)

# BELOW `all`, not above it: the first target in a makefile is the default
# goal, and putting this at the top quietly made `make` mean `make hooks`.
# It runs git, which the build container has no copy of, so the device build
# failed with "git: No such file or directory" and nothing pointed at why.
#
# A worktree is a checkout of TRACKED files of TRACKED files, so CLAUDE.md stays behind in the
# main tree and a worktree session starts without the working agreement at all.
# git runs post-checkout after `git worktree add`, and hooks come from the
# shared common dir, so this is a one-time install per clone.
hooks:
	git config core.hooksPath tools/hooks
	@echo "hooks: post-checkout will copy CLAUDE.md into new worktrees"


# Measurement instruments (tools/). Not part of the frontend, never linked into
# it, and deliberately not built by `all`. Cores and ROMs are supplied locally;
# see tools/README.md.
TOOLS_DIR := $(BUILD)/tools
TOOLS     := $(TOOLS_DIR)/envlog $(TOOLS_DIR)/rssprobe $(TOOLS_DIR)/resampleprobe
TOOL_CFLAGS := -std=gnu11 -Wall -Wextra -Wno-unused-parameter -O1 -Isrc -I$(TOOLS_DIR)

tools: $(TOOLS)

$(TOOLS_DIR)/env_names.h: src/libretro.h tools/gen_env_names.py
	@mkdir -p $(TOOLS_DIR)
	python3 tools/gen_env_names.py src/libretro.h > $@

$(TOOLS_DIR)/envlog: tools/envlog.c $(TOOLS_DIR)/env_names.h
	@mkdir -p $(TOOLS_DIR)
	$(CC) $(TOOL_CFLAGS) -o $@ $< $(TOOL_LDFLAGS)

$(TOOLS_DIR)/resampleprobe: tools/resampleprobe.c src/audio.c
	@mkdir -p $(TOOLS_DIR)
	$(CC) $(TOOL_CFLAGS) -Iinclude -o $@ $^ -lm $(TOOL_LDFLAGS)

$(TOOLS_DIR)/rssprobe: tools/rssprobe.c
	@mkdir -p $(TOOLS_DIR)
	$(CC) $(TOOL_CFLAGS) -o $@ $< $(TOOL_LDFLAGS)

ifeq ($(shell uname -s),Linux)
  TOOL_LDFLAGS += -ldl
endif

# Device probes. Every number they produce is cited by an ADR, which is exactly
# why they are versioned rather than left in a temp directory: an unverifiable
# measurement is the drift this project exists to avoid (practice 7).
#
# They only build for PORT=brick - they use linux/fb.h, the device's SDL2, or
# both, and their results only mean anything on the hardware they measure.
#
#   tools/brick-make.sh probes
PROBE_SRC := savprobe wprobe sigprobe pantest holdfb warmprobe protodrive blitprobe
PROBES    := $(addprefix $(TOOLS_DIR)/,$(PROBE_SRC)) $(TOOLS_DIR)/eglpresent \
             $(TOOLS_DIR)/btaudio $(TOOLS_DIR)/coreprobe

probes: $(PROBES)

# What each shader costs on the GPU (plorpos-gkd.72.1). Desktop or GKD:
#   tools/brick-make.sh PORT=gkd shaderbench
.PHONY: shaderbench
shaderbench: $(TOOLS_DIR)/shaderbench

$(TOOLS_DIR)/shaderbench: tools/shaderbench.c port/gkd_gl.c port/gkd_gl.h
	@mkdir -p $(TOOLS_DIR)
	$(CC) $(TOOL_CFLAGS) -Iinclude -Iport $(filter -I% -D_%,$(CFLAGS)) -o $@ \
		tools/shaderbench.c port/gkd_gl.c $(LDFLAGS)

# What the Flip's CPU scaling costs a frame (ADR-9001). Host or Flip:
#   make scalebench
#   docker run --rm -v "$$PWD:/work" -w /work miyoo-toolchain make PORT=miyoo scalebench
# Static on the Flip, so the binary copied to the device needs nothing else.
# -O2 and the port's -m flags, as diatom itself is built.
.PHONY: scalebench
scalebench: $(TOOLS_DIR)/scalebench

$(TOOLS_DIR)/scalebench: tools/scalebench.c port/miyoo_scale.c port/miyoo_scale.h src/scale.c
	@mkdir -p $(TOOLS_DIR)
	$(CC) -std=gnu11 -Wall -Wextra -Wno-unused-parameter -O2 $(filter -m%,$(CFLAGS)) -Iinclude -Isrc -Iport \
		-o $@ tools/scalebench.c port/miyoo_scale.c src/scale.c -lm $(if $(filter miyoo,$(PORT)),-static)

# The page the Flip's Look draws (ADR-9002) for a frame, as an upright PNG, to
# compare against mock-ups. Host:
#   make lookshot
#   build/desktop/tools/lookshot FRAME.png LOOK WxH+X+Y OUT.png [BEZEL.png]
.PHONY: lookshot
lookshot: $(TOOLS_DIR)/lookshot

$(TOOLS_DIR)/lookshot: tools/lookshot.c port/miyoo_look.c port/miyoo_look.h $(STB_OBJ) $(STB_IMG_OBJ)
	@mkdir -p $(TOOLS_DIR)
	$(CC) -std=gnu11 -Wall -Wextra -Wno-unused-parameter -O2 -Iinclude -Iport -I$(STB_DIR) \
		-o $@ tools/lookshot.c port/miyoo_look.c $(sort $(STB_OBJ) $(STB_IMG_OBJ)) -lm

# fbdev <-> EGL window, in one process, back and forth (plorpos-reo.4.1):
#   tools/brick-make.sh glswitch
.PHONY: glswitch
glswitch: $(TOOLS_DIR)/glswitch

$(TOOLS_DIR)/glswitch: tools/glswitch.c port/gkd_gl.c port/gkd_gl.h
	@mkdir -p $(TOOLS_DIR)
	$(CC) $(TOOL_CFLAGS) -Iinclude -Iport $(filter -I% -D_%,$(CFLAGS)) -o $@ \
		tools/glswitch.c port/gkd_gl.c $(LDFLAGS)

$(TOOLS_DIR)/savprobe: tools/savprobe.c
	@mkdir -p $(TOOLS_DIR)
	$(CC) $(TOOL_CFLAGS) -o $@ $< $(TOOL_LDFLAGS)

# Needs libdl: the whole point is dlopen.
$(TOOLS_DIR)/coreprobe: tools/coreprobe.c
	@mkdir -p $(TOOLS_DIR)
	$(CC) $(TOOL_CFLAGS) -o $@ $< -ldl

$(TOOLS_DIR)/%: tools/%.c
	@mkdir -p $(TOOLS_DIR)
	$(CC) $(TOOL_CFLAGS) -o $@ $<

$(TOOLS_DIR)/eglpresent: tools/eglpresent.c
	@mkdir -p $(TOOLS_DIR)
	$(CC) $(TOOL_CFLAGS) $(CFLAGS) -o $@ $< $(LDFLAGS)

# Does SDL's audio path drive a named ALSA sink on this device? The frontend
# opens a bluealsa PCM cleanly and it then carries nothing, while aplay to the
# same device works - so this is the smallest thing that separates SDL from the
# sink. It also times the close, which is where the frame loop hung.
$(TOOLS_DIR)/btaudio: tools/btaudio.c
	@mkdir -p $(TOOLS_DIR)
	$(CC) $(TOOL_CFLAGS) $(CFLAGS) -o $@ $< $(LDFLAGS)

# A libretro core that is not an emulator, so Diatom can be exercised end to end
# with no third-party binary present. See test/stubcore.c.
STUB := $(BUILD)/stubcore.so

stub: $(STUB)

$(STUB): test/stubcore.c
	@mkdir -p $(BUILD)
	$(CC) -std=gnu11 -Wall -Wextra -Wno-unused-parameter -O2 -Isrc \
	      -shared -fPIC -o $@ $< -lm

run-stub: $(BIN) $(STUB)
	./$(BIN) --core $(STUB)

$(BIN): $(OBJ) $(RC_OBJ) $(LZ4_OBJ) $(STB_OBJ)
	@mkdir -p $(BUILD)
	$(CC) -o $@ $(OBJ) $(RC_OBJ) $(LZ4_OBJ) $(STB_OBJ) $(LDFLAGS)

$(BUILD)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c -o $@ $<

# The seam test from ADR-0007, mechanized. A port that includes libretro.h can
# no longer be built without a core, which destroys the reason the desktop
# backend exists. Cheap to check, so check it.
# Two mechanical checks, both guarding a rule that decays the moment nothing
# fails when it is broken. check-seam has held since day one for exactly that
# reason; the register drifted 418 -> 992 lines in three days because nothing
# ever complained.
check: check-seam check-register check-corefacts check-rates check-cheevos check-proto check-port check-stateplane check-rewind check-stylus check-dslayout check-options check-flipscale check-fliplook

# Does a RetroAchievements address reach the byte it names? Offline, needs no
# core and no ROM, and links only cheevos.c plus the vendored runtime - so it
# belongs in `check` rather than beside the conformance suite. It is also the
# only thing that fails if the vendored library is updated and the mapping
# stops agreeing with it.
CHEEVOS_TEST := $(BUILD)/cheevos-test

check-cheevos: $(CHEEVOS_TEST)
	@./$(CHEEVOS_TEST)

$(CHEEVOS_TEST): test/cheevos_test.c src/cheevos.c $(RC_OBJ)
	@mkdir -p $(BUILD)
	$(CC) -std=gnu11 -Wall -Wextra -Wno-unused-parameter -O2 \
	      -Iinclude -Isrc -I$(RC_DIR)/include -DRC_DISABLE_LUA \
	      -o $@ test/cheevos_test.c src/cheevos.c $(RC_OBJ) -lm

# The rewind ring against a fake core (plorpos-gkd.59): every restore checked
# byte for byte. Built twice - the worker thread is half of what is tested, so
# TSan, plus ASan/UBSan for the ring arithmetic. A small ring, so the budget
# and the entry cap are both reachable in a few hundred 4 KiB captures. Uses
# the host compiler whatever PORT is: it is a desktop check, like the others.
REWIND_TEST_FLAGS := -std=gnu11 -Wall -Wextra -Wno-unused-parameter -O1 -g \
  -Iinclude -Isrc -I$(LZ4_DIR) -DDIATOM_REWIND_BUDGET_BYTES='(64u * 1024)' \
  -DDIATOM_REWIND_MAX_DEPTH=40 -DDIATOM_REWIND_TEST_HOOK=rewind_test_hook
REWIND_TEST_SRC := test/rewind_test.c src/rewind.c $(LZ4_DIR)/lz4.c

check-rewind: $(BUILD)/rewind-test-asan $(BUILD)/rewind-test-tsan
	@./$(BUILD)/rewind-test-asan
	@TSAN_OPTIONS=halt_on_error=1 ./$(BUILD)/rewind-test-tsan

$(BUILD)/rewind-test-asan: $(REWIND_TEST_SRC) src/rewind.h
	@mkdir -p $(BUILD)
	cc $(REWIND_TEST_FLAGS) $(SAN_AU) -fno-sanitize-recover=all \
	   -o $@ $(REWIND_TEST_SRC) -lpthread

$(BUILD)/rewind-test-tsan: $(REWIND_TEST_SRC) src/rewind.h
	@mkdir -p $(BUILD)
	cc $(REWIND_TEST_FLAGS) $(SAN_T) -o $@ $(REWIND_TEST_SRC) -lpthread
.PHONY: check-rewind

# One option table per core the registry can hold, at the ports' 16
# (plorpos-a1r). Host compiler.
check-options: $(BUILD)/options-test
	@./$(BUILD)/options-test

$(BUILD)/options-test: test/options_test.c src/options.c src/diatom.h
	@mkdir -p $(BUILD)
	cc -std=gnu11 -Wall -Wextra -O1 -g -Iinclude -Isrc $(SAN_AU) \
	   -fno-sanitize-recover=all -DDIATOM_MAX_RESIDENT=16 -o $@ test/options_test.c src/options.c
.PHONY: check-options

# Turbo Assign's decisions (ADR-0045), on a fake clock. Host compiler.

# Stylus Mode's cursor (TortOS plorpos-reo.21), on a fake clock. Host compiler.
check-stylus: $(BUILD)/stylus-test
	@./$(BUILD)/stylus-test

$(BUILD)/stylus-test: test/stylus_test.c src/stylus.c src/stylus.h
	@mkdir -p $(BUILD)
	cc -std=gnu11 -Wall -Wextra -O1 -g -Isrc $(SAN_AU) \
	   -fno-sanitize-recover=all -o $@ test/stylus_test.c src/stylus.c
.PHONY: check-stylus

# The DS Focus layouts' rectangles (TortOS plorpos-reo.21). Host compiler.
check-dslayout: $(BUILD)/dslayout-test
	@./$(BUILD)/dslayout-test

$(BUILD)/dslayout-test: test/dslayout_test.c src/scale.c src/diatom.h
	@mkdir -p $(BUILD)
	cc -std=gnu11 -Wall -Wextra -O1 -g -Iinclude -Isrc $(SAN_AU) \
	   -fno-sanitize-recover=all -o $@ test/dslayout_test.c src/scale.c
.PHONY: check-dslayout

# The Flip's CPU scaler and Crisp's upscale (ADR-9001) against references
# written from their definitions, NEON against plain C where the host has
# NEON (arm64).
# Host compiler.
check-flipscale: $(BUILD)/flipscale-test
	@./$(BUILD)/flipscale-test

$(BUILD)/flipscale-test: test/flipscale_test.c port/miyoo_scale.c port/miyoo_scale.h src/scale.c src/diatom.h
	@mkdir -p $(BUILD)
	cc -std=gnu11 -Wall -Wextra -O1 -g -Iinclude -Isrc -Iport $(SAN_AU) \
	   -fno-sanitize-recover=all -o $@ test/flipscale_test.c port/miyoo_scale.c src/scale.c -lm
.PHONY: check-flipscale

# The Flip's Look renderers and bezel (ADR-9002) against per-pixel references
# written from their definitions. Host compiler.
check-fliplook: $(BUILD)/fliplook-test
	@./$(BUILD)/fliplook-test

# stb for the test: under the sanitizers, as hostile files are decoded, and on
# stb's own terms otherwise.
FLIPLOOK_STB := $(BUILD)/fliplook-stb_image.o $(BUILD)/fliplook-stb_image_write.o
$(FLIPLOOK_STB): $(BUILD)/fliplook-%.o: $(STB_DIR)/%.c $(STB_DIR)/%.h
	@mkdir -p $(@D)
	cc -std=gnu11 -O1 -g -I$(STB_DIR) $(SAN_AU) -fno-sanitize-recover=all -c -o $@ $<

$(BUILD)/fliplook-test: test/fliplook_test.c port/miyoo_look.c port/miyoo_look.h $(FLIPLOOK_STB)
	@mkdir -p $(BUILD)
	cc -std=gnu11 -Wall -Wextra -O1 -g -Iinclude -Isrc -Iport -I$(STB_DIR) $(SAN_AU) \
	   -fno-sanitize-recover=all -o $@ test/fliplook_test.c port/miyoo_look.c $(FLIPLOOK_STB) -lm
.PHONY: check-fliplook

# Deliberately NOT part of `check`. It needs a build and it runs in real time -
# Diatom paces to the core's frame rate, so 300 frames costs five seconds of
# wall clock and the suite costs about twenty. `check` is what runs before every
# commit and it stays instant and offline; this is what runs before a release or
# after touching the frame loop, and it is named in README so it does not
# quietly stop being run.
conform-check: $(BIN)
	@python3 test/conform.py
.PHONY: conform-check check-stateplane

# The state plane is a promise to a launcher in ANOTHER repository, and no
# compiler here can see it: a verb can be in the enum, parsed and dispatched and
# still never reach a socket. So this one speaks the protocol.
#
# It is in `check` despite starting a process, because it costs about a second
# and needs no core, no ROM and no network - and it SKIPS rather than builds
# when build/desktop/diatom is absent, so `check` keeps its promise of being
# instant and offline for someone who has not built yet. A binary that IS
# there is brought up to date first: one left over from another branch failed
# this check for code the branch never had (plorpos-gkd.60).
check-proto: $(wildcard $(BIN))
	@python3 test/proto.py

# ADR-0020's state plane, end to end against the stub core. On the same terms
# as check-proto: a second of wall time, no core, no ROM, no network.
#
# IT WAS NOT IN `check` UNTIL 2026-09-17, and the cost of that showed the day it
# was added: it had been asserting `proto=3` since the audio state bumped the
# number to 4, and nothing noticed because nothing ran it. A test outside the
# suite is a test that rots while looking like coverage. It drives the stub
# core, so it builds it: nothing else in `check` does.
check-stateplane: $(BIN) $(STUB)
	@python3 test/stateplane.py

# The port's audio contract: falls back, is idempotent, and ALWAYS returns.
# The last one is the reason this exists - a close that joins a stuck audio
# thread is a hang, not a wrong answer, so the test arms an alarm and lets the
# timeout be the failure. Driven against port/desktop.c with SDL's dummy
# drivers: no device, no display, no sound. Also the clock arithmetic both
# ports share, which is the one piece of the Brick's port this can reach.
PORT_TEST := $(BUILD)/port-test

check-port: $(PORT_TEST)
	@./$(PORT_TEST)

$(PORT_TEST): test/port_test.c port/desktop.c port/port_clock.h include/diatom_port.h
	@mkdir -p $(BUILD)
	$(CC) -std=gnu11 -Wall -Wextra -Wno-unused-parameter -O1 -g \
	      -Iinclude -Isrc -Iport -o $@ test/port_test.c port/desktop.c \
	      $(SDL_CFLAGS) $(SDL_LIBS)

check-register:
	@python3 tools/check-register.py

# The offline half: does core-facts.md still describe the cores we ship? The
# real proof re-measures on hardware - tools/corefacts.sh --check - but that
# needs the device and the user's ROMs, so it cannot run on every build.
check-corefacts:
	@python3 tools/check-corefacts.py

# core-facts.md is generated so rates are not recalled from memory. This is what
# makes that true of the rest of the tree: a spike table once had Game Boy at
# 32768 Hz, a rate no pinned core produces, and the hardest ratio in the matrix
# went untested because of it.
check-rates:
	@python3 tools/check-rates.py

# Use in a commit hook or by hand before committing: enforces that a resolution
# REPLACES the question it answers rather than being appended below it, which
# is the habit that broke the register.
check-register-diff:
	@python3 tools/check-register.py --diff

check-seam:
	@if grep -nE '^[[:space:]]*#[[:space:]]*include.*libretro\.h' \
	        port/*.c include/*.h 2>/dev/null; then \
		echo "FAIL: a port or the port header includes libretro.h (ADR-0007)"; \
		exit 1; \
	else \
		echo "ok: no port includes libretro.h"; \
	fi
	@# ADR-0025 made rcheevos a second thing on the frontend's side of the
	@# seam, and named this as the check to look at. A port reaching for it
	@# would be reaching past the frontend for the core's memory.
	@if grep -nE '^[[:space:]]*#[[:space:]]*include.*(rc_|rcheevos|rhash)' \
	        port/*.c include/*.h 2>/dev/null; then \
		echo "FAIL: a port or the port header includes rcheevos (ADR-0025)"; \
		exit 1; \
	else \
		echo "ok: no port includes rcheevos"; \
	fi

clean:
	rm -rf build

# The conformance build: identical to $(BIN) but with its own allocations
# counted. Separate target rather than a flag, so nothing test-shaped is linked
# into what ships. --wrap is a GNU ld feature; Apple's ld64 has no equivalent,
# which makes this a Linux and device check. That is the platform the memory
# thesis is actually about.
$(TOOLS_DIR)/allocwatch.o: tools/allocwatch.c
	@mkdir -p $(TOOLS_DIR)
	$(CC) $(CFLAGS) -c -o $@ $<

$(CONFORM): $(OBJ) $(RC_OBJ) $(LZ4_OBJ) $(STB_OBJ) $(TOOLS_DIR)/allocwatch.o
	$(CC) -o $@ $^ $(LDFLAGS) \
	  -Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc -Wl,--wrap=free

conform: $(CONFORM)
.PHONY: conform

# The device half of the same suite: allocation counts and the RSS budget, on
# the hardware §11's thesis is actually about. Needs a Brick over adb.
conform-device:
	@tools/conform-device.sh
.PHONY: conform-device

# At the END, after `all:` is established: an included .d file's first rule
# would otherwise become the default goal, and `make` would silently build one
# object and stop - which it did, on 2026-08-26, and looked exactly like the
# docker mtime staleness it was added to prevent.
-include $(OBJ:.o=.d) $(RC_OBJ:.o=.d) $(LZ4_OBJ:.o=.d) $(STB_OBJ:.o=.d) $(STB_IMG_OBJ:.o=.d)

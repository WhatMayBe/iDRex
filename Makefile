CC       := clang
CFLAGS   ?= -O2 -Wall -Wextra -Wno-deprecated-declarations
LDFLAGS  ?=
LIBS     := -lm -lz -lpthread

OBJDIR         := build
DOOM_DIR       := third_party/doomgeneric/doomgeneric
PREFIX         ?= $(HOME)/.local
BINDIR         := $(PREFIX)/bin
DATADIR        := $(PREFIX)/share/idrex
REX_CONFIG_DIR ?= $(HOME)/.config/rex

IDREX_CPPFLAGS = -D_DEFAULT_SOURCE -DDOOMGENERIC_RESX=320 -DDOOMGENERIC_RESY=200 \
                 -Isrc -I$(OBJDIR)/src -I$(DOOM_DIR)

COMMON_SRCS  := src/rex_tty.c src/kitty_gfx.c src/kitty_input.c src/rex_status.c src/video_rate.c
COMMON_OBJS  := $(patsubst src/%.c,$(OBJDIR)/src/%.o,$(COMMON_SRCS))
BENCH_OBJ    := $(OBJDIR)/src/rex_gfx_bench.o
DOOM_REX_OBJ := $(addprefix $(OBJDIR)/src/,doomgeneric_rex.o rex_wad.o rex_saves.o \
                                          rex_sound.o rex_audio_srv.o)

# Non-SDL upstream doomgeneric sources (omitting doomgeneric_xlib.c).
DOOM_OBJS_NAMES := \
	dummy.o am_map.o doomdef.o doomstat.o dstrings.o d_event.o d_items.o \
	d_iwad.o d_loop.o d_main.o d_mode.o d_net.o f_finale.o f_wipe.o \
	g_game.o hu_lib.o hu_stuff.o info.o i_cdmus.o i_endoom.o i_joystick.o \
	i_scale.o i_system.o i_timer.o memio.o m_argv.o m_bbox.o \
	m_cheat.o m_config.o m_controls.o m_fixed.o m_menu.o m_misc.o \
	m_random.o p_ceilng.o p_doors.o p_enemy.o p_floor.o p_inter.o \
	p_lights.o p_map.o p_maputl.o p_mobj.o p_plats.o p_pspr.o p_saveg.o \
	p_setup.o p_sight.o p_spec.o p_switch.o p_telept.o p_tick.o p_user.o \
	r_bsp.o r_data.o r_draw.o r_main.o r_plane.o r_segs.o r_sky.o \
	r_things.o sha1.o sounds.o statdump.o st_lib.o st_stuff.o s_sound.o \
	tables.o v_video.o wi_stuff.o w_checksum.o w_file.o w_main.o w_wad.o \
	z_zone.o w_file_stdc.o i_input.o i_video.o doomgeneric.o

DOOM_OBJS := $(addprefix $(OBJDIR)/doom/,$(DOOM_OBJS_NAMES))

UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
AUDIO_CLIENT_TARGET := idrex_audio
AUDIO_CLIENT_OBJ    := $(OBJDIR)/src/idrex_audio.o
AUDIO_CLIENT_LIBS   := -framework AudioToolbox -framework AudioUnit -lpthread
else
AUDIO_CLIENT_TARGET :=
endif

SRC_OBJS := $(COMMON_OBJS) $(BENCH_OBJ) $(DOOM_REX_OBJ) $(AUDIO_CLIENT_OBJ) $(OBJDIR)/src/audio_playback.o
DEPS := $(SRC_OBJS:.o=.d) $(DOOM_OBJS:.o=.d)

.PHONY: all deps engine bundled-wads install check-install update uninstall clean

all: rex_gfx_bench idrex $(AUDIO_CLIENT_TARGET)

deps: engine bundled-wads

engine:
	@./scripts/fetch_deps.sh --engine-only

bundled-wads:
	@./scripts/fetch_deps.sh --wads-only

install: all bundled-wads
	install -d "$(BINDIR)" "$(DATADIR)/wads" "$(DATADIR)/pwads" "$(REX_CONFIG_DIR)"
	install -m 755 idrex rex_gfx_bench $(AUDIO_CLIENT_TARGET) "$(BINDIR)/"
	@./scripts/fetch_deps.sh --install-wads "$(DATADIR)"
	@./scripts/fetch_deps.sh --install-launcher "$(REX_CONFIG_DIR)"
	@echo ""
	@echo "[install] Installed idrex, rex_gfx_bench$(if $(AUDIO_CLIENT_TARGET), & $(AUDIO_CLIENT_TARGET),) to $(BINDIR)"
	@echo "[install] Installed WADs to $(DATADIR)/wads (drop custom PWADs in $(DATADIR)/pwads or wads)"
	@echo ""
	@echo "Enable in the Rex Command Palette once on the client"
	@echo '  cat rex/enable.lua >> "$(REX_CONFIG_DIR)/init.lua"'
	@echo "  rex config reload"
	@echo ""
	@echo "Then search 'iDRex: Play…' in Rex or run 'rex do idrex' (or just 'idrex')."

# Compare files without running anything from the installation being checked.
check-install: all
	@failed=0; \
	check_file() { \
		if ! cmp -s "$$1" "$$2"; then \
			echo "[check] Missing or different $$2" >&2; failed=1; \
		fi; \
	}; \
	for binary in idrex rex_gfx_bench $(AUDIO_CLIENT_TARGET); do \
		check_file "$$binary" "$(BINDIR)/$$binary"; \
	done; \
	check_file rex/idrex.lua "$(REX_CONFIG_DIR)/idrex.lua"; \
	exit $$failed
	@echo "[check] Installed binaries and launcher match this build"
	@./idrex --version

update:
	git pull --ff-only
	$(MAKE) install
	@if command -v rex >/dev/null 2>&1; then \
		rex config reload || echo "[update] Rex did not reload. Check your config and retry rex config reload." >&2; \
	fi

uninstall:
	rm -f "$(BINDIR)/idrex" "$(BINDIR)/rex_gfx_bench" "$(BINDIR)/idrex_audio"
	@./scripts/fetch_deps.sh --uninstall-launcher "$(REX_CONFIG_DIR)"
	@./scripts/fetch_deps.sh --uninstall-wads "$(DATADIR)"
	@rmdir "$(DATADIR)/wads" "$(DATADIR)/pwads" "$(DATADIR)" 2>/dev/null || true
	@echo "[uninstall] Removed binaries and unchanged managed WADs."

# Apple's GNU Make 3.81 sees one-second timestamps. Track each linked version
# separately so even a branch switch within a second rebuilds the entry point
# and relinks that binary. A partial build must not mark its siblings current.
BUILD_VERSION := $(shell ./scripts/build_version.sh)
ifeq ($(BUILD_VERSION),)
$(error Could not determine the iDRex version)
endif

.PHONY: FORCE
FORCE:
version_change = $(if $(filter $(BUILD_VERSION),$(shell cat "$(OBJDIR)/$(1).version" 2>/dev/null)),,FORCE)
$(BENCH_OBJ) $(OBJDIR)/src/doomgeneric_rex.o $(AUDIO_CLIENT_OBJ): IDREX_CPPFLAGS += -DIDREX_VERSION='"$(BUILD_VERSION)"'

define link_binary
	@echo "[link] $@"
	$(CC) $(CFLAGS) $(LDFLAGS) $(filter %.o,$^) -o $@ $(1)
	@printf '%s\n' '$(BUILD_VERSION)' > "$(OBJDIR)/$@.version"
endef

rex_gfx_bench $(BENCH_OBJ): $(call version_change,rex_gfx_bench)
rex_gfx_bench: $(COMMON_OBJS) $(BENCH_OBJ)
	$(call link_binary,$(LIBS))

idrex $(OBJDIR)/src/doomgeneric_rex.o: $(call version_change,idrex)
idrex: $(COMMON_OBJS) $(DOOM_REX_OBJ) $(DOOM_OBJS)
	$(call link_binary,$(LIBS))

ifeq ($(UNAME_S),Darwin)
idrex_audio $(AUDIO_CLIENT_OBJ): $(call version_change,idrex_audio)
idrex_audio: $(AUDIO_CLIENT_OBJ) $(OBJDIR)/src/audio_playback.o
	$(call link_binary,$(AUDIO_CLIENT_LIBS))
endif

# Keep the client editable as HTML and ship it inside the standalone server.
$(OBJDIR)/src/player.inc: web/player.html | $(OBJDIR)/src
	LC_ALL=C sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/^/"/' -e 's/$$/\\n"/' $< > $@.tmp
	mv $@.tmp $@

$(OBJDIR)/src/rex_audio_srv.o: $(OBJDIR)/src/player.inc
$(OBJDIR)/src/%.o: src/%.c | $(OBJDIR)/src
	@echo "[cc] $<"
	$(CC) $(CPPFLAGS) $(IDREX_CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

# A fresh checkout has neither sources nor headers. Tell make which files
# the shared fetch supplies before resolving the implicit object rules.
$(addprefix $(DOOM_DIR)/,$(DOOM_OBJS_NAMES:.o=.c)): | engine
	@test -f "$@"

$(COMMON_OBJS) $(BENCH_OBJ) $(DOOM_REX_OBJ): | engine

# Rebuild when the Makefile changes the object rules or symbol redirects.
$(DOOM_OBJS) $(SRC_OBJS): Makefile

# Only redirect the upstream call site or definition, respectively.
$(OBJDIR)/doom/d_main.o: DOOM_FLAGS += -DM_GetSaveGameDir=idrex_save_dir
$(OBJDIR)/doom/i_system.o: DOOM_FLAGS += -DI_Error=idrex_engine_error

# Patch only the build copy. A revision change that no longer matches must
# fail the build instead of silently dropping an integration hook.
PATCHED_OBJS := $(addprefix $(OBJDIR)/doom/,d_main.o g_game.o i_input.o m_menu.o s_sound.o)
$(OBJDIR)/doom/%.c: $(DOOM_DIR)/%.c src/patches/%.patch | $(OBJDIR)/doom
	patch -s -f -F 0 -r $@.rej -o $@.tmp $< < src/patches/$*.patch
	mv $@.tmp $@

define compile_doom
	@echo "[cc] $<"
	$(CC) $(CPPFLAGS) $(IDREX_CPPFLAGS) $(CFLAGS) $(DOOM_FLAGS) -MMD -MP -w -c $< -o $@
endef

$(PATCHED_OBJS): $(OBJDIR)/doom/%.o: $(OBJDIR)/doom/%.c
	$(compile_doom)

$(OBJDIR)/doom/%.o: $(DOOM_DIR)/%.c | $(OBJDIR)/doom
	$(compile_doom)

$(OBJDIR)/src $(OBJDIR)/doom:
	mkdir -p $@

clean:
	rm -rf $(OBJDIR) rex_gfx_bench idrex idrex_audio

.PHONY: test test-bundled test-maps release-check
$(OBJDIR)/test_core: tests/test_core.c $(OBJDIR)/src/kitty_input.o $(OBJDIR)/src/kitty_gfx.o \
                     $(OBJDIR)/src/video_rate.o $(OBJDIR)/src/audio_playback.o src/frame_pacer.h \
                     src/audio_jitter.h src/audio_playback.h src/audio_inbox.h src/rex_sound.h src/video_rate.h
	$(CC) $(CPPFLAGS) $(IDREX_CPPFLAGS) $(CFLAGS) $(LDFLAGS) $(filter %.c %.o,$^) -o $@ $(LIBS)

$(OBJDIR)/test_audio_server: tests/audio_server.c $(OBJDIR)/src/rex_audio_srv.o \
                             $(OBJDIR)/src/kitty_gfx.o $(OBJDIR)/src/rex_tty.o
	$(CC) $(CPPFLAGS) $(IDREX_CPPFLAGS) $(CFLAGS) $(LDFLAGS) $^ -o $@ $(LIBS)

test: all $(OBJDIR)/test_core $(OBJDIR)/test_audio_server
	$(OBJDIR)/test_core
	@if command -v node >/dev/null; then node tests/test_player.js; else echo "Skipping browser tests (Node.js unavailable)"; fi
	@if command -v lua >/dev/null; then lua tests/test_launcher.lua; else echo "Skipping launcher tests (Lua unavailable)"; fi
	python3 -B -m unittest discover -s tests -v

# Keep ordinary tests usable offline with just Freedoom. Release checks must
# execute against the whole verified bundle, even with a test WAD override.
BUNDLE_ENV = IDREX_REQUIRE_BUNDLED=1 IDREX_TEST_WADS="$(CURDIR)/wads"
test-bundled: idrex bundled-wads
	$(BUNDLE_ENV) python3 -B -m unittest discover -s tests -p test_bundled.py -v

test-maps: export IDREX_ALL_MAPS = 1
test-maps: test-bundled

release-check: bundled-wads
	@node --version
	@lua -v
	$(MAKE) test $(BUNDLE_ENV)

-include $(DEPS)

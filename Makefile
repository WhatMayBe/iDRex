CC       := clang
CFLAGS   := -O2 -Wall -Wno-unused-function -Wno-deprecated-declarations \
            -Wno-pointer-sign -Wno-format-security -D_DEFAULT_SOURCE \
            -DDOOMGENERIC_RESX=320 -DDOOMGENERIC_RESY=200 \
            -Isrc -Ithird_party/doomgeneric/doomgeneric
LDFLAGS  :=
LIBS     := -lm -lz -lpthread

OBJDIR         := build
DOOM_DIR       := third_party/doomgeneric/doomgeneric
PREFIX         ?= $(HOME)/.local
BINDIR         := $(PREFIX)/bin
DATADIR        := $(PREFIX)/share/idrex
REX_CONFIG_DIR ?= $(HOME)/.config/rex

COMMON_SRCS  := src/rex_tty.c src/kitty_gfx.c src/kitty_input.c src/rex_status.c
COMMON_OBJS  := $(patsubst src/%.c,$(OBJDIR)/src/%.o,$(COMMON_SRCS))
BENCH_OBJ    := $(OBJDIR)/src/rex_gfx_bench.o
DOOM_REX_OBJ := $(OBJDIR)/src/doomgeneric_rex.o $(OBJDIR)/src/rex_sound.o $(OBJDIR)/src/rex_audio_srv.o

# idrex-block: the optional Rex 1.1 block plugin (`make block`). It never
# links doomgeneric; it runs idrex as a separate process. Only it uses cJSON.
CJSON_DIR    := third_party/cJSON
CJSON_OBJ    := $(OBJDIR)/cjson/cJSON.o
BLOCK_OBJS   := $(OBJDIR)/src/rex_block_plugin.o $(OBJDIR)/src/rex_block_proto.o \
                $(OBJDIR)/src/rex_block_pty.o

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

FREE_WADS := doom1.wad freedoom1.wad freedoom2.wad freedm.wad hacx.wad

UNAME_S := $(shell uname -s)
# forkpty() is in libc on macOS and in libutil on Linux.
ifeq ($(UNAME_S),Darwin)
BLOCK_LIBS :=
else
BLOCK_LIBS := -lutil
endif

ifeq ($(UNAME_S),Darwin)
AUDIO_CLIENT_TARGET := idrex_audio
AUDIO_CLIENT_OBJ    := $(OBJDIR)/src/idrex_audio.o
AUDIO_CLIENT_LIBS   := -framework AudioToolbox -lpthread
else
AUDIO_CLIENT_TARGET :=
endif

SRC_OBJS := $(COMMON_OBJS) $(BENCH_OBJ) $(DOOM_REX_OBJ) $(AUDIO_CLIENT_OBJ) $(BLOCK_OBJS)
SRC_DEPS := $(SRC_OBJS:.o=.d)

.PHONY: all deps install update uninstall clean

all: rex_gfx_bench idrex $(AUDIO_CLIENT_TARGET)

deps:
	@missing=0; \
	[ -f "$(DOOM_DIR)/doomgeneric.c" ] || missing=1; \
	for w in $(FREE_WADS); do [ -f "wads/$$w" ] || missing=1; done; \
	if [ "$$missing" = "1" ]; then ./scripts/fetch_deps.sh; fi

install: deps all
	install -d "$(BINDIR)" "$(DATADIR)/wads" "$(DATADIR)/pwads" "$(REX_CONFIG_DIR)"
	install -m 755 idrex rex_gfx_bench $(AUDIO_CLIENT_TARGET) "$(BINDIR)/"
	install -m 644 wads/*.wad "$(DATADIR)/wads/"
	install -m 644 rex/idrex.lua "$(REX_CONFIG_DIR)/idrex.lua"
	@echo ""
	@echo "[install] Installed idrex, rex_gfx_bench$(if $(AUDIO_CLIENT_TARGET), & $(AUDIO_CLIENT_TARGET),) to $(BINDIR)"
	@echo "[install] Installed WADs to $(DATADIR)/wads (drop custom PWADs in $(DATADIR)/pwads or wads)"
	@echo "[install] Installed Rex action to $(REX_CONFIG_DIR)/idrex.lua"
	@echo ""
	@echo "Enable in Rex Command Palette:"
	@echo "  echo 'require(\"idrex\")' >> $(REX_CONFIG_DIR)/init.lua"
	@echo "  rex config reload"
	@echo ""
	@echo "Then search 'iDRex: Play…' in Rex or run 'rex do idrex' (or just 'idrex')."

update:
	git pull --ff-only
	$(MAKE) install
	@if command -v rex >/dev/null 2>&1; then \
		rex config reload 2>/dev/null || true; \
	fi

uninstall:
	rm -f "$(BINDIR)/idrex" "$(BINDIR)/rex_gfx_bench" "$(BINDIR)/idrex_audio" "$(REX_CONFIG_DIR)/idrex.lua"
	@for w in $(FREE_WADS); do rm -f "$(DATADIR)/wads/$$w"; done
	@rmdir "$(DATADIR)/wads" "$(DATADIR)/pwads" "$(DATADIR)" 2>/dev/null || true
	@echo "[uninstall] Removed binaries, Rex action, and bundled free WADs (user WADs/saves preserved)."

rex_gfx_bench: $(COMMON_OBJS) $(BENCH_OBJ)
	@echo "[link] $@"
	$(CC) $(CFLAGS) $(LDFLAGS) $^ -o $@ $(LIBS)

idrex: $(COMMON_OBJS) $(DOOM_REX_OBJ) $(DOOM_OBJS)
	@echo "[link] $@"
	$(CC) $(CFLAGS) $(LDFLAGS) $^ -o $@ $(LIBS)

ifeq ($(UNAME_S),Darwin)
idrex_audio: $(AUDIO_CLIENT_OBJ)
	@echo "[link] $@"
	$(CC) $(CFLAGS) $(LDFLAGS) $^ -o $@ $(AUDIO_CLIENT_LIBS)
endif

$(OBJDIR)/src/%.o: src/%.c | $(OBJDIR)/src
	@echo "[cc] $<"
	$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

$(OBJDIR)/doom/%.o: $(DOOM_DIR)/%.c | $(OBJDIR)/doom
	@echo "[cc] $<"
	$(CC) $(CFLAGS) -w -c $< -o $@

$(OBJDIR)/src $(OBJDIR)/doom:
	mkdir -p $@

clean:
	rm -rf $(OBJDIR) rex_gfx_bench idrex idrex-block idrex_audio

-include $(SRC_DEPS)

# --- idrex-block: optional Rex 1.1 block plugin ------------------------------
# Not part of `all`/`install`. `make block` builds it (fetching cJSON on first
# use) and `make install-block` installs it with its Rex config entry.
.PHONY: block install-block uninstall-block

block: idrex idrex-block

$(CJSON_DIR)/cJSON.c:
	./scripts/fetch_block_deps.sh

$(BLOCK_OBJS): CFLAGS += -I$(CJSON_DIR)
$(BLOCK_OBJS): | $(CJSON_DIR)/cJSON.c

idrex-block: $(BLOCK_OBJS) $(CJSON_OBJ)
	@echo "[link] $@"
	$(CC) $(CFLAGS) $(LDFLAGS) $^ -o $@ $(BLOCK_LIBS)

$(OBJDIR)/cjson/%.o: $(CJSON_DIR)/%.c | $(OBJDIR)/cjson
	@echo "[cc] $<"
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJDIR)/cjson:
	mkdir -p $@

install-block: install idrex-block
	install -m 755 idrex-block "$(BINDIR)/"
	sed 's|@BINDIR@|$(BINDIR)|g' rex/idrex-block.lua > "$(REX_CONFIG_DIR)/idrex-block.lua"
	chmod 644 "$(REX_CONFIG_DIR)/idrex-block.lua"
	@echo ""
	@echo "[install] Installed idrex-block to $(BINDIR)"
	@echo "[install] Installed Rex block plugin entry to $(REX_CONFIG_DIR)/idrex-block.lua"
	@echo ""
	@echo "Enable on the machine whose Rex server runs the game (Rex 1.1+):"
	@echo "  echo 'require(\"idrex-block\")' >> $(REX_CONFIG_DIR)/init.lua"
	@echo "  rex config reload"

uninstall-block:
	rm -f "$(BINDIR)/idrex-block" "$(REX_CONFIG_DIR)/idrex-block.lua"

# `make block-server` runs a foreground Rex server on ./state/rex.sock that
# loads ./idrex-block. In another shell, `make block-client` creates a Doom
# block there and prints its screen.
DEV_STATE  := $(CURDIR)/state
DEV_SOCKET := $(DEV_STATE)/rex.sock
DEV_SERVER := unix://$(DEV_SOCKET)
REX        ?= rex

.PHONY: block-server block-client block-test

block-server: idrex-block
	@mkdir -p $(DEV_STATE)
	@rm -f $(DEV_SOCKET)
	$(REX) server run --listen $(DEV_SERVER) --state-dir $(DEV_STATE) --config $(CURDIR)/rex/dev-init.lua

block-client:
	@test -S $(DEV_SOCKET) || { echo "No socket at $(DEV_SOCKET); run 'make block-server' first."; exit 1; }
	@SID=$$($(REX) -S $(DEV_SERVER) api call session.create '{}' \
	       | python3 -c "import json,sys; print(json.load(sys.stdin)['session_id'])"); \
	BID=$$($(REX) -S $(DEV_SERVER) api call session.new_window \
	       "{\"session_id\":\"$$SID\",\"layout\":{\"block\":{\"flavor\":\"io.github.whatmaybe.idrex.doom\",\"options\":{\"wad\":\"freedoom1.wad\"}}}}" \
	       | python3 -c "import json,sys; print(json.load(sys.stdin)['block_ids'][0])"); \
	echo "session: $$SID"; \
	echo "block:   $$BID"; \
	$(REX) -S $(DEV_SERVER) block call -b "$$BID" resize '{"columns":100,"rows":30}' > /dev/null; \
	sleep 1; \
	$(REX) -S $(DEV_SERVER) block call -b "$$BID" format '{}' \
	       | python3 -c "import json,sys; print(json.load(sys.stdin)['content'])"

# End-to-end checks: two blocks, pause/resume on window switch, exit and
# restart prompt, close, full server restart, clean shutdown.
block-test: idrex idrex-block
	./scripts/test_block_plugin.sh

CC       := clang
CFLAGS   := -O2 -Wall -Wno-unused-function -Wno-deprecated-declarations \
            -Wno-pointer-sign -Wno-format-security \
            -DDOOMGENERIC_RESX=320 -DDOOMGENERIC_RESY=200 \
            -Isrc -Ithird_party/doomgeneric/doomgeneric
LDFLAGS  :=
LIBS     := -lm -lz

OBJDIR   := build

COMMON_SRCS := src/rex_tty.c src/kitty_gfx.c src/kitty_input.c src/rex_status.c
COMMON_OBJS := $(patsubst src/%.c,$(OBJDIR)/src/%.o,$(COMMON_SRCS))
BENCH_OBJ   := $(OBJDIR)/src/rex_gfx_bench.o

.PHONY: all clean

all: rex_gfx_bench

rex_gfx_bench: $(COMMON_OBJS) $(BENCH_OBJ)
	@echo "[link] $@"
	$(CC) $(CFLAGS) $(LDFLAGS) $^ -o $@ $(LIBS)

$(OBJDIR)/src/%.o: src/%.c | $(OBJDIR)/src
	@echo "[cc] $<"
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJDIR)/src:
	mkdir -p $@

clean:
	rm -rf $(OBJDIR) rex_gfx_bench idrex

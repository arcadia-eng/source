CC ?= cc
STRIP ?= strip
PREFIX ?= /usr/local
UNAME_S := $(shell uname -s)
UNAME_M := $(shell uname -m)
DIST_OS := $(shell uname -s | tr '[:upper:]' '[:lower:]')
SIZE_LIMIT := 153600

CSTD := $(shell printf 'int x;\n' | $(CC) -std=c23 -x c -fsyntax-only - 2>/dev/null && printf '%s' -std=c23 || printf '%s' -std=c2x)
WARN_FLAGS := $(CSTD) -Wall -Wextra -Werror -Wpedantic -Wshadow -Wconversion -Wdouble-promotion -Wstrict-prototypes -Wmissing-prototypes -Wformat=2 -Wvla
OPT_FLAGS ?= -O2
ARCH_FLAGS ?=
EXTRA_CFLAGS ?=
LDFLAGS ?=
STRIP_BINARY ?= yes

ifeq ($(UNAME_S),Linux)
  LDLIBS := -lpthread
  STRIP_FLAGS := --strip-all -R .comment $(filter --strip-section-headers,$(shell $(STRIP) --help))
  REL_GC_CFLAGS := -flto -ffunction-sections -fdata-sections -fomit-frame-pointer -fno-asynchronous-unwind-tables -fno-unwind-tables -fvisibility=hidden -fmerge-all-constants
  REL_GC_LDFLAGS := -flto -Wl,--gc-sections -Wl,-z,max-page-size=4096 -Wl,-z,noseparate-code -Wl,--build-id=none
  ifneq ($(filter aarch64-%,$(shell $(CC) $(ARCH_FLAGS) -dumpmachine)),)
    A53_FIX := -Wl,--fix-cortex-a53-843419=adr
    REL_GC_LDFLAGS += $(shell printf 'int main(void){return 0;}\n' | $(CC) $(ARCH_FLAGS) $(LDFLAGS) $(A53_FIX) -x c - -o /dev/null 2>/dev/null && printf '%s' '$(A53_FIX)')
  endif
  ifeq ($(findstring clang,$(shell $(CC) --version)),)
    HELPER_LDFLAGS := -flto-partition=one
  endif
  COLD_OPT_FLAGS := $(shell printf 'int x;\n' | $(CC) -Oz -Werror -x c -fsyntax-only - 2>/dev/null && printf '%s' -Oz || printf '%s' -Os)
else ifeq ($(UNAME_S),Darwin)
  LDLIBS :=
  STRIP_FLAGS := -x
  REL_GC_CFLAGS := -flto -fomit-frame-pointer -fno-asynchronous-unwind-tables -fno-unwind-tables -fvisibility=hidden
  REL_GC_LDFLAGS := -flto -Wl,-dead_strip
  ifneq ($(filter arm64-%,$(shell $(CC) $(ARCH_FLAGS) -dumpmachine)),)
    HELPER_LDFLAGS := -Wl,-mllvm,-homogeneous-prolog-epilog,-no_compact_unwind,-no_exported_symbols
    HELPER_LDFLAGS += -Wl,-mllvm,-global-merge-on-const,-mllvm,-machine-outliner-reruns=1
    HELPER_LDFLAGS += -Wl,-mllvm,-split-spill-mode=size,-mllvm,-regalloc-csr-first-time-cost=1
    REL_GC_LDFLAGS += -Wl,-rename_section,__TEXT,__cstring,__DATA_CONST,__cstring
    REL_GC_LDFLAGS += -Wl,-rename_section,__TEXT,__const,__DATA_CONST,__const,-no_function_starts
  else
    REL_GC_LDFLAGS += -Wl,-no_data_const,-no_function_starts
  endif
  COLD_OPT_FLAGS := -Oz
endif

ifneq ($(strip $(SOURCE_USE_SYS_ZLIB)),)
  EXTRA_CFLAGS += -DSOURCE_USE_SYS_ZLIB
  LDLIBS += -lz
endif

CORE_SRCS := \
  src/util.c \
  src/hash.c \
  src/inflate.c \
  src/config.c \
  src/odb.c \
  src/refs.c \
  src/index.c \
  src/tree.c \
  src/cow_linux.c \
  src/cow_darwin.c \
  src/worktree.c \
  src/dedupe.c \
  src/gc.c

HDRS := $(wildcard src/*.h)
SRCS := $(CORE_SRCS) src/show.c src/main.c
OBJS := $(SRCS:.c=.o)
CORE_OBJS := $(CORE_SRCS:.c=.o)

SYNC_CORE_OBJS := $(filter-out src/dedupe.o src/gc.o,$(CORE_OBJS))
SYNC_OBJS := src/graph.o src/history.o src/log.o src/sync.o src/switch.o src/status.o src/ls_files.o src/diff.o src/monitor_$(DIST_OS).o

NET_CORE_OBJS := $(filter-out src/dedupe.o src/gc.o,$(CORE_OBJS))
NET_OBJS := src/net_main.o src/net.o src/pack_index.o src/fetch_refs.o src/clone.o src/push.o src/deflate.o src/lane.o src/refs_list.o

EDIT_CORE_OBJS := $(filter-out src/dedupe.o src/gc.o,$(CORE_OBJS))
EDIT_OBJS := src/edit_main.o src/edit_ref.o src/edit_stage.o src/edit_commit.o src/edit_reset.o src/edit_worktree_ops.o src/deflate.o

BATCH_CORE_OBJS := $(EDIT_CORE_OBJS)
BATCH_OBJS := src/batch_main.o src/edit_batch.o src/edit_plumbing.o src/deflate.o

TARGET := bin/src
SYNC_TARGET := bin/src-sync
NET_TARGET := bin/src-net
EDIT_TARGET := bin/src-edit
BATCH_TARGET := bin/src-batch
BINARIES := $(TARGET) $(SYNC_TARGET) $(NET_TARGET) $(EDIT_TARGET) $(BATCH_TARGET)
UNIT_BIN := tests/test_unit

OBJ_OPT_FLAGS = $(OPT_FLAGS)
GC_CFLAGS :=
GC_LDFLAGS :=
ifeq ($(OPT_FLAGS),-O2)
  $(OBJS) $(SYNC_OBJS) $(NET_OBJS) $(EDIT_OBJS) $(BATCH_OBJS) $(BINARIES): OBJ_OPT_FLAGS = $(if $(filter $(HOT_TARGETS),$@),-Os,$(COLD_OPT_FLAGS))
  GC_CFLAGS := $(REL_GC_CFLAGS)
  GC_LDFLAGS := $(REL_GC_LDFLAGS)
endif

CFLAGS = $(WARN_FLAGS) $(OBJ_OPT_FLAGS) $(GC_CFLAGS) $(ARCH_FLAGS) $(EXTRA_CFLAGS)

.PHONY: all clean test test-unit test-parity test-gc bench debug asan size install uninstall dist

all: $(TARGET)

bin:
	mkdir -p bin

src/status.o src/sync.o: Makefile
src/status.o src/sync.o: CFLAGS += -Dsource_fetch_main=source_switch_main

$(SYNC_TARGET): $(SYNC_OBJS) $(SYNC_CORE_OBJS) | bin
$(NET_TARGET): $(NET_OBJS) $(NET_CORE_OBJS) | bin
$(EDIT_TARGET): $(EDIT_OBJS) $(EDIT_CORE_OBJS) | bin
$(BATCH_TARGET): $(BATCH_OBJS) $(BATCH_CORE_OBJS) | bin
$(TARGET): $(OBJS) | $(SYNC_TARGET) $(NET_TARGET) $(EDIT_TARGET) $(BATCH_TARGET) bin

$(BINARIES):
	+$(CC) $(CFLAGS) $(GC_LDFLAGS) $(if $(GC_LDFLAGS),$(HELPER_LDFLAGS)) $(LDFLAGS) -o $@ $^ $(LDLIBS)
ifeq ($(STRIP_BINARY),yes)
	$(STRIP) $(STRIP_FLAGS) $@
endif

%.o: %.c $(HDRS)
	$(CC) $(CFLAGS) -c -o $@ $<

debug:
	$(MAKE) clean
	$(MAKE) STRIP_BINARY=no OPT_FLAGS="-O0 -g" $(TARGET)

asan:
	$(MAKE) clean
	$(MAKE) STRIP_BINARY=no OPT_FLAGS="-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer" LDFLAGS="-fsanitize=address,undefined" $(TARGET) $(UNIT_BIN)

$(UNIT_BIN): tests/test_unit.c $(CORE_OBJS) $(HDRS)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ tests/test_unit.c $(CORE_OBJS) $(LDLIBS)

test-unit: $(UNIT_BIN)
	./$(UNIT_BIN)

test-parity: $(TARGET)
	bash tests/test_parity.sh ./$(TARGET)

test-gc: $(TARGET)
	bash tests/test_gc.sh ./$(TARGET)

test: test-unit test-parity test-gc

bench: $(TARGET)
	python3 bench/bench.py --src ./$(TARGET)

size: $(TARGET)
	@for bin in $(BINARIES); do \
	  bytes=$$(wc -c < $$bin); echo "$$bin: $$bytes bytes"; \
	  test "$$bytes" -lt "$(SIZE_LIMIT)" || exit 1; done
ifeq ($(UNAME_S),Darwin)
	@CC="$(CC)" python3 -B -c 'import os, re, subprocess, sys; ver = subprocess.check_output([os.environ["CC"], "--version"], text=True); m = re.search(r"Apple clang version (\d+)", ver); major = int(m.group(1)) if m else 0; outs = [(b, subprocess.check_output(["size", "-m", b], text=True), "arm64" in subprocess.check_output(["file", b], text=True)) for b in sys.argv[1:]]; [sys.exit(f"{b}: nonzero __DATA,__data") for b, out, _ in outs if re.search(r"Section __data:\s*[1-9]", out)]; [sys.exit(f"{b}: arm64 __text {t} > 109100") for b, out, arm in outs if arm and major >= 21 for t in [int(re.search(r"Section __text:\s*(\d+)", out).group(1))] if t > 109100]; [sys.exit(f"{b}: arm64 __DATA_CONST {dc} > 15600") for b, out, arm in outs if arm and major >= 21 for dc in [sum(int(x) for x in re.findall(r"Section (?:__const|__cstring|__got):\s*(\d+)", out))] if dc > 15600]' $(BINARIES)
endif

install: $(TARGET)
	install -d "$(DESTDIR)$(PREFIX)/bin"
	install -m 0755 $(BINARIES) "$(DESTDIR)$(PREFIX)/bin/"
	ln -sf src "$(DESTDIR)$(PREFIX)/bin/git-src"
	install -d "$(DESTDIR)$(PREFIX)/share/bash-completion/completions"
	install -m 0644 completions/src.bash "$(DESTDIR)$(PREFIX)/share/bash-completion/completions/src"
	ln -sf src "$(DESTDIR)$(PREFIX)/share/bash-completion/completions/git-src"
	install -d "$(DESTDIR)$(PREFIX)/share/zsh/site-functions"
	install -m 0644 completions/_src "$(DESTDIR)$(PREFIX)/share/zsh/site-functions/_src"
	install -d "$(DESTDIR)$(PREFIX)/share/fish/vendor_completions.d"
	install -m 0644 completions/src.fish "$(DESTDIR)$(PREFIX)/share/fish/vendor_completions.d/src.fish"
	ln -sf src.fish "$(DESTDIR)$(PREFIX)/share/fish/vendor_completions.d/git-src.fish"

uninstall:
	rm -f $(addprefix "$(DESTDIR)$(PREFIX)/",$(BINARIES)) "$(DESTDIR)$(PREFIX)/bin/git-src"
	rm -f "$(DESTDIR)$(PREFIX)/share/bash-completion/completions/src" "$(DESTDIR)$(PREFIX)/share/bash-completion/completions/git-src"
	rm -f "$(DESTDIR)$(PREFIX)/share/zsh/site-functions/_src"
	rm -f "$(DESTDIR)$(PREFIX)/share/fish/vendor_completions.d/src.fish" "$(DESTDIR)$(PREFIX)/share/fish/vendor_completions.d/git-src.fish"

dist:
	$(MAKE) clean
	$(MAKE) OPT_FLAGS=-O2 ARCH_FLAGS= EXTRA_CFLAGS= LDFLAGS= SOURCE_USE_SYS_ZLIB= STRIP_BINARY=yes size
	@set -e; \
	version=$$(./$(TARGET) --version); \
	archive=source-$${version#src }-$(DIST_OS)-$(UNAME_M).tar.gz; \
	mkdir -p dist; \
	COPYFILE_DISABLE=1 tar -czf "dist/$$archive" LICENSE README.md completions/ -C bin $(notdir $(BINARIES)); \
	cd dist; \
	if command -v sha256sum >/dev/null 2>&1; then sha256sum "$$archive"; \
	else shasum -a 256 "$$archive"; fi > SHA256SUMS; \
	printf 'Created dist/%s and dist/SHA256SUMS\n' "$$archive"

clean:
	rm -f $(OBJS) $(SYNC_OBJS) $(NET_OBJS) $(EDIT_OBJS) $(BATCH_OBJS) $(BINARIES) $(UNIT_BIN)
	rm -rf bin/*.dSYM src/*.dSYM tests/test_unit.dSYM dist/

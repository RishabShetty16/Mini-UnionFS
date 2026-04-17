# ──────────────────────────────────────────────────────────────
# Makefile — Mini-UnionFS
# ──────────────────────────────────────────────────────────────

CC      := gcc
TARGET  := mini_unionfs
SRC     := mini_unionfs.c

FUSE_CFLAGS  := $(shell pkg-config --cflags fuse)
FUSE_LDFLAGS := $(shell pkg-config --libs   fuse)

CFLAGS  := -Wall -Wextra -Wpedantic -O2 -g \
           $(FUSE_CFLAGS) \
           -D_FILE_OFFSET_BITS=64

LDFLAGS := $(FUSE_LDFLAGS)

.PHONY: all clean test mount umount help

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)
	@echo "Build successful: ./$(TARGET)"

test: $(TARGET)
	@chmod +x test_unionfs.sh
	@bash test_unionfs.sh

LOWER ?= ./lower
UPPER ?= ./upper
MNT   ?= ./mnt

mount: $(TARGET)
	@mkdir -p $(LOWER) $(UPPER) $(MNT)
	./$(TARGET) $(LOWER) $(UPPER) $(MNT) -f &
	@echo "Mounted at $(MNT)  (foreground mode — Ctrl+C to stop)"

umount:
	fusermount -u $(MNT) 2>/dev/null || umount $(MNT) 2>/dev/null || true
	@echo "Unmounted $(MNT)"

clean:
	rm -f $(TARGET)
	rm -rf unionfs_test_env

help:
	@echo "Targets: all  test  mount  umount  clean"
	@echo "  make                        — build"
	@echo "  make test                   — run test suite"
	@echo "  LOWER=./l UPPER=./u MNT=./m make mount"

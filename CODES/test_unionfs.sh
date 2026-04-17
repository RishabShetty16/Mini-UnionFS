#!/bin/bash
# ──────────────────────────────────────────────────────────────
# test_unionfs.sh — Mini-UnionFS Automated Test Suite
# ──────────────────────────────────────────────────────────────
# Tests:
#   Test 1  : Layer Visibility          (lower files visible through mount)
#   Test 2  : Copy-on-Write             (modification copies file to upper)
#   Test 3  : Whiteout mechanism        (deletion masked, lower untouched)
#   Test 4  : Upper-layer precedence    (upper overrides lower on same name)
#   Test 5  : Create new file           (new file appears in upper)
#   Test 6  : Read new file content     (content readable from mount)
#   Test 7  : mkdir in upper            (new directories created in upper)
#   Test 8  : Whiteout hides lower file (after delete, file gone from mount)
#   Test 9  : Re-create after delete    (re-create a previously deleted file)
#   Test 10 : Nested directory CoW      (CoW inside subdirectories)
# ──────────────────────────────────────────────────────────────

FUSE_BINARY="./mini_unionfs"
TEST_DIR="./unionfs_test_env"
LOWER_DIR="$TEST_DIR/lower"
UPPER_DIR="$TEST_DIR/upper"
MOUNT_DIR="$TEST_DIR/mnt"

GREEN='\033[0;32m'
RED='\033[0;31m'
NC='\033[0m'

PASS=0
FAIL=0

pass() { echo -e "${GREEN}PASSED${NC}"; PASS=$((PASS+1)); }
fail() { echo -e "${RED}FAILED${NC} — $*"; FAIL=$((FAIL+1)); }

# Helper: grep a pattern in a file via cat (avoids spurious ENOSYS from mount)
# Usage: fgrep_mount <pattern> <file>   returns 0 if found
fgrep_mount() { cat "$2" 2>/dev/null | grep -q "$1"; }

# ── Prerequisites ─────────────────────────────────────────────
echo "Starting Mini-UnionFS Test Suite..."
echo "──────────────────────────────────────"

if [ ! -x "$FUSE_BINARY" ]; then
    echo -e "${RED}ERROR:${NC} '$FUSE_BINARY' not found. Run 'make' first."
    exit 1
fi
if [ ! -c /dev/fuse ]; then
    echo -e "${RED}ERROR:${NC} /dev/fuse not available."
    exit 1
fi

# ── Setup ─────────────────────────────────────────────────────
cleanup() {
    fusermount -u "$MOUNT_DIR" 2>/dev/null ||
    umount      "$MOUNT_DIR"   2>/dev/null || true
    rm -rf "$TEST_DIR"
}
trap cleanup EXIT

rm -rf "$TEST_DIR"
mkdir -p "$LOWER_DIR" "$UPPER_DIR" "$MOUNT_DIR"

echo "base_only_content"  > "$LOWER_DIR/base.txt"
echo "to_be_deleted"      > "$LOWER_DIR/delete_me.txt"
echo "lower_version"      > "$LOWER_DIR/shared.txt"
echo "upper_version"      > "$UPPER_DIR/shared.txt"
mkdir -p                    "$LOWER_DIR/subdir"
echo "nested_file"        > "$LOWER_DIR/subdir/nested.txt"

# Mount
"$FUSE_BINARY" "$LOWER_DIR" "$UPPER_DIR" "$MOUNT_DIR" 2>/dev/null &
FUSE_PID=$!
sleep 1

if ! ls "$MOUNT_DIR" >/dev/null 2>&1; then
    echo -e "${RED}ERROR:${NC} FUSE mount failed."
    kill "$FUSE_PID" 2>/dev/null || true
    exit 1
fi
echo ""

# ── Test 1: Layer Visibility ───────────────────────────────────
echo -n "Test 1:  Layer Visibility ............... "
if fgrep_mount "base_only_content" "$MOUNT_DIR/base.txt"; then
    pass
else
    fail "base.txt not visible or content wrong"
fi

# ── Test 2: Copy-on-Write ─────────────────────────────────────
echo -n "Test 2:  Copy-on-Write .................. "
echo "modified_content" >> "$MOUNT_DIR/base.txt" 2>/dev/null
# Check mount via cat|grep; check upper/lower via direct grep (host FS)
MNT_OK=0; UP_OK=0; LO_OK=0
fgrep_mount "modified_content" "$MOUNT_DIR/base.txt"           && MNT_OK=1
grep -q "modified_content" "$UPPER_DIR/base.txt"   2>/dev/null && UP_OK=1
grep -q "modified_content" "$LOWER_DIR/base.txt"   2>/dev/null && LO_OK=1
if [ $MNT_OK -eq 1 ] && [ $UP_OK -eq 1 ] && [ $LO_OK -eq 0 ]; then
    pass
else
    fail "visible_via_mount=$MNT_OK in_upper=$UP_OK in_lower=$LO_OK (expected 1 1 0)"
fi

# ── Test 3: Whiteout Mechanism ────────────────────────────────
echo -n "Test 3:  Whiteout mechanism ............. "
rm "$MOUNT_DIR/delete_me.txt" 2>/dev/null
GONE=0; LOWER_OK=0; WH_OK=0
[ ! -f "$MOUNT_DIR/delete_me.txt" ]   && GONE=1
[ -f "$LOWER_DIR/delete_me.txt" ]     && LOWER_OK=1
[ -f "$UPPER_DIR/.wh.delete_me.txt" ] && WH_OK=1
if [ $GONE -eq 1 ] && [ $LOWER_OK -eq 1 ] && [ $WH_OK -eq 1 ]; then
    pass
else
    fail "gone_from_mount=$GONE lower_intact=$LOWER_OK whiteout_created=$WH_OK"
fi

# ── Test 4: Upper Takes Precedence ────────────────────────────
echo -n "Test 4:  Upper-layer precedence ......... "
CONTENT=$(cat "$MOUNT_DIR/shared.txt" 2>/dev/null || echo "")
if [ "$CONTENT" = "upper_version" ]; then
    pass
else
    fail "expected 'upper_version', got '$CONTENT'"
fi

# ── Test 5: Create New File ───────────────────────────────────
echo -n "Test 5:  Create new file ................ "
echo "brand_new" > "$MOUNT_DIR/newfile.txt" 2>/dev/null
if [ -f "$UPPER_DIR/newfile.txt" ] && [ ! -f "$LOWER_DIR/newfile.txt" ]; then
    pass
else
    fail "file not found in upper or incorrectly in lower"
fi

# ── Test 6: Read Back New File ────────────────────────────────
echo -n "Test 6:  Read new file content .......... "
CONTENT=$(cat "$MOUNT_DIR/newfile.txt" 2>/dev/null || echo "")
if [ "$CONTENT" = "brand_new" ]; then
    pass
else
    fail "expected 'brand_new', got '$CONTENT'"
fi

# ── Test 7: mkdir ─────────────────────────────────────────────
echo -n "Test 7:  mkdir in upper ................. "
mkdir "$MOUNT_DIR/newdir" 2>/dev/null
if [ -d "$UPPER_DIR/newdir" ]; then
    pass
else
    fail "newdir not created in upper_dir"
fi

# ── Test 8: Whiteout Hides File ───────────────────────────────
echo -n "Test 8:  Whiteout hides lower file ...... "
if [ ! -f "$MOUNT_DIR/delete_me.txt" ]; then
    pass
else
    fail "delete_me.txt still visible after whiteout"
fi

# ── Test 9: Re-create Deleted File ────────────────────────────
echo -n "Test 9:  Re-create after delete ......... "
echo "resurrected" > "$MOUNT_DIR/delete_me.txt" 2>/dev/null
CONTENT=$(cat "$MOUNT_DIR/delete_me.txt" 2>/dev/null || echo "")
WH_REMOVED=0
[ ! -f "$UPPER_DIR/.wh.delete_me.txt" ] && WH_REMOVED=1
if [ "$CONTENT" = "resurrected" ] && [ $WH_REMOVED -eq 1 ]; then
    pass
else
    fail "content='$CONTENT' whiteout_removed=$WH_REMOVED"
fi

# ── Test 10: Nested Directory CoW ─────────────────────────────
echo -n "Test 10: Nested directory CoW ........... "
echo "modified_nested" >> "$MOUNT_DIR/subdir/nested.txt" 2>/dev/null
UP_OK=0; LO_OK=0
grep -q "modified_nested" "$UPPER_DIR/subdir/nested.txt" 2>/dev/null && UP_OK=1
grep -q "modified_nested" "$LOWER_DIR/subdir/nested.txt" 2>/dev/null && LO_OK=1
if [ $UP_OK -eq 1 ] && [ $LO_OK -eq 0 ]; then
    pass
else
    fail "in_upper=$UP_OK in_lower=$LO_OK (expected 1 0)"
fi

# ── Summary ───────────────────────────────────────────────────
echo ""
echo "──────────────────────────────────────"
TOTAL=$((PASS + FAIL))
echo -e "Results: ${GREEN}${PASS} passed${NC}, ${RED}${FAIL} failed${NC} / ${TOTAL} total"
echo "──────────────────────────────────────"
echo ""
if [ "$FAIL" -eq 0 ]; then
    echo -e "${GREEN}All tests passed!${NC}"
    exit 0
else
    echo -e "${RED}${FAIL} test(s) failed.${NC}"
    exit 1
fi

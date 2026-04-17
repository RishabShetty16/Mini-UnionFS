# Mini-UnionFS Design Document

**Author:** Student  
**Course:** Cloud Computing  
**Project:** Mini-UnionFS — Simplified Union File System using FUSE  

---

## 1. Overview

Mini-UnionFS is a userspace Union File System implemented using FUSE3 (Filesystem in Userspace). It merges two on-disk directories—a read-only **lower layer** and a read-write **upper layer**—into a single, coherent virtual file system visible at a mount point. The design faithfully mimics the behaviour of Linux's OverlayFS as used by Docker.

The system enforces three invariants:
- The lower layer is **never modified**, preserving the integrity of the base image.
- Modifications are always persisted to the **upper layer**.
- Files deleted through the mount point are masked from view using **whiteout markers**, even though their data remains intact in the lower layer.

---

## 2. Architecture

```
 User Process (ls, cat, echo …)
         │ syscall (open, read, write, unlink …)
         ▼
  Linux VFS / Kernel
         │ FUSE protocol (via /dev/fuse)
         ▼
  mini_unionfs (userspace daemon)
         │
   ┌─────┴──────┐
   │  upper_dir │  ← read-write  (container layer)
   │  lower_dir │  ← read-only   (image layer)
   └────────────┘
```

FUSE intercepts filesystem calls from the kernel, serialises them over `/dev/fuse`, and delivers them to our daemon as structured callbacks. Our daemon resolves each path against the two backing directories and performs the appropriate host filesystem operation.

---

## 3. Data Structures

### 3.1 `mini_unionfs_state`

```c
struct mini_unionfs_state {
    char *lower_dir;   /* absolute path of the read-only base layer */
    char *upper_dir;   /* absolute path of the read-write top layer  */
};
```

This struct is allocated once at startup and handed to FUSE via `fuse_main()`. Every FUSE callback retrieves it with the `UNIONFS_DATA` macro, which calls `fuse_get_context()->private_data`. Because FUSE may dispatch callbacks from multiple threads, both fields are read-only after initialisation, making them inherently thread-safe.

### 3.2 `fuse_operations`

The `struct fuse_operations unionfs_oper` table maps each FUSE event to our handler. We implement:

| Handler | POSIX equivalent | Notes |
|---|---|---|
| `getattr` | `lstat()` | Resolves path before stat |
| `readdir` | `opendir/readdir` | Merges two directories, deduplicates |
| `open` | `open()` | Triggers CoW on write flags |
| `read` | `pread()` | Reads from resolved path |
| `write` | `pwrite()` | Always writes to upper |
| `create` | `creat()` | Creates in upper; removes whiteout if present |
| `unlink` | `unlink()` | Physical delete in upper, whiteout for lower |
| `mkdir` | `mkdir()` | Creates in upper |
| `rmdir` | `rmdir()` | Removes from upper; creates whiteout for lower |
| `truncate` | `truncate()` | CoW, then truncate in upper |
| `utimens` | `utimensat()` | CoW, then update in upper |
| `chmod` | `chmod()` | CoW, then chmod in upper |
| `chown` | `lchown()` | CoW, then chown in upper |
| `rename` | `rename()` | CoW, rename in upper, whiteout old name |
| `symlink` | `symlink()` | Creates symlink in upper |
| `readlink` | `readlink()` | Reads from resolved path |
| `statfs` | `statvfs()` | Reports upper layer statistics |

### 3.3 `seen[]` (dynamic string array in `readdir`)

`unionfs_readdir` maintains a heap-allocated array of `char *` for names already emitted from the upper layer. Before emitting a lower-layer entry, the name is looked up in this array. This prevents the same filename appearing twice in the merged listing and ensures whiteout markers suppress the corresponding lower-layer file.

---

## 4. Core Algorithms

### 4.1 Path Resolution (`resolve_path`)

Every FUSE callback begins by calling `resolve_path(vpath, resolved)`:

```
1. Construct wh_path = upper_dir + dir(vpath) + "/.wh." + basename(vpath)
2. If lstat(wh_path) succeeds → return -ENOENT   [whiteout present]
3. Construct upper_path = upper_dir + vpath
4. If lstat(upper_path) succeeds → resolved = upper_path; return 0
5. Construct lower_path = lower_dir + vpath
6. If lstat(lower_path) succeeds → resolved = lower_path; return 0
7. return -ENOENT
```

This three-step lookup is O(3) stat calls in the worst case and guarantees that upper always shadows lower and that whiteouts are respected before anything else.

### 4.2 Copy-on-Write (`cow_copy_up`)

When a modification operation targets a file that exists only in the lower layer, `cow_copy_up` is invoked:

```
1. If vpath already in upper → return 0  (nothing to do)
2. If vpath not in lower     → return -ENOENT
3. Construct upper_path = upper_dir + vpath
4. Call ensure_parent_dirs(upper_path)
   → walks the path component by component, calling mkdir() for each missing segment
5. lstat(lower_path) to determine file type:
   - Regular file   → copy_file_contents(lower_path, upper_path)
   - Directory      → mkdir(upper_path, mode)
   - Symbolic link  → readlink + symlink
6. Return 0
```

`copy_file_contents` uses a 64 KiB stack buffer and `pread`/`pwrite` to perform a faithful byte-for-byte copy, preserving the original file's permission bits.

### 4.3 Whiteout Creation (`unlink` / `rmdir`)

When a file or directory from the lower layer is removed through the mount:

```
1. If vpath in upper:
   a. Physical unlink/rmdir on upper copy
   b. If vpath also in lower → create upper/.wh.<name>
2. Else if vpath in lower:
   a. ensure_parent_dirs for the whiteout path
   b. Create upper/.wh.<name> as an empty zero-byte file (mode 0000)
3. Else: return -ENOENT
```

Whiteout files have mode `0000` and zero size. Their only purpose is to exist; their content is irrelevant.

### 4.4 Directory Merging (`readdir`)

```
1. Emit "." and ".."
2. Scan upper_dir/<vpath>:
   a. Record every name in seen[]
   b. If name starts with ".wh." → skip (do not show to user)
   c. Else → filler(name)
3. Scan lower_dir/<vpath>:
   a. For each name, build ".wh.<name>"
   b. If name is in seen[] OR ".wh.<name>" is in seen[] → skip
   c. Else → filler(name)
```

This produces an accurate merged view where upper entries shadow lower entries and whiteouts suppress lower entries.

---

## 5. Edge Cases and How They Are Handled

| Scenario | Handling |
|---|---|
| **File created via mount, then deleted** | Physical unlink in upper; no whiteout needed (never in lower) |
| **File deleted, then re-created** | `create` removes the whiteout before creating the new file in upper |
| **Nested paths (e.g. `/a/b/c.txt`)** | `ensure_parent_dirs` walks and creates all intermediate directories in upper before copy-up |
| **Directory deleted from lower** | Whiteout `upper/.wh.dirname` masks the directory; the directory entry vanishes from `readdir` |
| **Rename of a lower file** | `cow_copy_up` first, then `rename` in upper, then whiteout the old name |
| **Symlinks** | `resolve_path` uses `lstat` (not `stat`) so symlinks are never silently followed; `readlink` and `symlink` are implemented |
| **Concurrent access** | FUSE serialises callbacks by default; our code has no shared mutable state beyond the read-only `state` struct |
| **Path overflow** | Every `snprintf` checks the return value against `MAX_PATH`; overflow returns `-ENAMETOOLONG` |
| **Whiteout for a directory** | Created and detected identically to file whiteouts; `readdir` checks both forms |

---

## 6. Whiteout Naming Convention

Whiteouts follow the same convention used by Docker's OverlayFS driver:

```
Deleted file:    /some/path/file.txt
Whiteout marker: upper_dir/some/path/.wh.file.txt
```

The prefix `.wh.` (leading dot, making it hidden on Linux) is checked:
- In `resolve_path` — to detect that a file is deleted before attempting to locate it.
- In `readdir` — to suppress the whiteout entry itself from the merged directory listing.
- In `unlink`/`rmdir` — to create the marker when a lower-layer item is deleted.

---

## 7. Build & Run

```bash
# Build
make

# Run tests
make test

# Manual mount (foreground for debugging)
./mini_unionfs ./lower ./upper ./mnt -f

# Unmount
fusermount3 -u ./mnt
```

**Dependencies:** `libfuse3-dev`, `fuse3` (Ubuntu: `apt install libfuse3-dev fuse3`)

---

## 8. Limitations (Known Scope Reductions)

- **Hard links** (`link`) are not implemented; they are uncommon in container images.
- **Extended attributes** (`xattr`) are not forwarded; only standard POSIX metadata is supported.
- **Opaque directories** (the OverlayFS `trusted.overlay.opaque` xattr) are not implemented because they require xattr support.
- **Security** — this is a demonstration implementation; it does not enforce MAC policies.

---

*End of Design Document*

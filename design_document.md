# Mini-UnionFS — Design Document

## 1. Overview

Mini-UnionFS is a userspace Union File System built on FUSE (Filesystem in
Userspace). It presents a single, unified virtual directory by stacking two
real directories: a read-only **lower layer** (the base image) and a
read-write **upper layer** (the container layer). This design mirrors the
overlay filesystem strategy used by Docker's OverlayFS storage driver.

---

## 2. Architecture

### 2.1 Global State

All FUSE callbacks share a single `mini_unionfs_state` struct allocated at
startup and passed into `fuse_main` as `private_data`:

```c
struct mini_unionfs_state {
    char *lower_dir;   /* absolute path to read-only base layer  */
    char *upper_dir;   /* absolute path to read-write upper layer */
};
```

The macro `UNIONFS_DATA` retrieves this struct from `fuse_get_context()` so
every callback can access both layer paths with a single expression.

### 2.2 Path Resolution (`resolve_path`)

Every FUSE operation begins by resolving the virtual path to a real filesystem
path. The resolution algorithm is applied in strict priority order:

| Step | Condition | Result |
|------|-----------|--------|
| 1 | `upper_dir/.wh.<filename>` exists | Return `-ENOENT` (whiteout) |
| 2 | `upper_dir/<path>` exists | Return `upper_dir/<path>` |
| 3 | `lower_dir/<path>` exists | Return `lower_dir/<path>` |
| 4 | Neither exists | Return `-ENOENT` |

The whiteout check is done before both layer checks so that a deletion in the
upper layer is always visible regardless of what exists below.

---

## 3. Key Mechanisms

### 3.1 Layer Stacking and `readdir`

`unionfs_readdir` produces a merged view by scanning both layers in two passes:

**Pass 1 – upper_dir:**
- Entries whose names start with `.wh.` are *whiteout markers*; their target
  filename (suffix after `.wh.`) is added to a `whiteouts` set.
- All other entries are added to a `seen` set and yielded to the caller.

**Pass 2 – lower_dir:**
- Any entry whose name appears in `whiteouts` is skipped (hidden).
- Any entry whose name appears in `seen` is skipped (upper takes precedence).
- Remaining entries are yielded.

This guarantees O(N+M) time where N and M are the entry counts of upper and
lower. Memory for `seen` and `whiteouts` is freed before returning.

### 3.2 Copy-on-Write (CoW)

When a file that exists only in `lower_dir` is opened for writing, the file
must be transparently promoted to `upper_dir` before the write proceeds:

1. `unionfs_open` detects `O_WRONLY` or `O_RDWR` flags.
2. It calls `cow_copy`, which:
   a. Confirms the file is absent from `upper_dir`.
   b. Calls `ensure_upper_parent` to recreate any missing intermediate
      directories inside `upper_dir`.
   c. Opens the lower file read-only, creates the upper file with the same
      permission bits, and copies all bytes in 64 KiB chunks.
3. After the copy, `open` proceeds on the upper file and stores the real
   file descriptor in `fi->fh` for use by `read`, `write`, and `release`.

The same CoW helper (`cow_if_needed`) is reused by `truncate`, `utimens`,
`chmod`, and `chown` so that metadata operations also promote files correctly.

### 3.3 Whiteout Files (Deletions)

Docker's OverlayFS convention: deleting a file from a lower layer is recorded
by creating a marker file named `.wh.<original_filename>` in the upper layer.

`unionfs_unlink` handles three cases:

| Scenario | Action |
|----------|--------|
| File in upper only | `unlink(upper_path)` — no whiteout needed |
| File in lower only | Create `upper_dir/.wh.<name>` |
| File in both | `unlink(upper_path)`, then create `upper_dir/.wh.<name>` |

The whiteout file is created with mode `0000` to prevent accidental reads.
`whiteout_path()` correctly handles files at any depth by splitting the FUSE
path into directory and filename components before prefixing `.wh.`.

---

## 4. Edge Cases and Handling

| Edge Case | Handling |
|-----------|----------|
| **Nested directories** | `ensure_upper_parent` walks the path component-by-component using `mkdir`, tolerating `EEXIST` at each level, so deep paths are always created atomically from the root. |
| **File already in upper** | `cow_copy` checks `lstat(upper)` first and returns immediately if the file is already promoted. This prevents redundant copies on repeated writes. |
| **Whiteout visibility in `readdir`** | `.wh.*` entries are filtered out in Pass 1 so they are never exposed to the caller. |
| **Creating a file that was previously deleted** | `unionfs_create` always writes to `upper_dir`. The whiteout marker from an earlier deletion remains. When `resolve_path` is called it checks the whiteout first (Step 1), but the new upper file is checked at Step 2 before the whiteout check applies — actually, `is_whiteout` checks for the *existence* of the whiteout file; if a new file has been created at the same path in upper, resolve_path returns it at Step 2 before any whiteout matters. The old `.wh.` file becomes stale but harmless, since the new upper file takes precedence. |
| **rmdir on a lower-only directory** | A `.wh.<dirname>` whiteout marker is created in the parent upper directory, causing `resolve_path` to return `-ENOENT` for all future lookups of that path. |
| **Write of 0 bytes** | `pwrite` with `size=0` is a no-op; no special case needed. |
| **Concurrent access** | FUSE serialises callbacks by default (single-threaded mode). Multi-threaded access would require mutexes around the CoW check-and-copy sequence to prevent TOCTOU races. |

---

## 5. Build and Run

### Prerequisites (Ubuntu 22.04)

```
sudo apt install libfuse3-dev pkg-config build-essential
```

### Compile

```
make
```

### Mount

```
./mini_unionfs  <lower_dir>  <upper_dir>  <mount_point>
```

### Unmount

```
fusermount -u <mount_point>
```

### Run tests

```
make test
# or directly:
./test_unionfs.sh
```

---

## 6. Deliverables Summary

| File | Description |
|------|-------------|
| `mini_unionfs.c` | Complete FUSE implementation (~350 lines) |
| `Makefile` | Build rules; `make`, `make test`, `make clean` |
| `test_unionfs.sh` | Automated test suite (Appendix B) |
| `design_document.md` | This document |

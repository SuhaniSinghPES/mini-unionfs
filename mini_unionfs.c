/*
 * mini_unionfs.c — Mini-UnionFS: A simplified Union File System in FUSE
 *
 * Usage: ./mini_unionfs <lower_dir> <upper_dir> <mount_point> [FUSE options]
 *
 * Implements:
 *   - Layer stacking:    upper_dir (read-write) over lower_dir (read-only)
 *   - Copy-on-Write:     lower files are copied to upper on first write
 *   - Whiteout files:    deletion of lower files creates upper/.wh.<name>
 *   - POSIX operations:  getattr, readdir, open, read, write, create,
 *                        unlink, mkdir, rmdir, truncate, utimens,
 *                        chmod, chown, access, readlink, symlink, release
 */

#define FUSE_USE_VERSION 31
#include <fuse.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/statvfs.h>
#include <limits.h>

/* -----------------------------------------------------------------------
 * Global state
 * --------------------------------------------------------------------- */

struct mini_unionfs_state {
    char *lower_dir;   /* read-only base layer  */
    char *upper_dir;   /* read-write upper layer */
};

#define UNIONFS_DATA \
    ((struct mini_unionfs_state *)fuse_get_context()->private_data)

/* -----------------------------------------------------------------------
 * Path helpers
 * --------------------------------------------------------------------- */

/** Concatenate base dir and FUSE-relative path into out (PATH_MAX bytes). */
static void full_path(char *out, const char *base, const char *path)
{
    snprintf(out, PATH_MAX, "%s%s", base, path);
}

/**
 * Build the whiteout marker path for a given FUSE path.
 *
 * FUSE path /dir/file.txt  →  upper_dir/dir/.wh.file.txt
 * FUSE path /file.txt      →  upper_dir/.wh.file.txt
 */
static void whiteout_path(char *out, const char *upper, const char *fuse_path)
{
    char tmp[PATH_MAX];
    snprintf(tmp, PATH_MAX, "%s", fuse_path);

    char *slash = strrchr(tmp, '/');
    /* FUSE paths always start with '/', so slash is never NULL. */
    char filename[NAME_MAX + 1];
    snprintf(filename, sizeof(filename), "%s", slash + 1);
    *slash = '\0'; /* tmp is now the directory portion; empty string for root */

    if (tmp[0] == '\0')
        snprintf(out, PATH_MAX, "%s/.wh.%s", upper, filename);
    else
        snprintf(out, PATH_MAX, "%s%s/.wh.%s", upper, tmp, filename);
}

/** Return 1 if a whiteout marker exists in upper_dir for fuse_path. */
static int is_whiteout(const char *fuse_path)
{
    char wh[PATH_MAX];
    struct stat st;
    whiteout_path(wh, UNIONFS_DATA->upper_dir, fuse_path);
    return lstat(wh, &st) == 0;
}

/**
 * Resolve a FUSE path to an actual filesystem path.
 *
 * Resolution order:
 *   1. If upper/.wh.<name> exists  → return -ENOENT  (whiteout)
 *   2. If upper/<path> exists      → resolved = upper/<path>
 *   3. If lower/<path> exists      → resolved = lower/<path>
 *   4. Otherwise                   → return -ENOENT
 */
static int resolve_path(const char *path, char *resolved)
{
    struct mini_unionfs_state *state = UNIONFS_DATA;
    struct stat st;
    char upper[PATH_MAX], lower[PATH_MAX];

    if (is_whiteout(path))
        return -ENOENT;

    full_path(upper, state->upper_dir, path);
    if (lstat(upper, &st) == 0) {
        strncpy(resolved, upper, PATH_MAX);
        return 0;
    }

    full_path(lower, state->lower_dir, path);
    if (lstat(lower, &st) == 0) {
        strncpy(resolved, lower, PATH_MAX);
        return 0;
    }

    return -ENOENT;
}

/* -----------------------------------------------------------------------
 * Directory utilities
 * --------------------------------------------------------------------- */

/**
 * Recursively create parent directories of fuse_path inside upper_dir.
 * Equivalent to: mkdir -p upper_dir/<dirname of fuse_path>
 */
static int ensure_upper_parent(const char *fuse_path)
{
    struct mini_unionfs_state *state = UNIONFS_DATA;
    char tmp[PATH_MAX];
    char *slash = NULL;

    /* Build upper_dir + dirname(fuse_path) */
    snprintf(tmp, PATH_MAX, "%s%s", state->upper_dir, fuse_path);
    slash = strrchr(tmp, '/');
    if (!slash || slash == tmp + strlen(state->upper_dir))
        return 0; /* parent is upper_dir root, which always exists */
    *slash = '\0';

    /* Walk the path and create each component */
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
                return -errno;
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
        return -errno;
    return 0;
}

/* -----------------------------------------------------------------------
 * Copy-on-Write
 * --------------------------------------------------------------------- */

/**
 * Copy a file from lower_dir to upper_dir (Copy-on-Write trigger).
 *
 * Does nothing if the file is already in upper_dir.
 * Returns 0 on success, negative errno on failure.
 */
static int cow_copy(const char *fuse_path)
{
    struct mini_unionfs_state *state = UNIONFS_DATA;
    char lower[PATH_MAX], upper[PATH_MAX];
    struct stat src_st;
    int src_fd, dst_fd, ret = 0;
    char buf[65536];
    ssize_t n;

    full_path(lower, state->lower_dir, fuse_path);
    full_path(upper, state->upper_dir, fuse_path);

    /* Already copied? */
    if (lstat(upper, &src_st) == 0)
        return 0;

    /* Must exist in lower */
    if (lstat(lower, &src_st) != 0)
        return -ENOENT;

    /* Ensure destination parent directory exists */
    ret = ensure_upper_parent(fuse_path);
    if (ret < 0)
        return ret;

    src_fd = open(lower, O_RDONLY);
    if (src_fd < 0)
        return -errno;

    dst_fd = open(upper, O_WRONLY | O_CREAT | O_TRUNC, src_st.st_mode);
    if (dst_fd < 0) {
        close(src_fd);
        return -errno;
    }

    while ((n = read(src_fd, buf, sizeof(buf))) > 0) {
        ssize_t written = 0;
        while (written < n) {
            ssize_t w = write(dst_fd, buf + written, (size_t)(n - written));
            if (w < 0) {
                ret = -errno;
                goto done;
            }
            written += w;
        }
    }
    if (n < 0)
        ret = -errno;

done:
    close(src_fd);
    close(dst_fd);
    return ret;
}

/**
 * Ensure a writable copy of fuse_path exists in upper_dir.
 * Only triggers CoW if the file is in lower but not yet in upper.
 */
static int cow_if_needed(const char *fuse_path)
{
    struct mini_unionfs_state *state = UNIONFS_DATA;
    char upper[PATH_MAX];
    struct stat st;

    full_path(upper, state->upper_dir, fuse_path);
    if (lstat(upper, &st) == 0)
        return 0; /* already writable */

    return cow_copy(fuse_path);
}

/* -----------------------------------------------------------------------
 * FUSE operations
 * --------------------------------------------------------------------- */

static int unionfs_getattr(const char *path, struct stat *stbuf,
                            struct fuse_file_info *fi)
{
    (void)fi;
    char resolved[PATH_MAX];
    int res = resolve_path(path, resolved);
    if (res < 0)
        return res;
    if (lstat(resolved, stbuf) < 0)
        return -errno;
    return 0;
}

static int unionfs_access(const char *path, int mask)
{
    char resolved[PATH_MAX];
    int res = resolve_path(path, resolved);
    if (res < 0)
        return res;
    if (access(resolved, mask) < 0)
        return -errno;
    return 0;
}

static int unionfs_readlink(const char *path, char *buf, size_t size)
{
    char resolved[PATH_MAX];
    int res = resolve_path(path, resolved);
    if (res < 0)
        return res;
    ssize_t r = readlink(resolved, buf, size - 1);
    if (r < 0)
        return -errno;
    buf[r] = '\0';
    return 0;
}

/**
 * readdir: produce a merged, deduplicated view of upper and lower dirs.
 *
 * Algorithm:
 *   Pass 1 – scan upper_dir:
 *     • If entry starts with ".wh." → add real name to whiteout_set
 *     • Otherwise → add to seen_set, call filler
 *   Pass 2 – scan lower_dir:
 *     • If name in whiteout_set → skip (hidden)
 *     • If name in seen_set     → skip (upper takes precedence)
 *     • Otherwise               → call filler
 */
static int unionfs_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                            off_t offset, struct fuse_file_info *fi,
                            enum fuse_readdir_flags flags)
{
    (void)offset; (void)fi; (void)flags;
    struct mini_unionfs_state *state = UNIONFS_DATA;
    char upper_path[PATH_MAX], lower_path[PATH_MAX];
    DIR *dp;
    struct dirent *de;

    full_path(upper_path, state->upper_dir, path);
    full_path(lower_path, state->lower_dir, path);

    /* Dynamic arrays for seen names and whiteout-hidden names */
    char **seen      = NULL; int seen_n      = 0;
    char **whiteouts = NULL; int whiteout_n  = 0;

    filler(buf, ".",  NULL, 0, 0);
    filler(buf, "..", NULL, 0, 0);

    /* --- Pass 1: upper_dir --- */
    dp = opendir(upper_path);
    if (dp) {
        while ((de = readdir(dp)) != NULL) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
                continue;

            if (strncmp(de->d_name, ".wh.", 4) == 0) {
                /* Whiteout marker — record the filename it hides */
                whiteouts = realloc(whiteouts,
                                    (size_t)(whiteout_n + 1) * sizeof(char *));
                whiteouts[whiteout_n++] = strdup(de->d_name + 4);
            } else {
                seen = realloc(seen,
                               (size_t)(seen_n + 1) * sizeof(char *));
                seen[seen_n++] = strdup(de->d_name);
                filler(buf, de->d_name, NULL, 0, 0);
            }
        }
        closedir(dp);
    }

    /* --- Pass 2: lower_dir --- */
    dp = opendir(lower_path);
    if (dp) {
        while ((de = readdir(dp)) != NULL) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
                continue;

            /* Skip if whiteout'd */
            int hidden = 0;
            for (int i = 0; i < whiteout_n; i++)
                if (!strcmp(whiteouts[i], de->d_name)) { hidden = 1; break; }
            if (hidden) continue;

            /* Skip if upper already has this entry */
            int already = 0;
            for (int i = 0; i < seen_n; i++)
                if (!strcmp(seen[i], de->d_name)) { already = 1; break; }
            if (already) continue;

            filler(buf, de->d_name, NULL, 0, 0);
        }
        closedir(dp);
    }

    for (int i = 0; i < seen_n;     i++) free(seen[i]);
    for (int i = 0; i < whiteout_n; i++) free(whiteouts[i]);
    free(seen);
    free(whiteouts);
    return 0;
}

/**
 * open: trigger CoW when opening a lower-only file for writing.
 * Stores the real file descriptor in fi->fh for use by read/write/release.
 */
static int unionfs_open(const char *path, struct fuse_file_info *fi)
{
    struct mini_unionfs_state *state = UNIONFS_DATA;
    char upper[PATH_MAX], lower[PATH_MAX];
    struct stat st;

    /* CoW: if opening for write and file is only in lower, copy it up */
    if ((fi->flags & O_ACCMODE) != O_RDONLY) {
        full_path(upper, state->upper_dir, path);
        full_path(lower, state->lower_dir, path);
        if (lstat(upper, &st) != 0 && lstat(lower, &st) == 0) {
            int r = cow_copy(path);
            if (r < 0)
                return r;
        }
    }

    char resolved[PATH_MAX];
    int res = resolve_path(path, resolved);
    if (res < 0)
        return res;

    int fd = open(resolved, fi->flags);
    if (fd < 0)
        return -errno;

    fi->fh = (uint64_t)fd;
    return 0;
}

static int unionfs_read(const char *path, char *buf, size_t size, off_t offset,
                         struct fuse_file_info *fi)
{
    (void)path;
    int res = (int)pread((int)fi->fh, buf, size, offset);
    if (res < 0)
        return -errno;
    return res;
}

static int unionfs_write(const char *path, const char *buf, size_t size,
                          off_t offset, struct fuse_file_info *fi)
{
    (void)path;
    int res = (int)pwrite((int)fi->fh, buf, size, offset);
    if (res < 0)
        return -errno;
    return res;
}

static int unionfs_release(const char *path, struct fuse_file_info *fi)
{
    (void)path;
    close((int)fi->fh);
    return 0;
}

/** create: always create new files in upper_dir. */
static int unionfs_create(const char *path, mode_t mode,
                           struct fuse_file_info *fi)
{
    char upper[PATH_MAX];
    full_path(upper, UNIONFS_DATA->upper_dir, path);

    int r = ensure_upper_parent(path);
    if (r < 0)
        return r;

    int fd = open(upper, fi->flags | O_CREAT, mode);
    if (fd < 0)
        return -errno;

    fi->fh = (uint64_t)fd;
    return 0;
}

/**
 * unlink:
 *   - File exists in upper only  → physical unlink in upper
 *   - File exists in lower only  → create whiteout in upper
 *   - File exists in both        → unlink from upper, create whiteout
 */
static int unionfs_unlink(const char *path)
{
    struct mini_unionfs_state *state = UNIONFS_DATA;
    char upper[PATH_MAX], lower[PATH_MAX], wh[PATH_MAX];
    struct stat st;
    int in_upper, in_lower;

    full_path(upper, state->upper_dir, path);
    full_path(lower, state->lower_dir, path);
    whiteout_path(wh, state->upper_dir, path);

    in_upper = (lstat(upper, &st) == 0);
    in_lower = (lstat(lower, &st) == 0);

    if (!in_upper && !in_lower)
        return -ENOENT;

    if (in_upper) {
        if (unlink(upper) < 0)
            return -errno;
    }

    /* If the file lives in the lower layer, create a whiteout so it stays hidden */
    if (in_lower) {
        int r = ensure_upper_parent(path);
        if (r < 0)
            return r;
        int fd = open(wh, O_CREAT | O_WRONLY, 0000);
        if (fd < 0)
            return -errno;
        close(fd);
    }

    return 0;
}

/** mkdir: always create new directories in upper_dir. */
static int unionfs_mkdir(const char *path, mode_t mode)
{
    char upper[PATH_MAX];
    full_path(upper, UNIONFS_DATA->upper_dir, path);

    int r = ensure_upper_parent(path);
    if (r < 0)
        return r;

    if (mkdir(upper, mode) < 0)
        return -errno;
    return 0;
}

/**
 * rmdir: remove from upper if present, create whiteout if also in lower.
 */
static int unionfs_rmdir(const char *path)
{
    struct mini_unionfs_state *state = UNIONFS_DATA;
    char upper[PATH_MAX], lower[PATH_MAX], wh[PATH_MAX];
    struct stat st;

    full_path(upper, state->upper_dir, path);
    full_path(lower, state->lower_dir, path);
    whiteout_path(wh, state->upper_dir, path);

    if (lstat(upper, &st) == 0) {
        if (rmdir(upper) < 0)
            return -errno;
    }

    /* If directory is in lower, create a whiteout marker */
    if (lstat(lower, &st) == 0) {
        int r = ensure_upper_parent(path);
        if (r < 0)
            return r;
        int fd = open(wh, O_CREAT | O_WRONLY, 0000);
        if (fd >= 0)
            close(fd);
    }

    return 0;
}

static int unionfs_truncate(const char *path, off_t size,
                             struct fuse_file_info *fi)
{
    if (fi && fi->fh) {
        if (ftruncate((int)fi->fh, size) < 0)
            return -errno;
        return 0;
    }

    int r = cow_if_needed(path);
    if (r < 0)
        return r;

    char upper[PATH_MAX];
    full_path(upper, UNIONFS_DATA->upper_dir, path);
    if (truncate(upper, size) < 0)
        return -errno;
    return 0;
}

static int unionfs_utimens(const char *path, const struct timespec ts[2],
                             struct fuse_file_info *fi)
{
    (void)fi;
    int r = cow_if_needed(path);
    if (r < 0)
        return r;

    char upper[PATH_MAX];
    full_path(upper, UNIONFS_DATA->upper_dir, path);
    if (utimensat(0, upper, ts, AT_SYMLINK_NOFOLLOW) < 0)
        return -errno;
    return 0;
}

static int unionfs_chmod(const char *path, mode_t mode,
                          struct fuse_file_info *fi)
{
    (void)fi;
    int r = cow_if_needed(path);
    if (r < 0)
        return r;

    char upper[PATH_MAX];
    full_path(upper, UNIONFS_DATA->upper_dir, path);
    if (chmod(upper, mode) < 0)
        return -errno;
    return 0;
}

static int unionfs_chown(const char *path, uid_t uid, gid_t gid,
                          struct fuse_file_info *fi)
{
    (void)fi;
    int r = cow_if_needed(path);
    if (r < 0)
        return r;

    char upper[PATH_MAX];
    full_path(upper, UNIONFS_DATA->upper_dir, path);
    if (lchown(upper, uid, gid) < 0)
        return -errno;
    return 0;
}

static int unionfs_symlink(const char *target, const char *linkpath)
{
    char upper[PATH_MAX];
    full_path(upper, UNIONFS_DATA->upper_dir, linkpath);

    int r = ensure_upper_parent(linkpath);
    if (r < 0)
        return r;

    if (symlink(target, upper) < 0)
        return -errno;
    return 0;
}

static int unionfs_statfs(const char *path, struct statvfs *stbuf)
{
    (void)path;
    char upper[PATH_MAX];
    full_path(upper, UNIONFS_DATA->upper_dir, "/");
    if (statvfs(upper, stbuf) < 0)
        return -errno;
    return 0;
}

/* -----------------------------------------------------------------------
 * Operation table
 * --------------------------------------------------------------------- */

static struct fuse_operations unionfs_oper = {
    .getattr    = unionfs_getattr,
    .access     = unionfs_access,
    .readlink   = unionfs_readlink,
    .readdir    = unionfs_readdir,
    .open       = unionfs_open,
    .read       = unionfs_read,
    .write      = unionfs_write,
    .release    = unionfs_release,
    .create     = unionfs_create,
    .unlink     = unionfs_unlink,
    .mkdir      = unionfs_mkdir,
    .rmdir      = unionfs_rmdir,
    .truncate   = unionfs_truncate,
    .utimens    = unionfs_utimens,
    .chmod      = unionfs_chmod,
    .chown      = unionfs_chown,
    .symlink    = unionfs_symlink,
    .statfs     = unionfs_statfs,
};

/* -----------------------------------------------------------------------
 * Entry point
 * --------------------------------------------------------------------- */

int main(int argc, char *argv[])
{
    if (argc < 4) {
        fprintf(stderr,
                "Usage: %s <lower_dir> <upper_dir> <mount_point> [FUSE options]\n",
                argv[0]);
        return 1;
    }

    struct mini_unionfs_state *state =
        calloc(1, sizeof(struct mini_unionfs_state));
    if (!state) {
        perror("calloc");
        return 1;
    }

    state->lower_dir = realpath(argv[1], NULL);
    state->upper_dir = realpath(argv[2], NULL);

    if (!state->lower_dir || !state->upper_dir) {
        fprintf(stderr, "Error: could not resolve lower_dir or upper_dir: %s\n",
                strerror(errno));
        free(state->lower_dir);
        free(state->upper_dir);
        free(state);
        return 1;
    }

    /* Build FUSE argv: program_name  mount_point  [extra FUSE options] */
    int fuse_argc = 0;
    char **fuse_argv = malloc((size_t)(argc - 1) * sizeof(char *));
    if (!fuse_argv) { perror("malloc"); return 1; }

    fuse_argv[fuse_argc++] = argv[0];         /* program name */
    fuse_argv[fuse_argc++] = argv[3];         /* mount point  */
    for (int i = 4; i < argc; i++)
        fuse_argv[fuse_argc++] = argv[i];     /* optional FUSE flags */

    int ret = fuse_main(fuse_argc, fuse_argv, &unionfs_oper, state);

    free(state->lower_dir);
    free(state->upper_dir);
    free(state);
    free(fuse_argv);
    return ret;
}

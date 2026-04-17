/*
 * mini_unionfs.c — Mini Union File System using FUSE 2.9
 *
 * Stacks a read-write upper_dir on top of a read-only lower_dir and
 * exposes a merged view at the mount point, implementing:
 *
 *   Layer Stacking  : merged view; upper takes precedence over lower
 *   Copy-on-Write   : lower files copied to upper before modification
 *   Whiteout Files  : deletions masked via upper/.wh.<name>
 *   POSIX ops       : getattr, readdir, open, read, write, create,
 *                     unlink, mkdir, rmdir, truncate, utimens, chmod,
 *                     chown, rename, symlink, readlink, statfs, access
 *
 * Build:
 *   gcc -Wall -Wextra -O2 -D_FILE_OFFSET_BITS=64 \
 *       $(pkg-config --cflags fuse) \
 *       -o mini_unionfs mini_unionfs.c \
 *       $(pkg-config --libs fuse)
 *
 * Usage:
 *   ./mini_unionfs <lower_dir> <upper_dir> <mount_point> [FUSE opts]
 *   ./mini_unionfs ./lower ./upper ./mnt -f     # foreground/debug
 */

#define FUSE_USE_VERSION 26          /* FUSE 2.6 API — kernel >= 2.6.14 */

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
#include <libgen.h>

/* ================================================================
 * Constants & Global State
 * ================================================================ */

#define MAX_PATH  4096
#define WH_PREFIX ".wh."

struct mini_unionfs_state {
    char *lower_dir;   /* absolute path — read-only base layer  */
    char *upper_dir;   /* absolute path — read-write top layer  */
};

#define UNIONFS_DATA \
    ((struct mini_unionfs_state *) fuse_get_context()->private_data)

/* ================================================================
 * Path Helpers
 * ================================================================ */

/* Join base + vpath into out[MAX_PATH]. Returns 0 or -ENAMETOOLONG. */
static int build_path(const char *base, const char *vpath, char *out)
{
    int n = snprintf(out, MAX_PATH, "%s%s", base, vpath);
    return (n < 0 || n >= MAX_PATH) ? -ENAMETOOLONG : 0;
}

/*
 * Build the whiteout path for vpath inside upper_dir.
 * E.g. vpath="/dir/file.txt" → upper_dir/dir/.wh.file.txt
 */
static int build_whiteout_path(const char *upper_dir,
                               const char *vpath, char *out)
{
    char td[MAX_PATH], tb[MAX_PATH];
    strncpy(td, vpath, MAX_PATH-1); td[MAX_PATH-1] = '\0';
    strncpy(tb, vpath, MAX_PATH-1); tb[MAX_PATH-1] = '\0';

    char *dir  = dirname(td);
    char *base = basename(tb);
    int n;

    if (!strcmp(dir, "/") || !strcmp(dir, "."))
        n = snprintf(out, MAX_PATH, "%s/" WH_PREFIX "%s", upper_dir, base);
    else
        n = snprintf(out, MAX_PATH, "%s%s/" WH_PREFIX "%s",
                     upper_dir, dir, base);

    return (n < 0 || n >= MAX_PATH) ? -ENAMETOOLONG : 0;
}

static int is_whiteout_name(const char *name)
{
    return strncmp(name, WH_PREFIX, strlen(WH_PREFIX)) == 0;
}

/* ================================================================
 * Path Resolution
 * ================================================================ */

/*
 * resolve_path — map virtual path to a real host path.
 *
 *  1. upper/.wh.<n> exists  →  file is deleted  →  -ENOENT
 *  2. upper/<vpath> exists  →  resolved = upper path
 *  3. lower/<vpath> exists  →  resolved = lower path
 *  4.                           -ENOENT
 */
static int resolve_path(const char *vpath, char *resolved)
{
    struct mini_unionfs_state *s = UNIONFS_DATA;
    struct stat st;
    char p[MAX_PATH];

    /* 1. Whiteout? */
    if (build_whiteout_path(s->upper_dir, vpath, p) == 0)
        if (lstat(p, &st) == 0)
            return -ENOENT;

    /* 2. Upper */
    if (build_path(s->upper_dir, vpath, p) == 0)
        if (lstat(p, &st) == 0) {
            strncpy(resolved, p, MAX_PATH-1);
            resolved[MAX_PATH-1] = '\0';
            return 0;
        }

    /* 3. Lower */
    if (build_path(s->lower_dir, vpath, p) == 0)
        if (lstat(p, &st) == 0) {
            strncpy(resolved, p, MAX_PATH-1);
            resolved[MAX_PATH-1] = '\0';
            return 0;
        }

    return -ENOENT;
}

static int is_in_upper(const char *vpath)
{
    struct mini_unionfs_state *s = UNIONFS_DATA;
    struct stat st; char p[MAX_PATH];
    return build_path(s->upper_dir, vpath, p) == 0 && lstat(p, &st) == 0;
}

static int is_in_lower(const char *vpath)
{
    struct mini_unionfs_state *s = UNIONFS_DATA;
    struct stat st; char p[MAX_PATH];
    return build_path(s->lower_dir, vpath, p) == 0 && lstat(p, &st) == 0;
}

/* ================================================================
 * Copy-on-Write Engine
 * ================================================================ */

/* mkdir -p for the parent directory of upper_file_path */
static int ensure_parent_dirs(const char *upper_file_path)
{
    char path[MAX_PATH];
    strncpy(path, upper_file_path, MAX_PATH-1);
    path[MAX_PATH-1] = '\0';
    char *dir = dirname(path);
    if (!dir || !strcmp(dir, ".") || !strcmp(dir, "/")) return 0;

    char build[MAX_PATH];
    strncpy(build, dir, MAX_PATH-1); build[MAX_PATH-1] = '\0';

    for (char *p = build + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(build, 0755) == -1 && errno != EEXIST) return -errno;
            *p = '/';
        }
    }
    if (mkdir(build, 0755) == -1 && errno != EEXIST) return -errno;
    return 0;
}

/* Byte-for-byte file copy preserving permissions */
static int copy_file_contents(const char *src, const char *dst)
{
    struct stat st;
    if (lstat(src, &st) == -1) return -errno;

    int rfd = open(src, O_RDONLY);
    if (rfd == -1) return -errno;
    int wfd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, st.st_mode);
    if (wfd == -1) { int e=errno; close(rfd); return -e; }

    char buf[65536];
    ssize_t n;
    int ret = 0;
    while ((n = read(rfd, buf, sizeof(buf))) > 0) {
        char *p = buf; ssize_t left = n;
        while (left > 0) {
            ssize_t w = write(wfd, p, (size_t)left);
            if (w == -1) { ret = -errno; goto done; }
            p += w; left -= w;
        }
    }
    if (n == -1) ret = -errno;
done:
    close(rfd); close(wfd);
    return ret;
}

/*
 * cow_copy_up — copy vpath from lower to upper before modification.
 * No-op if already in upper. Handles files, directories, symlinks.
 */
static int cow_copy_up(const char *vpath)
{
    struct mini_unionfs_state *s = UNIONFS_DATA;
    if (is_in_upper(vpath)) return 0;
    if (!is_in_lower(vpath)) return -ENOENT;

    char lp[MAX_PATH], up[MAX_PATH];
    if (build_path(s->lower_dir, vpath, lp) != 0) return -ENAMETOOLONG;
    if (build_path(s->upper_dir, vpath, up) != 0) return -ENAMETOOLONG;

    int ret = ensure_parent_dirs(up);
    if (ret != 0) return ret;

    struct stat st;
    if (lstat(lp, &st) == -1) return -errno;

    if      (S_ISREG(st.st_mode)) return copy_file_contents(lp, up);
    else if (S_ISDIR(st.st_mode)) {
        if (mkdir(up, st.st_mode) == -1 && errno != EEXIST) return -errno;
    } else if (S_ISLNK(st.st_mode)) {
        char tgt[MAX_PATH];
        ssize_t len = readlink(lp, tgt, sizeof(tgt)-1);
        if (len == -1) return -errno;
        tgt[len] = '\0';
        if (symlink(tgt, up) == -1) return -errno;
    }
    return 0;
}

/* ================================================================
 * FUSE Callbacks  (FUSE 2.x / FUSE_USE_VERSION 26)
 * ================================================================ */

static int unionfs_getattr(const char *vpath, struct stat *stbuf)
{
    char r[MAX_PATH];
    int ret = resolve_path(vpath, r);
    if (ret) return ret;
    return lstat(r, stbuf) == -1 ? -errno : 0;
}

static int unionfs_readdir(const char *vpath, void *buf,
                           fuse_fill_dir_t filler, off_t offset,
                           struct fuse_file_info *fi)
{
    (void)offset; (void)fi;
    struct mini_unionfs_state *s = UNIONFS_DATA;
    char up[MAX_PATH], lp[MAX_PATH];

    /* Track names seen from upper (to avoid duplicate / whited-out entries) */
    char **seen = NULL; int sc = 0, scap = 0;
#define SEEN_ADD(n) do { \
    if (sc == scap) { scap = scap ? scap*2 : 16; \
        seen = realloc(seen, (size_t)scap * sizeof(char*)); } \
    seen[sc++] = strdup(n); } while(0)

    filler(buf, ".",  NULL, 0);
    filler(buf, "..", NULL, 0);

    /* ── upper layer ── */
    if (build_path(s->upper_dir, vpath, up) == 0) {
        DIR *dp = opendir(up);
        if (dp) {
            struct dirent *de;
            while ((de = readdir(dp))) {
                if (!strcmp(de->d_name,".") || !strcmp(de->d_name,"..")) continue;
                SEEN_ADD(de->d_name);
                if (is_whiteout_name(de->d_name)) continue;   /* hide wh markers */
                struct stat st;
                char full[MAX_PATH*2];
                snprintf(full, sizeof(full), "%s/%s", up, de->d_name);
                lstat(full, &st);
                filler(buf, de->d_name, &st, 0);
            }
            closedir(dp);
        }
    }

    /* ── lower layer ── */
    if (build_path(s->lower_dir, vpath, lp) == 0) {
        DIR *dp = opendir(lp);
        if (dp) {
            struct dirent *de;
            while ((de = readdir(dp))) {
                if (!strcmp(de->d_name,".") || !strcmp(de->d_name,"..")) continue;
                char whn[MAX_PATH];
                snprintf(whn, sizeof(whn), WH_PREFIX "%s", de->d_name);
                int skip = 0;
                for (int i = 0; i < sc; i++)
                    if (!strcmp(seen[i], de->d_name) || !strcmp(seen[i], whn))
                        { skip = 1; break; }
                if (skip) continue;
                struct stat st;
                char full[MAX_PATH*2];
                snprintf(full, sizeof(full), "%s/%s", lp, de->d_name);
                lstat(full, &st);
                filler(buf, de->d_name, &st, 0);
            }
            closedir(dp);
        }
    }

    for (int i = 0; i < sc; i++) free(seen[i]);
    free(seen);
#undef SEEN_ADD
    return 0;
}

/*
 * open — resolve path (CoW if needed), then open a persistent fd.
 *
 * We store the real host fd in fi->fh so that read/write/release
 * can use it directly. This avoids re-opening on every read call,
 * which triggers ENOSYS on older kernel+FUSE2 combinations when
 * the second read() after EOF is issued.
 */
static int unionfs_open(const char *vpath, struct fuse_file_info *fi)
{
    int write_intent = (fi->flags & O_WRONLY) || (fi->flags & O_RDWR) ||
                       (fi->flags & O_APPEND) || (fi->flags & O_TRUNC);

    if (write_intent) {
        int ret = cow_copy_up(vpath);
        if (ret && ret != -ENOENT) return ret;
    }

    char r[MAX_PATH];
    int ret = resolve_path(vpath, r);
    if (ret) return ret;

    /* Open with caller's flags, but ensure writable path is in upper */
    int fd = open(r, fi->flags & ~O_NOFOLLOW);
    if (fd == -1) return -errno;

    fi->fh = (uint64_t)fd;   /* persist fd across read/write/release */
    return 0;
}

/* release — close the persistent fd opened in unionfs_open */
static int unionfs_release(const char *vpath, struct fuse_file_info *fi)
{
    (void)vpath;
    if (fi->fh) {
        close((int)fi->fh);
        fi->fh = 0;
    }
    return 0;
}

/*
 * read — use the persistent fd from fi->fh with pread.
 *
 * Falls back to re-resolving + opening if fh is 0 (defensive).
 */
static int unionfs_read(const char *vpath, char *buf, size_t size,
                        off_t offset, struct fuse_file_info *fi)
{
    int fd;
    int close_after = 0;

    if (fi && fi->fh) {
        fd = (int)fi->fh;
    } else {
        char r[MAX_PATH];
        int ret = resolve_path(vpath, r);
        if (ret) return ret;
        fd = open(r, O_RDONLY);
        if (fd == -1) return -errno;
        close_after = 1;
    }

    ssize_t res = pread(fd, buf, size, offset);
    if (close_after) close(fd);
    return res == -1 ? -errno : (int)res;
}

/*
 * write — use the persistent fd from fi->fh with pwrite.
 *
 * Falls back to re-opening from upper if fh is 0.
 */
static int unionfs_write(const char *vpath, const char *buf, size_t size,
                         off_t offset, struct fuse_file_info *fi)
{
    struct mini_unionfs_state *s = UNIONFS_DATA;
    int fd;
    int close_after = 0;

    if (fi && fi->fh) {
        fd = (int)fi->fh;
    } else {
        /* Defensive: CoW then open */
        int ret = cow_copy_up(vpath);
        if (ret && ret != -ENOENT) return ret;
        char up[MAX_PATH];
        if (build_path(s->upper_dir, vpath, up)) return -ENAMETOOLONG;
        fd = open(up, O_WRONLY);
        if (fd == -1) return -errno;
        close_after = 1;
    }

    ssize_t res = pwrite(fd, buf, size, offset);
    if (close_after) close(fd);
    return res == -1 ? -errno : (int)res;
}

/*
 * create — create the file in upper, open a persistent fd, store in fi->fh.
 */
static int unionfs_create(const char *vpath, mode_t mode,
                          struct fuse_file_info *fi)
{
    struct mini_unionfs_state *s = UNIONFS_DATA;
    char up[MAX_PATH], wh[MAX_PATH];
    if (build_path(s->upper_dir, vpath, up)) return -ENAMETOOLONG;

    int ret = ensure_parent_dirs(up);
    if (ret) return ret;

    /* Remove any stale whiteout for this name */
    if (build_whiteout_path(s->upper_dir, vpath, wh) == 0) unlink(wh);

    int fd = open(up, O_CREAT | O_WRONLY | O_TRUNC, mode);
    if (fd == -1) return -errno;

    fi->fh = (uint64_t)fd;
    return 0;
}

static int unionfs_unlink(const char *vpath)
{
    struct mini_unionfs_state *s = UNIONFS_DATA;
    char up[MAX_PATH], wh[MAX_PATH];
    if (build_path(s->upper_dir, vpath, up)) return -ENAMETOOLONG;
    if (build_whiteout_path(s->upper_dir, vpath, wh)) return -ENAMETOOLONG;

    int in_u = is_in_upper(vpath);
    int in_l = is_in_lower(vpath);
    if (!in_u && !in_l) return -ENOENT;

    if (in_u && unlink(up) == -1) return -errno;

    if (in_l) {
        int ret = ensure_parent_dirs(wh);
        if (ret) return ret;
        int fd = open(wh, O_CREAT | O_WRONLY, 0000);
        if (fd == -1) return -errno;
        close(fd);
    }
    return 0;
}

static int unionfs_mkdir(const char *vpath, mode_t mode)
{
    struct mini_unionfs_state *s = UNIONFS_DATA;
    char up[MAX_PATH];
    if (build_path(s->upper_dir, vpath, up)) return -ENAMETOOLONG;
    int ret = ensure_parent_dirs(up);
    if (ret) return ret;
    return mkdir(up, mode) == -1 ? -errno : 0;
}

static int unionfs_rmdir(const char *vpath)
{
    struct mini_unionfs_state *s = UNIONFS_DATA;
    if (is_in_upper(vpath)) {
        char up[MAX_PATH];
        if (build_path(s->upper_dir, vpath, up)) return -ENAMETOOLONG;
        if (rmdir(up) == -1) return -errno;
    }
    if (is_in_lower(vpath)) {
        char wh[MAX_PATH];
        if (build_whiteout_path(s->upper_dir, vpath, wh) == 0) {
            ensure_parent_dirs(wh);
            int fd = open(wh, O_CREAT | O_WRONLY, 0000);
            if (fd != -1) close(fd);
        }
    }
    return 0;
}

static int unionfs_truncate(const char *vpath, off_t size)
{
    struct mini_unionfs_state *s = UNIONFS_DATA;
    int ret = cow_copy_up(vpath);
    if (ret && ret != -ENOENT) return ret;
    char up[MAX_PATH];
    if (build_path(s->upper_dir, vpath, up)) return -ENAMETOOLONG;
    return truncate(up, size) == -1 ? -errno : 0;
}

static int unionfs_utimens(const char *vpath, const struct timespec tv[2])
{
    struct mini_unionfs_state *s = UNIONFS_DATA;
    int ret = cow_copy_up(vpath);
    if (ret && ret != -ENOENT) return ret;
    char up[MAX_PATH];
    if (build_path(s->upper_dir, vpath, up)) return -ENAMETOOLONG;
    return utimensat(AT_FDCWD, up, tv, AT_SYMLINK_NOFOLLOW) == -1 ? -errno : 0;
}

static int unionfs_chmod(const char *vpath, mode_t mode)
{
    struct mini_unionfs_state *s = UNIONFS_DATA;
    int ret = cow_copy_up(vpath);
    if (ret && ret != -ENOENT) return ret;
    char up[MAX_PATH];
    if (build_path(s->upper_dir, vpath, up)) return -ENAMETOOLONG;
    return chmod(up, mode) == -1 ? -errno : 0;
}

static int unionfs_chown(const char *vpath, uid_t uid, gid_t gid)
{
    struct mini_unionfs_state *s = UNIONFS_DATA;
    int ret = cow_copy_up(vpath);
    if (ret && ret != -ENOENT) return ret;
    char up[MAX_PATH];
    if (build_path(s->upper_dir, vpath, up)) return -ENAMETOOLONG;
    return lchown(up, uid, gid) == -1 ? -errno : 0;
}

static int unionfs_rename(const char *from, const char *to)
{
    struct mini_unionfs_state *s = UNIONFS_DATA;
    int ret = cow_copy_up(from);
    if (ret && ret != -ENOENT) return ret;

    char uf[MAX_PATH], ut[MAX_PATH];
    if (build_path(s->upper_dir, from, uf)) return -ENAMETOOLONG;
    if (build_path(s->upper_dir, to,   ut)) return -ENAMETOOLONG;

    ret = ensure_parent_dirs(ut);
    if (ret) return ret;
    if (rename(uf, ut) == -1) return -errno;

    if (is_in_lower(from)) {
        char wh[MAX_PATH];
        if (build_whiteout_path(s->upper_dir, from, wh) == 0) {
            ensure_parent_dirs(wh);
            int fd = open(wh, O_CREAT | O_WRONLY, 0000);
            if (fd != -1) close(fd);
        }
    }
    return 0;
}

static int unionfs_symlink(const char *target, const char *vpath)
{
    struct mini_unionfs_state *s = UNIONFS_DATA;
    char up[MAX_PATH];
    if (build_path(s->upper_dir, vpath, up)) return -ENAMETOOLONG;
    int ret = ensure_parent_dirs(up);
    if (ret) return ret;
    return symlink(target, up) == -1 ? -errno : 0;
}

static int unionfs_readlink(const char *vpath, char *buf, size_t size)
{
    char r[MAX_PATH];
    int ret = resolve_path(vpath, r);
    if (ret) return ret;
    ssize_t len = readlink(r, buf, size-1);
    if (len == -1) return -errno;
    buf[len] = '\0';
    return 0;
}

static int unionfs_statfs(const char *vpath, struct statvfs *stbuf)
{
    (void)vpath;
    struct mini_unionfs_state *s = UNIONFS_DATA;
    return statvfs(s->upper_dir, stbuf) == -1 ? -errno : 0;
}

static int unionfs_access(const char *vpath, int mask)
{
    char r[MAX_PATH];
    int ret = resolve_path(vpath, r);
    if (ret) return ret;
    return access(r, mask) == -1 ? -errno : 0;
}

/* ================================================================
 * Operations Table
 * ================================================================ */

static struct fuse_operations unionfs_oper = {
    .getattr   = unionfs_getattr,
    .readdir   = unionfs_readdir,
    .open      = unionfs_open,
    .release   = unionfs_release,
    .read      = unionfs_read,
    .write     = unionfs_write,
    .create    = unionfs_create,
    .unlink    = unionfs_unlink,
    .mkdir     = unionfs_mkdir,
    .rmdir     = unionfs_rmdir,
    .truncate  = unionfs_truncate,
    .utimens   = unionfs_utimens,
    .chmod     = unionfs_chmod,
    .chown     = unionfs_chown,
    .rename    = unionfs_rename,
    .symlink   = unionfs_symlink,
    .readlink  = unionfs_readlink,
    .statfs    = unionfs_statfs,
    .access    = unionfs_access,
};

/* ================================================================
 * Entry Point
 * ================================================================ */

static void usage(const char *prog)
{
    fprintf(stderr,
        "\nMini-UnionFS — simplified union filesystem via FUSE\n\n"
        "Usage:\n"
        "  %s <lower_dir> <upper_dir> <mount_point> [FUSE options]\n\n"
        "Arguments:\n"
        "  lower_dir    Read-only base layer  (image / base layer)\n"
        "  upper_dir    Read-write top layer   (container / working layer)\n"
        "  mount_point  Directory for the merged view\n\n"
        "Common FUSE options:\n"
        "  -f   Run in foreground  (useful for debugging)\n"
        "  -s   Single-threaded mode\n"
        "  -d   Enable FUSE debug output (very verbose)\n\n"
        "Example:\n"
        "  mkdir -p lower upper mnt\n"
        "  echo 'hello' > lower/base.txt\n"
        "  %s lower upper mnt -f\n\n",
        prog, prog);
}

int main(int argc, char *argv[])
{
    if (argc < 4) { usage(argv[0]); return 1; }

    struct mini_unionfs_state *state = calloc(1, sizeof(*state));
    if (!state) { perror("calloc"); return 1; }

    state->lower_dir = realpath(argv[1], NULL);
    state->upper_dir = realpath(argv[2], NULL);

    if (!state->lower_dir || !state->upper_dir) {
        fprintf(stderr, "Error: cannot resolve lower_dir or upper_dir.\n");
        free(state->lower_dir); free(state->upper_dir); free(state);
        return 1;
    }

    fprintf(stderr, "[mini_unionfs] lower : %s\n", state->lower_dir);
    fprintf(stderr, "[mini_unionfs] upper : %s\n", state->upper_dir);
    fprintf(stderr, "[mini_unionfs] mount : %s\n", argv[3]);

    /* Rebuild argv for fuse_main: strip lower_dir and upper_dir */
    int fuse_argc = argc - 2;
    char **fuse_argv = malloc((size_t)fuse_argc * sizeof(char *));
    if (!fuse_argv) { perror("malloc"); return 1; }

    fuse_argv[0] = argv[0];     /* program name */
    fuse_argv[1] = argv[3];     /* mount point  */
    for (int i = 2; i < fuse_argc; i++)
        fuse_argv[i] = argv[i + 2];   /* remaining FUSE options */

    int ret = fuse_main(fuse_argc, fuse_argv, &unionfs_oper, state);

    free(fuse_argv);
    free(state->lower_dir); free(state->upper_dir); free(state);
    return ret;
}

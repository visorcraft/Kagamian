/*
 * kag_fs.c — Hardened filesystem, private dir, atomic O_NOFOLLOW writes & ID checks.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "kag_fs.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif

static void set_fs_err(char *err, size_t err_cap, const char *fmt, ...) {
    if (!err || err_cap == 0) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, err_cap, fmt, ap);
    va_end(ap);
}

int kag_random_bytes(uint8_t *buf, size_t len) {
    if (!buf && len > 0) {
        errno = EINVAL;
        return -1;
    }
    if (len == 0) return 0;
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    size_t got = 0;
    while (got < len) {
        ssize_t r = read(fd, buf + got, len - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            int saved = errno;
            close(fd);
            errno = saved;
            return -1;
        }
        if (r == 0) {
            close(fd);
            errno = EIO;
            return -1;
        }
        got += (size_t)r;
    }
    close(fd);
    return 0;
}

int kag_random_hex(char *out, size_t nbytes) {
    static const char hex[] = "0123456789abcdef";
    if (!out) {
        errno = EINVAL;
        return -1;
    }
    if (nbytes == 0) {
        out[0] = '\0';
        return 0;
    }
    uint8_t stack_raw[64];
    uint8_t *raw = (nbytes <= sizeof(stack_raw)) ? stack_raw : (uint8_t *)malloc(nbytes);
    if (!raw) return -1;
    if (kag_random_bytes(raw, nbytes) != 0) {
        int saved = errno;
        if (raw != stack_raw) free(raw);
        errno = saved;
        return -1;
    }
    for (size_t i = 0; i < nbytes; i++) {
        out[i * 2]     = hex[(raw[i] >> 4) & 0x0F];
        out[i * 2 + 1] = hex[raw[i] & 0x0F];
    }
    out[nbytes * 2] = '\0';
    if (raw != stack_raw) free(raw);
    return 0;
}

static const char *get_tmpdir(void) {
    const char *td = getenv("TMPDIR");
    if (td && td[0] == '/') return td;
    return "/tmp";
}

/* Normalize an absolute or relative path (collapsing //, /., /.. syntactically)
 * and expanding leading ~/ via HOME. */
static int normalize_path_abs(const char *in, char *out, size_t cap) {
    if (!in || !in[0] || !out || cap < 2) {
        errno = EINVAL;
        return -1;
    }
    char expanded[PATH_MAX];
    if (in[0] == '~' && (in[1] == '/' || in[1] == '\0')) {
        const char *home = getenv("HOME");
        if (!home || !home[0]) {
            errno = EINVAL;
            return -1;
        }
        int n = snprintf(expanded, sizeof(expanded), "%s%s", home, in + 1);
        if (n < 0 || (size_t)n >= sizeof(expanded)) {
            errno = ENAMETOOLONG;
            return -1;
        }
    } else if (in[0] != '/') {
        char cwd[PATH_MAX];
        if (!getcwd(cwd, sizeof(cwd))) return -1;
        int n = snprintf(expanded, sizeof(expanded), "%s/%s", cwd, in);
        if (n < 0 || (size_t)n >= sizeof(expanded)) {
            errno = ENAMETOOLONG;
            return -1;
        }
    } else {
        size_t l = strlen(in);
        if (l >= sizeof(expanded)) {
            errno = ENAMETOOLONG;
            return -1;
        }
        memcpy(expanded, in, l + 1);
    }

    /* Syntactic path normalization. */
    const char *segs[256];
    size_t seg_lens[256];
    size_t nsegs = 0;

    const char *p = expanded;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != '/') p++;
        size_t slen = (size_t)(p - start);
        if (slen == 1 && start[0] == '.') {
            continue;
        }
        if (slen == 2 && start[0] == '.' && start[1] == '.') {
            if (nsegs > 0) nsegs--;
            continue;
        }
        if (nsegs >= 256) {
            errno = ENAMETOOLONG;
            return -1;
        }
        segs[nsegs] = start;
        seg_lens[nsegs] = slen;
        nsegs++;
    }

    if (nsegs == 0) {
        out[0] = '/';
        out[1] = '\0';
        return 0;
    }

    size_t pos = 0;
    for (size_t i = 0; i < nsegs; i++) {
        if (pos + 1 + seg_lens[i] >= cap) {
            errno = ENAMETOOLONG;
            return -1;
        }
        out[pos++] = '/';
        memcpy(out + pos, segs[i], seg_lens[i]);
        pos += seg_lens[i];
    }
    out[pos] = '\0';
    return 0;
}

static int mkdir_parents_0700(const char *dir_path) {
    char tmp[PATH_MAX];
    size_t len = strlen(dir_path);
    if (len == 0 || len >= sizeof(tmp)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(tmp, dir_path, len + 1);
    for (size_t i = 1; i < len; i++) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            if (mkdir(tmp, 0700) != 0 && errno != EEXIST) {
                return -1;
            }
            tmp[i] = '/';
        }
    }
    return 0;
}

int kag_private_dir(const char *dir_override, const char *default_prefix,
                    char *out_path, size_t cap) {
    if (!out_path || cap < 2) {
        errno = EINVAL;
        return -1;
    }
    char d[PATH_MAX];
    bool create_parents = false;
    uid_t uid = getuid();

    if (dir_override && dir_override[0] != '\0') {
        if (normalize_path_abs(dir_override, d, sizeof(d)) != 0) return -1;
        create_parents = true;
    } else {
        const char *td = get_tmpdir();
        const char *pfx = (default_prefix && default_prefix[0]) ? default_prefix : "kagamian";
        size_t td_len = strlen(td);
        while (td_len > 1 && td[td_len - 1] == '/') td_len--;
        int n = snprintf(d, sizeof(d), "%.*s/%s-%lu",
                         (int)td_len, td, pfx, (unsigned long)uid);
        if (n < 0 || (size_t)n >= sizeof(d)) {
            errno = ENAMETOOLONG;
            return -1;
        }
        create_parents = false;
    }

    bool created = false;
    struct stat st;
    if (lstat(d, &st) != 0) {
        if (errno != ENOENT) return -1;
        if (create_parents) {
            if (mkdir_parents_0700(d) != 0) return -1;
        }
        if (mkdir(d, 0700) == 0) {
            created = true;
        } else if (errno != EEXIST) {
            return -1;
        }
        if (lstat(d, &st) != 0) return -1;
    }

    if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode) || st.st_uid != uid) {
        errno = EACCES;
        return -1;
    }

    int dir_fd = open(d, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dir_fd < 0) return -1;

    struct stat fst;
    if (fstat(dir_fd, &fst) != 0) {
        int saved = errno;
        close(dir_fd);
        errno = saved;
        return -1;
    }
    if (fst.st_ino != st.st_ino || fst.st_dev != st.st_dev ||
        !S_ISDIR(fst.st_mode) || fst.st_uid != uid) {
        close(dir_fd);
        errno = EACCES;
        return -1;
    }

    mode_t mode = fst.st_mode & 07777;
    /* R2-M28-M7: call fchmod(0700) ONLY on newly created directories. */
    if (created && mode != 0700) {
        if (fchmod(dir_fd, 0700) != 0 || fstat(dir_fd, &fst) != 0) {
            int saved = errno;
            close(dir_fd);
            errno = saved;
            return -1;
        }
        mode = fst.st_mode & 07777;
    }
    close(dir_fd);

    if (mode != 0700) {
        errno = EACCES;
        return -1;
    }

    size_t dlen = strlen(d);
    if (dlen + 1 > cap) {
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(out_path, d, dlen + 1);
    return 0;
}

/* Open parent directory of path traversing EVERY segment with O_NOFOLLOW.
 * Outputs filename into fname_out. Returns dir_fd >= 0 or -1 on error. */
static int open_parent_nofollow(const char *path, char *fname_out, size_t fname_cap,
                                bool create_missing, char *err, size_t err_cap) {
    if (!path || !path[0]) {
        set_fs_err(err, err_cap, "empty output path");
        errno = EINVAL;
        return -1;
    }
    /* Split into parent + basename. */
    const char *slash = strrchr(path, '/');
    const char *base = slash ? slash + 1 : path;
    if (!base[0] || strcmp(base, ".") == 0 || strcmp(base, "..") == 0) {
        set_fs_err(err, err_cap, "invalid filename in path: %s", path);
        errno = EINVAL;
        return -1;
    }
    size_t blen = strlen(base);
    if (blen >= fname_cap) {
        set_fs_err(err, err_cap, "filename too long");
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(fname_out, base, blen + 1);

    int cur_fd;
    const char *p;
    const char *end;
    if (!slash) {
        cur_fd = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (cur_fd < 0) {
            set_fs_err(err, err_cap, "open '.' failed: %s", strerror(errno));
            return -1;
        }
        return cur_fd;
    } else if (slash == path) {
        cur_fd = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (cur_fd < 0) {
            set_fs_err(err, err_cap, "open '/' failed: %s", strerror(errno));
            return -1;
        }
        return cur_fd;
    } else if (path[0] == '/') {
        cur_fd = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        p = path + 1;
        end = slash;
    } else {
        cur_fd = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        p = path;
        end = slash;
    }
    if (cur_fd < 0) {
        set_fs_err(err, err_cap, "open root/cwd failed: %s", strerror(errno));
        return -1;
    }

    while (p < end) {
        while (p < end && *p == '/') p++;
        if (p >= end) break;
        const char *seg_start = p;
        while (p < end && *p != '/') p++;
        size_t seg_len = (size_t)(p - seg_start);
        if (seg_len == 1 && seg_start[0] == '.') continue;
        if (seg_len == 2 && seg_start[0] == '.' && seg_start[1] == '.') {
            close(cur_fd);
            set_fs_err(err, err_cap, "refusing '..' traversal in path: %s", path);
            errno = EACCES;
            return -1;
        }
        if (seg_len >= NAME_MAX) {
            close(cur_fd);
            set_fs_err(err, err_cap, "path segment too long");
            errno = ENAMETOOLONG;
            return -1;
        }
        char seg[NAME_MAX + 1];
        memcpy(seg, seg_start, seg_len);
        seg[seg_len] = '\0';

        if (create_missing) {
            if (mkdirat(cur_fd, seg, 0700) != 0 && errno != EEXIST) {
                int saved = errno;
                close(cur_fd);
                set_fs_err(err, err_cap, "mkdirat '%s' failed: %s", seg, strerror(saved));
                errno = saved;
                return -1;
            }
        }
        int next_fd = openat(cur_fd, seg, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next_fd < 0) {
            int saved = errno;
            close(cur_fd);
            if (saved == ELOOP || saved == ENOTDIR) {
                set_fs_err(err, err_cap,
                           "refusing symlink or non-directory component '%s' in %s", seg, path);
            } else {
                set_fs_err(err, err_cap, "cannot open parent component '%s': %s",
                           seg, strerror(saved));
            }
            errno = saved;
            return -1;
        }
        close(cur_fd);
        cur_fd = next_fd;
    }

    return cur_fd;
}

static int check_overwrite_target(int parent_fd, const char *filename,
                                  const char *full_path, uid_t uid,
                                  char *err, size_t err_cap) {
    struct stat st_dst;
    if (fstatat(parent_fd, filename, &st_dst, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno == ENOENT) return 0;
        int saved = errno;
        set_fs_err(err, err_cap, "fstatat failed on %s: %s", full_path, strerror(saved));
        errno = saved;
        return -1;
    }
    if (S_ISLNK(st_dst.st_mode)) {
        set_fs_err(err, err_cap, "refusing to overwrite symlink: %s", full_path);
        errno = ELOOP;
        return -1;
    }
    if (S_ISDIR(st_dst.st_mode)) {
        set_fs_err(err, err_cap, "refusing to overwrite directory: %s", full_path);
        errno = EISDIR;
        return -1;
    }
    if (!S_ISREG(st_dst.st_mode)) {
        set_fs_err(err, err_cap, "refusing to overwrite non-regular file: %s", full_path);
        errno = EACCES;
        return -1;
    }
    if (st_dst.st_uid != uid) {
        set_fs_err(err, err_cap, "refusing to overwrite file owned by another user: %s", full_path);
        errno = EACCES;
        return -1;
    }
    return 0;
}

static int write_all_fd(int fd, const uint8_t *data, size_t len) {
    size_t written = 0;
    while (written < len) {
        ssize_t n = write(fd, data + written, len - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) {
            errno = EIO;
            return -1;
        }
        written += (size_t)n;
    }
    return 0;
}

static int write_file_atomic_impl(const char *path, const uint8_t *data, size_t len,
                                  bool overwrite, bool require_private_parent,
                                  char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    if (!path || (!data && len > 0)) {
        set_fs_err(err, err_cap, "invalid arguments to atomic file write");
        errno = EINVAL;
        return -1;
    }

    uid_t uid = getuid();
    char filename[NAME_MAX + 1];
    int parent_fd = open_parent_nofollow(path, filename, sizeof(filename), false, err, err_cap);
    if (parent_fd < 0) return -1;

    if (require_private_parent) {
        struct stat pst;
        if (fstat(parent_fd, &pst) != 0) {
            int saved = errno;
            close(parent_fd);
            set_fs_err(err, err_cap, "fstat parent failed: %s", strerror(saved));
            errno = saved;
            return -1;
        }
        if (!S_ISDIR(pst.st_mode) || pst.st_uid != uid || (pst.st_mode & 07777) != 0700) {
            close(parent_fd);
            set_fs_err(err, err_cap, "parent directory is not private 0o700 owned by user: %s", path);
            errno = EACCES;
            return -1;
        }
    }

    int fd = -1;
    char tmp_name[128];
    const char *cleanup_name = NULL;
    int saved_errno = 0;

    if (overwrite) {
        if (check_overwrite_target(parent_fd, filename, path, uid, err, err_cap) != 0) {
            saved_errno = errno;
            close(parent_fd);
            errno = saved_errno;
            return -1;
        }
        for (int attempt = 0; attempt < 8; attempt++) {
            char rhex[17];
            if (kag_random_hex(rhex, 8) != 0) {
                saved_errno = errno;
                set_fs_err(err, err_cap, "urandom failed: %s", strerror(saved_errno));
                close(parent_fd);
                errno = saved_errno;
                return -1;
            }
            snprintf(tmp_name, sizeof(tmp_name), ".kagamian-tmp-%lu-%s",
                     (unsigned long)getpid(), rhex);
            fd = openat(parent_fd, tmp_name,
                        O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (fd >= 0) {
                cleanup_name = tmp_name;
                break;
            }
            if (errno != EEXIST) {
                saved_errno = errno;
                set_fs_err(err, err_cap, "failed creating temp file in parent dir: %s",
                           strerror(saved_errno));
                close(parent_fd);
                errno = saved_errno;
                return -1;
            }
        }
        if (fd < 0) {
            set_fs_err(err, err_cap, "could not allocate unique temporary file for %s", path);
            close(parent_fd);
            errno = EEXIST;
            return -1;
        }
    } else {
        fd = openat(parent_fd, filename,
                    O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0) {
            saved_errno = errno;
            if (saved_errno == EEXIST) {
                set_fs_err(err, err_cap, "refusing to overwrite existing file: %s", path);
            } else {
                set_fs_err(err, err_cap, "openat failed for %s: %s", path, strerror(saved_errno));
            }
            close(parent_fd);
            errno = saved_errno;
            return -1;
        }
        cleanup_name = filename;
    }

    struct stat fst;
    if (fstat(fd, &fst) != 0) {
        saved_errno = errno;
        set_fs_err(err, err_cap, "fstat failed: %s", strerror(saved_errno));
        goto fail;
    }
    if (!S_ISREG(fst.st_mode) || fst.st_uid != uid) {
        saved_errno = EACCES;
        set_fs_err(err, err_cap, "refusing to write non-regular or foreign file: %s", path);
        goto fail;
    }
    if ((fst.st_mode & 07777) != 0600) {
        if (fchmod(fd, 0600) != 0) {
            saved_errno = errno;
            set_fs_err(err, err_cap, "fchmod 0600 failed: %s", strerror(saved_errno));
            goto fail;
        }
    }

    if (len > 0 && write_all_fd(fd, data, len) != 0) {
        saved_errno = errno;
        set_fs_err(err, err_cap, "write failed for %s: %s", path, strerror(saved_errno));
        goto fail;
    }
    if (fsync(fd) != 0) {
        saved_errno = errno;
        set_fs_err(err, err_cap, "fsync failed for %s: %s", path, strerror(saved_errno));
        goto fail;
    }
    if (close(fd) != 0) {
        fd = -1;
        saved_errno = errno;
        set_fs_err(err, err_cap, "close failed for %s: %s", path, strerror(saved_errno));
        goto fail;
    }
    fd = -1;

    if (overwrite) {
        if (check_overwrite_target(parent_fd, filename, path, uid, err, err_cap) != 0) {
            saved_errno = errno;
            goto fail;
        }
        if (renameat(parent_fd, tmp_name, parent_fd, filename) != 0) {
            saved_errno = errno;
            set_fs_err(err, err_cap, "renameat failed for %s: %s", path, strerror(saved_errno));
            goto fail;
        }
    }

    /* P2-19: Best-effort parent directory fsync for crash durability. */
    if (fsync(parent_fd) != 0) {
        int e = errno;
        if (e != EINVAL && e != EROFS && e != EOPNOTSUPP && e != EBADF) {
            /* Best-effort durability only; publication already succeeded. */
            (void)e;
        }
    }

    close(parent_fd);
    return 0;

fail:
    if (fd >= 0) close(fd);
    if (cleanup_name) {
        (void)unlinkat(parent_fd, cleanup_name, 0);
    }
    close(parent_fd);
    errno = saved_errno ? saved_errno : EIO;
    return -1;
}

int kag_write_file_atomic(const char *path, const uint8_t *data, size_t len,
                          bool overwrite, char *err, size_t err_cap) {
    return write_file_atomic_impl(path, data, len, overwrite, false, err, err_cap);
}

int kag_write_file_private(const char *path, const uint8_t *data, size_t len,
                           bool overwrite, char *err, size_t err_cap) {
    return write_file_atomic_impl(path, data, len, overwrite, true, err, err_cap);
}

static bool path_is_within(const char *candidate, const char *root) {
    size_t rlen = strlen(root);
    if (strcmp(candidate, root) == 0) return true;
    if (rlen == 1 && root[0] == '/') return candidate[0] == '/';
    return strncmp(candidate, root, rlen) == 0 && candidate[rlen] == '/';
}

int kag_safe_confined_path(const char *requested, const char *default_prefix,
                           const char *file_prefix, const char *ext,
                           bool overwrite, char *out_path, size_t out_cap,
                           char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    if (!out_path || out_cap < 4) {
        set_fs_err(err, err_cap, "invalid output buffer");
        errno = EINVAL;
        return -1;
    }

    char cap_dir[PATH_MAX];
    if (kag_private_dir(NULL, default_prefix, cap_dir, sizeof(cap_dir)) != 0) {
        set_fs_err(err, err_cap, "failed to prepare private capture directory: %s", strerror(errno));
        return -1;
    }

    if (!requested || requested[0] == '\0') {
        char rhex[7];
        if (kag_random_hex(rhex, 3) != 0) {
            set_fs_err(err, err_cap, "urandom failed");
            return -1;
        }
        int n = snprintf(out_path, out_cap, "%s/%s-%ld-%s.%s",
                         cap_dir,
                         (file_prefix && file_prefix[0]) ? file_prefix : "capture",
                         (long)time(NULL),
                         rhex,
                         (ext && ext[0]) ? ext : "bin");
        if (n < 0 || (size_t)n >= out_cap) {
            set_fs_err(err, err_cap, "generated capture path too long");
            errno = ENAMETOOLONG;
            return -1;
        }
        return 0;
    }

    char abs_req[PATH_MAX];
    if (normalize_path_abs(requested, abs_req, sizeof(abs_req)) != 0) {
        set_fs_err(err, err_cap, "invalid save_path: %s", requested);
        return -1;
    }

    const char *slash = strrchr(abs_req, '/');
    if (!slash || !slash[1] || strcmp(slash + 1, ".") == 0 || strcmp(slash + 1, "..") == 0) {
        set_fs_err(err, err_cap, "invalid save_path filename: %s", requested);
        errno = EINVAL;
        return -1;
    }

    char parent_dir[PATH_MAX];
    size_t plen = (slash == abs_req) ? 1 : (size_t)(slash - abs_req);
    memcpy(parent_dir, abs_req, plen);
    parent_dir[plen] = '\0';

    const char *tmp_dir = get_tmpdir();
    char tmp_norm[PATH_MAX];
    if (normalize_path_abs(tmp_dir, tmp_norm, sizeof(tmp_norm)) != 0) {
        size_t l = strlen(tmp_dir);
        if (l >= sizeof(tmp_norm)) l = sizeof(tmp_norm) - 1;
        memcpy(tmp_norm, tmp_dir, l);
        tmp_norm[l] = '\0';
    }

    const char *base_root = NULL;
    if (path_is_within(parent_dir, cap_dir)) {
        base_root = cap_dir;
    } else if (path_is_within(parent_dir, tmp_norm)) {
        base_root = tmp_norm;
    } else {
        set_fs_err(err, err_cap, "save_path must be inside %s or %s", cap_dir, tmp_norm);
        errno = EACCES;
        return -1;
    }

    /* Verify no existing parent component beneath base_root is a symlink or foreign dir. */
    size_t blen = strlen(base_root);
    if (strlen(parent_dir) > blen) {
        char walk[PATH_MAX];
        snprintf(walk, sizeof(walk), "%s", base_root);
        const char *rel = parent_dir + blen;
        while (*rel == '/') rel++;
        while (*rel) {
            const char *next = strchr(rel, '/');
            size_t slen = next ? (size_t)(next - rel) : strlen(rel);
            size_t wlen = strlen(walk);
            if (wlen + 1 + slen >= sizeof(walk)) {
                set_fs_err(err, err_cap, "save_path too long");
                errno = ENAMETOOLONG;
                return -1;
            }
            walk[wlen] = '/';
            memcpy(walk + wlen + 1, rel, slen);
            walk[wlen + 1 + slen] = '\0';

            struct stat st_seg;
            if (lstat(walk, &st_seg) != 0) {
                if (errno == ENOENT) break;
                set_fs_err(err, err_cap, "lstat failed on %s: %s", walk, strerror(errno));
                return -1;
            }
            if (S_ISLNK(st_seg.st_mode) || !S_ISDIR(st_seg.st_mode)) {
                set_fs_err(err, err_cap,
                           "refusing to traverse non-directory/symlink in save_path: %s", walk);
                errno = ELOOP;
                return -1;
            }
            if (st_seg.st_uid != getuid()) {
                set_fs_err(err, err_cap, "unsafe parent directory owner in save_path: %s", walk);
                errno = EACCES;
                return -1;
            }
            if (!next) break;
            rel = next + 1;
            while (*rel == '/') rel++;
        }
    }

    /* Check target file if it already exists. */
    struct stat st_t;
    if (lstat(abs_req, &st_t) == 0) {
        if (S_ISLNK(st_t.st_mode)) {
            set_fs_err(err, err_cap, "refusing to write through symlink: %s", abs_req);
            errno = ELOOP;
            return -1;
        }
        if (S_ISDIR(st_t.st_mode)) {
            set_fs_err(err, err_cap, "save_path is a directory: %s", abs_req);
            errno = EISDIR;
            return -1;
        }
        if (!S_ISREG(st_t.st_mode)) {
            set_fs_err(err, err_cap, "refusing to write non-regular file: %s", abs_req);
            errno = EACCES;
            return -1;
        }
        if (!overwrite) {
            set_fs_err(err, err_cap, "refusing to overwrite existing file: %s", abs_req);
            errno = EEXIST;
            return -1;
        }
        if (st_t.st_uid != getuid()) {
            set_fs_err(err, err_cap, "refusing to overwrite file owned by another user: %s", abs_req);
            errno = EACCES;
            return -1;
        }
    }

    size_t alen = strlen(abs_req);
    if (alen + 1 > out_cap) {
        set_fs_err(err, err_cap, "save_path exceeds buffer");
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(out_path, abs_req, alen + 1);
    return 0;
}

int kag_read_file(const char *path, uint8_t **out_data, size_t *out_len,
                  size_t max_bytes, char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    if (!path || !out_data || !out_len) {
        set_fs_err(err, err_cap, "invalid arguments to kag_read_file");
        errno = EINVAL;
        return -1;
    }
    *out_data = NULL;
    *out_len = 0;
    if (max_bytes == 0) max_bytes = 64u * 1024u * 1024u;

    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        set_fs_err(err, err_cap, "cannot open %s: %s", path, strerror(errno));
        return -1;
    }

    struct stat st;
    size_t cap = 4096;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
        if (st.st_size < 0 || (uint64_t)st.st_size > max_bytes) {
            close(fd);
            set_fs_err(err, err_cap, "file %s exceeds %zu byte limit", path, max_bytes);
            errno = EFBIG;
            return -1;
        }
        cap = (size_t)st.st_size + 1;
        if (cap < 64) cap = 64;
    }

    uint8_t *buf = (uint8_t *)malloc(cap);
    if (!buf) {
        close(fd);
        set_fs_err(err, err_cap, "out of memory reading %s", path);
        errno = ENOMEM;
        return -1;
    }

    size_t len = 0;
    while (true) {
        if (len + 1 >= cap) {
            if (len >= max_bytes) {
                free(buf);
                close(fd);
                set_fs_err(err, err_cap, "file %s exceeds %zu byte limit", path, max_bytes);
                errno = EFBIG;
                return -1;
            }
            size_t ncap = cap * 2;
            if (ncap > max_bytes + 1) ncap = max_bytes + 1;
            uint8_t *nb = (uint8_t *)realloc(buf, ncap);
            if (!nb) {
                free(buf);
                close(fd);
                set_fs_err(err, err_cap, "out of memory reading %s", path);
                errno = ENOMEM;
                return -1;
            }
            buf = nb;
            cap = ncap;
        }
        size_t to_read = cap - len - 1;
        ssize_t r = read(fd, buf + len, to_read);
        if (r < 0) {
            if (errno == EINTR) continue;
            int saved = errno;
            free(buf);
            close(fd);
            set_fs_err(err, err_cap, "read failed on %s: %s", path, strerror(saved));
            errno = saved;
            return -1;
        }
        if (r == 0) break;
        len += (size_t)r;
    }

    close(fd);
    buf[len] = '\0';
    *out_data = buf;
    *out_len = len;
    return 0;
}

bool kag_validate_scrapbook_id(const char *id, size_t max_len) {
    if (!id) return false;
    if (max_len < 1 || max_len > 24) return false;
    size_t len = 0;
    while (id[len] != '\0') {
        if (len >= max_len) return false; /* reject over-length, never truncate (M28-L2) */
        unsigned char c = (unsigned char)id[len];
        bool ok = (c >= 'A' && c <= 'Z') ||
                  (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') ||
                  c == '_' || c == '-';
        if (!ok) return false;
        len++;
    }
    return len >= 1;
}

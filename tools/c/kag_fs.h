/*
 * kag_fs.h — Hardened private 0o700 directory creation (R2-M28-M7),
 * atomic O_NOFOLLOW file writes (R2-M28-M6), confined output path checks,
 * scrapbook ID validation (M28-L2), and /dev/urandom helpers.
 */
#ifndef KAG_FS_H
#define KAG_FS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Cryptographically secure random bytes from /dev/urandom. Returns 0 on success. */
int kag_random_bytes(uint8_t *buf, size_t len);

/* Write 2*nbytes lowercase hex characters + NUL into out (needs >= 2*nbytes + 1). */
int kag_random_hex(char *out, size_t nbytes);

/* Hardened private 0o700 directory helper (R2-M28-M7):
 * - If dir_override is non-empty, resolves (~ expansion + abspath) and creates parents.
 * - Otherwise uses <tmpdir>/<default_prefix>-<uid> (default_prefix defaults to "kagamian").
 * - Verifies with lstat + open(O_RDONLY|O_DIRECTORY|O_NOFOLLOW) + fstat inode/dev/uid.
 * - Calls fchmod(0o700) ONLY on newly created directories; rejects pre-existing
 *   directories whose permissions are not strictly 0o700.
 * Returns 0 on success, -1 on failure (with errno set). */
int kag_private_dir(const char *dir_override, const char *default_prefix,
                    char *out_path, size_t cap);

/* Atomic safe file write (R2-M28-M6):
 * - Traverses parent directory segments with O_RDONLY|O_DIRECTORY|O_NOFOLLOW.
 * - overwrite=false: direct openat(O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW, 0o600),
 *   fsync, close; unlinks partial file on failure.
 * - overwrite=true: validates existing target is not a symlink/dir/foreign-owned,
 *   writes unique O_CREAT|O_EXCL|O_NOFOLLOW 0o600 temp file in parent_fd, fsync,
 *   re-checks target, renameat into destination; unlinks temp file on failure so
 *   existing destination is never corrupted and no temp file is leaked.
 * Returns 0 on success, -1 on failure (populates err if provided). */
int kag_write_file_atomic(const char *path, const uint8_t *data, size_t len,
                          bool overwrite, char *err, size_t err_cap);

/* Same as kag_write_file_atomic, plus enforces that the immediate parent directory
 * is owned by getuid() with strict mode 0o700 (M28-M2). */
int kag_write_file_private(const char *path, const uint8_t *data, size_t len,
                           bool overwrite, char *err, size_t err_cap);

/* Validate and resolve a confined MCP output path inside private_dir or /tmp
 * (F11 / M28-M1). If requested is NULL/empty, generates a unique filename
 * <private_dir>/<file_prefix>-<ts>-<rand>.<ext>. */
int kag_safe_confined_path(const char *requested, const char *default_prefix,
                           const char *file_prefix, const char *ext,
                           bool overwrite, char *out_path, size_t out_cap,
                           char *err, size_t err_cap);

/* Read an entire file into a malloc'd buffer (up to max_bytes; 0 = 64 MiB).
 * Buffer is allocated with +1 NUL terminator byte. Caller must free(*out_data). */
int kag_read_file(const char *path, uint8_t **out_data, size_t *out_len,
                  size_t max_bytes, char *err, size_t err_cap);

/* Strict scrapbook card ID validation (M28-L2):
 * 1..max_len chars (1 <= max_len <= 24), matching [A-Za-z0-9_-], zero truncation. */
bool kag_validate_scrapbook_id(const char *id, size_t max_len);

#ifdef __cplusplus
}
#endif

#endif /* KAG_FS_H */

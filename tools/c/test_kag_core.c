/*
 * test_kag_core.c — Comprehensive unit & integration test suite for the
 * Kagamian pure-C11 host foundation library (kag_json, kag_fs, kag_net,
 * kag_media, kag_dsp, kag_client).
 *
 * Designed to pass with 0 warnings under:
 *   cc -O2 -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror -Wshadow
 * AND 0 errors/leaks under:
 *   cc -O1 -g -std=c11 -D_POSIX_C_SOURCE=200809L -fsanitize=address,undefined
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "kag_client.h"
#include "kag_dsp.h"
#include "kag_fs.h"
#include "kag_json.h"
#include "kag_media.h"
#include "kag_net.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int g_passed = 0;
static int g_failed = 0;

#define CHECK(cond, fmt, ...) do {                                              \
    if (cond) {                                                                 \
        g_passed++;                                                             \
    } else {                                                                    \
        g_failed++;                                                             \
        fprintf(stderr, "FAIL [%s:%d] " fmt "\n", __FILE__, __LINE__,           \
                ##__VA_ARGS__);                                                 \
    }                                                                           \
} while (0)

#define CHECK_EQ_INT(a, b, msg) do {                                            \
    long long _va = (long long)(a), _vb = (long long)(b);                       \
    CHECK(_va == _vb, "%s (got %lld, expected %lld)", msg, _va, _vb);           \
} while (0)

#define CHECK_STREQ(a, b, msg) do {                                             \
    const char *_sa = (a), *_sb = (b);                                          \
    CHECK(_sa && _sb && strcmp(_sa, _sb) == 0,                                  \
          "%s (got '%s', expected '%s')", msg, _sa ? _sa : "(null)",             \
          _sb ? _sb : "(null)");                                                \
} while (0)

static void sleep_ms(int ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

/* ============================================================================
 * 1. kag_json Tests
 * ============================================================================ */

static void test_json(void) {
    printf("[test] kag_json...\n");
    char *err = NULL;

    /* Basic DOM construction + stringify + parse round-trip */
    kag_json_t *obj = kag_json_object();
    kag_json_obj_set_str(obj, "greeting", "Hello \"Kagamian\" \xE3\x81\x82\xF0\x9F\x98\x80\n\t\\");
    kag_json_obj_set_int(obj, "count", 42);
    kag_json_obj_set_num(obj, "pi", 3.14159);
    kag_json_obj_set_bool(obj, "ok", true);
    kag_json_obj_set_null(obj, "nothing");
    kag_json_t *arr = kag_json_array();
    kag_json_arr_push(arr, kag_json_int(1));
    kag_json_arr_push(arr, kag_json_bool(false));
    kag_json_arr_push(arr, kag_json_string("z"));
    kag_json_obj_set(obj, "items", arr);

    char *compact = kag_json_stringify(obj);
    CHECK(compact != NULL, "stringify compact non-NULL");
    /* Verify UTF-8 emoji/kanji preserved unescaped cleanly */
    CHECK(strstr(compact, "\xE3\x81\x82\xF0\x9F\x98\x80") != NULL,
          "stringify preserves raw UTF-8 cleanly");
    CHECK(strstr(compact, "\\n\\t\\\\") != NULL, "stringify escapes control chars & backslash");

    char *pretty = kag_json_stringify_pretty(obj, 2);
    CHECK(pretty != NULL && strchr(pretty, '\n') != NULL, "stringify_pretty has newlines");

    kag_json_t *parsed = kag_json_parse(compact, strlen(compact), &err);
    CHECK(parsed != NULL && err == NULL, "parse round-trip succeeded: %s", err ? err : "");
    CHECK_STREQ(kag_json_get_str(parsed, "greeting", ""),
                "Hello \"Kagamian\" \xE3\x81\x82\xF0\x9F\x98\x80\n\t\\", "string round-trip");
    CHECK_EQ_INT(kag_json_get_int(parsed, "count", 0), 42, "int round-trip");
    CHECK(kag_json_is_int(kag_json_get(parsed, "count")), "is_int true for 42");
    CHECK(!kag_json_is_int(kag_json_get(parsed, "pi")), "is_int false for 3.14159");
    CHECK(fabs(kag_json_get_num(parsed, "pi", 0.0) - 3.14159) < 1e-9, "num round-trip");
    CHECK(kag_json_get_bool(parsed, "ok", false) == true, "bool round-trip");
    CHECK(kag_json_is_null(kag_json_get(parsed, "nothing")), "null round-trip");
    CHECK_EQ_INT(kag_json_len(kag_json_get(parsed, "items")), 3, "array len round-trip");

    kag_json_free(parsed);
    kag_json_free(obj);
    free(compact);
    free(pretty);

    /* \uXXXX BMP + UTF-16 surrogate pairs */
    const char *surr_json = "{\"bmp\":\"\\u3042\\u0041\",\"emoji\":\"\\uD83D\\uDE00\",\"ctrl\":\"\\u0007\"}";
    kag_json_t *sp = kag_json_parse_str(surr_json, &err);
    CHECK(sp != NULL && err == NULL, "surrogate pair parse ok: %s", err ? err : "");
    CHECK_STREQ(kag_json_get_str(sp, "bmp", ""), "\xE3\x81\x82" "A", "BMP \\u3042\\u0041 decoded");
    CHECK_STREQ(kag_json_get_str(sp, "emoji", ""), "\xF0\x9F\x98\x80", "surrogate pair U+1F600 decoded");
    const char *ctrl_s = kag_json_get_str(sp, "ctrl", "");
    CHECK(ctrl_s[0] == 0x07 && ctrl_s[1] == '\0', "control char \\u0007 decoded");
    kag_json_free(sp);

    /* Strict RFC 8259 rejection cases */
    const char *bad_cases[] = {
        "",
        "   ",
        "{\"a\":1} trailing",
        "123 456",
        "{\"a\":01}",
        "{\"a\":-01}",
        "{\"a\":.5}",
        "{\"a\":1.}",
        "[1,2,]",
        "{\"a\":1,}",
        "{\"bad\":\"\\uD83D\"}",          /* lone high surrogate */
        "{\"bad\":\"\\uD83D\\u0041\"}",  /* high surrogate + non-low */
        "{\"bad\":\"\\uDE00\"}",          /* lone low surrogate */
        "{\"bad\":\"line1\nline2\"}",     /* unescaped control char */
        "{'a':1}",                        /* single quotes */
        "{\"a\":1e99999}",                /* overflow to inf */
        "NaN",
        "Infinity",
        NULL
    };
    for (int i = 0; bad_cases[i]; i++) {
        err = NULL;
        kag_json_t *bad = kag_json_parse(bad_cases[i], strlen(bad_cases[i]), &err);
        CHECK(bad == NULL && err != NULL, "strictly rejected invalid JSON #%d: %s", i, bad_cases[i]);
        kag_json_free(bad);
        free(err);
    }

    /* UTF-8 byte-bounded truncation (M-22) */
    char out[64];
    const char *utf8_mix = "hello\xF0\x9F\x98\x80world"; /* 5 + 4 + 5 = 14 bytes */
    size_t n1 = kag_utf8_truncate(utf8_mix, 8, out, sizeof(out));
    CHECK_EQ_INT(n1, 5, "M-22 truncate 8 bytes never splits 4-byte emoji");
    CHECK_STREQ(out, "hello", "M-22 truncated before emoji");

    size_t n2 = kag_utf8_truncate(utf8_mix, 9, out, sizeof(out));
    CHECK_EQ_INT(n2, 9, "M-22 truncate 9 bytes keeps full 4-byte emoji");
    CHECK_STREQ(out, "hello\xF0\x9F\x98\x80", "M-22 keeps complete emoji");

    const char *cjk = "\xE3\x81\x82\xE3\x81\x84\xE3\x81\x86"; /* 9 bytes */
    size_t n3 = kag_utf8_truncate(cjk, 5, out, sizeof(out));
    CHECK_EQ_INT(n3, 3, "M-22 truncate 5 bytes of 3-byte CJK stops at 3");
    CHECK_STREQ(out, "\xE3\x81\x82", "M-22 keeps 1st CJK char");

    /* Buffer cap smaller than max_bytes */
    char tiny[5];
    size_t n4 = kag_utf8_truncate(cjk, 100, tiny, sizeof(tiny));
    CHECK_EQ_INT(n4, 3, "M-22 respects out_cap-1 on codepoint boundary");
    CHECK_STREQ(tiny, "\xE3\x81\x82", "M-22 tiny buffer result");

    /* 2-byte UTF-8 truncation ("café" = 5 bytes: c, a, f, 0xC3, 0xA9) */
    size_t n5 = kag_utf8_truncate("caf\xC3\xA9", 4, out, sizeof(out));
    CHECK_EQ_INT(n5, 3, "M-22 2-byte UTF-8 not split at byte 4");
    CHECK_STREQ(out, "caf", "M-22 truncated before 2-byte e-acute");

    /* Exponents, duplicate keys, clone, del, and deep nesting rejection */
    kag_json_t *expj = kag_json_parse_str("{\"a\":1,\"a\":2,\"e\":1.5e-3,\"neg\":-2E+2}", &err);
    CHECK(expj != NULL && err == NULL, "exponent & dup-key parse ok");
    CHECK_EQ_INT(kag_json_get_int(expj, "a", 0), 2, "duplicate key last-wins");
    CHECK(fabs(kag_json_get_num(expj, "e", 0.0) - 0.0015) < 1e-12, "negative exponent ok");
    CHECK(fabs(kag_json_get_num(expj, "neg", 0.0) - (-200.0)) < 1e-9, "positive exponent ok");
    kag_json_t *cloned = kag_json_clone(expj);
    CHECK(cloned != NULL && kag_json_obj_del(cloned, "a") == 0 && !kag_json_has(cloned, "a"),
          "clone & obj_del ok");
    CHECK(kag_json_has(expj, "a"), "clone is independent of original");
    kag_json_free(cloned);
    kag_json_free(expj);

    char deep[400];
    memset(deep, '[', 150);
    memset(deep + 150, ']', 150);
    deep[300] = '\0';
    err = NULL;
    kag_json_t *dj = kag_json_parse(deep, 300, &err);
    CHECK(dj == NULL && err != NULL, "deep nesting > 128 rejected safely");
    free(err);
}

/* ============================================================================
 * 2. kag_fs Tests (R2-M28-M7, R2-M28-M6, M28-L2)
 * ============================================================================ */

static void test_fs(void) {
    printf("[test] kag_fs...\n");
    char rhex[17];
    CHECK(kag_random_hex(rhex, 8) == 0 && strlen(rhex) == 16, "kag_random_hex produces 16 chars");

    char root[256];
    snprintf(root, sizeof(root), "/tmp/kag-core-test-%lu-%s", (unsigned long)getpid(), rhex);
    CHECK(mkdir(root, 0700) == 0, "created test sandbox dir");

    /* 1. R2-M28-M7: kag_private_dir creates new 0o700 dir */
    char pdir_in[320], pdir_out[320];
    snprintf(pdir_in, sizeof(pdir_in), "%s/priv_new", root);
    CHECK(kag_private_dir(pdir_in, "test", pdir_out, sizeof(pdir_out)) == 0,
          "kag_private_dir creates new 0o700 dir");
    struct stat st;
    CHECK(lstat(pdir_out, &st) == 0 && (st.st_mode & 07777) == 0700,
          "new private dir has exact mode 0o700");

    /* Re-opening valid 0o700 dir succeeds */
    CHECK(kag_private_dir(pdir_in, "test", pdir_out, sizeof(pdir_out)) == 0,
          "kag_private_dir accepts existing 0o700 dir");

    /* R2-M28-M7: Pre-existing loose-permission dir MUST fail and MUST NOT be chmodded! */
    char loose_dir[320];
    snprintf(loose_dir, sizeof(loose_dir), "%s/loose_0755", root);
    CHECK(mkdir(loose_dir, 0755) == 0, "created 0755 dir");
    CHECK(chmod(loose_dir, 0755) == 0, "forced mode 0755");
    CHECK(kag_private_dir(loose_dir, "test", pdir_out, sizeof(pdir_out)) != 0,
          "R2-M28-M7 rejects pre-existing 0755 dir");
    CHECK(lstat(loose_dir, &st) == 0 && (st.st_mode & 07777) == 0755,
          "R2-M28-M7 did NOT silently chmod pre-existing 0755 dir");

    /* Symlink rejected by kag_private_dir */
    char sym_dir[320];
    snprintf(sym_dir, sizeof(sym_dir), "%s/sym_priv", root);
    CHECK(symlink(pdir_in, sym_dir) == 0, "created symlink to private dir");
    CHECK(kag_private_dir(sym_dir, "test", pdir_out, sizeof(pdir_out)) != 0,
          "kag_private_dir rejects symlink");

    /* 2. R2-M28-M6: Atomic file writes */
    char err[256];
    char f1[384];
    snprintf(f1, sizeof(f1), "%s/data.bin", pdir_in);
    const uint8_t payload1[] = "hello-v1";
    const uint8_t payload2[] = "hello-v2-longer";

    CHECK(kag_write_file_atomic(f1, payload1, sizeof(payload1) - 1, false, err, sizeof(err)) == 0,
          "atomic write overwrite=false succeeds on new file: %s", err);
    CHECK(lstat(f1, &st) == 0 && (st.st_mode & 07777) == 0600, "file created with mode 0o600");

    /* overwrite=false MUST refuse existing file and preserve v1 */
    CHECK(kag_write_file_atomic(f1, payload2, sizeof(payload2) - 1, false, err, sizeof(err)) != 0,
          "atomic write overwrite=false rejects existing file");
    uint8_t *rd = NULL;
    size_t rd_len = 0;
    CHECK(kag_read_file(f1, &rd, &rd_len, 4096, err, sizeof(err)) == 0, "read preserved v1");
    CHECK(rd_len == sizeof(payload1) - 1 && memcmp(rd, payload1, rd_len) == 0,
          "existing file preserved after rejected overwrite=false");
    free(rd);

    /* overwrite=true atomically replaces with v2 */
    CHECK(kag_write_file_atomic(f1, payload2, sizeof(payload2) - 1, true, err, sizeof(err)) == 0,
          "atomic write overwrite=true replaces existing file: %s", err);
    CHECK(kag_read_file(f1, &rd, &rd_len, 4096, err, sizeof(err)) == 0, "read v2");
    CHECK(rd_len == sizeof(payload2) - 1 && memcmp(rd, payload2, rd_len) == 0,
          "atomic overwrite wrote exact v2 bytes");
    free(rd);

    /* Symlink leaf target MUST be rejected for both overwrite=false and overwrite=true */
    char victim[384], sym_leaf[384];
    snprintf(victim, sizeof(victim), "%s/victim.txt", pdir_in);
    snprintf(sym_leaf, sizeof(sym_leaf), "%s/sym_leaf.txt", pdir_in);
    CHECK(kag_write_file_atomic(victim, (const uint8_t *)"SAFE", 4, false, err, sizeof(err)) == 0,
          "created victim file");
    CHECK(symlink(victim, sym_leaf) == 0, "created leaf symlink");
    CHECK(kag_write_file_atomic(sym_leaf, (const uint8_t *)"PWN", 3, false, err, sizeof(err)) != 0,
          "overwrite=false rejects leaf symlink");
    CHECK(kag_write_file_atomic(sym_leaf, (const uint8_t *)"PWN", 3, true, err, sizeof(err)) != 0,
          "overwrite=true rejects leaf symlink");
    CHECK(kag_read_file(victim, &rd, &rd_len, 4096, err, sizeof(err)) == 0 &&
          rd_len == 4 && memcmp(rd, "SAFE", 4) == 0,
          "victim file untouched after symlink write rejection");
    free(rd);

    /* Symlink in parent directory MUST be rejected via O_NOFOLLOW traversal */
    char via_sym_parent[384];
    snprintf(via_sym_parent, sizeof(via_sym_parent), "%s/escaped.txt", sym_dir);
    CHECK(kag_write_file_atomic(via_sym_parent, (const uint8_t *)"NOPE", 4, true, err, sizeof(err)) != 0,
          "O_NOFOLLOW rejects symlink parent directory");

    /* Writing onto a directory with overwrite=true MUST fail & leave no temp files */
    char sub_dir[384];
    snprintf(sub_dir, sizeof(sub_dir), "%s/subdir", pdir_in);
    CHECK(mkdir(sub_dir, 0700) == 0, "created subdir");
    CHECK(kag_write_file_atomic(sub_dir, (const uint8_t *)"X", 1, true, err, sizeof(err)) != 0,
          "overwrite=true rejects directory target");

    /* kag_write_file_private rejects loose 0755 parent dir */
    char in_loose[384];
    snprintf(in_loose, sizeof(in_loose), "%s/nope.bin", loose_dir);
    CHECK(kag_write_file_private(in_loose, (const uint8_t *)"X", 1, false, err, sizeof(err)) != 0,
          "kag_write_file_private rejects non-0700 parent");

    /* Verify ZERO leaked .kagamian-tmp-* files in pdir_in after overwrites & failures */
    int leaked_tmps = 0;
    DIR *dp = opendir(pdir_in);
    if (dp) {
        struct dirent *de;
        while ((de = readdir(dp)) != NULL) {
            if (strncmp(de->d_name, ".kagamian-tmp-", 14) == 0) leaked_tmps++;
        }
        closedir(dp);
    }
    CHECK_EQ_INT(leaked_tmps, 0, "R2-M28-M6 zero leaked .kagamian-tmp-* files");

    /* Test kag_private_dir with dir_override == NULL + default prefix */
    char def_pfx[64];
    snprintf(def_pfx, sizeof(def_pfx), "kag-ut-%lu", (unsigned long)getpid());
    char def_out[320];
    mode_t old_um = umask(0222);
    CHECK(kag_private_dir(NULL, def_pfx, def_out, sizeof(def_out)) == 0,
          "kag_private_dir(NULL, prefix) creates 0700 dir even under restrictive umask");
    umask(old_um);
    CHECK(lstat(def_out, &st) == 0 && (st.st_mode & 07777) == 0700,
          "R2-M28-M7 newly created default dir fchmodded to 0700");

    /* Test kag_safe_confined_path confinement rules */
    char cpath[512];
    CHECK(kag_safe_confined_path("/etc/passwd", def_pfx, "snap", "jpg", true,
                                 cpath, sizeof(cpath), err, sizeof(err)) != 0,
          "kag_safe_confined_path rejects /etc/passwd");
    CHECK(kag_safe_confined_path(NULL, def_pfx, "snap", "jpg", false,
                                 cpath, sizeof(cpath), err, sizeof(err)) == 0 &&
          strncmp(cpath, def_out, strlen(def_out)) == 0,
          "kag_safe_confined_path generates default path inside private dir");
    rmdir(def_out);

    /* 3. M28-L2: kag_validate_scrapbook_id */
    CHECK(kag_validate_scrapbook_id("a", 24), "valid 1-char scrapbook id");
    CHECK(kag_validate_scrapbook_id("Card_01-AZaz9", 24), "valid mixed scrapbook id");
    CHECK(kag_validate_scrapbook_id("123456789012345678901234", 24), "valid 24-char scrapbook id");
    CHECK(!kag_validate_scrapbook_id("1234567890123456789012345", 24),
          "M28-L2 rejects 25-char scrapbook id (no truncation!)");
    CHECK(!kag_validate_scrapbook_id("", 24), "rejects empty scrapbook id");
    CHECK(!kag_validate_scrapbook_id(NULL, 24), "rejects NULL scrapbook id");
    CHECK(!kag_validate_scrapbook_id("../etc", 24), "rejects path traversal scrapbook id");
    CHECK(!kag_validate_scrapbook_id("a/b", 24), "rejects slash in scrapbook id");
    CHECK(!kag_validate_scrapbook_id("a b", 24), "rejects space in scrapbook id");
    CHECK(!kag_validate_scrapbook_id("card.jpg", 24), "rejects dot in scrapbook id");
    CHECK(!kag_validate_scrapbook_id("abc", 0), "rejects max_len=0");
    CHECK(!kag_validate_scrapbook_id("abc", 25), "rejects max_len>24");

    /* Cleanup test sandbox */
    unlink(f1);
    unlink(victim);
    unlink(sym_leaf);
    rmdir(sub_dir);
    unlink(sym_dir);
    rmdir(loose_dir);
    rmdir(pdir_in);
    rmdir(root);
}

/* ============================================================================
 * 3. kag_net Tests (SHA-1, Base64, HTTP, Chunked, Streaming Upload, libcurl,
 *                   WS M-3 Peek Framing & R2-X1 Auto-PONG)
 * ============================================================================ */

static int make_listen_sock(uint16_t *port_out) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sin.sin_port = 0;
    if (bind(fd, (struct sockaddr *)&sin, sizeof(sin)) != 0 || listen(fd, 8) != 0) {
        close(fd);
        return -1;
    }
    socklen_t slen = sizeof(sin);
    if (getsockname(fd, (struct sockaddr *)&sin, &slen) != 0) {
        close(fd);
        return -1;
    }
    *port_out = ntohs(sin.sin_port);
    return fd;
}

typedef struct {
    int      listen_fd;
    bool     saw_auth_header;
    bool     saw_custom_header;
    bool     saw_chunked_req;
    size_t   streamed_upload_bytes;
    bool     streamed_upload_pattern_ok;
    bool     saw_curl_json;
    bool     saw_curl_multipart;
} mock_http_state_t;

static void *mock_http_thread(void *arg) {
    mock_http_state_t *st = (mock_http_state_t *)arg;
    for (int req_i = 0; req_i < 6; req_i++) {
        int cfd = accept(st->listen_fd, NULL, NULL);
        if (cfd < 0) break;
        kag_buf_t rx;
        kag_buf_init(&rx);

        /* Read headers */
        uint8_t tmp[4096];
        char *hdr_end = NULL;
        while (!hdr_end) {
            ssize_t r = recv(cfd, tmp, sizeof(tmp), 0);
            if (r <= 0) break;
            kag_buf_append(&rx, tmp, (size_t)r);
            for (size_t i = 0; i + 4 <= rx.len; i++) {
                if (memcmp(rx.data + i, "\r\n\r\n", 4) == 0) {
                    hdr_end = (char *)(rx.data + i);
                    break;
                }
            }
        }
        if (!hdr_end) {
            kag_buf_free(&rx);
            close(cfd);
            continue;
        }
        size_t hlen = (size_t)((uint8_t *)hdr_end - rx.data);
        char *hdr = (char *)malloc(hlen + 1);
        memcpy(hdr, rx.data, hlen);
        hdr[hlen] = '\0';

        /* Parse Content-Length */
        size_t cl = 0;
        const char *clp = strstr(hdr, "Content-Length:");
        if (!clp) clp = strstr(hdr, "content-length:");
        if (clp) cl = (size_t)strtoull(clp + 15, NULL, 10);

        size_t body_off = hlen + 4;
        while (rx.len < body_off + cl) {
            ssize_t r = recv(cfd, tmp, sizeof(tmp), 0);
            if (r <= 0) break;
            kag_buf_append(&rx, tmp, (size_t)r);
        }
        const uint8_t *body = rx.data + body_off;
        size_t blen = (rx.len >= body_off) ? (rx.len - body_off) : 0;

        if (strstr(hdr, "GET /chunked ")) {
            if (strstr(hdr, "Authorization: Bearer tok123")) st->saw_auth_header = true;
            if (strstr(hdr, "X-Test-Hdr: magic")) st->saw_custom_header = true;
            st->saw_chunked_req = true;
            const char *resp =
                "HTTP/1.1 200 OK\r\n"
                "Content-Type: text/plain\r\n"
                "Transfer-Encoding: chunked\r\n"
                "Connection: close\r\n\r\n"
                "5;ext=1\r\nHello\r\n"
                "7\r\n, World\r\n"
                "1\r\n!\r\n"
                "0\r\nX-Trailer: ok\r\n\r\n";
            (void)kag_tcp_send_all(cfd, resp, strlen(resp));
        } else if (strstr(hdr, "POST /upload ")) {
            st->streamed_upload_bytes = blen;
            bool ok = (blen == 131072);
            for (size_t i = 0; ok && i < blen; i++) {
                if (body[i] != (uint8_t)((i * 13 + 7) & 0xFF)) ok = false;
            }
            st->streamed_upload_pattern_ok = ok;
            const char *j = "{\"ok\":true,\"uploaded\":131072}";
            char resp[256];
            snprintf(resp, sizeof(resp),
                     "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                     "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
                     strlen(j), j);
            (void)kag_tcp_send_all(cfd, resp, strlen(resp));
        } else if (strstr(hdr, "DELETE /item/7 ")) {
            const char *j = "{\"ok\":true,\"deleted\":7}";
            char resp[256];
            snprintf(resp, sizeof(resp),
                     "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                     "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
                     strlen(j), j);
            (void)kag_tcp_send_all(cfd, resp, strlen(resp));
        } else if (strstr(hdr, "POST /curl-json ")) {
            if (strstr(hdr, "Authorization: Bearer sk-test") &&
                blen > 0 && strstr((const char *)body, "\"hello\":\"curl\"")) {
                st->saw_curl_json = true;
            }
            const char *j = "{\"ok\":true,\"via\":\"curl-json\"}";
            char resp[256];
            snprintf(resp, sizeof(resp),
                     "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                     "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
                     strlen(j), j);
            (void)kag_tcp_send_all(cfd, resp, strlen(resp));
        } else if (strstr(hdr, "POST /curl-mp ")) {
            /* Check multipart boundary contains model field and file content */
            char *bcopy = (char *)malloc(blen + 1);
            memcpy(bcopy, body, blen);
            bcopy[blen] = '\0';
            if (strstr(bcopy, "whisper-1") && strstr(bcopy, "WAVDATA123")) {
                st->saw_curl_multipart = true;
            }
            free(bcopy);
            const char *j = "{\"text\":\"hello world\"}";
            char resp[256];
            snprintf(resp, sizeof(resp),
                     "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                     "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
                     strlen(j), j);
            (void)kag_tcp_send_all(cfd, resp, strlen(resp));
        } else if (strstr(hdr, "GET /ka")) {
            /* Serve 2 keep-alive requests on same connection */
            const char *j1 = "{\"n\":1}";
            char resp[256];
            snprintf(resp, sizeof(resp),
                     "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\nConnection: keep-alive\r\n\r\n%s",
                     strlen(j1), j1);
            (void)kag_tcp_send_all(cfd, resp, strlen(resp));
            /* Read second request on same socket */
            ssize_t r2 = recv(cfd, tmp, sizeof(tmp), 0);
            if (r2 > 0) {
                const char *j2 = "{\"n\":2}";
                snprintf(resp, sizeof(resp),
                         "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
                         strlen(j2), j2);
                (void)kag_tcp_send_all(cfd, resp, strlen(resp));
            }
        }

        free(hdr);
        kag_buf_free(&rx);
        close(cfd);
    }
    return NULL;
}

typedef struct {
    int  listen_fd;
    bool handshake_ok;
    bool saw_token_query;
    bool saw_token_bearer;
    bool saw_pong_ok;
    bool saw_client_text;
    bool saw_client_bin1280;
} mock_ws_state_t;

static int server_read_ws_frame(int fd, kag_buf_t *rx, uint8_t *op_out, uint8_t **pay_out, size_t *len_out) {
    uint8_t tmp[1024];
    while (rx->len < 2) {
        ssize_t r = recv(fd, tmp, sizeof(tmp), 0);
        if (r <= 0) return -1;
        kag_buf_append(rx, tmp, (size_t)r);
    }
    uint8_t op = rx->data[0] & 0x0Fu;
    bool masked = (rx->data[1] & 0x80u) != 0;
    size_t plen = rx->data[1] & 0x7Fu;
    size_t off = 2;
    if (plen == 126) {
        while (rx->len < off + 2) {
            ssize_t r = recv(fd, tmp, sizeof(tmp), 0);
            if (r <= 0) return -1;
            kag_buf_append(rx, tmp, (size_t)r);
        }
        plen = ((size_t)rx->data[off] << 8) | rx->data[off + 1];
        off += 2;
    }
    size_t total = off + (masked ? 4 : 0) + plen;
    while (rx->len < total) {
        ssize_t r = recv(fd, tmp, sizeof(tmp), 0);
        if (r <= 0) return -1;
        kag_buf_append(rx, tmp, (size_t)r);
    }
    uint8_t *p = (uint8_t *)malloc(plen + 1);
    if (plen > 0) memcpy(p, rx->data + off + (masked ? 4 : 0), plen);
    if (masked) {
        const uint8_t *m = rx->data + off;
        for (size_t i = 0; i < plen; i++) p[i] ^= m[i & 3u];
    }
    p[plen] = '\0';
    kag_buf_consume(rx, total);
    *op_out = op;
    *pay_out = p;
    *len_out = plen;
    return 0;
}

static void *mock_ws_thread(void *arg) {
    mock_ws_state_t *st = (mock_ws_state_t *)arg;
    int cfd = accept(st->listen_fd, NULL, NULL);
    if (cfd < 0) return NULL;

    kag_buf_t rx;
    kag_buf_init(&rx);
    uint8_t tmp[2048];
    char *hdr_end = NULL;
    while (!hdr_end) {
        ssize_t r = recv(cfd, tmp, sizeof(tmp), 0);
        if (r <= 0) break;
        kag_buf_append(&rx, tmp, (size_t)r);
        for (size_t i = 0; i + 4 <= rx.len; i++) {
            if (memcmp(rx.data + i, "\r\n\r\n", 4) == 0) {
                hdr_end = (char *)(rx.data + i);
                break;
            }
        }
    }
    if (!hdr_end) {
        kag_buf_free(&rx);
        close(cfd);
        return NULL;
    }
    size_t hlen = (size_t)((uint8_t *)hdr_end - rx.data);
    char *hdr = (char *)malloc(hlen + 1);
    memcpy(hdr, rx.data, hlen);
    hdr[hlen] = '\0';
    kag_buf_consume(&rx, hlen + 4);

    st->saw_token_query = (strstr(hdr, "GET /ws?token=ws-tok ") != NULL);
    st->saw_token_bearer = (strstr(hdr, "Authorization: Bearer ws-tok") != NULL);

    /* Extract Sec-WebSocket-Key */
    const char *kp = strstr(hdr, "Sec-WebSocket-Key:");
    char key[128] = {0};
    if (kp) {
        kp += strlen("Sec-WebSocket-Key:");
        while (*kp == ' ') kp++;
        size_t i = 0;
        while (kp[i] && kp[i] != '\r' && kp[i] != '\n' && i + 1 < sizeof(key)) {
            key[i] = kp[i];
            i++;
        }
        key[i] = '\0';
    }
    free(hdr);

    char kg[200];
    int kglen = snprintf(kg, sizeof(kg), "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
    uint8_t sha[20];
    kag_sha1((const uint8_t *)kg, (size_t)kglen, sha);
    char *acc = kag_b64_encode(sha, 20, NULL);

    /* 1. Send 101 + F41 piggybacked TEXT frame "piggy" in one send! */
    char hs[512];
    int hslen = snprintf(hs, sizeof(hs),
                         "HTTP/1.1 101 Switching Protocols\r\n"
                         "Upgrade: websocket\r\n"
                         "Connection: Upgrade\r\n"
                         "Sec-WebSocket-Accept: %s\r\n\r\n",
                         acc);
    free(acc);
    st->handshake_ok = true;

    uint8_t combined[600];
    memcpy(combined, hs, (size_t)hslen);
    const char *piggy = "piggy";
    combined[hslen + 0] = 0x81u; /* FIN + TEXT */
    combined[hslen + 1] = (uint8_t)strlen(piggy);
    memcpy(combined + hslen + 2, piggy, strlen(piggy));
    (void)kag_tcp_send_all(cfd, combined, (size_t)hslen + 2 + strlen(piggy));

    /* 2. M-3 split-frame test: send 2-byte hdr + 3 bytes of "0123456789", sleep 120ms, then send rest! */
    const char *split_msg = "0123456789";
    uint8_t part1[5] = { 0x81u, 10u, '0', '1', '2' };
    (void)kag_tcp_send_all(cfd, part1, sizeof(part1));
    sleep_ms(120);
    (void)kag_tcp_send_all(cfd, split_msg + 3, 7);

    /* 3. Send PING ("ping42") followed by 1280-byte BINARY (16-bit ext len) + TEXT ("after-ping") */
    uint8_t ping_frame[8] = { 0x89u, 6u, 'p', 'i', 'n', 'g', '4', '2' };
    (void)kag_tcp_send_all(cfd, ping_frame, sizeof(ping_frame));

    uint8_t big_hdr[4] = { 0x82u, 126u, (uint8_t)(1280 >> 8), (uint8_t)(1280 & 0xFF) };
    uint8_t big_pay[1280];
    for (int i = 0; i < 1280; i++) big_pay[i] = (uint8_t)((i * 7 + 3) & 0xFF);
    (void)kag_tcp_send_all(cfd, big_hdr, sizeof(big_hdr));
    (void)kag_tcp_send_all(cfd, big_pay, sizeof(big_pay));

    const char *after = "after-ping";
    uint8_t after_frame[16];
    after_frame[0] = 0x81u;
    after_frame[1] = (uint8_t)strlen(after);
    memcpy(after_frame + 2, after, strlen(after));
    (void)kag_tcp_send_all(cfd, after_frame, 2 + strlen(after));

    /* Read client frames (expect PONG "ping42", 1280B binary, and client TEXT "client-hi") */
    for (int k = 0; k < 3; k++) {
        uint8_t op = 0;
        uint8_t *pay = NULL;
        size_t plen = 0;
        if (server_read_ws_frame(cfd, &rx, &op, &pay, &plen) != 0) break;
        if (op == KAG_WS_OP_PONG && plen == 6 && memcmp(pay, "ping42", 6) == 0) {
            st->saw_pong_ok = true;
        } else if (op == KAG_WS_OP_TEXT && plen == 9 && memcmp(pay, "client-hi", 9) == 0) {
            st->saw_client_text = true;
        } else if (op == KAG_WS_OP_BINARY && plen == 1280 && pay[0] == 0xA5 && pay[1279] == 0x5A) {
            st->saw_client_bin1280 = true;
        }
        free(pay);
    }

    kag_buf_free(&rx);
    close(cfd);
    return NULL;
}

static void test_net(void) {
    printf("[test] kag_net...\n");

    /* SHA-1 FIPS 180-4 vectors */
    uint8_t d[20];
    char hex[41];
    static const char *H = "0123456789abcdef";

    kag_sha1((const uint8_t *)"", 0, d);
    for (int i = 0; i < 20; i++) { hex[i * 2] = H[d[i] >> 4]; hex[i * 2 + 1] = H[d[i] & 0xF]; }
    hex[40] = '\0';
    CHECK_STREQ(hex, "da39a3ee5e6b4b0d3255bfef95601890afd80709", "SHA-1 empty string");

    kag_sha1((const uint8_t *)"abc", 3, d);
    for (int i = 0; i < 20; i++) { hex[i * 2] = H[d[i] >> 4]; hex[i * 2 + 1] = H[d[i] & 0xF]; }
    CHECK_STREQ(hex, "a9993e364706816aba3e25717850c26c9cd0d89d", "SHA-1 'abc'");

    const char *v56 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    kag_sha1((const uint8_t *)v56, strlen(v56), d);
    for (int i = 0; i < 20; i++) { hex[i * 2] = H[d[i] >> 4]; hex[i * 2 + 1] = H[d[i] & 0xF]; }
    CHECK_STREQ(hex, "84983e441c3bd26ebaae4aa1f95129e5e54670f1", "SHA-1 56-byte two-block vector");

    /* RFC 6455 Sec-WebSocket-Accept vector */
    const char *rfc_ws = "dGhlIHNhbXBsZSBub25jZQ==258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    kag_sha1((const uint8_t *)rfc_ws, strlen(rfc_ws), d);
    char *ws_acc = kag_b64_encode(d, 20, NULL);
    CHECK_STREQ(ws_acc, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=", "RFC 6455 Sec-WebSocket-Accept SHA1+Base64");
    free(ws_acc);

    /* Base64 round-trip all 256 byte values + invalid decode rejections */
    uint8_t all256[256];
    for (int i = 0; i < 256; i++) all256[i] = (uint8_t)i;
    size_t b64_len = 0;
    char *b64 = kag_b64_encode(all256, 256, &b64_len);
    uint8_t *dec = NULL;
    size_t dec_len = 0;
    CHECK(kag_b64_decode(b64, b64_len, &dec, &dec_len) == 0, "b64 decode 256B ok");
    CHECK(dec_len == 256 && memcmp(dec, all256, 256) == 0, "b64 round-trip exact 256B");
    free(b64);
    free(dec);
    CHECK(kag_b64_decode("abc", 3, &dec, &dec_len) != 0, "b64 rejects bad length");
    CHECK(kag_b64_decode("@@@@", 4, &dec, &dec_len) != 0, "b64 rejects invalid chars");

    /* Host resolution for 127.0.0.1 & localhost */
    char ip[64];
    CHECK(kag_resolve_host("127.0.0.1", ip, sizeof(ip)) == 0 && strcmp(ip, "127.0.0.1") == 0,
          "resolve 127.0.0.1");
    CHECK(kag_resolve_host("localhost", ip, sizeof(ip)) == 0 && strcmp(ip, "127.0.0.1") == 0,
          "resolve localhost");

    /* HTTP/1.1 + Chunked + Streaming Upload + DELETE + Keep-Alive + libcurl */
    uint16_t hport = 0;
    int hfd = make_listen_sock(&hport);
    CHECK(hfd >= 0, "bound mock HTTP server on port %u", (unsigned int)hport);
    mock_http_state_t hst;
    memset(&hst, 0, sizeof(hst));
    hst.listen_fd = hfd;
    pthread_t hthr;
    pthread_create(&hthr, NULL, mock_http_thread, &hst);

    /* 1. Chunked GET with Bearer + custom header */
    kag_http_header_t chdr = { "X-Test-Hdr", "magic" };
    kag_http_req_t req;
    memset(&req, 0, sizeof(req));
    req.method = "GET";
    req.host = "127.0.0.1";
    req.port = hport;
    req.path = "/chunked";
    req.token = "tok123";
    req.headers = &chdr;
    req.header_count = 1;
    req.timeout_ms = 5000;
    kag_http_resp_t resp;
    CHECK(kag_http_request(&req, &resp) == 0, "HTTP chunked GET ok: %s", resp.err);
    CHECK_EQ_INT(resp.status, 200, "HTTP chunked status 200");
    CHECK_STREQ((const char *)resp.body, "Hello, World!", "HTTP chunked decoded body exact");
    kag_http_resp_free(&resp);

    /* 2. Streaming binary upload via body_fd (128 KiB) */
    char tmp_up[128];
    snprintf(tmp_up, sizeof(tmp_up), "/tmp/kag-upload-%lu.bin", (unsigned long)getpid());
    uint8_t *big = (uint8_t *)malloc(131072);
    for (size_t i = 0; i < 131072; i++) big[i] = (uint8_t)((i * 13 + 7) & 0xFF);
    char ferr[128];
    CHECK(kag_write_file_atomic(tmp_up, big, 131072, true, ferr, sizeof(ferr)) == 0, "wrote temp upload bin");
    free(big);
    int ufd = open(tmp_up, O_RDONLY);
    memset(&req, 0, sizeof(req));
    req.method = "POST";
    req.host = "127.0.0.1";
    req.port = hport;
    req.path = "/upload";
    req.content_type = "application/octet-stream";
    req.use_body_fd = true;
    req.body_fd = ufd;
    req.body_fd_len = 131072;
    req.timeout_ms = 5000;
    CHECK(kag_http_request(&req, &resp) == 0 && resp.status == 200, "HTTP streaming upload ok");
    kag_http_resp_free(&resp);
    close(ufd);
    unlink(tmp_up);

    /* 3. DELETE */
    memset(&req, 0, sizeof(req));
    req.method = "DELETE";
    req.host = "127.0.0.1";
    req.port = hport;
    req.path = "/item/7";
    req.timeout_ms = 5000;
    CHECK(kag_http_request(&req, &resp) == 0 && resp.status == 200 &&
          strstr((const char *)resp.body, "\"deleted\":7") != NULL, "HTTP DELETE ok");
    kag_http_resp_free(&resp);

    /* 4. libcurl POST JSON */
    char curl_url[128];
    snprintf(curl_url, sizeof(curl_url), "http://127.0.0.1:%u/curl-json", (unsigned int)hport);
    const char *cj = "{\"hello\":\"curl\"}";
    CHECK(kag_curl_post_json(curl_url, "sk-test", cj, strlen(cj), 5000, &resp) == 0 &&
          resp.status == 200, "libcurl POST JSON ok: %s", resp.err);
    kag_http_resp_free(&resp);

    /* 5. libcurl POST multipart */
    snprintf(curl_url, sizeof(curl_url), "http://127.0.0.1:%u/curl-mp", (unsigned int)hport);
    kag_form_field_t fld = { "model", "whisper-1" };
    const uint8_t wav_stub[] = "WAVDATA123";
    kag_form_file_t fl = { "file", "utt.wav", "audio/wav", wav_stub, sizeof(wav_stub) - 1 };
    CHECK(kag_curl_post_multipart(curl_url, "sk-test", &fld, 1, &fl, 1, 5000, &resp) == 0 &&
          resp.status == 200 && strstr((const char *)resp.body, "hello world") != NULL,
          "libcurl POST multipart ok: %s", resp.err);
    kag_http_resp_free(&resp);

    /* 6. HTTP Keep-Alive connection */
    kag_http_conn_t ka;
    CHECK(kag_http_conn_open(&ka, "127.0.0.1", hport, 5000) == 0, "keep-alive open");
    memset(&req, 0, sizeof(req));
    req.method = "GET"; req.host = "127.0.0.1"; req.port = hport; req.path = "/ka"; req.timeout_ms = 5000;
    CHECK(kag_http_conn_request(&ka, &req, &resp) == 0 && strstr((const char *)resp.body, "\"n\":1") != NULL,
          "keep-alive req 1 ok");
    kag_http_resp_free(&resp);
    CHECK(kag_http_conn_request(&ka, &req, &resp) == 0 && strstr((const char *)resp.body, "\"n\":2") != NULL,
          "keep-alive req 2 ok");
    kag_http_resp_free(&resp);
    kag_http_conn_close(&ka);

    pthread_join(hthr, NULL);
    close(hfd);
    CHECK(hst.saw_auth_header && hst.saw_custom_header && hst.saw_chunked_req,
          "server received auth + custom headers");
    CHECK(hst.streamed_upload_bytes == 131072 && hst.streamed_upload_pattern_ok,
          "server verified 131072B streamed upload byte-for-byte");
    CHECK(hst.saw_curl_json && hst.saw_curl_multipart, "server verified libcurl JSON & multipart");

    /* WebSocket M-3 Timeout-Safe Peek Framing + F41 + R2-X1 Auto-PONG */
    uint16_t wport = 0;
    int wfd = make_listen_sock(&wport);
    CHECK(wfd >= 0, "bound mock WS server on port %u", (unsigned int)wport);
    mock_ws_state_t wst;
    memset(&wst, 0, sizeof(wst));
    wst.listen_fd = wfd;
    pthread_t wthr;
    pthread_create(&wthr, NULL, mock_ws_thread, &wst);

    kag_ws_t ws;
    char werr[256];
    CHECK(kag_ws_connect(&ws, "127.0.0.1", wport, "/ws", "ws-tok", 5000, werr, sizeof(werr)) == KAG_NET_OK,
          "WS connect ok: %s", werr);

    /* F41 piggybacked frame received cleanly */
    uint8_t op = 0;
    uint8_t *pay = NULL;
    size_t plen = 0;
    CHECK(kag_ws_recv_frame(&ws, &op, &pay, &plen, 1000) == KAG_NET_OK, "F41 piggyback recv ok");
    CHECK(op == KAG_WS_OP_TEXT && plen == 5 && memcmp(pay, "piggy", 5) == 0,
          "F41 piggyback payload exact");
    free(pay);

    /* M-3: short timeout mid-frame MUST return KAG_NET_TIMEOUT without desyncing framing! */
    int rc_mid = kag_ws_recv_frame(&ws, &op, &pay, &plen, 35);
    CHECK_EQ_INT(rc_mid, KAG_NET_TIMEOUT, "M-3 mid-frame timeout returns KAG_NET_TIMEOUT");
    CHECK(pay == NULL, "M-3 mid-frame timeout returns NULL payload");
    CHECK(kag_ws_has_buffered(&ws), "M-3 partial frame preserved in rxbuf");

    /* Next recv completes the exact intact split frame! */
    CHECK(kag_ws_recv_frame(&ws, &op, &pay, &plen, 1000) == KAG_NET_OK, "M-3 resumed frame ok");
    CHECK(op == KAG_WS_OP_TEXT && plen == 10 && memcmp(pay, "0123456789", 10) == 0,
          "M-3 split frame intact after timeout");
    free(pay);

    /* PING -> auto-PONG + receives 1280B binary + receives "after-ping" */
    CHECK(kag_ws_recv_frame(&ws, &op, &pay, &plen, 1000) == KAG_NET_OK, "WS auto-PONG + 1280B binary ok");
    bool bin_ok = (op == KAG_WS_OP_BINARY && plen == 1280 && pay[0] == 3 && pay[1279] == (uint8_t)((1279 * 7 + 3) & 0xFF));
    CHECK(bin_ok, "WS 16-bit ext-len 1280B binary payload exact");
    free(pay);

    CHECK(kag_ws_recv_frame(&ws, &op, &pay, &plen, 1000) == KAG_NET_OK, "WS text after binary ok");
    CHECK(op == KAG_WS_OP_TEXT && plen == 10 && memcmp(pay, "after-ping", 10) == 0,
          "WS payload after auto-PONG exact");
    free(pay);

    uint8_t cbin[1280];
    memset(cbin, 0xCC, sizeof(cbin));
    cbin[0] = 0xA5; cbin[1279] = 0x5A;
    CHECK(kag_ws_send_binary(&ws, cbin, sizeof(cbin)) == KAG_NET_OK, "WS client send_binary 1280B ok");
    CHECK(kag_ws_send_text(&ws, "client-hi", 9) == KAG_NET_OK, "WS client send_text ok");
    pthread_join(wthr, NULL);
    kag_ws_close(&ws);
    close(wfd);

    CHECK(wst.handshake_ok && wst.saw_token_query && wst.saw_token_bearer,
          "WS server verified ?token= and Bearer auth");
    CHECK(wst.saw_pong_ok && wst.saw_client_text && wst.saw_client_bin1280,
          "WS server verified auto-PONG ('ping42'), 1280B binary, and masked client text");
}

/* ============================================================================
 * 4. kag_media Tests (VCSD M-6, libjpeg round-trip, KAG_MINIMAL_JPEG,
 *                     L-5 GIF delay accumulation via ffmpeg, frame-diff)
 * ============================================================================ */

/* Write a valid multi-frame GIF89a with arbitrary per-frame centisecond delays
 * (minimal 4x4 uncompressed LZW images) to test exact L-5 delay accumulation! */
static int write_test_gif(const char *path, const uint16_t *delays_cs, size_t n_frames) {
    kag_buf_t b;
    kag_buf_init(&b);

    /* Header + 4x4 LSD + 4-color GCT */
    const uint8_t hdr[] = {
        'G','I','F','8','9','a',
        4, 0, 4, 0,
        0x91, 0, 0, /* GCT flag=1, size=2^(1+1)=4 colors */
        0x10, 0x20, 0x30,
        0xE0, 0x40, 0x40,
        0x40, 0xE0, 0x40,
        0x40, 0x40, 0xE0
    };
    kag_buf_append(&b, hdr, sizeof(hdr));

    /* Netscape loop extension */
    const uint8_t netscape[] = {
        0x21, 0xFF, 0x0B, 'N','E','T','S','C','A','P','E','2','.','0',
        0x03, 0x01, 0x00, 0x00, 0x00
    };
    kag_buf_append(&b, netscape, sizeof(netscape));

    for (size_t i = 0; i < n_frames; i++) {
        uint8_t gce[8] = {
            0x21, 0xF9, 0x04, 0x04,
            (uint8_t)(delays_cs[i] & 0xFFu),
            (uint8_t)((delays_cs[i] >> 8) & 0xFFu),
            0x00, 0x00
        };
        kag_buf_append(&b, gce, sizeof(gce));

        const uint8_t img_desc[10] = { 0x2C, 0, 0, 0, 0, 4, 0, 4, 0, 0x00 };
        kag_buf_append(&b, img_desc, sizeof(img_desc));

        /* LZW min code size = 2 (clear=4, eoi=5, pixels 0..3): emit clear + 16 pixels (each 3 bits)
         * Wait: even simpler, LZW min code size = 8 (clear=256, eoi=257): each pixel is 9 bits! */
        uint8_t min_cs = 8;
        kag_buf_append(&b, &min_cs, 1);
        /* Pack 9-bit codes: CLEAR(256), 16 pixels of color (i % 4), EOI(257) = 18 * 9 = 162 bits = 21 bytes */
        uint8_t lzw[21];
        memset(lzw, 0, sizeof(lzw));
        uint32_t codes[18];
        codes[0] = 256;
        for (int p = 0; p < 16; p++) codes[1 + p] = (uint32_t)(i & 3u);
        codes[17] = 257;
        int bitpos = 0;
        for (int c = 0; c < 18; c++) {
            uint32_t v = codes[c];
            for (int bit = 0; bit < 9; bit++) {
                if ((v >> bit) & 1u) {
                    lzw[bitpos >> 3] |= (uint8_t)(1u << (bitpos & 7));
                }
                bitpos++;
            }
        }
        uint8_t blksz = (uint8_t)sizeof(lzw);
        kag_buf_append(&b, &blksz, 1);
        kag_buf_append(&b, lzw, sizeof(lzw));
        uint8_t zero = 0;
        kag_buf_append(&b, &zero, 1);
    }

    uint8_t trailer = 0x3Bu;
    kag_buf_append(&b, &trailer, 1);

    int rc = kag_write_file_atomic(path, b.data, b.len, true, NULL, 0);
    kag_buf_free(&b);
    return rc;
}

static void test_media(void) {
    printf("[test] kag_media...\n");
    char err[256];

    /* 1. KAG_MINIMAL_JPEG decodes to 16x16 */
    uint8_t *mrgb = NULL;
    int mw = 0, mh = 0;
    CHECK(kag_is_valid_jpeg(KAG_MINIMAL_JPEG, KAG_MINIMAL_JPEG_LEN), "KAG_MINIMAL_JPEG valid markers");
    CHECK(kag_jpeg_decode_rgb24(KAG_MINIMAL_JPEG, KAG_MINIMAL_JPEG_LEN, &mrgb, &mw, &mh) == 0,
          "KAG_MINIMAL_JPEG decodes cleanly");
    CHECK_EQ_INT(mw, 16, "KAG_MINIMAL_JPEG width=16");
    CHECK_EQ_INT(mh, 16, "KAG_MINIMAL_JPEG height=16");
    free(mrgb);

    /* 2. libjpeg RGB24 encode/decode round-trip + baseline SOF0 verification */
    const int W = 128, H = 96;
    uint8_t *src_rgb = (uint8_t *)malloc((size_t)W * (size_t)H * 3u);
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            size_t off = ((size_t)y * (size_t)W + (size_t)x) * 3u;
            src_rgb[off]     = (uint8_t)(x * 2);
            src_rgb[off + 1] = (uint8_t)(y * 2);
            src_rgb[off + 2] = (uint8_t)(((x + y) * 1) & 0xFF);
        }
    }
    uint8_t *jpg = NULL;
    size_t jpg_len = 0;
    CHECK(kag_jpeg_encode_rgb24(src_rgb, W, H, 90, &jpg, &jpg_len) == 0 && jpg_len > 100,
          "libjpeg encode 128x96 ok");
    CHECK(kag_is_valid_jpeg(jpg, jpg_len), "encoded JPEG has SOI..EOI");
    /* Verify baseline SOF0 (0xFF 0xC0) present and progressive SOF2 (0xFF 0xC2) absent */
    bool has_sof0 = false, has_sof2 = false;
    for (size_t i = 0; i + 1 < jpg_len; i++) {
        if (jpg[i] == 0xFF && jpg[i + 1] == 0xC0) has_sof0 = true;
        if (jpg[i] == 0xFF && jpg[i + 1] == 0xC2) has_sof2 = true;
    }
    CHECK(has_sof0 && !has_sof2, "encoded JPEG is baseline DCT (SOF0, not progressive)");

    uint8_t *dec_rgb = NULL;
    int dw = 0, dh = 0;
    CHECK(kag_jpeg_decode_rgb24(jpg, jpg_len, &dec_rgb, &dw, &dh) == 0, "libjpeg decode ok");
    CHECK(dw == W && dh == H, "decoded JPEG dimensions match 128x96");
    double abs_err = 0.0;
    for (size_t i = 0; i < (size_t)W * (size_t)H * 3u; i++) {
        abs_err += fabs((double)src_rgb[i] - (double)dec_rgb[i]);
    }
    abs_err /= (double)(W * H * 3);
    CHECK(abs_err < 5.0, "libjpeg round-trip mean abs error < 5.0 (got %.2f)", abs_err);

    /* Corrupt JPEG must fail cleanly (setjmp error handler) */
    const uint8_t garbage[] = { 0xFF, 0xD8, 0x00, 0x11, 0x22, 0x33 };
    uint8_t *bad_rgb = NULL;
    CHECK(kag_jpeg_decode_rgb24(garbage, sizeof(garbage), &bad_rgb, &dw, &dh) != 0 && bad_rgb == NULL,
          "corrupt JPEG rejected without aborting");

    /* 3. VCSD 12-byte LE pack/unpack + M-6 exact bounds */
    uint8_t *vcsd = NULL;
    size_t vcsd_len = 0;
    CHECK(kag_vcsd_pack(jpg, jpg_len, true, false, 0x1234, &vcsd, &vcsd_len) == 0,
          "VCSD pack ok");
    CHECK_EQ_INT(vcsd_len, 12 + jpg_len, "VCSD packed size");
    kag_vcsd_frame_t vf;
    CHECK(kag_vcsd_unpack(vcsd, vcsd_len, &vf, err, sizeof(err)) == 0, "VCSD unpack ok: %s", err);
    CHECK(vf.pip == true && vf.dismiss_on_touch == false && vf.seq == 0x1234 &&
          vf.jpeg_len == jpg_len && memcmp(vf.jpeg, jpg, jpg_len) == 0,
          "VCSD fields & payload exact");

    /* M-6 exact bounds rejections */
    CHECK(kag_vcsd_unpack(vcsd, 11, &vf, err, sizeof(err)) != 0, "M-6 VCSD rejects < 12 bytes");
    CHECK(kag_vcsd_unpack(vcsd, vcsd_len - 1, &vf, err, sizeof(err)) != 0,
          "M-6 VCSD rejects truncated payload");
    uint8_t *vcsd_extra = (uint8_t *)malloc(vcsd_len + 1);
    memcpy(vcsd_extra, vcsd, vcsd_len);
    vcsd_extra[vcsd_len] = 0xAA;
    CHECK(kag_vcsd_unpack(vcsd_extra, vcsd_len + 1, &vf, err, sizeof(err)) != 0,
          "M-6 VCSD rejects trailing extra byte");
    free(vcsd_extra);
    vcsd[0] = 'X';
    CHECK(kag_vcsd_unpack(vcsd, vcsd_len, &vf, err, sizeof(err)) != 0, "VCSD rejects bad magic");
    free(vcsd);

    /* 4. Frame-diff scorer */
    CHECK(kag_frame_diff_score(src_rgb, src_rgb, W, H) == 0.0, "identical RGB24 diff == 0.0");
    uint8_t *inv_rgb = (uint8_t *)malloc((size_t)W * (size_t)H * 3u);
    for (size_t i = 0; i < (size_t)W * (size_t)H * 3u; i++) inv_rgb[i] = (uint8_t)(255 - src_rgb[i]);
    double diff_rgb = kag_frame_diff_score(src_rgb, inv_rgb, W, H);
    CHECK(diff_rgb > 0.35, "inverted RGB24 diff > 0.35 (got %.4f)", diff_rgb);

    uint8_t *jpg2 = NULL;
    size_t jpg2_len = 0;
    CHECK(kag_jpeg_encode_rgb24(inv_rgb, W, H, 85, &jpg2, &jpg2_len) == 0, "encode inverted JPEG");
    CHECK(kag_jpeg_diff_score(jpg, jpg_len, jpg, jpg_len) == 0.0, "identical JPEG diff == 0.0");
    double diff_jpg = kag_jpeg_diff_score(jpg, jpg_len, jpg2, jpg2_len);
    CHECK(diff_jpg > 0.35, "different JPEG diff > 0.35 (got %.4f)", diff_jpg);
    free(inv_rgb);
    free(jpg2);

    /* 5. kag_pack_media_to_vcaf + L-5 GIF frame delay accumulation */
    char gif_path[128];
    snprintf(gif_path, sizeof(gif_path), "/tmp/kag-l5-%lu.gif", (unsigned long)getpid());
    /* 10 frames with delays 50..140 ms (in centiseconds: 5..14), total = 950 ms */
    const uint16_t delays_cs[10] = { 5, 6, 7, 8, 9, 10, 11, 12, 13, 14 };
    CHECK(write_test_gif(gif_path, delays_cs, 10) == 0, "wrote 10-frame test GIF");

    uint8_t *vcaf = NULL;
    size_t vcaf_len = 0;
    CHECK(kag_pack_media_to_vcaf(gif_path, 64, 64, 4, 12, 75, &vcaf, &vcaf_len, err, sizeof(err)) == 0,
          "pack 10-frame GIF to 4-frame VCAF ok: %s", err);
    if (vcaf && vcaf_len >= 12 + 4 * 12) {
        CHECK(memcmp(vcaf, "VCAF", 4) == 0, "VCAF magic present");
        uint16_t nf = (uint16_t)(vcaf[8] | ((uint16_t)vcaf[9] << 8));
        CHECK_EQ_INT(nf, 4, "VCAF has 4 sampled frames (step=3)");
        /* Expected L-5 delays:
         * f0: 50+60+70 = 180, f1: 80+90+100 = 270, f2: 110+120+130 = 360, f3: 140 */
        const uint16_t exp_d[4] = { 180, 270, 360, 140 };
        uint32_t total_ms = 0;
        for (int i = 0; i < 4; i++) {
            const uint8_t *ent = vcaf + 12 + i * 12;
            uint32_t off = ent[0] | ((uint32_t)ent[1] << 8) | ((uint32_t)ent[2] << 16) | ((uint32_t)ent[3] << 24);
            uint32_t jlen = ent[4] | ((uint32_t)ent[5] << 8) | ((uint32_t)ent[6] << 16) | ((uint32_t)ent[7] << 24);
            uint16_t dms = (uint16_t)(ent[8] | ((uint16_t)ent[9] << 8));
            CHECK_EQ_INT(dms, exp_d[i], "L-5 accumulated GIF frame delay exact");
            CHECK(off + jlen <= vcaf_len && kag_is_valid_jpeg(vcaf + off, jlen),
                  "VCAF embedded JPEG frame valid");
            total_ms += dms;
        }
        CHECK_EQ_INT(total_ms, 950, "L-5 total animation duration preserved (950 ms)");
    }
    free(vcaf);
    unlink(gif_path);

    /* Single-frame JPEG packed via kag_pack_media_to_vcaf returns raw baseline JPEG */
    char jpg_path[128];
    snprintf(jpg_path, sizeof(jpg_path), "/tmp/kag-single-%lu.jpg", (unsigned long)getpid());
    CHECK(kag_write_file_atomic(jpg_path, jpg, jpg_len, true, err, sizeof(err)) == 0, "wrote temp JPEG");
    uint8_t *packed_single = NULL;
    size_t packed_single_len = 0;
    CHECK(kag_pack_media_to_vcaf(jpg_path, 64, 64, 48, 12, 75, &packed_single, &packed_single_len,
                                 err, sizeof(err)) == 0 &&
          kag_is_valid_jpeg(packed_single, packed_single_len),
          "single-frame pack outputs raw baseline JPEG (not VCAF)");
    free(packed_single);
    unlink(jpg_path);

    /* Synthetic VCAF builder */
    CHECK(kag_make_synthetic_vcaf(3, 64, 48, 80, 75, &vcaf, &vcaf_len) == 0 &&
          vcaf_len > 48 && memcmp(vcaf, "VCAF", 4) == 0, "kag_make_synthetic_vcaf ok");
    free(vcaf);

    free(src_rgb);
    free(dec_rgb);
    free(jpg);
}

/* ============================================================================
 * 5. kag_dsp Tests (VCVA M-6, NLMS AEC ERLE, VAD, Segmenter, WakeWordGate,
 *                   WAV PCM16, espeak-ng -- "-5 degrees" M-28)
 * ============================================================================ */

static void test_dsp(void) {
    printf("[test] kag_dsp...\n");
    char err[256];

    /* 1. VCVA M-6 exact bounds validation */
    uint8_t frame640[KAG_VOICE_FRAME_BYTES];
    uint8_t frame1280[KAG_VOICE_FRAME_BYTES * 2];
    for (size_t i = 0; i < sizeof(frame640); i++) frame640[i] = (uint8_t)(i & 0xFF);
    for (size_t i = 0; i < sizeof(frame1280); i++) frame1280[i] = (uint8_t)((i * 3) & 0xFF);

    uint8_t *pkt = NULL;
    size_t pkt_len = 0;
    kag_vcva_packet_t vp;

    /* Valid HAS_REF uplink frame (1280B payload) */
    uint8_t flags = KAG_VCVA_FLAG_UPLINK | KAG_VCVA_FLAG_HAS_REF | KAG_VCVA_FLAG_PLAY_ACTIVE;
    CHECK(kag_vcva_pack(frame1280, sizeof(frame1280), 7, 123, 987654, flags, &pkt, &pkt_len) == 0,
          "VCVA pack HAS_REF ok");
    CHECK(kag_vcva_unpack(pkt, pkt_len, &vp, err, sizeof(err)) == 0, "VCVA unpack HAS_REF ok: %s", err);
    CHECK(vp.gen == 7 && vp.seq == 123 && vp.ts_ms == 987654 &&
          vp.has_ref && vp.play_active && vp.uplink &&
          vp.mic_len == 640 && vp.ref_len == 640 &&
          memcmp(vp.mic, frame1280, 640) == 0 && memcmp(vp.ref, frame1280 + 640, 640) == 0,
          "VCVA HAS_REF fields & mic/ref slices exact");

    /* M-6: Truncated HAS_REF frame MUST be rejected! */
    CHECK(kag_vcva_unpack(pkt, KAG_VCVA_HDR_SIZE + 640, &vp, err, sizeof(err)) != 0,
          "M-6 VCVA rejects truncated HAS_REF (640B)");
    CHECK(kag_vcva_unpack(pkt, pkt_len - 2, &vp, err, sizeof(err)) != 0,
          "M-6 VCVA rejects truncated HAS_REF (1278B)");
    free(pkt);

    /* Valid uplink without ref (640B) */
    CHECK(kag_vcva_pack(frame640, 640, 2, 5, 100, KAG_VCVA_FLAG_UPLINK, &pkt, &pkt_len) == 0,
          "VCVA pack uplink ok");
    CHECK(kag_vcva_unpack(pkt, pkt_len, &vp, err, sizeof(err)) == 0 &&
          !vp.has_ref && vp.ref == NULL && vp.mic_len == 640,
          "VCVA unpack uplink ok");
    CHECK(kag_vcva_unpack(pkt, KAG_VCVA_HDR_SIZE + 320, &vp, err, sizeof(err)) != 0,
          "M-6 VCVA rejects truncated uplink (320B)");
    free(pkt);

    /* Valid downlink multi-frame (2 * 640B) + reject non-multiple */
    CHECK(kag_vcva_pack(frame1280, 1280, 3, 9, 200, 0, &pkt, &pkt_len) == 0, "VCVA pack 2x downlink");
    CHECK(kag_vcva_unpack(pkt, pkt_len, &vp, err, sizeof(err)) == 0 && vp.mic_len == 1280,
          "VCVA unpack 2x downlink ok");
    CHECK(kag_vcva_unpack(pkt, KAG_VCVA_HDR_SIZE + 700, &vp, err, sizeof(err)) != 0,
          "M-6 VCVA rejects non-multiple downlink (700B)");
    free(pkt);

    /* 2. 128-tap NLMS AEC ERLE (> 40 dB, targeting ~100+ dB!) */
    kag_nlms_aec_t aec;
    kag_nlms_aec_init(&aec, 128, 0.35, 1e6);

    const int n_frames = 150; /* 3 seconds @ 16 kHz */
    const int total_s = n_frames * KAG_VOICE_FRAME_SAMPLES;
    int16_t *ref_sig = (int16_t *)calloc((size_t)total_s, sizeof(int16_t));
    int16_t *mic_sig = (int16_t *)calloc((size_t)total_s, sizeof(int16_t));
    int16_t *out_sig = (int16_t *)calloc((size_t)total_s, sizeof(int16_t));

    /* Deterministic broadband PRNG excitation so all 128 taps converge cleanly */
    uint32_t rng = 0x12345678u;
    for (int i = 0; i < total_s; i++) {
        rng = rng * 1664525u + 1013904223u;
        int32_t s = ((int32_t)(rng >> 16) - 32768) / 3; /* ~[-10922, 10922] */
        ref_sig[i] = (int16_t)s;
    }
    /* Multi-tap linear acoustic echo path within 128 taps */
    for (int i = 0; i < total_s; i++) {
        double e = 0.0;
        if (i >= 10) e += 0.55 * (double)ref_sig[i - 10];
        if (i >= 24) e -= 0.25 * (double)ref_sig[i - 24];
        if (i >= 47) e += 0.12 * (double)ref_sig[i - 47];
        if (i >= 80) e -= 0.06 * (double)ref_sig[i - 80];
        mic_sig[i] = (int16_t)llround(e);
    }

    for (int f = 0; f < n_frames; f++) {
        size_t off = (size_t)f * KAG_VOICE_FRAME_SAMPLES;
        kag_nlms_aec_process(&aec, mic_sig + off, ref_sig + off,
                             KAG_VOICE_FRAME_SAMPLES, true, out_sig + off);
    }

    double mic_pow = 0.0, res_pow = 0.0;
    for (int i = (n_frames - 30) * KAG_VOICE_FRAME_SAMPLES; i < total_s; i++) {
        mic_pow += (double)mic_sig[i] * (double)mic_sig[i];
        res_pow += (double)out_sig[i] * (double)out_sig[i];
    }
    double erle_db = 10.0 * log10((mic_pow + 1e-9) / (res_pow + 1e-9));
    printf("       NLMS AEC ERLE = %.1f dB\n", erle_db);
    CHECK(erle_db > 40.0, "NLMS AEC ERLE > 40 dB (got %.1f dB)", erle_db);

    /* Double-talk freeze: strong near-end speech passes through without being wiped */
    int16_t dt_mic[KAG_VOICE_FRAME_SAMPLES];
    int16_t dt_out[KAG_VOICE_FRAME_SAMPLES];
    for (int i = 0; i < KAG_VOICE_FRAME_SAMPLES; i++) {
        int32_t near = (int32_t)(16000.0 * sin(2.0 * 3.1415926535 * 600.0 * (double)i / 16000.0));
        int32_t sum = near + (int32_t)mic_sig[total_s - KAG_VOICE_FRAME_SAMPLES + i];
        if (sum > 32767) sum = 32767;
        if (sum < -32768) sum = -32768;
        dt_mic[i] = (int16_t)sum;
    }
    kag_nlms_aec_process(&aec, dt_mic, ref_sig + total_s - KAG_VOICE_FRAME_SAMPLES,
                         KAG_VOICE_FRAME_SAMPLES, true, dt_out);
    double dt_pow = 0.0;
    for (int i = 0; i < KAG_VOICE_FRAME_SAMPLES; i++) dt_pow += (double)dt_out[i] * (double)dt_out[i];
    CHECK(sqrt(dt_pow / KAG_VOICE_FRAME_SAMPLES) > 8000.0,
          "NLMS AEC double-talk preserves near-end speech");

    free(ref_sig);
    free(mic_sig);
    free(out_sig);

    /* 2b. 512-tap mirrored ring-buffer NLMS AEC convergence + wrap-around regression */
    {
        kag_nlms_aec_t aec_clamp;
        kag_nlms_aec_init(&aec_clamp, 1024, 0.35, 1e6);
        CHECK_EQ_INT(aec_clamp.taps, KAG_NLMS_MAX_TAPS, "NLMS taps clamped to KAG_NLMS_MAX_TAPS (512)");
        CHECK_EQ_INT(KAG_NLMS_MAX_TAPS, 512, "KAG_NLMS_MAX_TAPS == 512");

        kag_nlms_aec_t aec512;
        kag_nlms_aec_init(&aec512, 512, 0.35, 1e6);
        const int nf512 = 250; /* 80,000 samples -> >156 full 512-tap ring wrap-arounds */
        const int tot512 = nf512 * KAG_VOICE_FRAME_SAMPLES;
        int16_t *ref512 = (int16_t *)calloc((size_t)tot512, sizeof(int16_t));
        int16_t *mic512 = (int16_t *)calloc((size_t)tot512, sizeof(int16_t));
        int16_t *out512 = (int16_t *)calloc((size_t)tot512, sizeof(int16_t));

        uint32_t rng512 = 0xCAFEBABEu;
        for (int i = 0; i < tot512; i++) {
            rng512 = rng512 * 1664525u + 1013904223u;
            ref512[i] = (int16_t)(((int32_t)(rng512 >> 16) - 32768) / 3);
        }
        /* Long room echo tail up to tap 505 (near 512 boundary) */
        for (int i = 0; i < tot512; i++) {
            double e = 0.0;
            if (i >= 120) e += 0.50 * (double)ref512[i - 120];
            if (i >= 260) e -= 0.25 * (double)ref512[i - 260];
            if (i >= 380) e += 0.14 * (double)ref512[i - 380];
            if (i >= 505) e -= 0.08 * (double)ref512[i - 505];
            mic512[i] = (int16_t)llround(e);
        }

        /* Mix standard 320-sample frames and one oversized >4096-sample block to
         * cover both stack/heap tmp paths and periodic norm re-sync. */
        kag_nlms_aec_process(&aec512, mic512, ref512, 5120, true, out512);
        for (int f = 16; f < nf512; f++) {
            size_t off = (size_t)f * KAG_VOICE_FRAME_SAMPLES;
            kag_nlms_aec_process(&aec512, mic512 + off, ref512 + off,
                                 KAG_VOICE_FRAME_SAMPLES, true, out512 + off);
        }
        double mp512 = 0.0, rp512 = 0.0;
        for (int i = (nf512 - 30) * KAG_VOICE_FRAME_SAMPLES; i < tot512; i++) {
            mp512 += (double)mic512[i] * (double)mic512[i];
            rp512 += (double)out512[i] * (double)out512[i];
        }
        double erle512_db = 10.0 * log10((mp512 + 1e-9) / (rp512 + 1e-9));
        printf("       NLMS AEC 512-tap ERLE = %.1f dB\n", erle512_db);
        CHECK(erle512_db >= 180.0, "512-tap NLMS AEC ERLE >= 180 dB (got %.1f dB)", erle512_db);
        CHECK(aec512.pos >= 0 && aec512.pos < 512, "512-tap ring pos stays in [0, 512)");
        kag_nlms_aec_reset(&aec512);
        CHECK(aec512.pos == 0 && aec512.x_energy == 0.0, "512-tap reset clears pos & x_energy");

        /* Non-multiple-of-8 prime tap count (taps=13) tail-loop & wrap-around check */
        kag_nlms_aec_t aec13;
        kag_nlms_aec_init(&aec13, 13, 0.35, 1e6);
        int16_t *mic13 = (int16_t *)calloc(80u * KAG_VOICE_FRAME_SAMPLES, sizeof(int16_t));
        int16_t *out13 = (int16_t *)calloc(80u * KAG_VOICE_FRAME_SAMPLES, sizeof(int16_t));
        for (int i = 0; i < 80 * KAG_VOICE_FRAME_SAMPLES; i++) {
            double e = (i >= 11) ? 0.6 * (double)ref512[i - 11] : 0.0;
            mic13[i] = (int16_t)llround(e);
        }
        for (int f = 0; f < 80; f++) {
            size_t off = (size_t)f * KAG_VOICE_FRAME_SAMPLES;
            kag_nlms_aec_process(&aec13, mic13 + off, ref512 + off,
                                 KAG_VOICE_FRAME_SAMPLES, true, out13 + off);
        }
        double mp13 = 0.0, rp13 = 0.0;
        for (int i = 60 * KAG_VOICE_FRAME_SAMPLES; i < 80 * KAG_VOICE_FRAME_SAMPLES; i++) {
            mp13 += (double)mic13[i] * (double)mic13[i];
            rp13 += (double)out13[i] * (double)out13[i];
        }
        double erle13_db = 10.0 * log10((mp13 + 1e-9) / (rp13 + 1e-9));
        CHECK(erle13_db >= 90.0, "13-tap scalar-tail NLMS AEC ERLE >= 90 dB (got %.1f dB)", erle13_db);

        /* L9: Bit-accuracy comparison against a straightforward shift-register NLMS reference */
        const int ref_taps_list[3] = { 13, 128, 512 };
        for (int ti = 0; ti < 3; ti++) {
            const int T = ref_taps_list[ti];
            kag_nlms_aec_t ring_aec;
            kag_nlms_aec_init(&ring_aec, T, 0.35, 1e6);

            float rw[KAG_NLMS_MAX_TAPS];
            float rx[KAG_NLMS_MAX_TAPS];
            memset(rw, 0, sizeof(rw));
            memset(rx, 0, sizeof(rx));

            /* Mix 320-sample frames and one 4500-sample block (>4096 energy re-sync) */
            const size_t blk_lens[6] = { 320u, 320u, 4500u, 320u, 320u, 320u };
            size_t off = 0;
            int max_diff = 0;
            for (int bi = 0; bi < 6; bi++) {
                const size_t ns = blk_lens[bi];
                int16_t *ring_out = (int16_t *)malloc(ns * sizeof(int16_t));
                int16_t *sr_out   = (int16_t *)malloc(ns * sizeof(int16_t));
                float   *sr_tmp   = (float *)malloc(ns * sizeof(float));
                const int16_t *m_in = mic512 + off;
                const int16_t *r_in = ref512 + off;

                kag_nlms_aec_process(&ring_aec, m_in, r_in, ns, true, ring_out);

                double rs = 0.0, ms = 0.0;
                for (size_t i = 0; i < ns; i++) {
                    rs += (double)r_in[i] * (double)r_in[i];
                    ms += (double)m_in[i] * (double)m_in[i];
                }
                double re = rs / (double)ns;
                double me = ms / (double)ns;
                bool ad = (re > 1e4) && (me < re * 6.0);
                double osum = 0.0;
                for (size_t i = 0; i < ns; i++) {
                    if (T > 1) memmove(rx + 1, rx, (size_t)(T - 1) * sizeof(float));
                    rx[0] = (float)r_in[i];
                    double xe = 0.0;
                    float y = 0.0f;
                    for (int k = 0; k < T; k++) {
                        xe += (double)rx[k] * (double)rx[k];
                        y += rw[k] * rx[k];
                    }
                    float e = (float)m_in[i] - y;
                    if (ad) {
                        float step = (float)((0.35 / (1e6 + xe)) * (double)e);
                        for (int k = 0; k < T; k++) rw[k] += step * rx[k];
                    }
                    sr_tmp[i] = e;
                    osum += (double)e * (double)e;
                }
                if (ad && osum < 0.08 * re * (double)ns) {
                    for (size_t i = 0; i < ns; i++) sr_tmp[i] *= 0.5f;
                }
                for (size_t i = 0; i < ns; i++) {
                    double v = (double)sr_tmp[i];
                    if (v > 32767.0) v = 32767.0;
                    else if (v < -32768.0) v = -32768.0;
                    sr_out[i] = (int16_t)llround(v);
                    int d = (int)ring_out[i] - (int)sr_out[i];
                    if (d < 0) d = -d;
                    if (d > max_diff) max_diff = d;
                }
                free(ring_out);
                free(sr_out);
                free(sr_tmp);
                off += ns;
            }
            CHECK(max_diff <= 1,
                  "L9 mirrored ring NLMS (%d taps) matches shift-register reference (max_diff=%d)",
                  T, max_diff);
        }

        /* L7: Direct in-place aec.taps mutation auto-resets mirrored ring cleanly */
        {
            kag_nlms_aec_t mut_aec;
            kag_nlms_aec_init(&mut_aec, 128, 0.35, 1e6);
            int16_t tmp_out[KAG_VOICE_FRAME_SAMPLES];
            kag_nlms_aec_process(&mut_aec, mic512, ref512, KAG_VOICE_FRAME_SAMPLES, true, tmp_out);
            mut_aec.taps = 64;
            kag_nlms_aec_process(&mut_aec, mic512 + KAG_VOICE_FRAME_SAMPLES,
                                 ref512 + KAG_VOICE_FRAME_SAMPLES,
                                 KAG_VOICE_FRAME_SAMPLES, true, tmp_out);
            CHECK(mut_aec.last_taps == 64 && mut_aec.pos >= 0 && mut_aec.pos < 64,
                  "L7 in-place taps mutation auto-resets mirrored ring safely");
        }

        free(mic13);
        free(out13);
        free(ref512);
        free(mic512);
        free(out512);
    }

    /* 3. VAD + UtteranceSegmenter (200 ms pre-roll) */
    kag_segmenter_t seg;
    CHECK(kag_segmenter_init(&seg, 16000, 320, 200, 240, 15000) == 0, "segmenter init ok");
    int16_t quiet_f[KAG_VOICE_FRAME_SAMPLES];
    int16_t speech_f[KAG_VOICE_FRAME_SAMPLES];
    memset(quiet_f, 0, sizeof(quiet_f));
    for (int i = 0; i < KAG_VOICE_FRAME_SAMPLES; i++) {
        speech_f[i] = (int16_t)(9000.0 * sin(2.0 * 3.1415926535 * 1000.0 * (double)i / 16000.0));
    }

    bool saw_started = false;
    bool saw_ended = false;
    uint8_t *captured_utt = NULL;
    size_t captured_len = 0;

    /* 15 quiet frames with recognizable tiny low-amplitude marker (amp=12) in pre-roll */
    for (int f = 0; f < 15; f++) {
        for (int i = 0; i < KAG_VOICE_FRAME_SAMPLES; i++) quiet_f[i] = (int16_t)(f + 1);
        kag_seg_result_t sr;
        kag_segmenter_process(&seg, quiet_f, KAG_VOICE_FRAME_SAMPLES, false, &sr);
        CHECK(!sr.vad.speech && sr.utterance == NULL, "quiet frame stays silent");
    }
    /* 20 speech frames */
    for (int f = 0; f < 20; f++) {
        kag_seg_result_t sr;
        kag_segmenter_process(&seg, speech_f, KAG_VOICE_FRAME_SAMPLES, false, &sr);
        if (sr.vad.started) saw_started = true;
        free(sr.utterance);
    }
    /* 22 quiet frames -> triggers 18-frame hangover end */
    memset(quiet_f, 0, sizeof(quiet_f));
    for (int f = 0; f < 22; f++) {
        kag_seg_result_t sr;
        kag_segmenter_process(&seg, quiet_f, KAG_VOICE_FRAME_SAMPLES, false, &sr);
        if (sr.vad.ended) saw_ended = true;
        if (sr.utterance) {
            captured_utt = sr.utterance;
            captured_len = sr.utterance_len;
        }
    }
    CHECK(saw_started && saw_ended, "VAD onset & hangover end fired");
    CHECK(captured_utt != NULL && captured_len >= (10u + 18u) * KAG_VOICE_FRAME_BYTES,
          "segmenter emitted complete utterance with 200 ms pre-roll (len=%zu)", captured_len);
    if (captured_utt) {
        /* 15 quiet frames (markers 1..15) + 2 speech onset frames before 3rd onset trigger
         * => 10-frame pre-roll starts at marker frame #8! */
        int16_t first_s = (int16_t)(captured_utt[0] | ((uint16_t)captured_utt[1] << 8));
        CHECK(first_s == 8, "200 ms pre-roll preserved oldest buffered frame (got %d, expected 8)", first_s);
        free(captured_utt);
    }
    kag_segmenter_free(&seg);

    /* 4. WakeWordGate (15 s follow-up window) */
    kag_wake_gate_t wg;
    kag_wake_gate_init(&wg, "hey kosmo", 15.0);
    kag_wake_result_t wr;

    wr = kag_wake_gate_check(&wg, "hello world", 10.0);
    CHECK(!wr.matched, "wake gate ignores non-wake text when asleep");

    wr = kag_wake_gate_check(&wg, "theykosmo test", 10.5);
    CHECK(!wr.matched, "wake gate enforces word boundaries");

    wr = kag_wake_gate_check(&wg, "Hey, Kosmo! What time is it?", 11.0);
    CHECK(wr.matched && wr.wake_hit && !wr.activated_only && !wr.in_followup,
          "wake gate matches punctuation-insensitive wake phrase");
    CHECK_STREQ(wr.text, "What time is it?", "wake gate extracts clean remainder");
    CHECK(kag_wake_gate_is_awake(&wg, 25.9), "wake gate stays awake within 15s window");

    wr = kag_wake_gate_check(&wg, "tell me a joke", 20.0);
    CHECK(wr.matched && !wr.wake_hit && wr.in_followup, "wake gate passes follow-up within 15s");
    CHECK_STREQ(wr.text, "tell me a joke", "follow-up keeps full text");

    wr = kag_wake_gate_check(&wg, "too late", 36.0);
    CHECK(!wr.matched, "wake gate expires after 15s follow-up window");

    wr = kag_wake_gate_check(&wg, "Hey Kosmo!", 40.0);
    CHECK(wr.matched && wr.wake_hit && wr.activated_only && wr.text[0] == '\0',
          "wake-only phrase marks activated_only=true");

    /* 5. WAV PCM16 build/parse round-trip */
    int16_t wav_in[64];
    for (int i = 0; i < 64; i++) wav_in[i] = (int16_t)((i - 32) * 512);
    uint8_t *wav_buf = NULL;
    size_t wav_len = 0;
    CHECK(kag_wav_build_pcm16(wav_in, 64, 16000, 1, &wav_buf, &wav_len) == 0, "WAV build ok");
    CHECK(kag_is_valid_wav(wav_buf, wav_len) && wav_len == 44 + 128, "WAV header & size exact");

    int16_t *wav_out = NULL;
    size_t wav_ns = 0;
    uint32_t wrate = 0;
    uint16_t wch = 0;
    CHECK(kag_wav_parse_pcm16(wav_buf, wav_len, &wav_out, &wav_ns, &wrate, &wch, err, sizeof(err)) == 0,
          "WAV parse ok: %s", err);
    CHECK(wav_ns == 64 && wrate == 16000 && wch == 1 &&
          memcmp(wav_in, wav_out, sizeof(wav_in)) == 0, "WAV round-trip sample-exact");
    free(wav_buf);
    free(wav_out);

    /* 6. M-28: espeak-ng -- "-5 degrees" streaming PCM16 test */
    kag_tts_stream_t ts;
    CHECK(kag_tts_stream_open(&ts, "-5 degrees", 16000, 320, err, sizeof(err)) == 0,
          "M-28 TTS stream opens cleanly for '-5 degrees': %s", err);
    int tts_frames = 0;
    int non_zero_samples = 0;
    int16_t fbuf[320];
    while (true) {
        ssize_t got = kag_tts_stream_read_frame(&ts, fbuf, 320);
        if (got <= 0) break;
        tts_frames++;
        for (int i = 0; i < got; i++) {
            if (fbuf[i] != 0) non_zero_samples++;
        }
    }
    kag_tts_stream_close(&ts);
    printf("       espeak-ng -- \"-5 degrees\": %d frames (%d ms), %d non-zero samples\n",
           tts_frames, tts_frames * 20, non_zero_samples);
    CHECK(tts_frames >= 10 && non_zero_samples > 100,
          "M-28 espeak-ng -- \"-5 degrees\" synthesized real audio frames");

    /* Early abort TTS close after 2 frames leaves zero zombies/leaks */
    CHECK(kag_tts_stream_open(&ts, "This is a longer sentence to test early stream cancellation cleanly.",
                              16000, 320, err, sizeof(err)) == 0,
          "TTS stream open for early-abort test");
    CHECK(kag_tts_stream_read_frame(&ts, fbuf, 320) == 320, "TTS read frame 1 before abort");
    CHECK(kag_tts_stream_read_frame(&ts, fbuf, 320) == 320, "TTS read frame 2 before abort");
    kag_tts_stream_close(&ts);
    CHECK(!ts.open && ts.out_fd == -1 && ts.p1 == -1 && ts.p2 == -1,
          "TTS early abort cleanly closed & reaped children");
}

/* ============================================================================
 * 6. kag_client Tests (Mock TCP RPC, M-1 Auth Event Stream, HTTP, H-12 Prompt,
 *                      R2-M28-L2 Synth <=24, M28-H1 Scrapbook, Presets)
 * ============================================================================ */

typedef struct {
    int  tcp_listen_fd;
    int  http_listen_fd;
    bool saw_tcp_auth;
    bool saw_express_cmd;
    bool saw_say_utf8;
    bool saw_ota_stream;
    bool saw_scrapbook_del_id;
    bool saw_scrapbook_del_all;
    bool saw_synth_24;
    bool saw_prompt_post;
} mock_board_t;

static void *mock_tcp_board_thread(void *arg) {
    mock_board_t *mb = (mock_board_t *)arg;
    /* Serve 4 TCP connections:
     * 1. express (with interleaved async touch event skipped!)
     * 2. say
     * 3. M-1 authenticated event stream (bad token rejected)
     * 4. M-1 authenticated event stream (good token + interleaved event + prompt_reply timeout H-12)
     */
    for (int ci = 0; ci < 6; ci++) {
        int cfd = accept(mb->tcp_listen_fd, NULL, NULL);
        if (cfd < 0) break;
        kag_buf_t rx;
        kag_buf_init(&rx);
        char *line = NULL;
        size_t llen = 0;
        if (kag_tcp_recv_line(cfd, &rx, &line, &llen, 3000) == KAG_NET_OK) {
            kag_json_t *req = kag_json_parse(line, llen, NULL);
            free(line);
            const char *cmd = kag_json_get_str(req, "cmd", "");
            int64_t id = kag_json_get_int(req, "id", 0);
            const char *tok = kag_json_get_str(req, "token", "");

            if (strcmp(cmd, "express") == 0) {
                mb->saw_express_cmd = (strcmp(kag_json_get_str(req, "face", ""), "happy") == 0);
                /* Send interleaved async touch event first, then actual reply! */
                const char *ev = "{\"event\":\"touch\",\"x\":100,\"y\":200}\n";
                (void)kag_tcp_send_all(cfd, ev, strlen(ev));
                char rep[128];
                snprintf(rep, sizeof(rep), "{\"id\":%lld,\"ok\":true,\"face\":\"happy\"}\n", (long long)id);
                (void)kag_tcp_send_all(cfd, rep, strlen(rep));
            } else if (strcmp(cmd, "say") == 0) {
                const char *txt = kag_json_get_str(req, "text", "");
                mb->saw_say_utf8 = (strlen(txt) <= 219 && strstr(txt, "Hi") != NULL);
                char rep[128];
                snprintf(rep, sizeof(rep), "{\"id\":%lld,\"ok\":true}\n", (long long)id);
                (void)kag_tcp_send_all(cfd, rep, strlen(rep));
            } else if (strcmp(cmd, "auth") == 0) {
                if (strcmp(tok, "secret-tok") != 0) {
                    char rep[128];
                    snprintf(rep, sizeof(rep),
                             "{\"id\":%lld,\"ok\":false,\"error\":\"bad token\"}\n", (long long)id);
                    (void)kag_tcp_send_all(cfd, rep, strlen(rep));
                } else {
                    mb->saw_tcp_auth = true;
                    /* Send an interleaved event BEFORE auth reply to test M-1 pending queue! */
                    const char *pre_ev = "{\"event\":\"touch\",\"x\":55,\"y\":66}\n";
                    (void)kag_tcp_send_all(cfd, pre_ev, strlen(pre_ev));
                    char rep[128];
                    snprintf(rep, sizeof(rep), "{\"id\":%lld,\"ok\":true}\n", (long long)id);
                    (void)kag_tcp_send_all(cfd, rep, strlen(rep));
                    /* Also send a prompt_reply event after slight delay for prompt_wait tests */
                    sleep_ms(60);
                    const char *pr1 = "{\"event\":\"prompt_reply\",\"id\":\"p-ok\",\"button\":\"yes\",\"label\":\"Yes\",\"reason\":\"tapped\"}\n";
                    const char *pr2 = "{\"event\":\"prompt_reply\",\"id\":\"p-to\",\"timed_out\":true,\"reason\":\"timeout\"}\n";
                    (void)kag_tcp_send_all(cfd, pr1, strlen(pr1));
                    (void)kag_tcp_send_all(cfd, pr2, strlen(pr2));
                    sleep_ms(100);
                }
            }
            kag_json_free(req);
        }
        kag_buf_free(&rx);
        close(cfd);
    }
    return NULL;
}

static void *mock_http_board_thread(void *arg) {
    mock_board_t *mb = (mock_board_t *)arg;
    for (int ri = 0; ri < 9; ri++) {
        int cfd = accept(mb->http_listen_fd, NULL, NULL);
        if (cfd < 0) break;
        kag_buf_t rx;
        kag_buf_init(&rx);
        uint8_t tmp[4096];
        char *hdr_end = NULL;
        while (!hdr_end) {
            ssize_t r = recv(cfd, tmp, sizeof(tmp), 0);
            if (r <= 0) break;
            kag_buf_append(&rx, tmp, (size_t)r);
            for (size_t i = 0; i + 4 <= rx.len; i++) {
                if (memcmp(rx.data + i, "\r\n\r\n", 4) == 0) {
                    hdr_end = (char *)(rx.data + i);
                    break;
                }
            }
        }
        if (!hdr_end) { kag_buf_free(&rx); close(cfd); continue; }
        size_t hlen = (size_t)((uint8_t *)hdr_end - rx.data);
        char *hdr = (char *)malloc(hlen + 1);
        memcpy(hdr, rx.data, hlen);
        hdr[hlen] = '\0';

        size_t cl = 0;
        const char *clp = strstr(hdr, "Content-Length:");
        if (clp) cl = (size_t)strtoull(clp + 15, NULL, 10);
        size_t boff = hlen + 4;
        while (rx.len < boff + cl) {
            ssize_t r = recv(cfd, tmp, sizeof(tmp), 0);
            if (r <= 0) break;
            kag_buf_append(&rx, tmp, (size_t)r);
        }
        const char *body = (const char *)(rx.data + boff);
        size_t blen = rx.len >= boff ? rx.len - boff : 0;

        char resp[1024];
        if (strstr(hdr, "GET /api/info ")) {
            const char *j = "{\"ok\":true,\"firmware\":\"kagamian-test\",\"fps\":60}";
            snprintf(resp, sizeof(resp),
                     "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                     "Content-Length: %zu\r\nConnection: close\r\n\r\n%s", strlen(j), j);
            (void)kag_tcp_send_all(cfd, resp, strlen(resp));
        } else if (strstr(hdr, "POST /api/prompt ")) {
            mb->saw_prompt_post = true;
            kag_json_t *p = kag_json_parse(body, blen, NULL);
            const char *pid = kag_json_get_str(p, "prompt_id", "p-ok");
            char j[256];
            snprintf(j, sizeof(j), "{\"ok\":true,\"prompt\":{\"id\":\"%s\"}}", pid);
            kag_json_free(p);
            snprintf(resp, sizeof(resp),
                     "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                     "Content-Length: %zu\r\nConnection: close\r\n\r\n%s", strlen(j), j);
            (void)kag_tcp_send_all(cfd, resp, strlen(resp));
        } else if (strstr(hdr, "POST /api/synth ")) {
            kag_json_t *p = kag_json_parse(body, blen, NULL);
            if (kag_json_len(kag_json_get(p, "notes")) == 24) mb->saw_synth_24 = true;
            kag_json_free(p);
            const char *j = "{\"ok\":true,\"notes\":24}";
            snprintf(resp, sizeof(resp),
                     "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                     "Content-Length: %zu\r\nConnection: close\r\n\r\n%s", strlen(j), j);
            (void)kag_tcp_send_all(cfd, resp, strlen(resp));
        } else if (strstr(hdr, "POST /api/scrapbook/delete ")) {
            kag_json_t *p = kag_json_parse(body, blen, NULL);
            if (kag_json_get_bool(p, "all", false)) mb->saw_scrapbook_del_all = true;
            if (strcmp(kag_json_get_str(p, "id", ""), "card_01") == 0) mb->saw_scrapbook_del_id = true;
            kag_json_free(p);
            const char *j = "{\"ok\":true}";
            snprintf(resp, sizeof(resp),
                     "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                     "Content-Length: %zu\r\nConnection: close\r\n\r\n%s", strlen(j), j);
            (void)kag_tcp_send_all(cfd, resp, strlen(resp));
        } else if (strstr(hdr, "POST /api/ota ")) {
            mb->saw_ota_stream = (blen == 4096);
            const char *j = "{\"ok\":true,\"slot\":\"ota_1\"}";
            snprintf(resp, sizeof(resp),
                     "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                     "Content-Length: %zu\r\nConnection: close\r\n\r\n%s", strlen(j), j);
            (void)kag_tcp_send_all(cfd, resp, strlen(resp));
        } else if (strstr(hdr, "GET /api/snapshot ")) {
            snprintf(resp, sizeof(resp),
                     "HTTP/1.1 200 OK\r\nContent-Type: image/jpeg\r\n"
                     "Content-Length: %zu\r\nConnection: close\r\n\r\n", KAG_MINIMAL_JPEG_LEN);
            (void)kag_tcp_send_all(cfd, resp, strlen(resp));
            (void)kag_tcp_send_all(cfd, KAG_MINIMAL_JPEG, KAG_MINIMAL_JPEG_LEN);
        } else {
            const char *j = "{\"ok\":true}";
            snprintf(resp, sizeof(resp),
                     "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                     "Content-Length: %zu\r\nConnection: close\r\n\r\n%s", strlen(j), j);
            (void)kag_tcp_send_all(cfd, resp, strlen(resp));
        }

        free(hdr);
        kag_buf_free(&rx);
        close(cfd);
    }
    return NULL;
}

static void test_client(void) {
    printf("[test] kag_client...\n");
    char err[256];

    uint16_t tcp_port = 0, http_port = 0;
    int tfd = make_listen_sock(&tcp_port);
    int hfd = make_listen_sock(&http_port);
    CHECK(tfd >= 0 && hfd >= 0, "bound mock board TCP:%u HTTP:%u", tcp_port, http_port);

    mock_board_t mb;
    memset(&mb, 0, sizeof(mb));
    mb.tcp_listen_fd = tfd;
    mb.http_listen_fd = hfd;

    pthread_t t_thr, h_thr;
    pthread_create(&t_thr, NULL, mock_tcp_board_thread, &mb);
    pthread_create(&h_thr, NULL, mock_http_board_thread, &mb);

    kag_client_t cli;
    kag_client_init(&cli, "127.0.0.1", tcp_port, http_port, "secret-tok", 4000);

    /* 1. TCP express (skips interleaved async touch event) */
    kag_json_t *r = kag_client_express(&cli, "happy", 0.9, 1500, true, KAG_TRANSPORT_TCP, err, sizeof(err));
    CHECK(r != NULL && kag_json_get_bool(r, "ok", false), "TCP express ok: %s", err);
    kag_json_free(r);

    /* 2. TCP say with long UTF-8 string (auto-truncated <= 219B cleanly) */
    char long_say[300];
    memset(long_say, 'A', sizeof(long_say) - 1);
    long_say[0] = 'H'; long_say[1] = 'i';
    long_say[sizeof(long_say) - 1] = '\0';
    r = kag_client_say(&cli, long_say, 4000, "bubble", "happy", true, KAG_TRANSPORT_TCP, err, sizeof(err));
    CHECK(r != NULL && kag_json_get_bool(r, "ok", false), "TCP say ok: %s", err);
    kag_json_free(r);

    /* 3. M-1 TCP event stream rejects bad token */
    kag_client_t bad_cli;
    kag_client_init(&bad_cli, "127.0.0.1", tcp_port, http_port, "wrong-tok", 2000);
    kag_event_stream_t es_bad;
    CHECK(kag_client_event_stream_open(&bad_cli, &es_bad, KAG_TRANSPORT_TCP, 2000, 300, err, sizeof(err)) != KAG_NET_OK,
          "M-1 TCP event stream rejects bad token");
    kag_client_close(&bad_cli);

    /* 4. M-1 TCP event stream authenticates + preserves interleaved event during auth! */
    kag_event_stream_t es;
    CHECK(kag_client_event_stream_open(&cli, &es, KAG_TRANSPORT_TCP, 2000, 300, err, sizeof(err)) == KAG_NET_OK,
          "M-1 TCP event stream auth ok: %s", err);
    kag_json_t *ev = NULL;
    CHECK(kag_client_event_stream_recv(&es, 1000, &ev) == KAG_NET_OK &&
          strcmp(kag_json_get_str(ev, "event", ""), "touch") == 0 &&
          kag_json_get_int(ev, "x", 0) == 55,
          "M-1 preserved interleaved event queued during auth");
    kag_json_free(ev);
    kag_client_event_stream_close(&es);

    /* 5. HTTP info + snapshot */
    r = kag_client_http_info(&cli, err, sizeof(err));
    CHECK(r != NULL && kag_json_get_int(r, "fps", 0) == 60, "HTTP /api/info ok: %s", err);
    kag_json_free(r);

    uint8_t *snap = NULL;
    size_t snap_len = 0;
    CHECK(kag_client_snapshot_jpeg(&cli, &snap, &snap_len, err, sizeof(err)) == 0 &&
          snap_len == KAG_MINIMAL_JPEG_LEN && kag_is_valid_jpeg(snap, snap_len),
          "HTTP /api/snapshot binary JPEG ok");
    free(snap);

    /* 6. H-12 prompt_wait: success reply AND timed_out reply */
    r = kag_client_prompt_wait(&cli, "Approve?", "Deploy now", NULL, "p-ok",
                               1500, KAG_TRANSPORT_TCP, err, sizeof(err));
    CHECK(r != NULL && kag_json_get_bool(r, "ok", false) &&
          strcmp(kag_json_get_str(r, "button", ""), "yes") == 0,
          "prompt_wait success path ok: %s", err);
    kag_json_free(r);

    /* H-12 timeout event returns ok:false, timeout:true, timed_out:true */
    /* Reuse same mock connection? We gave mock_tcp_board_thread 5 connections total! */
    /*Wait: connection #4 already consumed above, connection #5 is ready for p-to!*/
    r = kag_client_prompt_wait(&cli, "Timeout?", "Wait", NULL, "p-to",
                               1500, KAG_TRANSPORT_TCP, err, sizeof(err));
    CHECK(r != NULL && !kag_json_get_bool(r, "ok", true) &&
          kag_json_get_bool(r, "timeout", false) &&
          kag_json_get_bool(r, "timed_out", false) &&
          strcmp(kag_json_get_str(r, "reason", ""), "timeout") == 0 &&
          strcmp(kag_json_get_str(r, "button", "x"), "") == 0,
          "H-12 prompt_wait timeout returns strict ok:false + timeout:true + reason:timeout");
    kag_json_free(r);

    /* 7. R2-M28-L2 synth <= 24 notes enforcement */
    kag_json_t *notes25 = kag_json_array();
    for (int i = 0; i < 25; i++) kag_json_arr_push(notes25, kag_json_string("440:100:sine"));
    r = kag_client_synth(&cli, NULL, NULL, -1, notes25, err, sizeof(err));
    CHECK(r == NULL && strstr(err, "24") != NULL, "R2-M28-L2 rejects 25 synth notes");
    kag_json_free(notes25);

    kag_json_t *bad_note = kag_json_parse_str("[{\"freq\":440,\"ms\":true}]", NULL);
    r = kag_client_synth(&cli, NULL, NULL, -1, bad_note, err, sizeof(err));
    CHECK(r == NULL, "R2-M28-L2 rejects bool-as-int in synth note");
    kag_json_free(bad_note);

    kag_json_t *notes24 = kag_json_array();
    for (int i = 0; i < 24; i++) kag_json_arr_push(notes24, kag_json_string("440:100:sine"));
    r = kag_client_synth(&cli, NULL, NULL, -1, notes24, err, sizeof(err));
    CHECK(r != NULL && kag_json_get_bool(r, "ok", false), "R2-M28-L2 accepts exact 24 synth notes: %s", err);
    kag_json_free(notes24);
    kag_json_free(r);

    /* 8. M28-H1 & M28-L2 scrapbook_delete strict bool + id+all reject */
    kag_json_t *sb_str_all = kag_json_parse_str("{\"all\":\"true\"}", NULL);
    CHECK(kag_client_scrapbook_delete_from_json(&cli, sb_str_all, err, sizeof(err)) == NULL,
          "M28-H1 rejects string 'all':'true'");
    kag_json_free(sb_str_all);

    kag_json_t *sb_int_all = kag_json_parse_str("{\"all\":1}", NULL);
    CHECK(kag_client_scrapbook_delete_from_json(&cli, sb_int_all, err, sizeof(err)) == NULL,
          "M28-H1 rejects int 'all':1");
    kag_json_free(sb_int_all);

    kag_json_t *sb_both = kag_json_parse_str("{\"id\":\"card_01\",\"all\":true}", NULL);
    CHECK(kag_client_scrapbook_delete_from_json(&cli, sb_both, err, sizeof(err)) == NULL,
          "M28-H1 rejects both id and all:true");
    kag_json_free(sb_both);

    CHECK(kag_client_scrapbook_delete(&cli, "../bad", false, err, sizeof(err)) == NULL,
          "M28-L2 rejects bad scrapbook id in delete");
    CHECK(kag_client_scrapbook_delete(&cli, "1234567890123456789012345", false, err, sizeof(err)) == NULL,
          "M28-L2 rejects 25-char scrapbook id in delete");

    r = kag_client_scrapbook_delete(&cli, "card_01", false, err, sizeof(err));
    CHECK(r != NULL && kag_json_get_bool(r, "ok", false), "scrapbook delete valid id ok");
    kag_json_free(r);

    kag_json_t *sb_all_ok = kag_json_parse_str("{\"all\":true}", NULL);
    r = kag_client_scrapbook_delete_from_json(&cli, sb_all_ok, err, sizeof(err));
    CHECK(r != NULL && kag_json_get_bool(r, "ok", false), "scrapbook delete all:true ok");
    kag_json_free(sb_all_ok);
    kag_json_free(r);

    /* 9. Streaming OTA upload via fd */
    char ota_bin[128];
    snprintf(ota_bin, sizeof(ota_bin), "/tmp/kag-ota-%lu.bin", (unsigned long)getpid());
    uint8_t fake_fw[4096];
    memset(fake_fw, 0xE9, sizeof(fake_fw));
    CHECK(kag_write_file_atomic(ota_bin, fake_fw, sizeof(fake_fw), true, err, sizeof(err)) == 0,
          "wrote fake OTA bin");
    r = kag_client_upload_ota(&cli, ota_bin, false, 0, err, sizeof(err));
    CHECK(r != NULL && kag_json_get_int(r, "bytes", 0) == 4096, "OTA streaming upload ok: %s", err);
    kag_json_free(r);
    unlink(ota_bin);

    /* 10. Additional HTTP endpoints (widget, hw_status) */
    r = kag_client_widget(&cli, "progress", "Build", "Compiling", 75, NULL, 10000, err, sizeof(err));
    CHECK(r != NULL && kag_json_get_bool(r, "ok", false), "widget POST ok");
    kag_json_free(r);

    /* 11. Stream URL & Preset scanner on repo presets/ directory */
    char surl[256];
    CHECK(kag_client_stream_url(&cli, surl, sizeof(surl)) == 0 &&
          strstr(surl, "http://127.0.0.1:81/stream?token=secret-tok") != NULL,
          "kag_client_stream_url formats IP:81 + token");

    kag_json_t *presets = kag_client_list_presets("presets", err, sizeof(err));
    CHECK(presets != NULL && kag_json_len(presets) >= 7,
          "list_presets found >= 7 repo presets (got %zu)", kag_json_len(presets));
    kag_json_free(presets);

    /* 12. Normalization helpers check (mind, canvas, widget, prompt buttons) */
    kag_json_t *raw_btns = kag_json_parse_str("[\"yes:Yes:success\",\"yes:Yes2\"]", NULL);
    kag_json_t *norm_btns = kag_normalize_prompt_buttons(raw_btns);
    CHECK(kag_json_len(norm_btns) == 2 &&
          strcmp(kag_json_get_str(kag_json_arr_get(norm_btns, 0), "id", ""), "yes") == 0 &&
          strcmp(kag_json_get_str(kag_json_arr_get(norm_btns, 1), "id", ""), "yes_2") == 0,
          "prompt button ID deduplication ok");
    kag_json_free(raw_btns);
    kag_json_free(norm_btns);

    kag_json_t *raw_nodes = kag_json_parse_str("[\"n1:Planner:agent:active:working\"]", NULL);
    kag_json_t *norm_nodes = kag_normalize_mind_nodes(raw_nodes);
    CHECK(kag_json_len(norm_nodes) == 1 &&
          strcmp(kag_json_get_str(kag_json_arr_get(norm_nodes, 0), "kind", ""), "agent") == 0,
          "mind node spec normalization ok");
    kag_json_free(raw_nodes);
    kag_json_free(norm_nodes);

    kag_json_t *raw_co = kag_json_parse_str("[\"box:10,20:100,80:PCB:#38bdf8\"]", NULL);
    kag_json_t *norm_co = kag_normalize_canvas_callouts(raw_co);
    CHECK(kag_json_len(norm_co) == 1 &&
          kag_json_get_int(kag_json_arr_get(norm_co, 0), "w", 0) == 100 &&
          kag_json_get_int(kag_json_arr_get(norm_co, 0), "h", 0) == 80,
          "canvas box callout spec normalization ok");
    kag_json_free(raw_co);
    kag_json_free(norm_co);

    kag_client_close(&cli);
    pthread_join(t_thr, NULL);
    pthread_join(h_thr, NULL);
    close(tfd);
    close(hfd);

    CHECK(mb.saw_express_cmd && mb.saw_say_utf8 && mb.saw_tcp_auth,
          "mock TCP board verified express, say UTF-8, and M-1 auth");
    CHECK(mb.saw_prompt_post && mb.saw_synth_24 && mb.saw_scrapbook_del_id &&
          mb.saw_scrapbook_del_all && mb.saw_ota_stream,
          "mock HTTP board verified prompt, synth 24, scrapbook id/all, and streaming OTA");
}

/* ============================================================================
 * 7. Phase 3c Codex Peer-Review Regressions
 * ============================================================================ */

typedef struct {
    int  listen_fd;
    int  mode;
    char observed_path[2048];
} audit_srv_t;

static void *audit_ws_srv_thread(void *arg) {
    audit_srv_t *as = (audit_srv_t *)arg;
    int cfd = accept(as->listen_fd, NULL, NULL);
    if (cfd < 0) return NULL;

    kag_buf_t rx;
    kag_buf_init(&rx);
    uint8_t tmp[1024];
    char *hdr_end = NULL;
    while (!hdr_end) {
        ssize_t r = recv(cfd, tmp, sizeof(tmp), 0);
        if (r <= 0) break;
        kag_buf_append(&rx, tmp, (size_t)r);
        for (size_t i = 0; i + 4 <= rx.len; i++) {
            if (memcmp(rx.data + i, "\r\n\r\n", 4) == 0) {
                hdr_end = (char *)(rx.data + i);
                break;
            }
        }
    }
    if (!hdr_end) {
        kag_buf_free(&rx);
        close(cfd);
        return NULL;
    }
    size_t hlen = (size_t)((uint8_t *)hdr_end - rx.data);
    char *hdr = (char *)malloc(hlen + 1);
    memcpy(hdr, rx.data, hlen);
    hdr[hlen] = '\0';

    char key[128] = {0};
    const char *kp = strstr(hdr, "Sec-WebSocket-Key:");
    if (kp) {
        kp += strlen("Sec-WebSocket-Key:");
        while (*kp == ' ') kp++;
        size_t ki = 0;
        while (*kp && *kp != '\r' && *kp != '\n' && ki + 1 < sizeof(key)) key[ki++] = *kp++;
    }
    free(hdr);

    char kg[256];
    int kgl = snprintf(kg, sizeof(kg), "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
    uint8_t sha[20];
    kag_sha1((const uint8_t *)kg, (size_t)kgl, sha);
    char *acc = kag_b64_encode(sha, sizeof(sha), NULL);

    char resp[512];
    if (as->mode == 1) {
        /* P2-06: Missing Upgrade: websocket */
        snprintf(resp, sizeof(resp),
                 "HTTP/1.1 101 Switching Protocols\r\n"
                 "Connection: Upgrade\r\n"
                 "Sec-WebSocket-Accept: %s\r\n\r\n", acc);
        (void)kag_tcp_send_all(cfd, resp, strlen(resp));
    } else if (as->mode == 2) {
        /* P2-06: Missing Connection: Upgrade */
        snprintf(resp, sizeof(resp),
                 "HTTP/1.1 101 Switching Protocols\r\n"
                 "Upgrade: websocket\r\n"
                 "Sec-WebSocket-Accept: %s\r\n\r\n", acc);
        (void)kag_tcp_send_all(cfd, resp, strlen(resp));
    } else if (as->mode == 9) {
        /* R2-12: Malformed WS handshake status 101xyz */
        snprintf(resp, sizeof(resp),
                 "HTTP/1.1 101xyz Switching Protocols\r\n"
                 "Upgrade: websocket\r\n"
                 "Connection: Upgrade\r\n"
                 "Sec-WebSocket-Accept: %s\r\n\r\n", acc);
        (void)kag_tcp_send_all(cfd, resp, strlen(resp));
    } else {
        snprintf(resp, sizeof(resp),
                 "HTTP/1.1 101 Switching Protocols\r\n"
                 "Upgrade: websocket\r\n"
                 "Connection: Upgrade\r\n"
                 "Sec-WebSocket-Accept: %s\r\n\r\n", acc);
        (void)kag_tcp_send_all(cfd, resp, strlen(resp));
        if (as->mode == 3) {
            /* P2-03: Fragment 1 (FIN=0, TEXT "hello "), sleep 120ms, Fragment 2 (FIN=1, CONT "world") */
            uint8_t f1[8] = { 0x01, 6, 'h', 'e', 'l', 'l', 'o', ' ' };
            (void)kag_tcp_send_all(cfd, f1, sizeof(f1));
            sleep_ms(120);
            uint8_t f2[7] = { 0x80, 5, 'w', 'o', 'r', 'l', 'd' };
            (void)kag_tcp_send_all(cfd, f2, sizeof(f2));
            sleep_ms(60);
        } else if (as->mode == 4) {
            /* P2-05: Masked server frame (illegal per RFC 6455) */
            uint8_t bad[8] = { 0x81, 0x82, 0x11, 0x22, 0x33, 0x44, 'a' ^ 0x11, 'b' ^ 0x22 };
            (void)kag_tcp_send_all(cfd, bad, sizeof(bad));
        } else if (as->mode == 5) {
            /* P2-05: Nonzero RSV1 bit */
            uint8_t bad[4] = { 0xC1, 0x02, 'o', 'k' };
            (void)kag_tcp_send_all(cfd, bad, sizeof(bad));
        } else if (as->mode == 6) {
            /* P2-05: Unsolicited FIN=1 CONT frame */
            uint8_t bad[4] = { 0x80, 0x02, 'o', 'k' };
            (void)kag_tcp_send_all(cfd, bad, sizeof(bad));
        } else if (as->mode == 7) {
            /* P2-05: Fragmented PING (FIN=0, opcode=9) */
            uint8_t bad[3] = { 0x09, 0x01, 'p' };
            (void)kag_tcp_send_all(cfd, bad, sizeof(bad));
        } else if (as->mode == 8) {
            /* P2-05: Non-minimal 16-bit length (plen=10 encoded with 126) */
            uint8_t bad[14] = { 0x81, 126, 0, 10, '0','1','2','3','4','5','6','7','8','9' };
            (void)kag_tcp_send_all(cfd, bad, sizeof(bad));
        } else if (as->mode == 10) {
            /* R2-12: 1-byte Close payload (illegal per RFC 6455) */
            uint8_t bad[3] = { 0x88, 0x01, 0x03 };
            (void)kag_tcp_send_all(cfd, bad, sizeof(bad));
        } else if (as->mode == 11) {
            /* R2-12: Close with reserved status code 1005 */
            uint8_t bad[4] = { 0x88, 0x02, 0x03, 0xED };
            (void)kag_tcp_send_all(cfd, bad, sizeof(bad));
        } else if (as->mode == 12) {
            /* R2-12: TEXT frame with invalid UTF-8 bytes */
            uint8_t bad[4] = { 0x81, 0x02, 0xFF, 0xFE };
            (void)kag_tcp_send_all(cfd, bad, sizeof(bad));
        } else if (as->mode == 13 || as->mode == 14 || as->mode == 15) {
            /* R3-03: Valid IANA-registered WS Close codes 1012, 1013, 1014 */
            uint16_t code = (uint16_t)(1012 + (as->mode - 13));
            uint8_t ok_close[4] = { 0x88, 0x02, (uint8_t)(code >> 8), (uint8_t)(code & 0xFF) };
            (void)kag_tcp_send_all(cfd, ok_close, sizeof(ok_close));
        }
    }

    free(acc);
    kag_buf_free(&rx);
    close(cfd);
    return NULL;
}

static void *audit_http_raw_thread(void *arg) {
    audit_srv_t *as = (audit_srv_t *)arg;
    int max_conns = (as->mode == 6 || as->mode == 7) ? 2 : 1;
    for (int ci = 0; ci < max_conns; ci++) {
        int cfd = accept(as->listen_fd, NULL, NULL);
        if (cfd < 0) return NULL;
        char reqbuf[4096];
        size_t total = 0;
        for (;;) {
            struct pollfd rp = { cfd, POLLIN, 0 };
            if (poll(&rp, 1, total == 0 ? 500 : 25) <= 0) break;
            ssize_t r = recv(cfd, reqbuf + total, sizeof(reqbuf) - 1 - total, 0);
            if (r <= 0) break;
            total += (size_t)r;
            reqbuf[total] = '\0';
            const char *hend = strstr(reqbuf, "\r\n\r\n");
            if (hend != NULL) {
                if (strncmp(reqbuf, "POST ", 5) != 0) break;
                if (total - (size_t)((hend + 4) - reqbuf) >= 64) break;
            }
            if (total >= sizeof(reqbuf) - 1) break;
        }
        if (total > 0) {
            char *sp1 = strchr(reqbuf, ' ');
            if (sp1) {
                sp1++;
                char *sp2 = strchr(sp1, ' ');
                if (sp2) {
                    size_t pl = (size_t)(sp2 - sp1);
                    if (pl >= sizeof(as->observed_path)) pl = sizeof(as->observed_path) - 1;
                    memcpy(as->observed_path, sp1, pl);
                    as->observed_path[pl] = '\0';
                }
            }
        }
        const char *raw = NULL;
        bool is_ota_post = (total > 0 && strncmp(reqbuf, "POST /api/ota", 13) == 0);
        if (as->mode == 1) {
            raw = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nContent-Length: 5\r\nConnection: close\r\n\r\nok";
        } else if (as->mode == 2) {
            raw = "HTTP/1.1 200 OK\r\nContent-Length: 2abc\r\nConnection: close\r\n\r\nok";
        } else if (as->mode == 3) {
            /* EOF mid-trailer without final empty \r\n */
            raw = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n2\r\nok\r\n0\r\nX-Tr: 1\r\n";
        } else if (as->mode == 4) {
            /* Malformed chunk size with leading sign */
            raw = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n+2\r\nok\r\n0\r\n\r\n";
        } else if (as->mode == 5) {
            /* P2-10: Long media URL echo */
            raw = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 11\r\nConnection: close\r\n\r\n{\"ok\":true}";
        } else if ((as->mode == 6 || as->mode == 7) && !is_ota_post) {
            /* Pre-upload GET /api/info partition snapshot */
            raw = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 31\r\nConnection: close\r\n\r\n{\"ok\":true,\"partition\":\"ota_0\"}";
        } else if (as->mode == 6) {
            /* F-01: HTTP 500 with valid JSON body */
            raw = "HTTP/1.1 500 Internal Server Error\r\nContent-Type: application/json\r\nContent-Length: 31\r\nConnection: close\r\n\r\n{\"ok\":false,\"error\":\"bad-slot\"}";
        } else if (as->mode == 7) {
            /* F-01: HTTP 200 missing ok field */
            raw = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 16\r\nConnection: close\r\n\r\n{\"slot\":\"ota_1\"}";
        } else if (as->mode == 8) {
            /* R2-08: 100 Continue interim response followed by final 200 OK */
            raw = "HTTP/1.1 100 Continue\r\n\r\n"
                  "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
        } else if (as->mode == 9) {
            /* R2-09: Substring Transfer-Encoding: notchunked */
            raw = "HTTP/1.1 200 OK\r\nTransfer-Encoding: notchunked\r\nConnection: close\r\n\r\n2\r\nok\r\n0\r\n\r\n";
        } else if (as->mode == 10) {
            /* R2-09: Unsupported multi-coding Transfer-Encoding: chunked, gzip */
            raw = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked, gzip\r\nConnection: close\r\n\r\n2\r\nok\r\n0\r\n\r\n";
        } else if (as->mode == 11) {
            /* R2-09: Conflicting Transfer-Encoding + Content-Length */
            raw = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Length: 2\r\nConnection: close\r\n\r\n2\r\nok\r\n0\r\n\r\n";
        } else if (as->mode == 12) {
            /* R2-13: Chunked trailer boundary test (16383B + 100B would wrap unsigned cap!) */
            const char *hdr = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n2\r\nok\r\n0\r\n";
            (void)kag_tcp_send_all(cfd, hdr, strlen(hdr));
            char *tline = (char *)malloc(16500);
            if (tline) {
                memset(tline, 'a', 16383);
                tline[0] = 'X'; tline[1] = ':'; tline[2] = ' ';
                tline[16383] = '\r'; tline[16384] = '\n';
                (void)kag_tcp_send_all(cfd, tline, 16385);
                const char *t2 = "X-More: overflow-past-cap\r\n\r\n";
                (void)kag_tcp_send_all(cfd, t2, strlen(t2));
                free(tline);
            }
        }
        if (raw) (void)kag_tcp_send_all(cfd, raw, strlen(raw));
        close(cfd);
        if (is_ota_post) break;
    }
    return NULL;
}

static bool always_cancel_cb(void *ctx) {
    (void)ctx;
    return true;
}

typedef struct {
    int http_lfd;
    int tcp_lfd;
    const char *before_part;
    const char *after_part;
    bool omit_boot_healthy;
    bool use_uptime;
    int pre_reboot_polls;
    atomic_int post_polls;
    atomic_int done;
} audit_ota_srv_t;

static void *audit_ota_http_thr(void *arg) {
    audit_ota_srv_t *s = (audit_ota_srv_t *)arg;
    int post_seen = 0;
    while (!atomic_load(&s->done)) {
        struct pollfd pfd = { s->http_lfd, POLLIN, 0 };
        if (poll(&pfd, 1, 50) <= 0) continue;
        int cfd = accept(s->http_lfd, NULL, NULL);
        if (cfd < 0) continue;
        char buf[4096];
        size_t total = 0;
        for (;;) {
            struct pollfd rp = { cfd, POLLIN, 0 };
            if (poll(&rp, 1, total == 0 ? 500 : 30) <= 0) break;
            ssize_t n = recv(cfd, buf + total, sizeof(buf) - 1 - total, 0);
            if (n <= 0) break;
            total += (size_t)n;
            buf[total] = '\0';
            if (strstr(buf, "\r\n\r\n") != NULL) {
                if (strncmp(buf, "POST ", 5) != 0) break;
                const char *hdr_end = strstr(buf, "\r\n\r\n") + 4;
                if (total - (size_t)(hdr_end - buf) >= 64) break;
            }
            if (total >= sizeof(buf) - 1) break;
        }
        if (total > 0) {
            char body[256];
            if (strncmp(buf, "POST /api/ota", 13) == 0) {
                post_seen = 1;
                snprintf(body, sizeof(body),
                         "{\"ok\":true,\"partition\":\"ota_1\",\"bytes\":64,\"rebooting\":true}");
            } else if (!post_seen) {
                if (s->use_uptime) {
                    snprintf(body, sizeof(body),
                             "{\"ok\":true,\"partition\":\"%s\",\"boot_healthy\":true,\"uptime_s\":500}",
                             s->before_part);
                } else {
                    snprintf(body, sizeof(body),
                             "{\"ok\":true,\"partition\":\"%s\",\"boot_healthy\":true}",
                             s->before_part);
                }
            } else {
                int pno = atomic_fetch_add(&s->post_polls, 1) + 1;
                bool still_pre_reboot = (s->use_uptime && pno <= s->pre_reboot_polls);
                const char *p = still_pre_reboot ? s->before_part : s->after_part;
                if (s->omit_boot_healthy) {
                    snprintf(body, sizeof(body), "{\"ok\":true,\"partition\":\"%s\"}", p);
                } else if (s->use_uptime) {
                    int up = still_pre_reboot ? (500 + pno) : 3;
                    snprintf(body, sizeof(body),
                             "{\"ok\":true,\"partition\":\"%s\",\"boot_healthy\":true,\"uptime_s\":%d}",
                             p, up);
                } else {
                    snprintf(body, sizeof(body),
                             "{\"ok\":true,\"partition\":\"%s\",\"boot_healthy\":true}", p);
                }
            }
            char resp[512];
            int rl = snprintf(resp, sizeof(resp),
                              "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                              "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
                              strlen(body), body);
            (void)kag_tcp_send_all(cfd, resp, (size_t)rl);
        }
        close(cfd);
    }
    return NULL;
}

static void *audit_ota_tcp_thr(void *arg) {
    audit_ota_srv_t *s = (audit_ota_srv_t *)arg;
    int call_no = 0;
    while (!atomic_load(&s->done)) {
        struct pollfd pfd = { s->tcp_lfd, POLLIN, 0 };
        if (poll(&pfd, 1, 50) <= 0) continue;
        int cfd = accept(s->tcp_lfd, NULL, NULL);
        if (cfd < 0) continue;
        char buf[512];
        ssize_t n = recv(cfd, buf, sizeof(buf) - 1, 0);
        if (n > 0) {
            bool still_pre = (call_no == 0) ||
                             (s->use_uptime && atomic_load(&s->post_polls) <= s->pre_reboot_polls);
            const char *p = still_pre ? s->before_part : s->after_part;
            call_no++;
            char line[256];
            int ll = snprintf(line, sizeof(line),
                              "{\"cmd\":\"ota\",\"ok\":true,\"running\":\"%s\"}\n", p);
            (void)kag_tcp_send_all(cfd, line, (size_t)ll);
        }
        close(cfd);
    }
    return NULL;
}

static void test_audit_regressions(void) {
    printf("[test] Phase 3c Codex audit regressions...\n");

    /* P2-12: Reject embedded NUL (\u0000) in JSON object keys */
    {
        char *jerr = NULL;
        kag_json_t *bad = kag_json_parse_str("{\"a\\u0000b\":1}", &jerr);
        CHECK(bad == NULL && jerr != NULL, "P2-12 rejects \\u0000 in JSON object key");
        free(jerr);
        kag_json_free(bad);
    }

    /* F-09: kag_vcva_pack enforces exact M-6 payload length rules */
    {
        uint8_t pcm[1280];
        memset(pcm, 0, sizeof(pcm));
        uint8_t *out = NULL;
        size_t olen = 0;
        CHECK(kag_vcva_pack(pcm, 640, 1, 1, 0, KAG_VCVA_FLAG_HAS_REF, &out, &olen) != 0,
              "F-09 kag_vcva_pack rejects HAS_REF with 640B");
        CHECK(kag_vcva_pack(pcm, 1280, 1, 1, 0, KAG_VCVA_FLAG_UPLINK, &out, &olen) != 0,
              "F-09 kag_vcva_pack rejects UPLINK without HAS_REF with 1280B");
        CHECK(kag_vcva_pack(pcm, 300, 1, 1, 0, 0, &out, &olen) != 0,
              "F-09 kag_vcva_pack rejects downlink non-multiple-of-640B");
        CHECK(kag_vcva_pack(pcm, 0, 1, 1, 0, 0, &out, &olen) != 0,
              "F-09 kag_vcva_pack rejects empty payload");
    }

    /* P2-17: WAV builder/parser frame-alignment and fmt consistency checks */
    {
        int16_t s3[3] = { 1, 2, 3 };
        uint8_t *wav = NULL;
        size_t wlen = 0;
        CHECK(kag_wav_build_pcm16(s3, 3, 16000, 2, &wav, &wlen) != 0,
              "P2-17 kag_wav_build_pcm16 rejects stereo odd sample count");
        int16_t s4[4] = { 1, 2, 3, 4 };
        CHECK(kag_wav_build_pcm16(s4, 4, 16000, 2, &wav, &wlen) == 0 && wav != NULL,
              "P2-17 stereo valid WAV built");
        if (wav) {
            /* Corrupt block_align (offset 32) from 4 to 2 */
            wav[32] = 2; wav[33] = 0;
            int16_t *parsed = NULL;
            size_t pn = 0;
            char werr[128] = {0};
            CHECK(kag_wav_parse_pcm16(wav, wlen, &parsed, &pn, NULL, NULL, werr, sizeof(werr)) != 0,
                  "P2-17 kag_wav_parse_pcm16 rejects inconsistent block_align");
            free(parsed);
            free(wav);
        }
    }

    /* P2-08 / R2-14: HTTP & WS reject CR/LF header injection BEFORE TCP connect */
    {
        kag_http_req_t req;
        memset(&req, 0, sizeof(req));
        req.method = "GET";
        req.host = "127.0.0.1";
        req.port = 80;
        req.path = "/api/info\r\nX-Inject: 1";
        kag_http_resp_t resp;
        CHECK(kag_http_request(&req, &resp) != 0 &&
              strstr(resp.err, "control character") != NULL,
              "P2-08/R2-14 HTTP rejects CR/LF in path before connect (err=%s)", resp.err);
        kag_http_resp_free(&resp);

        req.path = "/api/info";
        req.token = "tok\r\nX-Evil: 1";
        CHECK(kag_http_request(&req, &resp) != 0 &&
              strstr(resp.err, "control character") != NULL,
              "P2-08/R2-14 HTTP rejects CR/LF in token before connect (err=%s)", resp.err);
        kag_http_resp_free(&resp);

        kag_ws_t ws;
        char werr[128] = {0};
        CHECK(kag_ws_connect(&ws, "127.0.0.1", 80, "/ws", "tok\r\nX-Evil: 1", 1000,
                             werr, sizeof(werr)) == KAG_NET_ERR &&
              strstr(werr, "control character") != NULL,
              "P2-08/R2-14 WS rejects CR/LF in token before connect (err=%s)", werr);
    }

    /* P2-07: WS send rejects NULL+len>0 and >125B control frames */
    {
        kag_ws_t ws;
        memset(&ws, 0, sizeof(ws));
        ws.fd = 1;
        ws.connected = true;
        uint8_t big_ping[126];
        memset(big_ping, 'P', sizeof(big_ping));
        CHECK(kag_ws_send_text(&ws, NULL, 10) == KAG_NET_ERR,
              "P2-07 kag_ws_send_text(NULL, 10) rejected");
        CHECK(kag_ws_send_binary(&ws, NULL, 10) == KAG_NET_ERR,
              "P2-07 kag_ws_send_binary(NULL, 10) rejected");
        CHECK(kag_ws_send_ping(&ws, big_ping, sizeof(big_ping)) == KAG_NET_ERR,
              "P2-07 kag_ws_send_ping(126B) rejected");
    }

    /* P2-06, P2-03, P2-05, R2-12, R3-03: Mock WS handshake, fragmented timeout, invalid frames/Close/UTF-8, IANA 1012..1014 */
    for (int mode = 1; mode <= 15; mode++) {
        uint16_t port = 0;
        int lfd = make_listen_sock(&port);
        CHECK(lfd >= 0, "audit WS listener mode=%d", mode);
        audit_srv_t as = { lfd, mode, {0} };
        pthread_t thr;
        pthread_create(&thr, NULL, audit_ws_srv_thread, &as);
        kag_ws_t ws;
        char werr[128] = {0};
        int crc = kag_ws_connect(&ws, "127.0.0.1", port, "/ws", NULL, 2000, werr, sizeof(werr));
        if (mode == 1 || mode == 2 || mode == 9) {
            CHECK(crc == KAG_NET_ERR, "P2-06/R2-12 WS connect rejects invalid handshake (mode=%d)", mode);
        } else {
            CHECK(crc == KAG_NET_OK, "audit WS connect ok mode=%d (%s)", mode, werr);
            if (crc == KAG_NET_OK) {
                uint8_t op = 0;
                uint8_t *pay = NULL;
                size_t plen = 0;
                if (mode == 3) {
                    int r1 = kag_ws_recv_frame(&ws, &op, &pay, &plen, 40);
                    CHECK(r1 == KAG_NET_TIMEOUT, "P2-03 first recv times out mid-fragment");
                    int r2 = kag_ws_recv_frame(&ws, &op, &pay, &plen, 1000);
                    CHECK(r2 == KAG_NET_OK && op == KAG_WS_OP_TEXT &&
                          pay && strcmp((const char *)pay, "hello world") == 0,
                          "P2-03 fragmented WS message preserved across KAG_NET_TIMEOUT");
                    free(pay);
                } else if (mode >= 13 && mode <= 15) {
                    int r = kag_ws_recv_frame(&ws, &op, &pay, &plen, 1000);
                    CHECK(r == KAG_NET_CLOSED, "R3-03 IANA Close code %d accepted cleanly (r=%d)",
                          1012 + (mode - 13), r);
                    free(pay);
                } else {
                    int r = kag_ws_recv_frame(&ws, &op, &pay, &plen, 1000);
                    CHECK(r == KAG_NET_ERR, "P2-05/R2-12 RFC 6455 invalid frame/Close/UTF-8 rejected (mode=%d)", mode);
                    free(pay);
                }
                kag_ws_close(&ws);
            }
        }
        pthread_join(thr, NULL);
        close(lfd);
    }

    /* P2-09, R2-08, R2-09, R2-13: Strict HTTP/1.1, 100 Continue, Transfer-Encoding, trailer boundary */
    for (int mode = 1; mode <= 12; mode++) {
        if (mode >= 5 && mode <= 7) continue;
        uint16_t port = 0;
        int lfd = make_listen_sock(&port);
        audit_srv_t as = { lfd, mode, {0} };
        pthread_t thr;
        pthread_create(&thr, NULL, audit_http_raw_thread, &as);
        kag_http_req_t req;
        memset(&req, 0, sizeof(req));
        req.method = "GET";
        req.host = "127.0.0.1";
        req.port = port;
        req.path = "/test";
        req.timeout_ms = 2000;
        kag_http_resp_t resp;
        int hrc = kag_http_request(&req, &resp);
        if (mode == 8) {
            CHECK(hrc == 0 && resp.status == 200 && resp.body && strcmp((const char *)resp.body, "ok") == 0,
                  "R2-08 HTTP skips 100 Continue interim response and reads final 200 OK (rc=%d st=%d)",
                  hrc, resp.status);
        } else {
            CHECK(hrc != 0,
                  "P2-09/R2-09/R2-13 malformed HTTP response rejected (mode=%d)", mode);
        }
        kag_http_resp_free(&resp);
        pthread_join(thr, NULL);
        close(lfd);
    }

    /* P2-10: Long UTF-8 caption + after_say (>1024B encoded URL) succeeds cleanly */
    {
        uint16_t port = 0;
        int lfd = make_listen_sock(&port);
        audit_srv_t as = { lfd, 5, {0} };
        pthread_t thr;
        pthread_create(&thr, NULL, audit_http_raw_thread, &as);
        kag_client_t cli;
        kag_client_init(&cli, "127.0.0.1", 0, port, NULL, 2000);
        /* 65 x 3-byte UTF-8 chars = 195 bytes -> ~585 bytes percent-encoded EACH (>1170 B total!) */
        char utf8_long[256];
        utf8_long[0] = '\0';
        for (int i = 0; i < 65; i++) strcat(utf8_long, "\xE3\x81\x82");
        char err[256] = {0};
        kag_json_t *res = kag_client_show_media_bytes(&cli, KAG_MINIMAL_JPEG, KAG_MINIMAL_JPEG_LEN,
                                                      3000, utf8_long, "happy", 1000, utf8_long,
                                                      true, true, err, sizeof(err));
        kag_client_close(&cli);
        pthread_join(thr, NULL);
        close(lfd);
        CHECK(res != NULL && kag_json_get_bool(res, "ok", false) &&
              strlen(as.observed_path) > 1100 &&
              strstr(as.observed_path, "&pip=1") != NULL,
              "P2-10 long >1024B media query string sent untruncated (len=%zu, err=%s)",
              strlen(as.observed_path), err);
        kag_json_free(res);
    }

    /* P2-11: kag_client_hw_config validates nested bool/int types & ranges */
    {
        kag_client_t cli;
        kag_client_init(&cli, "127.0.0.1", 0, 1, NULL, 500);
        char err[256] = {0};
        kag_json_t *bad1 = kag_json_parse_str("{\"pan_gpio\":\"bad\"}", NULL);
        CHECK(kag_client_hw_config(&cli, bad1, err, sizeof(err)) == NULL &&
              strstr(err, "integer") != NULL, "P2-11 rejects non-int pan_gpio");
        kag_json_free(bad1);
        kag_json_t *bad2 = kag_json_parse_str("{\"servo_enabled\":\"true\"}", NULL);
        CHECK(kag_client_hw_config(&cli, bad2, err, sizeof(err)) == NULL &&
              strstr(err, "boolean") != NULL, "P2-11 rejects non-bool servo_enabled");
        kag_json_free(bad2);
        kag_json_t *bad3 = kag_json_parse_str("{\"pan_gpio\":99}", NULL);
        CHECK(kag_client_hw_config(&cli, bad3, err, sizeof(err)) == NULL &&
              strstr(err, "range") != NULL, "P2-11 rejects out-of-range pan_gpio");
        kag_json_free(bad3);
        err[0] = '\0';
        kag_json_t *bad4 = kag_json_parse_str("{\"servo\":{\"pan_gpio\":\"x\"}}", NULL);
        CHECK(kag_client_hw_config(&cli, bad4, err, sizeof(err)) == NULL &&
              (strstr(err, "integer") != NULL || strstr(err, "range") != NULL),
              "P2-11/R3-05 rejects nested servo.pan_gpio non-int (err=%s)", err);
        kag_json_free(bad4);
        /* R2-07 / R3-05: Validate all 6 env I2C GPIO aliases (assert validation error text) */
        const char *bad_env_cases[] = {
            "{\"env\":{\"i2c_sda\":\"bad\"}}",
            "{\"env\":{\"i2c_sda_gpio\":99}}",
            "{\"env\":{\"i2c_scl\":\"bad\"}}",
            "{\"env\":{\"i2c_scl_gpio\":-2}}",
            NULL
        };
        for (int i = 0; bad_env_cases[i]; i++) {
            err[0] = '\0';
            kag_json_t *be = kag_json_parse_str(bad_env_cases[i], NULL);
            CHECK(kag_client_hw_config(&cli, be, err, sizeof(err)) == NULL &&
                  (strstr(err, "integer") != NULL || strstr(err, "range") != NULL),
                  "R2-07/R3-05 rejects invalid nested env alias #%d (err=%s)", i, err);
            kag_json_free(be);
        }
        kag_client_close(&cli);
    }

    /* F-01: OTA rejects HTTP 500 JSON & missing ok:true IMMEDIATELY without 2.5s reboot wait */
    for (int mode = 6; mode <= 7; mode++) {
        uint16_t port = 0;
        int lfd = make_listen_sock(&port);
        audit_srv_t as = { lfd, mode, {0} };
        pthread_t thr;
        pthread_create(&thr, NULL, audit_http_raw_thread, &as);
        char ota_bin[128];
        snprintf(ota_bin, sizeof(ota_bin), "/tmp/kag-ota-fail-%d-%lu.bin", mode, (unsigned long)getpid());
        uint8_t dummy[64] = { 0xE9 };
        (void)kag_write_file_atomic(ota_bin, dummy, sizeof(dummy), true, NULL, 0);
        kag_client_t cli;
        kag_client_init(&cli, "127.0.0.1", 0, port, NULL, 2000);
        char err[256] = {0};
        int64_t t0 = kag_monotonic_ms();
        kag_json_t *res = kag_client_upload_ota(&cli, ota_bin, false, 5000, err, sizeof(err));
        int64_t elapsed = kag_monotonic_ms() - t0;
        kag_client_close(&cli);
        unlink(ota_bin);
        pthread_join(thr, NULL);
        close(lfd);
        CHECK(res == NULL && elapsed < 1500,
              "F-01 OTA failure mode=%d aborted immediately without reboot wait (elapsed=%lldms, err=%s)",
              mode, (long long)elapsed, err);
        kag_json_free(res);
    }

    /* F-03, R2-01..R2-03, R3-01, R3-02: OTA verification (rollback, switch, missing boot_healthy, uptime wait, rollback without uptime, verified rollback) */
    for (int tc = 0; tc < 7; tc++) {
        uint16_t hport = 0, tport = 0;
        int hlfd = make_listen_sock(&hport);
        int tlfd = make_listen_sock(&tport);
        audit_ota_srv_t os;
        memset(&os, 0, sizeof(os));
        os.http_lfd = hlfd;
        os.tcp_lfd = tlfd;
        os.before_part = "ota_0";
        os.after_part = (tc == 0 || tc == 4 || tc == 5 || tc == 6) ? "ota_0" : "ota_1";
        os.omit_boot_healthy = (tc == 2);
        os.use_uptime = (tc == 3 || tc == 4 || tc == 6);
        os.pre_reboot_polls = (tc == 3 || tc == 6) ? 1 : ((tc == 4) ? 100 : 0);
        atomic_init(&os.post_polls, 0);
        atomic_init(&os.done, 0);
        pthread_t hthr, tthr;
        pthread_create(&hthr, NULL, audit_ota_http_thr, &os);
        pthread_create(&tthr, NULL, audit_ota_tcp_thr, &os);
        char ota_bin[128];
        snprintf(ota_bin, sizeof(ota_bin), "/tmp/kag-ota-f03-%d-%lu.bin", tc, (unsigned long)getpid());
        uint8_t dummy[64] = { 0xE9 };
        (void)kag_write_file_atomic(ota_bin, dummy, sizeof(dummy), true, NULL, 0);
        kag_client_t cli;
        kag_client_init(&cli, "127.0.0.1", tport, hport, NULL, 2000);
        char err[256] = {0};
        bool rb_mode = (tc == 4 || tc == 5 || tc == 6);
        int wait_ms = (tc == 2 || tc == 4 || tc == 5) ? 1200 : 4000;
        kag_json_t *res = kag_client_upload_ota(&cli, ota_bin, rb_mode, wait_ms, err, sizeof(err));
        kag_client_close(&cli);
        unlink(ota_bin);
        atomic_store(&os.done, 1);
        pthread_join(hthr, NULL);
        pthread_join(tthr, NULL);
        close(hlfd);
        close(tlfd);
        int polls = atomic_load(&os.post_polls);
        if (tc == 0) {
            CHECK(res == NULL && strstr(err, "rollback") != NULL,
                  "F-03 OTA staying on before partition fails verification (err=%s)", err);
        } else if (tc == 1) {
            CHECK(res != NULL &&
                  kag_json_get_bool(res, "verified", false) &&
                  kag_json_get_bool(res, "partition_changed", false) &&
                  strcmp(kag_json_get_str(res, "after_partition", ""), "ota_1") == 0,
                  "F-03 OTA switching ota_0 -> ota_1 passes verification (err=%s)", err);
        } else if (tc == 2) {
            CHECK(res == NULL && strstr(err, "boot_healthy") != NULL,
                  "R2-01 OTA missing boot_healthy fails verification (err=%s)", err);
        } else if (tc == 3) {
            CHECK(res != NULL &&
                  polls >= 2 &&
                  kag_json_get_bool(res, "verified", false) &&
                  strcmp(kag_json_get_str(res, "after_partition", ""), "ota_1") == 0,
                  "R2-03 OTA waits past pre-reboot uptime_s poll and verifies switch (polls=%d err=%s)",
                  polls, err);
        } else if (tc == 4) {
            CHECK(res == NULL && strstr(err, "waiting for reboot") != NULL,
                  "R2-03 rollback_test fails when board never reboots (err=%s)", err);
        } else if (tc == 5) {
            CHECK(res == NULL && strstr(err, "reboot evidence") != NULL,
                  "R3-01 rollback_test fails when uptime_s reboot evidence is absent (err=%s)", err);
        } else if (tc == 6) {
            CHECK(res != NULL &&
                  polls >= 2 &&
                  kag_json_get_bool(res, "verified", false) &&
                  !kag_json_get_bool(res, "partition_changed", true) &&
                  strcmp(kag_json_get_str(res, "after_partition", ""), "ota_0") == 0,
                  "R3-01 rollback_test succeeds once uptime_s resets on before_part (polls=%d err=%s)",
                  polls, err);
        }
        kag_json_free(res);
    }

    /* P2-02: kag_tts_stream_read_frame_ex honours immediate cancel callback */
    {
        kag_tts_stream_t ts;
        char err[256] = {0};
        if (kag_tts_stream_open(&ts, "testing cancellation", 16000, 320, err, sizeof(err)) == 0) {
            int16_t f[320];
            ssize_t r = kag_tts_stream_read_frame_ex(&ts, f, 320, 5000, always_cancel_cb, NULL);
            CHECK(r == -1, "P2-02 kag_tts_stream_read_frame_ex immediately cancels");
            kag_tts_stream_close(&ts);
        }
    }
}

/* ============================================================================
 * 8. Persistent HTTP Keep-Alive & Transparent Reconnect Tests (Item #3)
 * ============================================================================ */

typedef struct {
    int        listen_fd;
    atomic_int stop;
    atomic_int accept_count;
    atomic_int req_count;
    atomic_int drop_race_hits;
    atomic_int slow_post_hits;
    atomic_int post_drop_hits;
    atomic_int post_partial_hits;
    atomic_int del_drop_hits;
    atomic_int junk_hits;
    atomic_int junk_release;
    atomic_int junk_sent;
    atomic_int ota_hits;
} mock_ka_srv_t;

static void *mock_ka_srv_thread(void *arg) {
    mock_ka_srv_t *s = (mock_ka_srv_t *)arg;
    while (!atomic_load(&s->stop)) {
        struct pollfd lp = { s->listen_fd, POLLIN, 0 };
        if (poll(&lp, 1, 30) <= 0) continue;
        int cfd = accept(s->listen_fd, NULL, NULL);
        if (cfd < 0) continue;
        atomic_fetch_add(&s->accept_count, 1);

        kag_buf_t rx;
        kag_buf_init(&rx);
        while (!atomic_load(&s->stop)) {
            uint8_t tmp[4096];
            size_t hdr_end = 0;
            bool got_hdr = false;
            while (!atomic_load(&s->stop)) {
                for (size_t i = 0; i + 4 <= rx.len; i++) {
                    if (memcmp(rx.data + i, "\r\n\r\n", 4) == 0) {
                        hdr_end = i;
                        got_hdr = true;
                        break;
                    }
                }
                if (got_hdr) break;
                struct pollfd cp = { cfd, POLLIN, 0 };
                int pr = poll(&cp, 1, 50);
                if (pr == 0) continue;
                if (pr < 0) break;
                ssize_t r = recv(cfd, tmp, sizeof(tmp), 0);
                if (r <= 0) break;
                if (kag_buf_append(&rx, tmp, (size_t)r) != 0) break;
            }
            if (!got_hdr) break;

            char *hdr = (char *)malloc(hdr_end + 1);
            if (!hdr) break;
            memcpy(hdr, rx.data, hdr_end);
            hdr[hdr_end] = '\0';

            size_t cl = 0;
            const char *clp = strstr(hdr, "Content-Length:");
            if (!clp) clp = strstr(hdr, "content-length:");
            if (clp) cl = (size_t)strtoull(clp + 15, NULL, 10);

            size_t total_req = hdr_end + 4 + cl;
            while (rx.len < total_req && !atomic_load(&s->stop)) {
                struct pollfd cp = { cfd, POLLIN, 0 };
                if (poll(&cp, 1, 100) <= 0) break;
                ssize_t r = recv(cfd, tmp, sizeof(tmp), 0);
                if (r <= 0) break;
                if (kag_buf_append(&rx, tmp, (size_t)r) != 0) break;
            }
            if (rx.len < total_req) {
                free(hdr);
                break;
            }
            kag_buf_consume(&rx, total_req);

            int n = atomic_fetch_add(&s->req_count, 1) + 1;
            bool keep_open = true;
            char resp[512];

            if (strstr(hdr, "GET /ka/bytes ")) {
                int hl = snprintf(resp, sizeof(resp),
                                  "HTTP/1.1 200 OK\r\nContent-Type: image/jpeg\r\n"
                                  "Content-Length: %zu\r\nConnection: keep-alive\r\n\r\n",
                                  KAG_MINIMAL_JPEG_LEN);
                (void)kag_tcp_send_all(cfd, resp, (size_t)hl);
                (void)kag_tcp_send_all(cfd, KAG_MINIMAL_JPEG, KAG_MINIMAL_JPEG_LEN);
            } else if (strstr(hdr, "GET /ka/close ")) {
                const char *j = "{\"ok\":true,\"closed\":true}";
                int rl = snprintf(resp, sizeof(resp),
                                  "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                                  "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
                                  strlen(j), j);
                (void)kag_tcp_send_all(cfd, resp, (size_t)rl);
                keep_open = false;
            } else if (strstr(hdr, "GET /ka/drop-after ")) {
                const char *j = "{\"ok\":true,\"will_drop\":true}";
                int rl = snprintf(resp, sizeof(resp),
                                  "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                                  "Content-Length: %zu\r\nConnection: keep-alive\r\n\r\n%s",
                                  strlen(j), j);
                (void)kag_tcp_send_all(cfd, resp, (size_t)rl);
                /* Close idle socket immediately even though keep-alive was advertised. */
                keep_open = false;
            } else if (strstr(hdr, "GET /ka/drop-race ")) {
                int hit = atomic_fetch_add(&s->drop_race_hits, 1) + 1;
                if (hit == 1) {
                    /* Drop mid-request before sending any response headers! */
                    keep_open = false;
                } else {
                    const char *j = "{\"ok\":true,\"recovered\":true}";
                    int rl = snprintf(resp, sizeof(resp),
                                      "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                                      "Content-Length: %zu\r\nConnection: keep-alive\r\n\r\n%s",
                                      strlen(j), j);
                    (void)kag_tcp_send_all(cfd, resp, (size_t)rl);
                }
            } else if (strstr(hdr, "GET /ka/fresh-drop ")) {
                /* Drop immediately on a fresh connection (client must NOT retry). */
                keep_open = false;
            } else if (strstr(hdr, "POST /ka/slow-timeout ")) {
                atomic_fetch_add(&s->slow_post_hits, 1);
                sleep_ms(320);
                keep_open = false;
            } else if (strstr(hdr, "POST /ka/post-drop-hdr ")) {
                atomic_fetch_add(&s->post_drop_hits, 1);
                keep_open = false;
            } else if (strstr(hdr, "POST /ka/post-partial-hdr ")) {
                atomic_fetch_add(&s->post_partial_hits, 1);
                const char *part = "HTTP/1.1 200";
                (void)kag_tcp_send_all(cfd, part, strlen(part));
                keep_open = false;
            } else if (strstr(hdr, "DELETE /ka/del-drop-hdr ")) {
                atomic_fetch_add(&s->del_drop_hits, 1);
                keep_open = false;
            } else if (strstr(hdr, "GET /ka/trailing-junk ")) {
                atomic_fetch_add(&s->junk_hits, 1);
                const char *j = "{\"ok\":true,\"junk\":true}";
                int rl = snprintf(resp, sizeof(resp),
                                  "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                                  "Content-Length: %zu\r\nConnection: keep-alive\r\n\r\n%s",
                                  strlen(j), j);
                (void)kag_tcp_send_all(cfd, resp, (size_t)rl);
                /* R2-L2: Wait deterministically for client to consume the 200 OK
                 * (rxbuf.len == 0), then push unsolicited bytes into idle kernel buffer. */
                for (int w = 0; w < 2000 && !atomic_load(&s->junk_release) && !atomic_load(&s->stop); w++) {
                    sleep_ms(1);
                }
                const char *junk = "UNSOLICITED_JUNK\r\n";
                atomic_store(&s->junk_sent, 1);
                (void)kag_tcp_send_all(cfd, junk, strlen(junk));
            } else if (strstr(hdr, "POST /api/ota ")) {
                atomic_fetch_add(&s->ota_hits, 1);
                const char *j = "{\"ok\":true,\"partition\":\"ota_1\"}";
                int rl = snprintf(resp, sizeof(resp),
                                  "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                                  "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
                                  strlen(j), j);
                (void)kag_tcp_send_all(cfd, resp, (size_t)rl);
                keep_open = false;
            } else {
                char j[64];
                snprintf(j, sizeof(j), "{\"ok\":true,\"n\":%d}", n);
                int rl = snprintf(resp, sizeof(resp),
                                  "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                                  "Content-Length: %zu\r\nConnection: keep-alive\r\n\r\n%s",
                                  strlen(j), j);
                (void)kag_tcp_send_all(cfd, resp, (size_t)rl);
            }
            free(hdr);
            if (!keep_open) break;
        }
        kag_buf_free(&rx);
        close(cfd);
    }
    return NULL;
}

static void test_client_http_keepalive(void) {
    printf("[test] kag_client persistent HTTP keep-alive & reconnect...\n");

    /* Safe kag_client_close() on NULL and zero-initialized struct */
    kag_client_close(NULL);
    kag_client_t zeroed;
    memset(&zeroed, 0, sizeof(zeroed));
    kag_client_close(&zeroed);
    kag_client_close(&zeroed);
    CHECK(!zeroed.http_conn_open && !zeroed.http_lock_init,
          "kag_client_close safe on NULL and zeroed struct");

    uint16_t port = 0;
    int lfd = make_listen_sock(&port);
    CHECK(lfd >= 0, "bound keep-alive mock HTTP server on port %u", (unsigned int)port);

    mock_ka_srv_t srv;
    memset(&srv, 0, sizeof(srv));
    srv.listen_fd = lfd;
    atomic_init(&srv.stop, 0);
    atomic_init(&srv.accept_count, 0);
    atomic_init(&srv.req_count, 0);
    atomic_init(&srv.drop_race_hits, 0);
    atomic_init(&srv.slow_post_hits, 0);
    atomic_init(&srv.post_drop_hits, 0);
    atomic_init(&srv.post_partial_hits, 0);
    atomic_init(&srv.del_drop_hits, 0);
    atomic_init(&srv.junk_hits, 0);
    atomic_init(&srv.junk_release, 0);
    atomic_init(&srv.junk_sent, 0);
    atomic_init(&srv.ota_hits, 0);

    pthread_t thr;
    pthread_create(&thr, NULL, mock_ka_srv_thread, &srv);

    kag_client_t cli;
    kag_client_init(&cli, "127.0.0.1", 0, port, "ka-tok", 2000);
    char err[256] = {0};

    /* 1. Five consecutive kag_client_http_json() calls reuse 1 TCP connection */
    for (int i = 0; i < 5; i++) {
        kag_json_t *body = (i % 2 == 1) ? kag_json_object() : NULL;
        if (body) kag_json_obj_set_int(body, "seq", i);
        kag_json_t *r = kag_client_http_json(&cli, body ? "POST" : "GET",
                                             "/ka/json", body, err, sizeof(err));
        kag_json_free(body);
        CHECK(r != NULL && kag_json_get_bool(r, "ok", false) &&
              kag_json_get_int(r, "n", 0) == i + 1,
              "keep-alive JSON call #%d succeeded (err=%s)", i + 1, err);
        kag_json_free(r);
    }
    CHECK_EQ_INT(atomic_load(&srv.accept_count), 1,
                 "5 consecutive kag_client_http_json() calls reused 1 TCP connection");

    /* 2. Binary GET also reuses the same keep-alive connection */
    uint8_t *img = NULL;
    size_t img_len = 0;
    CHECK(kag_client_http_get_bytes(&cli, "/ka/bytes", &img, &img_len, err, sizeof(err)) == 0 &&
          img_len == KAG_MINIMAL_JPEG_LEN,
          "keep-alive GET bytes succeeded on same connection");
    free(img);
    CHECK_EQ_INT(atomic_load(&srv.accept_count), 1,
                 "6th call (http_get_bytes) still reused accept_count == 1");

    /* 3. Server sends Connection: close -> next call transparently reconnects */
    kag_json_t *rc = kag_client_http_json(&cli, "GET", "/ka/close", NULL, err, sizeof(err));
    CHECK(rc != NULL && kag_json_get_bool(rc, "closed", false), "GET /ka/close succeeded");
    kag_json_free(rc);
    CHECK_EQ_INT(atomic_load(&srv.accept_count), 1, "Connection: close served on conn #1");

    kag_json_t *rn = kag_client_http_json(&cli, "GET", "/ka/json", NULL, err, sizeof(err));
    CHECK(rn != NULL && kag_json_get_bool(rn, "ok", false),
          "transparent reconnect after Connection: close succeeded (err=%s)", err);
    kag_json_free(rn);
    CHECK_EQ_INT(atomic_load(&srv.accept_count), 2, "reconnected cleanly (accept_count == 2)");

    /* 4. Server drops idle keep-alive socket -> next call transparently reconnects */
    kag_json_t *rd = kag_client_http_json(&cli, "GET", "/ka/drop-after", NULL, err, sizeof(err));
    CHECK(rd != NULL && kag_json_get_bool(rd, "will_drop", false), "GET /ka/drop-after succeeded");
    kag_json_free(rd);
    sleep_ms(30); /* ensure server FIN reaches client socket */
    kag_json_t *rd2 = kag_client_http_json(&cli, "GET", "/ka/json", NULL, err, sizeof(err));
    CHECK(rd2 != NULL && kag_json_get_bool(rd2, "ok", false),
          "transparent reconnect after idle socket drop succeeded (err=%s)", err);
    kag_json_free(rd2);
    CHECK_EQ_INT(atomic_load(&srv.accept_count), 3, "reconnected after idle drop (accept_count == 3)");

    /* 5. Mid-request drop on reused socket -> retries ONCE transparently */
    kag_json_t *rr = kag_client_http_json(&cli, "GET", "/ka/drop-race", NULL, err, sizeof(err));
    CHECK(rr != NULL && kag_json_get_bool(rr, "recovered", false),
          "transparent single retry after reused-socket drop succeeded (err=%s)", err);
    kag_json_free(rr);
    CHECK_EQ_INT(atomic_load(&srv.drop_race_hits), 2, "drop-race retried exactly once");
    CHECK_EQ_INT(atomic_load(&srv.accept_count), 4, "reconnected for retry (accept_count == 4)");

    /* 6. OTA upload closes persistent keep-alive connection before uploading */
    char ota_bin[128];
    snprintf(ota_bin, sizeof(ota_bin), "/tmp/kag-ka-ota-%lu.bin", (unsigned long)getpid());
    uint8_t dummy_fw[128];
    memset(dummy_fw, 0xE9, sizeof(dummy_fw));
    CHECK(kag_write_file_atomic(ota_bin, dummy_fw, sizeof(dummy_fw), true, err, sizeof(err)) == 0,
          "wrote dummy OTA bin for keep-alive close check");
    kag_json_t *ro = kag_client_upload_ota(&cli, ota_bin, false, 0, err, sizeof(err));
    unlink(ota_bin);
    CHECK(ro != NULL && kag_json_get_bool(ro, "ok", false) && !cli.http_conn_open,
          "kag_client_upload_ota closed keep-alive http_conn before uploading (err=%s)", err);
    kag_json_free(ro);
    CHECK_EQ_INT(atomic_load(&srv.ota_hits), 1, "OTA upload hit server once");
    CHECK_EQ_INT(atomic_load(&srv.accept_count), 5, "OTA used fresh one-shot conn (accept_count == 5)");

    /* 7. Fresh connection drop MUST NOT retry */
    kag_json_t *rf = kag_client_http_json(&cli, "GET", "/ka/fresh-drop", NULL, err, sizeof(err));
    CHECK(rf == NULL, "fresh connection drop fails without retry");
    CHECK_EQ_INT(atomic_load(&srv.accept_count), 6,
                 "fresh connection failure attempted exactly 1 connect (accept_count == 6)");

    /* 8. Timeout after sending POST on reused connection MUST NOT retry */
    cli.timeout_ms = 120;
    kag_json_t *rw = kag_client_http_json(&cli, "GET", "/ka/json", NULL, err, sizeof(err));
    CHECK(rw != NULL && kag_json_get_bool(rw, "ok", false), "warmed conn #7 before timeout test");
    kag_json_free(rw);
    CHECK_EQ_INT(atomic_load(&srv.accept_count), 7, "accept_count == 7 before slow POST");

    kag_json_t *pbody = kag_json_object();
    kag_json_obj_set_str(pbody, "op", "non-idempotent");
    kag_json_t *rto = kag_client_http_json(&cli, "POST", "/ka/slow-timeout", pbody, err, sizeof(err));
    kag_json_free(pbody);
    CHECK(rto == NULL && strstr(err, "timed out") != NULL,
          "slow POST on reused conn failed with timeout (err=%s)", err);
    CHECK_EQ_INT(atomic_load(&srv.slow_post_hits), 1,
                 "non-idempotent POST timeout was NOT retried (slow_post_hits == 1)");
    CHECK_EQ_INT(atomic_load(&srv.accept_count), 7,
                 "no reconnect attempted on POST timeout (accept_count == 7)");

    /* 9. H1: Non-idempotent POST/DELETE disconnect before/during headers MUST NOT replay */
    cli.timeout_ms = 2000;
    {
        kag_json_t *w1 = kag_client_http_json(&cli, "GET", "/ka/json", NULL, err, sizeof(err));
        CHECK(w1 != NULL && kag_json_get_bool(w1, "ok", false), "H1 warmed conn #8");
        kag_json_free(w1);
        CHECK_EQ_INT(atomic_load(&srv.accept_count), 8, "accept_count == 8 before POST drop");

        kag_json_t *b1 = kag_json_object();
        kag_json_obj_set_str(b1, "cmd", "pin");
        kag_json_t *r1 = kag_client_http_json(&cli, "POST", "/ka/post-drop-hdr", b1, err, sizeof(err));
        kag_json_free(b1);
        CHECK(r1 == NULL, "H1 POST disconnect before headers fails without replay (err=%s)", err);
        CHECK_EQ_INT(atomic_load(&srv.post_drop_hits), 1,
                     "H1 POST disconnect before headers executed exactly once (hits == 1)");
        CHECK_EQ_INT(atomic_load(&srv.accept_count), 8,
                     "H1 POST disconnect before headers did not reconnect/replay");

        kag_json_t *w2 = kag_client_http_json(&cli, "GET", "/ka/json", NULL, err, sizeof(err));
        CHECK(w2 != NULL && kag_json_get_bool(w2, "ok", false), "H1 warmed conn #9");
        kag_json_free(w2);
        CHECK_EQ_INT(atomic_load(&srv.accept_count), 9, "accept_count == 9 before partial-hdr POST");

        kag_json_t *b2 = kag_json_object();
        kag_json_obj_set_str(b2, "cmd", "speak");
        kag_json_t *r2 = kag_client_http_json(&cli, "POST", "/ka/post-partial-hdr", b2, err, sizeof(err));
        kag_json_free(b2);
        CHECK(r2 == NULL, "H1 POST disconnect after partial headers fails without replay");
        CHECK_EQ_INT(atomic_load(&srv.post_partial_hits), 1,
                     "H1 POST partial headers executed exactly once (hits == 1)");
        CHECK_EQ_INT(atomic_load(&srv.accept_count), 9,
                     "H1 POST partial headers did not reconnect/replay");

        kag_json_t *w3 = kag_client_http_json(&cli, "GET", "/ka/json", NULL, err, sizeof(err));
        CHECK(w3 != NULL && kag_json_get_bool(w3, "ok", false), "H1 warmed conn #10");
        kag_json_free(w3);
        CHECK_EQ_INT(atomic_load(&srv.accept_count), 10, "accept_count == 10 before DELETE drop");

        kag_json_t *r3 = kag_client_http_json(&cli, "DELETE", "/ka/del-drop-hdr", NULL, err, sizeof(err));
        CHECK(r3 == NULL, "H1 DELETE disconnect before headers fails without replay");
        CHECK_EQ_INT(atomic_load(&srv.del_drop_hits), 1,
                     "H1 DELETE disconnect executed exactly once (hits == 1)");
        CHECK_EQ_INT(atomic_load(&srv.accept_count), 10,
                     "H1 DELETE disconnect did not reconnect/replay");
    }

    /* 10. M2 + R2-L2: Unsolicited unread kernel bytes on idle keep-alive socket trigger eviction */
    {
        kag_json_t *rj = kag_client_http_json(&cli, "GET", "/ka/trailing-junk", NULL, err, sizeof(err));
        CHECK(rj != NULL && kag_json_get_bool(rj, "junk", false), "M2 trailing-junk response ok");
        kag_json_free(rj);
        CHECK_EQ_INT(atomic_load(&srv.accept_count), 11, "M2 accept_count == 11 after trailing-junk");
        CHECK(cli.http_conn_open && cli.http_conn.fd >= 0 && cli.http_conn.rxbuf.len == 0,
              "M2 client finished reading 200 OK with empty rxbuf");
        /* Release server to inject unsolicited bytes, then wait deterministically via poll(POLLIN). */
        atomic_store(&srv.junk_release, 1);
        struct pollfd jp = { cli.http_conn.fd, POLLIN, 0 };
        int jpr = poll(&jp, 1, 1000);
        CHECK(jpr == 1 && (jp.revents & POLLIN) != 0 && atomic_load(&srv.junk_sent) == 1,
              "R2-L2 unsolicited bytes arrived in idle kernel recv buffer");

        kag_json_t *ra = kag_client_http_json(&cli, "GET", "/ka/json", NULL, err, sizeof(err));
        CHECK(ra != NULL && kag_json_get_bool(ra, "ok", false),
              "M2 idle socket with unread bytes evicted cleanly before next GET (err=%s)", err);
        kag_json_free(ra);
        CHECK_EQ_INT(atomic_load(&srv.accept_count), 12,
                     "M2 opened fresh TCP connection after evicting poisoned idle socket");
    }

    /* Double close is idempotent (also closes keep-alive socket so single-threaded
     * mock server returns to accept() before the L4 one-shot fallback client). */
    kag_client_close(&cli);
    kag_client_close(&cli);
    CHECK(!cli.http_conn_open && !cli.http_lock_init, "double kag_client_close clean");

    /* 11. L4: Missing mutex init falls back cleanly to one-shot HTTP without sharing http_conn */
    {
        kag_client_t nolock;
        kag_client_init(&nolock, "127.0.0.1", 0, port, "ka-tok", 2000);
        if (nolock.http_lock_init) {
            pthread_mutex_destroy(&nolock.http_lock);
            nolock.http_lock_init = false;
        }
        kag_json_t *rnl = kag_client_http_json(&nolock, "GET", "/ka/json", NULL, err, sizeof(err));
        CHECK(rnl != NULL && kag_json_get_bool(rnl, "ok", false) && !nolock.http_conn_open,
              "L4 one-shot HTTP fallback works when http_lock_init is false (err=%s)", err);
        kag_json_free(rnl);
        kag_client_close(&nolock);
    }

    atomic_store(&srv.stop, 1);
    pthread_join(thr, NULL);
    close(lfd);
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    test_json();
    test_fs();
    test_net();
    test_media();
    test_dsp();
    test_client();
    test_audit_regressions();
    test_client_http_keepalive();

    printf("\n=== test_kag_core: %d passed, %d failed ===\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}

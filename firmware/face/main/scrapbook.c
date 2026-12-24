/*
 * scrapbook.c: Physical Scrapbook / Memory Wall (Milestone 27).
 *
 * Storage rules:
 *   - MicroSD mounted (/sdcard/scrapbook/): up to 32 cards, full JPEG up to 512 KB.
 *   - SPIFFS fallback (/storage/scrapbook/): ring buffer of 4 cards, max 40 KB per
 *     JPEG (with HW decode + downscale + HW re-encode when oversized).
 *   - All SPIFFS relative paths strictly stay <= 31 bytes (CONFIG_SPIFFS_OBJ_NAME_LEN=32):
 *       "/scrapbook/index.json" (21 B)
 *       "/scrapbook/index.tmp"  (20 B)
 *       "/scrapbook/index.bak"  (20 B)
 *       "/scrapbook/card.tmp"   (19 B)
 *       "/scrapbook/sb_<10-digit-epoch>_<2-digit-seq>.jpg" (<= 31 B)
 */
#include "scrapbook.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "driver/jpeg_decode.h"
#include "driver/jpeg_encode.h"
#include "driver/ppa.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "face_proto.h"
#include "face_text.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "pack_storage.h"
#include "sd_storage.h"

#define TAG "scrapbook"

#define SD_DIR_PATH           "/sdcard/scrapbook"
#define SPIFFS_DIR_PATH       "/storage/scrapbook"
#define MAX_INPUT_JPEG_BYTES  (1024u * 1024u)
#define MAX_INDEX_JSON_BYTES  (32u * 1024u)
#define MAX_DECODE_DIM_W      1920
#define MAX_DECODE_DIM_H      1088
#define MAX_DECODED_RGB_BYTES (4u * 1024u * 1024u)

typedef struct {
    int x0;
    int y0;
    int x1;
    int y1;
} sb_rect_t;

/* ---- Synchronization & index state (guarded by s_lock) ---- */
static portMUX_TYPE s_init_mux = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_lock;
static bool s_inited;
static bool s_backend_loaded;
static bool s_active_is_sd;
static uint32_t s_active_sd_gen;
static uint32_t s_seq;
static scrapbook_card_t *s_cards; /* PSRAM-allocated (~8.3 KB) to preserve internal SRAM (M28-L3) */
static int s_count;

/* Bounded orphan-cleanup retry queue for failed rollback/eviction unlinks (R2-M28-M8). */
#define SCRAPBOOK_MAX_ORPHANS         16
#define SCRAPBOOK_ORPHAN_SWEEP_BUDGET 4

typedef struct {
    bool is_sd;
    uint32_t sd_gen;
    char id[28];
} scrapbook_orphan_t;

static scrapbook_orphan_t s_orphans[SCRAPBOOK_MAX_ORPHANS];
static int s_orphan_count;

/* ---- On-screen viewer cache & HW handles (guarded by s_lock) ---- */
static jpeg_decoder_handle_t s_view_jdec;
static ppa_client_handle_t s_view_ppa_fill;
static ppa_client_handle_t s_view_ppa_srm;
static uint8_t *s_view_jdec_in;
static size_t s_view_jdec_in_cap;
static uint16_t *s_view_rgb565;
static size_t s_view_rgb565_cap;
static int s_view_src_w;
static int s_view_src_h;
static int s_view_src_pw;
static int s_view_src_ph;
static char s_view_cached_id[28];

/* Interactive hitboxes (defaults match 1024x600 layout) */
static sb_rect_t s_hit_prev = { 24, 258, 120, 378 };
static sb_rect_t s_hit_next = { 904, 258, 1000, 378 };
static sb_rect_t s_hit_exit = { 900, 14, 1004, 54 };

/* =========================================================================
 * Helpers: Memory, Paths, ID Validation, RGB565 Drawing
 * ========================================================================= */

static bool ensure_lock(void)
{
    if (s_lock != NULL) return true;
    SemaphoreHandle_t h = xSemaphoreCreateMutex();
    if (h == NULL) return false;
    portENTER_CRITICAL(&s_init_mux);
    if (s_lock == NULL) {
        s_lock = h;
        h = NULL;
    }
    portEXIT_CRITICAL(&s_init_mux);
    if (h != NULL) {
        vSemaphoreDelete(h);
    }
    return s_lock != NULL;
}

static void *psram_malloc(size_t bytes)
{
    void *p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return (p != NULL) ? p : malloc(bytes);
}

static bool ensure_cards_locked(void)
{
    if (s_cards != NULL) return true;
    s_cards = psram_malloc((size_t)SCRAPBOOK_SD_MAX_CARDS * sizeof(scrapbook_card_t));
    if (s_cards == NULL) return false;
    memset(s_cards, 0, (size_t)SCRAPBOOK_SD_MAX_CARDS * sizeof(scrapbook_card_t));
    return true;
}

static inline int align_up(int v, int m)
{
    return ((v + m - 1) / m) * m;
}

static inline uint16_t sb_pack565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
}

static inline uint16_t sb_blend565(uint16_t dst, uint16_t src, int alpha)
{
    const int dr = (dst >> 11) & 0x1F;
    const int dg = (dst >> 5) & 0x3F;
    const int db = dst & 0x1F;
    const int sr = (src >> 11) & 0x1F;
    const int sg = (src >> 5) & 0x3F;
    const int sb = src & 0x1F;
    const int r = dr + (((sr - dr) * alpha) >> 8);
    const int g = dg + (((sg - dg) * alpha) >> 8);
    const int b = db + (((sb - db) * alpha) >> 8);
    return (uint16_t)((r << 11) | (g << 5) | b);
}

bool scrapbook_id_is_valid(const char *id)
{
    if (id == NULL || id[0] == '\0') return false;
    size_t len = 0;
    for (const unsigned char *p = (const unsigned char *)id; *p != '\0'; p++) {
        const unsigned char c = *p;
        const bool ok = (c >= 'a' && c <= 'z') ||
                        (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') ||
                        (c == '_') || (c == '-');
        if (!ok) return false;
        len++;
        if (len > 24u) return false;
    }
    return len >= 1u;
}

static const char *backend_dir(bool is_sd)
{
    return is_sd ? SD_DIR_PATH : SPIFFS_DIR_PATH;
}

static int backend_max_cards(bool is_sd)
{
    return is_sd ? SCRAPBOOK_SD_MAX_CARDS : SCRAPBOOK_SPIFFS_MAX_CARDS;
}

static bool build_card_path(bool is_sd, const char *id, char *out, size_t cap)
{
    if (!scrapbook_id_is_valid(id) || out == NULL || cap < 32u) return false;
    /* On SPIFFS (CONFIG_SPIFFS_OBJ_NAME_LEN=32), relative path "/scrapbook/<id>.jpg"
     * must be <= 31 bytes -> id length <= 16 chars. */
    if (!is_sd && strlen(id) > 16u) return false;
    const int n = snprintf(out, cap, "%s/%s.jpg", backend_dir(is_sd), id);
    return (n > 0 && (size_t)n < cap);
}

static bool build_named_path(bool is_sd, const char *name, char *out, size_t cap)
{
    if (name == NULL || out == NULL || cap < 32u) return false;
    const int n = snprintf(out, cap, "%s/%s", backend_dir(is_sd), name);
    return (n > 0 && (size_t)n < cap);
}

static esp_err_t ensure_backend_dir_locked(bool is_sd)
{
    if (is_sd) {
        if (mkdir(SD_DIR_PATH, 0755) != 0 && errno != EEXIST) {
            ESP_LOGW(TAG, "mkdir(%s) failed (errno=%d)", SD_DIR_PATH, errno);
            return ESP_FAIL;
        }
        return ESP_OK;
    }
    return pack_storage_init();
}

static esp_err_t atomic_write_file(bool is_sd, const char *tmp_name,
                                   const char *bak_name, const char *final_path,
                                   const uint8_t *data, size_t len)
{
    char tmp_path[80];
    char bak_path[80];
    if (!build_named_path(is_sd, tmp_name, tmp_path, sizeof(tmp_path))) {
        return ESP_ERR_INVALID_ARG;
    }
    const bool use_bak = (bak_name != NULL && bak_name[0] != '\0');
    if (use_bak && !build_named_path(is_sd, bak_name, bak_path, sizeof(bak_path))) {
        return ESP_ERR_INVALID_ARG;
    }

    unlink(tmp_path);
    FILE *f = fopen(tmp_path, "wb");
    if (f == NULL) {
        return ESP_FAIL;
    }
    const size_t wrote = (len > 0u) ? fwrite(data, 1, len, f) : 0u;
    const int closed = fclose(f);
    if (wrote != len || closed != 0) {
        unlink(tmp_path);
        return ESP_FAIL;
    }

    struct stat st;
    const bool existed = (stat(final_path, &st) == 0);
    if (existed) {
        if (use_bak) {
            unlink(bak_path);
            if (rename(final_path, bak_path) != 0) {
                unlink(tmp_path);
                return ESP_FAIL;
            }
        } else {
            unlink(final_path);
        }
    }

    if (rename(tmp_path, final_path) != 0) {
        if (existed && use_bak) {
            (void)rename(bak_path, final_path);
        }
        unlink(tmp_path);
        return ESP_FAIL;
    }
    if (existed && use_bak) {
        unlink(bak_path);
    }
    return ESP_OK;
}

/* =========================================================================
 * Lightweight Bounds-Checked JSON Index Parser & Serializer
 * ========================================================================= */

typedef struct {
    const char *s;
    size_t len;
    size_t pos;
} jcur_t;

static void jskip_ws(jcur_t *c)
{
    while (c->pos < c->len) {
        const char ch = c->s[c->pos];
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            c->pos++;
        } else {
            break;
        }
    }
}

static bool jparse_string(jcur_t *c, char *out, size_t cap)
{
    jskip_ws(c);
    if (c->pos >= c->len || c->s[c->pos] != '"') return false;
    c->pos++;
    size_t w = 0;
    while (c->pos < c->len) {
        const char ch = c->s[c->pos++];
        if (ch == '"') {
            if (out != NULL && cap > 0u) out[w] = '\0';
            return true;
        }
        if (ch == '\\') {
            if (c->pos >= c->len) return false;
            const char e = c->s[c->pos++];
            char decoded = e;
            if (e == 'n') decoded = '\n';
            else if (e == 'r') decoded = '\r';
            else if (e == 't') decoded = '\t';
            else if (e == '"' || e == '\\' || e == '/') decoded = e;
            else if (e == 'u' && c->pos + 4u <= c->len) {
                char hex[5];
                memcpy(hex, c->s + c->pos, 4u);
                hex[4] = '\0';
                c->pos += 4u;
                const unsigned long cp = strtoul(hex, NULL, 16);
                if (out != NULL && cap > 0u) {
                    if (cp < 0x80u && w + 1u < cap) {
                        out[w++] = (char)cp;
                    } else if (cp < 0x800u && w + 2u < cap) {
                        out[w++] = (char)(0xC0u | (cp >> 6));
                        out[w++] = (char)(0x80u | (cp & 0x3Fu));
                    } else if (w + 3u < cap) {
                        out[w++] = (char)(0xE0u | (cp >> 12));
                        out[w++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
                        out[w++] = (char)(0x80u | (cp & 0x3Fu));
                    }
                }
                continue;
            }
            if (out != NULL && cap > 0u && w + 1u < cap) {
                out[w++] = decoded;
            }
        } else {
            if (out != NULL && cap > 0u && w + 1u < cap) {
                out[w++] = ch;
            }
        }
    }
    return false;
}

static bool jparse_u64(jcur_t *c, uint64_t *out)
{
    jskip_ws(c);
    if (c->pos >= c->len || !isdigit((unsigned char)c->s[c->pos])) return false;
    uint64_t v = 0;
    while (c->pos < c->len && isdigit((unsigned char)c->s[c->pos])) {
        v = v * 10ULL + (uint64_t)(c->s[c->pos] - '0');
        c->pos++;
    }
    *out = v;
    return true;
}

static bool jskip_value(jcur_t *c, int depth)
{
    if (depth > 8) return false;
    jskip_ws(c);
    if (c->pos >= c->len) return false;
    const char ch = c->s[c->pos];
    if (ch == '"') {
        return jparse_string(c, NULL, 0);
    }
    if (ch == '{') {
        c->pos++;
        jskip_ws(c);
        if (c->pos < c->len && c->s[c->pos] == '}') {
            c->pos++;
            return true;
        }
        for (;;) {
            if (!jparse_string(c, NULL, 0)) return false;
            jskip_ws(c);
            if (c->pos >= c->len || c->s[c->pos] != ':') return false;
            c->pos++;
            if (!jskip_value(c, depth + 1)) return false;
            jskip_ws(c);
            if (c->pos >= c->len) return false;
            if (c->s[c->pos] == ',') {
                c->pos++;
                continue;
            }
            if (c->s[c->pos] == '}') {
                c->pos++;
                return true;
            }
            return false;
        }
    }
    if (ch == '[') {
        c->pos++;
        jskip_ws(c);
        if (c->pos < c->len && c->s[c->pos] == ']') {
            c->pos++;
            return true;
        }
        for (;;) {
            if (!jskip_value(c, depth + 1)) return false;
            jskip_ws(c);
            if (c->pos >= c->len) return false;
            if (c->s[c->pos] == ',') {
                c->pos++;
                continue;
            }
            if (c->s[c->pos] == ']') {
                c->pos++;
                return true;
            }
            return false;
        }
    }
    if (c->len - c->pos >= 4u && memcmp(c->s + c->pos, "true", 4u) == 0) {
        c->pos += 4u;
        return true;
    }
    if (c->len - c->pos >= 5u && memcmp(c->s + c->pos, "false", 5u) == 0) {
        c->pos += 5u;
        return true;
    }
    if (c->len - c->pos >= 4u && memcmp(c->s + c->pos, "null", 4u) == 0) {
        c->pos += 4u;
        return true;
    }
    if (ch == '-' || isdigit((unsigned char)ch)) {
        if (c->s[c->pos] == '-') c->pos++;
        if (c->pos >= c->len || !isdigit((unsigned char)c->s[c->pos])) return false;
        while (c->pos < c->len && isdigit((unsigned char)c->s[c->pos])) c->pos++;
        if (c->pos < c->len && c->s[c->pos] == '.') {
            c->pos++;
            if (c->pos >= c->len || !isdigit((unsigned char)c->s[c->pos])) return false;
            while (c->pos < c->len && isdigit((unsigned char)c->s[c->pos])) c->pos++;
        }
        if (c->pos < c->len && (c->s[c->pos] == 'e' || c->s[c->pos] == 'E')) {
            c->pos++;
            if (c->pos < c->len && (c->s[c->pos] == '+' || c->s[c->pos] == '-')) c->pos++;
            if (c->pos >= c->len || !isdigit((unsigned char)c->s[c->pos])) return false;
            while (c->pos < c->len && isdigit((unsigned char)c->s[c->pos])) c->pos++;
        }
        return true;
    }
    return false;
}

static bool parse_card_object(jcur_t *c, scrapbook_card_t *card)
{
    memset(card, 0, sizeof(*card));
    jskip_ws(c);
    if (c->pos >= c->len || c->s[c->pos] != '{') return false;
    c->pos++;
    jskip_ws(c);
    if (c->pos >= c->len || c->s[c->pos] == '}') {
        return false;
    }
    for (;;) {
        char key[24];
        if (!jparse_string(c, key, sizeof(key))) return false;
        jskip_ws(c);
        if (c->pos >= c->len || c->s[c->pos] != ':') return false;
        c->pos++;
        jskip_ws(c);

        if (strcmp(key, "id") == 0) {
            if (!jparse_string(c, card->id, sizeof(card->id))) return false;
        } else if (strcmp(key, "ts") == 0) {
            if (!jparse_u64(c, &card->ts)) return false;
        } else if (strcmp(key, "title") == 0) {
            if (!jparse_string(c, card->title, sizeof(card->title))) return false;
        } else if (strcmp(key, "note") == 0) {
            if (!jparse_string(c, card->note, sizeof(card->note))) return false;
        } else if (strcmp(key, "mood") == 0) {
            if (!jparse_string(c, card->mood, sizeof(card->mood))) return false;
        } else if (strcmp(key, "source") == 0) {
            if (!jparse_string(c, card->source, sizeof(card->source))) return false;
        } else if (strcmp(key, "bytes") == 0) {
            uint64_t b = 0;
            if (!jparse_u64(c, &b)) return false;
            card->bytes = (uint32_t)b;
        } else if (strcmp(key, "file") == 0) {
            if (!jparse_string(c, card->file, sizeof(card->file))) return false;
        } else {
            if (!jskip_value(c, 0)) return false;
        }

        jskip_ws(c);
        if (c->pos >= c->len) return false;
        if (c->s[c->pos] == ',') {
            c->pos++;
            continue;
        }
        if (c->s[c->pos] == '}') {
            c->pos++;
            break;
        }
        return false;
    }

    if (!scrapbook_id_is_valid(card->id)) return false;
    if (card->source[0] == '\0') {
        snprintf(card->source, sizeof(card->source), "screen");
    }
    if (card->mood[0] == '\0') {
        snprintf(card->mood, sizeof(card->mood), "neutral");
    }
    snprintf(card->file, sizeof(card->file), "%s.jpg", card->id);
    return true;
}

static esp_err_t parse_index_json_locked(const char *json, size_t len, bool is_sd)
{
    jcur_t c = { .s = json, .len = len, .pos = 0 };
    jskip_ws(&c);
    if (c.pos >= c.len || c.s[c.pos] != '{') return ESP_ERR_INVALID_RESPONSE;
    c.pos++;
    jskip_ws(&c);
    if (c.pos >= c.len || c.s[c.pos] == '}') return ESP_ERR_INVALID_RESPONSE;

    const int cap = backend_max_cards(is_sd);
    int parsed_count = 0;
    uint32_t parsed_seq = 0;
    bool saw_cards = false;

    scrapbook_card_t *tmp = psram_malloc((size_t)SCRAPBOOK_SD_MAX_CARDS * sizeof(scrapbook_card_t));
    if (tmp == NULL) return ESP_ERR_NO_MEM;

    for (;;) {
        char key[24];
        if (!jparse_string(&c, key, sizeof(key))) {
            free(tmp);
            return ESP_ERR_INVALID_RESPONSE;
        }
        jskip_ws(&c);
        if (c.pos >= c.len || c.s[c.pos] != ':') {
            free(tmp);
            return ESP_ERR_INVALID_RESPONSE;
        }
        c.pos++;
        jskip_ws(&c);

        if (strcmp(key, "seq") == 0) {
            uint64_t sq = 0;
            if (!jparse_u64(&c, &sq)) {
                free(tmp);
                return ESP_ERR_INVALID_RESPONSE;
            }
            parsed_seq = (uint32_t)sq;
        } else if (strcmp(key, "cards") == 0) {
            if (saw_cards || c.pos >= c.len || c.s[c.pos] != '[') {
                free(tmp);
                return ESP_ERR_INVALID_RESPONSE;
            }
            c.pos++;
            saw_cards = true;
            jskip_ws(&c);
            if (c.pos < c.len && c.s[c.pos] == ']') {
                c.pos++;
            } else {
                for (;;) {
                    scrapbook_card_t card;
                    if (!parse_card_object(&c, &card)) {
                        free(tmp);
                        return ESP_ERR_INVALID_RESPONSE;
                    }
                    if (parsed_count < cap) {
                        char fpath[80];
                        if (!build_card_path(is_sd, card.id, fpath, sizeof(fpath))) {
                            free(tmp);
                            return ESP_ERR_INVALID_RESPONSE;
                        }
                        struct stat st;
                        errno = 0;
                        if (stat(fpath, &st) != 0) {
                            if (errno == ENOENT) {
                                /* Genuinely missing photo: skip entry explicitly. */
                                ESP_LOGW(TAG, "scrapbook card %s missing (%s); skipping",
                                         card.id, fpath);
                            } else {
                                /* Fail closed on non-ENOENT storage errors (R2-M28-H1). */
                                ESP_LOGE(TAG, "stat(%s) failed (errno=%d); failing closed",
                                         fpath, errno);
                                free(tmp);
                                return ESP_FAIL;
                            }
                        } else if (st.st_size > 0 &&
                                   (size_t)st.st_size <= SCRAPBOOK_SD_MAX_JPEG_BYTES) {
                            card.bytes = (uint32_t)st.st_size;
                            tmp[parsed_count++] = card;
                        } else {
                            /* Zero-length or oversized dead file: skip entry explicitly. */
                            ESP_LOGW(TAG, "scrapbook card %s invalid size (%ld B); skipping",
                                     card.id, (long)st.st_size);
                        }
                    }
                    jskip_ws(&c);
                    if (c.pos >= c.len) {
                        free(tmp);
                        return ESP_ERR_INVALID_RESPONSE;
                    }
                    if (c.s[c.pos] == ']') {
                        c.pos++;
                        break;
                    }
                    if (c.s[c.pos] != ',') {
                        free(tmp);
                        return ESP_ERR_INVALID_RESPONSE;
                    }
                    c.pos++;
                }
            }
        } else {
            if (!jskip_value(&c, 0)) {
                free(tmp);
                return ESP_ERR_INVALID_RESPONSE;
            }
        }

        jskip_ws(&c);
        if (c.pos >= c.len) {
            free(tmp);
            return ESP_ERR_INVALID_RESPONSE;
        }
        if (c.s[c.pos] == '}') {
            c.pos++;
            break;
        }
        if (c.s[c.pos] != ',') {
            free(tmp);
            return ESP_ERR_INVALID_RESPONSE;
        }
        c.pos++;
    }

    /* Require exact EOF after closing '}' (reject truncated/trailing garbage, R2-M28-L1). */
    jskip_ws(&c);
    if (c.pos != c.len || !saw_cards) {
        free(tmp);
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (!ensure_cards_locked()) {
        free(tmp);
        return ESP_ERR_NO_MEM;
    }
    memcpy(s_cards, tmp, (size_t)parsed_count * sizeof(scrapbook_card_t));
    s_count = parsed_count;
    s_seq = parsed_seq;
    free(tmp);
    return ESP_OK;
}

/* Distinguish missing index (ESP_ERR_NOT_FOUND) from I/O, OOM, or corrupt JSON (M28-H4, R2-M28-H1). */
static esp_err_t load_index_file_locked(bool is_sd, const char *fname)
{
    char path[80];
    if (!build_named_path(is_sd, fname, path, sizeof(path))) return ESP_ERR_INVALID_ARG;
    struct stat st;
    errno = 0;
    if (stat(path, &st) != 0) {
        return (errno == ENOENT) ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }
    if (st.st_size <= 0 || (size_t)st.st_size > MAX_INDEX_JSON_BYTES) {
        return ESP_ERR_INVALID_SIZE;
    }
    const size_t sz = (size_t)st.st_size;
    char *buf = psram_malloc(sz + 1u);
    if (buf == NULL) return ESP_ERR_NO_MEM;
    errno = 0;
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        const int err_no = errno;
        free(buf);
        return (err_no == ENOENT) ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }
    const size_t got = fread(buf, 1, sz, f);
    fclose(f);
    if (got != sz) {
        free(buf);
        return ESP_FAIL;
    }
    buf[sz] = '\0';
    const esp_err_t perr = parse_index_json_locked(buf, sz, is_sd);
    free(buf);
    return perr;
}

static esp_err_t save_index_locked(bool is_sd)
{
    if (!ensure_cards_locked()) return ESP_ERR_NO_MEM;
    /* Match MAX_INDEX_JSON_BYTES (32 KB PSRAM) so 32 escaped SD cards never overflow (M28-M4). */
    const size_t cap = MAX_INDEX_JSON_BYTES;
    char *buf = psram_malloc(cap);
    if (buf == NULL) return ESP_ERR_NO_MEM;

    size_t w = 0;
    int n = snprintf(buf, cap, "{\"version\":1,\"seq\":%" PRIu32 ",\"cards\":[", s_seq);
    if (n <= 0 || (size_t)n >= cap) {
        free(buf);
        return ESP_ERR_NO_MEM;
    }
    w = (size_t)n;

    char e_id[64];
    char e_title[112];
    char e_note[224];
    char e_mood[64];
    char e_src[40];
    char e_file[72];

    for (int i = 0; i < s_count; i++) {
        const scrapbook_card_t *c = &s_cards[i];
        face_proto_json_escape(e_id, sizeof(e_id), c->id);
        face_proto_json_escape(e_title, sizeof(e_title), c->title);
        face_proto_json_escape(e_note, sizeof(e_note), c->note);
        face_proto_json_escape(e_mood, sizeof(e_mood), c->mood);
        face_proto_json_escape(e_src, sizeof(e_src), c->source);
        face_proto_json_escape(e_file, sizeof(e_file), c->file);

        n = snprintf(buf + w, cap - w,
                     "%s{\"id\":\"%s\",\"ts\":%" PRIu64 ",\"title\":\"%s\","
                     "\"note\":\"%s\",\"mood\":\"%s\",\"source\":\"%s\","
                     "\"bytes\":%" PRIu32 ",\"file\":\"%s\"}",
                     (i == 0) ? "" : ",",
                     e_id, c->ts, e_title, e_note, e_mood, e_src, c->bytes, e_file);
        if (n <= 0 || w + (size_t)n + 4u >= cap) {
            free(buf);
            return ESP_ERR_NO_MEM;
        }
        w += (size_t)n;
    }

    memcpy(buf + w, "]}\n", 4u);
    w += 3u;

    char final_path[80];
    if (!build_named_path(is_sd, "index.json", final_path, sizeof(final_path))) {
        free(buf);
        return ESP_ERR_INVALID_ARG;
    }
    const esp_err_t err = atomic_write_file(is_sd, "index.tmp", "index.bak",
                                            final_path, (const uint8_t *)buf, w);
    free(buf);
    return err;
}

static void viewer_invalidate_cache_locked(void)
{
    s_view_cached_id[0] = '\0';
}

static bool id_exists_locked(const char *id);

static void orphan_queue_add_locked(bool is_sd, uint32_t sd_gen, const char *id)
{
    if (!scrapbook_id_is_valid(id)) return;
    for (int i = 0; i < s_orphan_count; i++) {
        if (s_orphans[i].is_sd == is_sd &&
            (!is_sd || s_orphans[i].sd_gen == sd_gen) &&
            strcmp(s_orphans[i].id, id) == 0) {
            return;
        }
    }
    if (s_orphan_count >= SCRAPBOOK_MAX_ORPHANS) {
        memmove(&s_orphans[0], &s_orphans[1],
                (size_t)(SCRAPBOOK_MAX_ORPHANS - 1) * sizeof(scrapbook_orphan_t));
        s_orphan_count = SCRAPBOOK_MAX_ORPHANS - 1;
    }
    scrapbook_orphan_t *slot = &s_orphans[s_orphan_count++];
    slot->is_sd = is_sd;
    slot->sd_gen = sd_gen;
    snprintf(slot->id, sizeof(slot->id), "%s", id);
}

/* Bounded retry sweep of previously failed rollback/eviction unlinks (R2-M28-M8). */
static void orphan_sweep_locked(bool cur_sd, uint32_t cur_sd_gen)
{
    if (!s_backend_loaded || s_orphan_count <= 0) return;

    int attempts = 0;
    int i = 0;
    while (i < s_orphan_count) {
        const scrapbook_orphan_t *o = &s_orphans[i];
        /* Drop entries belonging to an older superseded SD mount generation. */
        if (o->is_sd && o->sd_gen != cur_sd_gen) {
            if (i + 1 < s_orphan_count) {
                memmove(&s_orphans[i], &s_orphans[i + 1],
                        (size_t)(s_orphan_count - i - 1) * sizeof(scrapbook_orphan_t));
            }
            s_orphan_count--;
            continue;
        }
        if (o->is_sd != cur_sd) {
            i++;
            continue;
        }
        /* Never delete a file that is currently referenced by the committed index. */
        if (id_exists_locked(o->id)) {
            if (i + 1 < s_orphan_count) {
                memmove(&s_orphans[i], &s_orphans[i + 1],
                        (size_t)(s_orphan_count - i - 1) * sizeof(scrapbook_orphan_t));
            }
            s_orphan_count--;
            continue;
        }
        if (attempts >= SCRAPBOOK_ORPHAN_SWEEP_BUDGET) {
            break;
        }
        attempts++;
        char path[80];
        bool done = true;
        if (build_card_path(cur_sd, o->id, path, sizeof(path))) {
            errno = 0;
            if (unlink(path) == 0) {
                ESP_LOGI(TAG, "reaped orphaned scrapbook JPEG %s", path);
            } else if (errno != ENOENT) {
                ESP_LOGW(TAG, "orphan retry unlink(%s) failed: errno=%d", path, errno);
                done = false;
            }
        }
        if (done) {
            if (i + 1 < s_orphan_count) {
                memmove(&s_orphans[i], &s_orphans[i + 1],
                        (size_t)(s_orphan_count - i - 1) * sizeof(scrapbook_orphan_t));
            }
            s_orphan_count--;
        } else {
            i++;
        }
    }
}

/* Bounded one-pass scan on fresh backend load to reap stray unindexed sb_*.jpg / card.tmp
 * left behind by power cuts or prior unlink failures (R2-M28-M8). */
static void orphan_scan_dir_locked(bool is_sd, uint32_t sd_gen)
{
    if (!s_backend_loaded) return;
    const char *dir_path = is_sd ? SD_DIR_PATH : "/storage";
    DIR *dir = opendir(dir_path);
    if (dir == NULL) return;

    char cand_paths[SCRAPBOOK_ORPHAN_SWEEP_BUDGET][80];
    char cand_ids[SCRAPBOOK_ORPHAN_SWEEP_BUDGET][28];
    bool cand_is_card[SCRAPBOOK_ORPHAN_SWEEP_BUDGET];
    int cand_count = 0;

    struct dirent *ent;
    while (cand_count < SCRAPBOOK_ORPHAN_SWEEP_BUDGET && (ent = readdir(dir)) != NULL) {
        const char *name = ent->d_name;
        if (!is_sd) {
            if (name[0] == '/') name++;
            if (strncmp(name, "scrapbook/", 10u) != 0) continue;
            name += 10u;
        }
        if (strcmp(name, "card.tmp") == 0) {
            if (build_named_path(is_sd, "card.tmp", cand_paths[cand_count], sizeof(cand_paths[0]))) {
                cand_ids[cand_count][0] = '\0';
                cand_is_card[cand_count] = false;
                cand_count++;
            }
            continue;
        }
        if (strncmp(name, "sb_", 3u) != 0) continue;
        const size_t nlen = strlen(name);
        if (nlen <= 7u || strcmp(name + nlen - 4u, ".jpg") != 0) continue;
        const size_t id_len = nlen - 4u;
        if (id_len >= 28u) continue;
        char id[28];
        memcpy(id, name, id_len);
        id[id_len] = '\0';
        if (!scrapbook_id_is_valid(id) || id_exists_locked(id)) continue;

        if (!build_card_path(is_sd, id, cand_paths[cand_count], sizeof(cand_paths[0]))) continue;
        snprintf(cand_ids[cand_count], sizeof(cand_ids[0]), "%s", id);
        cand_is_card[cand_count] = true;
        cand_count++;
    }
    closedir(dir);

    /* Unlink strictly AFTER closing the directory handle to avoid FS iterator invalidation. */
    for (int i = 0; i < cand_count; i++) {
        errno = 0;
        if (unlink(cand_paths[i]) == 0) {
            ESP_LOGI(TAG, "orphan scan reaped unindexed scrapbook file %s", cand_paths[i]);
        } else if (errno != ENOENT) {
            ESP_LOGW(TAG, "orphan scan unlink(%s) failed: errno=%d", cand_paths[i], errno);
            if (cand_is_card[i]) {
                orphan_queue_add_locked(is_sd, sd_gen, cand_ids[i]);
            }
        }
    }
}

/* Caller holds s_lock AND sd_op_lock(&sd_gen) (M28-H4, M28-H5, R2-M28-H1). */
static esp_err_t sync_backend_locked(bool use_sd, uint32_t sd_gen)
{
    if (!ensure_cards_locked()) {
        return ESP_ERR_NO_MEM;
    }
    if (s_backend_loaded && use_sd == s_active_is_sd &&
        (!use_sd || sd_gen == s_active_sd_gen)) {
        return ESP_OK;
    }
    const esp_err_t derr = ensure_backend_dir_locked(use_sd);
    if (derr != ESP_OK) {
        s_backend_loaded = false;
        return derr;
    }
    s_count = 0;
    s_seq = 0;
    s_active_is_sd = use_sd;
    s_active_sd_gen = sd_gen;
    s_backend_loaded = false;
    viewer_invalidate_cache_locked();

    const esp_err_t e1 = load_index_file_locked(use_sd, "index.json");
    if (e1 == ESP_OK) {
        s_backend_loaded = true;
    } else if (e1 == ESP_ERR_NOT_FOUND ||
               e1 == ESP_ERR_INVALID_RESPONSE ||
               e1 == ESP_ERR_INVALID_SIZE) {
        const esp_err_t e2 = load_index_file_locked(use_sd, "index.bak");
        if (e2 == ESP_OK) {
            s_backend_loaded = true;
        } else if (e1 == ESP_ERR_NOT_FOUND && e2 == ESP_ERR_NOT_FOUND) {
            /* Truly empty backend: neither primary nor backup index exists. */
            s_count = 0;
            s_seq = 0;
            s_backend_loaded = true;
        } else {
            /* Fail closed on I/O, OOM, or corrupt index so mutations never wipe cards. */
            s_count = 0;
            s_backend_loaded = false;
            const esp_err_t ferr = (e1 != ESP_ERR_NOT_FOUND) ? e1 : e2;
            ESP_LOGE(TAG, "scrapbook index load failed on %s (%s); failing closed",
                     use_sd ? SD_DIR_PATH : SPIFFS_DIR_PATH, esp_err_to_name(ferr));
            return ferr;
        }
    } else {
        /* Transient I/O (ESP_FAIL) or OOM on primary index: fail closed immediately
         * without silently downgrading to an older index.bak (R2-M28-H1). */
        s_count = 0;
        s_backend_loaded = false;
        ESP_LOGE(TAG, "scrapbook primary index I/O failure on %s (%s); failing closed",
                 use_sd ? SD_DIR_PATH : SPIFFS_DIR_PATH, esp_err_to_name(e1));
        return e1;
    }

    orphan_sweep_locked(use_sd, sd_gen);
    orphan_scan_dir_locked(use_sd, sd_gen);
    ESP_LOGI(TAG, "scrapbook ready on %s (%d/%d cards, sd_gen=%lu)",
             use_sd ? SD_DIR_PATH : SPIFFS_DIR_PATH,
             s_count, backend_max_cards(use_sd), (unsigned long)sd_gen);
    return ESP_OK;
}

/* =========================================================================
 * SPIFFS Compact Transcode (HW JPEG Decode -> Downscale -> HW JPEG Encode)
 * Ensures screenshots / camera photos > 40 KB fit cleanly into SPIFFS <= 40 KB
 * with 0 KB PSRAM leak.
 * ========================================================================= */

static esp_err_t transcode_jpeg_for_spiffs(const uint8_t *src, size_t src_len,
                                           uint8_t **out_buf, size_t *out_len)
{
    *out_buf = NULL;
    *out_len = 0;

    jpeg_decode_picture_info_t info = { 0 };
    esp_err_t err = jpeg_decoder_get_info(src, (uint32_t)src_len, &info);
    if (err != ESP_OK || info.width == 0 || info.height == 0 ||
        info.width > MAX_DECODE_DIM_W || info.height > MAX_DECODE_DIM_H) {
        return ESP_ERR_INVALID_SIZE;
    }

    const int sw = (int)info.width;
    const int sh = (int)info.height;
    int mcux = 16;
    if (info.sample_method == JPEG_DOWN_SAMPLING_YUV444 ||
        info.sample_method == JPEG_DOWN_SAMPLING_GRAY) {
        mcux = 8;
    }
    const int stride_px = align_up(sw, mcux);
    const size_t dec_out_req = (size_t)align_up(sw, 16) * (size_t)align_up(sh, 16) * sizeof(uint16_t);
    if (dec_out_req > MAX_DECODED_RGB_BYTES) {
        return ESP_ERR_INVALID_SIZE;
    }

    /* Compute 16-aligned compact dimensions <= 512x304 preserving aspect ratio. */
    int tw = sw;
    int th = sh;
    if (tw > 512 || th > 304) {
        if ((int64_t)sw * 304 >= (int64_t)512 * sh) {
            tw = 512;
            th = (int)(((int64_t)sh * 512 + sw / 2) / sw);
        } else {
            th = 304;
            tw = (int)(((int64_t)sw * 304 + sh / 2) / sh);
        }
    }
    tw = (tw / 16) * 16;
    th = (th / 16) * 16;
    if (tw < 64) tw = 64;
    if (th < 64) th = 64;

    jpeg_decoder_handle_t jdec = NULL;
    jpeg_encoder_handle_t jenc = NULL;
    uint8_t *dec_in = NULL;
    uint16_t *dec_out = NULL;
    uint16_t *scaled = NULL;
    uint8_t *enc_out = NULL;
    size_t dec_in_cap = 0;
    size_t dec_out_cap = 0;
    size_t enc_out_cap = 0;

    const jpeg_decode_engine_cfg_t dcfg = { .intr_priority = 0, .timeout_ms = 200 };
    err = jpeg_new_decoder_engine(&dcfg, &jdec);
    if (err != ESP_OK) goto cleanup;

    const jpeg_decode_memory_alloc_cfg_t in_cfg = { .buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER };
    const jpeg_decode_memory_alloc_cfg_t out_cfg = { .buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER };
    dec_in = jpeg_alloc_decoder_mem(src_len, &in_cfg, &dec_in_cap);
    dec_out = jpeg_alloc_decoder_mem(dec_out_req, &out_cfg, &dec_out_cap);
    if (dec_in == NULL || dec_out == NULL) {
        err = ESP_ERR_NO_MEM;
        goto cleanup;
    }

    memcpy(dec_in, src, src_len);
    const jpeg_decode_cfg_t dec_proc = {
        .output_format = JPEG_DECODE_OUT_FORMAT_RGB565,
        .rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,
        .conv_std = JPEG_YUV_RGB_CONV_STD_BT601,
    };
    uint32_t dec_bytes = 0;
    err = jpeg_decoder_process(jdec, &dec_proc, dec_in, (uint32_t)src_len,
                               (uint8_t *)dec_out, (uint32_t)dec_out_cap, &dec_bytes);
    if (err != ESP_OK) goto cleanup;

    /* Release decoder input & engine before allocating encoder buffers. */
    heap_caps_free(dec_in);
    dec_in = NULL;
    (void)jpeg_del_decoder_engine(jdec);
    jdec = NULL;

    const size_t scaled_bytes = (size_t)tw * (size_t)th * sizeof(uint16_t);
    scaled = heap_caps_aligned_alloc(64, align_up((int)scaled_bytes, 64),
                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (scaled == NULL) {
        err = ESP_ERR_NO_MEM;
        goto cleanup;
    }

    /* Fast fixed-point downscale into packed RGB565. */
    const uint32_t x_step = (uint32_t)(((uint64_t)sw << 16) / (uint32_t)tw);
    const uint32_t y_step = (uint32_t)(((uint64_t)sh << 16) / (uint32_t)th);
    uint32_t sy_fp = 0;
    for (int y = 0; y < th; y++) {
        int sy = (int)(sy_fp >> 16);
        if (sy >= sh) sy = sh - 1;
        const uint16_t *srow = dec_out + (size_t)sy * (size_t)stride_px;
        uint16_t *drow = scaled + (size_t)y * (size_t)tw;
        uint32_t sx_fp = 0;
        for (int x = 0; x < tw; x++) {
            int sx = (int)(sx_fp >> 16);
            if (sx >= sw) sx = sw - 1;
            drow[x] = srow[sx];
            sx_fp += x_step;
        }
        sy_fp += y_step;
    }

    heap_caps_free(dec_out);
    dec_out = NULL;

    const jpeg_encode_engine_cfg_t ecfg = { .intr_priority = 0, .timeout_ms = 200 };
    err = jpeg_new_encoder_engine(&ecfg, &jenc);
    if (err != ESP_OK) goto cleanup;

    const jpeg_encode_memory_alloc_cfg_t eout_cfg = {
        .buffer_direction = JPEG_ENC_ALLOC_OUTPUT_BUFFER,
    };
    enc_out = jpeg_alloc_encoder_mem(scaled_bytes, &eout_cfg, &enc_out_cap);
    if (enc_out == NULL) {
        err = ESP_ERR_NO_MEM;
        goto cleanup;
    }

    static const uint32_t qualities[3] = { 70u, 52u, 38u };
    uint32_t produced = 0;
    bool fit = false;
    for (int qi = 0; qi < 3; qi++) {
        const jpeg_encode_cfg_t eproc = {
            .width = (uint32_t)tw,
            .height = (uint32_t)th,
            .src_type = JPEG_ENCODE_IN_FORMAT_RGB565,
            .sub_sample = JPEG_DOWN_SAMPLING_YUV422,
            .image_quality = qualities[qi],
        };
        produced = 0;
        err = jpeg_encoder_process(jenc, &eproc, (const uint8_t *)scaled, (uint32_t)scaled_bytes,
                                   enc_out, (uint32_t)enc_out_cap, &produced);
        if (err == ESP_OK && produced > 0u && produced <= SCRAPBOOK_SPIFFS_MAX_JPEG_BYTES) {
            fit = true;
            break;
        }
    }

    if (!fit) {
        err = ESP_ERR_INVALID_SIZE;
        goto cleanup;
    }

    uint8_t *compact = psram_malloc(produced);
    if (compact == NULL) {
        err = ESP_ERR_NO_MEM;
        goto cleanup;
    }
    memcpy(compact, enc_out, produced);
    *out_buf = compact;
    *out_len = produced;
    err = ESP_OK;

cleanup:
    if (enc_out != NULL) heap_caps_free(enc_out);
    if (jenc != NULL) (void)jpeg_del_encoder_engine(jenc);
    if (scaled != NULL) heap_caps_free(scaled);
    if (dec_out != NULL) heap_caps_free(dec_out);
    if (dec_in != NULL) heap_caps_free(dec_in);
    if (jdec != NULL) (void)jpeg_del_decoder_engine(jdec);
    return err;
}

/* =========================================================================
 * Public Storage API
 * ========================================================================= */

esp_err_t scrapbook_init(void)
{
    if (!ensure_lock()) return ESP_ERR_NO_MEM;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_inited = true;
    uint32_t sd_gen = 0u;
    const bool use_sd = sd_op_lock(&sd_gen);
    const esp_err_t err = sync_backend_locked(use_sd, sd_gen);
    sd_op_unlock();
    xSemaphoreGive(s_lock);
    return err;
}

static bool id_exists_locked(const char *id)
{
    if (s_cards == NULL) return false;
    for (int i = 0; i < s_count; i++) {
        if (strcmp(s_cards[i].id, id) == 0) return true;
    }
    return false;
}

static void generate_card_id_locked(uint64_t ts, char *id_out, size_t cap)
{
    /* Keep epoch <= 10 digits and seq in 0..99 so "sb_<epoch>_<seq>" is <= 16 chars
     * and SPIFFS path "/scrapbook/<id>.jpg" stays strictly <= 31 bytes! */
    const uint64_t epoch10 = (ts > 9999999999ULL) ? (ts % 10000000000ULL) : ts;
    for (int tries = 0; tries < 100; tries++) {
        s_seq = (s_seq + 1u) % 100u;
        snprintf(id_out, cap, "sb_%" PRIu64 "_%02" PRIu32, epoch10, s_seq);
        if (!id_exists_locked(id_out)) {
            return;
        }
    }
    snprintf(id_out, cap, "sb_%" PRIu64 "_00", epoch10);
}

esp_err_t scrapbook_pin(const char *title, const char *note,
                        const char *mood, const char *source,
                        const uint8_t *jpeg, size_t jpeg_len,
                        char *id_out, size_t id_cap)
{
    if (jpeg == NULL || jpeg_len < 4u || jpeg_len > MAX_INPUT_JPEG_BYTES) {
        return ESP_ERR_INVALID_SIZE;
    }
    if (jpeg[0] != 0xFFu || jpeg[1] != 0xD8u) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!ensure_lock()) return ESP_ERR_NO_MEM;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_inited = true;
    uint32_t orig_sd_gen = 0u;
    const bool orig_is_sd = sd_op_lock(&orig_sd_gen);
    esp_err_t err = sync_backend_locked(orig_is_sd, orig_sd_gen);
    sd_op_unlock();
    if (err != ESP_OK) {
        xSemaphoreGive(s_lock);
        return err;
    }
    const size_t max_bytes = orig_is_sd ? SCRAPBOOK_SD_MAX_JPEG_BYTES : SCRAPBOOK_SPIFFS_MAX_JPEG_BYTES;
    xSemaphoreGive(s_lock);

    /* Transcode oversized JPEGs for SPIFFS OUTSIDE s_lock/sd_op_lock so readers/UI never block. */
    uint8_t *owned_jpeg = NULL;
    const uint8_t *store_ptr = jpeg;
    size_t store_len = jpeg_len;

    if (store_len > max_bytes) {
        if (orig_is_sd) {
            return ESP_ERR_INVALID_SIZE;
        }
        err = transcode_jpeg_for_spiffs(jpeg, jpeg_len, &owned_jpeg, &store_len);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "SPIFFS transcode failed for %u B JPEG: %s",
                     (unsigned)jpeg_len, esp_err_to_name(err));
            return err;
        }
        store_ptr = owned_jpeg;
        ESP_LOGI(TAG, "transcoded %u B -> %u B JPEG for SPIFFS scrapbook",
                 (unsigned)jpeg_len, (unsigned)store_len);
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t cur_sd_gen = 0u;
    const bool cur_use_sd = sd_op_lock(&cur_sd_gen);
    /* Abort if SD mounted, unmounted, or swapped mid-pin so backends never silently drift (R2-M28-H2). */
    if (cur_use_sd != orig_is_sd || cur_sd_gen != orig_sd_gen) {
        sd_op_unlock();
        xSemaphoreGive(s_lock);
        free(owned_jpeg);
        ESP_LOGW(TAG, "scrapbook_pin aborted: storage backend changed mid-pin (sd %d->%d, gen %lu->%lu)",
                 (int)orig_is_sd, (int)cur_use_sd,
                 (unsigned long)orig_sd_gen, (unsigned long)cur_sd_gen);
        return ESP_ERR_INVALID_STATE;
    }
    err = sync_backend_locked(cur_use_sd, cur_sd_gen);
    if (err != ESP_OK) {
        sd_op_unlock();
        xSemaphoreGive(s_lock);
        free(owned_jpeg);
        return err;
    }
    const bool cur_sd = s_active_is_sd;
    if (!cur_sd && store_len > SCRAPBOOK_SPIFFS_MAX_JPEG_BYTES) {
        sd_op_unlock();
        xSemaphoreGive(s_lock);
        free(owned_jpeg);
        return ESP_ERR_INVALID_SIZE;
    }

    const time_t now = time(NULL);
    const uint64_t ts = (now > 1000000000LL)
                            ? (uint64_t)now
                            : (uint64_t)(esp_timer_get_time() / 1000000LL);

    const uint32_t prev_seq = s_seq;
    scrapbook_card_t card;
    memset(&card, 0, sizeof(card));
    generate_card_id_locked(ts, card.id, sizeof(card.id));
    card.ts = ts;
    snprintf(card.title, sizeof(card.title), "%s",
             (title != NULL && title[0] != '\0') ? title : "Pinned Moment");
    snprintf(card.note, sizeof(card.note), "%s", (note != NULL) ? note : "");
    snprintf(card.mood, sizeof(card.mood), "%s",
             (mood != NULL && mood[0] != '\0') ? mood : "neutral");
    if (source != NULL && strcasecmp(source, "camera") == 0) {
        snprintf(card.source, sizeof(card.source), "camera");
    } else {
        snprintf(card.source, sizeof(card.source), "screen");
    }
    card.bytes = (uint32_t)store_len;
    snprintf(card.file, sizeof(card.file), "%s.jpg", card.id);

    char card_path[80];
    if (!build_card_path(cur_sd, card.id, card_path, sizeof(card_path))) {
        s_seq = prev_seq;
        sd_op_unlock();
        xSemaphoreGive(s_lock);
        free(owned_jpeg);
        return ESP_ERR_INVALID_ARG;
    }

    /* Stage new JPEG FIRST without unlinking any existing card (M28-H3). */
    err = atomic_write_file(cur_sd, "card.tmp", NULL, card_path, store_ptr, store_len);
    free(owned_jpeg);
    owned_jpeg = NULL;
    if (err != ESP_OK) {
        s_seq = prev_seq;
        sd_op_unlock();
        xSemaphoreGive(s_lock);
        ESP_LOGE(TAG, "failed writing scrapbook JPEG %s", card_path);
        return err;
    }

    /* Snapshot previous card array on PSRAM so we can roll back losslessly if
     * index.json commit fails, and ONLY unlink evicted JPEGs AFTER commit (M28-H3). */
    const int cur_max = backend_max_cards(cur_sd);
    const int prev_count = s_count;
    scrapbook_card_t *prev_cards = psram_malloc((size_t)SCRAPBOOK_SD_MAX_CARDS * sizeof(scrapbook_card_t));
    if (prev_cards == NULL) {
        errno = 0;
        if (unlink(card_path) != 0 && errno != ENOENT) {
            ESP_LOGW(TAG, "rollback unlink(%s) failed: errno=%d; queued for orphan retry",
                     card_path, errno);
            orphan_queue_add_locked(cur_sd, cur_sd_gen, card.id);
        }
        s_seq = prev_seq;
        sd_op_unlock();
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }
    if (prev_count > 0) {
        memcpy(prev_cards, s_cards, (size_t)prev_count * sizeof(scrapbook_card_t));
    }

    /* Compute new ordered list (newest at index 0, capped at cur_max). */
    const int keep_old = (prev_count >= cur_max) ? (cur_max - 1) : prev_count;
    if (keep_old > 0) {
        memmove(&s_cards[1], &s_cards[0], (size_t)keep_old * sizeof(scrapbook_card_t));
    }
    s_cards[0] = card;
    s_count = keep_old + 1;

    err = save_index_locked(cur_sd);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "index.json save failed after pin: %s; rolling back", esp_err_to_name(err));
        errno = 0;
        if (unlink(card_path) != 0 && errno != ENOENT) {
            ESP_LOGW(TAG, "rollback unlink(%s) failed: errno=%d; queued for orphan retry",
                     card_path, errno);
            orphan_queue_add_locked(cur_sd, cur_sd_gen, card.id);
        }
        if (prev_count > 0) {
            memcpy(s_cards, prev_cards, (size_t)prev_count * sizeof(scrapbook_card_t));
        }
        s_count = prev_count;
        s_seq = prev_seq;
        free(prev_cards);
        sd_op_unlock();
        xSemaphoreGive(s_lock);
        return err;
    }

    /* Index is safely committed: prune evicted oldest JPEGs and retry any prior orphans (R2-M28-M8). */
    for (int i = keep_old; i < prev_count; i++) {
        char old_path[80];
        if (build_card_path(cur_sd, prev_cards[i].id, old_path, sizeof(old_path))) {
            errno = 0;
            if (unlink(old_path) != 0 && errno != ENOENT) {
                ESP_LOGW(TAG, "evict unlink(%s) failed: errno=%d; queued for orphan retry",
                         old_path, errno);
                orphan_queue_add_locked(cur_sd, cur_sd_gen, prev_cards[i].id);
            }
        }
        if (strcmp(s_view_cached_id, prev_cards[i].id) == 0) {
            viewer_invalidate_cache_locked();
        }
    }
    free(prev_cards);
    orphan_sweep_locked(cur_sd, cur_sd_gen);

    if (id_out != NULL && id_cap > 0u) {
        snprintf(id_out, id_cap, "%s", card.id);
    }
    ESP_LOGI(TAG, "pinned %s (%u B, %s, %d/%d on %s)",
             card.id, (unsigned)card.bytes, card.source,
             s_count, cur_max, cur_sd ? "sd" : "spiffs");
    sd_op_unlock();
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t scrapbook_delete(const char *id)
{
    if (!scrapbook_id_is_valid(id)) return ESP_ERR_INVALID_ARG;
    if (!ensure_lock()) return ESP_ERR_NO_MEM;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t sd_gen = 0u;
    const bool use_sd = sd_op_lock(&sd_gen);
    esp_err_t err = sync_backend_locked(use_sd, sd_gen);
    if (err != ESP_OK) {
        sd_op_unlock();
        xSemaphoreGive(s_lock);
        return err;
    }
    int found = -1;
    for (int i = 0; i < s_count; i++) {
        if (strcmp(s_cards[i].id, id) == 0) {
            found = i;
            break;
        }
    }
    if (found < 0) {
        sd_op_unlock();
        xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_FOUND;
    }

    char path[80];
    if (!build_card_path(s_active_is_sd, id, path, sizeof(path))) {
        sd_op_unlock();
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_ARG;
    }
    /* Check unlink errors explicitly (ENOENT is ok; preserve metadata on real failure, M28-M5). */
    if (unlink(path) != 0 && errno != ENOENT) {
        ESP_LOGE(TAG, "unlink(%s) failed: errno=%d", path, errno);
        sd_op_unlock();
        xSemaphoreGive(s_lock);
        return ESP_FAIL;
    }
    if (strcmp(s_view_cached_id, id) == 0) {
        viewer_invalidate_cache_locked();
    }
    if (found + 1 < s_count) {
        memmove(&s_cards[found], &s_cards[found + 1],
                (size_t)(s_count - found - 1) * sizeof(scrapbook_card_t));
    }
    s_count--;
    err = save_index_locked(s_active_is_sd);
    if (err == ESP_OK) {
        orphan_sweep_locked(s_active_is_sd, sd_gen);
    }
    sd_op_unlock();
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t scrapbook_clear_all(void)
{
    if (!ensure_lock()) return ESP_ERR_NO_MEM;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t sd_gen = 0u;
    const bool use_sd = sd_op_lock(&sd_gen);
    esp_err_t err = sync_backend_locked(use_sd, sd_gen);
    if (err != ESP_OK) {
        sd_op_unlock();
        xSemaphoreGive(s_lock);
        return err;
    }
    /* Preserve any card whose JPEG failed to unlink so storage isn't silently orphaned (M28-M5). */
    int kept = 0;
    esp_err_t unlink_err = ESP_OK;
    for (int i = 0; i < s_count; i++) {
        char path[80];
        bool removed = false;
        if (build_card_path(s_active_is_sd, s_cards[i].id, path, sizeof(path))) {
            if (unlink(path) == 0 || errno == ENOENT) {
                removed = true;
            } else {
                ESP_LOGE(TAG, "clear_all unlink(%s) failed: errno=%d", path, errno);
                unlink_err = ESP_FAIL;
            }
        }
        if (!removed) {
            if (kept != i) s_cards[kept] = s_cards[i];
            kept++;
        }
    }
    s_count = kept;
    viewer_invalidate_cache_locked();
    const esp_err_t save_err = save_index_locked(s_active_is_sd);
    if (save_err == ESP_OK) {
        orphan_sweep_locked(s_active_is_sd, sd_gen);
    }
    sd_op_unlock();
    xSemaphoreGive(s_lock);
    return (unlink_err != ESP_OK) ? unlink_err : save_err;
}

esp_err_t scrapbook_read_jpeg(const char *id, uint8_t **buf_out, size_t *len_out)
{
    if (buf_out == NULL || len_out == NULL) return ESP_ERR_INVALID_ARG;
    *buf_out = NULL;
    *len_out = 0;
    if (!scrapbook_id_is_valid(id)) return ESP_ERR_INVALID_ARG;
    if (!ensure_lock()) return ESP_ERR_NO_MEM;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t sd_gen = 0u;
    const bool use_sd = sd_op_lock(&sd_gen);
    esp_err_t err = sync_backend_locked(use_sd, sd_gen);
    if (err != ESP_OK) {
        sd_op_unlock();
        xSemaphoreGive(s_lock);
        return err;
    }

    /* Require index membership so deleted/unindexed JPEGs cannot be downloaded by ID (M28-M5). */
    if (!id_exists_locked(id)) {
        sd_op_unlock();
        xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_FOUND;
    }

    char path[80];
    if (!build_card_path(s_active_is_sd, id, path, sizeof(path))) {
        sd_op_unlock();
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_ARG;
    }

    struct stat st;
    if (stat(path, &st) != 0 || st.st_size <= 0 ||
        (size_t)st.st_size > SCRAPBOOK_SD_MAX_JPEG_BYTES) {
        sd_op_unlock();
        xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_FOUND;
    }
    const size_t sz = (size_t)st.st_size;
    uint8_t *buf = psram_malloc(sz);
    if (buf == NULL) {
        sd_op_unlock();
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        free(buf);
        sd_op_unlock();
        xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_FOUND;
    }
    const size_t got = fread(buf, 1, sz, f);
    fclose(f);
    sd_op_unlock();
    xSemaphoreGive(s_lock);

    if (got != sz) {
        free(buf);
        return ESP_FAIL;
    }
    *buf_out = buf;
    *len_out = sz;
    return ESP_OK;
}

int scrapbook_count(void)
{
    if (!ensure_lock()) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t sd_gen = 0u;
    const bool use_sd = sd_op_lock(&sd_gen);
    const esp_err_t err = sync_backend_locked(use_sd, sd_gen);
    const int c = (err == ESP_OK) ? s_count : 0;
    sd_op_unlock();
    xSemaphoreGive(s_lock);
    return c;
}

int scrapbook_find_index(const char *id)
{
    if (!scrapbook_id_is_valid(id) || !ensure_lock()) return -1;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t sd_gen = 0u;
    const bool use_sd = sd_op_lock(&sd_gen);
    int idx = -1;
    if (sync_backend_locked(use_sd, sd_gen) == ESP_OK && s_cards != NULL) {
        for (int i = 0; i < s_count; i++) {
            if (strcmp(s_cards[i].id, id) == 0) {
                idx = i;
                break;
            }
        }
    }
    sd_op_unlock();
    xSemaphoreGive(s_lock);
    return idx;
}

bool scrapbook_get_card(int index, scrapbook_card_t *out)
{
    if (out == NULL || !ensure_lock()) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t sd_gen = 0u;
    const bool use_sd = sd_op_lock(&sd_gen);
    if (sync_backend_locked(use_sd, sd_gen) != ESP_OK || s_cards == NULL ||
        index < 0 || index >= s_count) {
        sd_op_unlock();
        xSemaphoreGive(s_lock);
        return false;
    }
    *out = s_cards[index];
    sd_op_unlock();
    xSemaphoreGive(s_lock);
    return true;
}

int scrapbook_list_json(char *buf, size_t cap, bool showing, int current_idx)
{
    if (buf == NULL || cap < 16u) return 0;
    if (!ensure_lock()) {
        return snprintf(buf, cap, "{\"ok\":false,\"error\":\"no_mem\"}");
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t sd_gen = 0u;
    const bool use_sd = sd_op_lock(&sd_gen);
    const esp_err_t serr = sync_backend_locked(use_sd, sd_gen);
    if (serr != ESP_OK) {
        sd_op_unlock();
        xSemaphoreGive(s_lock);
        buf[0] = '\0';
        return 0;
    }
    const bool is_sd = s_active_is_sd;
    const int max_cards = backend_max_cards(is_sd);
    int cur = current_idx;
    if (s_count <= 0) cur = 0;
    else if (cur < 0) cur = 0;
    else if (cur >= s_count) cur = s_count - 1;

    size_t w = 0;
    int n = snprintf(buf, cap,
                     "{\"ok\":true,\"backend\":\"%s\",\"max_cards\":%d,"
                     "\"count\":%d,\"showing\":%s,\"current_idx\":%d,\"cards\":[",
                     is_sd ? "sdcard" : "spiffs", max_cards,
                     s_count, showing ? "true" : "false", cur);
    if (n <= 0 || (size_t)n + 3u > cap) {
        sd_op_unlock();
        xSemaphoreGive(s_lock);
        buf[0] = '\0';
        return 0;
    }
    w = (size_t)n;

    char e_id[64];
    char e_title[112];
    char e_note[224];
    char e_mood[64];
    char e_src[40];
    char e_file[72];

    for (int i = 0; i < s_count; i++) {
        const scrapbook_card_t *c = &s_cards[i];
        face_proto_json_escape(e_id, sizeof(e_id), c->id);
        face_proto_json_escape(e_title, sizeof(e_title), c->title);
        face_proto_json_escape(e_note, sizeof(e_note), c->note);
        face_proto_json_escape(e_mood, sizeof(e_mood), c->mood);
        face_proto_json_escape(e_src, sizeof(e_src), c->source);
        face_proto_json_escape(e_file, sizeof(e_file), c->file);

        n = snprintf(buf + w, cap - w,
                     "%s{\"index\":%d,\"id\":\"%s\",\"ts\":%" PRIu64 ","
                     "\"title\":\"%s\",\"note\":\"%s\",\"mood\":\"%s\","
                     "\"source\":\"%s\",\"bytes\":%" PRIu32 ",\"file\":\"%s\"}",
                     (i == 0) ? "" : ",", i,
                     e_id, c->ts, e_title, e_note, e_mood, e_src, c->bytes, e_file);
        if (n <= 0 || w + (size_t)n + 3u >= cap) {
            /* Never silently return a truncated list advertising full count (M28-M4). */
            sd_op_unlock();
            xSemaphoreGive(s_lock);
            buf[0] = '\0';
            return 0;
        }
        w += (size_t)n;
    }
    sd_op_unlock();
    xSemaphoreGive(s_lock);

    buf[w++] = ']';
    buf[w++] = '}';
    buf[w] = '\0';
    return (int)w;
}

/* =========================================================================
 * On-Screen Polaroid Carousel Renderer (HW JPEG Decoder + PPA Scale)
 * ========================================================================= */

static void viewer_ensure_hw_locked(void)
{
    if (s_view_jdec == NULL) {
        const jpeg_decode_engine_cfg_t cfg = {
            .intr_priority = 0,
            .timeout_ms = 160,
        };
        if (jpeg_new_decoder_engine(&cfg, &s_view_jdec) != ESP_OK) {
            s_view_jdec = NULL;
        }
    }
    if (s_view_ppa_fill == NULL) {
        const ppa_client_config_t fill_cfg = {
            .oper_type = PPA_OPERATION_FILL,
            .max_pending_trans_num = 1,
            .data_burst_length = PPA_DATA_BURST_LENGTH_64,
        };
        if (ppa_register_client(&fill_cfg, &s_view_ppa_fill) != ESP_OK) {
            s_view_ppa_fill = NULL;
        }
    }
    if (s_view_ppa_srm == NULL) {
        const ppa_client_config_t srm_cfg = {
            .oper_type = PPA_OPERATION_SRM,
            .max_pending_trans_num = 1,
            .data_burst_length = PPA_DATA_BURST_LENGTH_64,
        };
        if (ppa_register_client(&srm_cfg, &s_view_ppa_srm) != ESP_OK) {
            s_view_ppa_srm = NULL;
        }
    }
}

void scrapbook_viewer_release(void)
{
    if (!ensure_lock()) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_view_rgb565 != NULL) {
        heap_caps_free(s_view_rgb565);
        s_view_rgb565 = NULL;
        s_view_rgb565_cap = 0;
    }
    if (s_view_jdec_in != NULL) {
        heap_caps_free(s_view_jdec_in);
        s_view_jdec_in = NULL;
        s_view_jdec_in_cap = 0;
    }
    if (s_view_ppa_srm != NULL) {
        (void)ppa_unregister_client(s_view_ppa_srm);
        s_view_ppa_srm = NULL;
    }
    if (s_view_ppa_fill != NULL) {
        (void)ppa_unregister_client(s_view_ppa_fill);
        s_view_ppa_fill = NULL;
    }
    if (s_view_jdec != NULL) {
        (void)jpeg_del_decoder_engine(s_view_jdec);
        s_view_jdec = NULL;
    }
    s_view_src_w = 0;
    s_view_src_h = 0;
    s_view_src_pw = 0;
    s_view_src_ph = 0;
    s_view_cached_id[0] = '\0';
    xSemaphoreGive(s_lock);
}

static esp_err_t viewer_decode_card_locked(bool is_sd, const char *id)
{
    if (strcmp(s_view_cached_id, id) == 0 && s_view_rgb565 != NULL &&
        s_view_src_w > 0 && s_view_src_h > 0) {
        return ESP_OK;
    }
    viewer_ensure_hw_locked();
    if (s_view_jdec == NULL) return ESP_ERR_NO_MEM;

    char path[80];
    if (!build_card_path(is_sd, id, path, sizeof(path))) {
        return ESP_ERR_INVALID_ARG;
    }
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size <= 0 ||
        (size_t)st.st_size > SCRAPBOOK_SD_MAX_JPEG_BYTES) {
        return ESP_ERR_NOT_FOUND;
    }
    const size_t sz = (size_t)st.st_size;

    if (s_view_jdec_in == NULL || s_view_jdec_in_cap < sz) {
        if (s_view_jdec_in != NULL) {
            heap_caps_free(s_view_jdec_in);
            s_view_jdec_in = NULL;
            s_view_jdec_in_cap = 0;
        }
        const jpeg_decode_memory_alloc_cfg_t in_cfg = {
            .buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER,
        };
        s_view_jdec_in = jpeg_alloc_decoder_mem(sz, &in_cfg, &s_view_jdec_in_cap);
        if (s_view_jdec_in == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    FILE *f = fopen(path, "rb");
    if (f == NULL) return ESP_ERR_NOT_FOUND;
    const size_t got = fread(s_view_jdec_in, 1, sz, f);
    fclose(f);
    if (got != sz) return ESP_FAIL;

    jpeg_decode_picture_info_t info = { 0 };
    esp_err_t err = jpeg_decoder_get_info(s_view_jdec_in, (uint32_t)sz, &info);
    if (err != ESP_OK || info.width == 0 || info.height == 0 ||
        info.width > MAX_DECODE_DIM_W || info.height > MAX_DECODE_DIM_H) {
        return (err == ESP_OK) ? ESP_ERR_INVALID_SIZE : err;
    }

    int mcux = 16;
    int mcuy = 16;
    if (info.sample_method == JPEG_DOWN_SAMPLING_YUV422) {
        mcux = 16;
        mcuy = 8;
    } else if (info.sample_method == JPEG_DOWN_SAMPLING_YUV444 ||
               info.sample_method == JPEG_DOWN_SAMPLING_GRAY) {
        mcux = 8;
        mcuy = 8;
    }
    const int pw = align_up((int)info.width, mcux);
    const int ph = align_up((int)info.height, mcuy);
    const size_t out_req = (size_t)align_up((int)info.width, 16) *
                           (size_t)align_up((int)info.height, 16) * sizeof(uint16_t);
    if (out_req > MAX_DECODED_RGB_BYTES) {
        return ESP_ERR_INVALID_SIZE;
    }

    if (s_view_rgb565 == NULL || s_view_rgb565_cap < out_req) {
        if (s_view_rgb565 != NULL) {
            heap_caps_free(s_view_rgb565);
            s_view_rgb565 = NULL;
            s_view_rgb565_cap = 0;
        }
        const jpeg_decode_memory_alloc_cfg_t out_cfg = {
            .buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER,
        };
        s_view_rgb565 = jpeg_alloc_decoder_mem(out_req, &out_cfg, &s_view_rgb565_cap);
        if (s_view_rgb565 == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    const jpeg_decode_cfg_t dec_cfg = {
        .output_format = JPEG_DECODE_OUT_FORMAT_RGB565,
        .rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,
        .conv_std = JPEG_YUV_RGB_CONV_STD_BT601,
    };
    uint32_t decoded = 0;
    err = jpeg_decoder_process(s_view_jdec, &dec_cfg, s_view_jdec_in, (uint32_t)sz,
                               (uint8_t *)s_view_rgb565, (uint32_t)s_view_rgb565_cap,
                               &decoded);
    /* Release input DMA buffer immediately — decoded RGB565 stays cached while viewing. */
    heap_caps_free(s_view_jdec_in);
    s_view_jdec_in = NULL;
    s_view_jdec_in_cap = 0;

    if (err != ESP_OK) {
        s_view_cached_id[0] = '\0';
        return err;
    }

    s_view_src_w = (int)info.width;
    s_view_src_h = (int)info.height;
    s_view_src_pw = pw;
    s_view_src_ph = ph;
    snprintf(s_view_cached_id, sizeof(s_view_cached_id), "%s", id);
    return ESP_OK;
}

static void fill_rect_hw_or_cpu(uint16_t *fb, int sw, int sh, size_t fb_bytes,
                                int x0, int y0, int rw, int rh,
                                uint8_t r, uint8_t g, uint8_t b)
{
    if (x0 < 0) { rw += x0; x0 = 0; }
    if (y0 < 0) { rh += y0; y0 = 0; }
    if (x0 + rw > sw) rw = sw - x0;
    if (y0 + rh > sh) rh = sh - y0;
    if (rw <= 0 || rh <= 0) return;

    if (s_view_ppa_fill != NULL &&
        (((uintptr_t)fb & 127u) == 0) && ((fb_bytes & 127u) == 0)) {
        const ppa_fill_oper_config_t op = {
            .out = {
                .buffer = fb,
                .buffer_size = (uint32_t)fb_bytes,
                .pic_w = (uint32_t)sw,
                .pic_h = (uint32_t)sh,
                .block_offset_x = (uint32_t)x0,
                .block_offset_y = (uint32_t)y0,
                .fill_cm = PPA_FILL_COLOR_MODE_RGB565,
            },
            .fill_block_w = (uint32_t)rw,
            .fill_block_h = (uint32_t)rh,
            .fill_argb_color = { .a = 255, .r = r, .g = g, .b = b },
            .mode = PPA_TRANS_MODE_BLOCKING,
        };
        if (ppa_do_fill(s_view_ppa_fill, &op) == ESP_OK) {
            return;
        }
    }

    const uint16_t col = sb_pack565(r, g, b);
    for (int y = y0; y < y0 + rh; y++) {
        uint16_t *row = fb + (size_t)y * (size_t)sw + x0;
        for (int x = 0; x < rw; x++) {
            row[x] = col;
        }
    }
}

static void cpu_scale_fit_blit(uint16_t *fb, int sw,
                               int vp_x, int vp_y, int vp_w, int vp_h,
                               const uint16_t *src, int src_w, int src_h, int src_stride)
{
    int dw, dh;
    if ((int64_t)src_w * (int64_t)vp_h >= (int64_t)vp_w * (int64_t)src_h) {
        dw = vp_w;
        dh = (int)(((int64_t)src_h * (int64_t)vp_w + (src_w / 2)) / src_w);
    } else {
        dh = vp_h;
        dw = (int)(((int64_t)src_w * (int64_t)vp_h + (src_h / 2)) / src_h);
    }
    if (dw < 1) dw = 1;
    if (dw > vp_w) dw = vp_w;
    if (dh < 1) dh = 1;
    if (dh > vp_h) dh = vp_h;
    const int ox = vp_x + (vp_w - dw) / 2;
    const int oy = vp_y + (vp_h - dh) / 2;

    const uint32_t x_step = (uint32_t)(((uint64_t)src_w << 16) / (uint32_t)dw);
    const uint32_t y_step = (uint32_t)(((uint64_t)src_h << 16) / (uint32_t)dh);
    uint32_t sy_fp = 0;
    for (int y = 0; y < dh; y++) {
        int sy = (int)(sy_fp >> 16);
        if (sy >= src_h) sy = src_h - 1;
        const uint16_t *srow = src + (size_t)sy * (size_t)src_stride;
        uint16_t *drow = fb + (size_t)(oy + y) * (size_t)sw + ox;
        uint32_t sx_fp = 0;
        for (int x = 0; x < dw; x++) {
            int sx = (int)(sx_fp >> 16);
            if (sx >= src_w) sx = src_w - 1;
            drow[x] = srow[sx];
            sx_fp += x_step;
        }
        sy_fp += y_step;
    }
}

static void draw_rounded_box(uint16_t *fb, int sw, int sh,
                             int x0, int y0, int x1, int y1,
                             int radius, uint16_t fill_col, int fill_alpha,
                             uint16_t border_col, int border_alpha)
{
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > sw) x1 = sw;
    if (y1 > sh) y1 = sh;
    if (x0 >= x1 || y0 >= y1) return;

    const int r2 = radius * radius;
    const int r_in = (radius > 1) ? (radius - 1) : 0;
    const int r_in2 = r_in * r_in;

    for (int y = y0; y < y1; y++) {
        uint16_t *row = fb + (size_t)y * (size_t)sw;
        for (int x = x0; x < x1; x++) {
            int cx = 0;
            int cy = 0;
            bool in_corner = false;
            if (x < x0 + radius && y < y0 + radius) {
                cx = (x0 + radius) - x;
                cy = (y0 + radius) - y;
                in_corner = true;
            } else if (x >= x1 - radius && y < y0 + radius) {
                cx = x - (x1 - radius - 1);
                cy = (y0 + radius) - y;
                in_corner = true;
            } else if (x < x0 + radius && y >= y1 - radius) {
                cx = (x0 + radius) - x;
                cy = y - (y1 - radius - 1);
                in_corner = true;
            } else if (x >= x1 - radius && y >= y1 - radius) {
                cx = x - (x1 - radius - 1);
                cy = y - (y1 - radius - 1);
                in_corner = true;
            }

            bool is_border = false;
            if (in_corner) {
                const int d2 = cx * cx + cy * cy;
                if (d2 > r2) continue;
                if (d2 >= r_in2) is_border = true;
            } else if (x == x0 || x == x1 - 1 || y == y0 || y == y1 - 1) {
                is_border = true;
            }

            if (is_border) {
                row[x] = (border_alpha >= 255)
                             ? border_col
                             : sb_blend565(row[x], border_col, border_alpha);
            } else {
                row[x] = (fill_alpha >= 255)
                             ? fill_col
                             : sb_blend565(row[x], fill_col, fill_alpha);
            }
        }
    }
}

static void draw_rect_outline(uint16_t *fb, int sw, int sh,
                              int x0, int y0, int x1, int y1, uint16_t col)
{
    if (y0 >= 0 && y0 < sh) {
        uint16_t *row = fb + (size_t)y0 * (size_t)sw;
        for (int x = (x0 < 0 ? 0 : x0); x < x1 && x < sw; x++) row[x] = col;
    }
    if (y1 - 1 >= 0 && y1 - 1 < sh) {
        uint16_t *row = fb + (size_t)(y1 - 1) * (size_t)sw;
        for (int x = (x0 < 0 ? 0 : x0); x < x1 && x < sw; x++) row[x] = col;
    }
    for (int y = (y0 < 0 ? 0 : y0); y < y1 && y < sh; y++) {
        uint16_t *row = fb + (size_t)y * (size_t)sw;
        if (x0 >= 0 && x0 < sw) row[x0] = col;
        if (x1 - 1 >= 0 && x1 - 1 < sw) row[x1 - 1] = col;
    }
}

static void truncate_to_px(char *dst, size_t cap, const char *src, int scale, int max_px)
{
    if (cap == 0u) return;
    snprintf(dst, cap, "%s", (src != NULL) ? src : "");
    if (face_text_measure_str(dst, scale) <= max_px) return;

    size_t len = strlen(dst);
    while (len > 0u) {
        len--;
        while (len > 0u && ((unsigned char)dst[len] & 0xC0u) == 0x80u) {
            len--;
        }
        if (len + 4u <= cap) {
            memcpy(dst + len, "...", 4u);
            if (face_text_measure_str(dst, scale) <= max_px) return;
        }
    }
    dst[0] = '\0';
}

static void draw_nav_chevron(uint16_t *fb, int sw, int sh,
                             const sb_rect_t *r, bool is_right, bool enabled)
{
    const uint16_t bg = sb_pack565(22, 30, 48);
    const uint16_t bd = enabled ? sb_pack565(96, 165, 250) : sb_pack565(51, 65, 85);
    const uint32_t fg = enabled ? 0xF8FAFCu : 0x64748Bu;
    draw_rounded_box(fb, sw, sh, r->x0, r->y0, r->x1, r->y1,
                     16, bg, enabled ? 210 : 140, bd, enabled ? 225 : 130);

    const char *sym = is_right ? ">" : "<";
    const int scale = 3;
    const int tw = face_text_measure_str(sym, scale);
    const int th = 16 * scale;
    const int tx = r->x0 + ((r->x1 - r->x0) - tw) / 2;
    const int ty = r->y0 + ((r->y1 - r->y0) - th) / 2;
    face_text_draw_str(fb, sw, sh, tx, ty, sym, scale, fg, enabled ? 250 : 140);
}

esp_err_t scrapbook_render_card(int index, uint16_t *fb, int w, int h)
{
    if (fb == NULL || w < 320 || h < 240) return ESP_ERR_INVALID_ARG;
    if (!ensure_lock()) return ESP_ERR_NO_MEM;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t sd_gen = 0u;
    const bool use_sd = sd_op_lock(&sd_gen);
    esp_err_t err = sync_backend_locked(use_sd, sd_gen);
    if (err != ESP_OK) {
        sd_op_unlock();
        xSemaphoreGive(s_lock);
        return err;
    }

    viewer_ensure_hw_locked();

    const bool is_sd = s_active_is_sd;
    const int count = s_count;
    int idx = index;
    if (count > 0) {
        idx = idx % count;
        if (idx < 0) idx += count;
    } else {
        idx = 0;
    }

    bool have_photo = false;
    scrapbook_card_t card;
    memset(&card, 0, sizeof(card));
    if (count > 0 && s_cards != NULL) {
        card = s_cards[idx];
        have_photo = (viewer_decode_card_locked(is_sd, card.id) == ESP_OK);
    }
    /* VFS reads are complete; release SD lock before PPA/CPU rendering. */
    sd_op_unlock();

    /* Compute responsive Polaroid & hitbox geometry. */
    int card_w = (w >= 960) ? 720 : (w - 180);
    if (card_w < 260) card_w = w - 40;
    int card_h = h - 84;
    if (card_h > 516) card_h = 516;
    if (card_h < 200) card_h = h - 40;
    const int card_x = (w - card_w) / 2;
    const int card_y = 60 + (h - 60 - card_h) / 2;

    const int pad = 22;
    const int photo_x = card_x + pad;
    const int photo_y = card_y + 20;
    const int photo_w = card_w - pad * 2;
    int photo_h = card_h - 134;
    if (photo_h < 100) photo_h = card_h / 2;

    const int nav_w = (card_x >= 136) ? 96 : 64;
    const int nav_h = 120;
    const int nav_y = card_y + (card_h - nav_h) / 2;
    int prev_x = (card_x - nav_w) / 2;
    if (prev_x < 4) prev_x = 4;
    s_hit_prev = (sb_rect_t){
        .x0 = prev_x,
        .y0 = nav_y,
        .x1 = prev_x + nav_w,
        .y1 = nav_y + nav_h,
    };
    const int right_margin = w - (card_x + card_w);
    int next_x = card_x + card_w + (right_margin - nav_w) / 2;
    if (next_x + nav_w > w - 4) next_x = w - 4 - nav_w;
    if (next_x < 4) next_x = 4;
    s_hit_next = (sb_rect_t){
        .x0 = next_x,
        .y0 = nav_y,
        .x1 = next_x + nav_w,
        .y1 = nav_y + nav_h,
    };
    s_hit_exit = (sb_rect_t){
        .x0 = w - 124,
        .y0 = 14,
        .x1 = w - 20,
        .y1 = 54,
    };

    const size_t fb_bytes = (size_t)w * (size_t)h * sizeof(uint16_t);

    /* 1. Hardware PPA background fill (cozy dark desk slate #141824). */
    fill_rect_hw_or_cpu(fb, w, h, fb_bytes, 0, 0, w, h, 20, 24, 36);

    /* 2. Hardware PPA fill for Polaroid paper & recessed photo mat FIRST so
     *    subsequent CPU overlays are never overwritten by PPA M2C cache invalidation. */
    fill_rect_hw_or_cpu(fb, w, h, fb_bytes,
                        card_x + 4, card_y + 4, card_w - 8, card_h - 8,
                        247, 243, 232); /* warm cream #F7F3E8 */
    fill_rect_hw_or_cpu(fb, w, h, fb_bytes,
                        photo_x, photo_y, photo_w, photo_h,
                        24, 28, 36); /* photo mat #181C24 */

    /* 3. Scale & blit decoded photo via PPA SRM (with CPU fallback). */
    if (have_photo && s_view_rgb565 != NULL && s_view_src_w > 0 && s_view_src_h > 0) {
        const int qx = (photo_w * 16) / s_view_src_w;
        const int qy = (photo_h * 16) / s_view_src_h;
        int scale_q16 = (qx < qy) ? qx : qy;
        if (scale_q16 > 255 * 16) scale_q16 = 255 * 16;

        bool used_ppa = false;
        const bool fb_aligned = ((((uintptr_t)fb & 127u) == 0) && ((fb_bytes & 127u) == 0));
        if (s_view_ppa_srm != NULL && fb_aligned && scale_q16 >= 1 &&
            (((uintptr_t)s_view_rgb565 & 63u) == 0)) {
            const uint32_t s_int = (uint32_t)(scale_q16 / 16);
            const uint32_t s_frag = (uint32_t)(scale_q16 % 16);
            const int dw = (int)(s_int * (uint32_t)s_view_src_w +
                                 (s_frag * (uint32_t)s_view_src_w) / 16u);
            const int dh = (int)(s_int * (uint32_t)s_view_src_h +
                                 (s_frag * (uint32_t)s_view_src_h) / 16u);
            if (dw > 0 && dh > 0 && dw <= photo_w && dh <= photo_h) {
                const int ox = photo_x + (photo_w - dw) / 2;
                const int oy = photo_y + (photo_h - dh) / 2;
                const float sf = (float)scale_q16 * 0.0625f;
                const ppa_srm_oper_config_t srm_op = {
                    .in = {
                        .buffer = s_view_rgb565,
                        .pic_w = (uint32_t)s_view_src_pw,
                        .pic_h = (uint32_t)s_view_src_ph,
                        .block_w = (uint32_t)s_view_src_w,
                        .block_h = (uint32_t)s_view_src_h,
                        .block_offset_x = 0,
                        .block_offset_y = 0,
                        .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
                    },
                    .out = {
                        .buffer = fb,
                        .buffer_size = (uint32_t)fb_bytes,
                        .pic_w = (uint32_t)w,
                        .pic_h = (uint32_t)h,
                        .block_offset_x = (uint32_t)ox,
                        .block_offset_y = (uint32_t)oy,
                        .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
                    },
                    .rotation_angle = PPA_SRM_ROTATION_ANGLE_0,
                    .scale_x = sf,
                    .scale_y = sf,
                    .mode = PPA_TRANS_MODE_BLOCKING,
                };
                used_ppa = (ppa_do_scale_rotate_mirror(s_view_ppa_srm, &srm_op) == ESP_OK);
            }
        }
        if (!used_ppa) {
            cpu_scale_fit_blit(fb, w, photo_x, photo_y, photo_w, photo_h,
                               s_view_rgb565, s_view_src_w, s_view_src_h, s_view_src_pw);
        }
    }

    /* 4. CPU decorative chrome, Polaroid borders, drop shadow, typography & hit buttons
     *    (all drawn strictly AFTER PPA finishes). */
    /* Soft Polaroid drop shadow along right & bottom edge. */
    const uint16_t shadow_col = sb_pack565(6, 9, 16);
    for (int sy = card_y + 8; sy < card_y + card_h + 8 && sy < h; sy++) {
        uint16_t *row = fb + (size_t)sy * (size_t)w;
        for (int sx = card_x + card_w; sx < card_x + card_w + 8 && sx < w; sx++) {
            row[sx] = sb_blend565(row[sx], shadow_col, 150);
        }
    }
    for (int sy = card_y + card_h; sy < card_y + card_h + 8 && sy < h; sy++) {
        uint16_t *row = fb + (size_t)sy * (size_t)w;
        for (int sx = card_x + 8; sx < card_x + card_w + 8 && sx < w; sx++) {
            row[sx] = sb_blend565(row[sx], shadow_col, 150);
        }
    }

    /* Polaroid outer warm paper edge + photo mat bevel. */
    const uint16_t paper_col = sb_pack565(247, 243, 232);
    const uint16_t paper_bd  = sb_pack565(214, 204, 184);
    for (int b = 0; b < 4; b++) {
        draw_rect_outline(fb, w, h,
                          card_x + b, card_y + b,
                          card_x + card_w - b, card_y + card_h - b,
                          (b == 0) ? paper_bd : paper_col);
    }
    draw_rect_outline(fb, w, h, photo_x - 1, photo_y - 1,
                      photo_x + photo_w + 1, photo_y + photo_h + 1,
                      sb_pack565(188, 178, 158));

    /* Top header pill. */
    char hdr[64];
    if (count > 0) {
        snprintf(hdr, sizeof(hdr), "SCRAPBOOK  %d / %d  (%s)",
                 idx + 1, count, is_sd ? "SD" : "FLASH");
    } else {
        snprintf(hdr, sizeof(hdr), "SCRAPBOOK  EMPTY  (%s)", is_sd ? "SD" : "FLASH");
    }
    const int hdr_w = face_text_measure_str(hdr, 1) + 28;
    const int hdr_x0 = (w - hdr_w) / 2;
    draw_rounded_box(fb, w, h, hdr_x0, 14, hdr_x0 + hdr_w, 46,
                     12, sb_pack565(22, 30, 48), 215, sb_pack565(96, 130, 176), 210);
    face_text_draw_str(fb, w, h, hdr_x0 + 14, 22, hdr, 1, 0xF8FAFCu, 245);

    /* EXIT button (top-right). */
    draw_rounded_box(fb, w, h, s_hit_exit.x0, s_hit_exit.y0, s_hit_exit.x1, s_hit_exit.y1,
                     12, sb_pack565(42, 24, 34), 220, sb_pack565(244, 114, 142), 225);
    const int exit_tw = face_text_measure_str("EXIT", 2);
    face_text_draw_str(fb, w, h,
                       s_hit_exit.x0 + ((s_hit_exit.x1 - s_hit_exit.x0) - exit_tw) / 2,
                       s_hit_exit.y0 + 4, "EXIT", 2, 0xFFE4E6u, 250);

    /* Left (<) and Right (>) carousel buttons. */
    draw_nav_chevron(fb, w, h, &s_hit_prev, false, count > 1);
    draw_nav_chevron(fb, w, h, &s_hit_next, true, count > 1);

    /* Polaroid chin caption / note / date metadata. */
    const int chin_x = photo_x + 4;
    const int chin_y = photo_y + photo_h + 12;
    const int chin_w = photo_w - 8;

    if (count == 0) {
        const char *empty_msg = "No memories pinned yet";
        const int ew = face_text_measure_str(empty_msg, 2);
        face_text_draw_str(fb, w, h,
                           photo_x + (photo_w - ew) / 2,
                           photo_y + (photo_h - 32) / 2,
                           empty_msg, 2, 0xCBD5E1u, 235);
        face_text_draw_str(fb, w, h, chin_x, chin_y + 12,
                           "Pin a screenshot or camera moment to build your memory wall.",
                           1, 0x475569u, 240);
    } else {
        if (!have_photo) {
            const char *err_msg = "Unable to decode photo";
            const int ew = face_text_measure_str(err_msg, 2);
            face_text_draw_str(fb, w, h,
                               photo_x + (photo_w - ew) / 2,
                               photo_y + (photo_h - 32) / 2,
                               err_msg, 2, 0xFCA5A5u, 235);
        }

        char title_line[64];
        truncate_to_px(title_line, sizeof(title_line), card.title, 2, chin_w);
        face_text_draw_str(fb, w, h, chin_x, chin_y, title_line, 2, 0x1E293Bu, 255);

        if (card.note[0] != '\0') {
            char note_line[112];
            truncate_to_px(note_line, sizeof(note_line), card.note, 1, chin_w);
            face_text_draw_str(fb, w, h, chin_x, chin_y + 38, note_line, 1, 0x475569u, 245);
        }

        /* Bottom metadata row: timestamp on left, mood + source on right. */
        char date_buf[40];
        if (card.ts >= 1577836800ULL) { /* >= 2020-01-01 */
            const time_t t = (time_t)card.ts;
            struct tm tm_val;
            if (localtime_r(&t, &tm_val) != NULL) {
                snprintf(date_buf, sizeof(date_buf), "%04d-%02d-%02d  %02d:%02d",
                         tm_val.tm_year + 1900, tm_val.tm_mon + 1, tm_val.tm_mday,
                         tm_val.tm_hour, tm_val.tm_min);
            } else {
                snprintf(date_buf, sizeof(date_buf), "Memory #%d", idx + 1);
            }
        } else {
            snprintf(date_buf, sizeof(date_buf), "Memory #%d", idx + 1);
        }

        char tag_buf[64];
        snprintf(tag_buf, sizeof(tag_buf), "%s  |  %s  |  %u KB",
                 card.mood, card.source, (unsigned)((card.bytes + 512u) / 1024u));
        const int meta_y = card_y + card_h - 26;
        face_text_draw_str(fb, w, h, chin_x, meta_y, date_buf, 1, 0x78716Cu, 240);
        const int tag_w = face_text_measure_str(tag_buf, 1);
        if (chin_x + face_text_measure_str(date_buf, 1) + 16 + tag_w <= photo_x + photo_w) {
            face_text_draw_str(fb, w, h, photo_x + photo_w - 4 - tag_w, meta_y,
                               tag_buf, 1, 0x78716Cu, 240);
        }
    }

    xSemaphoreGive(s_lock);
    return ESP_OK;
}

static bool pt_in_rect(int x, int y, const sb_rect_t *r)
{
    return (x >= r->x0 && x <= r->x1 && y >= r->y0 && y <= r->y1);
}

scrapbook_touch_action_t scrapbook_touch(int x, int y)
{
    if (!ensure_lock()) return SCRAPBOOK_TOUCH_NONE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const sb_rect_t exit_r = s_hit_exit;
    const sb_rect_t prev_r = s_hit_prev;
    const sb_rect_t next_r = s_hit_next;
    const int count = s_count;
    xSemaphoreGive(s_lock);

    if (pt_in_rect(x, y, &exit_r)) {
        return SCRAPBOOK_TOUCH_EXIT;
    }
    if (count > 1) {
        if (pt_in_rect(x, y, &prev_r)) return SCRAPBOOK_TOUCH_PREV;
        if (pt_in_rect(x, y, &next_r)) return SCRAPBOOK_TOUCH_NEXT;
    }
    return SCRAPBOOK_TOUCH_NONE;
}

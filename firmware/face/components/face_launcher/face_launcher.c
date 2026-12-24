/*
 * face_launcher: pure-C99 RGB565 Kagamian OS app launcher (1024x600).
 * Opaque span fills only — no full-screen per-pixel alpha blending.
 */
#include "face_launcher.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "face_text.h"

#define LA_HOST_STALE_MS  25000u
#define LA_GRID_Y0        68
#define LA_GRID_Y1        516
#define LA_HEADER_Y0      8
#define LA_HEADER_Y1      54
#define LA_DOCK_Y0        528
#define LA_DOCK_Y1        588
#define LA_ICON_SZ        68

static int clampi(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline uint16_t rgb_to_565(uint32_t rgb)
{
    const int r = (int)((rgb >> 16) & 0xFFu);
    const int g = (int)((rgb >> 8) & 0xFFu);
    const int b = (int)(rgb & 0xFFu);
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static inline void fill_span_solid(uint16_t *dst, int count, uint16_t solid)
{
    int i = 0;
    if (count >= 2 && (((uintptr_t)dst & 2u) != 0u)) {
        dst[i++] = solid;
    }
    const uint32_t solid2 = ((uint32_t)solid << 16) | (uint32_t)solid;
    while (i + 2 <= count) {
        memcpy(dst + i, &solid2, 4);
        i += 2;
    }
    if (i < count) {
        dst[i] = solid;
    }
}

static int isqrt_i(int n)
{
    if (n <= 0) return 0;
    int x = n;
    int y = (x + 1) / 2;
    while (y < x) {
        x = y;
        y = (x + n / x) / 2;
    }
    return x;
}

static void copy_str(char *dst, size_t cap, const char *src)
{
    if (dst == NULL || cap == 0) return;
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t len = strlen(src);
    if (len >= cap) len = cap - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static int str_eq_ci(const char *a, const char *b)
{
    if (a == NULL || b == NULL) return 0;
    while (*a != '\0' && *b != '\0') {
        char ca = *a++;
        char cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + ('a' - 'A'));
        if (ca != cb) return 0;
    }
    return *a == '\0' && *b == '\0';
}

static bool id_valid(const char *id)
{
    if (id == NULL || id[0] == '\0') return false;
    size_t n = 0;
    while (id[n] != '\0') {
        const unsigned char c = (unsigned char)id[n];
        if (c < 0x20u || c == 0x7Fu) return false;
        n++;
        if (n >= 24u) return false;
    }
    return true;
}

static face_launcher_kind_t clamp_kind(face_launcher_kind_t kind)
{
    if (kind == FL_KIND_HOST || kind == FL_KIND_HYBRID) return kind;
    return FL_KIND_LOCAL;
}

static face_launcher_icon_t clamp_icon(face_launcher_icon_t icon)
{
    if ((int)icon < 0 || (int)icon > (int)FL_ICON_BOLT) return FL_ICON_SPARKLE;
    return icon;
}

static int find_index(const face_launcher_t *fl, const char *id)
{
    if (fl == NULL || id == NULL) return -1;
    for (int i = 0; i < (int)fl->count && i < FACE_LAUNCHER_MAX_APPS; i++) {
        if (fl->apps[i].used && strcmp(fl->apps[i].id, id) == 0) return i;
    }
    return -1;
}

static void clamp_page(face_launcher_t *fl)
{
    const int pages = face_launcher_page_count(fl);
    if (pages <= 0) {
        fl->page = 0;
        return;
    }
    if ((int)fl->page >= pages) fl->page = (uint8_t)(pages - 1);
}

static void fill_builtin(face_launcher_app_t *app, const char *id, const char *label,
                         face_launcher_kind_t kind, face_launcher_icon_t icon, uint32_t color)
{
    memset(app, 0, sizeof(*app));
    app->used = true;
    app->builtin = true;
    copy_str(app->id, sizeof(app->id), id);
    copy_str(app->label, sizeof(app->label), label);
    app->kind = kind;
    app->icon = icon;
    app->color_rgb = color;
    app->running = false;
}

void face_launcher_init(face_launcher_t *fl)
{
    if (fl == NULL) return;
    memset(fl, 0, sizeof(*fl));
    fl->bg_rgb = 0x080D1Au;
    fl->border_rgb = 0x1E293Bu;
    fl->fg_rgb = 0xF8FAFCu;
    fl->accent_rgb = 0x38BDF8u;
    fl->wifi_bars = 0;

    fill_builtin(&fl->apps[0],  "ruview",        "RuView 3D",   FL_KIND_LOCAL,  FL_ICON_RADAR,   0x06B6D4u);
    fill_builtin(&fl->apps[1],  "world",         "Desk World",  FL_KIND_LOCAL,  FL_ICON_WORLD,   0x10B981u);
    fill_builtin(&fl->apps[2],  "canvas",        "Canvas",      FL_KIND_LOCAL,  FL_ICON_CANVAS,  0xF59E0Bu);
    fill_builtin(&fl->apps[3],  "desk_look",     "Desk Look",   FL_KIND_HYBRID, FL_ICON_CAMERA,  0xEC4899u);
    fill_builtin(&fl->apps[4],  "mirror",        "Mirror",      FL_KIND_LOCAL,  FL_ICON_MIRROR,  0x38BDF8u);
    fill_builtin(&fl->apps[5],  "mind",          "Glass Mind",  FL_KIND_HYBRID, FL_ICON_MIND,    0x8B5CF6u);
    fill_builtin(&fl->apps[6],  "scrapbook",     "Scrapbook",   FL_KIND_LOCAL,  FL_ICON_PHOTO,   0xF97316u);
    fill_builtin(&fl->apps[7],  "synth",         "Ambient",     FL_KIND_LOCAL,  FL_ICON_SYNTH,   0x14B8A6u);
    fill_builtin(&fl->apps[8],  "voice_chat",    "Voice Chat",  FL_KIND_HOST,   FL_ICON_MIC,     0xEF4444u);
    fill_builtin(&fl->apps[9],  "screen_stream", "Live Stream", FL_KIND_HOST,   FL_ICON_STREAM,  0x6366F1u);
    fill_builtin(&fl->apps[10], "vision",        "Vision AI",   FL_KIND_LOCAL,  FL_ICON_FACE,    0x22C55Eu);
    fill_builtin(&fl->apps[11], "controls",      "Controls",    FL_KIND_LOCAL,  FL_ICON_SLIDERS, 0x64748Bu);
    fl->count = 12;
}

void face_launcher_tick(face_launcher_t *fl, uint32_t dt_ms, uint32_t now_ms)
{
    if (fl == NULL) return;
    fl->anim_ms += dt_ms;
    if (fl->host_connected &&
        (uint32_t)(now_ms - fl->host_last_ms) > LA_HOST_STALE_MS) {
        fl->host_connected = false;
    }
    if (fl->status_msg[0] != '\0' && fl->status_until_ms != 0u &&
        (int32_t)(now_ms - fl->status_until_ms) >= 0) {
        fl->status_msg[0] = '\0';
        fl->status_until_ms = 0u;
    }
}

void face_launcher_set_open(face_launcher_t *fl, bool open)
{
    if (fl == NULL) return;
    fl->open = open;
}

void face_launcher_set_page(face_launcher_t *fl, uint8_t page)
{
    if (fl == NULL) return;
    fl->page = page;
    clamp_page(fl);
}

void face_launcher_set_host_heartbeat(face_launcher_t *fl, const char *host_name, uint32_t now_ms)
{
    if (fl == NULL) return;
    fl->host_connected = true;
    fl->host_last_ms = now_ms;
    if (host_name != NULL) {
        copy_str(fl->host_name, sizeof(fl->host_name), host_name);
    }
}

void face_launcher_set_status(face_launcher_t *fl, const char *msg, uint32_t now_ms, uint32_t ttl_ms)
{
    if (fl == NULL) return;
    copy_str(fl->status_msg, sizeof(fl->status_msg), msg);
    if (fl->status_msg[0] == '\0') {
        fl->status_until_ms = 0u;
        return;
    }
    fl->status_until_ms = now_ms + ttl_ms;
    if (fl->status_until_ms == 0u) fl->status_until_ms = 1u;
}

bool face_launcher_upsert_app(face_launcher_t *fl, const char *id, const char *label,
                              const char *badge, face_launcher_kind_t kind,
                              face_launcher_icon_t icon, uint32_t color_rgb,
                              bool has_running, bool running, bool builtin_allowed_update)
{
    if (fl == NULL || !id_valid(id)) return false;
    const int idx = find_index(fl, id);
    if (idx >= 0) {
        face_launcher_app_t *app = &fl->apps[idx];
        if (app->builtin && !builtin_allowed_update) return false;
        if (label != NULL) copy_str(app->label, sizeof(app->label), label);
        if (badge != NULL) copy_str(app->badge, sizeof(app->badge), badge);
        app->kind = clamp_kind(kind);
        app->icon = clamp_icon(icon);
        app->color_rgb = color_rgb ? color_rgb : app->color_rgb;
        if (has_running) app->running = running;
        return true;
    }
    if (fl->count >= FACE_LAUNCHER_MAX_APPS) return false;
    face_launcher_app_t *app = &fl->apps[fl->count];
    memset(app, 0, sizeof(*app));
    app->used = true;
    app->builtin = false;
    copy_str(app->id, sizeof(app->id), id);
    if (label != NULL) copy_str(app->label, sizeof(app->label), label);
    else copy_str(app->label, sizeof(app->label), id);
    if (badge != NULL) copy_str(app->badge, sizeof(app->badge), badge);
    app->kind = clamp_kind(kind);
    app->icon = clamp_icon(icon);
    app->color_rgb = color_rgb ? color_rgb : 0x38BDF8u;
    app->running = has_running ? running : false;
    fl->count++;
    return true;
}

bool face_launcher_remove_app(face_launcher_t *fl, const char *id)
{
    if (fl == NULL || !id_valid(id)) return false;
    const int idx = find_index(fl, id);
    if (idx < 0) return false;
    if (fl->apps[idx].builtin) return false;
    for (int i = idx; i + 1 < (int)fl->count; i++) {
        fl->apps[i] = fl->apps[i + 1];
    }
    fl->count--;
    memset(&fl->apps[fl->count], 0, sizeof(fl->apps[fl->count]));
    clamp_page(fl);
    return true;
}

void face_launcher_set_running(face_launcher_t *fl, const char *id, bool running, const char *badge)
{
    if (fl == NULL || !id_valid(id)) return;
    const int idx = find_index(fl, id);
    if (idx < 0) return;
    fl->apps[idx].running = running;
    if (badge != NULL) copy_str(fl->apps[idx].badge, sizeof(fl->apps[idx].badge), badge);
}

const face_launcher_app_t *face_launcher_find_app(const face_launcher_t *fl, const char *id)
{
    const int idx = find_index(fl, id);
    if (idx < 0) return NULL;
    return &fl->apps[idx];
}

int face_launcher_page_count(const face_launcher_t *fl)
{
    if (fl == NULL || fl->count == 0) return 1;
    return ((int)fl->count + FACE_LAUNCHER_PER_PAGE - 1) / FACE_LAUNCHER_PER_PAGE;
}

face_launcher_icon_t face_launcher_parse_icon(const char *name)
{
    if (name == NULL) return FL_ICON_SPARKLE;
    if (str_eq_ci(name, "radar")) return FL_ICON_RADAR;
    if (str_eq_ci(name, "world")) return FL_ICON_WORLD;
    if (str_eq_ci(name, "canvas")) return FL_ICON_CANVAS;
    if (str_eq_ci(name, "camera")) return FL_ICON_CAMERA;
    if (str_eq_ci(name, "mirror")) return FL_ICON_MIRROR;
    if (str_eq_ci(name, "mind")) return FL_ICON_MIND;
    if (str_eq_ci(name, "photo")) return FL_ICON_PHOTO;
    if (str_eq_ci(name, "synth")) return FL_ICON_SYNTH;
    if (str_eq_ci(name, "sliders")) return FL_ICON_SLIDERS;
    if (str_eq_ci(name, "face")) return FL_ICON_FACE;
    if (str_eq_ci(name, "mic")) return FL_ICON_MIC;
    if (str_eq_ci(name, "stream")) return FL_ICON_STREAM;
    if (str_eq_ci(name, "terminal")) return FL_ICON_TERMINAL;
    if (str_eq_ci(name, "sparkle")) return FL_ICON_SPARKLE;
    if (str_eq_ci(name, "bell")) return FL_ICON_BELL;
    if (str_eq_ci(name, "bolt")) return FL_ICON_BOLT;
    return FL_ICON_SPARKLE;
}

const char *face_launcher_icon_name(face_launcher_icon_t icon)
{
    switch (icon) {
    case FL_ICON_RADAR:    return "radar";
    case FL_ICON_WORLD:    return "world";
    case FL_ICON_CANVAS:   return "canvas";
    case FL_ICON_CAMERA:   return "camera";
    case FL_ICON_MIRROR:   return "mirror";
    case FL_ICON_MIND:     return "mind";
    case FL_ICON_PHOTO:    return "photo";
    case FL_ICON_SYNTH:    return "synth";
    case FL_ICON_SLIDERS:  return "sliders";
    case FL_ICON_FACE:     return "face";
    case FL_ICON_MIC:      return "mic";
    case FL_ICON_STREAM:   return "stream";
    case FL_ICON_TERMINAL: return "terminal";
    case FL_ICON_SPARKLE:  return "sparkle";
    case FL_ICON_BELL:     return "bell";
    case FL_ICON_BOLT:     return "bolt";
    default:               return "sparkle";
    }
}

face_launcher_kind_t face_launcher_parse_kind(const char *name)
{
    if (name == NULL) return FL_KIND_LOCAL;
    if (str_eq_ci(name, "host")) return FL_KIND_HOST;
    if (str_eq_ci(name, "hybrid")) return FL_KIND_HYBRID;
    return FL_KIND_LOCAL;
}

const char *face_launcher_kind_name(face_launcher_kind_t kind)
{
    switch (kind) {
    case FL_KIND_HOST:   return "host";
    case FL_KIND_HYBRID: return "hybrid";
    case FL_KIND_LOCAL:
    default:             return "local";
    }
}

bool face_launcher_tile_rect(int slot_on_page, int w, int h, int *x0, int *y0, int *x1, int *y1)
{
    if (slot_on_page < 0 || slot_on_page >= FACE_LAUNCHER_PER_PAGE) return false;
    if (w < 320 || h < 240) return false;
    const int mx = clampi((24 * w) / 1024, 8, w / 8);
    const int my0 = clampi((LA_GRID_Y0 * h) / 600, 40, h / 3);
    const int my1 = clampi((LA_GRID_Y1 * h) / 600, my0 + 80, h - 40);
    const int gx = clampi((16 * w) / 1024, 6, 24);
    const int gy = clampi((12 * h) / 600, 6, 20);
    const int inner_w = w - mx * 2;
    const int inner_h = my1 - my0;
    const int tw = (inner_w - gx * 3) / 4;
    const int th = (inner_h - gy * 2) / 3;
    if (tw < 24 || th < 24) return false;
    const int col = slot_on_page % 4;
    const int row = slot_on_page / 4;
    const int tx0 = mx + col * (tw + gx);
    const int ty0 = my0 + row * (th + gy);
    if (x0) *x0 = tx0;
    if (y0) *y0 = ty0;
    if (x1) *x1 = tx0 + tw;
    if (y1) *y1 = ty0 + th;
    return true;
}

/* ---- drawing primitives (clipped, opaque) ---- */

static void put_px(uint16_t *fb, int w, int h, int x, int y, uint16_t col)
{
    if ((unsigned)x >= (unsigned)w || (unsigned)y >= (unsigned)h) return;
    fb[(size_t)y * (size_t)w + (size_t)x] = col;
}

static void fill_span(uint16_t *fb, int w, int h, int x0, int x1, int y, uint16_t col)
{
    if (y < 0 || y >= h) return;
    x0 = clampi(x0, 0, w);
    x1 = clampi(x1, x0, w);
    if (x1 <= x0) return;
    fill_span_solid(fb + (size_t)y * (size_t)w + (size_t)x0, x1 - x0, col);
}

static void fill_rect(uint16_t *fb, int w, int h, int x0, int y0, int x1, int y1, uint16_t col)
{
    y0 = clampi(y0, 0, h);
    y1 = clampi(y1, y0, h);
    for (int y = y0; y < y1; y++) {
        fill_span(fb, w, h, x0, x1, y, col);
    }
}

static void fill_screen(uint16_t *fb, int w, int h, uint16_t col)
{
    for (int y = 0; y < h; y++) {
        fill_span_solid(fb + (size_t)y * (size_t)w, w, col);
    }
}

static int rrect_inset(int y, int y0, int y1, int rad)
{
    if (rad <= 0) return 0;
    int dy = 0;
    if (y < y0 + rad) dy = (y0 + rad) - y;
    else if (y >= y1 - rad) dy = y - (y1 - rad - 1);
    else return 0;
    if (dy > rad) dy = rad;
    const int dx = isqrt_i(rad * rad - dy * dy);
    int inset = rad - dx;
    if (inset < 0) inset = 0;
    return inset;
}

static void fill_rrect(uint16_t *fb, int w, int h,
                       int x0, int y0, int x1, int y1, int rad, uint16_t col)
{
    if (x1 <= x0 || y1 <= y0) return;
    const int bw = x1 - x0;
    const int bh = y1 - y0;
    if (rad * 2 > bw) rad = bw / 2;
    if (rad * 2 > bh) rad = bh / 2;
    if (rad < 0) rad = 0;
    const int ya = clampi(y0, 0, h);
    const int yb = clampi(y1, ya, h);
    for (int y = ya; y < yb; y++) {
        const int inset = rrect_inset(y, y0, y1, rad);
        fill_span(fb, w, h, x0 + inset, x1 - inset, y, col);
    }
}

static void fill_rrect_border(uint16_t *fb, int w, int h,
                              int x0, int y0, int x1, int y1, int rad,
                              uint16_t fill, uint16_t border, int bw)
{
    fill_rrect(fb, w, h, x0, y0, x1, y1, rad, border);
    if (bw < 1) bw = 1;
    fill_rrect(fb, w, h, x0 + bw, y0 + bw, x1 - bw, y1 - bw,
               rad > bw ? rad - bw : 0, fill);
}

static void fill_circle(uint16_t *fb, int w, int h, int cx, int cy, int r, uint16_t col)
{
    if (r <= 0) return;
    const int y0 = clampi(cy - r, 0, h);
    const int y1 = clampi(cy + r + 1, y0, h);
    const int r2 = r * r;
    for (int y = y0; y < y1; y++) {
        const int dy = y - cy;
        const int dx = isqrt_i(r2 - dy * dy);
        fill_span(fb, w, h, cx - dx, cx + dx + 1, y, col);
    }
}

static void draw_line(uint16_t *fb, int w, int h,
                      int x0, int y0, int x1, int y1, int thick, uint16_t col)
{
    const int dx = (x1 > x0) ? (x1 - x0) : (x0 - x1);
    const int dy = (y1 > y0) ? (y1 - y0) : (y0 - y1);
    const int sx = (x0 < x1) ? 1 : -1;
    const int sy = (y0 < y1) ? 1 : -1;
    int err = dx - dy;
    const int rad = thick > 1 ? thick / 2 : 0;
    for (;;) {
        if (rad <= 0) put_px(fb, w, h, x0, y0, col);
        else fill_circle(fb, w, h, x0, y0, rad, col);
        if (x0 == x1 && y0 == y1) break;
        const int e2 = err * 2;
        if (e2 > -dy) {
            err -= dy;
            x0 += sx;
        }
        if (e2 < dx) {
            err += dx;
            y0 += sy;
        }
    }
}

static void draw_ring(uint16_t *fb, int w, int h, int cx, int cy, int r, int thick, uint16_t col)
{
    if (r <= 0) return;
    const int r_out = r;
    const int r_in = (r > thick) ? (r - thick) : 0;
    const int y0 = clampi(cy - r_out, 0, h);
    const int y1 = clampi(cy + r_out + 1, y0, h);
    const int ro2 = r_out * r_out;
    const int ri2 = r_in * r_in;
    for (int y = y0; y < y1; y++) {
        const int dy = y - cy;
        const int dxo = isqrt_i(ro2 - dy * dy);
        int dxi = 0;
        if (r_in > 0 && (dy * dy) < ri2) dxi = isqrt_i(ri2 - dy * dy);
        fill_span(fb, w, h, cx - dxo, cx - dxi, y, col);
        fill_span(fb, w, h, cx + dxi + (dxi > 0 ? 1 : 0), cx + dxo + 1, y, col);
        if (r_in <= 0 || (dy * dy) >= ri2) {
            fill_span(fb, w, h, cx - dxo, cx + dxo + 1, y, col);
        }
    }
}

static uint32_t lift_rgb(uint32_t rgb, int delta)
{
    int r = clampi((int)((rgb >> 16) & 0xFFu) + delta, 0, 255);
    int g = clampi((int)((rgb >> 8) & 0xFFu) + delta, 0, 255);
    int b = clampi((int)(rgb & 0xFFu) + delta, 0, 255);
    return ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

static void draw_centered_str(uint16_t *fb, int w, int h, int x0, int x1, int y,
                              const char *str, int scale, uint32_t fg)
{
    if (str == NULL || str[0] == '\0') return;
    const int tw = face_text_measure_str(str, scale);
    const int tx = x0 + ((x1 - x0) - tw) / 2;
    face_text_draw_str(fb, w, h, tx, y, str, scale, fg, 255);
}

/* ---- procedural vector icons, origin = squircle center ---- */

static void icon_radar(uint16_t *fb, int w, int h, int cx, int cy, uint16_t ink)
{
    draw_ring(fb, w, h, cx, cy, 22, 2, ink);
    draw_ring(fb, w, h, cx, cy, 14, 2, ink);
    draw_ring(fb, w, h, cx, cy, 6, 2, ink);
    draw_line(fb, w, h, cx, cy, cx + 16, cy - 14, 2, ink);
    fill_circle(fb, w, h, cx, cy, 3, ink);
    fill_circle(fb, w, h, cx + 10, cy - 8, 2, ink);
}

static void icon_world(uint16_t *fb, int w, int h, int cx, int cy, uint16_t ink)
{
    draw_ring(fb, w, h, cx, cy, 22, 2, ink);
    draw_ring(fb, w, h, cx, cy, 10, 2, ink);
    draw_line(fb, w, h, cx - 22, cy, cx + 22, cy, 2, ink);
    draw_line(fb, w, h, cx, cy - 22, cx, cy + 22, 2, ink);
    draw_line(fb, w, h, cx - 18, cy - 10, cx + 18, cy - 10, 1, ink);
    draw_line(fb, w, h, cx - 18, cy + 10, cx + 18, cy + 10, 1, ink);
}

static void icon_canvas(uint16_t *fb, int w, int h, int cx, int cy, uint16_t ink, uint16_t bg)
{
    fill_rrect_border(fb, w, h, cx - 20, cy - 16, cx + 16, cy + 18, 4, bg, ink, 2);
    draw_line(fb, w, h, cx - 14, cy + 10, cx + 8, cy - 12, 3, ink);
    fill_circle(fb, w, h, cx + 12, cy - 14, 4, ink);
}

static void icon_camera(uint16_t *fb, int w, int h, int cx, int cy, uint16_t ink, uint16_t bg)
{
    fill_rrect(fb, w, h, cx - 20, cy - 10, cx + 20, cy + 16, 5, ink);
    fill_rrect(fb, w, h, cx - 8, cy - 16, cx + 6, cy - 8, 3, ink);
    fill_circle(fb, w, h, cx, cy + 3, 8, bg);
    draw_ring(fb, w, h, cx, cy + 3, 8, 2, ink);
    fill_circle(fb, w, h, cx + 13, cy - 4, 2, bg);
}

static void icon_mirror(uint16_t *fb, int w, int h, int cx, int cy, uint16_t ink)
{
    draw_ring(fb, w, h, cx, cy - 2, 18, 3, ink);
    fill_circle(fb, w, h, cx, cy - 2, 12, ink);
    fill_circle(fb, w, h, cx - 4, cy - 6, 4, rgb_to_565(0xE2E8F0u));
    fill_rect(fb, w, h, cx - 3, cy + 16, cx + 3, cy + 24, ink);
    fill_rect(fb, w, h, cx - 10, cy + 22, cx + 10, cy + 26, ink);
}

static void icon_mind(uint16_t *fb, int w, int h, int cx, int cy, uint16_t ink, uint16_t bg)
{
    fill_circle(fb, w, h, cx - 8, cy - 6, 12, ink);
    fill_circle(fb, w, h, cx + 8, cy - 6, 12, ink);
    fill_circle(fb, w, h, cx - 10, cy + 6, 10, ink);
    fill_circle(fb, w, h, cx + 10, cy + 6, 10, ink);
    fill_rect(fb, w, h, cx - 2, cy - 16, cx + 2, cy + 16, bg);
    draw_line(fb, w, h, cx - 12, cy - 4, cx - 6, cy + 2, 2, bg);
    draw_line(fb, w, h, cx + 12, cy - 4, cx + 6, cy + 2, 2, bg);
    draw_line(fb, w, h, cx - 10, cy + 8, cx - 4, cy + 4, 2, bg);
    draw_line(fb, w, h, cx + 10, cy + 8, cx + 4, cy + 4, 2, bg);
}

static void icon_photo(uint16_t *fb, int w, int h, int cx, int cy, uint16_t ink, uint16_t bg)
{
    fill_rrect_border(fb, w, h, cx - 20, cy - 16, cx + 20, cy + 16, 4,
                      bg, ink, 2);
    fill_circle(fb, w, h, cx + 10, cy - 7, 4, ink);
    draw_line(fb, w, h, cx - 16, cy + 10, cx - 4, cy - 2, 2, ink);
    draw_line(fb, w, h, cx - 4, cy - 2, cx + 6, cy + 8, 2, ink);
    draw_line(fb, w, h, cx + 2, cy + 4, cx + 16, cy + 10, 2, ink);
}

static void icon_synth(uint16_t *fb, int w, int h, int cx, int cy, uint16_t ink)
{
    int px = cx - 22;
    int py = cy;
    for (int i = 1; i <= 22; i++) {
        const float t = (float)i / 22.0f;
        const int nx = cx - 22 + i * 2;
        const int ny = cy + (int)(sinf(t * 6.2831853f * 1.5f) * 12.0f);
        draw_line(fb, w, h, px, py, nx, ny, 2, ink);
        px = nx;
        py = ny;
    }
    fill_rect(fb, w, h, cx - 22, cy + 16, cx + 22, cy + 18, ink);
}

static void icon_sliders(uint16_t *fb, int w, int h, int cx, int cy, uint16_t ink, uint16_t bg)
{
    static const int k_knob[3] = { -8, 10, -2 };
    for (int i = 0; i < 3; i++) {
        const int y = cy - 14 + i * 14;
        fill_rect(fb, w, h, cx - 20, y, cx + 20, y + 3, ink);
        fill_circle(fb, w, h, cx + k_knob[i], y + 1, 5, ink);
        fill_circle(fb, w, h, cx + k_knob[i], y + 1, 2, bg);
    }
}

static void icon_face(uint16_t *fb, int w, int h, int cx, int cy, uint16_t ink)
{
    draw_ring(fb, w, h, cx, cy, 22, 3, ink);
    fill_circle(fb, w, h, cx - 8, cy - 5, 3, ink);
    fill_circle(fb, w, h, cx + 8, cy - 5, 3, ink);
    draw_line(fb, w, h, cx - 10, cy + 8, cx - 4, cy + 12, 2, ink);
    draw_line(fb, w, h, cx - 4, cy + 12, cx + 4, cy + 12, 2, ink);
    draw_line(fb, w, h, cx + 4, cy + 12, cx + 10, cy + 8, 2, ink);
}

static void icon_mic(uint16_t *fb, int w, int h, int cx, int cy, uint16_t ink, uint16_t bg)
{
    fill_rrect(fb, w, h, cx - 7, cy - 20, cx + 7, cy + 4, 7, ink);
    draw_ring(fb, w, h, cx, cy + 2, 13, 2, ink);
    fill_rect(fb, w, h, cx - 14, cy - 14, cx + 14, cy + 2, bg);
    fill_rrect(fb, w, h, cx - 7, cy - 20, cx + 7, cy + 4, 7, ink);
    fill_rect(fb, w, h, cx - 2, cy + 14, cx + 2, cy + 22, ink);
    fill_rect(fb, w, h, cx - 10, cy + 20, cx + 10, cy + 23, ink);
}

static void icon_stream(uint16_t *fb, int w, int h, int cx, int cy, uint16_t ink)
{
    /* Right-pointing play triangle. */
    for (int x = 0; x <= 16; x++) {
        const int half = (16 - x) * 12 / 16;
        fill_rect(fb, w, h, cx - 18 + x, cy - half, cx - 17 + x, cy + half + 1, ink);
    }
    /* Broadcast arcs to the right of the play head. */
    for (int a = -50; a <= 50; a += 4) {
        const float rad = (float)a * 0.017453292f;
        const int x1 = cx + 6 + (int)(cosf(rad) * 12.0f);
        const int y1 = cy + (int)(sinf(rad) * 12.0f);
        const int x2 = cx + 6 + (int)(cosf(rad) * 18.0f);
        const int y2 = cy + (int)(sinf(rad) * 18.0f);
        put_px(fb, w, h, x1, y1, ink);
        put_px(fb, w, h, x1 + 1, y1, ink);
        put_px(fb, w, h, x2, y2, ink);
        put_px(fb, w, h, x2 + 1, y2, ink);
    }
}

static void icon_terminal(uint16_t *fb, int w, int h, int cx, int cy, uint16_t ink, uint16_t bg)
{
    fill_rrect_border(fb, w, h, cx - 22, cy - 16, cx + 22, cy + 16, 4,
                      bg, ink, 2);
    draw_line(fb, w, h, cx - 12, cy - 6, cx - 4, cy, 2, ink);
    draw_line(fb, w, h, cx - 4, cy, cx - 12, cy + 6, 2, ink);
    fill_rect(fb, w, h, cx + 2, cy + 6, cx + 14, cy + 9, ink);
}

static void icon_sparkle(uint16_t *fb, int w, int h, int cx, int cy, uint16_t ink)
{
    draw_line(fb, w, h, cx, cy - 20, cx, cy + 20, 3, ink);
    draw_line(fb, w, h, cx - 20, cy, cx + 20, cy, 3, ink);
    draw_line(fb, w, h, cx - 12, cy - 12, cx + 12, cy + 12, 2, ink);
    draw_line(fb, w, h, cx - 12, cy + 12, cx + 12, cy - 12, 2, ink);
    fill_circle(fb, w, h, cx, cy, 4, ink);
    fill_circle(fb, w, h, cx + 16, cy - 14, 2, ink);
}

static void icon_bell(uint16_t *fb, int w, int h, int cx, int cy, uint16_t ink)
{
    fill_circle(fb, w, h, cx, cy - 4, 14, ink);
    fill_rect(fb, w, h, cx - 14, cy - 4, cx + 14, cy + 10, ink);
    fill_rect(fb, w, h, cx - 18, cy + 8, cx + 18, cy + 12, ink);
    fill_circle(fb, w, h, cx, cy + 16, 3, ink);
    fill_rect(fb, w, h, cx - 2, cy - 20, cx + 2, cy - 16, ink);
}

static void icon_bolt(uint16_t *fb, int w, int h, int cx, int cy, uint16_t ink)
{
    draw_line(fb, w, h, cx + 6, cy - 20, cx - 8, cy - 2, 4, ink);
    draw_line(fb, w, h, cx - 8, cy - 2, cx + 4, cy - 2, 4, ink);
    draw_line(fb, w, h, cx + 4, cy - 2, cx - 6, cy + 20, 4, ink);
    fill_circle(fb, w, h, cx + 6, cy - 20, 2, ink);
    fill_circle(fb, w, h, cx - 6, cy + 20, 2, ink);
}

static void draw_icon(uint16_t *fb, int w, int h, int cx, int cy,
                      face_launcher_icon_t icon, uint16_t ink, uint16_t bg)
{
    switch (icon) {
    case FL_ICON_RADAR:    icon_radar(fb, w, h, cx, cy, ink); break;
    case FL_ICON_WORLD:    icon_world(fb, w, h, cx, cy, ink); break;
    case FL_ICON_CANVAS:   icon_canvas(fb, w, h, cx, cy, ink, bg); break;
    case FL_ICON_CAMERA:   icon_camera(fb, w, h, cx, cy, ink, bg); break;
    case FL_ICON_MIRROR:   icon_mirror(fb, w, h, cx, cy, ink); break;
    case FL_ICON_MIND:     icon_mind(fb, w, h, cx, cy, ink, bg); break;
    case FL_ICON_PHOTO:    icon_photo(fb, w, h, cx, cy, ink, bg); break;
    case FL_ICON_SYNTH:    icon_synth(fb, w, h, cx, cy, ink); break;
    case FL_ICON_SLIDERS:  icon_sliders(fb, w, h, cx, cy, ink, bg); break;
    case FL_ICON_FACE:     icon_face(fb, w, h, cx, cy, ink); break;
    case FL_ICON_MIC:      icon_mic(fb, w, h, cx, cy, ink, bg); break;
    case FL_ICON_STREAM:   icon_stream(fb, w, h, cx, cy, ink); break;
    case FL_ICON_TERMINAL: icon_terminal(fb, w, h, cx, cy, ink, bg); break;
    case FL_ICON_SPARKLE:  icon_sparkle(fb, w, h, cx, cy, ink); break;
    case FL_ICON_BELL:     icon_bell(fb, w, h, cx, cy, ink); break;
    case FL_ICON_BOLT:     icon_bolt(fb, w, h, cx, cy, ink); break;
    default:               icon_sparkle(fb, w, h, cx, cy, ink); break;
    }
}

typedef struct {
    int close_x0, close_y0, close_x1, close_y1;
    int face_x0, face_y0, face_x1, face_y1;
    int sleep_x0, sleep_y0, sleep_x1, sleep_y1;
    int prev_x0, prev_y0, prev_x1, prev_y1;
    int next_x0, next_y0, next_x1, next_y1;
    int host_x0, host_y0, host_x1, host_y1;
} la_chrome_t;

static void compute_chrome(int w, int h, la_chrome_t *c)
{
    memset(c, 0, sizeof(*c));
    c->close_x1 = w - 20;
    c->close_x0 = c->close_x1 - 108;
    c->close_y0 = 12;
    c->close_y1 = 50;

    c->face_x0 = 16;
    c->face_x1 = 128;
    c->face_y0 = h - 64;
    c->face_y1 = h - 20;

    c->sleep_x1 = w - 16;
    c->sleep_x0 = c->sleep_x1 - 112;
    c->sleep_y0 = h - 64;
    c->sleep_y1 = h - 20;

    c->prev_x0 = 144;
    c->prev_x1 = 196;
    c->prev_y0 = h - 64;
    c->prev_y1 = h - 20;

    c->next_x0 = 204;
    c->next_x1 = 256;
    c->next_y0 = h - 64;
    c->next_y1 = h - 20;

    c->host_x0 = 220;
    c->host_x1 = 348;
    c->host_y0 = 16;
    c->host_y1 = 46;
}

static bool in_rect(int x, int y, int x0, int y0, int x1, int y1)
{
    return x >= x0 && x < x1 && y >= y0 && y < y1;
}

static const char *kind_tag(face_launcher_kind_t kind)
{
    switch (kind) {
    case FL_KIND_HOST:   return "HOST";
    case FL_KIND_HYBRID: return "HYBRID";
    case FL_KIND_LOCAL:
    default:             return "LOCAL";
    }
}

static void draw_tile(const face_launcher_t *fl, uint16_t *fb, int w, int h,
                      const face_launcher_app_t *app, int slot)
{
    int x0, y0, x1, y1;
    if (!face_launcher_tile_rect(slot, w, h, &x0, &y0, &x1, &y1)) return;

    const uint32_t card = 0x0F172Au;
    const uint32_t bd = app->running ? (fl->accent_rgb ? fl->accent_rgb : 0x38BDF8u)
                                     : (fl->border_rgb ? fl->border_rgb : 0x1E293Bu);
    fill_rrect_border(fb, w, h, x0, y0, x1, y1, 16,
                      rgb_to_565(card), rgb_to_565(bd), app->running ? 3 : 2);

    const int tw = x1 - x0;
    const int th = y1 - y0;
    const int icon = (tw < 90 || th < 110) ? 48 : LA_ICON_SZ;
    const int icx = (x0 + x1) / 2;
    const int icy = y0 + 18 + icon / 2;
    const uint32_t icol = app->color_rgb ? app->color_rgb : 0x38BDF8u;
    fill_rrect(fb, w, h, icx - icon / 2, icy - icon / 2,
               icx + icon / 2, icy + icon / 2, icon / 4, rgb_to_565(icol));
    fill_rrect(fb, w, h, icx - icon / 2 + icon / 4, icy - icon / 2 + 3,
               icx + icon / 2 - icon / 4, icy - icon / 2 + 6, 2,
               rgb_to_565(lift_rgb(icol, 28)));
    draw_icon(fb, w, h, icx, icy, app->icon, rgb_to_565(0xF8FAFCu), rgb_to_565(icol));

    const uint32_t fg = fl->fg_rgb ? fl->fg_rgb : 0xF8FAFCu;
    draw_centered_str(fb, w, h, x0 + 8, x1 - 8, y1 - 28, app->label, 1, fg);

    const char *tag = (app->badge[0] != '\0') ? app->badge : kind_tag(app->kind);
    const int tag_w = face_text_measure_str(tag, 1) + 12;
    const int tag_x1 = x1 - 10;
    const int tag_x0 = tag_x1 - tag_w;
    const int tag_y0 = y0 + 8;
    fill_rrect(fb, w, h, tag_x0, tag_y0, tag_x1, tag_y0 + 18, 8,
               rgb_to_565(lift_rgb(card, 18)));
    draw_centered_str(fb, w, h, tag_x0, tag_x1, tag_y0 + 1, tag, 1, 0x94A3B8u);

    if (app->running) {
        const int pulse = ((fl->anim_ms / 400u) & 1u) ? 5 : 4;
        fill_circle(fb, w, h, x0 + 16, y0 + 16, pulse + 2, rgb_to_565(0x14532Du));
        fill_circle(fb, w, h, x0 + 16, y0 + 16, pulse, rgb_to_565(0x22C55Eu));
    }
}

static void draw_wifi_bars(uint16_t *fb, int w, int h, int x, int y_bottom,
                           int bars, uint32_t col)
{
    static const int k_h[3] = { 8, 13, 18 };
    for (int i = 0; i < 3; i++) {
        const int bx0 = x + i * 7;
        const int by0 = y_bottom - k_h[i];
        const bool on = (i < bars);
        fill_rrect(fb, w, h, bx0, by0, bx0 + 5, y_bottom, 1,
                   rgb_to_565(on ? col : 0x334155u));
    }
}

void face_launcher_draw(const face_launcher_t *fl, uint16_t *fb, int w, int h)
{
    if (fl == NULL || fb == NULL || w <= 0 || h <= 0) return;
    if (!fl->open) return;

    const uint32_t bg = fl->bg_rgb ? fl->bg_rgb : 0x080D1Au;
    const uint32_t fg = fl->fg_rgb ? fl->fg_rgb : 0xF8FAFCu;
    const uint32_t acc = fl->accent_rgb ? fl->accent_rgb : 0x38BDF8u;
    fill_screen(fb, w, h, rgb_to_565(bg));

    la_chrome_t c;
    compute_chrome(w, h, &c);

    /* Header bar */
    fill_rect(fb, w, h, 0, LA_HEADER_Y0, w, LA_HEADER_Y1, rgb_to_565(0x0B1220u));
    face_text_draw_str(fb, w, h, 24, 20, "KAGAMIAN OS", 2, fg, 255);

    const bool live = fl->host_connected;
    fill_rrect(fb, w, h, c.host_x0, c.host_y0, c.host_x1, c.host_y1, 14,
               rgb_to_565(live ? 0x14532Du : 0x1E293Bu));
    draw_centered_str(fb, w, h, c.host_x0, c.host_x1, c.host_y0 + 7,
                      live ? "HOST LIVE" : "STANDALONE", 1,
                      live ? 0x22C55Eu : 0x94A3B8u);

    if (fl->time_str[0] != '\0') {
        face_text_draw_str(fb, w, h, 368, 24, fl->time_str, 1, acc, 255);
    }

    /* Network indicator: never SSID or IP. */
    if (fl->eth_connected) {
        face_text_draw_str(fb, w, h, 470, 24, "ETH", 1, 0x22C55Eu, 255);
    } else if (fl->wifi_connected) {
        const int bars = clampi(fl->wifi_bars, 1, 3);
        uint32_t bar_col = 0xF59E0Bu;
        if (bars >= 3) bar_col = 0x22C55Eu;
        else if (bars == 2) bar_col = 0x38BDF8u;
        draw_wifi_bars(fb, w, h, 470, 42, bars, bar_col);
    } else {
        face_text_draw_str(fb, w, h, 470, 24, "OFF", 1, 0xEF4444u, 255);
    }

    if (fl->battery_present) {
        const int pct = clampi(fl->battery_pct, 0, 100);
        const uint32_t bcol = fl->battery_charging ? 0x38BDF8u
                              : (pct >= 50 ? 0x22C55Eu : (pct >= 20 ? 0xF59E0Bu : 0xEF4444u));
        const int bx = 524;
        fill_rrect_border(fb, w, h, bx, 23, bx + 24, 39, 3,
                          rgb_to_565(0x0B1220u), rgb_to_565(fg), 1);
        fill_rect(fb, w, h, bx + 24, 27, bx + 27, 35, rgb_to_565(fg));
        const int fw = (pct * 20 + 50) / 100;
        if (fw > 0) {
            fill_rrect(fb, w, h, bx + 2, 25, bx + 2 + fw, 37, 1, rgb_to_565(bcol));
        }
        char bbuf[24];
        snprintf(bbuf, sizeof(bbuf), "%s%d%% %.2fV",
                 fl->battery_charging ? "+" : "",
                 pct, (double)fl->battery_mv / 1000.0);
        face_text_draw_str(fb, w, h, bx + 34, 23, bbuf, 1, bcol, 255);
    }

    fill_rrect(fb, w, h, c.close_x0, c.close_y0, c.close_x1, c.close_y1, 12,
               rgb_to_565(0x3F1D24u));
    draw_centered_str(fb, w, h, c.close_x0, c.close_x1, c.close_y0 + 11, "CLOSE", 1, 0xFECACAu);

    /* App grid for the current page */
    const int pages = face_launcher_page_count(fl);
    int page = (int)fl->page;
    if (page >= pages) page = pages - 1;
    if (page < 0) page = 0;
    const int base = page * FACE_LAUNCHER_PER_PAGE;
    for (int slot = 0; slot < FACE_LAUNCHER_PER_PAGE; slot++) {
        const int idx = base + slot;
        if (idx >= (int)fl->count) break;
        if (!fl->apps[idx].used) continue;
        draw_tile(fl, fb, w, h, &fl->apps[idx], slot);
    }

    /* Bottom dock */
    fill_rect(fb, w, h, 0, LA_DOCK_Y0, w, h, rgb_to_565(0x0B1220u));
    fill_rrect(fb, w, h, c.face_x0, c.face_y0, c.face_x1, c.face_y1, 12,
               rgb_to_565(0x1E293Bu));
    draw_centered_str(fb, w, h, c.face_x0, c.face_x1, c.face_y0 + 14, "FACE", 1, fg);

    if (pages > 1) {
        fill_rrect(fb, w, h, c.prev_x0, c.prev_y0, c.prev_x1, c.prev_y1, 12,
                   rgb_to_565(0x1E293Bu));
        draw_centered_str(fb, w, h, c.prev_x0, c.prev_x1, c.prev_y0 + 6, "<", 2, fg);
        fill_rrect(fb, w, h, c.next_x0, c.next_y0, c.next_x1, c.next_y1, 12,
                   rgb_to_565(0x1E293Bu));
        draw_centered_str(fb, w, h, c.next_x0, c.next_x1, c.next_y0 + 6, ">", 2, fg);

        int dx = c.next_x1 + 16;
        const int dy = (c.next_y0 + c.next_y1) / 2;
        for (int i = 0; i < pages; i++) {
            fill_circle(fb, w, h, dx + 6, dy, 4,
                        rgb_to_565(i == page ? acc : 0x334155u));
            dx += 14;
        }
    }

    const char *toast = (fl->status_msg[0] != '\0') ? fl->status_msg : "Tap an icon to launch";
    draw_centered_str(fb, w, h, 270, w - 140, h - 50, toast, 1, 0xCBD5E1u);

    fill_rrect(fb, w, h, c.sleep_x0, c.sleep_y0, c.sleep_x1, c.sleep_y1, 12,
               rgb_to_565(0x1E293Bu));
    draw_centered_str(fb, w, h, c.sleep_x0, c.sleep_x1, c.sleep_y0 + 14, "SLEEP", 1, fg);
}

face_launcher_touch_t face_launcher_touch(face_launcher_t *fl, int w, int h,
                                          int x, int y, bool is_new)
{
    face_launcher_touch_t res;
    memset(&res, 0, sizeof(res));
    res.act = FL_ACT_NONE;
    res.kind = FL_KIND_LOCAL;
    if (fl == NULL || !fl->open) return res;

    res.consumed = true;
    if (!is_new) return res;

    la_chrome_t c;
    compute_chrome(w, h, &c);

    if (in_rect(x, y, c.close_x0, c.close_y0, c.close_x1, c.close_y1) ||
        in_rect(x, y, c.face_x0, c.face_y0, c.face_x1, c.face_y1)) {
        res.act = FL_ACT_CLOSE;
        return res;
    }
    if (in_rect(x, y, c.sleep_x0, c.sleep_y0, c.sleep_x1, c.sleep_y1)) {
        res.act = FL_ACT_SLEEP;
        return res;
    }

    const int pages = face_launcher_page_count(fl);
    if (pages > 1) {
        if (in_rect(x, y, c.prev_x0, c.prev_y0, c.prev_x1, c.prev_y1)) {
            res.act = FL_ACT_PREV_PAGE;
            if (fl->page > 0) fl->page--;
            else fl->page = (uint8_t)(pages - 1);
            return res;
        }
        if (in_rect(x, y, c.next_x0, c.next_y0, c.next_x1, c.next_y1)) {
            res.act = FL_ACT_NEXT_PAGE;
            fl->page = (uint8_t)(((int)fl->page + 1) % pages);
            return res;
        }
    }

    int page = (int)fl->page;
    if (page >= pages) page = pages - 1;
    const int base = page * FACE_LAUNCHER_PER_PAGE;
    for (int slot = 0; slot < FACE_LAUNCHER_PER_PAGE; slot++) {
        int x0, y0, x1, y1;
        if (!face_launcher_tile_rect(slot, w, h, &x0, &y0, &x1, &y1)) continue;
        if (!in_rect(x, y, x0, y0, x1, y1)) continue;
        const int idx = base + slot;
        if (idx >= (int)fl->count || !fl->apps[idx].used) return res;
        res.act = FL_ACT_LAUNCH;
        copy_str(res.app_id, sizeof(res.app_id), fl->apps[idx].id);
        copy_str(res.label, sizeof(res.label), fl->apps[idx].label);
        res.kind = fl->apps[idx].kind;
        res.running = fl->apps[idx].running;
        return res;
    }
    return res;
}

/* ---- JSON ---- */

static size_t json_escape(char *dst, size_t cap, const char *src)
{
    if (dst == NULL || cap == 0) return 0;
    size_t w = 0;
    if (src == NULL) {
        dst[0] = '\0';
        return 0;
    }
    for (const char *p = src; *p != '\0'; p++) {
        const unsigned char c = (unsigned char)*p;
        const char *esc = NULL;
        switch (c) {
        case '"':  esc = "\\\""; break;
        case '\\': esc = "\\\\"; break;
        case '\b': esc = "\\b"; break;
        case '\f': esc = "\\f"; break;
        case '\n': esc = "\\n"; break;
        case '\r': esc = "\\r"; break;
        case '\t': esc = "\\t"; break;
        default: break;
        }
        if (esc != NULL) {
            if (w + 2 >= cap) break;
            dst[w++] = esc[0];
            dst[w++] = esc[1];
        } else if (c < 0x20u) {
            if (w + 6 >= cap) break;
            w += (size_t)snprintf(dst + w, cap - w, "\\u%04x", (unsigned)c);
        } else {
            if (w + 1 >= cap) break;
            dst[w++] = (char)c;
        }
    }
    dst[w] = '\0';
    return w;
}

static int json_puts(char *out, size_t cap, size_t *pos, const char *s)
{
    if (out == NULL || pos == NULL || s == NULL) return -1;
    const size_t n = strlen(s);
    if (*pos + n >= cap) return -1;
    memcpy(out + *pos, s, n);
    *pos += n;
    out[*pos] = '\0';
    return 0;
}

int face_launcher_status_json(const face_launcher_t *fl, char *out, size_t cap)
{
    if (fl == NULL || out == NULL || cap < 32u) return -1;
    out[0] = '\0';
    size_t pos = 0;
    char esc_host[160];
    char esc_status[320];
    char esc_time[96];
    char esc_id[160];
    char esc_label[128];
    char esc_badge[128];
    json_escape(esc_host, sizeof(esc_host), fl->host_name);
    json_escape(esc_status, sizeof(esc_status), fl->status_msg);
    json_escape(esc_time, sizeof(esc_time), fl->time_str);

    char head[768];
    const int hn = snprintf(head, sizeof(head),
                            "{\"open\":%s,\"page\":%u,\"count\":%u,"
                            "\"host_connected\":%s,\"host_name\":\"%s\","
                            "\"status_msg\":\"%s\",\"time_str\":\"%s\","
                            "\"wifi_connected\":%s,\"eth_connected\":%s,"
                            "\"wifi_bars\":%d,\"apps\":[",
                            fl->open ? "true" : "false",
                            (unsigned)fl->page,
                            (unsigned)fl->count,
                            fl->host_connected ? "true" : "false",
                            esc_host, esc_status, esc_time,
                            fl->wifi_connected ? "true" : "false",
                            fl->eth_connected ? "true" : "false",
                            fl->wifi_bars);
    if (hn < 0 || (size_t)hn >= sizeof(head)) return -1;
    if (json_puts(out, cap, &pos, head) != 0) return -1;

    bool first = true;
    for (int i = 0; i < (int)fl->count && i < FACE_LAUNCHER_MAX_APPS; i++) {
        const face_launcher_app_t *app = &fl->apps[i];
        if (!app->used) continue;
        json_escape(esc_id, sizeof(esc_id), app->id);
        json_escape(esc_label, sizeof(esc_label), app->label);
        json_escape(esc_badge, sizeof(esc_badge), app->badge);
        char item[512];
        const int n = snprintf(item, sizeof(item),
                               "%s{\"id\":\"%s\",\"label\":\"%s\",\"badge\":\"%s\","
                               "\"kind\":\"%s\",\"icon\":\"%s\",\"color\":%lu,"
                               "\"running\":%s,\"builtin\":%s}",
                               first ? "" : ",",
                               esc_id, esc_label, esc_badge,
                               face_launcher_kind_name(app->kind),
                               face_launcher_icon_name(app->icon),
                               (unsigned long)app->color_rgb,
                               app->running ? "true" : "false",
                               app->builtin ? "true" : "false");
        if (n < 0 || (size_t)n >= sizeof(item)) return -1;
        if (json_puts(out, cap, &pos, item) != 0) return -1;
        first = false;
    }
    if (json_puts(out, cap, &pos, "]}") != 0) return -1;
    return (int)pos;
}

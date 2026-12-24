/*
 * The face application: the expression engine, the renderer and the animation
 * loop, plus the commands that drive them.
 *
 * The loop runs once per screen frame: it waits for the frame boundary, moves
 * the engine forward, draws into the frame buffer that is not being shown and,
 * if anything changed, makes that buffer the shown one. It runs on the second
 * CPU core, so that console and network traffic never stall the animation.
 */
#include "face_app.h"

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "audio.h"
#include "battery.h"
#include "bsp/touch.h"
#include "camera.h"
#include "display.h"
#include "display_stream.h"
#include "driver/jpeg_decode.h"
#include "driver/ppa.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_touch.h"
#include "esp_ota_ops.h"
#include "esp_task_wdt.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "face_core.h"
#include "face_agent.h"
#include "face_canvas.h"
#include "face_hud.h"
#include "face_launcher.h"
#include "face_mind.h"
#include "face_pack.h"
#include "face_prompt.h"
#include "face_proto.h"
#include "face_render.h"
#include "face_ruview.h"
#include "face_sense.h"
#include "face_text.h"
#include "face_vision.h"
#include "face_widget.h"
#include "face_world.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hw_expand.h"
#include "media_player.h"
#include "net_server.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "pack_storage.h"
#include "ruview_bridge.h"
#include "scrapbook.h"

#define TAG "face"

#define RENDER_CORE 1
#define RENDER_STACK_BYTES 12288

typedef struct {
    int shown;      /* frames that changed and were shown */
    int ticks;      /* frame boundaries seen */
    int64_t draw_us;
    int64_t max_draw_us;
    int64_t plate_us;
    int64_t background_us;
    int64_t disc_us;
    int64_t restore_us;
    int64_t features_us;
    int64_t show_us;
    int64_t part_us[5]; /* blush, eyes, eyebrows, mouth, mark */
    long pixels;
} figures_t;

static face_engine_t s_engine;
static face_renderer_t *s_renderer;
static uint16_t *s_front;
static uint16_t *s_back;
static volatile bool s_running;
static TaskHandle_t s_render_task;
static SemaphoreHandle_t s_render_done_sem;
static SemaphoreHandle_t s_pack_op_lock;
static portMUX_TYPE s_state_mux = portMUX_INITIALIZER_UNLOCKED;
static figures_t s_second;  /* being collected */
static figures_t s_report;  /* the last complete second */
static bool s_pattern;

/* The face engine is changed from the console as well as from the drawing
 * loop, so every use of it is done with this held. */
static SemaphoreHandle_t s_engine_lock;
static esp_lcd_touch_handle_t s_touch;
static bool s_touch_tried;
static bool s_touch_down;
static bool s_touched;
static bool s_touch_consumed;
static int s_touch_count;
static bool s_sound_enabled = false;
static face_touch_cb_t s_touch_cb;
static face_touch_event_cb_t s_touch_evt_cb;
static int64_t s_touch_down_us;
static bool s_touch_hold_fired;
static int s_touch_last_x;
static int s_touch_last_y;
static int s_touch_start_x;
static int s_touch_start_y;
static char s_touch_last_zone[24];
static uint16_t s_touch_raw_x_max;
static uint16_t s_touch_raw_y_max;

static volatile bool s_sleeping;
static bool s_world_idle_committed; /* coherent s_engine_lock mirror of idle_mode=="world" (R2-M28-M3/M4) */
static uint32_t s_sleep_mode_gen;
static bool s_wake_swallow_touch;
static uint32_t s_screen_timeout_s = 300u; /* default 5 min */
static int64_t s_last_activity_us;
static bool s_hud_open;
static bool s_hud_prefs_dirty;
static int64_t s_hud_last_touch_us;
static face_rect_t s_hud_dirty[2];
static bool s_hud_was_open[2];
static bool s_hud_pill_drawn[2];
static uint32_t s_hud_pill_net_sig[2];
static face_rect_t s_hud_pill_dirty[2];
static int s_volume_pref = AUDIO_DEFAULT_VOLUME;

/* Network status snapshot for top-right Wi-Fi pill & open HUD card (protected by s_engine_lock). */
static bool s_net_wifi_connected;
static bool s_net_eth_connected;
static int s_net_wifi_rssi;
static int s_net_wifi_bars;
static char s_net_ssid[33];
static char s_net_ip[16];

/* M17: Vision, eye contact & device-owned privacy badges */
static bool s_vision_enabled;
static bool s_eye_contact = true;
static bool s_last_present;
static bool s_vision_looking;
static int64_t s_last_vision_poll_us;
static face_presence_cb_t s_presence_cb;
static face_attention_cb_t s_attention_cb;
static face_rect_t s_priv_dirty[2];
static uint8_t s_priv_mask[2];
static uint8_t s_shown_priv_mask;

/* M19: Lazy 320x320 PiP face renderer (owned exclusively by Core 1 render_task). */
static face_renderer_t *s_pip_renderer;
static uint16_t *s_pip_fb;
static bool s_pip_need_full;
static int64_t s_pip_oom_until_us;

/* M20: Interactive touch prompt card */
static face_prompt_t s_prompt;
static face_prompt_t s_render_prompt_snap;
static uint32_t s_prompt_seq;
static uint32_t s_prompt_gen;
static uint32_t s_prompt_presented_gen;
static int64_t s_prompt_deadline_us;
static face_rect_t s_prompt_dirty[2];
static bool s_prompt_was_active[2];
static face_prompt_reply_cb_t s_prompt_reply_cb;

/* M21: Native overlay widget */
static face_widget_t s_widget;
static face_widget_t s_render_widget_snap;
static int64_t s_widget_deadline_us;
static face_rect_t s_widget_dirty[2];
static bool s_widget_was_active[2];

/* M18: Semantic agent runtime & personality profile */
static face_agent_t s_agent;
static bool s_agent_inited;
static bool s_net_ever_online;
static int64_t s_last_net_check_us;
static char s_profile_pref[24] = "companion";

/* M23–M28: PSRAM overlays, Desk World, Scrapbook viewer, Living Room Sense */
typedef enum {
    SENSE_STOPPED = 0,
    SENSE_RUNNING,
    SENSE_STOPPING,
} sense_state_t;

static SemaphoreHandle_t s_overlay_lock;
static SemaphoreHandle_t s_scrapbook_render_lock;
static SemaphoreHandle_t s_sense_ctrl_lock;
static SemaphoreHandle_t s_sense_done_sem;

static uint32_t s_lifecycle_gen;
static uint32_t s_canvas_gen;
static uint32_t s_canvas_presented_gen;
static volatile bool s_any_overlay_fast;
static volatile bool s_world_idle_fast;

static face_mind_t *s_mind;
static face_canvas_t *s_canvas;
static uint16_t *s_canvas_bg; /* Lazy 1024x600x2 PSRAM backdrop, 0 B when not in annotate */
static face_world_t *s_world;
static face_sense_t *s_sense;
static face_ruview_t *s_ruview; /* Lazy PSRAM allocation (0 B when idle/stopped) */
static face_ruview_t *s_ruview_snap; /* Draw snapshot so Core-1 never blocks Core-0 CSI */
static volatile bool s_ruview_sensing_fast;
static bool s_ruview_c6_cfg = true;
static bool s_ruview_udp_cfg = true;
static uint8_t s_ruview_hz_cfg = KAG_CSI_HZ_DEFAULT;
static bool s_ruview_promisc_cfg;
static bool s_ruview_view_3d_cfg = true;
static bool s_ruview_touch_down;
static bool s_ruview_last_present;
static bool s_ruview_last_fall;
static int64_t s_last_ruview_tick_us;

static face_launcher_t s_launcher;
static face_launcher_t s_launcher_snap;
static bool s_launcher_inited;
static volatile bool s_os_host_connected;
static volatile bool s_launcher_open_fast;
static volatile bool s_desk_look_pending;
static bool s_return_to_launcher;
static int64_t s_launcher_reopen_us;
static int64_t s_world_entered_us;

static bool s_scrapbook_showing;
static int s_scrapbook_idx;
static bool s_canvas_touch_down;
static bool s_mind_touch_down;
static bool s_mind_live_system;
static int64_t s_mind_sys_last_us;
static uint32_t s_mind_sys_step;

typedef struct {
    char pack_name[48];
    int volume;
} mind_sys_ctx_t;

static void snapshot_mind_sys_ctx(mind_sys_ctx_t *out);
static void populate_live_system_mind_locked(face_mind_t *m, const mind_sys_ctx_t *ctx, bool initial);
static void mind_open_mutate(face_mind_t *m, void *ctx);

static bool s_sense_room_sync;
static bool s_sense_acoustic;
static bool s_sense_gestures;
static bool s_sense_auto_pause_on_palm;
static float s_sense_room_luma = 0.5f;
static char s_sense_room_mood[12] = "indoor";
static char s_sense_last_gesture[16];
static TaskHandle_t s_sense_task;
static sense_state_t s_sense_state;
static uint32_t s_sense_gen;
static uint32_t s_sense_done_gen;
static volatile bool s_sense_stop_req;
static int64_t s_last_hw_mood_us;

static face_mind_tap_cb_t s_mind_tap_cb;
static face_canvas_send_cb_t s_canvas_send_cb;
static face_sense_cb_t s_sense_cb;
static face_ruview_event_cb_t s_ruview_cb;

static esp_err_t sync_camera_vision_consumer(void);
static bool sense_acoustic_stop(void);
static void ensure_launcher_inited_locked(void);
static void sync_launcher_runtime_locked(void);
static void tick_launcher_state(uint32_t dt_ms);
static void close_launcher_overlay(const char *reason, bool emit_event);
static void maybe_return_to_launcher(const char *app_id);
static esp_err_t start_camera_preview(camera_preview_mode_t mode);
static bool handle_camera_preview_touch(int sx, int sy);
static void trigger_desk_look_snap(void);
static void dispatch_launcher_app(const char *id, const char *label,
                                  face_launcher_kind_t kind, bool running);
static bool handle_launcher_touch(int w, int h, int sx, int sy, bool is_new);

static void update_overlay_fast_flags_locked(void)
{
    const bool w_act = (s_world != NULL && s_world->active);
    const bool w_idle = (s_world != NULL && strcmp(s_world->idle_mode, "world") == 0);
    const bool sb = s_scrapbook_showing;
    const bool cv = (s_canvas != NULL && s_canvas->mode != FACE_CANVAS_OFF);
    const bool md = (s_mind != NULL && s_mind->mode != FACE_MIND_OFF);
    const bool rv = (s_ruview != NULL && s_ruview->active);
    const bool la = s_launcher.open;
    s_ruview_sensing_fast = (s_ruview != NULL && s_ruview->sensing);
    s_world_idle_fast = w_idle;
    s_launcher_open_fast = la;
    s_any_overlay_fast = (w_act || sb || cv || md || rv || la);
}

#define FACE_NVS_PREFS_NS "face_prefs"

static bool is_media_active(void)
{
    media_state_t ms;
    media_player_get_state(&ms);
    return ms.active;
}

static float clamp_f(float v, float lo, float hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static bool s_clock_overlay;
static bool s_night_enabled;
static int s_night_start = 23;
static int s_night_end = 7;
static int s_night_brightness = 18;
static int s_day_brightness = 95;
static int s_applied_brightness = -1;
static int64_t s_last_clock_check_us;
static char s_clock_text[16];

/* Core-1-only cached overlay sprites & lazy ESP32-P4 PPA blend client.
 * Allocated strictly while an overlay is open/active and freed immediately on
 * close/dismiss/clear/sleep/media/OTA so steady PSRAM & SRAM delta stays +0 KB. */
typedef struct {
    uint32_t *argb;   /* 128-byte aligned PSRAM ARGB8888 buffer */
    size_t cap_bytes;
    int w;
    int h;
    uint32_t gen;
} ppa_argb_cache_t;

static face_text_sprite_t s_say_sprite;
static face_hud_sprite_t s_hud_sprite;
static face_prompt_sprite_t s_prompt_sprite;
static face_widget_sprite_t s_widget_sprite;

static ppa_client_handle_t s_ppa_blend;
static ppa_argb_cache_t s_say_ppa;
static ppa_argb_cache_t s_hud_ppa;
static ppa_argb_cache_t s_prompt_ppa;
static ppa_argb_cache_t s_widget_ppa;
static uint32_t s_say_sprite_gen;

static bool s_ota_active;
static int s_ota_percent;
static char s_ota_stage[64];
static face_rect_t s_ota_bar_dirty[2];

static void *psram_sprite_alloc(size_t bytes)
{
    void *p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(bytes);
}

static void psram_sprite_free(void *p)
{
    free(p);
}

static bool ppa_blend_ensure(void)
{
    if (s_ppa_blend != NULL) return true;
    const ppa_client_config_t cfg = {
        .oper_type = PPA_OPERATION_BLEND,
        .max_pending_trans_num = 1,
        .data_burst_length = PPA_DATA_BURST_LENGTH_64,
    };
    if (ppa_register_client(&cfg, &s_ppa_blend) != ESP_OK) {
        s_ppa_blend = NULL;
        return false;
    }
    return true;
}

static void ppa_blend_release(void)
{
    if (s_ppa_blend != NULL) {
        (void)ppa_unregister_client(s_ppa_blend);
        s_ppa_blend = NULL;
    }
}

static void ppa_argb_free(ppa_argb_cache_t *c)
{
    if (c == NULL) return;
    if (c->argb != NULL) {
        heap_caps_free(c->argb);
    }
    memset(c, 0, sizeof(*c));
}

static bool ppa_argb_sync(ppa_argb_cache_t *c, const uint16_t *rgb, const uint8_t *alpha,
                          int w, int h, uint32_t gen)
{
    if (c == NULL || rgb == NULL || alpha == NULL || w <= 0 || h <= 0 || gen == 0u) {
        return false;
    }
    if (c->argb != NULL && c->w == w && c->h == h && c->gen == gen) {
        return true; /* cache hit */
    }
    const size_t px_count = (size_t)w * (size_t)h;
    const size_t raw_bytes = px_count * sizeof(uint32_t);
    const size_t aligned_bytes = (raw_bytes + 127u) & ~(size_t)127u;
    if (c->argb == NULL || c->cap_bytes != aligned_bytes) {
        ppa_argb_free(c);
        c->argb = heap_caps_aligned_alloc(128, aligned_bytes,
                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (c->argb == NULL) {
            return false;
        }
        c->cap_bytes = aligned_bytes;
    }
    uint32_t *dst = c->argb;
    for (size_t i = 0; i < px_count; i++) {
        const uint8_t a = alpha[i];
        if (a == 0u) {
            dst[i] = 0u;
            continue;
        }
        const uint16_t p = rgb[i];
        const uint32_t r5 = (uint32_t)((p >> 11) & 0x1Fu);
        const uint32_t g6 = (uint32_t)((p >> 5)  & 0x3Fu);
        const uint32_t b5 = (uint32_t)(p         & 0x1Fu);
        const uint32_t r8 = (r5 << 3) | (r5 >> 2);
        const uint32_t g8 = (g6 << 2) | (g6 >> 4);
        const uint32_t b8 = (b5 << 3) | (b5 >> 2);
        dst[i] = ((uint32_t)a << 24) | (r8 << 16) | (g8 << 8) | b8;
    }
    c->w = w;
    c->h = h;
    c->gen = gen;
    return true;
}

/* Hardware PPA Blend of a cached 128B-aligned ARGB8888 sprite directly in-place
 * onto the RGB565 framebuffer. ESP-IDF's ppa_do_blend() syncs CPU cache only
 * over the card's dirty rows [y0..y1). Returns false on any alignment/HW error
 * so callers seamlessly fall back to the pure-C SWAR blitter. */
static bool ppa_blend_sprite_to_fb(uint16_t *fb, int sw, int sh,
                                   int sp_x0, int sp_y0,
                                   const ppa_argb_cache_t *c,
                                   uint8_t global_alpha,
                                   face_rect_t *dirty_out)
{
    if (fb == NULL || c == NULL || c->argb == NULL || global_alpha == 0u ||
        sw <= 0 || sh <= 0) {
        return false;
    }
    const size_t fb_bytes = (size_t)sw * (size_t)sh * sizeof(uint16_t);
    if ((((uintptr_t)fb & 127u) != 0u) || ((fb_bytes & 127u) != 0u)) {
        return false;
    }
    if (!ppa_blend_ensure()) {
        return false;
    }
    int x0 = sp_x0;
    int y0 = sp_y0;
    int x1 = sp_x0 + c->w;
    int y1 = sp_y0 + c->h;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > sw) x1 = sw;
    if (y1 > sh) y1 = sh;
    if (x1 <= x0 || y1 <= y0) {
        return false;
    }
    const int bw = x1 - x0;
    const int bh = y1 - y0;

    ppa_blend_oper_config_t op = {
        .in_bg = {
            .buffer = fb,
            .pic_w = (uint32_t)sw,
            .pic_h = (uint32_t)sh,
            .block_w = (uint32_t)bw,
            .block_h = (uint32_t)bh,
            .block_offset_x = (uint32_t)x0,
            .block_offset_y = (uint32_t)y0,
            .blend_cm = PPA_BLEND_COLOR_MODE_RGB565,
        },
        .in_fg = {
            .buffer = c->argb,
            .pic_w = (uint32_t)c->w,
            .pic_h = (uint32_t)c->h,
            .block_w = (uint32_t)bw,
            .block_h = (uint32_t)bh,
            .block_offset_x = (uint32_t)(x0 - sp_x0),
            .block_offset_y = (uint32_t)(y0 - sp_y0),
            .blend_cm = PPA_BLEND_COLOR_MODE_ARGB8888,
        },
        .out = {
            .buffer = fb,
            .buffer_size = (uint32_t)fb_bytes,
            .pic_w = (uint32_t)sw,
            .pic_h = (uint32_t)sh,
            .block_offset_x = (uint32_t)x0,
            .block_offset_y = (uint32_t)y0,
            .blend_cm = PPA_BLEND_COLOR_MODE_RGB565,
        },
        .bg_alpha_update_mode = PPA_ALPHA_FIX_VALUE,
        .bg_alpha_fix_val = 255,
        .fg_alpha_update_mode = (global_alpha >= 255u) ? PPA_ALPHA_NO_CHANGE : PPA_ALPHA_SCALE,
        .mode = PPA_TRANS_MODE_BLOCKING,
    };
    if (global_alpha < 255u) {
        op.fg_alpha_scale_ratio = (float)global_alpha / 256.0f;
    }
    if (ppa_do_blend(s_ppa_blend, &op) != ESP_OK) {
        return false;
    }
    if (dirty_out != NULL) {
        *dirty_out = (face_rect_t){ x0, y0, x1, y1, true };
    }
    return true;
}

static void release_all_overlay_sprites(void)
{
    if (s_say_sprite.valid || s_say_sprite.rgb != NULL || s_say_ppa.argb != NULL) {
        face_text_sprite_free(&s_say_sprite);
        ppa_argb_free(&s_say_ppa);
        s_say_sprite_gen = 0u;
    }
    if (s_hud_sprite.valid || s_hud_sprite.rgb != NULL || s_hud_ppa.argb != NULL) {
        face_hud_sprite_free(&s_hud_sprite);
        ppa_argb_free(&s_hud_ppa);
    }
    if (s_prompt_sprite.valid || s_prompt_sprite.rgb != NULL || s_prompt_ppa.argb != NULL) {
        face_prompt_sprite_free(&s_prompt_sprite);
        ppa_argb_free(&s_prompt_ppa);
    }
    if (s_widget_sprite.valid || s_widget_sprite.rgb != NULL || s_widget_ppa.argb != NULL) {
        face_widget_sprite_free(&s_widget_sprite);
        ppa_argb_free(&s_widget_ppa);
    }
    ppa_blend_release();
}

static char s_say_text[220];
static face_text_style_t s_say_style = FACE_TEXT_BUBBLE;
static int64_t s_say_start_us;
static int64_t s_say_end_us;
static bool s_say_auto_talk;
static int s_need_full_redraw;
static uint32_t s_redraw_req_gen;
static uint32_t s_redraw_ack_gen;
static face_rect_t s_text_dirty[2];

static void touch_activity_now(void)
{
    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_state_mux);
    s_last_activity_us = now;
    portEXIT_CRITICAL(&s_state_mux);
}

static int64_t get_last_activity_us(void)
{
    portENTER_CRITICAL(&s_state_mux);
    const int64_t ts = s_last_activity_us;
    portEXIT_CRITICAL(&s_state_mux);
    return ts;
}

static void request_full_redraw(void)
{
    portENTER_CRITICAL(&s_state_mux);
    s_redraw_req_gen++;
    portEXIT_CRITICAL(&s_state_mux);
}

static uint32_t get_redraw_req_gen(void)
{
    portENTER_CRITICAL(&s_state_mux);
    const uint32_t g = s_redraw_req_gen;
    portEXIT_CRITICAL(&s_state_mux);
    return g;
}

static bool rects_overlap(face_rect_t a, face_rect_t b)
{
    if (!a.valid || !b.valid) return false;
    return a.x0 < b.x1 && b.x0 < a.x1 && a.y0 < b.y1 && b.y0 < a.y1;
}

static face_pack_t *s_pack;
static face_pack_t *s_pending_pack;
static bool s_has_pending_pack;
static face_anim_player_t s_anim;
static uint32_t s_bubble_bg = 0x121724u;
static uint32_t s_bubble_border = 0x6078A0u;
static uint32_t s_bubble_fg = 0xF8FAFCu;

static void save_prefs_nvs(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(FACE_NVS_PREFS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs_open(%s) failed: %s", FACE_NVS_PREFS_NS, esp_err_to_name(err));
        return;
    }
    nvs_set_i32(h, "brightness", (int32_t)s_day_brightness);
    nvs_set_i32(h, "volume", (int32_t)s_volume_pref);
    nvs_set_u32(h, "timeout_s", s_screen_timeout_s);
    nvs_set_u8(h, "sound_auto", s_sound_enabled ? 1u : 0u);
    nvs_set_str(h, "profile", s_profile_pref);
    err = nvs_commit(h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs_commit(%s) failed: %s", FACE_NVS_PREFS_NS, esp_err_to_name(err));
    }
    nvs_close(h);
}

static void load_prefs_nvs(void)
{
    esp_err_t nerr = nvs_flash_init();
    if (nerr == ESP_ERR_NVS_NO_FREE_PAGES || nerr == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        nerr = nvs_flash_init();
    }
    if (nerr != ESP_OK) return;
    nvs_handle_t h;
    if (nvs_open(FACE_NVS_PREFS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    int32_t bl = s_day_brightness;
    int32_t vol = s_volume_pref;
    uint32_t to = s_screen_timeout_s;
    uint8_t snd = s_sound_enabled ? 1u : 0u;
    if (nvs_get_i32(h, "brightness", &bl) == ESP_OK) {
        if (bl < 5) bl = 5;
        if (bl > 100) bl = 100;
        s_day_brightness = (int)bl;
    }
    if (nvs_get_i32(h, "volume", &vol) == ESP_OK) {
        if (vol < 0) vol = 0;
        if (vol > 100) vol = 100;
        s_volume_pref = (int)vol;
    }
    if (nvs_get_u32(h, "timeout_s", &to) == ESP_OK) {
        s_screen_timeout_s = (to > 86400u) ? 86400u : to;
    }
    if (nvs_get_u8(h, "sound_auto", &snd) == ESP_OK) {
        s_sound_enabled = (snd != 0u);
    }
    char pbuf[24] = { 0 };
    size_t plen = sizeof(pbuf);
    if (nvs_get_str(h, "profile", pbuf, &plen) == ESP_OK && pbuf[0] != '\0') {
        const face_personality_id_t pid = face_agent_profile_from_name(pbuf);
        if (pid < FACE_PROF_COUNT) {
            snprintf(s_profile_pref, sizeof(s_profile_pref), "%s", face_agent_profile_name(pid));
        }
    }
    nvs_close(h);
}

static void set_hud_open_safe(bool open, bool touch_ts)
{
    if (s_engine_lock != NULL) {
        xSemaphoreTake(s_engine_lock, portMAX_DELAY);
        s_hud_open = open;
        if (touch_ts) {
            s_hud_last_touch_us = esp_timer_get_time();
        }
        xSemaphoreGive(s_engine_lock);
    } else {
        s_hud_open = open;
        if (touch_ts) {
            s_hud_last_touch_us = esp_timer_get_time();
        }
    }
}

void face_app_set_net_status(bool wifi_connected, int wifi_rssi,
                             const char *ssid, const char *ip,
                             bool eth_connected, const char *eth_ip)
{
    const int bars = face_hud_rssi_to_bars(wifi_connected, wifi_rssi);
    const char *active_ip = (eth_connected && eth_ip != NULL && eth_ip[0] != '\0')
                                ? eth_ip
                                : ((wifi_connected && ip != NULL) ? ip : "");
    const char *wifi_ssid = (wifi_connected && ssid != NULL) ? ssid : "";
    if (s_engine_lock != NULL) {
        xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    }
    s_net_wifi_connected = wifi_connected;
    s_net_eth_connected = eth_connected;
    s_net_wifi_rssi = wifi_connected ? wifi_rssi : 0;
    s_net_wifi_bars = bars;
    snprintf(s_net_ssid, sizeof(s_net_ssid), "%s", wifi_ssid);
    snprintf(s_net_ip, sizeof(s_net_ip), "%s", active_ip);
    if (s_engine_lock != NULL) {
        xSemaphoreGive(s_engine_lock);
    }
}

static void fill_hud_state_locked(face_hud_state_t *out)
{
    memset(out, 0, sizeof(*out));
    out->open = s_hud_open;
    out->brightness = s_day_brightness;
    out->volume = s_volume_pref;
    out->sound_auto = s_sound_enabled;
    out->timeout_s = s_screen_timeout_s;
    out->net_wifi_connected = s_net_wifi_connected;
    out->net_eth_connected = s_net_eth_connected;
    out->net_wifi_bars = s_net_wifi_bars;
    out->net_rssi = s_net_wifi_rssi;
    snprintf(out->net_ssid, sizeof(out->net_ssid), "%s", s_net_ssid);
    snprintf(out->net_ip, sizeof(out->net_ip), "%s", s_net_ip);
    snprintf(out->time_str, sizeof(out->time_str), "%s", s_clock_text);
    out->host_connected = s_os_host_connected;
    out->clock_overlay = s_clock_overlay;
    out->night_enabled = s_night_enabled;
    out->vision_enabled = s_vision_enabled;
    out->synth_active = audio_synth_is_active();
    out->idle_world = s_world_idle_fast;
    out->c6_csi_ready = ruview_bridge_is_c6_ready();
    out->from_launcher = s_return_to_launcher;
    out->free_psram_kb = (uint32_t)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024u);
    out->free_internal_kb = (uint32_t)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024u);
    battery_info_t bi;
    battery_get_cached(&bi);
    out->battery_present = bi.present;
    out->battery_charging = bi.charging;
    out->battery_pct = bi.percent;
    out->battery_mv = bi.voltage_mv;
    const esp_app_desc_t *desc = esp_app_get_description();
    if (desc != NULL) {
        snprintf(out->fw_version, sizeof(out->fw_version), "%s", desc->version);
    }
    if (s_pack != NULL) {
        snprintf(out->status_str, sizeof(out->status_str), "%s", s_pack->name);
        out->bg_rgb = s_pack->theme.bubble_bg;
        out->border_rgb = s_pack->theme.bubble_border;
        out->fg_rgb = s_pack->theme.bubble_fg;
        out->accent_rgb = s_pack->theme.accent_color;
    } else {
        out->bg_rgb = s_bubble_bg;
        out->border_rgb = s_bubble_border;
        out->fg_rgb = s_bubble_fg;
        out->accent_rgb = 0x38BDF8u;
    }
}

static int express_with_pack_locked(const char *name, float intensity, uint32_t hold_ms)
{
    if (s_pack != NULL) {
        const face_pack_expr_t *pe = face_pack_find_expr(s_pack, name);
        if (pe != NULL) {
            return face_express_pose(&s_engine, pe->name, &pe->pose, pe->settle_ms,
                                     pe->spring, intensity, hold_ms);
        }
    }
    return face_express(&s_engine, name, intensity, hold_ms);
}

static int set_mood_with_pack_locked(const char *name)
{
    if (s_pack != NULL) {
        const face_pack_expr_t *pe = face_pack_find_expr(s_pack, name);
        if (pe != NULL) {
            return face_set_mood_pose(&s_engine, pe->name, &pe->pose, pe->settle_ms, pe->spring);
        }
    }
    return face_set_mood(&s_engine, name);
}

static void apply_pack_mood_locked(const face_pack_t *pack)
{
    const char *m = (pack->default_mood[0] != '\0') ? pack->default_mood : "neutral";
    const face_pack_expr_t *pe = face_pack_find_expr(pack, m);
    if (pe != NULL) {
        (void)face_set_mood_pose(&s_engine, pe->name, &pe->pose, pe->settle_ms, pe->spring);
    } else if (face_set_mood(&s_engine, m) != 0) {
        (void)face_set_mood(&s_engine, "neutral");
    }
}

static void sync_bubble_colors_locked(const face_theme_t *th)
{
    s_bubble_bg = th->bubble_bg;
    s_bubble_border = th->bubble_border;
    s_bubble_fg = th->bubble_fg;
}

static const char *classify_touch_zone(int x, int y)
{
    const float w = (float)display_width();
    const float h = (float)display_height();
    const float cx = w * 0.5f;
    const float cy = h * 0.5f;
    const float r = (w < h ? w : h) * 0.44f;
    const float dx = (float)x - cx;
    const float dy = (float)y - cy;
    if (dx * dx + dy * dy > r * r) {
        return "edge";
    }
    if (dy < -r * 0.35f) {
        return "forehead";
    }
    if (dy > -r * 0.05f && dx < -r * 0.25f) {
        return "cheek_l";
    }
    if (dy > -r * 0.05f && dx > r * 0.25f) {
        return "cheek_r";
    }
    return "face";
}

static void apply_touch_track_pose_locked(bool held, float settle_ms)
{
    const face_expression_t *neutral = face_expression_find("neutral");
    if (neutral == NULL) {
        return;
    }
    face_params_t track = neutral->pose;
    track.v[FACE_EYE_OPEN_L] = 1.0f;
    track.v[FACE_EYE_OPEN_R] = 1.0f;
    track.v[FACE_EYE_SQUINT] = 0.0f;
    track.v[FACE_EYE_SCALE] = 1.08f;
    track.v[FACE_MOUTH_SMILE] = held ? 0.82f : 0.42f;
    track.v[FACE_BLUSH] = held ? 0.65f : 0.22f;
    /* Keep glow, tilt, and head offset at 0 during active drag so neither the
     * background gradient nor the 1.2 MB plate needs rebuilding per frame. */
    track.v[FACE_GLOW] = 0.0f;
    track.v[FACE_TILT] = 0.0f;
    track.v[FACE_OFFSET_X] = 0.0f;
    track.v[FACE_OFFSET_Y] = 0.0f;
    (void)face_express_pose(&s_engine, held ? "held" : "tracking",
                            &track, settle_ms, 0.0f, 1.0f, 0);
}

static void clear_all_overlay_dirty_flags(void)
{
    for (int i = 0; i < 2; i++) {
        s_text_dirty[i].valid = false;
        s_hud_dirty[i].valid = false;
        s_hud_was_open[i] = false;
        s_hud_pill_drawn[i] = false;
        s_hud_pill_net_sig[i] = 0;
        s_hud_pill_dirty[i].valid = false;
        s_priv_dirty[i].valid = false;
        s_priv_mask[i] = 0;
        s_ota_bar_dirty[i].valid = false;
        s_prompt_dirty[i].valid = false;
        s_prompt_was_active[i] = false;
        s_widget_dirty[i].valid = false;
        s_widget_was_active[i] = false;
    }
}

static void pip_renderer_destroy(void)
{
    if (s_pip_renderer != NULL) {
        fr_destroy(s_pip_renderer);
        s_pip_renderer = NULL;
    }
    if (s_pip_fb != NULL) {
        heap_caps_free(s_pip_fb);
        s_pip_fb = NULL;
    }
    s_pip_need_full = false;
    s_pip_oom_until_us = 0;
}

static void fill_pip_bg_rect(uint16_t *dst_fb, int screen_w)
{
    /* #0B1020 in RGB565 */
    const uint16_t bg565 = 0x0884u;
    for (int y = 0; y < DISPLAY_STREAM_PIP_FACE_H; y++) {
        uint16_t *row = dst_fb + (size_t)(DISPLAY_STREAM_PIP_FACE_Y + y) * (size_t)screen_w +
                        DISPLAY_STREAM_PIP_FACE_X;
        for (int x = 0; x < DISPLAY_STREAM_PIP_FACE_W; x++) {
            row[x] = bg565;
        }
    }
}

static void fill_solid_rgb565(uint16_t *fb, int w, int h, uint16_t color)
{
    const size_t total = (size_t)w * (size_t)h;
    for (size_t i = 0; i < total; i++) {
        fb[i] = color;
    }
}

static bool handle_prompt_touch(int x, int y, bool is_new)
{
    if (s_engine_lock == NULL) return false;
    face_prompt_t *p_snap = heap_caps_malloc(sizeof(*p_snap), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p_snap == NULL) p_snap = malloc(sizeof(*p_snap));
    if (p_snap == NULL) return false;

    uint32_t snap_gen = 0;
    face_prompt_reply_cb_t cb = NULL;
    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    if (!s_prompt.active || s_prompt_presented_gen != s_prompt_gen) {
        xSemaphoreGive(s_engine_lock);
        free(p_snap);
        return false;
    }
    *p_snap = s_prompt;
    snap_gen = s_prompt_gen;
    xSemaphoreGive(s_engine_lock);

    char btn_id[24] = { 0 };
    char btn_lbl[32] = { 0 };
    const bool consumed = face_prompt_touch(display_width(), display_height(), p_snap,
                                            x, y, is_new,
                                            btn_id, sizeof(btn_id),
                                            btn_lbl, sizeof(btn_lbl));
    free(p_snap);
    if (!consumed) {
        return false;
    }
    if (is_new && btn_id[0] != '\0') {
        char pid[32] = { 0 };
        int count = 0;
        bool matched = false;
        const int64_t now = esp_timer_get_time();
        xSemaphoreTake(s_engine_lock, portMAX_DELAY);
        const bool not_expired = (s_prompt.timeout_ms == 0u || s_prompt_deadline_us == 0 ||
                                  now < s_prompt_deadline_us);
        if (s_prompt.active && s_prompt_gen == snap_gen &&
            s_prompt_presented_gen == snap_gen && not_expired) {
            snprintf(pid, sizeof(pid), "%s", s_prompt.id);
            s_prompt.active = false;
            s_prompt.remaining_ms = 0u;
            s_prompt_deadline_us = 0;
            s_prompt_gen++;
            s_touch_count++;
            count = s_touch_count;
            cb = s_prompt_reply_cb;
            matched = true;
        }
        xSemaphoreGive(s_engine_lock);
        if (matched) {
            ESP_LOGI(TAG, "prompt '%s' tapped: button='%s' ('%s')", pid, btn_id, btn_lbl);
            if (cb != NULL) {
                cb(pid, btn_id, btn_lbl, false);
            }
            if (s_touch_evt_cb != NULL) {
                s_touch_evt_cb("touch", x, y, count, "prompt", 0);
            }
        }
    }
    return true;
}

/* A finger on the glass: dismiss active stream/media first, otherwise look and react. */
static void react_to_touch(int x, int y, bool is_new, bool from_poke)
{
    if (is_new && display_stream_handle_touch()) {
        request_full_redraw();
        int count = 0;
        face_touch_cb_t cb = NULL;
        xSemaphoreTake(s_engine_lock, portMAX_DELAY);
        s_touch_count++;
        count = s_touch_count;
        cb = s_touch_cb;
        xSemaphoreGive(s_engine_lock);
        if (cb != NULL) {
            cb(x, y, count, "display");
        }
        return;
    }
    if (is_new && media_player_handle_touch()) {
        int count = 0;
        face_touch_cb_t cb = NULL;
        xSemaphoreTake(s_engine_lock, portMAX_DELAY);
        s_touch_count++;
        count = s_touch_count;
        cb = s_touch_cb;
        xSemaphoreGive(s_engine_lock);
        if (cb != NULL) {
            cb(x, y, count, "media");
        }
        return;
    }
    const char *zone = classify_touch_zone(x, y);
    const float fw = (float)display_width();
    const float fh = (float)display_height();
    const float face_r = 0.45f * (fw < fh ? fw : fh);
    int count = 0;
    face_touch_cb_t cb = NULL;
    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    const float eye_y_norm = (s_pack != NULL) ? s_pack->theme.eye_y : -0.14f;
    const float eye_cy = fh * 0.5f + eye_y_norm * face_r;
    const float across = clamp_f(((float)x - fw * 0.5f) / (fw * 0.32f), -1.0f, 1.0f);
    const float down = clamp_f(((float)y - eye_cy) / (fh * 0.34f), -1.0f, 1.0f);
    face_look(&s_engine, across, down);
    if (from_poke) {
        if (is_new) {
            s_touch_count++;
            count = s_touch_count;
            cb = s_touch_cb;
            if (strcmp(zone, "forehead") == 0) {
                express_with_pack_locked("shy", 0.9f, 1500);
            } else if (strcmp(zone, "cheek_l") == 0 || strcmp(zone, "cheek_r") == 0) {
                express_with_pack_locked("love", 0.85f, 1500);
            } else {
                express_with_pack_locked("happy", 1.0f, 1500);
            }
            if (s_sound_enabled) {
                audio_play_expression_async("happy");
            }
        }
    } else {
        if (is_new) {
            s_touch_count++;
            count = s_touch_count;
            cb = s_touch_cb;
            apply_touch_track_pose_locked(false, 140.0f);
        }
    }
    xSemaphoreGive(s_engine_lock);
    if (is_new && cb != NULL) {
        cb(x, y, count, zone);
    }
    if (is_new && s_touch_evt_cb != NULL) {
        s_touch_evt_cb("touch", x, y, count, zone, 0);
    }
    if (is_new) {
        s_touch_down_us = esp_timer_get_time();
        s_touch_hold_fired = false;
        s_touch_last_x = x;
        s_touch_last_y = y;
        snprintf(s_touch_last_zone, sizeof(s_touch_last_zone), "%s", zone);
    } else if (!from_poke) {
        s_touch_last_x = x;
        s_touch_last_y = y;
    }
}

static void dispatch_ruview_action(face_ruview_action_t act)
{
    if (act == FACE_RUVIEW_ACT_SENSING) {
        bool want_sense = false;
        bool c6_on = true, udp_on = true, promisc = false;
        uint8_t hz = KAG_CSI_HZ_DEFAULT;
        if (s_overlay_lock != NULL) {
            xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
            want_sense = (s_ruview != NULL && s_ruview->sensing);
            c6_on = s_ruview_c6_cfg;
            udp_on = s_ruview_udp_cfg;
            hz = s_ruview_hz_cfg;
            promisc = s_ruview_promisc_cfg;
            update_overlay_fast_flags_locked();
            xSemaphoreGive(s_overlay_lock);
        }
        if (want_sense) {
            (void)ruview_bridge_start_sensing(c6_on, udp_on, hz, promisc);
        } else {
            (void)ruview_bridge_stop_sensing();
        }
    } else if (act == FACE_RUVIEW_ACT_VIEW3D) {
        if (s_overlay_lock != NULL) {
            xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
            if (s_ruview != NULL) {
                s_ruview_view_3d_cfg = s_ruview->view_3d;
            }
            xSemaphoreGive(s_overlay_lock);
        }
    } else if (act == FACE_RUVIEW_ACT_EXIT) {
        face_app_ruview_clear(true);
        maybe_return_to_launcher("ruview");
    }
}

static void maybe_emit_ruview_edges(bool present, bool fall_alert, int n_persons,
                                    float br_bpm, float hr_bpm, float motion_e,
                                    bool react_face)
{
    const bool arrived = present && !s_ruview_last_present;
    const bool departed = !present && s_ruview_last_present;
    const bool fell = fall_alert && !s_ruview_last_fall;
    s_ruview_last_present = present;
    s_ruview_last_fall = fall_alert;

    if (!arrived && !departed && !fell) {
        return;
    }
    const char *kind = fell ? "fall" : (arrived ? "present" : "departed");
    if (s_ruview_cb != NULL) {
        s_ruview_cb(kind, present, n_persons, fall_alert, br_bpm, hr_bpm, motion_e);
    }
    if (react_face && !s_sleeping && !s_ota_active) {
        if (fell) {
            face_app_say("Fall alert detected!", 4000, FACE_TEXT_BANNER, "surprised", false);
        } else if (arrived) {
            (void)face_app_express("curious", 0.85f, 1800, false);
        }
    }
}

static void dispatch_mind_action(const face_mind_action_t *act)
{
    if (act == NULL || act->kind == FACE_MIND_ACT_NONE) return;
    if (s_mind_tap_cb != NULL) {
        s_mind_tap_cb(act->node_id, face_mind_action_name(act->kind), act->pinned);
    }
    if (act->kind == FACE_MIND_ACT_EXIT) {
        face_app_mind_clear();
        maybe_return_to_launcher("mind");
    }
}

static void dispatch_canvas_action(face_canvas_action_t act)
{
    if (act == FACE_CANVAS_ACT_SEND) {
        char mode[16] = "draw";
        int strokes = 0, pts = 0;
        bool has_photo = false;
        if (s_overlay_lock != NULL) {
            xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
            if (s_canvas != NULL) {
                snprintf(mode, sizeof(mode), "%s", face_canvas_mode_name(s_canvas->mode));
                strokes = s_canvas->user_stroke_count;
                pts = s_canvas->user_pt_count;
                has_photo = s_canvas->has_photo;
            }
            xSemaphoreGive(s_overlay_lock);
        }
        if (s_canvas_send_cb != NULL) {
            s_canvas_send_cb(mode, strokes, pts, has_photo);
        }
    } else if (act == FACE_CANVAS_ACT_EXIT) {
        bool is_annotate = false;
        if (s_overlay_lock != NULL) {
            xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
            is_annotate = (s_canvas != NULL && s_canvas->mode == FACE_CANVAS_ANNOTATE);
            xSemaphoreGive(s_overlay_lock);
        }
        face_app_canvas_clear();
        maybe_return_to_launcher(is_annotate ? "desk_look" : "canvas");
    }
}

static bool world_is_showing_now(void)
{
    if (s_overlay_lock == NULL || !(s_any_overlay_fast || s_world_idle_fast)) return false;
    xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
    const bool active = (s_world != NULL && s_world->active);
    xSemaphoreGive(s_overlay_lock);
    if (active) return true;
    if (s_engine_lock == NULL) {
        return s_sleeping && s_world_idle_committed;
    }
    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    const bool sleep_world = s_sleeping && s_world_idle_committed;
    xSemaphoreGive(s_engine_lock);
    return sleep_world;
}

static bool handle_scrapbook_touch_action(int sx, int sy)
{
    const scrapbook_touch_action_t act = scrapbook_touch(sx, sy);
    if (act == SCRAPBOOK_TOUCH_EXIT) {
        face_app_scrapbook_close();
        maybe_return_to_launcher("scrapbook");
        return true;
    }
    if (act == SCRAPBOOK_TOUCH_PREV || act == SCRAPBOOK_TOUCH_NEXT) {
        const int cnt = scrapbook_count();
        if (cnt > 0 && s_overlay_lock != NULL) {
            xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
            if (act == SCRAPBOOK_TOUCH_PREV) {
                s_scrapbook_idx = (s_scrapbook_idx - 1 + cnt) % cnt;
            } else {
                s_scrapbook_idx = (s_scrapbook_idx + 1) % cnt;
            }
            xSemaphoreGive(s_overlay_lock);
        }
        return true;
    }
    return false;
}

static void apply_hud_action(const face_hud_result_t *hres, bool from_touch)
{
    if (hres == NULL || !hres->consumed) return;
    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    s_hud_last_touch_us = esp_timer_get_time();
    if (hres->kind == FACE_HUD_ACT_OPEN) {
        s_hud_open = true;
    } else if (hres->kind == FACE_HUD_ACT_CLOSE ||
               hres->kind == FACE_HUD_ACT_MIRROR ||
               hres->kind == FACE_HUD_ACT_LAUNCHER) {
        s_hud_open = false;
    }
    xSemaphoreGive(s_engine_lock);

    switch (hres->kind) {
    case FACE_HUD_ACT_OPEN:
        if (from_touch) {
            s_wake_swallow_touch = true; /* don't accidentally hit a slider on open drag */
        }
        break;
    case FACE_HUD_ACT_CLOSE:
        face_app_flush_prefs();
        if (from_touch) {
            s_wake_swallow_touch = true;
        }
        maybe_return_to_launcher("controls");
        break;
    case FACE_HUD_ACT_BRIGHTNESS:
        if (hres->value != s_day_brightness) {
            s_day_brightness = hres->value;
            s_applied_brightness = hres->value;
            (void)display_brightness(hres->value);
            s_hud_prefs_dirty = true;
        }
        break;
    case FACE_HUD_ACT_VOLUME:
        if (hres->value != s_volume_pref) {
            s_volume_pref = hres->value;
            (void)audio_init();
            (void)audio_set_volume(hres->value);
            s_hud_prefs_dirty = true;
        }
        break;
    case FACE_HUD_ACT_TIMEOUT:
        s_screen_timeout_s = (hres->value <= 0) ? 0u : (uint32_t)hres->value;
        save_prefs_nvs();
        break;
    case FACE_HUD_ACT_SOUND_TOGGLE:
        s_sound_enabled = !s_sound_enabled;
        save_prefs_nvs();
        break;
    case FACE_HUD_ACT_CLOCK_TOGGLE: {
        net_clock_cfg_t ccfg;
        net_clock_get(&ccfg);
        ccfg.clock_overlay = !ccfg.clock_overlay;
        (void)net_clock_set(&ccfg, true);
        break;
    }
    case FACE_HUD_ACT_NIGHT_TOGGLE: {
        net_clock_cfg_t ccfg;
        net_clock_get(&ccfg);
        ccfg.night_enabled = !ccfg.night_enabled;
        (void)net_clock_set(&ccfg, true);
        break;
    }
    case FACE_HUD_ACT_VISION_TOGGLE: {
        bool en = false;
        face_app_get_vision(&en, NULL, NULL, NULL, NULL, NULL);
        (void)face_app_set_vision(!en, true, false);
        break;
    }
    case FACE_HUD_ACT_SYNTH_TOGGLE:
        if (audio_synth_is_active()) {
            audio_synth_stop();
        } else {
            (void)audio_synth_start_ambient("lofi_hum", 0);
        }
        break;
    case FACE_HUD_ACT_IDLE_MODE_TOGGLE:
        (void)face_app_set_world(false, false, s_world_idle_fast ? "sleep" : "world", NULL);
        break;
    case FACE_HUD_ACT_MIRROR:
        face_app_flush_prefs();
        (void)face_app_set_mirror(true);
        if (from_touch) {
            s_wake_swallow_touch = true;
        }
        break;
    case FACE_HUD_ACT_SLEEP_NOW:
        face_app_flush_prefs();
        face_app_sleep();
        if (from_touch) {
            s_wake_swallow_touch = true;
        }
        break;
    case FACE_HUD_ACT_LAUNCHER:
        face_app_flush_prefs();
        s_return_to_launcher = false;
        (void)face_app_launcher_open(true);
        if (from_touch) {
            s_wake_swallow_touch = true;
        }
        break;
    default:
        break;
    }
    request_full_redraw();
}

/* Ask the touch screen whether a finger is on it (ESP-IDF v6 non-deprecated API). */
static void poll_touch(void)
{
    if (!s_touch_tried) {
        s_touch_tried = true;
        if (bsp_touch_new(NULL, &s_touch) != ESP_OK) {
            ESP_LOGW(TAG, "the touch screen did not start");
            s_touch = NULL;
        } else {
            /* This board's JD9165 panel is mounted right-way-up (unlike EK79007),
             * so undo the BSP's hardcoded mirror_x=1, mirror_y=1. */
            (void)esp_lcd_touch_set_mirror_x(s_touch, false);
            (void)esp_lcd_touch_set_mirror_y(s_touch, false);
            (void)esp_lcd_touch_set_swap_xy(s_touch, false);
            s_touch_raw_x_max = (uint16_t)display_width();
            s_touch_raw_y_max = (uint16_t)display_height();
            uint8_t cfg_xy[4] = { 0 };
            if (s_touch->io != NULL &&
                esp_lcd_panel_io_rx_param(s_touch->io, 0x8048, cfg_xy, sizeof(cfg_xy)) == ESP_OK) {
                const uint16_t rx = (uint16_t)((uint16_t)cfg_xy[0] | ((uint16_t)cfg_xy[1] << 8));
                const uint16_t ry = (uint16_t)((uint16_t)cfg_xy[2] | ((uint16_t)cfg_xy[3] << 8));
                if (rx >= 320u && rx <= 4096u && ry >= 320u && ry <= 4096u) {
                    s_touch_raw_x_max = rx;
                    s_touch_raw_y_max = ry;
                }
            }
            ESP_LOGI(TAG, "touch screen ready (unmirrored, GT911 range %ux%u -> %dx%d)",
                     (unsigned)s_touch_raw_x_max, (unsigned)s_touch_raw_y_max,
                     display_width(), display_height());
        }
    }
    if (s_touch == NULL) {
        return;
    }
    if (esp_lcd_touch_read_data(s_touch) != ESP_OK) {
        return;
    }
    esp_lcd_touch_point_data_t pts[1];
    memset(pts, 0, sizeof(pts));
    uint8_t count = 0;
    if (esp_lcd_touch_get_data(s_touch, pts, &count, 1) != ESP_OK) {
        return;
    }
    if (count == 0) {
        s_touch_down = false;
        face_app_flush_prefs();
        s_wake_swallow_touch = false;
        s_touch_consumed = false;
        if (s_canvas_touch_down) {
            s_canvas_touch_down = false;
            face_canvas_action_t cact = FACE_CANVAS_ACT_NONE;
            if (s_overlay_lock != NULL) {
                xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
                if (s_canvas != NULL && s_canvas->mode != FACE_CANVAS_OFF) {
                    cact = face_canvas_touch_up(s_canvas, s_touch_last_x, s_touch_last_y);
                }
                xSemaphoreGive(s_overlay_lock);
            }
            dispatch_canvas_action(cact);
        }
        if (s_ruview_touch_down) {
            s_ruview_touch_down = false;
            face_ruview_action_t ract = FACE_RUVIEW_ACT_NONE;
            const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000LL);
            if (s_overlay_lock != NULL) {
                xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
                if (s_ruview != NULL && s_ruview->active) {
                    ract = face_ruview_touch_up(s_ruview, s_touch_last_x, s_touch_last_y, now_ms);
                }
                xSemaphoreGive(s_overlay_lock);
            }
            dispatch_ruview_action(ract);
        }
        if (s_mind_touch_down) {
            s_mind_touch_down = false;
            face_mind_action_t mact;
            memset(&mact, 0, sizeof(mact));
            const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000LL);
            if (s_overlay_lock != NULL) {
                xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
                if (s_mind != NULL && s_mind->mode != FACE_MIND_OFF) {
                    mact = face_mind_touch_up(s_mind, s_touch_last_x, s_touch_last_y, now_ms);
                }
                xSemaphoreGive(s_overlay_lock);
            }
            dispatch_mind_action(&mact);
        }
        if (s_touched) {
            const uint32_t held_ms = (uint32_t)((esp_timer_get_time() - s_touch_down_us) / 1000LL);
            if (s_touch_evt_cb != NULL) {
                s_touch_evt_cb("touch_up", s_touch_last_x, s_touch_last_y,
                               s_touch_count, s_touch_last_zone, held_ms);
            }
            xSemaphoreTake(s_engine_lock, portMAX_DELAY);
            face_look_release(&s_engine);
            if (held_ms < 350u) {
                if (strcmp(s_touch_last_zone, "forehead") == 0) {
                    express_with_pack_locked("shy", 0.9f, 1200);
                } else if (strcmp(s_touch_last_zone, "cheek_l") == 0 ||
                           strcmp(s_touch_last_zone, "cheek_r") == 0) {
                    express_with_pack_locked("love", 0.85f, 1200);
                } else {
                    express_with_pack_locked("happy", 1.0f, 1200);
                }
                if (s_sound_enabled) {
                    audio_play_expression_async("happy");
                }
            } else if (s_engine.reaction[0] != '\0') {
                s_engine.reaction_left_ms = 1;
            }
            xSemaphoreGive(s_engine_lock);
        }
        s_touched = false;
        s_touch_hold_fired = false;
        return;
    }
    if (s_wake_swallow_touch || s_touch_consumed) {
        s_touch_down = true;
        return;
    }
    if (s_sleeping || world_is_showing_now()) {
        if (!s_sleeping && (esp_timer_get_time() - s_world_entered_us) < 350000LL) {
            s_touch_down = true;
            return;
        }
        const bool was_world_active = (!s_sleeping && world_is_showing_now());
        if (s_overlay_lock != NULL) {
            xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
            if (s_world != NULL) s_world->active = false;
            update_overlay_fast_flags_locked();
            xSemaphoreGive(s_overlay_lock);
        }
        face_app_wake();
        request_full_redraw();
        s_wake_swallow_touch = true;
        s_touch_down = true;
        if (was_world_active) {
            maybe_return_to_launcher("world");
        }
        return;
    }
    touch_activity_now();

    const int w = display_width();
    const int h = display_height();
    int sx = (int)pts[0].x;
    int sy = (int)pts[0].y;
    if (s_touch_raw_x_max > 0 && s_touch_raw_y_max > 0) {
        sx = (int)(((uint32_t)pts[0].x * (uint32_t)w + (uint32_t)(s_touch_raw_x_max / 2u)) /
                   (uint32_t)s_touch_raw_x_max);
        sy = (int)(((uint32_t)pts[0].y * (uint32_t)h + (uint32_t)(s_touch_raw_y_max / 2u)) /
                   (uint32_t)s_touch_raw_y_max);
    }
    if (sx < 0) sx = 0; else if (sx >= w) sx = w - 1;
    if (sy < 0) sy = 0; else if (sy >= h) sy = h - 1;

    const bool is_new = !s_touch_down;
    s_touch_down = true;
    if (is_new) {
        s_touch_start_x = sx;
        s_touch_start_y = sy;
    }

    /* OS launcher intercepts taps while open (before mirror/media/HUD). */
    if (s_overlay_lock != NULL && s_launcher_open_fast) {
        if ((esp_timer_get_time() - s_launcher_reopen_us) < 180000LL) {
            s_touch_consumed = true;
            s_touched = false;
            s_touch_hold_fired = false;
            return;
        }
        if (handle_launcher_touch(w, h, sx, sy, is_new)) {
            s_wake_swallow_touch = true;
            s_touch_consumed = true;
            s_touched = false;
            s_touch_hold_fired = false;
            return;
        }
    }

    if (camera_mirror_is_active()) {
        if (is_new && handle_camera_preview_touch(sx, sy)) {
            s_touch_consumed = true;
            s_touched = false;
            s_touch_hold_fired = false;
        }
        return;
    }

    if (display_stream_has_frame()) {
        if (is_new && display_stream_handle_touch()) {
            request_full_redraw();
            int count_now = 0;
            face_touch_cb_t cb = NULL;
            xSemaphoreTake(s_engine_lock, portMAX_DELAY);
            s_touch_count++;
            count_now = s_touch_count;
            cb = s_touch_cb;
            xSemaphoreGive(s_engine_lock);
            if (cb != NULL) {
                cb(sx, sy, count_now, "display");
            }
            maybe_return_to_launcher("screen_stream");
            s_touch_consumed = true;
            s_touched = false;
            s_touch_hold_fired = false;
        }
        return;
    }

    if (is_media_active()) {
        if (is_new && media_player_handle_touch()) {
            int count_now = 0;
            face_touch_cb_t cb = NULL;
            xSemaphoreTake(s_engine_lock, portMAX_DELAY);
            s_touch_count++;
            count_now = s_touch_count;
            cb = s_touch_cb;
            xSemaphoreGive(s_engine_lock);
            if (cb != NULL) {
                cb(sx, sy, count_now, "media");
            }
            s_touch_consumed = true;
            s_touched = false;
            s_touch_hold_fired = false;
        }
        return;
    }

    /* M27b / M24 / M23 overlays intercept taps (zero lock cost when idle). */
    if (s_overlay_lock != NULL && s_any_overlay_fast) {
        bool sb_on = false;
        xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
        sb_on = s_scrapbook_showing;
        xSemaphoreGive(s_overlay_lock);
        if (sb_on) {
            if (is_new) {
                (void)handle_scrapbook_touch_action(sx, sy);
                s_touch_consumed = true;
                s_touched = false;
                s_touch_hold_fired = false;
            }
            return;
        }

        /* M24: Shared Tactile Canvas & Desk Vision Annotation. */
        bool canvas_on = false;
        face_canvas_action_t cact = FACE_CANVAS_ACT_NONE;
        xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
        if (s_canvas != NULL && s_canvas->mode != FACE_CANVAS_OFF) {
            canvas_on = true;
            if (is_new) {
                cact = face_canvas_touch_down(s_canvas, sx, sy);
                s_canvas_touch_down = true;
            } else {
                cact = face_canvas_touch_move(s_canvas, sx, sy);
            }
        }
        xSemaphoreGive(s_overlay_lock);
        if (canvas_on) {
            s_touch_last_x = sx;
            s_touch_last_y = sy;
            if (cact == FACE_CANVAS_ACT_SEND || cact == FACE_CANVAS_ACT_EXIT) {
                s_canvas_touch_down = false;
                s_touch_consumed = true;
                dispatch_canvas_action(cact);
            }
            s_touched = false;
            s_touch_hold_fired = false;
            return;
        }

        /* M29: RuView Wi-Fi CSI Radar overlay. */
        bool rv_on = false;
        const uint32_t rv_now_ms = (uint32_t)(esp_timer_get_time() / 1000LL);
        xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
        if (s_ruview != NULL && s_ruview->active) {
            rv_on = true;
            if (is_new) {
                (void)face_ruview_touch_down(s_ruview, sx, sy, rv_now_ms);
                s_ruview_touch_down = true;
            }
        }
        xSemaphoreGive(s_overlay_lock);
        if (rv_on) {
            s_touch_last_x = sx;
            s_touch_last_y = sy;
            s_touched = false;
            s_touch_hold_fired = false;
            return;
        }

        /* M23: Glass Mind & Swarm Terrarium. */
        bool mind_on = false;
        face_mind_action_t mact;
        memset(&mact, 0, sizeof(mact));
        const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000LL);
        xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
        if (s_mind != NULL && s_mind->mode != FACE_MIND_OFF) {
            mind_on = true;
            if (is_new) {
                mact = face_mind_touch_down(s_mind, sx, sy, now_ms);
                s_mind_touch_down = true;
            } else {
                mact = face_mind_touch_move(s_mind, sx, sy, now_ms);
            }
        }
        xSemaphoreGive(s_overlay_lock);
        if (mind_on) {
            s_touch_last_x = sx;
            s_touch_last_y = sy;
            if (mact.kind != FACE_MIND_ACT_NONE) {
                if (mact.kind == FACE_MIND_ACT_EXIT) {
                    s_mind_touch_down = false;
                    s_touch_consumed = true;
                }
                dispatch_mind_action(&mact);
            }
            s_touched = false;
            s_touch_hold_fired = false;
            return;
        }
    }

    /* Interactive prompt card intercepts taps before HUD and face. */
    if (!s_ota_active) {
        if (handle_prompt_touch(sx, sy, is_new)) {
            if (is_new) {
                s_touch_consumed = true;
            }
            s_touched = false;
            s_touch_hold_fired = false;
            return;
        }
    }

    /* Controls page (when open) or top-right pills / top swipe-down (when closed). */
    if (!s_ota_active && !is_media_active()) {
        face_hud_state_t hst;
        xSemaphoreTake(s_engine_lock, portMAX_DELAY);
        fill_hud_state_locked(&hst);
        xSemaphoreGive(s_engine_lock);

        const face_hud_result_t hres = hst.open
            ? face_hud_page_touch(w, h, &hst, sx, sy, is_new, s_touch_start_x, s_touch_start_y)
            : face_hud_touch(w, h, &hst, sx, sy, is_new, s_touch_start_x, s_touch_start_y);
        if (hres.consumed) {
            apply_hud_action(&hres, true);
            s_touched = false;
            s_touch_hold_fired = false;
            return;
        }
    }

    if (is_new) {
        ESP_LOGI(TAG, "touch down: raw=(%u,%u) scaled=(%d,%d)",
                 (unsigned)pts[0].x, (unsigned)pts[0].y, sx, sy);
    }
    if (!is_new && !s_touch_hold_fired) {
        const uint32_t held_ms = (uint32_t)((esp_timer_get_time() - s_touch_down_us) / 1000LL);
        if (held_ms >= 700u) {
            s_touch_hold_fired = true;
            ESP_LOGI(TAG, "touch hold (%u ms): raw=(%u,%u) scaled=(%d,%d)",
                     (unsigned)held_ms, (unsigned)pts[0].x, (unsigned)pts[0].y, sx, sy);
            xSemaphoreTake(s_engine_lock, portMAX_DELAY);
            apply_touch_track_pose_locked(true, 220.0f);
            xSemaphoreGive(s_engine_lock);
            if (s_touch_evt_cb != NULL) {
                s_touch_evt_cb("touch_hold", sx, sy, s_touch_count, s_touch_last_zone, held_ms);
            }
        }
    }
    react_to_touch(sx, sy, is_new, false);
    s_touched = true;
}

/* Bright vertical bars, drawn into a whole frame buffer. */
static void fill_bars(uint16_t *frame)
{
    static const uint16_t bars[] = {
        0xFFFF, /* white */
        0xF800, /* red */
        0x07E0, /* green */
        0x001F, /* blue */
        0xFFE0, /* yellow */
        0xF81F, /* magenta */
        0x07FF, /* cyan */
        0x0000, /* black */
    };
    const int count = (int)(sizeof(bars) / sizeof(bars[0]));
    const int width = display_width();
    const int height = display_height();
    for (int y = 0; y < height; y++) {
        uint16_t *row = frame + (size_t)y * (size_t)width;
        for (int x = 0; x < width; x++) {
            row[x] = bars[(x * count) / width];
        }
    }
}

static uint32_t s_healthy_frames;
static int64_t s_ota_retry_after_us;
static volatile bool s_boot_healthy;
static bool s_ota_confirmed;

static void maybe_confirm_ota_boot(void)
{
    if (s_ota_confirmed) return;
    if (++s_healthy_frames < 3u) return;
    const int64_t now = esp_timer_get_time();
    if (s_ota_retry_after_us != 0 && now < s_ota_retry_after_us) return;
    const esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    if (err == ESP_OK) {
        s_ota_confirmed = true;
        s_boot_healthy = true;
        ESP_LOGI(TAG, "boot health gate passed (%lu frames); firmware marked valid",
                 (unsigned long)s_healthy_frames);
    } else {
        ESP_LOGE(TAG, "esp_ota_mark_app_valid_cancel_rollback failed: %s (will retry)",
                 esp_err_to_name(err));
        s_ota_retry_after_us = now + 1000000LL;
    }
}

static void apply_agent_plan_locked(void)
{
    if (!s_agent_inited) return;
    face_agent_render_plan_t plan;
    face_agent_resolve_plan(&s_agent, &plan);
    if (plan.mood != NULL && plan.mood[0] != '\0') {
        (void)set_mood_with_pack_locked(plan.mood);
    }
    if (plan.expr != NULL && plan.expr[0] != '\0') {
        (void)express_with_pack_locked(plan.expr, plan.intensity, plan.hold_ms);
    }
    if (plan.anim != NULL && plan.anim[0] != '\0' && s_pack != NULL) {
        (void)face_anim_player_start(&s_anim, s_pack, &s_engine, plan.anim, 1);
    }
}

static uint16_t priv_blend565(uint16_t dst, uint16_t src, int alpha)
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

static void draw_one_priv_pill(uint16_t *fb, int sw, int sh, int x0, int y0,
                               const char *label, uint32_t dot_rgb, int *next_x)
{
    const int lw = (int)strlen(label) * 8;
    const int pw = 22 + lw + 10;
    const int ph = 26;
    const int x1 = x0 + pw;
    const int y1 = y0 + ph;
    const uint16_t bg = 0x08A5u;
    const uint16_t bd = (uint16_t)((((dot_rgb >> 16) & 0xF8) << 8) | (((dot_rgb >> 8) & 0xFC) << 3) | ((dot_rgb & 0xFF) >> 3));
    for (int y = y0; y < y1 && y < sh; y++) {
        uint16_t *row = fb + (size_t)y * (size_t)sw;
        const bool ey = (y == y0 || y == y1 - 1);
        for (int x = x0; x < x1 && x < sw; x++) {
            const bool e = ey || x == x0 || x == x1 - 1;
            row[x] = e ? priv_blend565(row[x], bd, 210) : priv_blend565(row[x], bg, 200);
        }
    }
    /* Solid indicator dot */
    const int dcx = x0 + 12;
    const int dcy = y0 + ph / 2;
    for (int dy = -5; dy <= 5; dy++) {
        const int py = dcy + dy;
        if (py < 0 || py >= sh) continue;
        uint16_t *row = fb + (size_t)py * (size_t)sw;
        for (int dx = -5; dx <= 5; dx++) {
            if (dx * dx + dy * dy <= 25) {
                const int px = dcx + dx;
                if (px >= 0 && px < sw) row[px] = bd;
            }
        }
    }
    face_text_draw_str(fb, sw, sh, x0 + 22, y0 + 5, label, 1, 0xF8FAFCu, 250);
    *next_x = x1 + 8;
}

static uint8_t current_priv_mask(void)
{
    uint8_t m = 0;
    if (camera_is_active()) m |= 0x01u;
    if (audio_mic_is_active()) m |= 0x02u;
    if (s_agent_inited && s_agent.offline_active) m |= 0x04u;
    return m;
}

/* Device-owned, unhideable privacy & offline badges (top-left). */
static face_rect_t draw_privacy_badges(uint16_t *fb, int sw, int sh, uint8_t mask)
{
    face_rect_t dirty = { 0, 0, 0, 0, false };
    if (fb == NULL || mask == 0) return dirty;
    int x = 14;
    const int y = 14;
    if (mask & 0x01u) draw_one_priv_pill(fb, sw, sh, x, y, "CAM", 0x22C55Eu, &x);
    if (mask & 0x02u) draw_one_priv_pill(fb, sw, sh, x, y, "MIC", 0xEF4444u, &x);
    if (mask & 0x04u) draw_one_priv_pill(fb, sw, sh, x, y, "OFFLINE", 0xF59E0Bu, &x);
    dirty.x0 = 12;
    dirty.y0 = 12;
    dirty.x1 = (x < sw) ? x : sw;
    dirty.y1 = (y + 28 < sh) ? (y + 28) : sh;
    dirty.valid = true;
    return dirty;
}

/* Tick externally meaningful deadlines (prompt, widget, agent leases & offline
 * timer) on EVERY loop iteration across sleep, pattern, mirror, display stream,
 * media, and normal face modes. */
static void tick_background_timers(int64_t now, uint32_t real_dt_ms)
{
    bool prompt_timed_out = false;
    char timed_out_pid[32] = { 0 };
    face_prompt_reply_cb_t timeout_cb = NULL;
    int net_ev = 0;

    if (s_engine_lock != NULL) {
        bool check_net = false;
        bool online = false;
        if (s_agent_inited && (now - s_last_net_check_us) >= 1000000LL) {
            s_last_net_check_us = now;
            net_info_t ni;
            net_get_info(&ni);
            online = ni.connected || ni.eth_connected;
            if (online) s_net_ever_online = true;
            check_net = true;
        }

        xSemaphoreTake(s_engine_lock, portMAX_DELAY);
        if (s_prompt.active && s_prompt.timeout_ms > 0u && s_prompt_deadline_us > 0) {
            if (now >= s_prompt_deadline_us) {
                s_prompt.remaining_ms = 0u;
                s_prompt.active = false;
                s_prompt_deadline_us = 0;
                s_prompt_gen++;
                prompt_timed_out = true;
                snprintf(timed_out_pid, sizeof(timed_out_pid), "%s", s_prompt.id);
                timeout_cb = s_prompt_reply_cb;
            } else {
                s_prompt.remaining_ms = (uint32_t)((s_prompt_deadline_us - now + 999LL) / 1000LL);
            }
        }
        if (s_widget.kind != FACE_WIDGET_NONE && s_widget.ttl_ms > 0u && s_widget_deadline_us > 0) {
            if (now >= s_widget_deadline_us) {
                s_widget.remaining_ms = 0u;
                s_widget.kind = FACE_WIDGET_NONE;
                s_widget_deadline_us = 0;
            } else {
                s_widget.remaining_ms = (uint32_t)((s_widget_deadline_us - now + 999LL) / 1000LL);
            }
        }
        if (s_agent_inited) {
            if (check_net) {
                net_ev = face_agent_set_network(&s_agent, online || !s_net_ever_online);
            }
            bool agent_changed = false;
            const int off_ev = face_agent_tick(&s_agent, real_dt_ms, &agent_changed);
            if (off_ev == 1) net_ev = 1;
            if (agent_changed && !s_ota_active && !s_touched) {
                apply_agent_plan_locked();
            }
        }
        xSemaphoreGive(s_engine_lock);
    }

    if (prompt_timed_out) {
        ESP_LOGI(TAG, "prompt '%s' timed out", timed_out_pid);
        if (timeout_cb != NULL) {
            timeout_cb(timed_out_pid, "", "", true);
        }
    }
    if (!s_sleeping) {
        if (net_ev == 1) {
            face_app_say("Offline - local mode", 3500, FACE_TEXT_TOAST, "curious", false);
        } else if (net_ev == 2) {
            face_app_say("Back online!", 2500, FACE_TEXT_TOAST, "happy", false);
        }
    }
    if (s_ruview_sensing_fast && s_overlay_lock != NULL &&
        (now - s_last_ruview_tick_us) >= 200000LL) {
        s_last_ruview_tick_us = now;
        bool emit = false, r_pres = false, r_fall = false, r_react = false;
        int r_np = 0;
        float r_br = 0.0f, r_hr = 0.0f, r_me = 0.0f;
        xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
        if (s_ruview != NULL && s_ruview->sensing) {
            const uint32_t rnow_ms = (uint32_t)(esp_timer_get_time() / 1000LL);
            face_ruview_tick(s_ruview, rnow_ms, 200u);
            emit = true;
            r_pres = s_ruview->present;
            r_fall = s_ruview->fall_alert;
            r_np = (int)s_ruview->n_persons;
            r_br = s_ruview->breathing_bpm;
            r_hr = s_ruview->heartrate_bpm;
            r_me = s_ruview->motion_energy;
            r_react = s_ruview->react_face;
        }
        xSemaphoreGive(s_overlay_lock);
        if (emit) {
            maybe_emit_ruview_edges(r_pres, r_fall, r_np, r_br, r_hr, r_me, r_react);
        }
    }
}

static void maybe_update_vision_only(int64_t now)
{
    /* Poll vision ~10 Hz when explicit vision, room_sync, or gestures is active. */
    const bool any_vision = s_vision_enabled || s_sense_room_sync || s_sense_gestures;
    if (any_vision && !camera_mirror_is_active() &&
        !is_media_active() && !s_ota_active &&
        (now - s_last_vision_poll_us) >= 100000LL) {
        s_last_vision_poll_us = now;
        face_vision_result_t vr;
        camera_vision_get_result(&vr);

        /* M26: Track EMA room luminance & room mood whenever camera vision runs. */
        if (s_overlay_lock != NULL) {
            xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
            s_sense_room_luma = vr.room_luma;
            snprintf(s_sense_room_mood, sizeof(s_sense_room_mood), "%s",
                     vr.room_mood[0] ? vr.room_mood : face_vision_room_mood(vr.room_luma));
            xSemaphoreGive(s_overlay_lock);
        }

        if (vr.present != s_last_present) {
            s_last_present = vr.present;
            if (s_vision_enabled && s_presence_cb != NULL) {
                s_presence_cb(vr.present, vr.target_x, vr.target_y, vr.confidence);
            }
        }
        char attn_kind[16] = { 0 };
        float ax = 0.0f, ay = 0.0f, amotion = 0.0f, aconf = 0.0f;
        if (camera_vision_pop_attention(attn_kind, sizeof(attn_kind), &ax, &ay, &amotion, &aconf)) {
            ESP_LOGI(TAG, "vision attention: kind=%s pos=(%.2f,%.2f) motion=%.2f conf=%.2f",
                     attn_kind, ax, ay, amotion, aconf);
            if (s_vision_enabled && s_attention_cb != NULL) {
                s_attention_cb(attn_kind, ax, ay, amotion, aconf);
            }
            const bool is_gesture = (strcmp(attn_kind, "palm") == 0 || strcmp(attn_kind, "nod") == 0);
            if (s_sense_gestures && is_gesture) {
                float amb_db = -90.0f;
                char rm[12] = "indoor";
                if (s_overlay_lock != NULL) {
                    xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
                    snprintf(s_sense_last_gesture, sizeof(s_sense_last_gesture), "%s", attn_kind);
                    if (s_sense != NULL) amb_db = s_sense->ambient_db;
                    snprintf(rm, sizeof(rm), "%s", s_sense_room_mood);
                    xSemaphoreGive(s_overlay_lock);
                }
                if (strcmp(attn_kind, "palm") == 0 && s_sense_auto_pause_on_palm) {
                    audio_stop_playback();
                    audio_synth_stop();
                }
                if (s_sense_cb != NULL) {
                    s_sense_cb(attn_kind, "vision", aconf, amb_db, rm);
                }
            }
        }
        if (s_vision_enabled && !s_touched && s_eye_contact) {
            xSemaphoreTake(s_engine_lock, portMAX_DELAY);
            if (vr.present) {
                face_look(&s_engine, vr.target_x, vr.target_y);
                s_vision_looking = true;
            } else if (s_vision_looking) {
                face_look_release(&s_engine);
                s_vision_looking = false;
            }
            xSemaphoreGive(s_engine_lock);
        }
    }
}

/* Periodic housekeeping hoisted across Mind, Canvas, Scrapbook, World, and normal face:
 * vision gestures/room-luma (~10 Hz) plus 1 Hz clock, room-sync/night-dim brightness,
 * and inactivity timeout. Returns true if inactivity timeout transitioned to sleep. */
static bool run_periodic_housekeeping(int64_t now, bool allow_timeout)
{
    maybe_update_vision_only(now);

    if (now - s_last_clock_check_us < 1000000LL) {
        return false;
    }
    s_last_clock_check_us = now;

    /* Refresh battery ADC reading every ~5 s (cached for Core 1). */
    static int64_t s_last_bat_poll_us;
    if ((now - s_last_bat_poll_us) >= 5000000LL) {
        s_last_bat_poll_us = now;
        battery_info_t bi;
        battery_get_info(&bi);
    }

    if (allow_timeout && s_screen_timeout_s > 0u && !s_ota_active && !is_media_active() &&
        (current_priv_mask() & 0x03u) == 0u &&
        (now - get_last_activity_us()) >= (int64_t)s_screen_timeout_s * 1000000LL) {
        face_app_sleep();
        return true;
    }

    time_t tnow = time(NULL);
    struct tm tm_info;
    int hr = -1;
    if (tnow > 1700000000 && localtime_r(&tnow, &tm_info) != NULL) {
        snprintf(s_clock_text, sizeof(s_clock_text), "%02d:%02d",
                 tm_info.tm_hour, tm_info.tm_min);
        hr = tm_info.tm_hour;
    } else {
        s_clock_text[0] = '\0';
    }

    if (!s_sleeping && !s_ota_active) {
        int want_bl = -1;
        bool hysteresis = false;
        if (s_sense_room_sync) {
            float luma = 0.5f;
            if (s_overlay_lock != NULL) {
                xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
                luma = s_sense_room_luma;
                xSemaphoreGive(s_overlay_lock);
            }
            want_bl = face_sense_target_brightness(luma, hr, s_day_brightness);
            if (s_night_enabled && hr >= 0) {
                const bool in_night = (s_night_start > s_night_end)
                                          ? (hr >= s_night_start || hr < s_night_end)
                                          : (hr >= s_night_start && hr < s_night_end);
                if (in_night && want_bl > s_night_brightness) {
                    want_bl = s_night_brightness;
                }
            }
            hysteresis = true;
        } else if (s_night_enabled && hr >= 0) {
            const bool in_night = (s_night_start > s_night_end)
                                      ? (hr >= s_night_start || hr < s_night_end)
                                      : (hr >= s_night_start && hr < s_night_end);
            want_bl = in_night ? s_night_brightness : s_day_brightness;
        }
        if (want_bl >= 0) {
            if (s_engine_lock != NULL) {
                xSemaphoreTake(s_engine_lock, portMAX_DELAY);
                if (!s_sleeping && !s_ota_active &&
                    (hysteresis ? (s_applied_brightness < 0 || abs(want_bl - s_applied_brightness) >= 3)
                                : (want_bl != s_applied_brightness))) {
                    s_applied_brightness = want_bl;
                    (void)display_brightness(want_bl);
                }
                xSemaphoreGive(s_engine_lock);
            } else if (hysteresis ? (s_applied_brightness < 0 || abs(want_bl - s_applied_brightness) >= 3)
                                  : (want_bl != s_applied_brightness)) {
                s_applied_brightness = want_bl;
                (void)display_brightness(want_bl);
            }
        }
    }
    return false;
}

static void render_pip_face_into_back(uint16_t *dst_fb, int screen_w, int screen_h, uint32_t dt_ms)
{
    if (dst_fb == NULL ||
        screen_w < DISPLAY_STREAM_PIP_FACE_X + DISPLAY_STREAM_PIP_FACE_W ||
        screen_h < DISPLAY_STREAM_PIP_FACE_Y + DISPLAY_STREAM_PIP_FACE_H) {
        return;
    }

    face_params_t pose;
    face_theme_t cur_theme;
    bool theme_swapped = false;
    bool need_theme = (s_pip_renderer == NULL);

    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    if (s_has_pending_pack && s_pending_pack != NULL && s_pack != NULL) {
        *s_pack = *s_pending_pack;
        free(s_pending_pack);
        s_pending_pack = NULL;
        s_has_pending_pack = false;
        sync_bubble_colors_locked(&s_pack->theme);
        theme_swapped = true;
        need_theme = true;
        request_full_redraw();
    }
    if (need_theme) {
        if (s_pack != NULL) {
            cur_theme = s_pack->theme;
        } else {
            face_theme_init_default(&cur_theme);
        }
    }
    if (s_anim.active && s_pack != NULL) {
        (void)face_anim_player_tick(&s_anim, s_pack, &s_engine, dt_ms);
    }
    face_tick(&s_engine, dt_ms, &pose);
    xSemaphoreGive(s_engine_lock);

    if (theme_swapped && s_renderer != NULL) {
        fr_set_theme(s_renderer, &cur_theme);
    }

    if (s_pip_renderer == NULL || s_pip_fb == NULL) {
        const int64_t now = esp_timer_get_time();
        if (s_pip_oom_until_us != 0 && now < s_pip_oom_until_us) {
            fill_pip_bg_rect(dst_fb, screen_w);
            return;
        }
        pip_renderer_destroy();
        const size_t pip_bytes = (size_t)DISPLAY_STREAM_PIP_FACE_W *
                                 (size_t)DISPLAY_STREAM_PIP_FACE_H * sizeof(uint16_t);
        s_pip_fb = heap_caps_malloc(pip_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_pip_fb == NULL) {
            s_pip_fb = malloc(pip_bytes);
        }
        s_pip_renderer = fr_create(DISPLAY_STREAM_PIP_FACE_W, DISPLAY_STREAM_PIP_FACE_H);
        if (s_pip_fb == NULL || s_pip_renderer == NULL) {
            ESP_LOGW(TAG, "PiP 320x320 face renderer allocation failed; backing off 2s");
            pip_renderer_destroy();
            s_pip_oom_until_us = now + 2000000LL;
            fill_pip_bg_rect(dst_fb, screen_w);
            return;
        }
        s_pip_oom_until_us = 0;
        fr_set_buffer_count(s_pip_renderer, 1);
        fr_set_theme(s_pip_renderer, &cur_theme);
        s_pip_need_full = true;
    } else if (theme_swapped) {
        fr_set_theme(s_pip_renderer, &cur_theme);
        s_pip_need_full = true;
    }

    /* Eyes gently glance left toward the video/media viewport unless touched. */
    if (!s_touched) {
        pose.v[FACE_LOOK_X] = -0.55f;
        pose.v[FACE_LOOK_Y] = 0.0f;
    }

    if (s_pip_need_full) {
        fr_draw_full(s_pip_renderer, &pose, s_pip_fb);
        s_pip_need_full = false;
    } else {
        fr_draw_update(s_pip_renderer, &pose, s_pip_fb);
    }

    const size_t row_bytes = (size_t)DISPLAY_STREAM_PIP_FACE_W * sizeof(uint16_t);
    for (int y = 0; y < DISPLAY_STREAM_PIP_FACE_H; y++) {
        memcpy(dst_fb + (size_t)(DISPLAY_STREAM_PIP_FACE_Y + y) * (size_t)screen_w +
                   DISPLAY_STREAM_PIP_FACE_X,
               s_pip_fb + (size_t)y * (size_t)DISPLAY_STREAM_PIP_FACE_W,
               row_bytes);
    }
}

static void publish_second_report(int64_t now, int64_t *second_start,
                                  bool allow_while_sleeping, uint32_t sleep_gen)
{
    if (now - *second_start < 1000000) {
        return;
    }
    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    const bool mode_allows = !s_sleeping || (allow_while_sleeping && s_world_idle_committed);
    if (mode_allows && s_sleep_mode_gen == sleep_gen) {
        s_report = s_second;
    } else if (s_sleeping && !s_world_idle_committed) {
        memset(&s_report, 0, sizeof(s_report));
    }
    xSemaphoreGive(s_engine_lock);
    memset(&s_second, 0, sizeof(s_second));
    *second_start = now;
}

static void render_task(void *argument)
{
    (void)argument;
    /* A loop that stops making progress restarts the board instead of leaving
     * a frozen face. */
    esp_task_wdt_add(NULL);
    int frame = 0;
    int64_t last = esp_timer_get_time();
    int64_t second_start = last;
    face_params_t pose;

    bool swapped = false;
    uint32_t last_sleep_gen = 0;
    bool have_last_sleep_gen = false;

    while (s_running) {
        bool sleeping_snap = false;
        bool sleep_world_snap = false;
        uint32_t sleep_gen_snap = 0;
        xSemaphoreTake(s_engine_lock, portMAX_DELAY);
        sleeping_snap = s_sleeping;
        sleep_world_snap = s_world_idle_committed;
        sleep_gen_snap = s_sleep_mode_gen;
        xSemaphoreGive(s_engine_lock);

        if (!have_last_sleep_gen || sleep_gen_snap != last_sleep_gen) {
            memset(&s_second, 0, sizeof(s_second));
            second_start = esp_timer_get_time();
            last_sleep_gen = sleep_gen_snap;
            have_last_sleep_gen = true;
        }

        bool world_active = false;
        if (s_overlay_lock != NULL && s_any_overlay_fast) {
            xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
            world_active = (s_world != NULL && s_world->active);
            xSemaphoreGive(s_overlay_lock);
        }
        const bool sleep_dark = sleeping_snap && !sleep_world_snap;
        bool show_world = world_active || (sleeping_snap && sleep_world_snap);

        if (sleep_dark) {
            pip_renderer_destroy();
            release_all_overlay_sprites();
            memset(&s_second, 0, sizeof(s_second));
            if (s_engine_lock != NULL) {
                xSemaphoreTake(s_engine_lock, portMAX_DELAY);
                if (s_sleeping && !s_world_idle_committed) {
                    memset(&s_report, 0, sizeof(s_report));
                }
                xSemaphoreGive(s_engine_lock);
            }
            const int64_t now_sleep = esp_timer_get_time();
            const uint32_t sleep_dt_ms = (now_sleep > last) ? (uint32_t)((now_sleep - last) / 1000LL) : 0u;
            last = now_sleep;
            second_start = now_sleep;
            tick_background_timers(now_sleep, sleep_dt_ms);
            /* Never allow active camera or microphone capture to run dark without a visible privacy badge. */
            if ((current_priv_mask() & 0x03u) != 0u) {
                face_app_wake();
                esp_task_wdt_reset();
                continue;
            }
            poll_touch();
            tick_launcher_state(sleep_dt_ms);
            vTaskDelay(pdMS_TO_TICKS(50));
            second_start = esp_timer_get_time();
            esp_task_wdt_reset();
            continue;
        }
        if (!swapped) {
            if (display_wait_vsync(100) != ESP_OK) {
                ESP_LOGW(TAG, "no frame from the screen for 100 ms");
                continue;
            }
        }
        swapped = false;
        const int64_t now = esp_timer_get_time();
        const uint32_t real_dt_ms = (now > last) ? (uint32_t)((now - last) / 1000LL) : 0u;
        uint32_t dt_ms = (real_dt_ms > 250u) ? 250u : real_dt_ms;
        last = now;

        tick_background_timers(now, real_dt_ms);
        tick_launcher_state(dt_ms);

        if (s_pattern) {
            pip_renderer_destroy();
            release_all_overlay_sprites();
            fill_bars(s_back);
            const uint8_t pm = current_priv_mask();
            if (pm != 0) (void)draw_privacy_badges(s_back, display_width(), display_height(), pm);
            const int64_t show_started = esp_timer_get_time();
            if (display_show(s_back) == ESP_OK) {
                s_second.show_us += esp_timer_get_time() - show_started;
                swapped = true;
                s_shown_priv_mask = pm;
                s_need_full_redraw = 2;
                clear_all_overlay_dirty_flags();
                uint16_t *previous = s_front;
                s_front = s_back;
                s_back = previous;
                s_second.shown++;
                maybe_confirm_ota_boot();
            }
            s_second.ticks++;
            esp_task_wdt_reset();
            continue;
        }

        bool sb_showing = false;
        bool canvas_active = false;
        bool mind_active = false;
        bool ruview_active = false;
        bool launcher_active = false;
        if (s_overlay_lock != NULL && s_any_overlay_fast) {
            xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
            sb_showing = s_scrapbook_showing;
            canvas_active = (s_canvas != NULL && s_canvas->mode != FACE_CANVAS_OFF);
            mind_active = (s_mind != NULL && s_mind->mode != FACE_MIND_OFF);
            ruview_active = (s_ruview != NULL && s_ruview->active);
            launcher_active = s_launcher.open;
            xSemaphoreGive(s_overlay_lock);
        }

        /* Poll every frame while a finger is down or any interactive overlay is active,
         * and every other frame while idle on the normal face. */
        if (s_touched || show_world || camera_mirror_is_active() || display_stream_has_frame() ||
            is_media_active() || sb_showing || canvas_active || mind_active || ruview_active ||
            launcher_active || s_prompt.active || (++frame & 1) == 0) {
            poll_touch();
            /* Re-read sleep & overlay flags in case touch just woke or exited an overlay. */
            if (sleeping_snap || show_world) {
                xSemaphoreTake(s_engine_lock, portMAX_DELAY);
                sleeping_snap = s_sleeping;
                sleep_world_snap = s_world_idle_committed;
                const uint32_t new_gen = s_sleep_mode_gen;
                xSemaphoreGive(s_engine_lock);
                if (new_gen != sleep_gen_snap) {
                    memset(&s_second, 0, sizeof(s_second));
                    second_start = now;
                    sleep_gen_snap = new_gen;
                    last_sleep_gen = new_gen;
                }
            }
            if (s_overlay_lock != NULL &&
                (s_any_overlay_fast || s_world_idle_fast ||
                 show_world || sb_showing || canvas_active || mind_active || ruview_active ||
                 launcher_active)) {
                xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
                world_active = (s_world != NULL && s_world->active);
                sb_showing = s_scrapbook_showing;
                canvas_active = (s_canvas != NULL && s_canvas->mode != FACE_CANVAS_OFF);
                mind_active = (s_mind != NULL && s_mind->mode != FACE_MIND_OFF);
                ruview_active = (s_ruview != NULL && s_ruview->active);
                launcher_active = s_launcher.open;
                xSemaphoreGive(s_overlay_lock);
                show_world = world_active || (sleeping_snap && sleep_world_snap);
            }
        }

        /* Hoisted periodic housekeeping (M28-M10): keeps vision palm auto-pause,
         * room-sync/night-dim brightness, clock text, and screen timeout live
         * across Mind, Canvas, Scrapbook, World, and normal face modes. */
        if (run_periodic_housekeeping(now, !sleeping_snap && !display_stream_has_frame())) {
            esp_task_wdt_reset();
            continue;
        }

        const int back_idx = (s_back == display_frame_buffer(0)) ? 0 : 1;

        /* Kagamian OS app launcher (full-screen, drawn outside s_overlay_lock). */
        if (launcher_active && !s_ota_active && !sleeping_snap && s_overlay_lock != NULL) {
            pip_renderer_destroy();
            release_all_overlay_sprites();
            const int64_t draw_start = esp_timer_get_time();
            bool drew = false;
            xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
            if (s_launcher.open) {
                sync_launcher_runtime_locked();
                s_launcher_snap = s_launcher;
                drew = true;
            }
            xSemaphoreGive(s_overlay_lock);
            if (drew) {
                face_launcher_draw(&s_launcher_snap, s_back, display_width(), display_height());
                const uint8_t pm = current_priv_mask();
                if (pm != 0) (void)draw_privacy_badges(s_back, display_width(), display_height(), pm);
                const int64_t draw_us = esp_timer_get_time() - draw_start;
                const int64_t show_started = esp_timer_get_time();
                if (display_show(s_back) == ESP_OK) {
                    s_second.show_us += esp_timer_get_time() - show_started;
                    swapped = true;
                    s_shown_priv_mask = pm;
                    s_need_full_redraw = 2;
                    clear_all_overlay_dirty_flags();
                    uint16_t *previous = s_front;
                    s_front = s_back;
                    s_back = previous;
                    s_second.shown++;
                    maybe_confirm_ota_boot();
                }
                s_second.ticks++;
                s_second.draw_us += draw_us;
                if (draw_us > s_second.max_draw_us) s_second.max_draw_us = draw_us;
                publish_second_report(now, &second_start, false, sleep_gen_snap);
                esp_task_wdt_reset();
                continue;
            }
        }

        /* Dedicated full-screen Controls page (zero fox face underneath). */
        if (!s_ota_active && !sleeping_snap && s_hud_open &&
            !is_media_active() && !camera_mirror_is_active() && !display_stream_has_frame()) {
            pip_renderer_destroy();
            release_all_overlay_sprites();
            const int64_t draw_start = esp_timer_get_time();
            face_hud_state_t page_hst;
            bool page_open = false;
            xSemaphoreTake(s_engine_lock, portMAX_DELAY);
            page_open = s_hud_open;
            if (page_open) {
                fill_hud_state_locked(&page_hst);
            }
            xSemaphoreGive(s_engine_lock);
            if (page_open) {
                face_hud_page_draw(s_back, display_width(), display_height(), &page_hst);
                const uint8_t pm = current_priv_mask();
                if (pm != 0) (void)draw_privacy_badges(s_back, display_width(), display_height(), pm);
                const int64_t draw_us = esp_timer_get_time() - draw_start;
                const int64_t show_started = esp_timer_get_time();
                if (display_show(s_back) == ESP_OK) {
                    s_second.show_us += esp_timer_get_time() - show_started;
                    swapped = true;
                    s_shown_priv_mask = pm;
                    s_need_full_redraw = 2;
                    clear_all_overlay_dirty_flags();
                    uint16_t *previous = s_front;
                    s_front = s_back;
                    s_back = previous;
                    s_second.shown++;
                    maybe_confirm_ota_boot();
                }
                s_second.ticks++;
                s_second.draw_us += draw_us;
                if (draw_us > s_second.max_draw_us) s_second.max_draw_us = draw_us;
                publish_second_report(now, &second_start, false, sleep_gen_snap);
                esp_task_wdt_reset();
                continue;
            }
        }

        /* M27a: Living Desk World (active or idle_mode=="world" sleep). */
        if (show_world && s_overlay_lock != NULL) {
            pip_renderer_destroy();
            release_all_overlay_sprites();
            int hr = 14, mn = 0;
            time_t tnow = time(NULL);
            struct tm tm_info;
            if (tnow > 1700000000 && localtime_r(&tnow, &tm_info) != NULL) {
                hr = tm_info.tm_hour;
                mn = tm_info.tm_min;
            }
            face_world_t wsnap;
            bool have_world = false;
            xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
            if (s_world != NULL &&
                (s_world->active || (sleeping_snap && sleep_world_snap &&
                                     strcmp(s_world->idle_mode, "world") == 0))) {
                face_world_tick(s_world, dt_ms, hr, mn, s_sense_room_luma, s_last_present);
                wsnap = *s_world;
                have_world = true;
            }
            xSemaphoreGive(s_overlay_lock);

            if (have_world) {
                const int64_t draw_start = esp_timer_get_time();
                face_world_draw(&wsnap, s_back, display_width(), display_height());
                const uint8_t pm = current_priv_mask();
                if (pm != 0) (void)draw_privacy_badges(s_back, display_width(), display_height(), pm);
                const int64_t draw_us = esp_timer_get_time() - draw_start;
                const int64_t show_started = esp_timer_get_time();
                if (display_show(s_back) == ESP_OK) {
                    s_second.show_us += esp_timer_get_time() - show_started;
                    swapped = true;
                    s_shown_priv_mask = pm;
                    s_need_full_redraw = 2;
                    clear_all_overlay_dirty_flags();
                    uint16_t *previous = s_front;
                    s_front = s_back;
                    s_back = previous;
                    s_second.shown++;
                    maybe_confirm_ota_boot();
                }
                s_second.ticks++;
                s_second.draw_us += draw_us;
                if (draw_us > s_second.max_draw_us) s_second.max_draw_us = draw_us;
                publish_second_report(now, &second_start, true, sleep_gen_snap);
                esp_task_wdt_reset();
                continue;
            }
        }

        /* Live on-device camera mirror mode (never blocks on V4L2). */
        if (camera_mirror_is_active()) {
            pip_renderer_destroy();
            release_all_overlay_sprites();
            const uint8_t pm = current_priv_mask();
            bool have_mirror_frame = camera_mirror_copy_frame(s_back, display_width(), display_height());
            if (!have_mirror_frame && pm != 0 && s_shown_priv_mask != pm) {
                fill_solid_rgb565(s_back, display_width(), display_height(), 0x0884u);
                have_mirror_frame = true;
            }
            if (have_mirror_frame) {
                if (pm != 0) (void)draw_privacy_badges(s_back, display_width(), display_height(), pm);
                const int64_t show_started = esp_timer_get_time();
                if (display_show(s_back) == ESP_OK) {
                    s_second.show_us += esp_timer_get_time() - show_started;
                    swapped = true;
                    s_shown_priv_mask = pm;
                    s_need_full_redraw = 2;
                    clear_all_overlay_dirty_flags();
                    uint16_t *previous = s_front;
                    s_front = s_back;
                    s_back = previous;
                    s_second.shown++;
                    maybe_confirm_ota_boot();
                }
            }
            s_second.ticks++;
            publish_second_report(now, &second_start, false, sleep_gen_snap);
            esp_task_wdt_reset();
            continue;
        }

        /* Live inbound display streaming (:83/ws/display) — hand over only once a decoded
         * frame is actually ready so the panel never freezes on an old buffer. */
        if (display_stream_has_frame()) {
            release_all_overlay_sprites();
            bool is_pip = false;
            const uint8_t pm = current_priv_mask();
            bool have_stream_frame = display_stream_copy_frame(s_back, display_width(), display_height(), &is_pip);
            if (!have_stream_frame && s_shown_priv_mask != pm && display_stream_has_frame()) {
                /* Retry once after brief yield so privacy badge transitions (ON or OFF)
                 * redraw the static stream frame cleanly instead of wiping it (R2-X2). */
                vTaskDelay(pdMS_TO_TICKS(2));
                have_stream_frame = display_stream_copy_frame(s_back, display_width(), display_height(), &is_pip);
            }
            if (have_stream_frame) {
                if (is_pip) {
                    render_pip_face_into_back(s_back, display_width(), display_height(), dt_ms);
                } else {
                    pip_renderer_destroy();
                }
                if (pm != 0) (void)draw_privacy_badges(s_back, display_width(), display_height(), pm);
                const int64_t show_started = esp_timer_get_time();
                if (display_show(s_back) == ESP_OK) {
                    s_second.show_us += esp_timer_get_time() - show_started;
                    swapped = true;
                    s_shown_priv_mask = pm;
                    s_need_full_redraw = 2;
                    clear_all_overlay_dirty_flags();
                    uint16_t *previous = s_front;
                    s_front = s_back;
                    s_back = previous;
                    s_second.shown++;
                    maybe_confirm_ota_boot();
                }
            } else if (!display_stream_is_pip()) {
                pip_renderer_destroy();
            }
            s_second.ticks++;
            publish_second_report(now, &second_start, false, sleep_gen_snap);
            esp_task_wdt_reset();
            continue;
        }

        /* Ephemeral media (JPEG, VCAF animation, or GIF) with optional 320x320 PiP face. */
        bool media_just_ended = false;
        if (media_player_render(s_back, display_width(), display_height(), now, &media_just_ended)) {
            release_all_overlay_sprites();
            if (media_player_is_pip()) {
                render_pip_face_into_back(s_back, display_width(), display_height(), dt_ms);
            } else {
                pip_renderer_destroy();
            }
            const uint8_t pm = current_priv_mask();
            if (pm != 0) (void)draw_privacy_badges(s_back, display_width(), display_height(), pm);
            const int64_t show_started = esp_timer_get_time();
            if (display_show(s_back) == ESP_OK) {
                s_second.show_us += esp_timer_get_time() - show_started;
                swapped = true;
                s_shown_priv_mask = pm;
                s_need_full_redraw = 2;
                clear_all_overlay_dirty_flags();
                uint16_t *previous = s_front;
                s_front = s_back;
                s_back = previous;
                s_second.shown++;
                maybe_confirm_ota_boot();
            }
            s_second.ticks++;
            publish_second_report(now, &second_start, false, sleep_gen_snap);
            esp_task_wdt_reset();
            continue;
        }

        /* No PiP stream or media active: release 320x320 PiP renderer immediately (0 KB idle). */
        pip_renderer_destroy();

        /* M27b: Physical Scrapbook viewer carousel. */
        if (sb_showing && s_scrapbook_render_lock != NULL && s_overlay_lock != NULL) {
            release_all_overlay_sprites();
            bool rendered = false;
            const int64_t draw_start = esp_timer_get_time();
            xSemaphoreTake(s_scrapbook_render_lock, portMAX_DELAY);
            xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
            const bool still_on = s_scrapbook_showing;
            const int cur_idx = s_scrapbook_idx;
            xSemaphoreGive(s_overlay_lock);
            if (still_on) {
                rendered = (scrapbook_render_card(cur_idx, s_back, display_width(), display_height()) == ESP_OK);
            }
            xSemaphoreGive(s_scrapbook_render_lock);
            if (rendered) {
                const uint8_t pm = current_priv_mask();
                if (pm != 0) (void)draw_privacy_badges(s_back, display_width(), display_height(), pm);
                const int64_t draw_us = esp_timer_get_time() - draw_start;
                const int64_t show_started = esp_timer_get_time();
                if (display_show(s_back) == ESP_OK) {
                    s_second.show_us += esp_timer_get_time() - show_started;
                    swapped = true;
                    s_shown_priv_mask = pm;
                    s_need_full_redraw = 2;
                    clear_all_overlay_dirty_flags();
                    uint16_t *previous = s_front;
                    s_front = s_back;
                    s_back = previous;
                    s_second.shown++;
                    maybe_confirm_ota_boot();
                }
                s_second.ticks++;
                s_second.draw_us += draw_us;
                if (draw_us > s_second.max_draw_us) s_second.max_draw_us = draw_us;
                publish_second_report(now, &second_start, false, sleep_gen_snap);
                esp_task_wdt_reset();
                continue;
            }
        }

        /* M24: Shared Tactile Canvas & Desk Vision Annotation. */
        if (canvas_active && s_overlay_lock != NULL) {
            release_all_overlay_sprites();
            const int64_t draw_start = esp_timer_get_time();
            bool drew = false;
            uint32_t drawn_cgen = 0;
            xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
            if (s_canvas != NULL && s_canvas->mode != FACE_CANVAS_OFF) {
                face_canvas_tick(s_canvas, dt_ms);
                face_canvas_draw(s_canvas, s_back, display_width(), display_height(), s_canvas_bg);
                drawn_cgen = s_canvas_gen;
                drew = true;
            }
            xSemaphoreGive(s_overlay_lock);
            if (drew) {
                const uint8_t pm = current_priv_mask();
                if (pm != 0) (void)draw_privacy_badges(s_back, display_width(), display_height(), pm);
                const int64_t draw_us = esp_timer_get_time() - draw_start;
                const int64_t show_started = esp_timer_get_time();
                if (display_show(s_back) == ESP_OK) {
                    s_second.show_us += esp_timer_get_time() - show_started;
                    swapped = true;
                    s_shown_priv_mask = pm;
                    if (drawn_cgen != 0u) {
                        xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
                        if (s_canvas_gen == drawn_cgen) {
                            s_canvas_presented_gen = drawn_cgen;
                        }
                        xSemaphoreGive(s_overlay_lock);
                    }
                    s_need_full_redraw = 2;
                    clear_all_overlay_dirty_flags();
                    uint16_t *previous = s_front;
                    s_front = s_back;
                    s_back = previous;
                    s_second.shown++;
                    maybe_confirm_ota_boot();
                }
                s_second.ticks++;
                s_second.draw_us += draw_us;
                if (draw_us > s_second.max_draw_us) s_second.max_draw_us = draw_us;
                publish_second_report(now, &second_start, false, sleep_gen_snap);
                esp_task_wdt_reset();
                continue;
            }
        }

        /* M29: RuView Wi-Fi CSI live RF Radar & Vitals visualizer. */
        if (ruview_active && s_overlay_lock != NULL) {
            release_all_overlay_sprites();
            const int64_t draw_start = esp_timer_get_time();
            bool drew = false;
            xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
            if (s_ruview != NULL && s_ruview->active) {
                const uint32_t rnow_ms = (uint32_t)(esp_timer_get_time() / 1000LL);
                face_ruview_tick(s_ruview, rnow_ms, dt_ms);
                if (s_ruview_snap != NULL) {
                    memcpy(s_ruview_snap, s_ruview, sizeof(*s_ruview));
                    drew = true;
                }
            }
            xSemaphoreGive(s_overlay_lock);
            if (drew) {
                /* Render full 1024x600 radar OUTSIDE s_overlay_lock so Core-0
                 * C6 CSI & UDP :5005 ingestion never drops frames during redraw! */
                face_ruview_draw(s_ruview_snap, s_back, display_width(), display_height());
                const uint8_t pm = current_priv_mask();
                if (pm != 0) (void)draw_privacy_badges(s_back, display_width(), display_height(), pm);
                const int64_t draw_us = esp_timer_get_time() - draw_start;
                const int64_t show_started = esp_timer_get_time();
                if (display_show(s_back) == ESP_OK) {
                    s_second.show_us += esp_timer_get_time() - show_started;
                    swapped = true;
                    s_shown_priv_mask = pm;
                    s_need_full_redraw = 2;
                    clear_all_overlay_dirty_flags();
                    uint16_t *previous = s_front;
                    s_front = s_back;
                    s_back = previous;
                    s_second.shown++;
                    maybe_confirm_ota_boot();
                }
                s_second.ticks++;
                s_second.draw_us += draw_us;
                if (draw_us > s_second.max_draw_us) s_second.max_draw_us = draw_us;
                publish_second_report(now, &second_start, false, sleep_gen_snap);
                esp_task_wdt_reset();
                continue;
            }
        }

        /* M23: Glass Mind & Swarm Terrarium. */
        if (mind_active && s_overlay_lock != NULL) {
            release_all_overlay_sprites();
            const int64_t draw_start = esp_timer_get_time();
            const bool want_sys_refresh = s_mind_live_system &&
                                          (now - s_mind_sys_last_us) >= 1100000LL;
            mind_sys_ctx_t mctx;
            memset(&mctx, 0, sizeof(mctx));
            if (want_sys_refresh) {
                snapshot_mind_sys_ctx(&mctx);
            }
            bool drew = false;
            xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
            if (s_mind != NULL && s_mind->mode != FACE_MIND_OFF) {
                if (want_sys_refresh && s_mind_live_system && s_mind->mode == FACE_MIND_MIND) {
                    s_mind_sys_last_us = now;
                    populate_live_system_mind_locked(s_mind, &mctx, false);
                    static const char *const k_from[6] = { "p4", "c6", "p4", "p4", "cam", "p4" };
                    static const char *const k_to[6]   = { "wifi", "p4", "mem", "persona", "p4", "audio" };
                    static const char *const k_lbl[6]  = { "ws", "csi", "dma", "render", "isp", "i2s" };
                    static const uint32_t k_col[6]     = {
                        0x38BDF8u, 0x34D399u, 0xFBBF24u, 0xA78BFAu, 0x22D3EEu, 0xF472B6u
                    };
                    const uint32_t idx = s_mind_sys_step++ % 6u;
                    (void)face_mind_spawn_packet(s_mind, k_from[idx], k_to[idx],
                                                 face_mind_rgb_to_565(k_col[idx]), k_lbl[idx]);
                }
                face_mind_tick(s_mind, dt_ms);
                face_mind_draw(s_mind, s_back, display_width(), display_height());
                drew = true;
            }
            xSemaphoreGive(s_overlay_lock);
            if (drew) {
                const uint8_t pm = current_priv_mask();
                if (pm != 0) (void)draw_privacy_badges(s_back, display_width(), display_height(), pm);
                const int64_t draw_us = esp_timer_get_time() - draw_start;
                const int64_t show_started = esp_timer_get_time();
                if (display_show(s_back) == ESP_OK) {
                    s_second.show_us += esp_timer_get_time() - show_started;
                    swapped = true;
                    s_shown_priv_mask = pm;
                    s_need_full_redraw = 2;
                    clear_all_overlay_dirty_flags();
                    uint16_t *previous = s_front;
                    s_front = s_back;
                    s_back = previous;
                    s_second.shown++;
                    maybe_confirm_ota_boot();
                }
                s_second.ticks++;
                s_second.draw_us += draw_us;
                if (draw_us > s_second.max_draw_us) s_second.max_draw_us = draw_us;
                publish_second_report(now, &second_start, false, sleep_gen_snap);
                esp_task_wdt_reset();
                continue;
            }
        }

        /* Consume any cross-core full-redraw requests exclusively on Core 1. */
        const uint32_t req_gen = get_redraw_req_gen();
        if (req_gen != s_redraw_ack_gen) {
            s_redraw_ack_gen = req_gen;
            s_need_full_redraw = 2;
            clear_all_overlay_dirty_flags();
        }

        /* Snapshot active speech bubble / OTA progress / prompt / widget overlays. */
        char say_copy[220];
        say_copy[0] = '\0';
        face_text_style_t say_style = FACE_TEXT_BUBBLE;
        uint8_t say_alpha = 0;
        uint32_t b_bg = 0x121724u, b_bd = 0x6078A0u, b_fg = 0xF8FAFCu;
        bool theme_swapped = false;
        bool ota_active = false;
        int ota_pct = 0;
        face_theme_t new_theme;
        uint32_t prompt_snap_gen = 0;
        memset(&s_render_prompt_snap, 0, sizeof(s_render_prompt_snap));
        memset(&s_render_widget_snap, 0, sizeof(s_render_widget_snap));

        const int64_t draw_start = esp_timer_get_time();
        xSemaphoreTake(s_engine_lock, portMAX_DELAY);
        if (s_has_pending_pack && s_pending_pack != NULL && s_pack != NULL) {
            *s_pack = *s_pending_pack;
            free(s_pending_pack);
            s_pending_pack = NULL;
            s_has_pending_pack = false;
            new_theme = s_pack->theme;
            sync_bubble_colors_locked(&new_theme);
            theme_swapped = true;
            s_need_full_redraw = 2;
        }
        if (s_anim.active && s_pack != NULL) {
            (void)face_anim_player_tick(&s_anim, s_pack, &s_engine, dt_ms);
        }
        if (s_prompt.active) {
            s_render_prompt_snap = s_prompt;
            prompt_snap_gen = s_prompt_gen;
        }
        if (s_widget.kind != FACE_WIDGET_NONE) {
            s_render_widget_snap = s_widget;
        }
        if (s_ota_active) {
            ota_active = true;
            ota_pct = s_ota_percent;
            snprintf(say_copy, sizeof(say_copy), "%s", s_ota_stage);
            say_style = FACE_TEXT_TOAST;
            say_alpha = 245;
            b_bg = s_bubble_bg;
            b_bd = s_bubble_border;
            b_fg = s_bubble_fg;
        } else if (s_say_text[0] != '\0') {
            if (now >= s_say_end_us) {
                s_say_text[0] = '\0';
                if (s_say_auto_talk) {
                    face_set_talk(&s_engine, 0.0f);
                    s_say_auto_talk = false;
                }
            } else {
                const int64_t elapsed_us = now - s_say_start_us;
                const int64_t remain_us = s_say_end_us - now;
                int a = 255;
                if (elapsed_us < 180000LL) {
                    a = (int)((elapsed_us * 255LL) / 180000LL);
                } else if (remain_us < 350000LL) {
                    a = (int)((remain_us * 255LL) / 350000LL);
                }
                if (a < 0) a = 0;
                if (a > 255) a = 255;
                say_alpha = (uint8_t)a;
                say_style = s_say_style;
                b_bg = s_bubble_bg;
                b_bd = s_bubble_border;
                b_fg = s_bubble_fg;
                snprintf(say_copy, sizeof(say_copy), "%s", s_say_text);
                if (s_say_auto_talk) {
                    const int64_t talk_window = 1600000LL;
                    face_set_talk(&s_engine, (elapsed_us < talk_window) ? 0.55f : 0.0f);
                }
            }
        }
        if (say_alpha == 0 && s_clock_overlay && s_clock_text[0] != '\0') {
            snprintf(say_copy, sizeof(say_copy), "%s", s_clock_text);
            say_style = FACE_TEXT_TOAST;
            say_alpha = 200;
            b_bg = s_bubble_bg;
            b_bd = s_bubble_border;
            b_fg = s_bubble_fg;
        }
        face_tick(&s_engine, dt_ms, &pose);
        char hw_mood[24] = { 0 };
        char hw_act[24] = { 0 };
        const bool do_hw_mood = hw_expand_is_mood_sync_active() &&
                                (now - s_last_hw_mood_us) >= 250000LL;
        if (do_hw_mood) {
            s_last_hw_mood_us = now;
            const char *r = face_state(&s_engine);
            snprintf(hw_mood, sizeof(hw_mood), "%s", (r[0] != '\0') ? r : s_engine.mood);
            if (s_agent_inited && s_agent.active_slot >= 0 &&
                s_agent.active_slot < FACE_AGENT_MAX_SLOTS &&
                s_agent.slots[s_agent.active_slot].used) {
                snprintf(hw_act, sizeof(hw_act), "%s",
                         face_agent_activity_name(s_agent.slots[s_agent.active_slot].activity));
            }
        }
        xSemaphoreGive(s_engine_lock);

        /* M28: Lock-free instant no-op hardware hooks when opt-in expansion is disabled. */
        hw_expand_servo_track_target(pose.v[FACE_LOOK_X], pose.v[FACE_LOOK_Y]);
        if (do_hw_mood) {
            hw_expand_tick_mood(hw_mood, hw_act);
        }

        if (theme_swapped) {
            fr_set_theme(s_renderer, &new_theme);
        }

        /* Capture a single locked HUD state snapshot per frame (M9). Full-screen
         * Controls stays open until dismissed (normal screen timeout still applies). */
        face_hud_state_t hst;
        xSemaphoreTake(s_engine_lock, portMAX_DELAY);
        fill_hud_state_locked(&hst);
        xSemaphoreGive(s_engine_lock);

        const uint8_t cur_pm = current_priv_mask();
        const bool any_overlay_drawing =
            (say_alpha > 0 && say_copy[0] != '\0') || ota_active || hst.open ||
            s_render_prompt_snap.active || (s_render_widget_snap.kind != FACE_WIDGET_NONE);

        bool force_swap = false;
        if (media_just_ended || s_need_full_redraw > 0) {
            fr_draw_full(s_renderer, &pose, s_back);
            if (s_need_full_redraw > 0) {
                s_need_full_redraw--;
            }
            s_text_dirty[back_idx].valid = false;
            s_ota_bar_dirty[back_idx].valid = false;
            s_hud_dirty[back_idx].valid = false;
            s_hud_was_open[back_idx] = false;
            s_hud_pill_drawn[back_idx] = false;
            s_hud_pill_dirty[back_idx].valid = false;
            s_priv_dirty[back_idx].valid = false;
            s_priv_mask[back_idx] = 0;
            s_prompt_dirty[back_idx].valid = false;
            s_prompt_was_active[back_idx] = false;
            s_widget_dirty[back_idx].valid = false;
            s_widget_was_active[back_idx] = false;
            force_swap = true;
        } else {
            bool restore_priv = s_priv_dirty[back_idx].valid &&
                                (s_priv_mask[back_idx] != cur_pm || any_overlay_drawing);
            bool restore_pill = s_hud_pill_drawn[back_idx] && (hst.open || ota_active);
            if (s_text_dirty[back_idx].valid) {
                const face_rect_t d = s_text_dirty[back_idx];
                if (rects_overlap(d, s_priv_dirty[back_idx])) restore_priv = true;
                if (s_hud_pill_drawn[back_idx] &&
                    (!s_hud_pill_dirty[back_idx].valid || rects_overlap(d, s_hud_pill_dirty[back_idx]))) {
                    restore_pill = true;
                }
                fr_restore_rect(s_renderer, s_back, d.x0, d.y0, d.x1, d.y1);
                s_text_dirty[back_idx].valid = false;
                fr_force_redraw(s_renderer);
                force_swap = true;
            }
            if (s_widget_dirty[back_idx].valid && s_widget_was_active[back_idx]) {
                const face_rect_t d = s_widget_dirty[back_idx];
                if (rects_overlap(d, s_priv_dirty[back_idx])) restore_priv = true;
                if (s_hud_pill_drawn[back_idx] &&
                    (!s_hud_pill_dirty[back_idx].valid || rects_overlap(d, s_hud_pill_dirty[back_idx]))) {
                    restore_pill = true;
                }
                fr_restore_rect(s_renderer, s_back, d.x0, d.y0, d.x1, d.y1);
                s_widget_dirty[back_idx].valid = false;
                s_widget_was_active[back_idx] = false;
                fr_force_redraw(s_renderer);
                force_swap = true;
            }
            if (s_prompt_dirty[back_idx].valid && s_prompt_was_active[back_idx]) {
                const face_rect_t d = s_prompt_dirty[back_idx];
                if (rects_overlap(d, s_priv_dirty[back_idx])) restore_priv = true;
                if (s_hud_pill_drawn[back_idx] &&
                    (!s_hud_pill_dirty[back_idx].valid || rects_overlap(d, s_hud_pill_dirty[back_idx]))) {
                    restore_pill = true;
                }
                fr_restore_rect(s_renderer, s_back, d.x0, d.y0, d.x1, d.y1);
                s_prompt_dirty[back_idx].valid = false;
                s_prompt_was_active[back_idx] = false;
                fr_force_redraw(s_renderer);
                force_swap = true;
            }
            if (s_hud_dirty[back_idx].valid && s_hud_was_open[back_idx]) {
                const face_rect_t d = s_hud_dirty[back_idx];
                if (rects_overlap(d, s_priv_dirty[back_idx])) restore_priv = true;
                if (s_hud_pill_drawn[back_idx] &&
                    (!s_hud_pill_dirty[back_idx].valid || rects_overlap(d, s_hud_pill_dirty[back_idx]))) {
                    restore_pill = true;
                }
                fr_restore_rect(s_renderer, s_back, d.x0, d.y0, d.x1, d.y1);
                s_hud_dirty[back_idx].valid = false;
                s_hud_was_open[back_idx] = false;
                fr_force_redraw(s_renderer);
                force_swap = true;
            }
            if (s_ota_bar_dirty[back_idx].valid) {
                const face_rect_t d = s_ota_bar_dirty[back_idx];
                if (rects_overlap(d, s_priv_dirty[back_idx])) restore_priv = true;
                if (s_hud_pill_drawn[back_idx] &&
                    (!s_hud_pill_dirty[back_idx].valid || rects_overlap(d, s_hud_pill_dirty[back_idx]))) {
                    restore_pill = true;
                }
                fr_restore_rect(s_renderer, s_back, d.x0, d.y0, d.x1, d.y1);
                s_ota_bar_dirty[back_idx].valid = false;
                force_swap = true;
            }
            if (restore_pill && s_hud_pill_drawn[back_idx]) {
                if (s_hud_pill_dirty[back_idx].valid) {
                    const face_rect_t pd = s_hud_pill_dirty[back_idx];
                    if (rects_overlap(pd, s_priv_dirty[back_idx])) restore_priv = true;
                    fr_restore_rect(s_renderer, s_back, pd.x0, pd.y0, pd.x1, pd.y1);
                }
                s_hud_pill_dirty[back_idx].valid = false;
                s_hud_pill_drawn[back_idx] = false;
                force_swap = true;
            }
            if (restore_priv && s_priv_dirty[back_idx].valid) {
                const face_rect_t d = s_priv_dirty[back_idx];
                if (s_hud_pill_drawn[back_idx] &&
                    (!s_hud_pill_dirty[back_idx].valid || rects_overlap(d, s_hud_pill_dirty[back_idx]))) {
                    if (s_hud_pill_dirty[back_idx].valid) {
                        const face_rect_t pd = s_hud_pill_dirty[back_idx];
                        fr_restore_rect(s_renderer, s_back, pd.x0, pd.y0, pd.x1, pd.y1);
                    }
                    s_hud_pill_dirty[back_idx].valid = false;
                    s_hud_pill_drawn[back_idx] = false;
                }
                fr_restore_rect(s_renderer, s_back, d.x0, d.y0, d.x1, d.y1);
                s_priv_dirty[back_idx].valid = false;
                s_priv_mask[back_idx] = 0;
                force_swap = true;
            }
            fr_draw_update(s_renderer, &pose, s_back);
        }

        const fr_stats_t stats = fr_get_stats(s_renderer);
        if (stats.full_frame_copied) {
            s_hud_pill_drawn[back_idx] = false;
            s_hud_pill_dirty[back_idx].valid = false;
            s_priv_mask[back_idx] = 0;
            s_priv_dirty[back_idx].valid = false;
        }

        const int sw = display_width();
        const int sh = display_height();

        if (say_alpha > 0 && say_copy[0] != '\0') {
            const bool say_hit = s_say_sprite.valid &&
                                 s_say_sprite.screen_w == sw && s_say_sprite.screen_h == sh &&
                                 s_say_sprite.style == say_style &&
                                 s_say_sprite.bg_rgb == b_bg &&
                                 s_say_sprite.border_rgb == b_bd &&
                                 s_say_sprite.fg_rgb == b_fg &&
                                 strcmp(s_say_sprite.text, say_copy) == 0;
            const bool say_ready = face_text_sprite_prepare(&s_say_sprite, sw, sh,
                                                            say_copy, say_style, b_bg, b_bd, b_fg,
                                                            psram_sprite_alloc, psram_sprite_free);
            /* R2-M4: On the first frame an upcoming toast/bubble overlaps the cached closed
             * HUD pill, restore the pill rect BEFORE drawing the text so the text never
             * over-blends the translucent pill for 1 frame. */
            if (!hst.open && !ota_active && s_hud_pill_drawn[back_idx]) {
                const face_rect_t next_text = say_ready
                    ? (face_rect_t){ s_say_sprite.x0, s_say_sprite.y0,
                                     s_say_sprite.x0 + s_say_sprite.w,
                                     s_say_sprite.y0 + s_say_sprite.h, true }
                    : face_text_measure(sw, sh, say_copy, say_style, 0);
                if (!s_hud_pill_dirty[back_idx].valid ||
                    rects_overlap(next_text, s_hud_pill_dirty[back_idx])) {
                    if (s_hud_pill_dirty[back_idx].valid) {
                        const face_rect_t pd = s_hud_pill_dirty[back_idx];
                        fr_restore_rect(s_renderer, s_back, pd.x0, pd.y0, pd.x1, pd.y1);
                    }
                    s_hud_pill_dirty[back_idx].valid = false;
                    s_hud_pill_drawn[back_idx] = false;
                }
            }
            if (say_ready) {
                if (!say_hit || s_say_sprite_gen == 0u) {
                    s_say_sprite_gen++;
                    if (s_say_sprite_gen == 0u) s_say_sprite_gen = 1u;
                }
                bool ppa_ok = false;
                if (ppa_argb_sync(&s_say_ppa, s_say_sprite.rgb, s_say_sprite.alpha,
                                  s_say_sprite.w, s_say_sprite.h, s_say_sprite_gen)) {
                    ppa_ok = ppa_blend_sprite_to_fb(s_back, sw, sh,
                                                    s_say_sprite.x0, s_say_sprite.y0,
                                                    &s_say_ppa, say_alpha,
                                                    &s_text_dirty[back_idx]);
                }
                if (!ppa_ok) {
                    s_text_dirty[back_idx] = face_text_sprite_blit(s_back, sw, sh,
                                                                   &s_say_sprite, say_alpha);
                }
            } else {
                ppa_argb_free(&s_say_ppa);
                s_say_sprite_gen = 0u;
                s_text_dirty[back_idx] = face_text_draw_themed(s_back, sw, sh,
                                                               say_copy, say_style, say_alpha,
                                                               b_bg, b_bd, b_fg);
            }
            force_swap = true;
        } else if (s_say_sprite.valid || s_say_sprite.rgb != NULL || s_say_ppa.argb != NULL) {
            face_text_sprite_free(&s_say_sprite);
            ppa_argb_free(&s_say_ppa);
            s_say_sprite_gen = 0u;
        }

        /* Native overlay widget (M21: progress, checklist, metrics) — cached static sprite + dynamic 4px TTL bar. */
        if (!ota_active && s_render_widget_snap.kind != FACE_WIDGET_NONE) {
            if (face_widget_sprite_prepare(&s_widget_sprite, sw, sh, &s_render_widget_snap,
                                           psram_sprite_alloc, psram_sprite_free)) {
                bool ppa_ok = false;
                if (ppa_argb_sync(&s_widget_ppa, s_widget_sprite.rgb, s_widget_sprite.alpha,
                                  s_widget_sprite.w, s_widget_sprite.h, s_widget_sprite.gen)) {
                    ppa_ok = ppa_blend_sprite_to_fb(s_back, sw, sh,
                                                    s_widget_sprite.x0, s_widget_sprite.y0,
                                                    &s_widget_ppa, 255u,
                                                    &s_widget_dirty[back_idx]);
                    if (ppa_ok && s_render_widget_snap.ttl_ms > 0u) {
                        face_widget_sprite_draw_bar(s_back, sw, sh, &s_widget_sprite,
                                                    s_render_widget_snap.ttl_ms,
                                                    s_render_widget_snap.remaining_ms);
                    }
                }
                if (!ppa_ok) {
                    s_widget_dirty[back_idx] = face_widget_sprite_blit(s_back, sw, sh,
                                                                       &s_widget_sprite,
                                                                       &s_render_widget_snap);
                }
            } else {
                ppa_argb_free(&s_widget_ppa);
                s_widget_dirty[back_idx] = face_widget_draw(s_back, sw, sh, &s_render_widget_snap);
            }
            s_widget_was_active[back_idx] = s_widget_dirty[back_idx].valid;
            force_swap = true;
        } else if (s_widget_sprite.valid || s_widget_sprite.rgb != NULL || s_widget_ppa.argb != NULL) {
            face_widget_sprite_free(&s_widget_sprite);
            ppa_argb_free(&s_widget_ppa);
        }

        /* Animated OTA progress bar along the bottom edge with sliding shimmer. */
        if (ota_active) {
            if (s_hud_sprite.valid || s_hud_sprite.rgb != NULL || s_hud_ppa.argb != NULL) {
                face_hud_sprite_free(&s_hud_sprite);
                ppa_argb_free(&s_hud_ppa);
            }
            const int x0 = 96;
            const int x1 = sw - 96;
            const int y0 = sh - 40;
            const int y1 = sh - 18;
            const int inner_x0 = x0 + 3;
            const int inner_w = (x1 - 3) - inner_x0;
            const int fill_w = (inner_w * ota_pct) / 100;
            const uint16_t col_bg = (uint16_t)((((b_bg >> 16) & 0xF8) << 8) | (((b_bg >> 8) & 0xFC) << 3) | ((b_bg & 0xFF) >> 3));
            const uint16_t col_bd = (uint16_t)((((b_bd >> 16) & 0xF8) << 8) | (((b_bd >> 8) & 0xFC) << 3) | ((b_bd & 0xFF) >> 3));
            const uint16_t col_hi = (uint16_t)((((b_fg >> 16) & 0xF8) << 8) | (((b_fg >> 8) & 0xFC) << 3) | ((b_fg & 0xFF) >> 3));
            const int shim_pos = (fill_w > 0) ? (int)((now / 12000LL) % (int64_t)(fill_w + 80)) - 40 : -100;

            for (int y = y0; y < y1; y++) {
                uint16_t *row = s_back + (size_t)y * (size_t)sw;
                const bool edge_y = (y < y0 + 2 || y >= y1 - 2);
                for (int x = x0; x < x1; x++) {
                    if (edge_y || x < x0 + 2 || x >= x1 - 2) {
                        row[x] = col_bd;
                    } else if (x >= inner_x0 && x < inner_x0 + fill_w && y >= y0 + 3 && y < y1 - 3) {
                        const int dx = (x - inner_x0) - shim_pos;
                        row[x] = (dx >= -18 && dx <= 18) ? col_hi : col_bd;
                    } else {
                        row[x] = col_bg;
                    }
                }
            }
            s_ota_bar_dirty[back_idx] = (face_rect_t){ x0, y0, x1, y1, true };
            s_hud_pill_drawn[back_idx] = false;
            s_hud_pill_dirty[back_idx].valid = false;
            force_swap = true;
        } else if (hst.open) {
            if (face_hud_sprite_prepare(&s_hud_sprite, sw, sh, &hst,
                                        psram_sprite_alloc, psram_sprite_free)) {
                bool ppa_ok = false;
                if (ppa_argb_sync(&s_hud_ppa, s_hud_sprite.rgb, s_hud_sprite.alpha,
                                  s_hud_sprite.w, s_hud_sprite.h, s_hud_sprite.gen)) {
                    ppa_ok = ppa_blend_sprite_to_fb(s_back, sw, sh,
                                                    s_hud_sprite.x0, s_hud_sprite.y0,
                                                    &s_hud_ppa, 255u,
                                                    &s_hud_dirty[back_idx]);
                }
                if (!ppa_ok) {
                    s_hud_dirty[back_idx] = face_hud_sprite_blit(s_back, sw, sh, &s_hud_sprite);
                }
            } else {
                ppa_argb_free(&s_hud_ppa);
                s_hud_dirty[back_idx] = face_hud_draw(s_back, sw, sh, &hst);
            }
            s_hud_was_open[back_idx] = true;
            s_hud_pill_drawn[back_idx] = false;
            s_hud_pill_dirty[back_idx].valid = false;
            force_swap = true;
        } else {
            if (s_hud_sprite.valid || s_hud_sprite.rgb != NULL || s_hud_ppa.argb != NULL) {
                face_hud_sprite_free(&s_hud_sprite);
                ppa_argb_free(&s_hud_ppa);
            }
            const uint32_t cur_net_sig = (uint32_t)(
                ((hst.net_eth_connected ? 1u : 0u) << 3) |
                ((hst.net_wifi_connected ? 1u : 0u) << 2) |
                ((uint32_t)hst.net_wifi_bars & 3u) |
                ((hst.host_connected ? 1u : 0u) << 4) |
                ((hst.battery_present ? 1u : 0u) << 5) |
                ((hst.battery_charging ? 1u : 0u) << 6) |
                ((uint32_t)(hst.battery_pct < 0 ? 0 : (hst.battery_pct > 100 ? 100 : hst.battery_pct)) << 8));
            if (s_hud_pill_drawn[back_idx] && s_hud_pill_net_sig[back_idx] != cur_net_sig) {
                if (s_hud_pill_dirty[back_idx].valid) {
                    const face_rect_t pd = s_hud_pill_dirty[back_idx];
                    fr_restore_rect(s_renderer, s_back, pd.x0, pd.y0, pd.x1, pd.y1);
                }
                s_hud_pill_drawn[back_idx] = false;
                s_hud_pill_dirty[back_idx].valid = false;
            }
            if (!s_hud_pill_drawn[back_idx]) {
                s_hud_pill_dirty[back_idx] = face_hud_draw(s_back, sw, sh, &hst);
                s_hud_was_open[back_idx] = false;
                s_hud_pill_drawn[back_idx] = s_hud_pill_dirty[back_idx].valid;
                s_hud_pill_net_sig[back_idx] = cur_net_sig;
                force_swap = true;
            }
        }

        /* Interactive touch prompt card (M20) — cached static card sprite + dynamic 6px countdown bar. */
        uint32_t drawn_prompt_gen = 0;
        if (!ota_active && s_render_prompt_snap.active) {
            if (face_prompt_sprite_prepare(&s_prompt_sprite, sw, sh, &s_render_prompt_snap,
                                           psram_sprite_alloc, psram_sprite_free)) {
                bool ppa_ok = false;
                if (ppa_argb_sync(&s_prompt_ppa, s_prompt_sprite.rgb, s_prompt_sprite.alpha,
                                  s_prompt_sprite.w, s_prompt_sprite.h, s_prompt_sprite.gen)) {
                    ppa_ok = ppa_blend_sprite_to_fb(s_back, sw, sh,
                                                    s_prompt_sprite.x0, s_prompt_sprite.y0,
                                                    &s_prompt_ppa, 255u,
                                                    &s_prompt_dirty[back_idx]);
                    if (ppa_ok && s_prompt_sprite.has_bar && s_render_prompt_snap.timeout_ms > 0u) {
                        face_prompt_sprite_draw_bar(s_back, sw, sh, &s_prompt_sprite,
                                                    s_render_prompt_snap.timeout_ms,
                                                    s_render_prompt_snap.remaining_ms);
                    }
                }
                if (!ppa_ok) {
                    s_prompt_dirty[back_idx] = face_prompt_sprite_blit(s_back, sw, sh,
                                                                       &s_prompt_sprite,
                                                                       &s_render_prompt_snap);
                }
            } else {
                ppa_argb_free(&s_prompt_ppa);
                s_prompt_dirty[back_idx] = face_prompt_draw(s_back, sw, sh, &s_render_prompt_snap);
            }
            s_prompt_was_active[back_idx] = s_prompt_dirty[back_idx].valid;
            drawn_prompt_gen = prompt_snap_gen;
            force_swap = true;
        } else if (s_prompt_sprite.valid || s_prompt_sprite.rgb != NULL || s_prompt_ppa.argb != NULL) {
            face_prompt_sprite_free(&s_prompt_sprite);
            ppa_argb_free(&s_prompt_ppa);
        }

        /* Release PPA blend client immediately whenever no cached overlay sprite is active
         * so steady internal SRAM & PSRAM deltas stay +0 KB. */
        if (s_ppa_blend != NULL &&
            !s_say_sprite.valid && !s_hud_sprite.valid &&
            !s_prompt_sprite.valid && !s_widget_sprite.valid) {
            ppa_blend_release();
        }

        /* Device-owned privacy & offline badges: draw only when absent/invalidated on this buffer
         * (zero extra redraw cost and zero alpha double-blend when unchanged). */
        const uint8_t draw_pm = current_priv_mask();
        if (draw_pm != 0 && s_priv_mask[back_idx] != draw_pm) {
            s_priv_dirty[back_idx] = draw_privacy_badges(s_back, display_width(), display_height(), draw_pm);
            s_priv_mask[back_idx] = draw_pm;
            force_swap = true;
        }
        const int64_t draw_us = esp_timer_get_time() - draw_start;

        if (stats.changed || force_swap) {
            /* The buffer drawn into becomes the shown one at the next frame boundary. */
            const int64_t show_started = esp_timer_get_time();
            if (display_show(s_back) == ESP_OK) {
                s_second.show_us += esp_timer_get_time() - show_started;
                swapped = true;
                s_shown_priv_mask = draw_pm;
                if (drawn_prompt_gen != 0) {
                    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
                    if (s_prompt.active && s_prompt_gen == drawn_prompt_gen) {
                        s_prompt_presented_gen = drawn_prompt_gen;
                    }
                    xSemaphoreGive(s_engine_lock);
                }
                uint16_t *previous = s_front;
                s_front = s_back;
                s_back = previous;
                s_second.shown++;
                maybe_confirm_ota_boot();
            }
        }
        s_second.ticks++;
        s_second.draw_us += draw_us;
        s_second.plate_us += stats.plate_us;
        s_second.background_us += stats.background_us;
        s_second.disc_us += stats.disc_us;
        s_second.restore_us += stats.restore_us;
        s_second.features_us += stats.draw_us;
        for (int i = 0; i < 5; i++) {
            s_second.part_us[i] += stats.part_us[i];
        }
        s_second.pixels += stats.pixels;
        if (draw_us > s_second.max_draw_us) {
            s_second.max_draw_us = draw_us;
        }
        publish_second_report(now, &second_start, false, sleep_gen_snap);
        esp_task_wdt_reset();
    }
    pip_renderer_destroy();
    release_all_overlay_sprites();
    esp_task_wdt_delete(NULL);
    s_render_task = NULL;
    if (s_render_done_sem != NULL) {
        xSemaphoreGive(s_render_done_sem);
    }
    vTaskDelete(NULL);
}

/* Scratch memory for the renderer: the chip's own RAM where possible, because
 * it is much faster to reach than the external memory. Falls back to the usual. */
static void *allocate_fast(size_t bytes)
{
    void *memory = heap_caps_malloc(bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    return (memory != NULL) ? memory : malloc(bytes);
}

esp_err_t face_app_start(void)
{
    bool sense_alive = false;
    if (s_sense_ctrl_lock != NULL) {
        xSemaphoreTake(s_sense_ctrl_lock, portMAX_DELAY);
        sense_alive = (s_sense_task != NULL || s_sense_state != SENSE_STOPPED);
        xSemaphoreGive(s_sense_ctrl_lock);
    } else if (s_sense_task != NULL || s_sense_state != SENSE_STOPPED) {
        sense_alive = true;
    }
    if (s_running || s_render_task != NULL || sense_alive) {
        if (!face_app_stop()) {
            ESP_LOGE(TAG, "face_app_start aborted: previous workers did not exit cleanly");
            return ESP_ERR_TIMEOUT;
        }
    }
    if (s_engine_lock == NULL) {
        s_engine_lock = xSemaphoreCreateMutex();
        if (s_engine_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (s_pack_op_lock == NULL) {
        s_pack_op_lock = xSemaphoreCreateMutex();
        if (s_pack_op_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (s_render_done_sem == NULL) {
        s_render_done_sem = xSemaphoreCreateBinary();
        if (s_render_done_sem == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (s_overlay_lock == NULL) {
        s_overlay_lock = xSemaphoreCreateMutex();
        if (s_overlay_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (s_scrapbook_render_lock == NULL) {
        s_scrapbook_render_lock = xSemaphoreCreateMutex();
        if (s_scrapbook_render_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (s_sense_ctrl_lock == NULL) {
        s_sense_ctrl_lock = xSemaphoreCreateMutex();
        if (s_sense_ctrl_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (s_sense_done_sem == NULL) {
        s_sense_done_sem = xSemaphoreCreateBinary();
        if (s_sense_done_sem == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    (void)xSemaphoreTake(s_render_done_sem, 0);

    /* Never reset acoustic state or swap overlays while an old acoustic worker is still active (R2-M28-H3). */
    xSemaphoreTake(s_sense_ctrl_lock, portMAX_DELAY);
    if (s_sense_task != NULL || s_sense_state != SENSE_STOPPED) {
        xSemaphoreGive(s_sense_ctrl_lock);
        ESP_LOGE(TAG, "face_app_start aborted: acoustic worker still active");
        return ESP_ERR_TIMEOUT;
    }
    s_sense_acoustic = false;
    s_sense_state = SENSE_STOPPED;
    xSemaphoreGive(s_sense_ctrl_lock);

    if (s_renderer != NULL) {
        fr_destroy(s_renderer);
        s_renderer = NULL;
    }
    if (s_pending_pack != NULL) {
        free(s_pending_pack);
        s_pending_pack = NULL;
        s_has_pending_pack = false;
    }
    if (s_pack != NULL) {
        free(s_pack);
        s_pack = NULL;
    }

    face_mind_t *new_mind = heap_caps_malloc(sizeof(*new_mind), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    face_canvas_t *new_canvas = heap_caps_malloc(sizeof(*new_canvas), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    face_world_t *new_world = heap_caps_malloc(sizeof(*new_world), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (new_world == NULL) new_world = malloc(sizeof(*new_world));
    face_sense_t *new_sense = heap_caps_malloc(sizeof(*new_sense), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (new_sense == NULL) new_sense = malloc(sizeof(*new_sense));
    if (new_mind == NULL || new_canvas == NULL || new_world == NULL || new_sense == NULL) {
        free(new_mind);
        free(new_canvas);
        free(new_world);
        free(new_sense);
        goto fail;
    }
    face_mind_init(new_mind);
    face_mind_set_viewport(new_mind, display_width(), display_height());
    face_canvas_init(new_canvas);
    face_canvas_set_viewport(new_canvas, display_width(), display_height());
    face_world_init(new_world);
    face_sense_init(new_sense);

    uint16_t *old_bg = NULL;
    face_mind_t *old_mind = NULL;
    face_canvas_t *old_canvas = NULL;
    face_world_t *old_world = NULL;
    face_sense_t *old_sense = NULL;
    xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
    old_bg = s_canvas_bg;
    old_mind = s_mind;
    old_canvas = s_canvas;
    old_world = s_world;
    old_sense = s_sense;
    s_canvas_bg = NULL;
    s_mind = new_mind;
    s_canvas = new_canvas;
    s_world = new_world;
    s_sense = new_sense;
    s_scrapbook_showing = false;
    s_scrapbook_idx = 0;
    ensure_launcher_inited_locked();
    s_canvas_gen = 0;
    s_canvas_presented_gen = 0;
    s_sense_room_sync = false;
    s_sense_gestures = false;
    s_sense_auto_pause_on_palm = false;
    s_sense_room_luma = 0.5f;
    snprintf(s_sense_room_mood, sizeof(s_sense_room_mood), "indoor");
    s_sense_last_gesture[0] = '\0';
    s_lifecycle_gen++;
    update_overlay_fast_flags_locked();
    xSemaphoreGive(s_overlay_lock);
    free(old_bg);
    free(old_mind);
    free(old_canvas);
    free(old_world);
    free(old_sense);

    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    s_sleeping = false;
    s_world_idle_committed = false;
    s_sleep_mode_gen++;
    memset(&s_report, 0, sizeof(s_report));
    xSemaphoreGive(s_engine_lock);

    fr_set_allocator(allocate_fast, heap_caps_free);
    fr_set_microseconds(esp_timer_get_time);
    s_renderer = fr_create(display_width(), display_height());
    if (s_renderer == NULL) {
        goto fail;
    }
    /* The two frame buffers take turns, so every background change must reach both. */
    fr_set_buffer_count(s_renderer, 2);
    face_engine_init(&s_engine, (uint32_t)esp_timer_get_time());
    face_anim_player_init(&s_anim);

    s_pack = heap_caps_malloc(sizeof(*s_pack), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_pack == NULL) {
        s_pack = malloc(sizeof(*s_pack));
    }
    if (s_pack == NULL) {
        goto fail;
    }
    face_pack_init_default(s_pack);
    char *saved_json = NULL;
    size_t saved_len = 0;
    if (pack_storage_load(&saved_json, &saved_len) == ESP_OK && saved_json != NULL) {
        char err[96] = { 0 };
        if (face_pack_parse_json(saved_json, saved_len, s_pack, err, sizeof(err)) != 0) {
            ESP_LOGW(TAG, "saved pack invalid (%s); falling back to classic", err);
            face_pack_init_default(s_pack);
        } else {
            ESP_LOGI(TAG, "loaded saved face pack '%s' (%s)", s_pack->id, s_pack->name);
        }
        free(saved_json);
    }
    sync_bubble_colors_locked(&s_pack->theme);
    fr_set_theme(s_renderer, &s_pack->theme);
    apply_pack_mood_locked(s_pack);
    /* Start immediately on the active mood pose so boot has zero classic flash. */
    s_engine.pose = s_engine.mood_pose;
    s_engine.from = s_engine.mood_pose;
    s_engine.target = s_engine.mood_pose;
    s_engine.progress = 1.0f;

    face_params_t pose;
    face_tick(&s_engine, 0, &pose);

    /* Both frame buffers must hold the same picture before the loop alternates them. */
    fr_draw_full(s_renderer, &pose, display_frame_buffer(0));
    fr_draw_full(s_renderer, &pose, display_frame_buffer(1));
    s_front = display_frame_buffer(0);
    s_back = display_frame_buffer(1);
    (void)display_show(s_front);
    clear_all_overlay_dirty_flags();
    s_need_full_redraw = 0;
    s_redraw_ack_gen = get_redraw_req_gen();
    s_shown_priv_mask = 0;
    release_all_overlay_sprites();
    face_text_sprite_init(&s_say_sprite);
    face_hud_sprite_init(&s_hud_sprite);
    face_prompt_sprite_init(&s_prompt_sprite);
    face_widget_sprite_init(&s_widget_sprite);
    audio_set_level_callback(face_app_talk);
    load_prefs_nvs();
    face_agent_init(&s_agent);
    (void)face_agent_set_profile(&s_agent, face_agent_profile_from_name(s_profile_pref));
    s_agent_inited = true;
    s_last_net_check_us = esp_timer_get_time();
    touch_activity_now();
    s_applied_brightness = s_day_brightness;
    (void)display_brightness(s_day_brightness);
    (void)audio_set_volume(s_volume_pref);

    s_running = true;
    if (xTaskCreatePinnedToCore(render_task, "face_render", RENDER_STACK_BYTES, NULL, 5,
                                &s_render_task, RENDER_CORE) != pdPASS) {
        s_render_task = NULL;
        goto fail;
    }
    return ESP_OK;

fail:
    s_running = false;
    s_render_task = NULL;
    if (s_renderer != NULL) {
        fr_destroy(s_renderer);
        s_renderer = NULL;
    }
    free(s_pack);
    s_pack = NULL;
    free(s_pending_pack);
    s_pending_pack = NULL;
    s_has_pending_pack = false;
    if (s_overlay_lock != NULL) {
        uint16_t *f_bg = NULL;
        face_mind_t *f_mind = NULL;
        face_canvas_t *f_canvas = NULL;
        face_world_t *f_world = NULL;
        face_sense_t *f_sense = NULL;
        xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
        f_bg = s_canvas_bg; s_canvas_bg = NULL;
        f_mind = s_mind; s_mind = NULL;
        f_canvas = s_canvas; s_canvas = NULL;
        f_world = s_world; s_world = NULL;
        f_sense = s_sense; s_sense = NULL;
        s_scrapbook_showing = false;
        s_lifecycle_gen++;
        update_overlay_fast_flags_locked();
        xSemaphoreGive(s_overlay_lock);
        free(f_bg);
        free(f_mind);
        free(f_canvas);
        free(f_world);
        free(f_sense);
    }
    release_all_overlay_sprites();
    return ESP_ERR_NO_MEM;
}

void face_app_pattern(bool on)
{
    s_pattern = on;
    if (!on) {
        request_full_redraw();
    }
}

bool face_app_stop(void)
{
    const bool had_task = (s_render_task != NULL) || s_running;
    s_running = false;
    bool joined = !had_task;
    if (had_task && s_render_done_sem != NULL) {
        if (xSemaphoreTake(s_render_done_sem, pdMS_TO_TICKS(2000)) == pdTRUE) {
            joined = true;
        } else {
            ESP_LOGE(TAG, "render_task did not exit within 2s; keeping allocations alive");
        }
    }
    if (!joined) {
        return false;
    }
    if (!sense_acoustic_stop()) {
        ESP_LOGE(TAG, "sense_acoustic_task did not exit within 1.5s; keeping allocations alive");
        return false;
    }
    if (s_scrapbook_render_lock != NULL) {
        xSemaphoreTake(s_scrapbook_render_lock, portMAX_DELAY);
        scrapbook_viewer_release();
        xSemaphoreGive(s_scrapbook_render_lock);
    } else {
        scrapbook_viewer_release();
    }
    if (s_overlay_lock != NULL) {
        uint16_t *f_bg = NULL;
        face_mind_t *f_mind = NULL;
        face_canvas_t *f_canvas = NULL;
        face_world_t *f_world = NULL;
        face_sense_t *f_sense = NULL;
        xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
        s_scrapbook_showing = false;
        f_bg = s_canvas_bg; s_canvas_bg = NULL;
        f_mind = s_mind; s_mind = NULL;
        f_canvas = s_canvas; s_canvas = NULL;
        f_world = s_world; s_world = NULL;
        f_sense = s_sense; s_sense = NULL;
        s_canvas_gen = 0;
        s_canvas_presented_gen = 0;
        s_lifecycle_gen++;
        update_overlay_fast_flags_locked();
        xSemaphoreGive(s_overlay_lock);
        free(f_bg);
        free(f_mind);
        free(f_canvas);
        free(f_world);
        free(f_sense);
    }
    if (s_engine_lock != NULL) {
        xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    }
    if (s_renderer != NULL) {
        fr_destroy(s_renderer);
        s_renderer = NULL;
    }
    if (s_pending_pack != NULL) {
        free(s_pending_pack);
        s_pending_pack = NULL;
        s_has_pending_pack = false;
    }
    if (s_pack != NULL) {
        free(s_pack);
        s_pack = NULL;
    }
    release_all_overlay_sprites();
    s_front = NULL;
    s_back = NULL;
    if (s_engine_lock != NULL) {
        xSemaphoreGive(s_engine_lock);
    }
    return true;
}

static void print_faces(void)
{
    printf("faces:");
    for (int i = 0; i < face_expression_count(); i++) {
        printf(" %s", face_expression_name(i));
    }
    printf("\n");
}

/* React as if a finger had touched the glass at this point. For checking
 * the reaction without a finger on the screen (and simulating overlay/prompt taps). */
void face_app_poke(int x, int y)
{
    if (world_is_showing_now()) {
        const bool was_world_active = !s_sleeping;
        if (s_overlay_lock != NULL) {
            xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
            if (s_world != NULL) s_world->active = false;
            update_overlay_fast_flags_locked();
            xSemaphoreGive(s_overlay_lock);
        }
        face_app_wake();
        request_full_redraw();
        if (was_world_active) {
            maybe_return_to_launcher("world");
        }
        return;
    }
    face_app_wake();
    if (s_engine_lock == NULL) {
        return;
    }
    if (s_overlay_lock != NULL && s_launcher_open_fast) {
        if (handle_launcher_touch(display_width(), display_height(), x, y, true)) {
            return;
        }
    }
    if (camera_mirror_is_active()) {
        (void)handle_camera_preview_touch(x, y);
        return;
    }
    if (s_overlay_lock != NULL && s_any_overlay_fast) {
        bool sb_on = false;
        xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
        sb_on = s_scrapbook_showing;
        xSemaphoreGive(s_overlay_lock);
        if (sb_on) {
            (void)handle_scrapbook_touch_action(x, y);
            return;
        }
        bool c_on = false;
        face_canvas_action_t act1 = FACE_CANVAS_ACT_NONE;
        face_canvas_action_t act2 = FACE_CANVAS_ACT_NONE;
        xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
        if (s_canvas != NULL && s_canvas->mode != FACE_CANVAS_OFF) {
            c_on = true;
            act1 = face_canvas_touch_down(s_canvas, x, y);
            if (act1 != FACE_CANVAS_ACT_SEND && act1 != FACE_CANVAS_ACT_EXIT) {
                act2 = face_canvas_touch_up(s_canvas, x, y);
            }
        }
        xSemaphoreGive(s_overlay_lock);
        if (c_on) {
            dispatch_canvas_action((act1 == FACE_CANVAS_ACT_SEND || act1 == FACE_CANVAS_ACT_EXIT) ? act1 : act2);
            return;
        }
        bool rv_on = false;
        face_ruview_action_t ract = FACE_RUVIEW_ACT_NONE;
        const uint32_t rv_now_ms = (uint32_t)(esp_timer_get_time() / 1000LL);
        xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
        if (s_ruview != NULL && s_ruview->active) {
            rv_on = true;
            (void)face_ruview_touch_down(s_ruview, x, y, rv_now_ms);
            ract = face_ruview_touch_up(s_ruview, x, y, rv_now_ms + 30u);
        }
        xSemaphoreGive(s_overlay_lock);
        if (rv_on) {
            dispatch_ruview_action(ract);
            return;
        }
        bool m_on = false;
        face_mind_action_t m1, m2;
        memset(&m1, 0, sizeof(m1));
        memset(&m2, 0, sizeof(m2));
        const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000LL);
        xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
        if (s_mind != NULL && s_mind->mode != FACE_MIND_OFF) {
            m_on = true;
            m1 = face_mind_touch_down(s_mind, x, y, now_ms);
            if (m1.kind == FACE_MIND_ACT_NONE) {
                m2 = face_mind_touch_up(s_mind, x, y, now_ms + 30u);
            }
        }
        xSemaphoreGive(s_overlay_lock);
        if (m_on) {
            dispatch_mind_action((m1.kind != FACE_MIND_ACT_NONE) ? &m1 : &m2);
            return;
        }
    }
    if (!s_ota_active && handle_prompt_touch(x, y, true)) {
        return;
    }
    if (!s_ota_active && !is_media_active()) {
        face_hud_state_t hst;
        xSemaphoreTake(s_engine_lock, portMAX_DELAY);
        fill_hud_state_locked(&hst);
        xSemaphoreGive(s_engine_lock);
        const face_hud_result_t hres = hst.open
            ? face_hud_page_touch(display_width(), display_height(), &hst, x, y, true, x, y)
            : face_hud_touch(display_width(), display_height(), &hst, x, y, true, x, y);
        if (hres.consumed) {
            apply_hud_action(&hres, false);
            return;
        }
    }
    react_to_touch(x, y, true, true);
}

int face_app_touch_count(void)
{
    return s_touch_count;
}

void face_app_get_stats(face_app_stats_t *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (!s_running || s_engine_lock == NULL) {
        snprintf(out->mood, sizeof(out->mood), "none");
        snprintf(out->showing, sizeof(out->showing), "none");
        return;
    }
    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    const figures_t rep = s_report;
    const int ticks = (rep.ticks > 0) ? rep.ticks : 1;
    out->fps = rep.ticks;
    out->shown = rep.shown;
    out->draw_us = (int32_t)(rep.draw_us / ticks);
    out->max_draw_us = (int32_t)rep.max_draw_us;
    out->show_us = (int32_t)(rep.show_us / ticks);
    out->plate_us = (int32_t)(rep.plate_us / ticks);
    out->restore_us = (int32_t)(rep.restore_us / ticks);
    out->features_us = (int32_t)(rep.features_us / ticks);
    out->pixels = rep.pixels / ticks;
    out->touches = s_touch_count;
    out->sound_enabled = s_sound_enabled;
    out->brightness = s_day_brightness;
    out->volume = s_volume_pref;
    out->timeout_s = s_screen_timeout_s;
    out->sleeping = s_sleeping;
    out->hud_open = s_hud_open;
    out->mirror_active = camera_mirror_is_active();
    out->cam_active = camera_is_active();
    out->mic_active = audio_mic_is_active();
    out->vision_enabled = s_vision_enabled;
    out->eye_contact = s_eye_contact;
    out->person_present = s_last_present;
    out->offline = s_agent_inited && s_agent.offline_active;
    snprintf(out->profile, sizeof(out->profile), "%s",
             s_agent_inited ? face_agent_profile_name(s_agent.profile) : s_profile_pref);
    snprintf(out->mood, sizeof(out->mood), "%s", s_engine.mood);
    const char *reaction = face_state(&s_engine);
    snprintf(out->showing, sizeof(out->showing), "%s", (reaction[0] == '\0') ? s_engine.mood : reaction);
    if (s_pack != NULL) {
        snprintf(out->pack_id, sizeof(out->pack_id), "%s", s_pack->id);
        snprintf(out->pack_name, sizeof(out->pack_name), "%s", s_pack->name);
    }
    if (s_anim.active) {
        snprintf(out->anim, sizeof(out->anim), "%s", s_anim.anim_name);
    }
    xSemaphoreGive(s_engine_lock);
}

int face_app_express(const char *name, float intensity, uint32_t hold_ms, bool play_chime)
{
    if (!s_running || s_engine_lock == NULL || name == NULL) {
        return -1;
    }
    face_app_wake();
    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    face_anim_player_stop(&s_anim, &s_engine);
    const int rc = express_with_pack_locked(name, intensity, hold_ms);
    const bool chime = (rc == 0) && (play_chime || s_sound_enabled);
    xSemaphoreGive(s_engine_lock);
    if (chime) {
        audio_play_expression_async(name);
    }
    return rc;
}

int face_app_set_mood(const char *name)
{
    if (!s_running || s_engine_lock == NULL || name == NULL) {
        return -1;
    }
    face_app_wake();
    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    const int rc = set_mood_with_pack_locked(name);
    xSemaphoreGive(s_engine_lock);
    return rc;
}

void face_app_look(float x, float y)
{
    if (!s_running || s_engine_lock == NULL) {
        return;
    }
    face_app_wake();
    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    face_look(&s_engine, x, y);
    xSemaphoreGive(s_engine_lock);
}

void face_app_talk(float level)
{
    if (!s_running || s_engine_lock == NULL) {
        return;
    }
    if (level > 0.05f) face_app_wake();
    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    face_set_talk(&s_engine, level);
    xSemaphoreGive(s_engine_lock);
}

void face_app_blink(void)
{
    if (!s_running || s_engine_lock == NULL) {
        return;
    }
    face_app_wake();
    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    face_blink_now(&s_engine);
    xSemaphoreGive(s_engine_lock);
}

void face_app_set_sound(bool on)
{
    if (s_engine_lock == NULL) {
        s_sound_enabled = on;
        return;
    }
    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    s_sound_enabled = on;
    xSemaphoreGive(s_engine_lock);
}

bool face_app_get_sound(void)
{
    return s_sound_enabled;
}

void face_app_set_touch_callback(face_touch_cb_t cb)
{
    if (s_engine_lock != NULL) {
        xSemaphoreTake(s_engine_lock, portMAX_DELAY);
        s_touch_cb = cb;
        xSemaphoreGive(s_engine_lock);
    } else {
        s_touch_cb = cb;
    }
}

void face_app_set_touch_event_callback(face_touch_event_cb_t cb)
{
    s_touch_evt_cb = cb;
}

void face_app_set_clock_config(bool overlay, bool night_enabled,
                               int night_start, int night_end, int night_brightness)
{
    s_clock_overlay = overlay;
    s_night_enabled = night_enabled;
    s_night_start = (night_start < 0) ? 0 : (night_start > 23 ? 23 : night_start);
    s_night_end = (night_end < 0) ? 0 : (night_end > 23 ? 23 : night_end);
    s_night_brightness = (night_brightness < 5) ? 5 : (night_brightness > 100 ? 100 : night_brightness);
    s_applied_brightness = -1;
    s_last_clock_check_us = 0;
}

void face_app_set_day_brightness(int percent)
{
    if (percent < 5) percent = 5;
    if (percent > 100) percent = 100;
    s_day_brightness = percent;
    s_applied_brightness = percent;
    save_prefs_nvs();
}

int face_app_get_day_brightness(void)
{
    return s_day_brightness;
}

void face_app_set_volume_pref(int percent, bool save_nvs)
{
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    s_volume_pref = percent;
    if (save_nvs) save_prefs_nvs();
}

void face_app_set_sound_pref(bool on, bool save_nvs)
{
    face_app_set_sound(on);
    if (save_nvs) save_prefs_nvs();
}

void face_app_set_screen_timeout(uint32_t seconds, bool save_nvs)
{
    s_screen_timeout_s = (seconds > 86400u) ? 86400u : seconds;
    touch_activity_now();
    if (save_nvs) save_prefs_nvs();
}

uint32_t face_app_get_screen_timeout(void)
{
    return s_screen_timeout_s;
}

void face_app_flush_prefs(void)
{
    if (s_hud_prefs_dirty) {
        s_hud_prefs_dirty = false;
        save_prefs_nvs();
    }
}

/* Centralized sleeping backlight & telemetry transition helper (R2-M28-M3, R2-M28-M4).
 * Always serialized under s_engine_lock (never nested with s_overlay_lock). */
static void apply_sleep_policy_locked(bool enter_sleep, bool update_world_idle, bool world_idle)
{
    if (update_world_idle) {
        const bool changed = (s_world_idle_committed != world_idle);
        s_world_idle_committed = world_idle;
        if (s_sleeping && !enter_sleep) {
            if (changed) {
                s_sleep_mode_gen++;
                memset(&s_report, 0, sizeof(s_report));
                request_full_redraw();
            }
            const int bl = s_world_idle_committed
                               ? ((s_day_brightness > 65) ? 65 : s_day_brightness)
                               : 0;
            s_applied_brightness = bl;
            (void)display_brightness(bl);
        }
    }
    if (enter_sleep) {
        s_sleeping = true;
        s_sleep_mode_gen++;
        memset(&s_report, 0, sizeof(s_report));
        const int bl = s_world_idle_committed
                           ? ((s_day_brightness > 65) ? 65 : s_day_brightness)
                           : 0;
        s_applied_brightness = bl;
        (void)display_brightness(bl);
        request_full_redraw();
    }
}

static void apply_sleep_policy(bool enter_sleep, bool update_world_idle, bool world_idle)
{
    if (s_engine_lock != NULL) {
        xSemaphoreTake(s_engine_lock, portMAX_DELAY);
        apply_sleep_policy_locked(enter_sleep, update_world_idle, world_idle);
        xSemaphoreGive(s_engine_lock);
    } else {
        apply_sleep_policy_locked(enter_sleep, update_world_idle, world_idle);
    }
}

static void wake_locked(void)
{
    if (s_sleeping) {
        s_sleeping = false;
        s_sleep_mode_gen++;
        s_applied_brightness = -1;
        s_last_clock_check_us = 0;
        (void)display_brightness(s_day_brightness);
        request_full_redraw();
    }
}

void face_app_wake(void)
{
    touch_activity_now();
    if (s_engine_lock != NULL) {
        xSemaphoreTake(s_engine_lock, portMAX_DELAY);
        wake_locked();
        xSemaphoreGive(s_engine_lock);
    } else {
        wake_locked();
    }
}

void face_app_sleep(void)
{
    s_return_to_launcher = false;
    face_app_flush_prefs();
    camera_mirror_stop();
    display_stream_close();
    media_player_clear("sleep");
    audio_synth_stop();
    (void)sense_acoustic_stop();
    s_sense_room_sync = false;
    s_sense_gestures = false;
    face_app_scrapbook_close();
    face_app_canvas_clear();
    face_app_mind_clear();
    close_launcher_overlay("sleep", false);
    if (s_vision_enabled) {
        camera_vision_stop();
        s_vision_enabled = false;
        s_last_present = false;
    }
    /* Guarantee capture never runs dark with no visible privacy badge. */
    camera_abort_all();
    (void)audio_rec_stop(NULL, NULL);
    net_voice_abort_session();
    set_hud_open_safe(false, false);

    if (s_overlay_lock != NULL) {
        xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
        if (s_world != NULL) {
            s_world->active = false;
        }
        update_overlay_fast_flags_locked();
        xSemaphoreGive(s_overlay_lock);
    }

    apply_sleep_policy(true, false, false);
}

bool face_app_is_sleeping(void)
{
    return s_sleeping;
}

void face_app_set_hud_open(bool open)
{
    if (open) face_app_wake();
    set_hud_open_safe(open, true);
}

bool face_app_is_hud_open(void)
{
    if (s_engine_lock != NULL) {
        xSemaphoreTake(s_engine_lock, portMAX_DELAY);
        const bool open = s_hud_open;
        xSemaphoreGive(s_engine_lock);
        return open;
    }
    return s_hud_open;
}

static esp_err_t start_camera_preview(camera_preview_mode_t mode)
{
    face_app_wake();
    set_hud_open_safe(false, false);
    if (s_overlay_lock != NULL) {
        xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
        if (s_world != NULL) s_world->active = false;
        update_overlay_fast_flags_locked();
        xSemaphoreGive(s_overlay_lock);
    }
    display_stream_close();
    media_player_clear(mode == CAMERA_PREVIEW_DESK_LOOK ? "desk_look" : "mirror");
    const esp_err_t err = camera_preview_start(mode);
    if (err == ESP_OK) {
        request_full_redraw();
    }
    return err;
}

esp_err_t face_app_set_mirror(bool on)
{
    if (on) {
        return start_camera_preview(CAMERA_PREVIEW_MIRROR);
    }
    camera_mirror_stop();
    request_full_redraw();
    return ESP_OK;
}

bool face_app_is_mirror(void)
{
    return camera_mirror_is_active();
}

bool face_app_is_healthy(void)
{
    return s_boot_healthy;
}

/* ---- M17: Vision & eye contact ---- */

static esp_err_t sync_camera_vision_consumer(void)
{
    const bool want = s_vision_enabled || s_sense_room_sync || s_sense_gestures;
    if (want) {
        if (!camera_vision_is_active()) {
            const esp_err_t err = camera_vision_start();
            if (err != ESP_OK) return err;
            s_last_vision_poll_us = 0;
        }
        return ESP_OK;
    }
    if (camera_vision_is_active()) {
        camera_vision_stop();
    }
    s_last_present = false;
    return ESP_OK;
}

esp_err_t face_app_set_vision(bool enabled, bool eye_contact, bool update_eye_contact)
{
    if (update_eye_contact) {
        s_eye_contact = eye_contact;
    }
    if (enabled) {
        face_app_wake();
        s_vision_enabled = true;
        const esp_err_t err = sync_camera_vision_consumer();
        if (err != ESP_OK) {
            s_vision_enabled = false;
            return err;
        }
        return ESP_OK;
    }
    s_vision_enabled = false;
    (void)sync_camera_vision_consumer();
    if (s_vision_looking && s_engine_lock != NULL) {
        xSemaphoreTake(s_engine_lock, portMAX_DELAY);
        face_look_release(&s_engine);
        s_vision_looking = false;
        xSemaphoreGive(s_engine_lock);
    }
    return ESP_OK;
}

void face_app_get_vision(bool *enabled, bool *eye_contact, bool *present,
                         float *x, float *y, float *confidence)
{
    face_vision_result_t vr;
    camera_vision_get_result(&vr);
    if (enabled) *enabled = s_vision_enabled;
    if (eye_contact) *eye_contact = s_eye_contact;
    if (present) *present = vr.present;
    if (x) *x = vr.target_x;
    if (y) *y = vr.target_y;
    if (confidence) *confidence = vr.confidence;
}

void face_app_set_presence_callback(face_presence_cb_t cb)
{
    s_presence_cb = cb;
}

void face_app_set_attention_callback(face_attention_cb_t cb)
{
    s_attention_cb = cb;
}

/* ---- M20: Interactive touch prompt card ---- */

void face_app_set_prompt_reply_callback(face_prompt_reply_cb_t cb)
{
    s_prompt_reply_cb = cb;
}

int face_app_show_prompt(const face_prompt_spec_t *spec)
{
    if (s_engine_lock == NULL || spec == NULL || spec->title[0] == '\0' ||
        spec->button_count < 1 || spec->button_count > FACE_PROMPT_MAX_BUTTONS) {
        return -1;
    }
    face_app_wake();

    const int64_t now = esp_timer_get_time();
    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    s_hud_open = false;
    memset(&s_prompt, 0, sizeof(s_prompt));
    s_prompt.active = true;
    if (spec->id[0] != '\0') {
        snprintf(s_prompt.id, sizeof(s_prompt.id), "%s", spec->id);
    } else {
        snprintf(s_prompt.id, sizeof(s_prompt.id), "p-%" PRIu32, ++s_prompt_seq);
    }
    snprintf(s_prompt.title, sizeof(s_prompt.title), "%s", spec->title);
    snprintf(s_prompt.body, sizeof(s_prompt.body), "%s", spec->body);
    s_prompt.button_count = spec->button_count;
    for (int i = 0; i < spec->button_count; i++) {
        snprintf(s_prompt.buttons[i].id, sizeof(s_prompt.buttons[i].id), "%s", spec->buttons[i].id);
        snprintf(s_prompt.buttons[i].label, sizeof(s_prompt.buttons[i].label), "%s", spec->buttons[i].label);
        snprintf(s_prompt.buttons[i].style, sizeof(s_prompt.buttons[i].style), "%s",
                 spec->buttons[i].style[0] ? spec->buttons[i].style : "neutral");
    }
    s_prompt.timeout_ms = spec->has_timeout_ms ? spec->timeout_ms : 30000u;
    s_prompt.remaining_ms = s_prompt.timeout_ms;
    s_prompt_deadline_us = (s_prompt.timeout_ms > 0u) ? (now + (int64_t)s_prompt.timeout_ms * 1000LL) : 0;
    s_prompt_gen++;
    if (s_prompt_gen == 0u) s_prompt_gen = 1u;
    if (s_pack != NULL) {
        s_prompt.bg_rgb = s_pack->theme.bubble_bg;
        s_prompt.border_rgb = s_pack->theme.bubble_border;
        s_prompt.fg_rgb = s_pack->theme.bubble_fg;
        s_prompt.accent_rgb = s_pack->theme.accent_color;
    } else {
        s_prompt.bg_rgb = s_bubble_bg;
        s_prompt.border_rgb = s_bubble_border;
        s_prompt.fg_rgb = s_bubble_fg;
        s_prompt.accent_rgb = 0x38BDF8u;
    }
    xSemaphoreGive(s_engine_lock);
    return 0;
}

void face_app_clear_prompt(void)
{
    if (s_engine_lock == NULL) return;
    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    s_prompt.active = false;
    s_prompt.remaining_ms = 0u;
    s_prompt_deadline_us = 0;
    s_prompt_gen++;
    xSemaphoreGive(s_engine_lock);
}

bool face_app_prompt_button_center(int idx, int *x, int *y)
{
    if (s_engine_lock == NULL || idx < 0 || idx >= FACE_PROMPT_MAX_BUTTONS) return false;
    face_prompt_t *p_snap = heap_caps_malloc(sizeof(*p_snap), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p_snap == NULL) p_snap = malloc(sizeof(*p_snap));
    if (p_snap == NULL) return false;
    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    if (!s_prompt.active || idx >= s_prompt.button_count) {
        xSemaphoreGive(s_engine_lock);
        free(p_snap);
        return false;
    }
    *p_snap = s_prompt;
    xSemaphoreGive(s_engine_lock);
    const face_rect_t r = face_prompt_button_rect(display_width(), display_height(), p_snap, idx);
    free(p_snap);
    if (!r.valid) return false;
    if (x != NULL) *x = (r.x0 + r.x1) / 2;
    if (y != NULL) *y = (r.y0 + r.y1) / 2;
    return true;
}

typedef struct {
    face_prompt_t snap;
    char esc_id[64];
    char esc_title[128];
    char esc_body[320];
    char ebid[48];
    char elbl[64];
    char est[32];
} prompt_json_scratch_t;

__attribute__((noinline))
int face_app_prompt_status_json(char *out, size_t cap)
{
    if (out == NULL || cap < 64) return -1;
    prompt_json_scratch_t *sc = heap_caps_malloc(sizeof(*sc), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (sc == NULL) sc = malloc(sizeof(*sc));
    if (sc == NULL) return -1;
    memset(sc, 0, sizeof(*sc));

    bool presented = false;
    if (s_engine_lock != NULL) {
        xSemaphoreTake(s_engine_lock, portMAX_DELAY);
        sc->snap = s_prompt;
        presented = s_prompt.active && (s_prompt_presented_gen == s_prompt_gen);
        xSemaphoreGive(s_engine_lock);
    }
    if (!sc->snap.active) {
        free(sc);
        const int n = snprintf(out, cap,
                               "{\"active\":false,\"presented\":false,\"id\":\"\",\"title\":\"\",\"body\":\"\""
                               ",\"timeout_ms\":0,\"remaining_ms\":0,\"buttons\":[],\"button_centers\":[]}");
        return (n > 0 && (size_t)n < cap) ? n : -1;
    }
    face_proto_json_escape(sc->esc_id, sizeof(sc->esc_id), sc->snap.id);
    face_proto_json_escape(sc->esc_title, sizeof(sc->esc_title), sc->snap.title);
    face_proto_json_escape(sc->esc_body, sizeof(sc->esc_body), sc->snap.body);

    int off = snprintf(out, cap,
                       "{\"active\":true,\"presented\":%s,\"id\":\"%s\",\"title\":\"%s\",\"body\":\"%s\""
                       ",\"timeout_ms\":%" PRIu32 ",\"remaining_ms\":%" PRIu32 ",\"buttons\":[",
                       presented ? "true" : "false",
                       sc->esc_id, sc->esc_title, sc->esc_body,
                       sc->snap.timeout_ms, sc->snap.remaining_ms);
    if (off < 0 || (size_t)off >= cap) {
        free(sc);
        return -1;
    }

    for (int i = 0; i < sc->snap.button_count; i++) {
        face_proto_json_escape(sc->ebid, sizeof(sc->ebid), sc->snap.buttons[i].id);
        face_proto_json_escape(sc->elbl, sizeof(sc->elbl), sc->snap.buttons[i].label);
        face_proto_json_escape(sc->est, sizeof(sc->est), sc->snap.buttons[i].style);
        const int n = snprintf(out + off, cap - (size_t)off,
                               "%s{\"id\":\"%s\",\"label\":\"%s\",\"style\":\"%s\"}",
                               i ? "," : "", sc->ebid, sc->elbl, sc->est);
        if (n < 0 || (size_t)(off + n) >= cap) {
            free(sc);
            return -1;
        }
        off += n;
    }

    int mid = snprintf(out + off, cap - (size_t)off, "],\"button_centers\":[");
    if (mid < 0 || (size_t)(off + mid) >= cap) {
        free(sc);
        return -1;
    }
    off += mid;

    const int sw = display_width();
    const int sh = display_height();
    for (int i = 0; i < sc->snap.button_count; i++) {
        const face_rect_t r = face_prompt_button_rect(sw, sh, &sc->snap, i);
        const int cx = r.valid ? (r.x0 + r.x1) / 2 : sw / 2;
        const int cy = r.valid ? (r.y0 + r.y1) / 2 : sh / 2;
        const int n = snprintf(out + off, cap - (size_t)off, "%s[%d,%d]", i ? "," : "", cx, cy);
        if (n < 0 || (size_t)(off + n) >= cap) {
            free(sc);
            return -1;
        }
        off += n;
    }

    const int end = snprintf(out + off, cap - (size_t)off, "]}");
    free(sc);
    if (end < 0 || (size_t)(off + end) >= cap) return -1;
    return off + end;
}

/* ---- M21: Native overlay widgets ---- */

int face_app_show_widget(const face_widget_spec_t *spec)
{
    if (s_engine_lock == NULL || spec == NULL) return -1;
    const face_widget_kind_t kind = face_widget_kind_from_name(spec->kind);
    if (kind == FACE_WIDGET_NONE) {
        face_app_clear_widget();
        return 0;
    }
    if (spec->title[0] == '\0') return -1;
    face_app_wake();

    const int64_t now = esp_timer_get_time();
    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    memset(&s_widget, 0, sizeof(s_widget));
    s_widget.kind = kind;
    snprintf(s_widget.title, sizeof(s_widget.title), "%s", spec->title);
    snprintf(s_widget.subtitle, sizeof(s_widget.subtitle), "%s", spec->subtitle);
    int val = spec->value;
    if (val < 0) val = 0;
    if (val > 100) val = 100;
    s_widget.value = val;
    int icnt = spec->item_count;
    if (icnt < 0) icnt = 0;
    if (icnt > FACE_WIDGET_MAX_ITEMS) icnt = FACE_WIDGET_MAX_ITEMS;
    s_widget.item_count = icnt;
    for (int i = 0; i < icnt; i++) {
        snprintf(s_widget.items[i].label, sizeof(s_widget.items[i].label), "%s", spec->items[i].label);
        snprintf(s_widget.items[i].value, sizeof(s_widget.items[i].value), "%s", spec->items[i].value);
        int st = spec->items[i].status;
        if (st < 0 || st > 3) st = 0;
        s_widget.items[i].status = st;
    }
    s_widget.ttl_ms = spec->has_ttl_ms ? spec->ttl_ms : 30000u;
    s_widget.remaining_ms = s_widget.ttl_ms;
    s_widget_deadline_us = (s_widget.ttl_ms > 0u) ? (now + (int64_t)s_widget.ttl_ms * 1000LL) : 0;
    if (s_pack != NULL) {
        s_widget.bg_rgb = s_pack->theme.bubble_bg;
        s_widget.border_rgb = s_pack->theme.bubble_border;
        s_widget.fg_rgb = s_pack->theme.bubble_fg;
        s_widget.accent_rgb = s_pack->theme.accent_color;
    } else {
        s_widget.bg_rgb = s_bubble_bg;
        s_widget.border_rgb = s_bubble_border;
        s_widget.fg_rgb = s_bubble_fg;
        s_widget.accent_rgb = 0x38BDF8u;
    }
    xSemaphoreGive(s_engine_lock);
    return 0;
}

void face_app_clear_widget(void)
{
    if (s_engine_lock == NULL) return;
    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    s_widget.kind = FACE_WIDGET_NONE;
    s_widget.remaining_ms = 0u;
    s_widget_deadline_us = 0;
    xSemaphoreGive(s_engine_lock);
}

typedef struct {
    face_widget_t snap;
    char esc_title[96];
    char esc_sub[192];
    char elbl[80];
    char eval[48];
} widget_json_scratch_t;

__attribute__((noinline))
int face_app_widget_status_json(char *out, size_t cap)
{
    if (out == NULL || cap < 64) return -1;
    widget_json_scratch_t *sc = heap_caps_malloc(sizeof(*sc), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (sc == NULL) sc = malloc(sizeof(*sc));
    if (sc == NULL) return -1;
    memset(sc, 0, sizeof(*sc));
    if (s_engine_lock != NULL) {
        xSemaphoreTake(s_engine_lock, portMAX_DELAY);
        sc->snap = s_widget;
        xSemaphoreGive(s_engine_lock);
    }
    if (sc->snap.kind == FACE_WIDGET_NONE) {
        free(sc);
        const int n = snprintf(out, cap,
                               "{\"active\":false,\"kind\":\"none\",\"title\":\"\",\"subtitle\":\"\""
                               ",\"value\":0,\"ttl_ms\":0,\"remaining_ms\":0,\"items\":[]}");
        return (n > 0 && (size_t)n < cap) ? n : -1;
    }
    face_proto_json_escape(sc->esc_title, sizeof(sc->esc_title), sc->snap.title);
    face_proto_json_escape(sc->esc_sub, sizeof(sc->esc_sub), sc->snap.subtitle);

    int off = snprintf(out, cap,
                       "{\"active\":true,\"kind\":\"%s\",\"title\":\"%s\",\"subtitle\":\"%s\""
                       ",\"value\":%d,\"ttl_ms\":%" PRIu32 ",\"remaining_ms\":%" PRIu32 ",\"items\":[",
                       face_widget_kind_name(sc->snap.kind), sc->esc_title, sc->esc_sub,
                       sc->snap.value, sc->snap.ttl_ms, sc->snap.remaining_ms);
    if (off < 0 || (size_t)off >= cap) {
        free(sc);
        return -1;
    }

    for (int i = 0; i < sc->snap.item_count; i++) {
        face_proto_json_escape(sc->elbl, sizeof(sc->elbl), sc->snap.items[i].label);
        face_proto_json_escape(sc->eval, sizeof(sc->eval), sc->snap.items[i].value);
        const int n = snprintf(out + off, cap - (size_t)off,
                               "%s{\"label\":\"%s\",\"value\":\"%s\",\"status\":%d}",
                               i ? "," : "", sc->elbl, sc->eval, sc->snap.items[i].status);
        if (n < 0 || (size_t)(off + n) >= cap) {
            free(sc);
            return -1;
        }
        off += n;
    }
    const int end = snprintf(out + off, cap - (size_t)off, "]}");
    free(sc);
    if (end < 0 || (size_t)(off + end) >= cap) return -1;
    return off + end;
}

/* ---- M18: Semantic agent runtime & personality profiles ---- */

int face_app_set_activity(const char *source, const char *state, const char *detail,
                          int priority, uint32_t ttl_ms, bool *applied_out,
                          char *preempted_by, size_t preempted_cap)
{
    if (applied_out) *applied_out = false;
    if (!s_running || s_engine_lock == NULL || !s_agent_inited) return -1;
    const face_activity_id_t act = face_agent_activity_from_name(state);
    if (act >= FACE_ACT_COUNT) return -1;
    bool applied = false;
    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    const int rc = face_agent_set_activity(&s_agent, source, act, detail, priority, ttl_ms,
                                           &applied, preempted_by, preempted_cap);
    if (rc == 0 && applied && !s_ota_active) {
        apply_agent_plan_locked();
    }
    xSemaphoreGive(s_engine_lock);
    if (applied_out) *applied_out = applied;
    if (rc == 0 && applied && detail != NULL && detail[0] != '\0') {
        face_app_say(detail, (ttl_ms > 0 && ttl_ms < 8000u) ? ttl_ms : 4000u,
                     FACE_TEXT_TOAST, NULL, false);
    }
    return rc;
}

static bool expr_exists_locked(const char *name)
{
    if (name == NULL || name[0] == '\0') return true;
    if (s_pack != NULL) {
        const face_pack_t *ap = (s_has_pending_pack && s_pending_pack != NULL) ? s_pending_pack : s_pack;
        if (face_pack_find_expr(ap, name) != NULL) return true;
    }
    return face_expression_find(name) != NULL;
}

static bool anim_exists_locked(const char *name)
{
    if (name == NULL || name[0] == '\0') return true;
    if (s_pack == NULL) return false;
    const face_pack_t *ap = (s_has_pending_pack && s_pending_pack != NULL) ? s_pending_pack : s_pack;
    return face_pack_find_anim(ap, name) != NULL;
}

bool face_app_perform(const char *source, int priority, uint32_t ttl_ms,
                      const char *expr, const char *anim, bool has_look,
                      float look_x, float look_y, const char *say_text,
                      char *preempted_by, size_t preempted_cap)
{
    if (preempted_by && preempted_cap > 0) preempted_by[0] = '\0';
    if (!s_running || s_engine_lock == NULL || !s_agent_inited) return false;
    const int64_t now = esp_timer_get_time();
    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    if (!expr_exists_locked(expr) || !anim_exists_locked(anim)) {
        xSemaphoreGive(s_engine_lock);
        return false;
    }
    const bool ok = face_agent_try_perform(&s_agent, source, priority, ttl_ms,
                                           preempted_by, preempted_cap);
    if (ok) {
        if (expr != NULL && expr[0] != '\0') {
            const face_pack_t *ap = (s_has_pending_pack && s_pending_pack != NULL) ? s_pending_pack : s_pack;
            const face_pack_expr_t *pe = (ap != NULL) ? face_pack_find_expr(ap, expr) : NULL;
            if (pe != NULL) {
                (void)face_express_pose(&s_engine, pe->name, &pe->pose, pe->settle_ms,
                                        pe->spring, 1.0f, ttl_ms ? ttl_ms : 5000u);
            } else {
                (void)face_express(&s_engine, expr, 1.0f, ttl_ms ? ttl_ms : 5000u);
            }
        }
        if (anim != NULL && anim[0] != '\0' && s_pack != NULL) {
            const face_pack_t *ap = (s_has_pending_pack && s_pending_pack != NULL) ? s_pending_pack : s_pack;
            (void)face_anim_player_start(&s_anim, ap, &s_engine, anim, 1);
        }
        if (has_look) {
            face_look(&s_engine, look_x, look_y);
        }
        if (say_text != NULL && say_text[0] != '\0') {
            const uint32_t say_ms = (ttl_ms > 0 && ttl_ms < 10000u) ? ttl_ms : 4500u;
            snprintf(s_say_text, sizeof(s_say_text), "%s", say_text);
            s_say_style = FACE_TEXT_BUBBLE;
            s_say_start_us = now;
            s_say_end_us = now + (int64_t)say_ms * 1000LL;
            s_say_auto_talk = false;
        }
    }
    xSemaphoreGive(s_engine_lock);
    if (ok) {
        face_app_wake();
    }
    return ok;
}

int face_app_set_personality(const char *name)
{
    const face_personality_id_t pid = face_agent_profile_from_name(name);
    if (pid >= FACE_PROF_COUNT) return -1;
    snprintf(s_profile_pref, sizeof(s_profile_pref), "%s", face_agent_profile_name(pid));
    if (s_engine_lock != NULL && s_agent_inited) {
        xSemaphoreTake(s_engine_lock, portMAX_DELAY);
        (void)face_agent_set_profile(&s_agent, pid);
        apply_agent_plan_locked();
        xSemaphoreGive(s_engine_lock);
    }
    save_prefs_nvs();
    return 0;
}

const char *face_app_get_personality(void)
{
    return s_agent_inited ? face_agent_profile_name(s_agent.profile) : s_profile_pref;
}

bool face_app_release_agent(const char *source)
{
    if (!s_agent_inited || s_engine_lock == NULL) return false;
    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    const bool ok = face_agent_release(&s_agent, source);
    if (ok) apply_agent_plan_locked();
    xSemaphoreGive(s_engine_lock);
    return ok;
}

void face_app_clear_agents(void)
{
    if (!s_agent_inited || s_engine_lock == NULL) return;
    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    face_agent_clear_all(&s_agent);
    apply_agent_plan_locked();
    xSemaphoreGive(s_engine_lock);
}

int face_app_agent_status_json(char *out, size_t cap)
{
    if (!s_agent_inited || s_engine_lock == NULL || out == NULL || cap < 64) {
        if (out && cap > 2) snprintf(out, cap, "{}");
        return -1;
    }
    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    const int n = face_agent_status_json(&s_agent, out, cap);
    xSemaphoreGive(s_engine_lock);
    return n;
}

bool face_app_is_offline(void)
{
    return s_agent_inited && s_agent.offline_active;
}

void face_app_set_ota_progress(bool active, int percent, const char *stage_text)
{
    if (s_engine_lock == NULL) {
        return;
    }
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    const bool was_active = s_ota_active;
    s_ota_active = active;
    s_ota_percent = percent;
    snprintf(s_ota_stage, sizeof(s_ota_stage), "%s", stage_text ? stage_text : "");
    if (active) {
        touch_activity_now();
        wake_locked();
        face_anim_player_stop(&s_anim, &s_engine);
        if (percent >= 100 && stage_text != NULL &&
            (strstr(stage_text, "complete") != NULL || strstr(stage_text, "Rebooting") != NULL)) {
            (void)express_with_pack_locked("starstruck", 1.0f, 0);
            face_look(&s_engine, 0.0f, 0.0f);
        } else {
            if (!was_active) {
                (void)express_with_pack_locked("curious", 1.0f, 0);
            }
            /* Eyes track the progress bar smoothly from left to right. */
            const float gx = -0.75f + 1.50f * ((float)percent / 100.0f);
            face_look(&s_engine, gx, 0.55f);
        }
    } else if (was_active) {
        s_engine.reaction[0] = '\0';
        if (s_pack != NULL) {
            apply_pack_mood_locked(s_pack);
        }
    }
    xSemaphoreGive(s_engine_lock);
}

void face_app_say(const char *text, uint32_t ms, face_text_style_t style,
                  const char *face_name, bool auto_talk)
{
    if (s_engine_lock == NULL || text == NULL) {
        return;
    }
    if (ms < 400) ms = 5000;
    if (ms > 60000) ms = 60000;
    face_app_wake();
    const int64_t now = esp_timer_get_time();
    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    if (face_name != NULL && face_name[0] != '\0') {
        (void)express_with_pack_locked(face_name, 1.0f, ms);
    }
    snprintf(s_say_text, sizeof(s_say_text), "%s", text);
    s_say_style = style;
    s_say_start_us = now;
    s_say_end_us = now + (int64_t)ms * 1000LL;
    s_say_auto_talk = auto_talk;
    if (auto_talk) {
        face_set_talk(&s_engine, 0.55f);
    }
    xSemaphoreGive(s_engine_lock);
}

void face_app_clear_text(void)
{
    if (s_engine_lock == NULL) {
        return;
    }
    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    s_say_text[0] = '\0';
    if (s_say_auto_talk) {
        face_set_talk(&s_engine, 0.0f);
        s_say_auto_talk = false;
    }
    xSemaphoreGive(s_engine_lock);
}

static void queue_pending_pack_locked(face_pack_t *parsed)
{
    if (s_pending_pack != NULL) {
        free(s_pending_pack);
    }
    s_pending_pack = parsed;
    s_has_pending_pack = true;
    face_anim_player_stop(&s_anim, &s_engine);
    s_engine.reaction[0] = '\0';
    apply_pack_mood_locked(parsed);
}

int face_app_apply_pack_json(const char *json, size_t len, bool persist,
                             char *err_buf, size_t err_len)
{
    if (!s_running || s_engine_lock == NULL || s_pack_op_lock == NULL) {
        if (err_buf && err_len) snprintf(err_buf, err_len, "face not running");
        return -1;
    }
    face_app_wake();
    face_pack_t *parsed = heap_caps_malloc(sizeof(*parsed), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (parsed == NULL) {
        parsed = malloc(sizeof(*parsed));
    }
    if (parsed == NULL) {
        if (err_buf && err_len) snprintf(err_buf, err_len, "out of memory");
        return -1;
    }
    if (face_pack_parse_json(json, len, parsed, err_buf, err_len) != 0) {
        free(parsed);
        return -1;
    }
    xSemaphoreTake(s_pack_op_lock, portMAX_DELAY);
    if (persist) {
        const esp_err_t serr = pack_storage_save(json, len);
        if (serr != ESP_OK) {
            xSemaphoreGive(s_pack_op_lock);
            ESP_LOGW(TAG, "persist pack failed: %s", esp_err_to_name(serr));
            free(parsed);
            if (err_buf && err_len) snprintf(err_buf, err_len, "persist failed: %s", esp_err_to_name(serr));
            return -1;
        }
    }
    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    queue_pending_pack_locked(parsed);
    xSemaphoreGive(s_engine_lock);
    xSemaphoreGive(s_pack_op_lock);
    return 0;
}

int face_app_reset_pack(void)
{
    if (!s_running || s_engine_lock == NULL || s_pack_op_lock == NULL) {
        return -1;
    }
    face_app_wake();
    face_pack_t *def = heap_caps_malloc(sizeof(*def), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (def == NULL) {
        def = malloc(sizeof(*def));
    }
    if (def == NULL) {
        return -1;
    }
    face_pack_init_default(def);
    xSemaphoreTake(s_pack_op_lock, portMAX_DELAY);
    const esp_err_t cerr = pack_storage_clear();
    if (cerr != ESP_OK) {
        xSemaphoreGive(s_pack_op_lock);
        ESP_LOGW(TAG, "pack_storage_clear failed: %s", esp_err_to_name(cerr));
        free(def);
        return -1;
    }
    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    queue_pending_pack_locked(def);
    xSemaphoreGive(s_engine_lock);
    xSemaphoreGive(s_pack_op_lock);
    return 0;
}

int face_app_get_pack_summary(char *out, size_t out_len)
{
    if (out == NULL || out_len < 64 || s_engine_lock == NULL || s_pack == NULL) {
        return -1;
    }
    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    const face_pack_t *src = (s_has_pending_pack && s_pending_pack != NULL) ? s_pending_pack : s_pack;
    const int n = face_pack_summary_json(src, out, out_len);
    xSemaphoreGive(s_engine_lock);
    return n;
}

int face_app_animate(const char *name, int loops)
{
    if (!s_running || s_engine_lock == NULL || s_pack == NULL || name == NULL) {
        return -1;
    }
    face_app_wake();
    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    const face_pack_t *active_pack = (s_has_pending_pack && s_pending_pack != NULL) ? s_pending_pack : s_pack;
    const int rc = face_anim_player_start(&s_anim, active_pack, &s_engine, name, loops);
    xSemaphoreGive(s_engine_lock);
    return rc;
}

void face_app_stop_anim(void)
{
    if (s_engine_lock == NULL) {
        return;
    }
    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    face_anim_player_stop(&s_anim, &s_engine);
    xSemaphoreGive(s_engine_lock);
}

int face_app_expression_list_json(char *out, size_t out_len)
{
    if (out == NULL || out_len < 32) return -1;
    int off = snprintf(out, out_len, "[");
    const int bn = face_expression_count();
    for (int i = 0; i < bn; i++) {
        int n = snprintf(out + off, out_len - (size_t)off, "%s\"%s\"", i ? "," : "", face_expression_name(i));
        if (n < 0 || (size_t)(off + n) >= out_len) return -1;
        off += n;
    }
    if (s_engine_lock != NULL && s_pack != NULL) {
        xSemaphoreTake(s_engine_lock, portMAX_DELAY);
        const face_pack_t *active_pack = (s_has_pending_pack && s_pending_pack != NULL) ? s_pending_pack : s_pack;
        for (int i = 0; i < active_pack->expr_count; i++) {
            const char *en = active_pack->exprs[i].name;
            if (face_expression_find(en) != NULL) continue; /* already listed as built-in */
            char esc[96];
            face_proto_json_escape(esc, sizeof(esc), en);
            int n = snprintf(out + off, out_len - (size_t)off, ",\"%s\"", esc);
            if (n < 0 || (size_t)(off + n) >= out_len) {
                xSemaphoreGive(s_engine_lock);
                return -1;
            }
            off += n;
        }
        xSemaphoreGive(s_engine_lock);
    }
    int end = snprintf(out + off, out_len - (size_t)off, "]");
    if (end < 0 || (size_t)(off + end) >= out_len) return -1;
    return off + end;
}

int face_app_animation_list_json(char *out, size_t out_len)
{
    if (out == NULL || out_len < 16) return -1;
    int off = snprintf(out, out_len, "[");
    if (s_engine_lock != NULL && s_pack != NULL) {
        xSemaphoreTake(s_engine_lock, portMAX_DELAY);
        const face_pack_t *active_pack = (s_has_pending_pack && s_pending_pack != NULL) ? s_pending_pack : s_pack;
        for (int i = 0; i < active_pack->anim_count; i++) {
            char esc[96];
            face_proto_json_escape(esc, sizeof(esc), active_pack->anims[i].name);
            int n = snprintf(out + off, out_len - (size_t)off, "%s\"%s\"", i ? "," : "", esc);
            if (n < 0 || (size_t)(off + n) >= out_len) {
                xSemaphoreGive(s_engine_lock);
                return -1;
            }
            off += n;
        }
        xSemaphoreGive(s_engine_lock);
    }
    int end = snprintf(out + off, out_len - (size_t)off, "]");
    if (end < 0 || (size_t)(off + end) >= out_len) return -1;
    return off + end;
}

/* The commands themselves; the caller holds the engine. */
static int command_locked(int argc, char **argv)
{
    const char *command = argv[0];

    if (strcmp(command, "face") == 0 || strcmp(command, "express") == 0) {
        if (argc < 2) {
            printf("usage: face NAME [INTENSITY 0..1] [HOLD_MS, 0 = until the next command]\n");
            return 1;
        }
        const float intensity = (argc > 2) ? (float)atof(argv[2]) : 1.0f;
        const uint32_t hold_ms = (argc > 3) ? (uint32_t)atoi(argv[3]) : 0;
        if (express_with_pack_locked(argv[1], intensity, hold_ms) != 0) {
            printf("no face named \"%s\" (type faces for the list)\n", argv[1]);
        } else {
            if (s_sound_enabled) {
                audio_play_expression_async(argv[1]);
            }
            printf("ok face %s\n", argv[1]);
        }
        return 1;
    }
    if (strcmp(command, "sound") == 0) {
        if (argc < 2) {
            printf("sound is %s\n", s_sound_enabled ? "on" : "off");
        } else if (strcmp(argv[1], "on") == 0) {
            s_sound_enabled = true;
            save_prefs_nvs();
            printf("ok sound on\n");
        } else if (strcmp(argv[1], "off") == 0) {
            s_sound_enabled = false;
            save_prefs_nvs();
            printf("ok sound off\n");
        } else {
            printf("usage: sound [on|off]\n");
        }
        return 1;
    }
    if (strcmp(command, "mood") == 0) {
        if (argc < 2 || set_mood_with_pack_locked(argv[1]) != 0) {
            printf("usage: mood NAME (type faces for the list)\n");
        } else {
            printf("ok mood %s\n", argv[1]);
        }
        return 1;
    }
    if (strcmp(command, "look") == 0) {
        face_look(&s_engine, (argc > 1) ? (float)atof(argv[1]) : 0.0f,
                  (argc > 2) ? (float)atof(argv[2]) : 0.0f);
        printf("ok look\n");
        return 1;
    }
    if (strcmp(command, "talk") == 0) {
        face_set_talk(&s_engine, (argc > 1) ? (float)atof(argv[1]) : 0.0f);
        printf("ok talk\n");
        return 1;
    }
    if (strcmp(command, "blink") == 0) {
        face_blink_now(&s_engine);
        printf("ok blink\n");
        return 1;
    }
    if (strcmp(command, "faces") == 0) {
        print_faces();
        return 1;
    }
    if (strcmp(command, "state") == 0) {
        const char *reaction = face_state(&s_engine);
        printf("mood %s, showing %s, %d touch(es) so far\n", s_engine.mood,
               (reaction[0] == '\0') ? "the mood" : reaction, s_touch_count);
        return 1;
    }
    if (strcmp(command, "fps") == 0) {
        const int ticks = (s_report.ticks > 0) ? s_report.ticks : 1;
        printf("last second: %d frames drawn, %d of them changed and shown; per frame: %" PRId32
               " us in total = %" PRId32 " background/plate + %" PRId32 " restoring + %" PRId32
               " features (max total %" PRId32 "); %ld pixels blended\n",
               s_report.ticks, s_report.shown, (int32_t)(s_report.draw_us / ticks),
               (int32_t)(s_report.plate_us / ticks), (int32_t)(s_report.restore_us / ticks),
               (int32_t)(s_report.features_us / ticks), (int32_t)s_report.max_draw_us,
               (long)(s_report.pixels / ticks));
        printf("  of the background work: rebuilding the background %" PRId32
               " us, composing the disc %" PRId32 " us\n",
               (int32_t)(s_report.background_us / ticks), (int32_t)(s_report.disc_us / ticks));
        printf("  showing the buffer: %" PRId32 " us per frame\n",
               (int32_t)(s_report.show_us / ticks));
        printf("  features by group, per frame: blush %" PRId32 " us, eyes %" PRId32
               " us, eyebrows %" PRId32 " us, mouth %" PRId32 " us, mark %" PRId32 " us\n",
               (int32_t)(s_report.part_us[0] / ticks), (int32_t)(s_report.part_us[1] / ticks),
               (int32_t)(s_report.part_us[2] / ticks), (int32_t)(s_report.part_us[3] / ticks),
               (int32_t)(s_report.part_us[4] / ticks));
        return 1;
    }
    return 0;
}

int face_app_command(int argc, char **argv)
{
    if (argc < 1 || !s_running) {
        /* Not a face command, or the face never started. */
        return 0;
    }
    xSemaphoreTake(s_engine_lock, portMAX_DELAY);
    const int handled = command_locked(argc, argv);
    xSemaphoreGive(s_engine_lock);
    return handled;
}

/* =========================================================================
 * M23–M27: Glass Mind, Tactile Canvas & Desk Look, Living Room Sense,
 *          Living Desk World, and Physical Scrapbook Viewer
 * ========================================================================= */

void face_app_set_mind_tap_callback(face_mind_tap_cb_t cb)
{
    s_mind_tap_cb = cb;
}

void face_app_set_canvas_send_callback(face_canvas_send_cb_t cb)
{
    s_canvas_send_cb = cb;
}

void face_app_set_sense_callback(face_sense_cb_t cb)
{
    s_sense_cb = cb;
}

/* ---- M23: Glass Mind & Swarm Terrarium ---- */

esp_err_t face_app_mind_mutate(bool activate, face_mind_mutate_fn_t fn, void *ctx)
{
    if (!s_running || s_overlay_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
    if (!s_running || s_mind == NULL) {
        xSemaphoreGive(s_overlay_lock);
        return ESP_ERR_INVALID_STATE;
    }
    if (activate && s_world != NULL) {
        s_world->active = false;
    }
    if (fn != NULL && fn != mind_open_mutate && s_mind_live_system) {
        face_mind_clear(s_mind);
        s_mind_live_system = false;
    }
    if (fn != NULL) {
        fn(s_mind, ctx);
    }
    const bool off = (s_mind->mode == FACE_MIND_OFF);
    update_overlay_fast_flags_locked();
    xSemaphoreGive(s_overlay_lock);
    if (activate) {
        face_app_wake();
        set_hud_open_safe(false, false);
    }
    if (off) {
        s_mind_touch_down = false;
    }
    request_full_redraw();
    return ESP_OK;
}

void face_app_mind_clear(void)
{
    if (s_overlay_lock == NULL) return;
    xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
    if (s_mind != NULL) {
        face_mind_clear(s_mind);
        s_mind->mode = FACE_MIND_OFF;
    }
    s_mind_live_system = false;
    update_overlay_fast_flags_locked();
    xSemaphoreGive(s_overlay_lock);
    s_mind_touch_down = false;
    request_full_redraw();
}

int face_app_mind_status_json(char *out, size_t cap)
{
    if (out == NULL || cap < 32u) return -1;
    if (s_overlay_lock != NULL) {
        xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
        if (s_running && s_mind != NULL) {
            const int n = face_mind_status_json(s_mind, out, cap);
            xSemaphoreGive(s_overlay_lock);
            return n;
        }
        xSemaphoreGive(s_overlay_lock);
    }
    const int n = snprintf(out, cap,
                           "{\"active\":false,\"mode\":\"none\",\"title\":\"\","
                           "\"selected\":\"\",\"node_count\":0,\"edge_count\":0,"
                           "\"packet_count\":0,\"nodes\":[],\"edges\":[]}");
    return (n > 0 && (size_t)n < cap) ? n : -1;
}

bool face_app_mind_is_active(void)
{
    if (s_overlay_lock == NULL || !s_any_overlay_fast) return false;
    xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
    const bool on = (s_running && s_mind != NULL && s_mind->mode != FACE_MIND_OFF);
    xSemaphoreGive(s_overlay_lock);
    return on;
}

/* ---- M24: Shared Tactile Canvas & Desk Vision Look ---- */

esp_err_t face_app_canvas_mutate(bool activate, bool release_bg,
                                 face_canvas_mutate_fn_t fn, void *ctx)
{
    if (!s_running || s_overlay_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (activate) {
        face_app_scrapbook_close();
    }
    uint16_t *old_bg = NULL;
    xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
    if (!s_running || s_canvas == NULL) {
        xSemaphoreGive(s_overlay_lock);
        return ESP_ERR_INVALID_STATE;
    }
    if (activate && s_world != NULL) {
        s_world->active = false;
    }
    if (fn != NULL) {
        fn(s_canvas, ctx);
    }
    if (release_bg || s_canvas->mode != FACE_CANVAS_ANNOTATE) {
        face_canvas_set_backdrop(s_canvas, NULL, 0, 0);
        old_bg = s_canvas_bg;
        s_canvas_bg = NULL;
    }
    const bool off = (s_canvas->mode == FACE_CANVAS_OFF);
    s_canvas_gen++;
    if (s_canvas_gen == 0u) s_canvas_gen = 1u;
    update_overlay_fast_flags_locked();
    xSemaphoreGive(s_overlay_lock);
    free(old_bg);
    if (activate) {
        face_app_wake();
        set_hud_open_safe(false, false);
    }
    if (off) {
        s_canvas_touch_down = false;
    }
    request_full_redraw();
    return ESP_OK;
}

void face_app_canvas_clear(void)
{
    if (s_overlay_lock == NULL) return;
    uint16_t *old_bg = NULL;
    xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
    if (s_canvas != NULL) {
        face_canvas_clear_all(s_canvas);
        face_canvas_set_backdrop(s_canvas, NULL, 0, 0);
        s_canvas->mode = FACE_CANVAS_OFF;
    }
    old_bg = s_canvas_bg;
    s_canvas_bg = NULL;
    s_canvas_gen++;
    if (s_canvas_gen == 0u) s_canvas_gen = 1u;
    update_overlay_fast_flags_locked();
    xSemaphoreGive(s_overlay_lock);
    free(old_bg);
    s_canvas_touch_down = false;
    request_full_redraw();
}

static int desk_align_up(int v, int align)
{
    return (v + align - 1) & ~(align - 1);
}

static esp_err_t decode_jpeg_to_letterbox_565(const uint8_t *jpeg, size_t jpeg_len,
                                              uint16_t *dst_fb, int dst_w, int dst_h)
{
    jpeg_decoder_handle_t jdec = NULL;
    uint8_t *dec_in = NULL;
    uint16_t *dec_out = NULL;
    size_t dec_in_cap = 0;
    size_t dec_out_cap = 0;
    esp_err_t err = ESP_OK;

    const jpeg_decode_engine_cfg_t ecfg = {
        .intr_priority = 0,
        .timeout_ms = 250,
    };
    err = jpeg_new_decoder_engine(&ecfg, &jdec);
    if (err != ESP_OK || jdec == NULL) {
        return (err != ESP_OK) ? err : ESP_ERR_NO_MEM;
    }

    const jpeg_decode_memory_alloc_cfg_t in_cfg = {
        .buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER,
    };
    dec_in = jpeg_alloc_decoder_mem(jpeg_len, &in_cfg, &dec_in_cap);
    if (dec_in == NULL || dec_in_cap < jpeg_len) {
        err = ESP_ERR_NO_MEM;
        goto done;
    }
    memcpy(dec_in, jpeg, jpeg_len);

    jpeg_decode_picture_info_t info = { 0 };
    err = jpeg_decoder_get_info(dec_in, (uint32_t)jpeg_len, &info);
    if (err != ESP_OK || info.width == 0 || info.height == 0 ||
        info.width > 1600 || info.height > 1200) {
        err = (err == ESP_OK) ? ESP_ERR_INVALID_SIZE : err;
        goto done;
    }

    int mcux = 16;
    if (info.sample_method == JPEG_DOWN_SAMPLING_YUV444 ||
        info.sample_method == JPEG_DOWN_SAMPLING_GRAY) {
        mcux = 8;
    }
    const int src_stride = desk_align_up((int)info.width, mcux);
    const size_t out_req = (size_t)desk_align_up((int)info.width, 16) *
                           (size_t)desk_align_up((int)info.height, 16) * sizeof(uint16_t);
    const jpeg_decode_memory_alloc_cfg_t out_cfg = {
        .buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER,
    };
    dec_out = jpeg_alloc_decoder_mem(out_req, &out_cfg, &dec_out_cap);
    if (dec_out == NULL || dec_out_cap < out_req) {
        err = ESP_ERR_NO_MEM;
        goto done;
    }

    const jpeg_decode_cfg_t dec_cfg = {
        .output_format = JPEG_DECODE_OUT_FORMAT_RGB565,
        .rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,
        .conv_std = JPEG_YUV_RGB_CONV_STD_BT601,
    };
    uint32_t decoded = 0;
    err = jpeg_decoder_process(jdec, &dec_cfg, dec_in, (uint32_t)jpeg_len,
                               (uint8_t *)dec_out, (uint32_t)dec_out_cap, &decoded);
    if (err != ESP_OK) {
        goto done;
    }

    /* Fill letterbox backdrop (#0B1020) and scale un-mirrored so desk text reads naturally. */
    fill_solid_rgb565(dst_fb, dst_w, dst_h, 0x0884u);
    const int sw = (int)info.width;
    const int sh = (int)info.height;
    int fit_w, fit_h;
    if ((int64_t)sw * (int64_t)dst_h >= (int64_t)dst_w * (int64_t)sh) {
        fit_w = dst_w;
        fit_h = (int)(((int64_t)sh * (int64_t)dst_w + (sw / 2)) / sw);
    } else {
        fit_h = dst_h;
        fit_w = (int)(((int64_t)sw * (int64_t)dst_h + (sh / 2)) / sh);
    }
    if (fit_w < 1) fit_w = 1;
    if (fit_w > dst_w) fit_w = dst_w;
    if (fit_h < 1) fit_h = 1;
    if (fit_h > dst_h) fit_h = dst_h;
    const int ox = (dst_w - fit_w) / 2;
    const int oy = (dst_h - fit_h) / 2;

    const uint32_t x_step = (uint32_t)(((uint64_t)sw << 16) / (uint32_t)fit_w);
    const uint32_t y_step = (uint32_t)(((uint64_t)sh << 16) / (uint32_t)fit_h);
    uint32_t sy_fp = 0;
    for (int y = 0; y < fit_h; y++) {
        int sy = (int)(sy_fp >> 16);
        if (sy >= sh) sy = sh - 1;
        const uint16_t *srow = dec_out + (size_t)sy * (size_t)src_stride;
        uint16_t *drow = dst_fb + (size_t)(oy + y) * (size_t)dst_w + ox;
        uint32_t sx_fp = 0;
        for (int x = 0; x < fit_w; x++) {
            int sx = (int)(sx_fp >> 16);
            if (sx >= sw) sx = sw - 1;
            drow[x] = srow[sx];
            sx_fp += x_step;
        }
        sy_fp += y_step;
    }

done:
    if (dec_out != NULL) heap_caps_free(dec_out);
    if (dec_in != NULL) heap_caps_free(dec_in);
    if (jdec != NULL) (void)jpeg_del_decoder_engine(jdec);
    return err;
}

esp_err_t face_app_desk_look(const char *title, int *photo_w, int *photo_h, size_t *photo_bytes)
{
    if (!s_running || s_overlay_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    uint32_t start_gen = 0;
    xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
    if (!s_running || s_canvas == NULL) {
        xSemaphoreGive(s_overlay_lock);
        return ESP_ERR_INVALID_STATE;
    }
    start_gen = s_lifecycle_gen;
    xSemaphoreGive(s_overlay_lock);

    face_app_wake();
    set_hud_open_safe(false, false);
    display_stream_close();
    media_player_clear("desk_look");
    face_app_scrapbook_close();
    face_app_mind_clear();

    uint8_t *jpeg = NULL;
    size_t jpeg_len = 0;
    int cw = 1288, ch = 728;
    esp_err_t err = camera_take_jpeg(&jpeg, &jpeg_len, &cw, &ch);
    if (err != ESP_OK || jpeg == NULL || jpeg_len == 0) {
        free(jpeg);
        return (err != ESP_OK) ? err : ESP_FAIL;
    }

    const int sw = display_width();
    const int sh = display_height();
    const size_t bg_bytes = (size_t)sw * (size_t)sh * sizeof(uint16_t);
    uint16_t *new_bg = heap_caps_malloc(bg_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (new_bg == NULL) {
        free(jpeg);
        return ESP_ERR_NO_MEM;
    }

    err = decode_jpeg_to_letterbox_565(jpeg, jpeg_len, new_bg, sw, sh);
    free(jpeg);
    if (err != ESP_OK) {
        free(new_bg);
        return err;
    }

    uint16_t *old_bg = NULL;
    uint32_t target_cgen = 0;
    xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
    if (!s_running || s_canvas == NULL || s_lifecycle_gen != start_gen) {
        xSemaphoreGive(s_overlay_lock);
        free(new_bg);
        return ESP_ERR_INVALID_STATE;
    }
    if (s_world != NULL) s_world->active = false;
    old_bg = s_canvas_bg;
    s_canvas_bg = new_bg;
    face_canvas_clear_all(s_canvas);
    face_canvas_set_viewport(s_canvas, sw, sh);
    face_canvas_set_mode(s_canvas, FACE_CANVAS_ANNOTATE,
                         (title != NULL && title[0] != '\0') ? title : "Desk Look");
    face_canvas_set_backdrop(s_canvas, s_canvas_bg, sw, sh);
    s_canvas_gen++;
    if (s_canvas_gen == 0u) s_canvas_gen = 1u;
    target_cgen = s_canvas_gen;
    update_overlay_fast_flags_locked();
    xSemaphoreGive(s_overlay_lock);
    free(old_bg);

    /* Stop any live camera preview only after the frozen canvas backdrop is ready,
     * so snapping from Desk Look live view reuses the warm hub with zero fox-face flash. */
    camera_mirror_stop();

    request_full_redraw();

    /* M28-M11 / R2-M28-M2: return ESP_OK ONLY when Core 1 has presented this exact
     * target_cgen so an immediate /api/screenshot is guaranteed to show the Desk Look backdrop. */
    esp_err_t wait_err = ESP_ERR_TIMEOUT;
    const int64_t wait_end = esp_timer_get_time() + 300000LL;
    for (;;) {
        xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
        if (!s_running || s_lifecycle_gen != start_gen ||
            s_canvas == NULL || s_canvas->mode != FACE_CANVAS_ANNOTATE ||
            s_canvas_gen != target_cgen) {
            wait_err = ESP_ERR_INVALID_STATE;
        } else if (s_canvas_presented_gen == target_cgen) {
            wait_err = ESP_OK;
        }
        xSemaphoreGive(s_overlay_lock);
        if (wait_err != ESP_ERR_TIMEOUT) {
            break;
        }
        if (esp_timer_get_time() >= wait_end) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (wait_err != ESP_OK) {
        ESP_LOGW(TAG, "desk_look presentation wait failed: %s (target_cgen=%" PRIu32 ")",
                 esp_err_to_name(wait_err), target_cgen);
        return wait_err;
    }

    if (photo_w) *photo_w = cw;
    if (photo_h) *photo_h = ch;
    if (photo_bytes) *photo_bytes = jpeg_len;
    return ESP_OK;
}

int face_app_canvas_status_json(char *out, size_t cap)
{
    if (out == NULL || cap < 32u) return -1;
    if (s_overlay_lock != NULL) {
        xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
        if (s_running && s_canvas != NULL) {
            const int n = face_canvas_status_json(s_canvas, out, cap);
            xSemaphoreGive(s_overlay_lock);
            return n;
        }
        xSemaphoreGive(s_overlay_lock);
    }
    const int n = snprintf(out, cap,
                           "{\"active\":false,\"mode\":\"none\",\"title\":\"\","
                           "\"has_photo\":false,\"ink_index\":0,\"ink_name\":\"cyan\","
                           "\"ink_color\":\"#38BDF8\",\"user_strokes\":0,"
                           "\"user_points\":0,\"ai_strokes\":0,\"ai_animating\":false,"
                           "\"callout_count\":0}");
    return (n > 0 && (size_t)n < cap) ? n : -1;
}

int face_app_canvas_export_json(char *out, size_t cap)
{
    if (out == NULL || cap < 32u) return -1;
    if (s_overlay_lock != NULL) {
        xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
        if (s_running && s_canvas != NULL) {
            const int n = face_canvas_export_json(s_canvas, out, cap);
            xSemaphoreGive(s_overlay_lock);
            return n;
        }
        xSemaphoreGive(s_overlay_lock);
    }
    const int n = snprintf(out, cap,
                           "{\"active\":false,\"mode\":\"none\",\"title\":\"\","
                           "\"width\":1024,\"height\":600,\"has_photo\":false,"
                           "\"user_strokes\":[],\"callouts\":[],\"ai_strokes\":0}");
    return (n > 0 && (size_t)n < cap) ? n : -1;
}

bool face_app_canvas_is_active(void)
{
    if (s_overlay_lock == NULL || !s_any_overlay_fast) return false;
    xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
    const bool on = (s_running && s_canvas != NULL && s_canvas->mode != FACE_CANVAS_OFF);
    xSemaphoreGive(s_overlay_lock);
    return on;
}

/* ---- M26: Living Room Sense (opt-in acoustic monitor + room sync + gestures) ---- */

static bool sense_worker_should_run(uint32_t my_gen)
{
    if (s_sense_stop_req || s_sense_ctrl_lock == NULL) {
        return false;
    }
    xSemaphoreTake(s_sense_ctrl_lock, portMAX_DELAY);
    const bool ok = (s_sense_state == SENSE_RUNNING && s_sense_gen == my_gen);
    xSemaphoreGive(s_sense_ctrl_lock);
    return ok;
}

static void sense_acoustic_task(void *arg)
{
    const uint32_t my_gen = (uint32_t)(uintptr_t)arg;
    enum { SENSE_CHUNK = 512 };
    int16_t *pcm = malloc(SENSE_CHUNK * sizeof(int16_t));
    int slot_hint = -1;

    audio_mic_badge_acquire();
    if (pcm != NULL) {
        while (sense_worker_should_run(my_gen)) {
            const esp_err_t err = audio_read_sense_chunk(pcm, SENSE_CHUNK, &slot_hint);
            if (!sense_worker_should_run(my_gen)) {
                break;
            }
            if (err == ESP_ERR_INVALID_STATE) {
                vTaskDelay(pdMS_TO_TICKS(50));
                continue;
            }
            if (err != ESP_OK) {
                vTaskDelay(pdMS_TO_TICKS(50));
                continue;
            }
            face_sense_result_t res;
            memset(&res, 0, sizeof(res));
            char rm[12] = "indoor";
            if (s_overlay_lock != NULL) {
                xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
                if (s_sense != NULL) {
                    face_sense_process_pcm16(s_sense, pcm, SENSE_CHUNK, AUDIO_SAMPLE_RATE, &res);
                }
                snprintf(rm, sizeof(rm), "%s", s_sense_room_mood);
                xSemaphoreGive(s_overlay_lock);
            }
            if (res.cue != FACE_SENSE_CUE_NONE && s_sense_cb != NULL) {
                s_sense_cb(face_sense_cue_name(res.cue), "acoustic",
                           res.cue_confidence, res.ambient_db, rm);
            }
        }
    }
    free(pcm);
    audio_mic_badge_release();

    if (s_sense_ctrl_lock != NULL) {
        xSemaphoreTake(s_sense_ctrl_lock, portMAX_DELAY);
        if (s_sense_gen == my_gen) {
            s_sense_task = NULL;
            s_sense_acoustic = false;
            s_sense_state = SENSE_STOPPED;
            s_sense_done_gen = my_gen;
        }
        if (s_sense_done_sem != NULL) xSemaphoreGive(s_sense_done_sem);
        xSemaphoreGive(s_sense_ctrl_lock);
    }
    vTaskDelete(NULL);
}

static esp_err_t sense_acoustic_start(void)
{
    if (s_sense_ctrl_lock == NULL || s_sense_done_sem == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (audio_microphone_init() != ESP_OK) {
        return ESP_FAIL;
    }

    const int64_t deadline = esp_timer_get_time() + 1500000LL;
    for (;;) {
        xSemaphoreTake(s_sense_ctrl_lock, portMAX_DELAY);
        if (!s_running) {
            xSemaphoreGive(s_sense_ctrl_lock);
            return ESP_ERR_INVALID_STATE;
        }
        if (s_sense_state == SENSE_RUNNING && s_sense_task != NULL) {
            s_sense_acoustic = true;
            xSemaphoreGive(s_sense_ctrl_lock);
            return ESP_OK;
        }
        if (s_sense_state == SENSE_STOPPING || s_sense_task != NULL) {
            const int64_t now = esp_timer_get_time();
            xSemaphoreGive(s_sense_ctrl_lock);
            if (now >= deadline) {
                return ESP_ERR_TIMEOUT;
            }
            const uint32_t rem_ms = (uint32_t)((deadline - now + 999LL) / 1000LL);
            (void)xSemaphoreTake(s_sense_done_sem, pdMS_TO_TICKS(rem_ms > 100u ? 100u : rem_ms));
            continue;
        }
        /* SENSE_STOPPED and s_sense_task == NULL */
        if (s_overlay_lock != NULL) {
            xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
            if (s_sense != NULL) face_sense_reset(s_sense);
            xSemaphoreGive(s_overlay_lock);
        }
        s_sense_stop_req = false;
        (void)xSemaphoreTake(s_sense_done_sem, 0);
        uint32_t gen = ++s_sense_gen;
        if (gen == 0u) gen = ++s_sense_gen;
        if (xTaskCreatePinnedToCore(sense_acoustic_task, "sense_mic", 4096,
                                    (void *)(uintptr_t)gen, 3, &s_sense_task, 0) != pdPASS) {
            s_sense_task = NULL;
            s_sense_acoustic = false;
            s_sense_state = SENSE_STOPPED;
            xSemaphoreGive(s_sense_ctrl_lock);
            return ESP_ERR_NO_MEM;
        }
        s_sense_state = SENSE_RUNNING;
        s_sense_acoustic = true;
        xSemaphoreGive(s_sense_ctrl_lock);
        return ESP_OK;
    }
}

static bool sense_acoustic_stop(void)
{
    if (s_sense_ctrl_lock == NULL) {
        s_sense_stop_req = true;
        return (s_sense_task == NULL && s_sense_state == SENSE_STOPPED);
    }
    xSemaphoreTake(s_sense_ctrl_lock, portMAX_DELAY);
    if (s_sense_state == SENSE_STOPPED && s_sense_task == NULL) {
        s_sense_acoustic = false;
        xSemaphoreGive(s_sense_ctrl_lock);
        return true;
    }
    s_sense_stop_req = true;
    s_sense_state = SENSE_STOPPING;
    const uint32_t target_gen = s_sense_gen;
    xSemaphoreGive(s_sense_ctrl_lock);

    const int64_t deadline = esp_timer_get_time() + 1500000LL;
    for (;;) {
        xSemaphoreTake(s_sense_ctrl_lock, portMAX_DELAY);
        const bool stopped = (s_sense_state == SENSE_STOPPED && s_sense_task == NULL);
        if (stopped) {
            s_sense_acoustic = false;
            xSemaphoreGive(s_sense_ctrl_lock);
            return true;
        }
        /* If a newer generation superseded target_gen while shutting down, keep
         * requesting stop until no acoustic worker remains alive (R2-M28-H3). */
        if (!s_running && s_sense_state == SENSE_RUNNING) {
            s_sense_stop_req = true;
            s_sense_state = SENSE_STOPPING;
        }
        xSemaphoreGive(s_sense_ctrl_lock);

        const int64_t now = esp_timer_get_time();
        if (now >= deadline) {
            ESP_LOGW(TAG, "sense_acoustic_stop timed out waiting for gen %" PRIu32, target_gen);
            return false;
        }
        const uint32_t rem_ms = (uint32_t)((deadline - now + 999LL) / 1000LL);
        (void)xSemaphoreTake(s_sense_done_sem, pdMS_TO_TICKS(rem_ms > 100u ? 100u : rem_ms));
    }
}

esp_err_t face_app_set_sense(const face_sense_cfg_patch_t *patch)
{
    if (!s_running || patch == NULL || s_overlay_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    const bool prev_room_sync = s_sense_room_sync;
    const bool prev_gestures = s_sense_gestures;

    if (patch->has_room_sync) s_sense_room_sync = patch->room_sync;
    if (patch->has_gestures) s_sense_gestures = patch->gestures;
    if (patch->has_auto_pause_on_palm) s_sense_auto_pause_on_palm = patch->auto_pause_on_palm;

    if (s_sense_room_sync || s_sense_gestures) {
        face_app_wake();
    }
    const esp_err_t verr = sync_camera_vision_consumer();
    if (verr != ESP_OK) {
        s_sense_room_sync = prev_room_sync;
        s_sense_gestures = prev_gestures;
        (void)sync_camera_vision_consumer();
        return verr;
    }

    if (prev_room_sync && !s_sense_room_sync && !s_sleeping && !s_ota_active) {
        s_applied_brightness = s_day_brightness;
        (void)display_brightness(s_day_brightness);
    }

    if (patch->has_acoustic) {
        if (patch->acoustic) {
            face_app_wake();
            const esp_err_t aerr = sense_acoustic_start();
            if (aerr != ESP_OK) {
                return aerr;
            }
        } else {
            if (!sense_acoustic_stop()) {
                return ESP_ERR_TIMEOUT;
            }
        }
    }
    return ESP_OK;
}

void face_app_get_sense_flags(bool *room_sync, bool *acoustic,
                              bool *gestures, bool *auto_pause_on_palm)
{
    bool ac = false;
    if (s_sense_ctrl_lock != NULL) {
        xSemaphoreTake(s_sense_ctrl_lock, portMAX_DELAY);
        ac = s_sense_acoustic;
        xSemaphoreGive(s_sense_ctrl_lock);
    }
    if (room_sync) *room_sync = s_sense_room_sync;
    if (acoustic) *acoustic = ac;
    if (gestures) *gestures = s_sense_gestures;
    if (auto_pause_on_palm) *auto_pause_on_palm = s_sense_auto_pause_on_palm;
}

int face_app_sense_status_json(char *out, size_t cap)
{
    if (out == NULL || cap < 128u) return -1;
    int hr = -1;
    time_t tnow = time(NULL);
    struct tm tm_info;
    if (tnow > 1700000000 && localtime_r(&tnow, &tm_info) != NULL) {
        hr = tm_info.tm_hour;
    }
    float luma = 0.5f;
    char rm[12] = "indoor";
    char lg[16] = "";
    char core_json[256] = { 0 };
    bool have_core = false;
    if (s_overlay_lock != NULL) {
        xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
        if (s_running && s_sense != NULL) {
            luma = s_sense_room_luma;
            snprintf(rm, sizeof(rm), "%s", s_sense_room_mood);
            snprintf(lg, sizeof(lg), "%s", s_sense_last_gesture);
            if (face_sense_status_json(s_sense, luma, hr, s_day_brightness,
                                       core_json, sizeof(core_json)) > 0) {
                have_core = true;
            }
        }
        xSemaphoreGive(s_overlay_lock);
    }
    if (!have_core) {
        snprintf(core_json, sizeof(core_json),
                 "{\"ambient_db\":-90.0,\"noisy\":false,\"last_cue\":\"none\","
                 "\"cue_count\":0,\"target_brightness\":%d,"
                 "\"warmth\":0.30,\"kelvin\":5000,\"tint\":\"neutral\"}",
                 s_day_brightness);
    }
    bool ac = false;
    if (s_sense_ctrl_lock != NULL) {
        xSemaphoreTake(s_sense_ctrl_lock, portMAX_DELAY);
        ac = s_sense_acoustic;
        xSemaphoreGive(s_sense_ctrl_lock);
    }
    char esc_rm[24], esc_lg[32];
    face_proto_json_escape(esc_rm, sizeof(esc_rm), rm);
    face_proto_json_escape(esc_lg, sizeof(esc_lg), lg);
    const char *tail = (core_json[0] == '{') ? (core_json + 1) : "}";
    const int n = snprintf(out, cap,
                           "{\"room_sync\":%s,\"acoustic\":%s,\"gestures\":%s,"
                           "\"auto_pause_on_palm\":%s,\"room_luma\":%.3f,"
                           "\"room_mood\":\"%s\",\"last_gesture\":\"%s\",%s",
                           s_sense_room_sync ? "true" : "false",
                           ac ? "true" : "false",
                           s_sense_gestures ? "true" : "false",
                           s_sense_auto_pause_on_palm ? "true" : "false",
                           (double)luma, esc_rm, esc_lg, tail);
    return (n > 0 && (size_t)n < cap) ? n : -1;
}

/* ---- M27a: Living Desk World ---- */

esp_err_t face_app_set_world(bool has_active, bool active,
                             const char *idle_mode, const char *scene)
{
    if (!s_running || s_overlay_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (idle_mode != NULL && idle_mode[0] != '\0' &&
        strcmp(idle_mode, "sleep") != 0 && strcmp(idle_mode, "world") != 0) {
        return ESP_ERR_INVALID_ARG;
    }
    face_world_scene_t sc = FACE_WORLD_BANGKOK;
    bool has_scene = (scene != NULL && scene[0] != '\0');
    if (has_scene) {
        if (strcmp(scene, "bangkok") != 0 && strcmp(scene, "garden") != 0 &&
            strcmp(scene, "cosmos") != 0) {
            return ESP_ERR_INVALID_ARG;
        }
        sc = face_world_scene_from_name(scene);
    }
    const bool has_idle_mode = (idle_mode != NULL && idle_mode[0] != '\0');
    const bool world_idle = has_idle_mode && (strcmp(idle_mode, "world") == 0);
    xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
    if (!s_running || s_world == NULL) {
        xSemaphoreGive(s_overlay_lock);
        return ESP_ERR_INVALID_STATE;
    }
    if (has_idle_mode) {
        face_world_set_idle_mode(s_world, idle_mode);
    }
    if (has_scene) {
        face_world_set_scene(s_world, sc);
    }
    if (has_active) {
        face_world_set_active(s_world, active);
    }
    update_overlay_fast_flags_locked();
    xSemaphoreGive(s_overlay_lock);
    if (has_active && active) {
        s_world_entered_us = esp_timer_get_time();
        face_app_wake();
        set_hud_open_safe(false, false);
    } else if (has_active && !active && s_sleeping) {
        face_app_wake();
    }
    /* Synchronize committed sleep idle_mode, backlight & telemetry immediately (R2-M28-M3, M4). */
    if (has_idle_mode) {
        apply_sleep_policy(false, true, world_idle);
    }
    request_full_redraw();
    return ESP_OK;
}

int face_app_world_status_json(char *out, size_t cap)
{
    if (out == NULL || cap < 96u) return -1;
    if (s_overlay_lock != NULL) {
        xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
        if (s_running && s_world != NULL) {
            const int n = face_world_status_json(s_world, out, cap);
            xSemaphoreGive(s_overlay_lock);
            return n;
        }
        xSemaphoreGive(s_overlay_lock);
    }
    const int n = snprintf(out, cap,
                           "{\"active\":false,\"idle_mode\":\"sleep\",\"scene\":\"bangkok\","
                           "\"companion\":\"chilling\",\"hour\":14,\"minute\":0,"
                           "\"room_mood\":\"indoor\",\"daylight\":1.00}");
    return (n > 0 && (size_t)n < cap) ? n : -1;
}

bool face_app_world_is_active(void)
{
    return world_is_showing_now();
}

/* ---- M27b: Physical Scrapbook viewer overlay ---- */

esp_err_t face_app_scrapbook_show(int index)
{
    if (!s_running || s_overlay_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    const int cnt = scrapbook_count();
    if (cnt <= 0 || index < 0 || index >= cnt) {
        return ESP_ERR_NOT_FOUND;
    }
    xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
    if (!s_running) {
        xSemaphoreGive(s_overlay_lock);
        return ESP_ERR_INVALID_STATE;
    }
    if (s_world != NULL) s_world->active = false;
    s_scrapbook_idx = index;
    s_scrapbook_showing = true;
    update_overlay_fast_flags_locked();
    xSemaphoreGive(s_overlay_lock);
    face_app_wake();
    set_hud_open_safe(false, false);
    request_full_redraw();
    return ESP_OK;
}

void face_app_scrapbook_close(void)
{
    if (s_overlay_lock != NULL) {
        xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
        s_scrapbook_showing = false;
        update_overlay_fast_flags_locked();
        xSemaphoreGive(s_overlay_lock);
    }
    if (s_scrapbook_render_lock != NULL) {
        xSemaphoreTake(s_scrapbook_render_lock, portMAX_DELAY);
        scrapbook_viewer_release();
        xSemaphoreGive(s_scrapbook_render_lock);
    } else {
        scrapbook_viewer_release();
    }
    request_full_redraw();
}

void face_app_scrapbook_get_view(bool *showing, int *current_idx)
{
    bool sh = false;
    int idx = 0;
    if (s_overlay_lock != NULL) {
        xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
        sh = s_scrapbook_showing;
        idx = s_scrapbook_idx;
        xSemaphoreGive(s_overlay_lock);
    }
    if (showing) *showing = sh;
    if (current_idx) *current_idx = idx;
}

void face_app_scrapbook_clamp_after_delete(void)
{
    const int cnt = scrapbook_count();
    if (cnt <= 0) {
        face_app_scrapbook_close();
        return;
    }
    if (s_overlay_lock != NULL) {
        xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
        if (s_scrapbook_idx >= cnt) s_scrapbook_idx = cnt - 1;
        if (s_scrapbook_idx < 0) s_scrapbook_idx = 0;
        xSemaphoreGive(s_overlay_lock);
    }
}

void face_app_clear_all_overlays(void)
{
    audio_synth_stop();
    (void)sense_acoustic_stop();
    s_sense_room_sync = false;
    s_sense_gestures = false;
    (void)sync_camera_vision_consumer();
    face_app_ruview_clear(true);
    face_app_scrapbook_close();
    face_app_canvas_clear();
    face_app_mind_clear();
    if (s_overlay_lock != NULL) {
        xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
        if (s_world != NULL) s_world->active = false;
        ensure_launcher_inited_locked();
        face_launcher_set_open(&s_launcher, false);
        update_overlay_fast_flags_locked();
        xSemaphoreGive(s_overlay_lock);
    }
}

/* =========================================================================
 * M29: RuView Wi-Fi CSI Human Sensing (lazy PSRAM allocation; 0 B idle)
 * ========================================================================= */

void face_app_set_ruview_callback(face_ruview_event_cb_t cb)
{
    s_ruview_cb = cb;
}

bool face_app_ruview_is_active(void)
{
    if (s_overlay_lock == NULL || !s_any_overlay_fast) return false;
    xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
    const bool act = (s_ruview != NULL && s_ruview->active);
    xSemaphoreGive(s_overlay_lock);
    return act;
}

bool face_app_ruview_is_sensing(void)
{
    return s_ruview_sensing_fast;
}

esp_err_t face_app_ruview_set(bool has_active, bool active,
                              bool has_sensing, bool sensing,
                              bool has_c6, bool c6,
                              bool has_udp, bool udp,
                              uint8_t hz,
                              bool has_promisc, bool promisc,
                              bool has_react, bool react,
                              bool has_view_3d, bool view_3d,
                              bool recalibrate)
{
    if (!s_running || s_overlay_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    bool start_bridge = false;
    bool stop_bridge = false;
    bool b_c6 = true, b_udp = true, b_promisc = false;
    uint8_t b_hz = KAG_CSI_HZ_DEFAULT;
    bool wake_screen = false;
    face_ruview_t *to_free = NULL;
    face_ruview_t *snap_to_free = NULL;

    /* Pre-allocate lazily outside lock if we might need s_ruview */
    face_ruview_t *fresh = NULL;
    face_ruview_t *fresh_snap = NULL;
    const bool might_alloc = (has_active && active) || (has_sensing && sensing);
    if (might_alloc) {
        fresh = heap_caps_calloc(1, sizeof(*fresh), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        fresh_snap = heap_caps_malloc(sizeof(*fresh_snap), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (fresh == NULL || fresh_snap == NULL) {
            free(fresh);
            free(fresh_snap);
            return ESP_ERR_NO_MEM;
        }
        face_ruview_init(fresh);
    }

    xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
    if (has_c6) s_ruview_c6_cfg = c6;
    if (has_udp) s_ruview_udp_cfg = udp;
    if (hz >= KAG_CSI_HZ_MIN && hz <= KAG_CSI_HZ_MAX) s_ruview_hz_cfg = hz;
    if (has_promisc) s_ruview_promisc_cfg = promisc;

    if (s_ruview == NULL && fresh != NULL) {
        s_ruview = fresh;
        fresh = NULL;
        face_ruview_set_view_3d(s_ruview, s_ruview_view_3d_cfg);
    }
    if (s_ruview_snap == NULL && fresh_snap != NULL) {
        s_ruview_snap = fresh_snap;
        fresh_snap = NULL;
    }

    if (s_ruview != NULL) {
        if (has_active) {
            face_ruview_set_active(s_ruview, active);
            if (active) {
                wake_screen = true;
                if (s_world != NULL) s_world->active = false;
                if (s_mind != NULL) s_mind->mode = FACE_MIND_OFF;
                if (s_canvas != NULL) s_canvas->mode = FACE_CANVAS_OFF;
                s_scrapbook_showing = false;
            }
        }
        const bool was_sensing = s_ruview->sensing;
        if (has_sensing) {
            face_ruview_set_sensing(s_ruview, sensing);
            if (sensing) {
                start_bridge = true;
            } else if (was_sensing) {
                stop_bridge = true;
            }
        } else if (was_sensing && (has_c6 || has_udp || has_promisc || hz != 0u)) {
            start_bridge = true;
        }
        if (has_react) {
            face_ruview_set_react_face(s_ruview, react);
        }
        if (has_view_3d) {
            s_ruview_view_3d_cfg = view_3d;
            face_ruview_set_view_3d(s_ruview, view_3d);
        }
        if (recalibrate) {
            face_ruview_recalibrate(s_ruview);
        }

        b_c6 = s_ruview_c6_cfg;
        b_udp = s_ruview_udp_cfg;
        b_hz = s_ruview_hz_cfg;
        b_promisc = s_ruview_promisc_cfg;

        if (!s_ruview->active && !s_ruview->sensing) {
            to_free = s_ruview;
            snap_to_free = s_ruview_snap;
            s_ruview = NULL;
            s_ruview_snap = NULL;
            s_ruview_last_present = false;
            s_ruview_last_fall = false;
        }
    }
    update_overlay_fast_flags_locked();
    xSemaphoreGive(s_overlay_lock);

    if (fresh != NULL) free(fresh);
    if (fresh_snap != NULL) free(fresh_snap);
    if (to_free != NULL) free(to_free);
    if (snap_to_free != NULL) free(snap_to_free);
    if (wake_screen) face_app_wake();

    if (stop_bridge) {
        (void)ruview_bridge_stop_sensing();
    } else if (start_bridge) {
        (void)ruview_bridge_start_sensing(b_c6, b_udp, b_hz, b_promisc);
    }
    return ESP_OK;
}

void face_app_ruview_clear(bool stop_sensing)
{
    bool do_stop = false;
    face_ruview_t *to_free = NULL;
    face_ruview_t *snap_to_free = NULL;
    if (s_overlay_lock != NULL) {
        xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
        if (s_ruview != NULL) {
            face_ruview_set_active(s_ruview, false);
            if (stop_sensing) {
                if (s_ruview->sensing) do_stop = true;
                face_ruview_set_sensing(s_ruview, false);
            }
            if (!s_ruview->active && !s_ruview->sensing) {
                to_free = s_ruview;
                snap_to_free = s_ruview_snap;
                s_ruview = NULL;
                s_ruview_snap = NULL;
                s_ruview_last_present = false;
                s_ruview_last_fall = false;
            }
        }
        update_overlay_fast_flags_locked();
        xSemaphoreGive(s_overlay_lock);
    }
    if (to_free != NULL) free(to_free);
    if (snap_to_free != NULL) free(snap_to_free);
    if (do_stop || stop_sensing) {
        (void)ruview_bridge_stop_sensing();
    }
}

void face_app_ruview_ingest_packet(const uint8_t *data, size_t len,
                                   bool from_c6, int8_t fallback_rssi)
{
    (void)fallback_rssi;
    if (data == NULL || len < 8u || s_overlay_lock == NULL || !s_ruview_sensing_fast) {
        return;
    }
    bool ok = false;
    bool r_pres = false, r_fall = false, r_react = false;
    int r_np = 0;
    float r_br = 0.0f, r_hr = 0.0f, r_me = 0.0f;
    if (xSemaphoreTake(s_overlay_lock, pdMS_TO_TICKS(10)) == pdTRUE) {
        if (s_ruview != NULL && s_ruview->sensing) {
            const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000LL);
            ok = face_ruview_ingest_packet(s_ruview, data, len, now_ms, from_c6, false);
            if (ok) {
                r_pres = s_ruview->present;
                r_fall = s_ruview->fall_alert;
                r_np = (int)s_ruview->n_persons;
                r_br = s_ruview->breathing_bpm;
                r_hr = s_ruview->heartrate_bpm;
                r_me = s_ruview->motion_energy;
                r_react = s_ruview->react_face;
            }
        }
        xSemaphoreGive(s_overlay_lock);
    }
    if (ok) {
        maybe_emit_ruview_edges(r_pres, r_fall, r_np, r_br, r_hr, r_me, r_react);
    }
}

int face_app_ruview_status_json(char *out, size_t cap)
{
    if (out == NULL || cap < 64u) return -1;
    if (s_overlay_lock == NULL) {
        return snprintf(out, cap,
                        "{\"active\":false,\"sensing\":false,\"react_face\":false,\"view_3d\":%s,"
                        "\"pose_stream\":false,\"frames_pose\":0,\"calibrating\":false,"
                        "\"calib_pct\":0,\"present\":false,\"n_persons\":0,\"fall_alert\":false,"
                        "\"breathing_bpm\":0.0,\"heartrate_bpm\":0.0,\"motion_energy\":0.0,"
                        "\"presence_score\":0.0,\"thresh_high\":0.0,\"thresh_low\":0.0,"
                        "\"sample_hz\":0.0,\"pps\":0.0,\"frames_c6\":0,"
                        "\"frames_udp\":0,\"rssi\":0,\"nodes\":[]}",
                        s_ruview_view_3d_cfg ? "true" : "false");
    }
    int n = -1;
    xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
    if (s_ruview != NULL) {
        n = face_ruview_status_json(s_ruview, out, cap);
    } else {
        n = snprintf(out, cap,
                     "{\"active\":false,\"sensing\":false,\"react_face\":false,\"view_3d\":%s,"
                     "\"pose_stream\":false,\"frames_pose\":0,\"calibrating\":false,"
                     "\"calib_pct\":0,\"present\":false,\"n_persons\":0,\"fall_alert\":false,"
                     "\"breathing_bpm\":0.0,\"heartrate_bpm\":0.0,\"motion_energy\":0.0,"
                     "\"presence_score\":0.0,\"thresh_high\":0.0,\"thresh_low\":0.0,"
                     "\"sample_hz\":0.0,\"pps\":0.0,\"frames_c6\":0,"
                     "\"frames_udp\":0,\"rssi\":0,\"nodes\":[]}",
                     s_ruview_view_3d_cfg ? "true" : "false");
    }
    xSemaphoreGive(s_overlay_lock);
    return n;
}

/* =========================================================================
 * Kagamian OS app launcher & 2-way host companion
 * ========================================================================= */

static void ensure_launcher_inited_locked(void)
{
    if (!s_launcher_inited) {
        face_launcher_init(&s_launcher);
        s_launcher_snap = s_launcher;
        s_launcher_inited = true;
        s_os_host_connected = false;
        s_launcher_open_fast = false;
    }
}

static void sync_launcher_runtime_locked(void)
{
    ensure_launcher_inited_locked();
    snprintf(s_launcher.time_str, sizeof(s_launcher.time_str), "%s", s_clock_text);
    s_launcher.wifi_connected = s_net_wifi_connected;
    s_launcher.eth_connected = s_net_eth_connected;
    s_launcher.wifi_bars = s_net_wifi_bars;
    battery_info_t bi;
    battery_get_cached(&bi);
    s_launcher.battery_present = bi.present;
    s_launcher.battery_charging = bi.charging;
    s_launcher.battery_pct = bi.percent;
    s_launcher.battery_mv = bi.voltage_mv;

    net_voice_stats_t vs;
    memset(&vs, 0, sizeof(vs));
    net_voice_get_stats(&vs);

    face_launcher_set_running(&s_launcher, "ruview",
                              s_ruview != NULL && s_ruview->active, NULL);
    face_launcher_set_running(&s_launcher, "world",
                              s_world != NULL && s_world->active, NULL);
    face_launcher_set_running(&s_launcher, "canvas",
                              s_canvas != NULL && s_canvas->mode != FACE_CANVAS_OFF, NULL);
    const bool cam_live = camera_mirror_is_active();
    const bool cam_is_desk = (camera_preview_mode() == CAMERA_PREVIEW_DESK_LOOK);
    face_launcher_set_running(&s_launcher, "desk_look",
                              (s_canvas != NULL && s_canvas->mode == FACE_CANVAS_ANNOTATE) ||
                                  (cam_live && cam_is_desk) ||
                                  s_desk_look_pending,
                              NULL);
    face_launcher_set_running(&s_launcher, "mirror", cam_live && !cam_is_desk, NULL);
    face_launcher_set_running(&s_launcher, "mind",
                              s_mind != NULL && s_mind->mode != FACE_MIND_OFF, NULL);
    face_launcher_set_running(&s_launcher, "scrapbook", s_scrapbook_showing, NULL);
    face_launcher_set_running(&s_launcher, "synth", audio_synth_is_active(), NULL);
    face_launcher_set_running(&s_launcher, "vision", s_vision_enabled, NULL);
    face_launcher_set_running(&s_launcher, "voice_chat", vs.active || audio_mic_is_active(), NULL);
    face_launcher_set_running(&s_launcher, "screen_stream", display_stream_is_active(), NULL);
}

static void tick_launcher_state(uint32_t dt_ms)
{
    if (s_overlay_lock == NULL) return;
    const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000LL);
    xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
    ensure_launcher_inited_locked();
    face_launcher_tick(&s_launcher, dt_ms, now_ms);
    s_os_host_connected = s_launcher.host_connected;
    xSemaphoreGive(s_overlay_lock);
}

static void close_launcher_overlay(const char *reason, bool emit_event)
{
    bool was_open = false;
    if (s_overlay_lock != NULL) {
        xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
        ensure_launcher_inited_locked();
        was_open = s_launcher.open;
        face_launcher_set_open(&s_launcher, false);
        update_overlay_fast_flags_locked();
        xSemaphoreGive(s_overlay_lock);
    }
    if (was_open) {
        s_need_full_redraw = 2;
        request_full_redraw();
        if (emit_event) {
            net_on_app_close_event("launcher", reason ? reason : "close");
        }
    }
}

static void snapshot_mind_sys_ctx(mind_sys_ctx_t *out)
{
    if (out == NULL) return;
    snprintf(out->pack_name, sizeof(out->pack_name), "Kagamian");
    out->volume = s_volume_pref;
    if (s_engine_lock != NULL) {
        xSemaphoreTake(s_engine_lock, portMAX_DELAY);
        if (s_pack != NULL && s_pack->name[0] != '\0') {
            snprintf(out->pack_name, sizeof(out->pack_name), "%s", s_pack->name);
        }
        out->volume = s_volume_pref;
        xSemaphoreGive(s_engine_lock);
    }
}

static void populate_live_system_mind_locked(face_mind_t *m, const mind_sys_ctx_t *ctx, bool initial)
{
    if (m == NULL) return;

    const uint32_t psram_kb = (uint32_t)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024u);
    const uint32_t int_kb = (uint32_t)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024u);
    const uint32_t up_m = (uint32_t)((esp_timer_get_time() / 1000000LL) / 60LL);
    const bool wifi_ok = s_net_wifi_connected;
    const int rssi = s_net_wifi_rssi;
    const bool c6_ok = ruview_bridge_is_c6_ready();
    const bool c6_sense = ruview_bridge_is_sensing_active();
    const bool cam_on = camera_is_active();
    const bool vis_on = s_vision_enabled;
    const bool synth_on = audio_synth_is_active();
    const bool host_on = s_os_host_connected;
    const char *pname = (ctx != NULL && ctx->pack_name[0] != '\0') ? ctx->pack_name : "Kagamian";
    const int vol = (ctx != NULL) ? ctx->volume : 60;

    char p4_sub[48];
    char wifi_sub[48];
    char mem_sub[48];
    char audio_sub[48];
    const esp_app_desc_t *desc = esp_app_get_description();
    snprintf(p4_sub, sizeof(p4_sub), "v%.16s \xC2\xB7 up %lum",
             (desc != NULL && desc->version[0] != '\0') ? desc->version : "1.5.0",
             (unsigned long)up_m);
    if (wifi_ok) {
        snprintf(wifi_sub, sizeof(wifi_sub), "Online \xC2\xB7 %d dBm", rssi);
    } else {
        snprintf(wifi_sub, sizeof(wifi_sub), "Offline");
    }
    snprintf(mem_sub, sizeof(mem_sub), "%.1fMB PSRAM \xC2\xB7 %uKB",
             (double)psram_kb / 1024.0, (unsigned)int_kb);
    snprintf(audio_sub, sizeof(audio_sub), "Vol %d%% \xC2\xB7 %s",
             vol, synth_on ? "Synth ON" : "Ready");

    const face_mind_node_spec_t specs[7] = {
        {
            .id = "p4", .label = "ESP32-P4", .subtitle = p4_sub,
            .kind = FACE_MIND_KIND_ROOT, .state = FACE_MIND_STATE_PINNED,
            .has_pos = initial, .pinned = true, .x = 0.50f, .y = 0.47f, .energy = 0.9f,
        },
        {
            .id = "persona", .label = pname,
            .subtitle = host_on ? "HOST LIVE \xC2\xB7 AI Ready" : "Standalone \xC2\xB7 Drag nodes",
            .kind = FACE_MIND_KIND_AGENT,
            .state = host_on ? FACE_MIND_STATE_DONE : FACE_MIND_STATE_ACTIVE,
            .has_pos = initial, .pinned = false, .x = 0.50f, .y = 0.20f, .energy = 0.8f,
        },
        {
            .id = "wifi", .label = "Wi-Fi Link", .subtitle = wifi_sub,
            .kind = FACE_MIND_KIND_FILE,
            .state = wifi_ok ? FACE_MIND_STATE_DONE : FACE_MIND_STATE_ALERT,
            .has_pos = initial, .pinned = false, .x = 0.20f, .y = 0.27f, .energy = 0.7f,
        },
        {
            .id = "c6", .label = "ESP32-C6",
            .subtitle = c6_sense ? "CSI Sensing" : (c6_ok ? "CSI Radar Ready" : "SDIO Coprocessor"),
            .kind = FACE_MIND_KIND_FINDING,
            .state = c6_ok ? FACE_MIND_STATE_DONE : FACE_MIND_STATE_WAITING,
            .has_pos = initial, .pinned = false, .x = 0.80f, .y = 0.27f, .energy = 0.75f,
        },
        {
            .id = "mem", .label = "Memory", .subtitle = mem_sub,
            .kind = FACE_MIND_KIND_HYPOTHESIS, .state = FACE_MIND_STATE_ACTIVE,
            .has_pos = initial, .pinned = false, .x = 0.18f, .y = 0.68f, .energy = 0.65f,
        },
        {
            .id = "cam", .label = "OV02C10 Cam",
            .subtitle = vis_on ? "Vision AI Active" : (cam_on ? "Live Feed" : "Ready \xC2\xB7 1288x728"),
            .kind = FACE_MIND_KIND_IDEA,
            .state = (cam_on || vis_on) ? FACE_MIND_STATE_ACTIVE : FACE_MIND_STATE_WAITING,
            .has_pos = initial, .pinned = false, .x = 0.50f, .y = 0.77f, .energy = 0.65f,
        },
        {
            .id = "audio", .label = "ES8311 Audio", .subtitle = audio_sub,
            .kind = FACE_MIND_KIND_IDEA,
            .state = synth_on ? FACE_MIND_STATE_ACTIVE : FACE_MIND_STATE_WAITING,
            .has_pos = initial, .pinned = false, .x = 0.82f, .y = 0.68f, .energy = 0.65f,
        },
    };
    for (int i = 0; i < 7; i++) {
        (void)face_mind_upsert_node(m, &specs[i]);
    }

    if (initial) {
        (void)face_mind_add_edge(m, "p4", "persona", FACE_MIND_EDGE_LINK, "face");
        (void)face_mind_add_edge(m, "p4", "wifi", FACE_MIND_EDGE_LINK, "tcp/ws");
        (void)face_mind_add_edge(m, "p4", "c6", FACE_MIND_EDGE_LINK, "sdio");
        (void)face_mind_add_edge(m, "p4", "mem", FACE_MIND_EDGE_EXPLORE, "psram");
        (void)face_mind_add_edge(m, "p4", "cam", FACE_MIND_EDGE_EXPLORE, "mipi");
        (void)face_mind_add_edge(m, "p4", "audio", FACE_MIND_EDGE_EXPLORE, "i2s");
        (void)face_mind_add_edge(m, "c6", "wifi", FACE_MIND_EDGE_LINK, "csi");

        (void)face_mind_spawn_packet(m, "p4", "wifi", face_mind_rgb_to_565(0x38BDF8u), "ws");
        (void)face_mind_spawn_packet(m, "c6", "p4", face_mind_rgb_to_565(0x34D399u), "csi");
        s_mind_sys_last_us = esp_timer_get_time();
        s_mind_sys_step = 0u;
    }
}

static void mind_open_mutate(face_mind_t *m, void *ctx)
{
    if (m == NULL) return;
    int used = 0;
    for (int i = 0; i < FACE_MIND_MAX_NODES; i++) {
        if (m->nodes[i].used) used++;
    }
    if (used == 0) {
        face_mind_set_mode(m, FACE_MIND_MIND, "Glass Mind - Live System");
        s_mind_live_system = true;
        populate_live_system_mind_locked(m, (const mind_sys_ctx_t *)ctx, true);
    } else {
        face_mind_set_mode(m, FACE_MIND_MIND, m->title[0] != '\0' ? m->title : "Glass Mind");
    }
}

static void canvas_draw_mutate(face_canvas_t *c, void *ctx)
{
    (void)ctx;
    if (c != NULL) {
        face_canvas_set_mode(c, FACE_CANVAS_DRAW, "Sketchpad");
    }
}

static void desk_look_task(void *arg)
{
    (void)arg;
    (void)face_app_desk_look("Desk Look", NULL, NULL, NULL);
    s_desk_look_pending = false;
    vTaskDelete(NULL);
}

static void trigger_desk_look_snap(void)
{
    if (!s_desk_look_pending) {
        s_desk_look_pending = true;
        if (xTaskCreate(desk_look_task, "desk_look", 8192, NULL, 4, NULL) != pdPASS) {
            s_desk_look_pending = false;
            (void)face_app_desk_look("Desk Look", NULL, NULL, NULL);
        }
    }
}

static void maybe_return_to_launcher(const char *app_id)
{
    if (app_id != NULL && app_id[0] != '\0') {
        net_on_app_close_event(app_id, "exit");
    }
    if (!s_return_to_launcher || s_sleeping || s_ota_active) {
        return;
    }
    s_return_to_launcher = false;
    s_launcher_reopen_us = esp_timer_get_time();
    if (s_touch_down) {
        s_wake_swallow_touch = true;
        s_touch_consumed = true;
    }
    (void)face_app_launcher_open(true);
}

static bool handle_camera_preview_touch(int sx, int sy)
{
    const camera_preview_mode_t mode = camera_preview_mode();
    const camera_preview_action_t act = camera_preview_hit_test(sx, sy);
    if (act == CAMERA_PREVIEW_ACT_SNAP) {
        trigger_desk_look_snap();
        return true;
    }
    if (act == CAMERA_PREVIEW_ACT_EXIT) {
        (void)face_app_set_mirror(false);
        maybe_return_to_launcher(mode == CAMERA_PREVIEW_DESK_LOOK ? "desk_look" : "mirror");
        return true;
    }
    return true;
}

static void dispatch_launcher_app(const char *id, const char *label,
                                  face_launcher_kind_t kind, bool running)
{
    const char *kind_str = face_launcher_kind_name(kind);
    const char *safe_id = (id != NULL) ? id : "";
    const char *safe_label = (label != NULL && label[0] != '\0') ? label : safe_id;
    bool was_open = false;
    if (s_overlay_lock != NULL) {
        xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
        ensure_launcher_inited_locked();
        was_open = s_launcher.open;
        xSemaphoreGive(s_overlay_lock);
    }
    net_on_app_launch_event(safe_id, safe_label, kind_str, running);

    const bool host_app = (kind == FL_KIND_HOST) ||
                          (strcmp(safe_id, "voice_chat") == 0) ||
                          (strcmp(safe_id, "screen_stream") == 0);
    if (host_app) {
        if (strcmp(safe_id, "screen_stream") == 0) {
            s_return_to_launcher = true;
        }
        const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000LL);
        if (s_overlay_lock != NULL) {
            xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
            ensure_launcher_inited_locked();
            if (s_launcher.host_connected) {
                char toast[48];
                snprintf(toast, sizeof(toast), "Launching %s...", safe_label);
                face_launcher_set_status(&s_launcher, toast, now_ms, 4000u);
            } else {
                face_launcher_set_status(&s_launcher, "Host offline - run tools/bin/face-os",
                                         now_ms, 5000u);
            }
            xSemaphoreGive(s_overlay_lock);
        }
        request_full_redraw();
        return;
    }

    if (strcmp(safe_id, "synth") == 0) {
        const bool was_on = audio_synth_is_active();
        if (was_on) {
            audio_synth_stop();
        } else {
            (void)audio_synth_start_ambient("lofi_hum", 0);
        }
        if (was_open && s_overlay_lock != NULL) {
            const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000LL);
            xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
            ensure_launcher_inited_locked();
            sync_launcher_runtime_locked();
            face_launcher_set_status(&s_launcher,
                                     was_on ? "Audio Synth: OFF" : "Audio Synth: ON",
                                     now_ms, 3000u);
            xSemaphoreGive(s_overlay_lock);
            request_full_redraw();
        } else {
            close_launcher_overlay("launch", false);
        }
        return;
    }

    if (strcmp(safe_id, "vision") == 0) {
        bool en = false;
        face_app_get_vision(&en, NULL, NULL, NULL, NULL, NULL);
        (void)face_app_set_vision(!en, true, false);
        if (was_open && s_overlay_lock != NULL) {
            const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000LL);
            xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
            ensure_launcher_inited_locked();
            sync_launcher_runtime_locked();
            face_launcher_set_status(&s_launcher,
                                     en ? "Presence Vision: OFF" : "Presence Vision: ON",
                                     now_ms, 3000u);
            xSemaphoreGive(s_overlay_lock);
            request_full_redraw();
        } else {
            close_launcher_overlay("launch", false);
            face_app_say(en ? "Vision off" : "Vision on", 2000, FACE_TEXT_TOAST,
                         en ? "neutral" : "curious", false);
        }
        return;
    }

    if (strcmp(safe_id, "scrapbook") == 0) {
        if (face_app_scrapbook_show(0) != ESP_OK) {
            if (was_open && s_overlay_lock != NULL) {
                const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000LL);
                xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
                ensure_launcher_inited_locked();
                face_launcher_set_status(&s_launcher, "Scrapbook empty - pin a photo first",
                                         now_ms, 4000u);
                xSemaphoreGive(s_overlay_lock);
                request_full_redraw();
            } else {
                close_launcher_overlay("launch", false);
                face_app_say("Scrapbook empty", 2500, FACE_TEXT_TOAST, "curious", false);
            }
            return;
        }
        close_launcher_overlay("launch", false);
        s_return_to_launcher = true;
        return;
    }

    close_launcher_overlay("launch", false);
    s_return_to_launcher = true;

    if (strcmp(safe_id, "ruview") == 0) {
        (void)face_app_ruview_set(true, true, true, true, true, true, true, true,
                                  20, false, false, false, false, true, true, false);
    } else if (strcmp(safe_id, "world") == 0) {
        (void)face_app_set_world(true, true, NULL, "bangkok");
    } else if (strcmp(safe_id, "canvas") == 0) {
        (void)face_app_canvas_mutate(true, true, canvas_draw_mutate, NULL);
    } else if (strcmp(safe_id, "desk_look") == 0) {
        if (start_camera_preview(CAMERA_PREVIEW_DESK_LOOK) != ESP_OK) {
            s_return_to_launcher = false;
            if (was_open) {
                const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000LL);
                (void)face_app_launcher_open(true);
                if (s_overlay_lock != NULL) {
                    xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
                    face_launcher_set_status(&s_launcher, "Camera unavailable", now_ms, 4000u);
                    xSemaphoreGive(s_overlay_lock);
                }
            }
        }
    } else if (strcmp(safe_id, "mirror") == 0) {
        if (start_camera_preview(CAMERA_PREVIEW_MIRROR) != ESP_OK) {
            s_return_to_launcher = false;
            if (was_open) {
                const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000LL);
                (void)face_app_launcher_open(true);
                if (s_overlay_lock != NULL) {
                    xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
                    face_launcher_set_status(&s_launcher, "Camera unavailable", now_ms, 4000u);
                    xSemaphoreGive(s_overlay_lock);
                }
            }
        }
    } else if (strcmp(safe_id, "mind") == 0) {
        mind_sys_ctx_t mctx;
        snapshot_mind_sys_ctx(&mctx);
        (void)face_app_mind_mutate(true, mind_open_mutate, &mctx);
    } else if (strcmp(safe_id, "controls") == 0) {
        face_app_set_hud_open(true);
    }
}

static bool handle_launcher_touch(int w, int h, int sx, int sy, bool is_new)
{
    face_launcher_touch_t tres;
    memset(&tres, 0, sizeof(tres));
    if (s_overlay_lock == NULL) return false;
    xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
    ensure_launcher_inited_locked();
    if (!s_launcher.open) {
        xSemaphoreGive(s_overlay_lock);
        return false;
    }
    tres = face_launcher_touch(&s_launcher, w, h, sx, sy, is_new);
    xSemaphoreGive(s_overlay_lock);

    if (!tres.consumed) return false;
    if (tres.act == FL_ACT_CLOSE) {
        s_return_to_launcher = false;
        close_launcher_overlay("close", true);
    } else if (tres.act == FL_ACT_SLEEP) {
        s_return_to_launcher = false;
        close_launcher_overlay("sleep", false);
        face_app_sleep();
    } else if (tres.act == FL_ACT_LAUNCH) {
        dispatch_launcher_app(tres.app_id, tres.label, tres.kind, tres.running);
    }
    return true;
}

esp_err_t face_app_launcher_open(bool open)
{
    if (!s_running || s_overlay_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (open) {
        face_app_wake();
        set_hud_open_safe(false, false);
    } else {
        s_return_to_launcher = false;
    }
    xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
    ensure_launcher_inited_locked();
    face_launcher_set_open(&s_launcher, open);
    if (open) {
        sync_launcher_runtime_locked();
    }
    update_overlay_fast_flags_locked();
    xSemaphoreGive(s_overlay_lock);
    s_need_full_redraw = 2;
    request_full_redraw();
    return ESP_OK;
}

esp_err_t face_app_launcher_launch(const char *id)
{
    if (!s_running || s_overlay_lock == NULL || id == NULL || id[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    char app_id[24];
    char label[16];
    face_launcher_kind_t kind = FL_KIND_LOCAL;
    bool running = false;
    xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
    ensure_launcher_inited_locked();
    const face_launcher_app_t *app = face_launcher_find_app(&s_launcher, id);
    if (app == NULL) {
        xSemaphoreGive(s_overlay_lock);
        return ESP_ERR_NOT_FOUND;
    }
    snprintf(app_id, sizeof(app_id), "%s", app->id);
    snprintf(label, sizeof(label), "%s", app->label);
    kind = app->kind;
    running = app->running;
    xSemaphoreGive(s_overlay_lock);
    dispatch_launcher_app(app_id, label, kind, running);
    return ESP_OK;
}

esp_err_t face_app_launcher_set_page(int page)
{
    if (!s_running || s_overlay_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (page < 0) page = 0;
    xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
    ensure_launcher_inited_locked();
    face_launcher_set_page(&s_launcher, (uint8_t)page);
    xSemaphoreGive(s_overlay_lock);
    request_full_redraw();
    return ESP_OK;
}

esp_err_t face_app_launcher_set_status(const char *msg)
{
    if (!s_running || s_overlay_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000LL);
    xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
    ensure_launcher_inited_locked();
    face_launcher_set_status(&s_launcher, msg, now_ms, 4000u);
    xSemaphoreGive(s_overlay_lock);
    request_full_redraw();
    return ESP_OK;
}

esp_err_t face_app_launcher_heartbeat(const char *host_name)
{
    if (!s_running || s_overlay_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000LL);
    xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
    ensure_launcher_inited_locked();
    face_launcher_set_host_heartbeat(&s_launcher, host_name, now_ms);
    s_os_host_connected = s_launcher.host_connected;
    xSemaphoreGive(s_overlay_lock);
    return ESP_OK;
}

esp_err_t face_app_launcher_upsert_app(const char *id, const char *label, const char *badge,
                                       const char *kind, const char *icon, uint32_t color_rgb,
                                       bool has_running, bool running)
{
    if (!s_running || s_overlay_lock == NULL || id == NULL || id[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
    ensure_launcher_inited_locked();
    const bool ok = face_launcher_upsert_app(&s_launcher, id, label, badge,
                                             face_launcher_parse_kind(kind),
                                             face_launcher_parse_icon(icon),
                                             color_rgb, has_running, running, true);
    xSemaphoreGive(s_overlay_lock);
    if (!ok) return ESP_ERR_INVALID_ARG;
    request_full_redraw();
    return ESP_OK;
}

esp_err_t face_app_launcher_remove_app(const char *id)
{
    if (!s_running || s_overlay_lock == NULL || id == NULL || id[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
    ensure_launcher_inited_locked();
    const bool ok = face_launcher_remove_app(&s_launcher, id);
    xSemaphoreGive(s_overlay_lock);
    if (!ok) return ESP_ERR_NOT_FOUND;
    request_full_redraw();
    return ESP_OK;
}

int face_app_launcher_status_json(char *out, size_t cap)
{
    if (out == NULL || cap == 0) return -1;
    if (s_overlay_lock == NULL) {
        return snprintf(out, cap, "{\"open\":false,\"page\":0,\"count\":0,\"apps\":[]}");
    }
    xSemaphoreTake(s_overlay_lock, portMAX_DELAY);
    ensure_launcher_inited_locked();
    sync_launcher_runtime_locked();
    const int n = face_launcher_status_json(&s_launcher, out, cap);
    xSemaphoreGive(s_overlay_lock);
    return n;
}

bool face_app_launcher_is_open(void)
{
    return s_launcher_open_fast;
}

bool face_app_os_host_connected(void)
{
    return s_os_host_connected;
}

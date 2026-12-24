/* Shared multi-consumer camera hub. See camera.h. */
#include "camera.h"

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "bsp/esp32_p4_function_ev_board.h"
#include "driver/jpeg_encode.h"
#include "driver/ppa.h"
#include "esp_cache.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_video_device.h"
#include "face_text.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "linux/videodev2.h"

#define TAG "camera"
#define BUFFER_COUNT         2
#define CAMERA_NATIVE_WIDTH  1288
#define CAMERA_NATIVE_HEIGHT 728
#define MIRROR_W             1024
#define MIRROR_H             600
#define MIRROR_BAND_H        578
#define MIRROR_Y_OFF         11
#define FRAMES_TO_SKIP       10
#define MJPEG_WARMUP_FRAMES  6
#define SNAP_JPEG_QUALITY    78
#define MJPEG_JPEG_QUALITY   74
#define JPEG_PUB_MAX_BYTES   (512u * 1024u)
#define JPEG_WORK_BYTES      (512u * 1024u)

#define MAX_MJPEG_EVT_SLOTS  2
#define MAX_SNAP_EVT_SLOTS   4
#define CAM_EVT_MJPEG_BIT(i) (1u << (i))
#define CAM_EVT_MJPEG_ALL    ((1u << MAX_MJPEG_EVT_SLOTS) - 1u)
#define CAM_EVT_SNAP_BIT(i)  (1u << (MAX_MJPEG_EVT_SLOTS + (i)))
#define CAM_EVT_SNAP_ALL     (((1u << MAX_SNAP_EVT_SLOTS) - 1u) << MAX_MJPEG_EVT_SLOTS)
#define CAM_EVT_HUB_STOPPED  (1u << (MAX_MJPEG_EVT_SLOTS + MAX_SNAP_EVT_SLOTS))
#define CAM_EVT_ALL          (CAM_EVT_MJPEG_ALL | CAM_EVT_SNAP_ALL | CAM_EVT_HUB_STOPPED)

static inline size_t align128(size_t v)
{
    return (v + 127u) & ~((size_t)127u);
}

typedef enum {
    HUB_STOPPED = 0,
    HUB_STARTING,
    HUB_RUNNING,
    HUB_STOPPING,
} hub_state_t;

typedef struct {
    uint8_t *buf;
    size_t len;
    size_t cap;
    uint32_t seq;
    int64_t ts_us;
    int width;
    int height;
    bool warm;
} pub_jpeg_t;

typedef struct {
    pub_jpeg_t slots[2];
    int idx;
    uint32_t seq;
    bool has_bufs;
} pub_jpeg_chan_t;

static bool s_started;
static jpeg_encoder_handle_t s_jpeg;

static portMUX_TYPE s_lock_mux = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_hub_lock;          /* consumer counts & hub lifecycle */
static SemaphoreHandle_t s_mirror_ctrl_lock;  /* serializes mirror start/stop lifecycle */
static SemaphoreHandle_t s_mirror_alloc_lock; /* mirror work buffer allocation/scaling */
static SemaphoreHandle_t s_mirror_fb_lock;    /* brief front/work swap & memcpy only */
static SemaphoreHandle_t s_jpeg_pub_lock;     /* published double-buffered JPEGs */
static SemaphoreHandle_t s_vision_lock;       /* latest vision result */
static SemaphoreHandle_t s_hub_ready_sem;
static SemaphoreHandle_t s_hub_done_sem;
static EventGroupHandle_t s_frame_events;     /* per-consumer event-driven wakeups */
static uint8_t s_mjpeg_evt_mask;              /* allocated MJPEG wakeup slots (s_jpeg_pub_lock) */
static uint8_t s_snap_evt_mask;               /* allocated snapshot wakeup slots (s_jpeg_pub_lock) */

static TaskHandle_t s_hub_task;
static volatile hub_state_t s_hub_state;
static volatile bool s_hub_stop_req;
static uint32_t s_hub_gen;
static uint32_t s_hub_ready_gen;
static uint32_t s_hub_done_gen;
static esp_err_t s_hub_start_err;

/* Consumer refcounts (guarded by s_hub_lock) */
static int s_cons_mirror;
static int s_cons_mjpeg;
static int s_cons_snapshot;
static int s_cons_vision;

/* Mirror / live camera preview buffers */
static volatile camera_preview_mode_t s_preview_mode = CAMERA_PREVIEW_MIRROR;
static volatile bool s_mirror_enabled;
static volatile bool s_mirror_has_frame;
static volatile bool s_mirror_alloc_active;
static uint16_t *s_mirror_front;
static uint16_t *s_mirror_work;
static uint16_t *s_mirror_xlut;
static uint16_t *s_mirror_ylut;
static int s_mirror_lut_w;
static int s_mirror_lut_h;
static bool s_mirror_lut_mirrored = true;

/* Independent double-buffered JPEG channels (guarded by s_jpeg_pub_lock):
 * - s_snap_chan:  always full-resolution (1288x728) warm frames for /api/snapshot
 * - s_mjpeg_chan: PPA-downscaled (640x360) frames for :81/stream (full-res fallback) */
static pub_jpeg_chan_t s_snap_chan;
static pub_jpeg_chan_t s_mjpeg_chan;

/* Vision state */
static face_vision_t s_vision_state;
static face_vision_result_t s_vision_res;
static camera_vision_cb_t s_vision_cb;
static int64_t s_vision_last_us;
static bool s_attn_pending;
static char s_attn_kind[16];
static float s_attn_x;
static float s_attn_y;
static float s_attn_motion;
static float s_attn_conf;
static char s_last_attn_kind[16];
static uint32_t s_attn_count;

static void ensure_sem(SemaphoreHandle_t *slot, bool is_mutex)
{
    if (*slot != NULL) return;
    SemaphoreHandle_t h = is_mutex ? xSemaphoreCreateMutex() : xSemaphoreCreateBinary();
    if (h == NULL) return;
    portENTER_CRITICAL(&s_lock_mux);
    if (*slot == NULL) {
        *slot = h;
        h = NULL;
    }
    portEXIT_CRITICAL(&s_lock_mux);
    if (h != NULL) {
        vSemaphoreDelete(h);
    }
}

static void ensure_event_group(EventGroupHandle_t *slot)
{
    if (*slot != NULL) return;
    EventGroupHandle_t h = xEventGroupCreate();
    if (h == NULL) return;
    portENTER_CRITICAL(&s_lock_mux);
    if (*slot == NULL) {
        *slot = h;
        h = NULL;
    }
    portEXIT_CRITICAL(&s_lock_mux);
    if (h != NULL) {
        vEventGroupDelete(h);
    }
}

static bool ensure_locks(void)
{
    ensure_sem(&s_hub_lock, true);
    ensure_sem(&s_mirror_ctrl_lock, true);
    ensure_sem(&s_mirror_alloc_lock, true);
    ensure_sem(&s_mirror_fb_lock, true);
    ensure_sem(&s_jpeg_pub_lock, true);
    ensure_sem(&s_vision_lock, true);
    ensure_sem(&s_hub_ready_sem, false);
    ensure_sem(&s_hub_done_sem, false);
    ensure_event_group(&s_frame_events);
    return s_hub_lock && s_mirror_ctrl_lock && s_mirror_alloc_lock &&
           s_mirror_fb_lock && s_jpeg_pub_lock && s_vision_lock &&
           s_hub_ready_sem && s_hub_done_sem && s_frame_events;
}

static int alloc_evt_slot(uint8_t *mask, int max_slots)
{
    int slot = -1;
    xSemaphoreTake(s_jpeg_pub_lock, portMAX_DELAY);
    for (int i = 0; i < max_slots; i++) {
        const uint8_t bit = (uint8_t)(1u << i);
        if ((*mask & bit) == 0u) {
            *mask |= bit;
            slot = i;
            break;
        }
    }
    xSemaphoreGive(s_jpeg_pub_lock);
    return slot;
}

static void free_evt_slot(uint8_t *mask, int slot)
{
    if (slot < 0) return;
    xSemaphoreTake(s_jpeg_pub_lock, portMAX_DELAY);
    *mask &= (uint8_t)~(1u << slot);
    xSemaphoreGive(s_jpeg_pub_lock);
}

esp_err_t camera_init(void)
{
    if (s_started) {
        return ESP_OK;
    }
    const esp_err_t err = bsp_camera_start(NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "the camera did not start: %s", esp_err_to_name(err));
        return err;
    }
    s_started = true;
    ESP_LOGI(TAG, "camera started");
    return ESP_OK;
}

void camera_report(void)
{
    if (camera_init() != ESP_OK) {
        puts("caminfo: the camera did not start");
        return;
    }
    for (int number = 0; number < 4; number++) {
        char path[24];
        snprintf(path, sizeof(path), "/dev/video%d", number);
        const int fd = open(path, O_RDONLY);
        if (fd < 0) continue;
        struct v4l2_capability capability;
        if (ioctl(fd, VIDIOC_QUERYCAP, &capability) != 0) {
            close(fd);
            continue;
        }
        printf("%s: driver %s, card %s\n", path, capability.driver, capability.card);
        for (int index = 0;; index++) {
            struct v4l2_fmtdesc description = { .index = (uint32_t)index,
                                                .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
            if (ioctl(fd, VIDIOC_ENUM_FMT, &description) != 0) break;
            const uint32_t code = description.pixelformat;
            printf("  format %c%c%c%c %s\n", (char)(code & 0xFF), (char)((code >> 8) & 0xFF),
                   (char)((code >> 16) & 0xFF), (char)((code >> 24) & 0xFF), description.description);
            struct v4l2_frmsizeenum sizes = { .index = 0, .pixel_format = code };
            for (; ioctl(fd, VIDIOC_ENUM_FRAMESIZES, &sizes) == 0; sizes.index++) {
                if (sizes.type == V4L2_FRMSIZE_TYPE_DISCRETE) {
                    printf("    %u x %u\n", (unsigned)sizes.discrete.width,
                           (unsigned)sizes.discrete.height);
                }
            }
        }
        close(fd);
    }
}

bool camera_is_active(void)
{
    return s_hub_state == HUB_RUNNING || s_hub_state == HUB_STARTING;
}

void camera_get_consumers(camera_consumers_t *out)
{
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    if (!ensure_locks()) return;
    xSemaphoreTake(s_hub_lock, portMAX_DELAY);
    out->mirror = s_cons_mirror;
    out->mjpeg = s_cons_mjpeg;
    out->snapshot = s_cons_snapshot;
    out->vision = s_cons_vision;
    out->hub_running = (s_hub_state == HUB_RUNNING);
    xSemaphoreGive(s_hub_lock);
}

static int total_consumers_locked(void)
{
    return s_cons_mirror + s_cons_mjpeg + s_cons_snapshot + s_cons_vision;
}

static uint16_t mirror_blend565(uint16_t dst, uint16_t src, int alpha)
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

#define DESK_BADGE_W   180
#define DESK_BADGE_H   28
#define DESK_BADGE_X0  ((MIRROR_W - DESK_BADGE_W) / 2)
#define DESK_BADGE_Y0  16
#define DESK_BTN_Y0    532
#define DESK_BTN_Y1    582
#define DESK_SNAP_X0   260
#define DESK_SNAP_X1   572
#define DESK_EXIT_X0   596
#define DESK_EXIT_X1   764

static void draw_preview_pill_box(uint16_t *fb, int x0, int y0, int x1, int y1,
                                  uint16_t bg, uint16_t bd, int bg_alpha, int bd_alpha)
{
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > MIRROR_W) x1 = MIRROR_W;
    if (y1 > MIRROR_H) y1 = MIRROR_H;
    for (int y = y0; y < y1; y++) {
        uint16_t *row = fb + (size_t)y * (size_t)MIRROR_W;
        const bool edge_y = (y == y0 || y == y1 - 1);
        for (int x = x0; x < x1; x++) {
            const bool edge = edge_y || x == x0 || x == x1 - 1;
            row[x] = edge ? mirror_blend565(row[x], bd, bd_alpha)
                          : mirror_blend565(row[x], bg, bg_alpha);
        }
    }
}

static void draw_mirror_pill(uint16_t *fb)
{
    static const char k_label[] = "CAMERA MIRROR - TAP TO EXIT";
    const int text_w = (int)(sizeof(k_label) - 1u) * 8;
    const int pill_w = text_w + 32;
    const int pill_h = 28;
    const int px0 = (MIRROR_W - pill_w) / 2;
    const int py0 = MIRROR_H - 38;
    draw_preview_pill_box(fb, px0, py0, px0 + pill_w, py0 + pill_h,
                          0x08A5u, 0x3DFEu, 185, 190);
    face_text_draw_str(fb, MIRROR_W, MIRROR_H, px0 + 16, py0 + 6, k_label, 1, 0xF8FAFCu, 240);
}

static void draw_desk_look_overlay(uint16_t *fb)
{
    /* Top centered live badge */
    static const char k_badge[] = "DESK LOOK - LIVE";
    draw_preview_pill_box(fb, DESK_BADGE_X0, DESK_BADGE_Y0,
                          DESK_BADGE_X0 + DESK_BADGE_W, DESK_BADGE_Y0 + DESK_BADGE_H,
                          0x08A5u, 0x3DFEu, 195, 200);
    const uint16_t dot_col = 0x262Bu; /* #22C55E live green */
    for (int dy = 10; dy < 18; dy++) {
        uint16_t *row = fb + (size_t)(DESK_BADGE_Y0 + dy) * (size_t)MIRROR_W;
        for (int dx = 12; dx < 20; dx++) {
            const int rx = dx - 16;
            const int ry = dy - 14;
            if (rx * rx + ry * ry <= 14) {
                row[DESK_BADGE_X0 + dx] = dot_col;
            }
        }
    }
    face_text_draw_str(fb, MIRROR_W, MIRROR_H,
                       DESK_BADGE_X0 + 28, DESK_BADGE_Y0 + 6,
                       k_badge, 1, 0xF8FAFCu, 245);

    /* Bottom action pills: [ SNAP & ANNOTATE ]   [ EXIT ] */
    static const char k_snap[] = "SNAP & ANNOTATE";
    static const char k_exit[] = "EXIT";
    draw_preview_pill_box(fb, DESK_SNAP_X0, DESK_BTN_Y0, DESK_SNAP_X1, DESK_BTN_Y1,
                          0x0A30u, 0x3DFEu, 205, 230);
    const int snap_tw = face_text_measure_str(k_snap, 2);
    const int snap_tx = DESK_SNAP_X0 + ((DESK_SNAP_X1 - DESK_SNAP_X0) - snap_tw) / 2;
    face_text_draw_str(fb, MIRROR_W, MIRROR_H, snap_tx, DESK_BTN_Y0 + 9,
                       k_snap, 2, 0xF8FAFCu, 255);

    draw_preview_pill_box(fb, DESK_EXIT_X0, DESK_BTN_Y0, DESK_EXIT_X1, DESK_BTN_Y1,
                          0x2084u, 0xF9E7u, 205, 230);
    const int exit_tw = face_text_measure_str(k_exit, 2);
    const int exit_tx = DESK_EXIT_X0 + ((DESK_EXIT_X1 - DESK_EXIT_X0) - exit_tw) / 2;
    face_text_draw_str(fb, MIRROR_W, MIRROR_H, exit_tx, DESK_BTN_Y0 + 9,
                       k_exit, 2, 0xF8FAFCu, 255);
}

static esp_err_t mirror_alloc_buffers(void)
{
    xSemaphoreTake(s_mirror_alloc_lock, portMAX_DELAY);
    if (!s_mirror_enabled) {
        xSemaphoreGive(s_mirror_alloc_lock);
        return ESP_ERR_INVALID_STATE;
    }
    if (s_mirror_front != NULL && s_mirror_work != NULL) {
        xSemaphoreGive(s_mirror_alloc_lock);
        return ESP_OK;
    }
    const size_t fb_bytes = (size_t)MIRROR_W * (size_t)MIRROR_H * sizeof(uint16_t);
    const size_t fb_alloc_bytes = align128(fb_bytes);
    uint16_t *front = heap_caps_aligned_alloc(128, fb_alloc_bytes,
                                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint16_t *work = heap_caps_aligned_alloc(128, fb_alloc_bytes,
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!front || !work) {
        if (front) heap_caps_free(front);
        if (work) heap_caps_free(work);
        xSemaphoreGive(s_mirror_alloc_lock);
        return ESP_ERR_NO_MEM;
    }
    memset(front, 0, fb_alloc_bytes);
    memset(work, 0, fb_alloc_bytes);
    /* Write back zeroed letterbox margins to PSRAM before PPA DMA writes. */
    (void)esp_cache_msync(front, fb_alloc_bytes, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    (void)esp_cache_msync(work, fb_alloc_bytes, ESP_CACHE_MSYNC_FLAG_DIR_C2M);

    xSemaphoreTake(s_mirror_fb_lock, portMAX_DELAY);
    s_mirror_front = front;
    s_mirror_work = work;
    s_mirror_has_frame = false;
    s_mirror_alloc_active = true;
    xSemaphoreGive(s_mirror_fb_lock);
    xSemaphoreGive(s_mirror_alloc_lock);
    return ESP_OK;
}

static bool mirror_ensure_luts_locked(int width, int height, bool mirrored)
{
    if (s_mirror_xlut != NULL && s_mirror_ylut != NULL &&
        s_mirror_lut_w == width && s_mirror_lut_h == height &&
        s_mirror_lut_mirrored == mirrored) {
        return true;
    }
    free(s_mirror_xlut);
    free(s_mirror_ylut);
    s_mirror_xlut = NULL;
    s_mirror_ylut = NULL;
    s_mirror_lut_w = 0;
    s_mirror_lut_h = 0;

    uint16_t *xlut = malloc((size_t)MIRROR_W * sizeof(uint16_t));
    uint16_t *ylut = malloc((size_t)MIRROR_BAND_H * sizeof(uint16_t));
    if (!xlut || !ylut) {
        free(xlut);
        free(ylut);
        return false;
    }
    for (int x = 0; x < MIRROR_W; x++) {
        xlut[x] = mirrored ? (uint16_t)((width - 1) - (x * width) / MIRROR_W)
                           : (uint16_t)((x * width) / MIRROR_W);
    }
    for (int y = 0; y < MIRROR_BAND_H; y++) {
        ylut[y] = (uint16_t)((y * height) / MIRROR_BAND_H);
    }
    s_mirror_xlut = xlut;
    s_mirror_ylut = ylut;
    s_mirror_lut_w = width;
    s_mirror_lut_h = height;
    s_mirror_lut_mirrored = mirrored;
    return true;
}

static void mirror_free_buffers(bool force)
{
    xSemaphoreTake(s_mirror_alloc_lock, portMAX_DELAY);
    if (!force && s_mirror_enabled) {
        xSemaphoreGive(s_mirror_alloc_lock);
        return;
    }
    xSemaphoreTake(s_mirror_fb_lock, portMAX_DELAY);
    s_mirror_has_frame = false;
    s_mirror_alloc_active = false;
    uint16_t *f = s_mirror_front;
    uint16_t *w = s_mirror_work;
    s_mirror_front = NULL;
    s_mirror_work = NULL;
    xSemaphoreGive(s_mirror_fb_lock);

    uint16_t *xl = s_mirror_xlut;
    uint16_t *yl = s_mirror_ylut;
    s_mirror_xlut = NULL;
    s_mirror_ylut = NULL;
    s_mirror_lut_w = 0;
    s_mirror_lut_h = 0;

    if (f != NULL) heap_caps_free(f);
    if (w != NULL) heap_caps_free(w);
    free(xl);
    free(yl);
    xSemaphoreGive(s_mirror_alloc_lock);
}

static bool mirror_scale_ppa(ppa_client_handle_t ppa_srm,
                             const uint16_t *src, int width, int height, size_t stride_px,
                             uint16_t *dst, bool mirrored)
{
    if (ppa_srm == NULL || src == NULL || dst == NULL || width <= 0 || height <= 0) {
        return false;
    }
    const size_t fb_bytes = (size_t)MIRROR_W * (size_t)MIRROR_H * sizeof(uint16_t);
    if ((((uintptr_t)dst & 127u) != 0) || ((fb_bytes & 127u) != 0)) {
        return false;
    }

    /* Choose 1/16 quantized PPA SRM scale. For native 1288x728 -> 1024x578:
     * scale_q16 = 13 (13/16 = 0.8125) with a centered 1261x712 input crop
     * produces exact 1024x578 at (0, MIRROR_Y_OFF=11). */
    int scale_q16 = (MIRROR_W * 16 + width - 1) / width;
    if (scale_q16 < 1) scale_q16 = 1;
    if (scale_q16 > 255 * 16) scale_q16 = 255 * 16;

    int in_blk_w = (MIRROR_W * 16 + scale_q16 - 1) / scale_q16;
    int in_blk_h = (MIRROR_BAND_H * 16 + scale_q16 - 1) / scale_q16;
    if (in_blk_w > width || in_blk_h > height) {
        const int qx = (MIRROR_W * 16) / width;
        const int qy = (MIRROR_BAND_H * 16) / height;
        scale_q16 = (qx < qy) ? qx : qy;
        if (scale_q16 < 1) return false;
        in_blk_w = width;
        in_blk_h = height;
    }

    const uint32_t s_int = (uint32_t)(scale_q16 / 16);
    const uint32_t s_frag = (uint32_t)(scale_q16 % 16);
    const int out_w = (int)(s_int * (uint32_t)in_blk_w + (s_frag * (uint32_t)in_blk_w) / 16u);
    const int out_h = (int)(s_int * (uint32_t)in_blk_h + (s_frag * (uint32_t)in_blk_h) / 16u);
    if (out_w <= 0 || out_h <= 0 || out_w > MIRROR_W || out_h > MIRROR_BAND_H) {
        return false;
    }

    const int in_off_x = (width - in_blk_w) / 2;
    const int in_off_y = (height - in_blk_h) / 2;
    const int out_x = (MIRROR_W - out_w) / 2;
    const int out_y = MIRROR_Y_OFF + (MIRROR_BAND_H - out_h) / 2;
    const float scale_f = (float)scale_q16 * 0.0625f;

    const ppa_srm_oper_config_t srm_op = {
        .in = {
            .buffer = src,
            .pic_w = (uint32_t)stride_px,
            .pic_h = (uint32_t)height,
            .block_w = (uint32_t)in_blk_w,
            .block_h = (uint32_t)in_blk_h,
            .block_offset_x = (uint32_t)in_off_x,
            .block_offset_y = (uint32_t)in_off_y,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .out = {
            .buffer = dst,
            .buffer_size = (uint32_t)fb_bytes,
            .pic_w = MIRROR_W,
            .pic_h = MIRROR_H,
            .block_offset_x = (uint32_t)out_x,
            .block_offset_y = (uint32_t)out_y,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .rotation_angle = PPA_SRM_ROTATION_ANGLE_0,
        .scale_x = scale_f,
        .scale_y = scale_f,
        .mirror_x = mirrored,
        .mirror_y = false,
        .mode = PPA_TRANS_MODE_BLOCKING,
    };

    if (ppa_do_scale_rotate_mirror(ppa_srm, &srm_op) != ESP_OK) {
        return false;
    }

    /* Ensure CPU sees fresh PPA DMA output before draw_mirror_pill() blends
     * and Core 1 copies the front buffer. MIRROR_W * 2 = 2048 B is 128B-aligned. */
    (void)esp_cache_msync(dst + (size_t)out_y * (size_t)MIRROR_W,
                          (size_t)out_h * (size_t)MIRROR_W * sizeof(uint16_t),
                          ESP_CACHE_MSYNC_FLAG_DIR_M2C);
    return true;
}

static bool publish_jpeg_channel(pub_jpeg_chan_t *chan, EventBits_t evt_bits,
                                 const uint8_t *data, size_t len, int w, int h, bool warm)
{
    if (chan == NULL || data == NULL || len == 0 || len > JPEG_PUB_MAX_BYTES) return false;
    xSemaphoreTake(s_jpeg_pub_lock, portMAX_DELAY);
    const int next_idx = chan->idx ^ 1;
    pub_jpeg_t *slot = &chan->slots[next_idx];
    if (slot->cap < len) {
        uint8_t *nb = heap_caps_realloc(slot->buf, len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (nb == NULL) {
            xSemaphoreGive(s_jpeg_pub_lock);
            return false;
        }
        slot->buf = nb;
        slot->cap = len;
    }
    memcpy(slot->buf, data, len);
    slot->len = len;
    slot->width = w;
    slot->height = h;
    slot->warm = warm;
    slot->ts_us = esp_timer_get_time();
    if (++chan->seq == 0u) chan->seq = 1u;
    slot->seq = chan->seq;
    chan->idx = next_idx;
    chan->has_bufs = true;
    if (s_frame_events != NULL && evt_bits != 0u) {
        xEventGroupSetBits(s_frame_events, evt_bits);
    }
    xSemaphoreGive(s_jpeg_pub_lock);
    return true;
}

static void free_jpeg_channel_buffers(pub_jpeg_chan_t *chan)
{
    if (chan == NULL) return;
    xSemaphoreTake(s_jpeg_pub_lock, portMAX_DELAY);
    for (int i = 0; i < 2; i++) {
        free(chan->slots[i].buf);
        chan->slots[i].buf = NULL;
        chan->slots[i].len = 0;
        chan->slots[i].cap = 0;
        chan->slots[i].ts_us = 0;
        chan->slots[i].width = 0;
        chan->slots[i].height = 0;
        chan->slots[i].warm = false;
    }
    /* Preserve chan->seq monotonically so concurrent/restarting consumers never
     * see a sequence rollback. */
    chan->has_bufs = false;
    xSemaphoreGive(s_jpeg_pub_lock);
}

static void free_published_jpegs(void)
{
    free_jpeg_channel_buffers(&s_snap_chan);
    free_jpeg_channel_buffers(&s_mjpeg_chan);
}

static void cam_hub_task(void *arg)
{
    const uint32_t my_gen = (uint32_t)(uintptr_t)arg;
    bool signaled_ready = false;
    int fd = -1;
    uint8_t *buffer[BUFFER_COUNT] = { 0 };
    size_t length[BUFFER_COUNT] = { 0 };
    uint8_t *jpeg_work = NULL;
    size_t jpeg_work_cap = 0;
    uint16_t *mjpeg_rgb565 = NULL;
    size_t mjpeg_rgb565_cap = 0;
    ppa_client_handle_t ppa_srm = NULL;
    bool ppa_init_tried = false;
    bool mirror_ppa_warned = false;
    bool mjpeg_ppa_warned = false;
    bool streaming = false;
    esp_err_t start_err = ESP_FAIL;
    const int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;

    const esp_err_t init_err = camera_init();
    if (init_err != ESP_OK) {
        start_err = init_err;
        goto cleanup;
    }

    fd = open(BSP_CAMERA_DEVICE, O_RDONLY);
    if (fd < 0) {
        ESP_LOGE(TAG, "hub: camera device did not open");
        start_err = ESP_FAIL;
        goto cleanup;
    }

    struct v4l2_format format = {
        .type = type,
        .fmt.pix.width = CAMERA_NATIVE_WIDTH,
        .fmt.pix.height = CAMERA_NATIVE_HEIGHT,
        .fmt.pix.pixelformat = V4L2_PIX_FMT_RGB565,
    };
    if (ioctl(fd, VIDIOC_S_FMT, &format) != 0) {
        ESP_LOGE(TAG, "hub: VIDIOC_S_FMT failed");
        start_err = ESP_FAIL;
        goto cleanup;
    }
    const int width = (int)format.fmt.pix.width;
    const int height = (int)format.fmt.pix.height;
    const uint32_t stride_bytes = (format.fmt.pix.bytesperline >= (uint32_t)width * 2u)
                                      ? format.fmt.pix.bytesperline
                                      : ((uint32_t)width * 2u);
    const size_t stride_px = (size_t)(stride_bytes / 2u);
    const size_t frame_bytes = (size_t)stride_bytes * (size_t)height;
    const bool packed_rgb565 = (stride_bytes == (uint32_t)width * 2u);
    if (width <= 0 || height <= 0 || width > 2048 || height > 2048) {
        ESP_LOGE(TAG, "hub: invalid sensor geometry %dx%d", width, height);
        start_err = ESP_ERR_INVALID_SIZE;
        goto cleanup;
    }

    struct v4l2_requestbuffers request = { 0 };
    request.count = BUFFER_COUNT;
    request.type = type;
    request.memory = V4L2_MEMORY_MMAP;
    if (ioctl(fd, VIDIOC_REQBUFS, &request) != 0) {
        ESP_LOGE(TAG, "hub: VIDIOC_REQBUFS failed");
        start_err = ESP_FAIL;
        goto cleanup;
    }

    for (int i = 0; i < BUFFER_COUNT; i++) {
        struct v4l2_buffer buf = { 0 };
        buf.type = type;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = (uint32_t)i;
        if (ioctl(fd, VIDIOC_QUERYBUF, &buf) != 0) {
            start_err = ESP_FAIL;
            goto cleanup;
        }
        length[i] = buf.length;
        buffer[i] = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, buf.m.offset);
        if (buffer[i] == MAP_FAILED) {
            buffer[i] = NULL;
            start_err = ESP_FAIL;
            goto cleanup;
        }
        if (ioctl(fd, VIDIOC_QBUF, &buf) != 0) {
            start_err = ESP_FAIL;
            goto cleanup;
        }
    }

    if (ioctl(fd, VIDIOC_STREAMON, &type) != 0) {
        ESP_LOGE(TAG, "hub: VIDIOC_STREAMON failed");
        start_err = ESP_FAIL;
        goto cleanup;
    }
    streaming = true;

    /* Validate generation and cancellation atomically under s_hub_lock before
     * publishing HUB_RUNNING (R2-H4). */
    bool abort_start = false;
    xSemaphoreTake(s_hub_lock, portMAX_DELAY);
    if (my_gen == s_hub_gen && s_hub_state == HUB_STARTING && !s_hub_stop_req) {
        s_hub_start_err = ESP_OK;
        s_hub_state = HUB_RUNNING;
        s_hub_ready_gen = my_gen;
        signaled_ready = true;
        xSemaphoreGive(s_hub_ready_sem);
    } else {
        start_err = ESP_ERR_INVALID_STATE;
        abort_start = true;
    }
    xSemaphoreGive(s_hub_lock);
    if (abort_start) {
        goto cleanup;
    }
    ESP_LOGI(TAG, "cam_hub started (%dx%d, gen=%lu)", width, height, (unsigned long)my_gen);

    int frame_num = 0;
    int mjpeg_jpeg_fails = 0;
    int snap_jpeg_fails = 0;
    s_vision_last_us = esp_timer_get_time();

    while (!s_hub_stop_req) {
        struct v4l2_buffer frame = { 0 };
        frame.type = type;
        frame.memory = V4L2_MEMORY_MMAP;
        if (ioctl(fd, VIDIOC_DQBUF, &frame) != 0) {
            if (!s_hub_stop_req) {
                ESP_LOGW(TAG, "hub: VIDIOC_DQBUF failed");
            }
            break;
        }
        frame_num++;

        if (frame.index >= BUFFER_COUNT || buffer[frame.index] == NULL) {
            ESP_LOGE(TAG, "hub: invalid V4L2 buffer index %u", (unsigned)frame.index);
            break;
        }

        xSemaphoreTake(s_hub_lock, portMAX_DELAY);
        const bool want_mirror = (s_cons_mirror > 0);
        const bool want_mjpeg = (s_cons_mjpeg > 0);
        const bool want_snap = (s_cons_snapshot > 0);
        const bool want_vision = (s_cons_vision > 0);
        const bool any_left = (want_mirror || want_mjpeg || want_snap || want_vision);
        xSemaphoreGive(s_hub_lock);

        if (!any_left) {
            (void)ioctl(fd, VIDIOC_QBUF, &frame);
            break;
        }

        /* Reclaim idle per-consumer PSRAM immediately when consumers leave while
         * other consumers keep the hub alive (+0 KB steady PSRAM delta). */
        if ((!want_mirror || !s_mirror_enabled) && s_mirror_alloc_active) {
            mirror_free_buffers(false);
        }
        if (!want_mjpeg) {
            mjpeg_jpeg_fails = 0;
            if (mjpeg_rgb565 != NULL) {
                heap_caps_free(mjpeg_rgb565);
                mjpeg_rgb565 = NULL;
                mjpeg_rgb565_cap = 0;
            }
            if (s_mjpeg_chan.has_bufs) {
                free_jpeg_channel_buffers(&s_mjpeg_chan);
            }
        }
        if (!want_snap) {
            snap_jpeg_fails = 0;
            if (s_snap_chan.has_bufs) {
                free_jpeg_channel_buffers(&s_snap_chan);
            }
        }
        if (!want_mjpeg && !want_snap && jpeg_work != NULL) {
            heap_caps_free(jpeg_work);
            jpeg_work = NULL;
            jpeg_work_cap = 0;
        }

        /* Lazily register a dedicated Core-0 PPA SRM client owned exclusively by cam_hub_task. */
        if ((want_mirror || want_mjpeg) && ppa_srm == NULL && !ppa_init_tried) {
            ppa_init_tried = true;
            const ppa_client_config_t srm_cfg = {
                .oper_type = PPA_OPERATION_SRM,
                .max_pending_trans_num = 1,
                .data_burst_length = PPA_DATA_BURST_LENGTH_64,
            };
            if (ppa_register_client(&srm_cfg, &ppa_srm) != ESP_OK) {
                ESP_LOGW(TAG, "hub: PPA SRM unavailable; using CPU/full-res fallback");
                ppa_srm = NULL;
            }
        }

        const bool valid_frame = (frame.flags & V4L2_BUF_FLAG_DONE) &&
                                 ((size_t)frame.bytesused >= frame_bytes) &&
                                 (length[frame.index] >= frame_bytes);
        const uint16_t *src = (const uint16_t *)buffer[frame.index];

        /* 1. Live preview scaling (PPA SRM scale + optional horizontal mirror, CPU LUT fallback) */
        if (valid_frame && want_mirror && s_mirror_enabled && !s_hub_stop_req) {
            if (mirror_alloc_buffers() == ESP_OK) {
                xSemaphoreTake(s_mirror_alloc_lock, portMAX_DELAY);
                if (s_mirror_enabled && s_mirror_work != NULL) {
                    const camera_preview_mode_t pmode = s_preview_mode;
                    const bool mirrored = (pmode == CAMERA_PREVIEW_MIRROR);
                    uint16_t *dst = s_mirror_work;
                    bool scaled = mirror_scale_ppa(ppa_srm, src, width, height, stride_px, dst, mirrored);
                    if (!scaled) {
                        if (ppa_srm != NULL && !mirror_ppa_warned) {
                            ESP_LOGW(TAG, "hub: PPA mirror scale failed; falling back to CPU LUT");
                            mirror_ppa_warned = true;
                        }
                        if (mirror_ensure_luts_locked(width, height, mirrored)) {
                            for (int dy = 0; dy < MIRROR_BAND_H; dy++) {
                                const uint16_t *srow = src + (size_t)s_mirror_ylut[dy] * stride_px;
                                uint16_t *drow = dst + (size_t)(MIRROR_Y_OFF + dy) * (size_t)MIRROR_W;
                                for (int dx = 0; dx < MIRROR_W; dx++) {
                                    drow[dx] = srow[s_mirror_xlut[dx]];
                                }
                            }
                            scaled = true;
                        }
                    }
                    if (scaled) {
                        /* Clear bottom border row touched by draw_mirror_pill() (y = 589)
                         * before blending the translucent pill on top of fresh pixels. */
                        memset(dst + (size_t)(MIRROR_Y_OFF + MIRROR_BAND_H) * (size_t)MIRROR_W,
                               0, (size_t)MIRROR_W * sizeof(uint16_t));
                        if (pmode == CAMERA_PREVIEW_DESK_LOOK) {
                            draw_desk_look_overlay(dst);
                        } else {
                            draw_mirror_pill(dst);
                        }
                        xSemaphoreTake(s_mirror_fb_lock, portMAX_DELAY);
                        uint16_t *tmp = s_mirror_front;
                        s_mirror_front = s_mirror_work;
                        s_mirror_work = tmp;
                        s_mirror_has_frame = true;
                        xSemaphoreGive(s_mirror_fb_lock);
                    }
                }
                xSemaphoreGive(s_mirror_alloc_lock);
            }
        }

        /* 2. Low-rate anonymous vision / eye contact */
        if (valid_frame && packed_rgb565 && want_vision && (frame_num % 2 == 0)) {
            const int64_t now_us = esp_timer_get_time();
            uint32_t dt_ms = (uint32_t)((now_us - s_vision_last_us) / 1000LL);
            if (dt_ms == 0) dt_ms = 66u;
            if (dt_ms > 1000u) dt_ms = 1000u;
            s_vision_last_us = now_us;

            face_vision_result_t res;
            xSemaphoreTake(s_vision_lock, portMAX_DELAY);
            face_vision_process_rgb565(&s_vision_state, src, width, height, true, dt_ms, &res);
            s_vision_res = res;
            if (res.attention_triggered && res.attention_kind[0] != '\0') {
                s_attn_pending = true;
                snprintf(s_attn_kind, sizeof(s_attn_kind), "%s", res.attention_kind);
                s_attn_x = res.target_x;
                s_attn_y = res.target_y;
                s_attn_motion = (res.motion_peak > res.motion) ? res.motion_peak : res.motion;
                s_attn_conf = res.confidence;
                snprintf(s_last_attn_kind, sizeof(s_last_attn_kind), "%s", res.attention_kind);
                s_attn_count++;
            }
            const camera_vision_cb_t cb = s_vision_cb;
            xSemaphoreGive(s_vision_lock);
            if (cb != NULL) {
                cb(&res);
            }
        }

        /* 3. Hardware JPEG encoding:
         *    - MJPEG (:81/stream): PPA 0.5x downscale to 640x360 (YUV422 MCU-aligned)
         *      + HW JPEG Q=74, with automatic full-res fallback if PPA is unavailable.
         *    - Snapshot (/api/snapshot): ALWAYS full native 1288x728 + HW JPEG Q=78. */
        const bool need_mjpeg = (want_mjpeg && frame_num >= MJPEG_WARMUP_FRAMES);
        const bool need_snap = (want_snap && frame_num >= FRAMES_TO_SKIP);
        if (valid_frame && packed_rgb565 && (need_mjpeg || need_snap)) {
            if (s_jpeg == NULL) {
                const jpeg_encode_engine_cfg_t engine = { .intr_priority = 0, .timeout_ms = 500 };
                (void)jpeg_new_encoder_engine(&engine, &s_jpeg);
            }
            if (s_jpeg != NULL && jpeg_work == NULL) {
                const jpeg_encode_memory_alloc_cfg_t memory = {
                    .buffer_direction = JPEG_ENC_ALLOC_OUTPUT_BUFFER,
                };
                jpeg_work = jpeg_alloc_encoder_mem(JPEG_WORK_BYTES, &memory, &jpeg_work_cap);
            }

            if (need_mjpeg) {
                bool mjpeg_ok = false;
                if (s_jpeg != NULL && jpeg_work != NULL) {
                    const uint8_t *enc_in = buffer[frame.index];
                    size_t enc_in_bytes = frame_bytes;
                    int enc_w = width;
                    int enc_h = height;

                    /* Centered 0.5x crop with YUV422 MCU alignment (16x8):
                     * for 1288x728 -> crop 1280x720 @ (4,4) -> output 640x360 (460,800 B, 128B-aligned). */
                    const int mjpeg_w = (width / 2) & ~15;
                    const int mjpeg_h = (height / 2) & ~7;
                    if (ppa_srm != NULL && mjpeg_w >= 16 && mjpeg_h >= 8) {
                        const size_t raw_bytes = (size_t)mjpeg_w * (size_t)mjpeg_h * sizeof(uint16_t);
                        const size_t alloc_bytes = align128(raw_bytes);
                        if (mjpeg_rgb565 == NULL || mjpeg_rgb565_cap < alloc_bytes) {
                            if (mjpeg_rgb565 != NULL) {
                                heap_caps_free(mjpeg_rgb565);
                                mjpeg_rgb565 = NULL;
                                mjpeg_rgb565_cap = 0;
                            }
                            mjpeg_rgb565 = heap_caps_aligned_alloc(128, alloc_bytes,
                                                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                            if (mjpeg_rgb565 != NULL) {
                                mjpeg_rgb565_cap = alloc_bytes;
                            }
                        }
                        if (mjpeg_rgb565 != NULL) {
                            const int in_blk_w = mjpeg_w * 2;
                            const int in_blk_h = mjpeg_h * 2;
                            const ppa_srm_oper_config_t srm_op = {
                                .in = {
                                    .buffer = src,
                                    .pic_w = (uint32_t)stride_px,
                                    .pic_h = (uint32_t)height,
                                    .block_w = (uint32_t)in_blk_w,
                                    .block_h = (uint32_t)in_blk_h,
                                    .block_offset_x = (uint32_t)((width - in_blk_w) / 2),
                                    .block_offset_y = (uint32_t)((height - in_blk_h) / 2),
                                    .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
                                },
                                .out = {
                                    .buffer = mjpeg_rgb565,
                                    .buffer_size = (uint32_t)mjpeg_rgb565_cap,
                                    .pic_w = (uint32_t)mjpeg_w,
                                    .pic_h = (uint32_t)mjpeg_h,
                                    .block_offset_x = 0,
                                    .block_offset_y = 0,
                                    .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
                                },
                                .rotation_angle = PPA_SRM_ROTATION_ANGLE_0,
                                .scale_x = 0.5f,
                                .scale_y = 0.5f,
                                .mirror_x = false,
                                .mirror_y = false,
                                .mode = PPA_TRANS_MODE_BLOCKING,
                            };
                            if (ppa_do_scale_rotate_mirror(ppa_srm, &srm_op) == ESP_OK) {
                                (void)esp_cache_msync(mjpeg_rgb565, mjpeg_rgb565_cap,
                                                      ESP_CACHE_MSYNC_FLAG_DIR_M2C);
                                enc_in = (const uint8_t *)mjpeg_rgb565;
                                enc_in_bytes = raw_bytes;
                                enc_w = mjpeg_w;
                                enc_h = mjpeg_h;
                            } else if (!mjpeg_ppa_warned) {
                                ESP_LOGW(TAG, "hub: PPA MJPEG downscale failed; using full-res fallback");
                                mjpeg_ppa_warned = true;
                            }
                        }
                    }

                    const jpeg_encode_cfg_t mcfg = {
                        .width = (uint32_t)enc_w,
                        .height = (uint32_t)enc_h,
                        .src_type = JPEG_ENCODE_IN_FORMAT_RGB565,
                        .sub_sample = JPEG_DOWN_SAMPLING_YUV422,
                        .image_quality = MJPEG_JPEG_QUALITY,
                    };
                    uint32_t produced = 0;
                    if (jpeg_encoder_process(s_jpeg, &mcfg, enc_in, (uint32_t)enc_in_bytes,
                                             jpeg_work, (uint32_t)jpeg_work_cap, &produced) == ESP_OK &&
                        produced > 0) {
                        mjpeg_ok = publish_jpeg_channel(&s_mjpeg_chan, CAM_EVT_MJPEG_ALL,
                                                        jpeg_work, produced, enc_w, enc_h,
                                                        frame_num >= FRAMES_TO_SKIP);
                    }
                }
                if (mjpeg_ok) {
                    mjpeg_jpeg_fails = 0;
                } else {
                    mjpeg_jpeg_fails++;
                    if (mjpeg_jpeg_fails == 30) {
                        ESP_LOGE(TAG, "hub: 30 consecutive MJPEG encode/publish failures");
                    }
                }
            }

            if (need_snap) {
                bool snap_ok = false;
                if (s_jpeg != NULL && jpeg_work != NULL) {
                    const jpeg_encode_cfg_t scfg = {
                        .width = (uint32_t)width,
                        .height = (uint32_t)height,
                        .src_type = JPEG_ENCODE_IN_FORMAT_RGB565,
                        .sub_sample = JPEG_DOWN_SAMPLING_YUV422,
                        .image_quality = SNAP_JPEG_QUALITY,
                    };
                    uint32_t produced = 0;
                    if (jpeg_encoder_process(s_jpeg, &scfg, buffer[frame.index], (uint32_t)frame_bytes,
                                             jpeg_work, (uint32_t)jpeg_work_cap, &produced) == ESP_OK &&
                        produced > 0) {
                        snap_ok = publish_jpeg_channel(&s_snap_chan, CAM_EVT_SNAP_ALL,
                                                       jpeg_work, produced, width, height, true);
                    }
                }
                if (snap_ok) {
                    snap_jpeg_fails = 0;
                } else {
                    snap_jpeg_fails++;
                    if (snap_jpeg_fails == 30) {
                        ESP_LOGE(TAG, "hub: 30 consecutive snapshot encode/publish failures");
                    }
                }
            }

            const bool mjpeg_dead = want_mjpeg && (mjpeg_jpeg_fails >= 30);
            const bool snap_dead = want_snap && (snap_jpeg_fails >= 30);
            const bool healthy_remaining =
                want_mirror || want_vision ||
                (want_mjpeg && !mjpeg_dead) ||
                (want_snap && !snap_dead);
            if ((mjpeg_dead || snap_dead) && !healthy_remaining) {
                ESP_LOGE(TAG, "hub: all active JPEG consumers failing; stopping hub");
                (void)ioctl(fd, VIDIOC_QBUF, &frame);
                break;
            }
        }

        /* Requeue raw V4L2 buffer immediately before yielding. */
        if (ioctl(fd, VIDIOC_QBUF, &frame) != 0) {
            ESP_LOGE(TAG, "hub: VIDIOC_QBUF failed");
            break;
        }
    }

cleanup:
    if (streaming) {
        ioctl(fd, VIDIOC_STREAMOFF, &type);
    }
    if (ppa_srm != NULL) {
        (void)ppa_unregister_client(ppa_srm);
        ppa_srm = NULL;
    }
    if (mjpeg_rgb565 != NULL) {
        heap_caps_free(mjpeg_rgb565);
        mjpeg_rgb565 = NULL;
        mjpeg_rgb565_cap = 0;
    }
    if (jpeg_work != NULL) {
        heap_caps_free(jpeg_work);
        jpeg_work = NULL;
        jpeg_work_cap = 0;
    }
    for (int i = 0; i < BUFFER_COUNT; i++) {
        if (buffer[i] != NULL) {
            munmap(buffer[i], length[i]);
        }
    }
    if (fd >= 0) {
        close(fd);
    }
    mirror_free_buffers(true);
    free_published_jpegs();
    /* Publish state, generation, and completion signals atomically under s_hub_lock
     * so stale semaphores can never wake a subsequent generation (R2-H4). */
    xSemaphoreTake(s_hub_lock, portMAX_DELAY);
    if (my_gen == s_hub_gen) {
        s_mirror_enabled = false;
        s_cons_mirror = 0;
        s_cons_vision = 0;
        if (!signaled_ready) {
            s_hub_start_err = (start_err != ESP_OK) ? start_err : ESP_FAIL;
            s_hub_ready_gen = my_gen;
        }
        s_hub_state = HUB_STOPPED;
        s_hub_task = NULL;
        s_hub_done_gen = my_gen;
    }
    if (s_frame_events != NULL) {
        xEventGroupSetBits(s_frame_events, CAM_EVT_HUB_STOPPED);
    }
    if (!signaled_ready) {
        xSemaphoreGive(s_hub_ready_sem);
    }
    xSemaphoreGive(s_hub_done_sem);
    xSemaphoreGive(s_hub_lock);
    ESP_LOGI(TAG, "cam_hub stopped (gen=%lu)", (unsigned long)my_gen);
    vTaskDelete(NULL);
}

static void wait_hub_done_gen(uint32_t target_gen, int64_t timeout_ms)
{
    const int64_t deadline = esp_timer_get_time() + timeout_ms * 1000LL;
    while (true) {
        xSemaphoreTake(s_hub_lock, portMAX_DELAY);
        const bool done = (s_hub_done_gen >= target_gen) ||
                          (s_hub_gen == target_gen && s_hub_state == HUB_STOPPED);
        xSemaphoreGive(s_hub_lock);
        if (done) return;
        const int64_t rem_us = deadline - esp_timer_get_time();
        if (rem_us <= 0) {
            ESP_LOGW(TAG, "cam_hub stop timed out (gen=%lu)", (unsigned long)target_gen);
            return;
        }
        const uint32_t wait_ms = (rem_us > 100000LL) ? 100u : (uint32_t)((rem_us + 999LL) / 1000LL);
        (void)xSemaphoreTake(s_hub_done_sem, pdMS_TO_TICKS(wait_ms));
    }
}

static esp_err_t hub_start_or_join_locked(int *slot_ptr, bool is_singleton)
{
    /* Wait briefly if a previous hub teardown is still finishing. */
    int wait_tries = 0;
    while (s_hub_state == HUB_STOPPING && wait_tries++ < 50) {
        xSemaphoreGive(s_hub_lock);
        vTaskDelay(pdMS_TO_TICKS(50));
        xSemaphoreTake(s_hub_lock, portMAX_DELAY);
    }
    if (s_hub_state == HUB_STOPPING) {
        xSemaphoreGive(s_hub_lock);
        return ESP_ERR_TIMEOUT;
    }

    if (is_singleton && *slot_ptr > 0 && s_hub_state == HUB_RUNNING) {
        xSemaphoreGive(s_hub_lock);
        return ESP_OK;
    }

    if (is_singleton) {
        *slot_ptr = 1;
    } else {
        (*slot_ptr)++;
    }

    if (s_hub_state == HUB_RUNNING) {
        xSemaphoreGive(s_hub_lock);
        return ESP_OK;
    }

    if (s_hub_state == HUB_STARTING) {
        const uint32_t join_gen = s_hub_gen;
        for (int i = 0; i < 60 && s_hub_gen == join_gen && s_hub_state == HUB_STARTING; i++) {
            xSemaphoreGive(s_hub_lock);
            vTaskDelay(pdMS_TO_TICKS(50));
            xSemaphoreTake(s_hub_lock, portMAX_DELAY);
        }
        if (s_hub_gen == join_gen && s_hub_state == HUB_RUNNING) {
            xSemaphoreGive(s_hub_lock);
            return ESP_OK;
        }
        if (is_singleton) *slot_ptr = 0;
        else if (*slot_ptr > 0) (*slot_ptr)--;
        xSemaphoreGive(s_hub_lock);
        return ESP_FAIL;
    }

    (void)xSemaphoreTake(s_hub_ready_sem, 0);
    (void)xSemaphoreTake(s_hub_done_sem, 0);
    if (s_frame_events != NULL) {
        xEventGroupClearBits(s_frame_events, CAM_EVT_ALL);
    }
    s_hub_stop_req = false;
    s_hub_start_err = ESP_OK;
    s_hub_state = HUB_STARTING;
    const uint32_t gen = ++s_hub_gen;

    if (xTaskCreatePinnedToCore(cam_hub_task, "cam_hub", 8192, (void *)(uintptr_t)gen,
                                4, &s_hub_task, 0) != pdPASS) {
        s_hub_task = NULL;
        s_hub_state = HUB_STOPPED;
        s_hub_done_gen = gen;
        if (is_singleton) *slot_ptr = 0;
        else if (*slot_ptr > 0) (*slot_ptr)--;
        xSemaphoreGive(s_hub_lock);
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreGive(s_hub_lock);

    /* Wait for generation-matched readiness (R2-H4). */
    const int64_t deadline = esp_timer_get_time() + 3000000LL;
    bool ready = false;
    while (true) {
        xSemaphoreTake(s_hub_lock, portMAX_DELAY);
        if (s_hub_ready_gen >= gen || s_hub_done_gen >= gen || s_hub_gen != gen) {
            ready = true;
            break;
        }
        xSemaphoreGive(s_hub_lock);
        const int64_t rem_us = deadline - esp_timer_get_time();
        if (rem_us <= 0) {
            xSemaphoreTake(s_hub_lock, portMAX_DELAY);
            ready = (s_hub_ready_gen >= gen || s_hub_done_gen >= gen || s_hub_gen != gen);
            break;
        }
        const uint32_t wait_ms = (rem_us > 100000LL) ? 100u : (uint32_t)((rem_us + 999LL) / 1000LL);
        (void)xSemaphoreTake(s_hub_ready_sem, pdMS_TO_TICKS(wait_ms));
    }

    if (!ready) {
        /* Guard timeout path: never overwrite HUB_STOPPED with HUB_STOPPING. */
        if (s_hub_gen == gen && s_hub_state != HUB_STOPPED) {
            s_hub_stop_req = true;
            s_hub_state = HUB_STOPPING;
        }
        if (is_singleton) *slot_ptr = 0;
        else if (*slot_ptr > 0) (*slot_ptr)--;
        xSemaphoreGive(s_hub_lock);
        return ESP_ERR_TIMEOUT;
    }

    const esp_err_t err = (s_hub_gen == gen && s_hub_state == HUB_RUNNING) ? s_hub_start_err :
                          ((s_hub_start_err != ESP_OK) ? s_hub_start_err : ESP_FAIL);
    if (err != ESP_OK) {
        if (is_singleton) *slot_ptr = 0;
        else if (*slot_ptr > 0) (*slot_ptr)--;
        xSemaphoreGive(s_hub_lock);
        wait_hub_done_gen(gen, 2000);
        return err;
    }
    xSemaphoreGive(s_hub_lock);
    return ESP_OK;
}

static esp_err_t hub_acquire(int *slot_ptr)
{
    if (!ensure_locks()) return ESP_ERR_NO_MEM;
    xSemaphoreTake(s_hub_lock, portMAX_DELAY);
    return hub_start_or_join_locked(slot_ptr, false);
}

static void hub_release(int *slot_ptr, bool wait_stop)
{
    if (s_hub_lock == NULL) return;
    bool need_stop = false;
    uint32_t stop_gen = 0u;
    xSemaphoreTake(s_hub_lock, portMAX_DELAY);
    if (*slot_ptr > 0) (*slot_ptr)--;
    if (total_consumers_locked() == 0 && (s_hub_state == HUB_RUNNING || s_hub_state == HUB_STARTING)) {
        s_hub_stop_req = true;
        s_hub_state = HUB_STOPPING;
        stop_gen = s_hub_gen;
        need_stop = true;
        if (s_frame_events != NULL) {
            xEventGroupSetBits(s_frame_events, CAM_EVT_HUB_STOPPED);
        }
    }
    xSemaphoreGive(s_hub_lock);

    if (need_stop && wait_stop) {
        wait_hub_done_gen(stop_gen, 3000);
    }
}

void camera_abort_all(void)
{
    if (s_hub_lock == NULL) return;
    bool need_wait = false;
    uint32_t stop_gen = 0u;
    xSemaphoreTake(s_hub_lock, portMAX_DELAY);
    s_mirror_enabled = false;
    s_cons_mirror = 0;
    s_cons_vision = 0;
    if (s_hub_state == HUB_RUNNING || s_hub_state == HUB_STARTING) {
        s_hub_stop_req = true;
        s_hub_state = HUB_STOPPING;
        stop_gen = s_hub_gen;
        need_wait = true;
        if (s_frame_events != NULL) {
            xEventGroupSetBits(s_frame_events, CAM_EVT_HUB_STOPPED);
        }
    } else if (s_hub_state == HUB_STOPPING) {
        stop_gen = s_hub_gen;
        need_wait = true;
    }
    xSemaphoreGive(s_hub_lock);
    if (need_wait) {
        wait_hub_done_gen(stop_gen, 2500);
    }
}

esp_err_t camera_take_jpeg(uint8_t **jpeg, size_t *jpeg_bytes, int *width, int *height)
{
    if (jpeg == NULL || jpeg_bytes == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *jpeg = NULL;
    *jpeg_bytes = 0;
    if (!ensure_locks()) return ESP_ERR_NO_MEM;

    /* Snapshot the current sequence BEFORE hub_acquire() so a frame published
     * immediately after joining a warm hub is never missed. */
    xSemaphoreTake(s_hub_lock, portMAX_DELAY);
    const bool snap_already_live = (s_hub_state == HUB_RUNNING) && (s_cons_snapshot > 0);
    xSemaphoreGive(s_hub_lock);

    uint32_t start_seq = 0;
    bool have_warm_already = false;
    const int64_t now_us = esp_timer_get_time();
    xSemaphoreTake(s_jpeg_pub_lock, portMAX_DELAY);
    start_seq = s_snap_chan.seq;
    if (snap_already_live && start_seq > 0) {
        const pub_jpeg_t *cur = &s_snap_chan.slots[s_snap_chan.idx];
        have_warm_already = (cur->buf != NULL && cur->warm && cur->len > 0 &&
                             (now_us - cur->ts_us) < 1000000LL);
    }
    xSemaphoreGive(s_jpeg_pub_lock);

    const esp_err_t acq = hub_acquire(&s_cons_snapshot);
    if (acq != ESP_OK) {
        return acq;
    }

    const int evt_slot = alloc_evt_slot(&s_snap_evt_mask, MAX_SNAP_EVT_SLOTS);
    const EventBits_t my_evt_bit = (evt_slot >= 0) ? CAM_EVT_SNAP_BIT(evt_slot) : 0u;
    esp_err_t result = ESP_ERR_TIMEOUT;
    const int64_t deadline = esp_timer_get_time() + 4000000LL;
    while (s_hub_state == HUB_RUNNING) {
        if (esp_timer_get_time() >= deadline) {
            break;
        }
        xSemaphoreTake(s_jpeg_pub_lock, portMAX_DELAY);
        const pub_jpeg_t *slot = &s_snap_chan.slots[s_snap_chan.idx];
        const bool ready = (slot->buf != NULL && slot->len > 0 && slot->warm) &&
                           (have_warm_already || slot->seq != start_seq);
        if (ready) {
            uint8_t *copy = heap_caps_malloc(slot->len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (copy == NULL) copy = malloc(slot->len);
            if (copy != NULL) {
                memcpy(copy, slot->buf, slot->len);
                *jpeg = copy;
                *jpeg_bytes = slot->len;
                if (width) *width = slot->width;
                if (height) *height = slot->height;
                result = ESP_OK;
            } else {
                result = ESP_ERR_NO_MEM;
            }
            xSemaphoreGive(s_jpeg_pub_lock);
            break;
        }
        if (s_frame_events != NULL && my_evt_bit != 0u) {
            xEventGroupClearBits(s_frame_events, my_evt_bit);
        }
        xSemaphoreGive(s_jpeg_pub_lock);

        if (s_hub_state != HUB_RUNNING) {
            break;
        }
        const int64_t rem_us = deadline - esp_timer_get_time();
        if (rem_us <= 0) {
            break;
        }
        if (s_frame_events != NULL && my_evt_bit != 0u) {
            uint32_t wait_ms = (rem_us > 100000LL) ? 100u : (uint32_t)((rem_us + 999LL) / 1000LL);
            if (wait_ms == 0u) wait_ms = 1u;
            (void)xEventGroupWaitBits(s_frame_events,
                                      my_evt_bit | CAM_EVT_HUB_STOPPED,
                                      pdFALSE, pdFALSE, pdMS_TO_TICKS(wait_ms));
        } else {
            vTaskDelay(pdMS_TO_TICKS(15));
        }
    }

    free_evt_slot(&s_snap_evt_mask, evt_slot);
    hub_release(&s_cons_snapshot, true);
    return result;
}

esp_err_t camera_stream_mjpeg(camera_frame_cb_t on_frame, void *ctx, int max_frames)
{
    if (on_frame == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_err_t acq = hub_acquire(&s_cons_mjpeg);
    if (acq != ESP_OK) {
        return acq;
    }

    const int evt_slot = alloc_evt_slot(&s_mjpeg_evt_mask, MAX_MJPEG_EVT_SLOTS);
    const EventBits_t my_evt_bit = (evt_slot >= 0) ? CAM_EVT_MJPEG_BIT(evt_slot) : 0u;
    uint8_t *local_buf = NULL;
    size_t local_cap = 0;
    uint32_t last_seq = 0;
    int sent = 0;
    int64_t last_frame_us = esp_timer_get_time();
    esp_err_t result = ESP_OK;

    while (s_hub_state == HUB_RUNNING) {
        size_t copy_len = 0;
        xSemaphoreTake(s_jpeg_pub_lock, portMAX_DELAY);
        const pub_jpeg_t *slot = &s_mjpeg_chan.slots[s_mjpeg_chan.idx];
        if (slot->buf != NULL && slot->len > 0 && slot->seq != last_seq) {
            if (local_cap < slot->len) {
                uint8_t *nb = heap_caps_realloc(local_buf, slot->len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (nb != NULL) {
                    local_buf = nb;
                    local_cap = slot->len;
                }
            }
            if (local_buf != NULL && local_cap >= slot->len) {
                memcpy(local_buf, slot->buf, slot->len);
                copy_len = slot->len;
                last_seq = slot->seq;
            }
        }
        if (copy_len == 0 && s_frame_events != NULL && my_evt_bit != 0u) {
            xEventGroupClearBits(s_frame_events, my_evt_bit);
        }
        xSemaphoreGive(s_jpeg_pub_lock);

        if (copy_len > 0) {
            last_frame_us = esp_timer_get_time();
            const bool keep = on_frame(local_buf, copy_len, ctx);
            sent++;
            if (!keep || (max_frames > 0 && sent >= max_frames)) {
                break;
            }
        } else {
            /* Bound wait if encoder repeatedly fails (M-13). */
            const int64_t elapsed_us = esp_timer_get_time() - last_frame_us;
            if (elapsed_us > 5000000LL) {
                result = ESP_ERR_TIMEOUT;
                break;
            }
            if (s_hub_state != HUB_RUNNING) {
                break;
            }
            if (s_frame_events != NULL && my_evt_bit != 0u) {
                const int64_t rem_us = 5000000LL - elapsed_us;
                uint32_t wait_ms = (rem_us > 100000LL) ? 100u : (uint32_t)((rem_us + 999LL) / 1000LL);
                if (wait_ms == 0u) wait_ms = 1u;
                (void)xEventGroupWaitBits(s_frame_events,
                                          my_evt_bit | CAM_EVT_HUB_STOPPED,
                                          pdFALSE, pdFALSE, pdMS_TO_TICKS(wait_ms));
            } else {
                vTaskDelay(pdMS_TO_TICKS(15));
            }
        }
    }

    free_evt_slot(&s_mjpeg_evt_mask, evt_slot);
    free(local_buf);
    hub_release(&s_cons_mjpeg, true);
    return result;
}

esp_err_t camera_preview_start(camera_preview_mode_t mode)
{
    if (!ensure_locks()) return ESP_ERR_NO_MEM;
    xSemaphoreTake(s_mirror_ctrl_lock, portMAX_DELAY);
    s_preview_mode = mode;
    xSemaphoreTake(s_hub_lock, portMAX_DELAY);
    if (s_mirror_enabled && s_cons_mirror > 0 && s_hub_state == HUB_RUNNING) {
        xSemaphoreGive(s_hub_lock);
        xSemaphoreGive(s_mirror_ctrl_lock);
        return ESP_OK;
    }
    /* Wait out any outgoing HUB_STOPPING teardown before asserting s_mirror_enabled
     * so an outgoing generation's cleanup: cannot clear our new mirror flag (R2-M2). */
    const esp_err_t err = hub_start_or_join_locked(&s_cons_mirror, true);
    xSemaphoreTake(s_hub_lock, portMAX_DELAY);
    esp_err_t final_err = err;
    if (err == ESP_OK && s_cons_mirror > 0 && s_hub_state == HUB_RUNNING) {
        s_mirror_enabled = true;
    } else {
        s_mirror_enabled = false;
        s_cons_mirror = 0;
        if (final_err == ESP_OK) {
            final_err = ESP_ERR_INVALID_STATE;
        }
    }
    xSemaphoreGive(s_hub_lock);
    xSemaphoreGive(s_mirror_ctrl_lock);
    return final_err;
}

camera_preview_mode_t camera_preview_mode(void)
{
    return s_preview_mode;
}

camera_preview_action_t camera_preview_hit_test(int x, int y)
{
    if (!camera_mirror_is_active()) {
        return CAMERA_PREVIEW_ACT_NONE;
    }
    if (s_preview_mode == CAMERA_PREVIEW_MIRROR) {
        return CAMERA_PREVIEW_ACT_EXIT;
    }
    if (x >= DESK_SNAP_X0 - 10 && x <= DESK_SNAP_X1 + 10 &&
        y >= DESK_BTN_Y0 - 10 && y <= DESK_BTN_Y1 + 12) {
        return CAMERA_PREVIEW_ACT_SNAP;
    }
    if (x >= DESK_EXIT_X0 - 10 && x <= DESK_EXIT_X1 + 10 &&
        y >= DESK_BTN_Y0 - 10 && y <= DESK_BTN_Y1 + 12) {
        return CAMERA_PREVIEW_ACT_EXIT;
    }
    return CAMERA_PREVIEW_ACT_NONE;
}

esp_err_t camera_mirror_start(void)
{
    return camera_preview_start(CAMERA_PREVIEW_MIRROR);
}

void camera_mirror_stop(void)
{
    if (s_hub_lock == NULL || s_mirror_ctrl_lock == NULL) return;
    xSemaphoreTake(s_mirror_ctrl_lock, portMAX_DELAY);
    bool need_release = false;
    xSemaphoreTake(s_hub_lock, portMAX_DELAY);
    if (s_mirror_enabled || s_cons_mirror > 0) {
        s_mirror_enabled = false;
        need_release = (s_cons_mirror > 0);
    }
    xSemaphoreGive(s_hub_lock);
    if (need_release) {
        hub_release(&s_cons_mirror, true);
    }
    /* Always guarantee mirror PSRAM is freed immediately even if the hub stays
     * alive for MJPEG/vision (no-op if cleanup: already freed it). */
    if (s_mirror_alloc_lock != NULL) {
        mirror_free_buffers(false);
    }
    s_preview_mode = CAMERA_PREVIEW_MIRROR;
    xSemaphoreGive(s_mirror_ctrl_lock);
}

bool camera_mirror_is_active(void)
{
    return s_mirror_enabled && s_hub_state == HUB_RUNNING;
}

bool camera_mirror_copy_frame(uint16_t *dst_fb, int w, int h)
{
    if (!s_mirror_enabled || s_hub_state != HUB_RUNNING ||
        dst_fb == NULL || w != MIRROR_W || h != MIRROR_H || s_mirror_fb_lock == NULL) {
        return false;
    }
    if (xSemaphoreTake(s_mirror_fb_lock, pdMS_TO_TICKS(10)) != pdTRUE) {
        return false;
    }
    bool copied = false;
    if (s_mirror_has_frame && s_mirror_front != NULL) {
        memcpy(dst_fb, s_mirror_front, (size_t)w * (size_t)h * sizeof(uint16_t));
        copied = true;
    }
    xSemaphoreGive(s_mirror_fb_lock);
    return copied;
}

esp_err_t camera_vision_start(void)
{
    if (!ensure_locks()) return ESP_ERR_NO_MEM;
    xSemaphoreTake(s_hub_lock, portMAX_DELAY);
    if (s_cons_vision > 0 && s_hub_state == HUB_RUNNING) {
        xSemaphoreGive(s_hub_lock);
        return ESP_OK;
    }
    /* Reset detector state ONLY when starting fresh (never mid-session, H-6). */
    xSemaphoreTake(s_vision_lock, portMAX_DELAY);
    face_vision_init(&s_vision_state);
    memset(&s_vision_res, 0, sizeof(s_vision_res));
    s_attn_pending = false;
    s_attn_kind[0] = '\0';
    xSemaphoreGive(s_vision_lock);
    return hub_start_or_join_locked(&s_cons_vision, true);
}

void camera_vision_stop(void)
{
    if (s_hub_lock == NULL) return;
    xSemaphoreTake(s_hub_lock, portMAX_DELAY);
    const bool active = (s_cons_vision > 0);
    xSemaphoreGive(s_hub_lock);
    if (!active) return;
    hub_release(&s_cons_vision, true);
    xSemaphoreTake(s_vision_lock, portMAX_DELAY);
    memset(&s_vision_res, 0, sizeof(s_vision_res));
    s_attn_pending = false;
    s_attn_kind[0] = '\0';
    xSemaphoreGive(s_vision_lock);
}

bool camera_vision_is_active(void)
{
    if (s_hub_lock == NULL) return false;
    xSemaphoreTake(s_hub_lock, portMAX_DELAY);
    const bool active = (s_cons_vision > 0) && (s_hub_state == HUB_RUNNING);
    xSemaphoreGive(s_hub_lock);
    return active;
}

void camera_vision_get_result(face_vision_result_t *out)
{
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    if (s_vision_lock == NULL) return;
    xSemaphoreTake(s_vision_lock, portMAX_DELAY);
    *out = s_vision_res;
    xSemaphoreGive(s_vision_lock);
}

void camera_vision_set_callback(camera_vision_cb_t cb)
{
    if (!ensure_locks()) return;
    xSemaphoreTake(s_vision_lock, portMAX_DELAY);
    s_vision_cb = cb;
    xSemaphoreGive(s_vision_lock);
}

bool camera_vision_pop_attention(char *kind_out, size_t cap,
                                 float *x, float *y, float *motion, float *conf)
{
    if (s_vision_lock == NULL) return false;
    bool got = false;
    xSemaphoreTake(s_vision_lock, portMAX_DELAY);
    if (s_attn_pending) {
        got = true;
        s_attn_pending = false;
        if (kind_out != NULL && cap > 0) {
            snprintf(kind_out, cap, "%s", s_attn_kind);
        }
        if (x != NULL) *x = s_attn_x;
        if (y != NULL) *y = s_attn_y;
        if (motion != NULL) *motion = s_attn_motion;
        if (conf != NULL) *conf = s_attn_conf;
        s_attn_kind[0] = '\0';
    }
    xSemaphoreGive(s_vision_lock);
    return got;
}

void camera_vision_get_attention_stats(uint32_t *count_out,
                                       char *last_kind_out, size_t cap)
{
    if (s_vision_lock == NULL) {
        if (count_out != NULL) *count_out = 0u;
        if (last_kind_out != NULL && cap > 0) last_kind_out[0] = '\0';
        return;
    }
    xSemaphoreTake(s_vision_lock, portMAX_DELAY);
    if (count_out != NULL) *count_out = s_attn_count;
    if (last_kind_out != NULL && cap > 0) {
        snprintf(last_kind_out, cap, "%s", s_last_attn_kind);
    }
    xSemaphoreGive(s_vision_lock);
}

/*
 * cmd_dispatch: unified JSON command execution for USB, TCP, WebSocket, HTTP.
 */
#include "cmd_dispatch.h"

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio.h"
#include "battery.h"
#include "camera.h"
#include "display.h"
#include "display_stream.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "face_app.h"
#include "face_core.h"
#include "face_pack.h"
#include "face_proto.h"
#include "face_text.h"
#include "hw_expand.h"
#include "mbedtls/base64.h"
#include "media_player.h"
#include "net_server.h"
#include "pack_storage.h"
#include "ruview_bridge.h"
#include "scrapbook.h"
#include "sd_storage.h"

void cmd_dispatch_init(void)
{
    /* Individual subsystems own their own locks (s_cam_lock, s_audio_lock,
     * s_jpeg_lock, s_sd_lock) so MJPEG never stalls mic/speech/screenshots. */
}

static char *alloc_reply(size_t bytes, bool prefer_psram)
{
    char *p = NULL;
    if (prefer_psram) {
        p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (p == NULL) {
        p = malloc(bytes);
    }
    return p;
}

static char *make_error_reply(const face_cmd_t *cmd, const char *message)
{
    char *buf = alloc_reply(320, false);
    if (buf == NULL) {
        return NULL;
    }
    face_proto_error(buf, 320, cmd, message);
    return buf;
}

static char *make_simple_ok(const face_cmd_t *cmd, const char *extra_json)
{
    const size_t cap = 256 + (extra_json ? strlen(extra_json) : 0);
    char *buf = alloc_reply(cap, false);
    if (buf == NULL) {
        return NULL;
    }
    size_t w = face_proto_prefix(buf, cap, cmd, true);
    if (extra_json != NULL && extra_json[0] != '\0') {
        snprintf(buf + w, cap - w, ",%s}\n", extra_json);
    } else {
        snprintf(buf + w, cap - w, "}\n");
    }
    return buf;
}

static const char *ota_state_str(esp_ota_img_states_t state)
{
    switch (state) {
    case ESP_OTA_IMG_NEW:            return "new";
    case ESP_OTA_IMG_PENDING_VERIFY: return "pending_verify";
    case ESP_OTA_IMG_VALID:          return "valid";
    case ESP_OTA_IMG_INVALID:        return "invalid";
    case ESP_OTA_IMG_ABORTED:        return "aborted";
    case ESP_OTA_IMG_UNDEFINED:      return "undefined";
    default:                         return "unknown";
    }
}

static bool mem_contains(const char *hay, size_t hay_len, const char *needle)
{
    if (hay == NULL || needle == NULL) return false;
    const size_t nlen = strlen(needle);
    if (nlen == 0 || nlen > hay_len) return false;
    for (size_t i = 0; i + nlen <= hay_len; i++) {
        if (memcmp(hay + i, needle, nlen) == 0) return true;
    }
    return false;
}

static char *handle_stats(const face_cmd_t *cmd)
{
    face_app_stats_t st;
    face_app_get_stats(&st);

    net_info_t ni;
    net_get_info(&ni);

    const esp_app_desc_t *desc = esp_app_get_description();
    const esp_partition_t *run_part = esp_ota_get_running_partition();
    char esc_mood[64], esc_show[64], esc_ssid[96], esc_ip[32], esc_host[96], esc_ver[64], esc_part[48];
    char esc_pack[64], esc_pack_name[96], esc_anim[64], esc_dcap[192], esc_attn[32];
    face_proto_json_escape(esc_mood, sizeof(esc_mood), st.mood);
    face_proto_json_escape(esc_show, sizeof(esc_show), st.showing);
    face_proto_json_escape(esc_pack, sizeof(esc_pack), st.pack_id);
    face_proto_json_escape(esc_pack_name, sizeof(esc_pack_name), st.pack_name);
    face_proto_json_escape(esc_anim, sizeof(esc_anim), st.anim);
    face_proto_json_escape(esc_ssid, sizeof(esc_ssid), ni.ssid);
    face_proto_json_escape(esc_ip, sizeof(esc_ip), ni.ip);
    face_proto_json_escape(esc_host, sizeof(esc_host), ni.hostname);
    face_proto_json_escape(esc_ver, sizeof(esc_ver), desc ? desc->version : "?");
    face_proto_json_escape(esc_part, sizeof(esc_part), run_part ? run_part->label : "?");

    const uint32_t free_int_kb = (uint32_t)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024);
    const uint32_t free_psram_kb = (uint32_t)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024);
    const int64_t uptime_s = esp_timer_get_time() / 1000000LL;
    media_state_t ms;
    media_player_get_state(&ms);
    camera_consumers_t cc;
    camera_get_consumers(&cc);
    net_voice_stats_t vs;
    net_voice_get_stats(&vs);
    display_stream_stats_t ds;
    display_stream_get_stats(&ds);
    face_proto_json_escape(esc_dcap, sizeof(esc_dcap), ds.caption);

    bool ven = false, vec = false, vpres = false;
    float vx = 0.0f, vy = 0.0f, vconf = 0.0f;
    face_app_get_vision(&ven, &vec, &vpres, &vx, &vy, &vconf);
    uint32_t attn_count = 0;
    char last_attn[16] = { 0 };
    camera_vision_get_attention_stats(&attn_count, last_attn, sizeof(last_attn));
    face_proto_json_escape(esc_attn, sizeof(esc_attn), last_attn);

    char *agent_json = alloc_reply(2048, true);
    char *prompt_json = alloc_reply(2048, true);
    char *widget_json = alloc_reply(2048, true);
    if (agent_json != NULL) {
        if (face_app_agent_status_json(agent_json, 2048) < 0) {
            snprintf(agent_json, 2048, "{}");
        }
    }
    if (prompt_json != NULL) {
        if (face_app_prompt_status_json(prompt_json, 2048) < 0) {
            snprintf(prompt_json, 2048, "{\"active\":false}");
        }
    }
    if (widget_json != NULL) {
        if (face_app_widget_status_json(widget_json, 2048) < 0) {
            snprintf(widget_json, 2048, "{\"active\":false}");
        }
    }

    bool s_rsync = false, s_acous = false, s_gest = false, s_palm = false;
    face_app_get_sense_flags(&s_rsync, &s_acous, &s_gest, &s_palm);
    bool sb_show = false;
    int sb_idx = 0;
    face_app_scrapbook_get_view(&sb_show, &sb_idx);
    hw_expand_config_t hwcfg;
    hw_expand_get_config(&hwcfg);

    const size_t stats_cap = 8192;
    char *buf = alloc_reply(stats_cap, true);
    if (buf == NULL) {
        free(agent_json);
        free(prompt_json);
        free(widget_json);
        return NULL;
    }
    battery_info_t bi;
    battery_get_info(&bi);
    char esc_tz[96];
    face_proto_json_escape(esc_tz, sizeof(esc_tz), ni.tz);
    const size_t w = face_proto_prefix(buf, stats_cap, cmd, true);
    const int written = snprintf(buf + w, stats_cap - w,
             ",\"fps\":%d,\"shown\":%d,\"draw_us\":%" PRId32 ",\"max_draw_us\":%" PRId32
             ",\"show_us\":%" PRId32 ",\"free_internal_kb\":%" PRIu32 ",\"free_psram_kb\":%" PRIu32
             ",\"uptime_s\":%" PRId64 ",\"touches\":%d,\"mood\":\"%s\",\"showing\":\"%s\""
             ",\"pack\":\"%s\",\"pack_name\":\"%s\",\"anim\":\"%s\""
             ",\"sound\":%s,\"brightness\":%d,\"volume\":%d,\"timeout_s\":%" PRIu32
             ",\"sleeping\":%s,\"hud_open\":%s,\"mirror\":%s,\"media_active\":%s,\"sd_mounted\":%s"
             ",\"mind_active\":%s,\"canvas_active\":%s,\"world_active\":%s,\"synth_active\":%s"
             ",\"ruview_active\":%s,\"ruview_sensing\":%s,\"c6_csi_ready\":%s"
             ",\"launcher_open\":%s,\"os_host_connected\":%s"
             ",\"battery\":{\"present\":%s,\"voltage_mv\":%d,\"instant_mv\":%d,\"percent\":%d,\"charging\":%s,\"raw\":%d,\"adc_mv\":%d,\"cali\":%s}"
             ",\"scrapbook\":{\"showing\":%s,\"count\":%d,\"current_idx\":%d}"
             ",\"sense\":{\"room_sync\":%s,\"acoustic\":%s,\"gestures\":%s,\"auto_pause_on_palm\":%s}"
             ",\"hw\":{\"servo\":%s,\"aura\":%s,\"env\":%s}"
             ",\"auth_enabled\":%s,\"boot_healthy\":%s"
             ",\"version\":\"%s\",\"partition\":\"%s\""
             ",\"stream_port\":%d,\"voice_port\":%d,\"display_port\":%d"
             ",\"privacy\":{\"camera\":%s,\"mic\":%s,\"offline\":%s}"
             ",\"vision\":{\"enabled\":%s,\"eye_contact\":%s,\"present\":%s,\"x\":%.3f,\"y\":%.3f,\"confidence\":%.2f,\"attention_count\":%" PRIu32 ",\"last_attention\":\"%s\",\"consumers\":{\"mirror\":%d,\"mjpeg\":%d,\"snapshot\":%d,\"vision\":%d}}"
             ",\"voice\":{\"active\":%s,\"port\":%d,\"ref\":%s,\"gen\":%u,\"rx_frames\":%u,\"tx_frames\":%u,\"stale_dropped\":%u,\"underruns\":%u,\"overruns\":%u,\"barge_ins\":%u}"
             ",\"display\":{\"active\":%s,\"port\":%d,\"pip\":%s,\"dismiss_on_touch\":%s,\"frames\":%" PRIu32 ",\"dropped\":%" PRIu32 ",\"width\":%d,\"height\":%d,\"fps\":%d,\"caption\":\"%s\"}"
             ",\"prompt\":%s"
             ",\"widget\":%s"
             ",\"agent\":%s"
             ",\"wifi\":{\"connected\":%s,\"ssid\":\"%s\",\"ip\":\"%s\",\"rssi\":%d"
             ",\"channel\":%d,\"hostname\":\"%s\"}"
             ",\"ethernet\":{\"started\":%s,\"link_up\":%s,\"connected\":%s,\"ip\":\"%s\",\"speed_mbps\":%d,\"full_duplex\":%s}"
             ",\"clock\":{\"synced\":%s,\"time\":\"%s\",\"tz\":\"%s\",\"overlay\":%s,\"night_enabled\":%s,\"night_start\":%d,\"night_end\":%d,\"night_brightness\":%d,\"rtc_retained\":%s,\"boot_epoch\":%" PRId64 ",\"rtc_present\":%s,\"rtc_chip\":\"%s\",\"rtc_vlf\":%s,\"rtc_epoch\":%" PRId64 "}"
             ",\"clients\":{\"tcp\":%d,\"ws\":%d}}\n",
             st.fps, st.shown, st.draw_us, st.max_draw_us, st.show_us,
             free_int_kb, free_psram_kb, uptime_s, st.touches, esc_mood, esc_show,
             esc_pack, esc_pack_name, esc_anim,
             st.sound_enabled ? "true" : "false",
             st.brightness, st.volume, st.timeout_s,
             st.sleeping ? "true" : "false", st.hud_open ? "true" : "false",
             st.mirror_active ? "true" : "false",
             ms.active ? "true" : "false",
             sd_is_mounted() ? "true" : "false",
             face_app_mind_is_active() ? "true" : "false",
             face_app_canvas_is_active() ? "true" : "false",
             face_app_world_is_active() ? "true" : "false",
             audio_synth_is_active() ? "true" : "false",
             face_app_ruview_is_active() ? "true" : "false",
             face_app_ruview_is_sensing() ? "true" : "false",
             ruview_bridge_is_c6_ready() ? "true" : "false",
             face_app_launcher_is_open() ? "true" : "false",
             face_app_os_host_connected() ? "true" : "false",
             bi.present ? "true" : "false", bi.voltage_mv, bi.instant_mv, bi.percent,
             bi.charging ? "true" : "false", bi.raw, bi.adc_mv,
             bi.cali_ok ? "true" : "false",
             sb_show ? "true" : "false", scrapbook_count(), sb_idx,
             s_rsync ? "true" : "false", s_acous ? "true" : "false",
             s_gest ? "true" : "false", s_palm ? "true" : "false",
             hwcfg.servo_enabled ? "true" : "false",
             hwcfg.aura_enabled ? "true" : "false",
             hwcfg.env_enabled ? "true" : "false",
             net_auth_is_enabled() ? "true" : "false",
             face_app_is_healthy() ? "true" : "false",
             esc_ver, esc_part, NET_STREAM_PORT, NET_VOICE_PORT, NET_DISPLAY_PORT,
             st.cam_active ? "true" : "false",
             st.mic_active ? "true" : "false",
             st.offline ? "true" : "false",
             ven ? "true" : "false", vec ? "true" : "false", vpres ? "true" : "false",
             vx, vy, vconf, attn_count, esc_attn, cc.mirror, cc.mjpeg, cc.snapshot, cc.vision,
             vs.active ? "true" : "false", vs.port, vs.ref_enabled ? "true" : "false",
             (unsigned)vs.gen, (unsigned)vs.rx_frames, (unsigned)vs.tx_frames,
             (unsigned)vs.stale_dropped, (unsigned)vs.underruns, (unsigned)vs.overruns,
             (unsigned)vs.barge_ins,
             ds.active ? "true" : "false", NET_DISPLAY_PORT,
             ds.pip ? "true" : "false", ds.dismiss_on_touch ? "true" : "false",
             ds.frames, ds.dropped, ds.width, ds.height, ds.fps, esc_dcap,
             prompt_json ? prompt_json : "{\"active\":false}",
             widget_json ? widget_json : "{\"active\":false}",
             agent_json ? agent_json : "{}",
             ni.connected ? "true" : "false", esc_ssid, esc_ip, ni.rssi,
             ni.channel, esc_host,
             ni.eth_started ? "true" : "false", ni.eth_link_up ? "true" : "false",
             ni.eth_connected ? "true" : "false", ni.eth_ip, ni.eth_speed_mbps,
             ni.eth_full_duplex ? "true" : "false",
             ni.time_synced ? "true" : "false", ni.time_str, esc_tz,
             ni.clock_overlay ? "true" : "false", ni.night_enabled ? "true" : "false",
             ni.night_start, ni.night_end, ni.night_brightness,
             bi.rtc_retained_at_boot ? "true" : "false", bi.boot_epoch,
             bi.rtc_present ? "true" : "false",
             bi.rtc_chip[0] ? bi.rtc_chip : "none",
             bi.rtc_vlf ? "true" : "false",
             bi.rtc_epoch,
             ni.tcp_clients, ni.ws_clients);
    free(agent_json);
    free(prompt_json);
    free(widget_json);
    if (written < 0 || (size_t)written >= stats_cap - w) {
        free(buf);
        return make_error_reply(cmd, "stats json overflow");
    }
    return buf;
}

static char *handle_ota(const face_cmd_t *cmd)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *boot = esp_ota_get_boot_partition();
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);

    char *buf = alloc_reply(1024, false);
    if (buf == NULL) {
        return NULL;
    }
    size_t w = face_proto_prefix(buf, 1024, cmd, true);
    w += (size_t)snprintf(buf + w, 1024 - w,
                          ",\"running\":\"%s\",\"boot\":\"%s\",\"next\":\"%s\",\"slots\":[",
                          running ? running->label : "?",
                          boot ? boot->label : "?",
                          next ? next->label : "?");

    esp_partition_iterator_t it =
        esp_partition_find(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, NULL);
    bool first = true;
    while (it != NULL && w + 160 < 1024) {
        const esp_partition_t *part = esp_partition_get(it);
        esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
        const char *sname = (esp_ota_get_state_partition(part, &state) == ESP_OK)
                                ? ota_state_str(state)
                                : "unknown";
        w += (size_t)snprintf(buf + w, 1024 - w,
                              "%s{\"label\":\"%s\",\"address\":\"0x%08lx\",\"size\":%lu,\"state\":\"%s\"}",
                              first ? "" : ",", part->label,
                              (unsigned long)part->address, (unsigned long)part->size, sname);
        first = false;
        it = esp_partition_next(it);
    }
    esp_partition_iterator_release(it);
    snprintf(buf + w, 1024 - w, "]}\n");
    return buf;
}

static char *encode_jpeg_reply(const face_cmd_t *cmd, uint8_t *jpeg, size_t jpeg_bytes,
                               int width, int height, int64_t took_ms)
{
    const size_t b64_cap = ((jpeg_bytes + 2) / 3) * 4 + 8;
    const size_t reply_cap = b64_cap + 256;
    char *buf = alloc_reply(reply_cap, true);
    if (buf == NULL) {
        return make_error_reply(cmd, "out of memory encoding jpeg");
    }
    size_t w = face_proto_prefix(buf, reply_cap, cmd, true);
    w += (size_t)snprintf(buf + w, reply_cap - w,
                          ",\"format\":\"jpeg\",\"width\":%d,\"height\":%d,\"bytes\":%u,\"ms\":%" PRId64 ",\"data\":\"",
                          width, height, (unsigned)jpeg_bytes, took_ms);
    size_t b64_len = 0;
    if (mbedtls_base64_encode((unsigned char *)(buf + w), reply_cap - w - 4, &b64_len,
                              jpeg, jpeg_bytes) != 0) {
        free(buf);
        return make_error_reply(cmd, "base64 encode failed");
    }
    w += b64_len;
    snprintf(buf + w, reply_cap - w, "\"}\n");
    return buf;
}

static char *handle_snapshot(const face_cmd_t *cmd)
{
    int width = cmd->width;
    int height = cmd->height;
    uint8_t *jpeg = NULL;
    size_t jpeg_bytes = 0;
    const int64_t started = esp_timer_get_time();
    const esp_err_t err = camera_take_jpeg(&jpeg, &jpeg_bytes, &width, &height);
    const int64_t took_ms = (esp_timer_get_time() - started) / 1000;
    if (err != ESP_OK) {
        return make_error_reply(cmd, esp_err_to_name(err));
    }
    char *reply = encode_jpeg_reply(cmd, jpeg, jpeg_bytes, width, height, took_ms);
    free(jpeg);
    return reply;
}

static char *handle_screenshot(const face_cmd_t *cmd)
{
    uint8_t *jpeg = NULL;
    size_t jpeg_bytes = 0;
    const int64_t started = esp_timer_get_time();
    const esp_err_t err = display_screenshot_jpeg(&jpeg, &jpeg_bytes);
    const int64_t took_ms = (esp_timer_get_time() - started) / 1000;
    if (err != ESP_OK) {
        return make_error_reply(cmd, esp_err_to_name(err));
    }
    char *reply = encode_jpeg_reply(cmd, jpeg, jpeg_bytes, display_width(), display_height(), took_ms);
    free(jpeg);
    return reply;
}

static char *handle_mic(const face_cmd_t *cmd)
{
    int ms = (int)cmd->ms;
    if (ms < 50) ms = 50;
    if (ms > 3000) ms = 3000;
    const size_t count = (size_t)((int64_t)AUDIO_SAMPLE_RATE * ms / 1000);
    const size_t raw_bytes = count * sizeof(int16_t);
    int16_t *samples = (int16_t *)alloc_reply(raw_bytes, true);
    if (samples == NULL) {
        return make_error_reply(cmd, "no memory for mic buffer");
    }

    esp_err_t err = audio_init();
    if (err == ESP_OK) {
        err = audio_microphone_init();
    }
    if (err == ESP_OK) {
        err = audio_record(samples, count);
    }
    if (err != ESP_OK) {
        free(samples);
        return make_error_reply(cmd, esp_err_to_name(err));
    }

    long long sum_sq = 0;
    int peak = 0;
    for (size_t i = 0; i < count; i++) {
        const int v = samples[i];
        sum_sq += (long long)v * v;
        if (abs(v) > peak) peak = abs(v);
    }
    const double rms = sqrt((double)sum_sq / (double)count);

    const size_t b64_cap = ((raw_bytes + 2) / 3) * 4 + 8;
    const size_t reply_cap = b64_cap + 256;
    char *buf = alloc_reply(reply_cap, true);
    if (buf == NULL) {
        free(samples);
        return make_error_reply(cmd, "no memory for mic reply");
    }
    size_t w = face_proto_prefix(buf, reply_cap, cmd, true);
    w += (size_t)snprintf(buf + w, reply_cap - w,
                          ",\"format\":\"pcm_s16le\",\"rate\":%d,\"channels\":1,\"samples\":%u"
                          ",\"bytes\":%u,\"peak\":%d,\"rms\":%.1f,\"data\":\"",
                          AUDIO_SAMPLE_RATE, (unsigned)count, (unsigned)raw_bytes, peak, rms);
    size_t b64_len = 0;
    const int rc = mbedtls_base64_encode((unsigned char *)(buf + w), reply_cap - w - 4, &b64_len,
                                         (const unsigned char *)samples, raw_bytes);
    free(samples);
    if (rc != 0) {
        free(buf);
        return make_error_reply(cmd, "base64 encode failed");
    }
    w += b64_len;
    snprintf(buf + w, reply_cap - w, "\"}\n");
    return buf;
}

static char *handle_play(const face_cmd_t *cmd)
{
    const size_t max_b64 = 700 * 1024;
    if (cmd->wav_b64_len == 0 || cmd->wav_b64_len > max_b64) {
        return make_error_reply(cmd, "wav size out of range");
    }
    const size_t raw_cap = (cmd->wav_b64_len * 3) / 4 + 8;
    uint8_t *raw = (uint8_t *)alloc_reply(raw_cap, true);
    if (raw == NULL) {
        return make_error_reply(cmd, "no memory for decoded audio");
    }
    size_t raw_len = 0;
    const int rc = mbedtls_base64_decode(raw, raw_cap, &raw_len,
                                         (const unsigned char *)cmd->wav_b64, cmd->wav_b64_len);
    if (rc != 0) {
        free(raw);
        return make_error_reply(cmd, "invalid base64 audio");
    }
    esp_err_t err = audio_init();
    if (err == ESP_OK) {
        err = audio_play_wav(raw, raw_len);
    }
    free(raw);
    if (err != ESP_OK) {
        return make_error_reply(cmd, esp_err_to_name(err));
    }
    char extra[64];
    snprintf(extra, sizeof(extra), "\"bytes\":%u", (unsigned)raw_len);
    return make_simple_ok(cmd, extra);
}

static __attribute__((noinline)) char *handle_prompt_cmd(const face_cmd_t *cmd,
                                                          const char *line, size_t len)
{
    if (strcmp(cmd->action, "clear") == 0) {
        face_app_clear_prompt();
    } else if (strcmp(cmd->action, "status") != 0 &&
               (strcmp(cmd->action, "show") == 0 ||
                mem_contains(line, len, "\"title\"") ||
                mem_contains(line, len, "\"buttons\""))) {
        face_prompt_spec_t *pspec = malloc(sizeof(*pspec));
        if (pspec == NULL) return make_error_reply(cmd, "oom");
        char ebuf[96] = { 0 };
        const int prc = face_proto_parse_prompt(line, len, pspec, ebuf, sizeof(ebuf));
        if (prc != 0) {
            free(pspec);
            return make_error_reply(cmd, ebuf);
        }
        const int src = face_app_show_prompt(pspec);
        free(pspec);
        if (src != 0) {
            return make_error_reply(cmd, "failed to show prompt");
        }
    }
    char *pj = alloc_reply(2048, true);
    char *buf = alloc_reply(2304, true);
    if (pj == NULL || buf == NULL) {
        free(pj);
        free(buf);
        return make_error_reply(cmd, "oom");
    }
    if (face_app_prompt_status_json(pj, 2048) < 0) snprintf(pj, 2048, "{\"active\":false}");
    const size_t w = face_proto_prefix(buf, 2304, cmd, true);
    const int n = snprintf(buf + w, 2304 - w, ",\"prompt\":%s}\n", pj);
    free(pj);
    if (n < 0 || (size_t)n >= 2304 - w) {
        free(buf);
        return make_error_reply(cmd, "prompt json overflow");
    }
    return buf;
}

static __attribute__((noinline)) char *handle_widget_cmd(const face_cmd_t *cmd,
                                                          const char *line, size_t len)
{
    if (strcmp(cmd->action, "clear") == 0) {
        face_app_clear_widget();
    } else if (strcmp(cmd->action, "status") != 0 &&
               (strcmp(cmd->action, "show") == 0 ||
                mem_contains(line, len, "\"kind\""))) {
        face_widget_spec_t *wspec = malloc(sizeof(*wspec));
        if (wspec == NULL) return make_error_reply(cmd, "oom");
        char ebuf[96] = { 0 };
        const int wrc = face_proto_parse_widget(line, len, wspec, ebuf, sizeof(ebuf));
        if (wrc != 0) {
            free(wspec);
            return make_error_reply(cmd, ebuf);
        }
        const int src = face_app_show_widget(wspec);
        free(wspec);
        if (src != 0) {
            return make_error_reply(cmd, "failed to show widget");
        }
    }
    char *wj = alloc_reply(2048, true);
    char *buf = alloc_reply(2304, true);
    if (wj == NULL || buf == NULL) {
        free(wj);
        free(buf);
        return make_error_reply(cmd, "oom");
    }
    if (face_app_widget_status_json(wj, 2048) < 0) snprintf(wj, 2048, "{\"active\":false}");
    const size_t w = face_proto_prefix(buf, 2304, cmd, true);
    const int n = snprintf(buf + w, 2304 - w, ",\"widget\":%s}\n", wj);
    free(wj);
    if (n < 0 || (size_t)n >= 2304 - w) {
        free(buf);
        return make_error_reply(cmd, "widget json overflow");
    }
    return buf;
}

static __attribute__((noinline)) char *handle_display_stream_cmd(const face_cmd_t *cmd)
{
    if (strcmp(cmd->action, "close") == 0 ||
        strcmp(cmd->action, "stop") == 0 ||
        strcmp(cmd->action, "clear") == 0) {
        display_stream_close();
    }
    display_stream_stats_t ds;
    display_stream_get_stats(&ds);
    char esc_cap[192], dbuf[384];
    face_proto_json_escape(esc_cap, sizeof(esc_cap), ds.caption);
    snprintf(dbuf, sizeof(dbuf),
             "\"active\":%s,\"port\":%d,\"pip\":%s,\"dismiss_on_touch\":%s"
             ",\"frames\":%" PRIu32 ",\"dropped\":%" PRIu32
             ",\"width\":%d,\"height\":%d,\"fps\":%d,\"caption\":\"%s\"",
             ds.active ? "true" : "false", NET_DISPLAY_PORT,
             ds.pip ? "true" : "false", ds.dismiss_on_touch ? "true" : "false",
             ds.frames, ds.dropped, ds.width, ds.height, ds.fps, esc_cap);
    return make_simple_ok(cmd, dbuf);
}

static __attribute__((noinline)) char *handle_agents_cmd(const face_cmd_t *cmd)
{
    if (strcmp(cmd->action, "clear") == 0) {
        face_app_clear_agents();
    } else if (strcmp(cmd->action, "release") == 0 && cmd->source[0] != '\0') {
        (void)face_app_release_agent(cmd->source);
    }
    char *aj = alloc_reply(2048, true);
    char *buf = alloc_reply(2304, true);
    if (aj == NULL || buf == NULL) {
        free(aj);
        free(buf);
        return make_error_reply(cmd, "oom");
    }
    if (face_app_agent_status_json(aj, 2048) < 0) snprintf(aj, 2048, "{}");
    const size_t w = face_proto_prefix(buf, 2304, cmd, true);
    const int n = snprintf(buf + w, 2304 - w, ",\"agent\":%s}\n", aj);
    free(aj);
    if (n < 0 || (size_t)n >= 2304 - w) {
        free(buf);
        return make_error_reply(cmd, "agent json overflow");
    }
    return buf;
}

static __attribute__((noinline)) char *handle_clock_cmd(const face_cmd_t *cmd)
{
    net_clock_cfg_t cfg;
    net_clock_get(&cfg);
    bool dirty = false;
    if (cmd->tz[0] != '\0') {
        snprintf(cfg.tz, sizeof(cfg.tz), "%s", cmd->tz);
        dirty = true;
    }
    if (cmd->has_show_clock) { cfg.clock_overlay = cmd->show_clock; dirty = true; }
    if (cmd->has_night_enabled) { cfg.night_enabled = cmd->night_enabled; dirty = true; }
    if (cmd->has_night_start) { cfg.night_start = cmd->night_start; dirty = true; }
    if (cmd->has_night_end) { cfg.night_end = cmd->night_end; dirty = true; }
    if (cmd->has_night_brightness) { cfg.night_brightness = cmd->night_brightness; dirty = true; }
    if (dirty) {
        (void)net_clock_set(&cfg, true);
    }
    net_info_t ni;
    net_get_info(&ni);
    char esc_tz[96];
    char cbuf[384];
    face_proto_json_escape(esc_tz, sizeof(esc_tz), ni.tz);
    snprintf(cbuf, sizeof(cbuf),
             "\"synced\":%s,\"epoch\":%" PRId64 ",\"time\":\"%s\",\"tz\":\"%s\""
             ",\"overlay\":%s,\"night_enabled\":%s,\"night_start\":%d,\"night_end\":%d,\"night_brightness\":%d",
             ni.time_synced ? "true" : "false", ni.epoch, ni.time_str, esc_tz,
             ni.clock_overlay ? "true" : "false", ni.night_enabled ? "true" : "false",
             ni.night_start, ni.night_end, ni.night_brightness);
    return make_simple_ok(cmd, cbuf);
}

static __attribute__((noinline)) char *handle_say_cmd(const face_cmd_t *cmd)
{
    const face_text_style_t style = face_text_style_from_name(cmd->style);
    const bool auto_talk = cmd->has_talk ? cmd->talk : true;
    face_app_say(cmd->text, cmd->ms, style, cmd->face[0] ? cmd->face : NULL, auto_talk);
    char *esc = alloc_reply(448, false);
    char *buf = alloc_reply(640, false);
    if (esc == NULL || buf == NULL) {
        free(esc);
        free(buf);
        return make_error_reply(cmd, "oom");
    }
    face_proto_json_escape(esc, 448, cmd->text);
    const size_t w = face_proto_prefix(buf, 640, cmd, true);
    snprintf(buf + w, 640 - w, ",\"text\":\"%s\",\"ms\":%" PRIu32 ",\"style\":\"%s\"}\n",
             esc, cmd->ms, cmd->style);
    free(esc);
    return buf;
}

static __attribute__((noinline)) char *handle_sd_cmd(const face_cmd_t *cmd)
{
    char extra[256];
    if (strcmp(cmd->action, "mount") == 0) {
        const esp_err_t err = sd_mount();
        if (err != ESP_OK) return make_error_reply(cmd, esp_err_to_name(err));
    } else if (strcmp(cmd->action, "unmount") == 0) {
        sd_unmount();
        return make_simple_ok(cmd, "\"mounted\":false");
    } else if (strcmp(cmd->action, "ls") == 0) {
        char *list = alloc_reply(4096, true);
        if (list == NULL) return make_error_reply(cmd, "oom");
        const esp_err_t err = sd_list_json(cmd->path[0] ? cmd->path : "/", list, 4096);
        if (err != ESP_OK) {
            free(list);
            return make_error_reply(cmd, esp_err_to_name(err));
        }
        char *buf = alloc_reply(4352, true);
        if (buf == NULL) {
            free(list);
            return make_error_reply(cmd, "oom");
        }
        const size_t w = face_proto_prefix(buf, 4352, cmd, true);
        snprintf(buf + w, 4352 - w, ",\"entries\":%s}\n", list);
        free(list);
        return buf;
    } else if (strcmp(cmd->action, "save_snapshot") == 0) {
        const char *rel = cmd->path[0] ? cmd->path : "snapshot.jpg";
        int w0 = 1288, h0 = 728;
        uint8_t *jpg = NULL;
        size_t jlen = 0;
        esp_err_t err = camera_take_jpeg(&jpg, &jlen, &w0, &h0);
        if (err == ESP_OK && jpg != NULL) err = sd_write_file(rel, jpg, jlen);
        free(jpg);
        if (err != ESP_OK) return make_error_reply(cmd, esp_err_to_name(err));
        char esc[192];
        face_proto_json_escape(esc, sizeof(esc), rel);
        snprintf(extra, sizeof(extra), "\"path\":\"%s\",\"bytes\":%u", esc, (unsigned)jlen);
        return make_simple_ok(cmd, extra);
    } else if (strcmp(cmd->action, "save_screenshot") == 0) {
        const char *rel = cmd->path[0] ? cmd->path : "screenshot.jpg";
        uint8_t *jpg = NULL;
        size_t jlen = 0;
        esp_err_t err = display_screenshot_jpeg(&jpg, &jlen);
        if (err == ESP_OK && jpg != NULL) err = sd_write_file(rel, jpg, jlen);
        free(jpg);
        if (err != ESP_OK) return make_error_reply(cmd, esp_err_to_name(err));
        char esc[192];
        face_proto_json_escape(esc, sizeof(esc), rel);
        snprintf(extra, sizeof(extra), "\"path\":\"%s\",\"bytes\":%u", esc, (unsigned)jlen);
        return make_simple_ok(cmd, extra);
    } else if (strcmp(cmd->action, "delete") == 0) {
        if (cmd->path[0] == '\0') return make_error_reply(cmd, "missing path");
        const esp_err_t err = sd_delete_file(cmd->path);
        if (err != ESP_OK) return make_error_reply(cmd, esp_err_to_name(err));
        return make_simple_ok(cmd, NULL);
    } else if (strcmp(cmd->action, "load_pack") == 0) {
        if (cmd->path[0] == '\0') return make_error_reply(cmd, "missing path");
        uint8_t *data = NULL;
        size_t len = 0;
        const esp_err_t err = sd_read_file(cmd->path, &data, &len);
        if (err != ESP_OK || data == NULL) return make_error_reply(cmd, "pack file not found");
        char ebuf[128] = { 0 };
        const int rc = face_app_apply_pack_json((const char *)data, len, true, ebuf, sizeof(ebuf));
        free(data);
        if (rc != 0) return make_error_reply(cmd, ebuf[0] ? ebuf : "invalid pack");
        return make_simple_ok(cmd, "\"loaded\":true");
    }
    sd_info_t info;
    sd_get_info(&info);
    char esc_name[48];
    face_proto_json_escape(esc_name, sizeof(esc_name), info.name);
    snprintf(extra, sizeof(extra),
             "\"mounted\":%s,\"name\":\"%s\",\"total_mb\":%" PRIu32 ",\"free_mb\":%" PRIu32,
             info.mounted ? "true" : "false", esc_name, info.total_mb, info.free_mb);
    return make_simple_ok(cmd, extra);
}

static char *dispatch_parsed_cmd(const face_cmd_t *cmd, const char *line, size_t len,
                                 bool *should_reboot)
{
    char extra[256];
    switch (cmd->kind) {
    case FACE_CMD_PING:
        return make_simple_ok(cmd, "\"pong\":true");

    case FACE_CMD_EXPRESS: {
        const bool play_chime = cmd->has_chime && cmd->chime;
        if (face_app_express(cmd->face, cmd->intensity, cmd->ms, play_chime) != 0) {
            return make_error_reply(cmd, "unknown face");
        }
        char esc[64];
        face_proto_json_escape(esc, sizeof(esc), cmd->face);
        snprintf(extra, sizeof(extra), "\"face\":\"%s\"", esc);
        return make_simple_ok(cmd, extra);
    }

    case FACE_CMD_MOOD: {
        if (face_app_set_mood(cmd->face) != 0) {
            return make_error_reply(cmd, "unknown face");
        }
        char esc[64];
        face_proto_json_escape(esc, sizeof(esc), cmd->face);
        snprintf(extra, sizeof(extra), "\"mood\":\"%s\"", esc);
        return make_simple_ok(cmd, extra);
    }

    case FACE_CMD_LOOK:
        face_app_look(cmd->x, cmd->y);
        snprintf(extra, sizeof(extra), "\"x\":%.3f,\"y\":%.3f", cmd->x, cmd->y);
        return make_simple_ok(cmd, extra);

    case FACE_CMD_TALK:
        face_app_talk(cmd->level);
        snprintf(extra, sizeof(extra), "\"level\":%.3f", cmd->level);
        return make_simple_ok(cmd, extra);

    case FACE_CMD_BLINK:
        face_app_blink();
        return make_simple_ok(cmd, NULL);

    case FACE_CMD_FACES: {
        char *list = alloc_reply(1024, false);
        char *buf = alloc_reply(1280, false);
        if (list == NULL || buf == NULL) {
            free(list);
            free(buf);
            return NULL;
        }
        if (face_app_expression_list_json(list, 1024) < 0) {
            snprintf(list, 1024, "[]");
        }
        size_t w = face_proto_prefix(buf, 1280, cmd, true);
        snprintf(buf + w, 1280 - w, ",\"faces\":%s}\n", list);
        free(list);
        return buf;
    }

    case FACE_CMD_ANIMATE: {
        if (face_app_animate(cmd->face, cmd->loops) != 0) {
            return make_error_reply(cmd, "unknown animation");
        }
        char esc[64];
        face_proto_json_escape(esc, sizeof(esc), cmd->face);
        snprintf(extra, sizeof(extra), "\"animation\":\"%s\",\"loops\":%d", esc, cmd->loops);
        return make_simple_ok(cmd, extra);
    }

    case FACE_CMD_STOP_ANIM:
        face_app_stop_anim();
        return make_simple_ok(cmd, NULL);

    case FACE_CMD_ANIMATIONS: {
        char *list = alloc_reply(768, false);
        char *buf = alloc_reply(1024, false);
        if (list == NULL || buf == NULL) {
            free(list);
            free(buf);
            return NULL;
        }
        if (face_app_animation_list_json(list, 768) < 0) {
            snprintf(list, 768, "[]");
        }
        size_t w = face_proto_prefix(buf, 1024, cmd, true);
        snprintf(buf + w, 1024 - w, ",\"animations\":%s}\n", list);
        free(list);
        return buf;
    }

    case FACE_CMD_PACK: {
        if (strcmp(cmd->action, "reset") == 0) {
            if (face_app_reset_pack() != 0) {
                return make_error_reply(cmd, "reset failed");
            }
        }
        char *sum = alloc_reply(2048, true);
        char *buf = alloc_reply(2560, true);
        if (sum == NULL || buf == NULL) {
            free(sum);
            free(buf);
            return make_error_reply(cmd, "oom");
        }
        if (face_app_get_pack_summary(sum, 2048) < 0) {
            snprintf(sum, 2048, "{}");
        }
        pack_storage_info_t pi;
        pack_storage_stats(&pi);
        size_t w = face_proto_prefix(buf, 2560, cmd, true);
        snprintf(buf + w, 2560 - w,
                 ",\"pack\":%s,\"persisted\":%s,\"saved_bytes\":%" PRIu32
                 ",\"storage_used\":%" PRIu32 ",\"storage_total\":%" PRIu32 "}\n",
                 sum, pi.has_saved ? "true" : "false", pi.saved_bytes,
                 pi.used_bytes, pi.total_bytes);
        free(sum);
        return buf;
    }

    case FACE_CMD_STATE: {
        face_app_stats_t st;
        face_app_get_stats(&st);
        char esc_mood[64], esc_show[64];
        face_proto_json_escape(esc_mood, sizeof(esc_mood), st.mood);
        face_proto_json_escape(esc_show, sizeof(esc_show), st.showing);
        snprintf(extra, sizeof(extra),
                 "\"mood\":\"%s\",\"showing\":\"%s\",\"touches\":%d,\"sound\":%s,\"fps\":%d",
                 esc_mood, esc_show, st.touches, st.sound_enabled ? "true" : "false", st.fps);
        return make_simple_ok(cmd, extra);
    }

    case FACE_CMD_STATS:
        return handle_stats(cmd);

    case FACE_CMD_SNAPSHOT:
        return handle_snapshot(cmd);

    case FACE_CMD_SCREENSHOT:
        return handle_screenshot(cmd);

    case FACE_CMD_SOUND:
        if (cmd->has_enabled) {
            face_app_set_sound_pref(cmd->enabled, true);
        }
        snprintf(extra, sizeof(extra), "\"enabled\":%s", face_app_get_sound() ? "true" : "false");
        return make_simple_ok(cmd, extra);

    case FACE_CMD_CHIME: {
        esp_err_t err = audio_init();
        if (err == ESP_OK) err = audio_play_expression(cmd->face);
        if (err == ESP_ERR_NOT_FOUND) return make_error_reply(cmd, "unknown chime");
        if (err != ESP_OK) return make_error_reply(cmd, esp_err_to_name(err));
        char esc[64];
        face_proto_json_escape(esc, sizeof(esc), cmd->face);
        snprintf(extra, sizeof(extra), "\"chime\":\"%s\"", esc);
        return make_simple_ok(cmd, extra);
    }

    case FACE_CMD_TONE: {
        int hz = cmd->hz;
        int ms = (int)cmd->ms;
        if (hz < 40) hz = 40;
        if (hz > 12000) hz = 12000;
        if (ms < 10) ms = 10;
        if (ms > 3000) ms = 3000;
        esp_err_t err = audio_init();
        if (err == ESP_OK) err = audio_play_tone(hz, ms);
        if (err != ESP_OK) return make_error_reply(cmd, esp_err_to_name(err));
        snprintf(extra, sizeof(extra), "\"hz\":%d,\"ms\":%d", hz, ms);
        return make_simple_ok(cmd, extra);
    }

    case FACE_CMD_VOLUME: {
        int pct = cmd->percent;
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        esp_err_t err = audio_init();
        if (err == ESP_OK) err = audio_set_volume(pct);
        if (err != ESP_OK) return make_error_reply(cmd, esp_err_to_name(err));
        face_app_set_volume_pref(pct, true);
        snprintf(extra, sizeof(extra), "\"percent\":%d", pct);
        return make_simple_ok(cmd, extra);
    }

    case FACE_CMD_STOP_SPEAK:
        audio_stop_playback();
        return make_simple_ok(cmd, "\"stopped\":true");

    case FACE_CMD_AUTH:
        snprintf(extra, sizeof(extra), "\"auth_enabled\":%s",
                 net_auth_is_enabled() ? "true" : "false");
        return make_simple_ok(cmd, extra);

    case FACE_CMD_PLAY:
        return handle_play(cmd);

    case FACE_CMD_MIC:
        return handle_mic(cmd);

    case FACE_CMD_BRIGHTNESS: {
        int pct = cmd->percent;
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        if (pct == 0) {
            face_app_sleep();
        } else {
            face_app_wake();
            const esp_err_t err = display_brightness(pct);
            if (err != ESP_OK) return make_error_reply(cmd, esp_err_to_name(err));
            face_app_set_day_brightness(pct);
        }
        snprintf(extra, sizeof(extra), "\"percent\":%d", pct);
        return make_simple_ok(cmd, extra);
    }

    case FACE_CMD_SCREEN: {
        if (cmd->has_percent) {
            int pct = cmd->percent;
            if (pct < 5) pct = 5;
            if (pct > 100) pct = 100;
            face_app_set_day_brightness(pct);
            if (!face_app_is_sleeping()) (void)display_brightness(pct);
        }
        if (cmd->has_timeout_s) {
            face_app_set_screen_timeout(cmd->timeout_s, true);
        }
        if (cmd->has_enabled) {
            face_app_set_sound_pref(cmd->enabled, true);
        }
        if (cmd->has_hud) {
            face_app_set_hud_open(cmd->hud_open);
        }
        if (cmd->has_sleep) {
            if (cmd->sleep_now) face_app_sleep();
            else face_app_wake();
        }
        face_app_stats_t st;
        face_app_get_stats(&st);
        snprintf(extra, sizeof(extra),
                 "\"brightness\":%d,\"volume\":%d,\"sound\":%s,\"timeout_s\":%" PRIu32
                 ",\"sleeping\":%s,\"hud_open\":%s",
                 st.brightness, st.volume, st.sound_enabled ? "true" : "false",
                 st.timeout_s, st.sleeping ? "true" : "false", st.hud_open ? "true" : "false");
        return make_simple_ok(cmd, extra);
    }

    case FACE_CMD_MIRROR: {
        const bool target = cmd->has_enabled ? cmd->enabled : !face_app_is_mirror();
        const esp_err_t err = face_app_set_mirror(target);
        if (err != ESP_OK) {
            return make_error_reply(cmd, esp_err_to_name(err));
        }
        snprintf(extra, sizeof(extra), "\"mirror\":%s", face_app_is_mirror() ? "true" : "false");
        return make_simple_ok(cmd, extra);
    }

    case FACE_CMD_VISION: {
        if (cmd->has_enabled || cmd->has_eye_contact) {
            bool cur_en = false, cur_ec = false;
            face_app_get_vision(&cur_en, &cur_ec, NULL, NULL, NULL, NULL);
            const bool target = cmd->has_enabled ? cmd->enabled : cur_en;
            const esp_err_t err = face_app_set_vision(target, cmd->eye_contact, cmd->has_eye_contact);
            if (err != ESP_OK) {
                return make_error_reply(cmd, esp_err_to_name(err));
            }
        }
        bool en = false, ec = false, pres = false;
        float vx = 0.0f, vy = 0.0f, vc = 0.0f;
        face_app_get_vision(&en, &ec, &pres, &vx, &vy, &vc);
        camera_consumers_t cc;
        camera_get_consumers(&cc);
        uint32_t attn_count = 0;
        char last_attn[16] = { 0 }, esc_attn[32];
        camera_vision_get_attention_stats(&attn_count, last_attn, sizeof(last_attn));
        face_proto_json_escape(esc_attn, sizeof(esc_attn), last_attn);
        char vbuf[320];
        snprintf(vbuf, sizeof(vbuf),
                 "\"enabled\":%s,\"eye_contact\":%s,\"present\":%s,\"x\":%.3f,\"y\":%.3f"
                 ",\"confidence\":%.2f,\"attention_count\":%" PRIu32 ",\"last_attention\":\"%s\""
                 ",\"consumers\":{\"mirror\":%d,\"mjpeg\":%d,\"snapshot\":%d,\"vision\":%d}",
                 en ? "true" : "false", ec ? "true" : "false", pres ? "true" : "false",
                 vx, vy, vc, attn_count, esc_attn, cc.mirror, cc.mjpeg, cc.snapshot, cc.vision);
        return make_simple_ok(cmd, vbuf);
    }

    case FACE_CMD_VOICE: {
        net_voice_stats_t vs;
        net_voice_get_stats(&vs);
        snprintf(extra, sizeof(extra),
                 "\"active\":%s,\"port\":%d,\"ref\":%s,\"gen\":%u,\"rx_frames\":%u"
                 ",\"tx_frames\":%u,\"stale_dropped\":%u,\"underruns\":%u,\"overruns\":%u,\"barge_ins\":%u",
                 vs.active ? "true" : "false", vs.port, vs.ref_enabled ? "true" : "false",
                 (unsigned)vs.gen, (unsigned)vs.rx_frames, (unsigned)vs.tx_frames,
                 (unsigned)vs.stale_dropped, (unsigned)vs.underruns, (unsigned)vs.overruns,
                 (unsigned)vs.barge_ins);
        return make_simple_ok(cmd, extra);
    }

    case FACE_CMD_ACTIVITY: {
        bool applied = false;
        char pre[32] = { 0 };
        if (face_app_set_activity(cmd->source, cmd->state, cmd->text, cmd->priority,
                                  cmd->ttl_ms, &applied, pre, sizeof(pre)) != 0) {
            return make_error_reply(cmd, "unknown activity state");
        }
        char esc_pre[64], esc_src[64], esc_st[48];
        face_proto_json_escape(esc_pre, sizeof(esc_pre), pre);
        face_proto_json_escape(esc_src, sizeof(esc_src), cmd->source);
        face_proto_json_escape(esc_st, sizeof(esc_st), cmd->state);
        snprintf(extra, sizeof(extra),
                 "\"applied\":%s,\"source\":\"%s\",\"state\":\"%s\",\"priority\":%d,\"preempted_by\":\"%s\"",
                 applied ? "true" : "false", esc_src, esc_st, cmd->priority, esc_pre);
        return make_simple_ok(cmd, extra);
    }

    case FACE_CMD_PERFORM: {
        char pre[32] = { 0 };
        const bool ok = face_app_perform(cmd->source, cmd->priority, cmd->ttl_ms,
                                         cmd->face, cmd->anim, cmd->has_xy, cmd->x, cmd->y,
                                         cmd->text, pre, sizeof(pre));
        if (!ok && pre[0] == '\0') {
            return make_error_reply(cmd, "invalid expression or animation");
        }
        char esc_pre[64], esc_src[64];
        face_proto_json_escape(esc_pre, sizeof(esc_pre), pre);
        face_proto_json_escape(esc_src, sizeof(esc_src), cmd->source);
        snprintf(extra, sizeof(extra),
                 "\"applied\":%s,\"source\":\"%s\",\"priority\":%d,\"preempted_by\":\"%s\"",
                 ok ? "true" : "false", esc_src, cmd->priority, esc_pre);
        return make_simple_ok(cmd, extra);
    }

    case FACE_CMD_PERSONALITY: {
        if (cmd->profile[0] != '\0') {
            if (face_app_set_personality(cmd->profile) != 0) {
                return make_error_reply(cmd, "unknown profile (companion, playful, focused, zen, expressive)");
            }
        }
        char esc_p[48];
        face_proto_json_escape(esc_p, sizeof(esc_p), face_app_get_personality());
        snprintf(extra, sizeof(extra), "\"profile\":\"%s\"", esc_p);
        return make_simple_ok(cmd, extra);
    }

    case FACE_CMD_AGENTS:
        return handle_agents_cmd(cmd);

    case FACE_CMD_ETH: {
        net_info_t ni;
        net_get_info(&ni);
        snprintf(extra, sizeof(extra),
                 "\"started\":%s,\"link_up\":%s,\"connected\":%s,\"ip\":\"%s\",\"speed_mbps\":%d,\"full_duplex\":%s",
                 ni.eth_started ? "true" : "false", ni.eth_link_up ? "true" : "false",
                 ni.eth_connected ? "true" : "false", ni.eth_ip, ni.eth_speed_mbps,
                 ni.eth_full_duplex ? "true" : "false");
        return make_simple_ok(cmd, extra);
    }

    case FACE_CMD_CLOCK:
        return handle_clock_cmd(cmd);

    case FACE_CMD_POKE: {
        const int x = cmd->has_xy ? (int)cmd->x : display_width() / 2;
        const int y = cmd->has_xy ? (int)cmd->y : display_height() / 2;
        face_app_poke(x, y);
        snprintf(extra, sizeof(extra), "\"x\":%d,\"y\":%d,\"touches\":%d",
                 x, y, face_app_touch_count());
        return make_simple_ok(cmd, extra);
    }

    case FACE_CMD_OTA:
        return handle_ota(cmd);

    case FACE_CMD_SAY:
        return handle_say_cmd(cmd);

    case FACE_CMD_CLEAR_TEXT:
        face_app_clear_text();
        return make_simple_ok(cmd, NULL);

    case FACE_CMD_CLEAR_MEDIA:
        media_player_clear("cleared");
        return make_simple_ok(cmd, NULL);

    case FACE_CMD_MEDIA_STATE: {
        media_state_t ms;
        media_player_get_state(&ms);
        snprintf(extra, sizeof(extra),
                 "\"active\":%s,\"pip\":%s,\"kind\":\"%s\",\"width\":%d,\"height\":%d"
                 ",\"frames\":%d,\"frame_index\":%d,\"remaining_ms\":%" PRIu32
                 ",\"psram_bytes\":%u",
                 ms.active ? "true" : "false", ms.pip ? "true" : "false",
                 ms.kind, ms.width, ms.height,
                 ms.frame_count, ms.frame_index, ms.remaining_ms, (unsigned)ms.psram_bytes);
        return make_simple_ok(cmd, extra);
    }

    case FACE_CMD_PROMPT:
        return handle_prompt_cmd(cmd, line, len);

    case FACE_CMD_WIDGET:
        return handle_widget_cmd(cmd, line, len);

    case FACE_CMD_DISPLAY_STREAM:
        return handle_display_stream_cmd(cmd);

    case FACE_CMD_SD:
        return handle_sd_cmd(cmd);

    case FACE_CMD_RESTART:
        if (should_reboot != NULL) {
            *should_reboot = true;
        }
        return make_simple_ok(cmd, "\"rebooting\":true");

    default:
        return make_error_reply(cmd, "unsupported command");
    }
}

char *cmd_dispatch_json(const char *line, size_t len, bool *should_reboot)
{
    if (should_reboot != NULL) {
        *should_reboot = false;
    }
    /* Heap-allocate face_cmd_t (~1 KB) to keep console/TCP/HTTP stacks slim (C-1). */
    face_cmd_t *cmd = malloc(sizeof(*cmd));
    if (cmd == NULL) {
        return make_error_reply(NULL, "oom");
    }
    if (face_proto_parse(line, len, cmd) != 0) {
        char *err_reply = make_error_reply(cmd, cmd->error);
        free(cmd);
        return err_reply;
    }
    char *reply = dispatch_parsed_cmd(cmd, line, len, should_reboot);
    free(cmd);
    return reply;
}

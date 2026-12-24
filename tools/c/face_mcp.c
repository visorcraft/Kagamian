/*
 * face_mcp.c — Pure-C11 MCP stdio JSON-RPC 2.0 server for Kagamian (v1.5.0).
 *
 * Full parity with tools/face_mcp.py across all 39 MCP tools and all Codex
 * security/protocol audit hardenings (I-8, M28-H1, R2-M28-M1, M28-L2,
 * R2-M28-L2, R2-M28-M6, R2-M28-M7, M-22).
 *
 * Protocol: newline-delimited JSON-RPC 2.0 on stdin/stdout; logs ONLY on stderr.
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

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MCP_PROTOCOL_VERSION "2024-11-05"
#define MCP_SERVER_NAME      "kagamian"
#define MCP_SERVER_VERSION   "1.5.0"
#define MCP_MAX_LINE_BYTES   (8u * 1024u * 1024u)

#define FACE_DESC \
    "Expression name. Built-ins: neutral, happy, joy, surprised, thinking, curious, " \
    "confused, sad, crying, angry, sleepy, love, mischievous, unamused, starstruck " \
    "(aliases: excited, annoyed, shy, proud, worried, wink, shocked, bored), " \
    "or any custom expression defined by the active face pack."

typedef struct {
    const char *name;
    const char *description;
    const char *schema_json;
} mcp_tool_def_t;

/* Exact 39 MCP tools matching tools/face_mcp.py */
static const mcp_tool_def_t k_mcp_tools[] = {
    {
        "face_express",
        "Show a temporary or held facial expression on the Kagamian display.",
        "{\"type\":\"object\",\"properties\":{"
        "\"face\":{\"type\":\"string\",\"description\":\"" FACE_DESC "\"},"
        "\"intensity\":{\"type\":\"number\",\"minimum\":0,\"maximum\":1,\"default\":1.0},"
        "\"hold_ms\":{\"type\":\"integer\",\"minimum\":0,\"default\":0,\"description\":\"0 = stay until next command.\"},"
        "\"chime\":{\"type\":\"boolean\",\"default\":false,\"description\":\"Play expression chime (leave false unless user wants sound).\"}"
        "},\"required\":[\"face\"]}"
    },
    {
        "face_mood",
        "Set the baseline mood the face returns to after temporary reactions.",
        "{\"type\":\"object\",\"properties\":{"
        "\"face\":{\"type\":\"string\",\"description\":\"" FACE_DESC "\"}"
        "},\"required\":[\"face\"]}"
    },
    {
        "face_look",
        "Point the eyes toward normalized coordinates (-1..1 for both x and y).",
        "{\"type\":\"object\",\"properties\":{"
        "\"x\":{\"type\":\"number\",\"minimum\":-1,\"maximum\":1},"
        "\"y\":{\"type\":\"number\",\"minimum\":-1,\"maximum\":1}"
        "},\"required\":[\"x\",\"y\"]}"
    },
    {
        "face_talk",
        "Animate mouth talking openness (0 = closed, 1 = wide).",
        "{\"type\":\"object\",\"properties\":{"
        "\"level\":{\"type\":\"number\",\"minimum\":0,\"maximum\":1}"
        "},\"required\":[\"level\"]}"
    },
    {
        "face_blink",
        "Trigger an immediate natural blink.",
        "{\"type\":\"object\",\"properties\":{}}"
    },
    {
        "face_state",
        "Get live status: mood, expression, FPS, Wi-Fi, free RAM, touches, OTA partition, and sound flag.",
        "{\"type\":\"object\",\"properties\":{}}"
    },
    {
        "face_snapshot",
        "Capture a JPEG photo from the board's OV02C10 camera and return it as an image.",
        "{\"type\":\"object\",\"properties\":{"
        "\"save_path\":{\"type\":\"string\",\"description\":\"Optional path to save the JPEG file.\"},"
        "\"overwrite\":{\"type\":\"boolean\",\"default\":false,\"description\":\"Allow overwriting an existing file at save_path.\"}"
        "}}"
    },
    {
        "face_screenshot",
        "Capture a JPEG screenshot of the current 1024x600 face display and return it as an image.",
        "{\"type\":\"object\",\"properties\":{"
        "\"save_path\":{\"type\":\"string\",\"description\":\"Optional path to save the JPEG file.\"},"
        "\"overwrite\":{\"type\":\"boolean\",\"default\":false,\"description\":\"Allow overwriting an existing file at save_path.\"}"
        "}}"
    },
    {
        "face_listen",
        "Record mono 16-bit 44.1 kHz audio from the board's microphone and save to WAV.",
        "{\"type\":\"object\",\"properties\":{"
        "\"duration_ms\":{\"type\":\"integer\",\"minimum\":50,\"maximum\":3000,\"default\":500},"
        "\"save_path\":{\"type\":\"string\",\"description\":\"Optional path to save the WAV file (defaults to a unique timestamped file in the private capture directory).\"},"
        "\"overwrite\":{\"type\":\"boolean\",\"default\":false,\"description\":\"Allow overwriting an existing file at save_path.\"}"
        "}}"
    },
    {
        "face_sound",
        "Query or control speaker output (status, on, off, chime, tone, volume, play).",
        "{\"type\":\"object\",\"properties\":{"
        "\"action\":{\"type\":\"string\",\"enum\":[\"status\",\"on\",\"off\",\"chime\",\"tone\",\"volume\",\"play\"]},"
        "\"face\":{\"type\":\"string\",\"description\":\"" FACE_DESC "\"},"
        "\"hz\":{\"type\":\"integer\",\"default\":440},"
        "\"ms\":{\"type\":\"integer\",\"default\":300},"
        "\"percent\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":100},"
        "\"path\":{\"type\":\"string\",\"description\":\"Local WAV file path for action=play.\"}"
        "},\"required\":[\"action\"]}"
    },
    {
        "face_say",
        "Show a temporary speech bubble, caption banner, or toast message on the face display.",
        "{\"type\":\"object\",\"properties\":{"
        "\"text\":{\"type\":\"string\",\"description\":\"Message to display (wraps up to 4 lines).\"},"
        "\"ms\":{\"type\":\"integer\",\"minimum\":400,\"maximum\":60000,\"default\":5000},"
        "\"style\":{\"type\":\"string\",\"enum\":[\"bubble\",\"banner\",\"toast\"],\"default\":\"bubble\"},"
        "\"face\":{\"type\":\"string\",\"description\":\"Optional expression to show with the text. " FACE_DESC "\"},"
        "\"talk\":{\"type\":\"boolean\",\"default\":true,\"description\":\"Animate mouth gently while speaking.\"}"
        "},\"required\":[\"text\"]}"
    },
    {
        "face_show_media",
        "Stream an ephemeral image, GIF, WebP, or short video (local path or http URL) to the screen. Frees PSRAM automatically after ms or on tap.",
        "{\"type\":\"object\",\"properties\":{"
        "\"source\":{\"type\":\"string\",\"description\":\"Local file path or http(s) URL.\"},"
        "\"ms\":{\"type\":\"integer\",\"minimum\":250,\"maximum\":120000,\"default\":5000},"
        "\"caption\":{\"type\":\"string\",\"default\":\"\"},"
        "\"after_face\":{\"type\":\"string\",\"description\":\"" FACE_DESC "\"},"
        "\"after_say\":{\"type\":\"string\",\"default\":\"\"},"
        "\"after_ms\":{\"type\":\"integer\",\"default\":3500},"
        "\"raw\":{\"type\":\"boolean\",\"default\":false,\"description\":\"Send raw GIF/JPEG without VCAF packing.\"},"
        "\"pip\":{\"type\":\"boolean\",\"default\":false,\"description\":\"Display in Picture-in-Picture left viewport alongside the animated face.\"}"
        "},\"required\":[\"source\"]}"
    },
    {
        "face_clear",
        "Immediately dismiss active ephemeral media and/or speech bubble text.",
        "{\"type\":\"object\",\"properties\":{"
        "\"target\":{\"type\":\"string\",\"enum\":[\"all\",\"media\",\"text\"],\"default\":\"all\"}"
        "}}"
    },
    {
        "face_wait_touch",
        "Wait for the user to tap or hold the touchscreen and return {event, x, y, count, zone, ms} (supports touch, touch_hold, touch_up).",
        "{\"type\":\"object\",\"properties\":{"
        "\"timeout_s\":{\"type\":\"number\",\"minimum\":1,\"maximum\":120,\"default\":15},"
        "\"event\":{\"type\":\"string\",\"enum\":[\"any\",\"touch\",\"touch_hold\",\"touch_up\"],\"default\":\"any\"}"
        "}}"
    },
    {
        "face_sd",
        "Manage the board's MicroSD card (/sdcard): status, mount, unmount, ls, save_snapshot, save_screenshot, delete, load_pack.",
        "{\"type\":\"object\",\"properties\":{"
        "\"action\":{\"type\":\"string\",\"enum\":[\"status\",\"mount\",\"unmount\",\"ls\",\"save_snapshot\",\"save_screenshot\",\"delete\",\"load_pack\"],\"default\":\"status\"},"
        "\"path\":{\"type\":\"string\",\"default\":\"\"}"
        "}}"
    },
    {
        "face_list_presets",
        "List all built-in customizable face presets in presets/*.json (classic, cyberbot, mochi-cat, retro-crt, kosmo-bot, slime-spirit, neon-fox) plus the board's currently active face pack and SPIFFS storage status.",
        "{\"type\":\"object\",\"properties\":{}}"
    },
    {
        "face_load_preset",
        "Load a built-in face preset onto the board, hot-swapping theme, custom expressions, and animations. Persists to SPIFFS single slot by default (replacing the default smiley to save space).",
        "{\"type\":\"object\",\"properties\":{"
        "\"name\":{\"type\":\"string\",\"description\":\"Preset id (e.g. classic, cyberbot, mochi-cat, retro-crt, kosmo-bot, slime-spirit, neon-fox).\"},"
        "\"persist\":{\"type\":\"boolean\",\"default\":true,\"description\":\"Save to /storage/active_pack.json across reboots.\"}"
        "},\"required\":[\"name\"]}"
    },
    {
        "face_load_custom_pack",
        "Hot-load a brand-new custom face pack JSON authored on the fly by the AI model (max 48 KB). "
        "Schema highlights (full guide in docs/11-custom-faces.md): "
        "{version:1, id, name, author, description, default_mood, "
        "theme:{bg_top,bg_bottom,glow_color,bg_fx(gradient|scanlines|grid|stars),"
        "head_shape(circle|squircle|cat|robot|blob|none),face_color,rim_color,feature_color,"
        "highlight_color,blush_color,mouth_fill_color,tongue_color,accent_color,"
        "bubble_bg,bubble_border,bubble_fg,eye_style(round|led|anime|pixel|cat),"
        "mouth_style(classic|cat|wave|pixel|minimal),brow_style(classic|thick|none),"
        "head_scale(0.65..1.15),eye_spacing,eye_y,eye_radius,brow_y,mouth_y,mouth_width,"
        "blush_x,blush_y,show_antenna,show_whiskers,show_ear_inner,show_nose,feature_glow},"
        "expressions:{NAME:{base,settle_ms,spring,params:{eye_open_l,eye_open_r,eye_squint,"
        "look_x,look_y,eye_scale,brow_lift_l,brow_lift_r,brow_tilt_l,brow_tilt_r,mouth_smile,"
        "mouth_open,mouth_wide,blush,offset_x,offset_y,tilt,mark,mark_alpha,glow}}},"
        "animations:{NAME:{loops,steps:[{expr,hold_ms,settle_ms,spring,intensity,look:[x,y],talk,blink,params}]}}}. "
        "All colors are '#RRGGBB'. Persists in single SPIFFS slot by default.",
        "{\"type\":\"object\",\"properties\":{"
        "\"pack\":{\"type\":[\"object\",\"string\"],\"description\":\"Face pack JSON object or raw JSON string (<= 48 KB).\"},"
        "\"persist\":{\"type\":\"boolean\",\"default\":true,\"description\":\"Save to /storage/active_pack.json across reboots.\"}"
        "},\"required\":[\"pack\"]}"
    },
    {
        "face_animate",
        "Play, stop, or list keyframe animations on the active face pack.",
        "{\"type\":\"object\",\"properties\":{"
        "\"action\":{\"type\":\"string\",\"enum\":[\"play\",\"stop\",\"list\"],\"default\":\"play\"},"
        "\"name\":{\"type\":\"string\",\"description\":\"Animation name (e.g. celebrate, gasp, nod, shake, wink, jam, scan, sleepy_nod, or pack-defined).\"},"
        "\"loops\":{\"type\":\"integer\",\"minimum\":-1,\"maximum\":100,\"default\":-1,\"description\":\"-1 = animation default, 0 = loop forever.\"}"
        "}}"
    },
    {
        "face_speak",
        "Speak to the user with themed speech bubble, expression, and amplitude lip-synced audio (from local wav_path or laptop espeak-ng TTS; set silent=true for visual-only).",
        "{\"type\":\"object\",\"properties\":{"
        "\"text\":{\"type\":\"string\",\"default\":\"\"},"
        "\"wav_path\":{\"type\":\"string\",\"default\":\"\"},"
        "\"face\":{\"type\":\"string\",\"description\":\"" FACE_DESC "\"},"
        "\"style\":{\"type\":\"string\",\"enum\":[\"bubble\",\"banner\",\"toast\"],\"default\":\"bubble\"},"
        "\"ms\":{\"type\":\"integer\",\"minimum\":400,\"maximum\":60000,\"default\":5000},"
        "\"silent\":{\"type\":\"boolean\",\"default\":false}"
        "}}"
    },
    {
        "face_clock",
        "Inspect or configure the board's SNTP/RTC clock, timezone (POSIX TZ e.g. 'ICT-7' or 'UTC0'), subtle clock overlay toast, and night-dim brightness schedule.",
        "{\"type\":\"object\",\"properties\":{"
        "\"tz\":{\"type\":\"string\"},"
        "\"overlay\":{\"type\":\"boolean\"},"
        "\"night_enabled\":{\"type\":\"boolean\"},"
        "\"night_start\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":23},"
        "\"night_end\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":23},"
        "\"night_brightness\":{\"type\":\"integer\",\"minimum\":5,\"maximum\":100}"
        "}}"
    },
    {
        "face_power",
        "Inspect or update persistent screen/audio settings: brightness (5..100), volume (0..100), automatic expression sound, screen auto-timeout in seconds (0=off, default 300=5m), sleep/wake, and on-screen Quick Controls HUD.",
        "{\"type\":\"object\",\"properties\":{"
        "\"brightness\":{\"type\":\"integer\",\"minimum\":5,\"maximum\":100},"
        "\"volume\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":100},"
        "\"sound\":{\"type\":\"boolean\"},"
        "\"timeout_s\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":86400},"
        "\"sleep\":{\"type\":\"boolean\"},"
        "\"wake\":{\"type\":\"boolean\"},"
        "\"hud\":{\"type\":\"boolean\"}"
        "}}"
    },
    {
        "face_mirror",
        "Start, stop, or toggle on-device live camera mirror mode (OV02C10 preview on the 7\" display; tap anywhere on screen to exit).",
        "{\"type\":\"object\",\"properties\":{"
        "\"enabled\":{\"type\":\"boolean\",\"description\":\"true to start mirror, false to stop; omit to toggle.\"}"
        "}}"
    },
    {
        "face_vision",
        "Enable/disable anonymous on-device presence & eye-contact tracking on the shared camera hub, or inspect presence and camera consumer counts.",
        "{\"type\":\"object\",\"properties\":{"
        "\"enabled\":{\"type\":\"boolean\",\"description\":\"true to start vision, false to stop; omit to query status.\"},"
        "\"eye_contact\":{\"type\":\"boolean\",\"description\":\"true to track detected viewer with eyes (default true).\"}"
        "}}"
    },
    {
        "face_voice_status",
        "Inspect the full-duplex binary WebSocket voice server (:82/ws/voice) status, generation counter, reference flag, and frame stats.",
        "{\"type\":\"object\",\"properties\":{}}"
    },
    {
        "face_activity",
        "Publish a semantic agent activity lease (idle, listening, thinking, working, speaking, waiting, success, warning, error, sleeping) with priority arbitration and TTL expiry.",
        "{\"type\":\"object\",\"properties\":{"
        "\"state\":{\"type\":\"string\",\"description\":\"Activity state name.\"},"
        "\"source\":{\"type\":\"string\",\"description\":\"Agent source id (e.g. opencode, mcp, voice).\"},"
        "\"priority\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":100},"
        "\"ttl_ms\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":3600000},"
        "\"detail\":{\"type\":\"string\",\"description\":\"Optional short toast caption.\"}"
        "},\"required\":[\"state\"]}"
    },
    {
        "face_perform",
        "Request an arbitrated one-shot performance (expression, animation, look target, and optional caption) under a source priority lease.",
        "{\"type\":\"object\",\"properties\":{"
        "\"source\":{\"type\":\"string\"},"
        "\"priority\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":100},"
        "\"ttl_ms\":{\"type\":\"integer\",\"minimum\":500,\"maximum\":60000},"
        "\"face\":{\"type\":\"string\"},"
        "\"anim\":{\"type\":\"string\"},"
        "\"look\":{\"type\":\"array\",\"items\":{\"type\":\"number\"},\"minItems\":2,\"maxItems\":2},"
        "\"detail\":{\"type\":\"string\"}"
        "}}"
    },
    {
        "face_personality",
        "Get or set the behavioral personality profile (companion, playful, focused, zen, expressive), persisted in NVS.",
        "{\"type\":\"object\",\"properties\":{"
        "\"profile\":{\"type\":\"string\",\"enum\":[\"companion\",\"playful\",\"focused\",\"zen\",\"expressive\"]}"
        "}}"
    },
    {
        "face_prompt",
        "Display an interactive touch prompt card with 2-4 tappable buttons (or check status / clear). Set wait=true to listen before posting and return the tapped button ID.",
        "{\"type\":\"object\",\"properties\":{"
        "\"action\":{\"type\":\"string\",\"enum\":[\"show\",\"status\",\"clear\"],\"default\":\"show\"},"
        "\"title\":{\"type\":\"string\",\"description\":\"Card title (required when action=show).\"},"
        "\"body\":{\"type\":\"string\",\"default\":\"\",\"description\":\"Optional wrapped prompt body text.\"},"
        "\"buttons\":{\"type\":\"array\",\"minItems\":1,\"maxItems\":4,\"description\":\"1-4 tappable buttons (defaults to OK / Cancel).\",\"items\":{"
        "\"type\":\"object\",\"properties\":{"
        "\"id\":{\"type\":\"string\"},"
        "\"label\":{\"type\":\"string\"},"
        "\"style\":{\"type\":\"string\",\"enum\":[\"primary\",\"success\",\"danger\",\"neutral\"],\"default\":\"neutral\"}"
        "},\"required\":[\"id\",\"label\"]}},"
        "\"prompt_id\":{\"type\":\"string\",\"default\":\"\",\"description\":\"Optional prompt correlation ID.\"},"
        "\"timeout_ms\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":300000,\"default\":30000},"
        "\"wait\":{\"type\":\"boolean\",\"default\":false,\"description\":\"Wait for user tap and return the tapped button ID.\"}"
        "}}"
    },
    {
        "face_widget",
        "Display, inspect, or clear a native dark-glass progress, checklist, or metrics widget card on the display without obscuring the face's eyes.",
        "{\"type\":\"object\",\"properties\":{"
        "\"action\":{\"type\":\"string\",\"enum\":[\"show\",\"status\",\"clear\"],\"default\":\"show\"},"
        "\"kind\":{\"type\":\"string\",\"enum\":[\"progress\",\"checklist\",\"metrics\"],\"default\":\"progress\"},"
        "\"title\":{\"type\":\"string\",\"description\":\"Widget title (required when action=show).\"},"
        "\"subtitle\":{\"type\":\"string\",\"default\":\"\"},"
        "\"value\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":100,\"default\":0,\"description\":\"Progress percentage (0..100) for kind=progress.\"},"
        "\"items\":{\"type\":\"array\",\"maxItems\":6,\"items\":{\"type\":\"object\",\"properties\":{"
        "\"label\":{\"type\":\"string\"},"
        "\"value\":{\"type\":\"string\",\"default\":\"\"},"
        "\"status\":{\"type\":[\"string\",\"integer\"],\"description\":\"pending|active|done|failed or 0..3\"}"
        "},\"required\":[\"label\"]}},"
        "\"ttl_ms\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":3600000,\"default\":30000}"
        "}}"
    },
    {
        "face_display_stream",
        "Inspect live inbound display stream (:83/ws/display) status, or stream a short animated demo, image, or GIF live in fullscreen (1024x600) or PiP (656x540) mode.",
        "{\"type\":\"object\",\"properties\":{"
        "\"action\":{\"type\":\"string\",\"enum\":[\"status\",\"demo\",\"image\"],\"default\":\"status\"},"
        "\"source\":{\"type\":\"string\",\"description\":\"Local image/GIF path or http(s) URL (required when action=image).\"},"
        "\"pip\":{\"type\":\"boolean\",\"default\":false,\"description\":\"Stream into PiP left viewport (656x540) beside live face.\"},"
        "\"caption\":{\"type\":\"string\",\"default\":\"\"},"
        "\"dismiss_on_touch\":{\"type\":\"boolean\",\"default\":true},"
        "\"fps\":{\"type\":\"number\",\"minimum\":1,\"maximum\":30,\"default\":10},"
        "\"seconds\":{\"type\":\"number\",\"minimum\":0.5,\"maximum\":30,\"default\":5},"
        "\"quality\":{\"type\":\"integer\",\"minimum\":20,\"maximum\":95,\"default\":72}"
        "}}"
    },
    {
        "face_mind",
        "Display, patch, inspect, clear, or wait for taps on the Glass Mind thought-graph or Swarm Terrarium (/api/mind).",
        "{\"type\":\"object\",\"properties\":{"
        "\"action\":{\"type\":\"string\",\"enum\":[\"show\",\"patch\",\"status\",\"clear\",\"wait\"],\"default\":\"show\"},"
        "\"mode\":{\"type\":\"string\",\"enum\":[\"mind\",\"swarm\"],\"default\":\"mind\"},"
        "\"title\":{\"type\":\"string\"},"
        "\"nodes\":{\"type\":\"array\",\"maxItems\":24,\"description\":\"Graph nodes ({id, label, subtitle, kind, state, x, y, color, energy, pinned}).\",\"items\":{\"type\":\"object\"}},"
        "\"edges\":{\"type\":\"array\",\"maxItems\":40,\"description\":\"Directed edges ({from, to, kind, label}).\",\"items\":{\"type\":\"object\"}},"
        "\"packets\":{\"type\":\"array\",\"maxItems\":12,\"description\":\"Live flying message packets ({from, to, color, label}).\",\"items\":{\"type\":\"object\"}},"
        "\"node\":{\"type\":\"string\",\"description\":\"Optional node id filter when action=wait.\"},"
        "\"actions\":{\"type\":\"array\",\"items\":{\"type\":\"string\",\"enum\":[\"tap\",\"pin\",\"dismiss\",\"exit\"]},\"description\":\"Optional mind_tap action filter when action=wait.\"},"
        "\"timeout_s\":{\"type\":\"number\",\"minimum\":1,\"maximum\":120,\"default\":30}"
        "}}"
    },
    {
        "face_canvas",
        "Control the Shared Tactile Canvas (/api/canvas): draw/annotate mode, animated AI strokes, spatial callouts, export user strokes, clear, or wait for canvas_send.",
        "{\"type\":\"object\",\"properties\":{"
        "\"action\":{\"type\":\"string\",\"enum\":[\"show\",\"status\",\"clear\",\"export\",\"wait\"],\"default\":\"show\"},"
        "\"mode\":{\"type\":\"string\",\"enum\":[\"draw\",\"annotate\"]},"
        "\"title\":{\"type\":\"string\"},"
        "\"clear_user\":{\"type\":\"boolean\"},"
        "\"clear_ai\":{\"type\":\"boolean\"},"
        "\"ai_strokes\":{\"type\":\"array\",\"maxItems\":32,\"description\":\"Animated AI strokes ({color, width, animate, points: [[x,y], ...]}).\",\"items\":{\"type\":\"object\"}},"
        "\"callouts\":{\"type\":\"array\",\"maxItems\":16,\"description\":\"Spatial callouts ({kind: arrow|box|circle|pin, x, y, tx, ty, w, h, color, label}).\",\"items\":{\"type\":\"object\"}},"
        "\"timeout_s\":{\"type\":\"number\",\"minimum\":1,\"maximum\":120,\"default\":60}"
        "}}"
    },
    {
        "face_desk_look",
        "Trigger Desk Vision Annotation (/api/desk/look) so the user can mark a frozen desk photo. Set wait=true (or capture=true) to capture composited screenshot + user strokes JSON and return the image.",
        "{\"type\":\"object\",\"properties\":{"
        "\"title\":{\"type\":\"string\",\"default\":\"Desk Look\"},"
        "\"prompt\":{\"type\":\"string\",\"default\":\"\"},"
        "\"wait\":{\"type\":\"boolean\",\"default\":false,\"description\":\"Open event listener before triggering and wait for canvas_send, then capture screenshot + strokes.\"},"
        "\"capture\":{\"type\":\"boolean\",\"default\":false,\"description\":\"Capture composited screenshot + canvas export immediately after triggering (implied when wait=true).\"},"
        "\"timeout_s\":{\"type\":\"number\",\"minimum\":1,\"maximum\":120,\"default\":60},"
        "\"save_path\":{\"type\":\"string\",\"description\":\"Optional path inside private capture dir or tempdir to save the JPEG screenshot.\"},"
        "\"overwrite\":{\"type\":\"boolean\",\"default\":false}"
        "}}"
    },
    {
        "face_synth",
        "Play procedural R2-D2/WALL-E audio motifs, ambient soundscapes, or custom note sequences via /api/synth, inspect status, or stop playback.",
        "{\"type\":\"object\",\"properties\":{"
        "\"action\":{\"type\":\"string\",\"enum\":[\"play\",\"status\",\"stop\"],\"default\":\"play\"},"
        "\"motif\":{\"type\":\"string\",\"enum\":[\"curious\",\"eureka\",\"success\",\"fail\",\"thinking\",\"greeting\",\"warning\",\"celebrate\",\"listening\",\"sleepy\"]},"
        "\"ambient\":{\"type\":\"string\",\"enum\":[\"none\",\"rain\",\"lofi_hum\",\"hearth\"]},"
        "\"duration_ms\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":3600000},"
        "\"notes\":{\"type\":\"array\",\"maxItems\":24,\"description\":\"Custom synth notes (max 24; {wave, freq, freq_end, ms, amp, delay_ms, attack_ms, release_ms, fm_ratio, fm_index, chord_mode}).\",\"items\":{\"type\":\"object\",\"properties\":{"
        "\"wave\":{\"type\":\"string\",\"enum\":[\"sine\",\"tri\",\"triangle\",\"fm\",\"marimba\",\"chord\",\"noise\"]},"
        "\"freq\":{\"type\":\"number\",\"minimum\":0,\"maximum\":20000},"
        "\"freq_end\":{\"type\":\"number\",\"minimum\":0,\"maximum\":20000},"
        "\"ms\":{\"type\":\"integer\",\"minimum\":10,\"maximum\":10000},"
        "\"amp\":{\"type\":\"number\",\"minimum\":0,\"maximum\":1},"
        "\"delay_ms\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":10000},"
        "\"attack_ms\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":5000},"
        "\"release_ms\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":5000},"
        "\"fm_ratio\":{\"type\":\"number\",\"minimum\":0,\"maximum\":8},"
        "\"fm_index\":{\"type\":\"number\",\"minimum\":0,\"maximum\":6},"
        "\"chord_mode\":{\"oneOf\":[{\"type\":\"string\",\"enum\":[\"maj9\",\"maj\",\"min7\",\"sus2\"]},{\"type\":\"integer\",\"minimum\":0,\"maximum\":3}],\"description\":\"Chord voicing for wave='chord' (maj9|maj|min7|sus2 or 0..3).\"}"
        "}}}"
        "}}"
    },
    {
        "face_sense",
        "Inspect or configure Living Room Sense (/api/sense): room light sync, acoustic cue detection, palm/nod gestures, and auto-pause on palm.",
        "{\"type\":\"object\",\"properties\":{"
        "\"room_sync\":{\"type\":\"boolean\"},"
        "\"acoustic\":{\"type\":\"boolean\"},"
        "\"gestures\":{\"type\":\"boolean\"},"
        "\"auto_pause_on_palm\":{\"type\":\"boolean\"}"
        "}}"
    },
    {
        "face_world",
        "Inspect or configure the Living Desk World procedural idle diorama (/api/world): active flag, idle_mode (sleep|world), and scene (bangkok|garden|cosmos).",
        "{\"type\":\"object\",\"properties\":{"
        "\"active\":{\"type\":\"boolean\"},"
        "\"idle_mode\":{\"type\":\"string\",\"enum\":[\"sleep\",\"world\"]},"
        "\"scene\":{\"type\":\"string\",\"enum\":[\"bangkok\",\"garden\",\"cosmos\"]}"
        "}}"
    },
    {
        "face_scrapbook",
        "Manage the Physical Scrapbook memory wall (/api/scrapbook): list cards, pin screen/camera photo, show on Polaroid carousel, clear viewer, delete card(s), or download JPEG.",
        "{\"type\":\"object\",\"properties\":{"
        "\"action\":{\"type\":\"string\",\"enum\":[\"list\",\"pin\",\"show\",\"clear\",\"delete\",\"download\"],\"default\":\"list\"},"
        "\"title\":{\"type\":\"string\",\"default\":\"\"},"
        "\"note\":{\"type\":\"string\",\"default\":\"\"},"
        "\"source\":{\"type\":\"string\",\"enum\":[\"screen\",\"camera\"],\"default\":\"screen\"},"
        "\"mood\":{\"type\":\"string\"},"
        "\"index\":{\"type\":\"integer\",\"minimum\":0},"
        "\"id\":{\"type\":\"string\",\"description\":\"Card ID for show, delete, or download.\"},"
        "\"all\":{\"type\":\"boolean\",\"default\":false,\"description\":\"Delete all cards when action=delete.\"},"
        "\"save_path\":{\"type\":\"string\",\"description\":\"Optional path inside private capture dir or tempdir when action=download.\"},"
        "\"overwrite\":{\"type\":\"boolean\",\"default\":false}"
        "}}"
    },
    {
        "face_hw",
        "Inspect or drive Opt-In Hardware Expansion (/api/hw): status, safe GPIO pin configuration, pan-tilt servo neck, WS2812 desk aura, and I2C environmental sensor.",
        "{\"type\":\"object\",\"properties\":{"
        "\"action\":{\"type\":\"string\",\"enum\":[\"status\",\"config\",\"servo\",\"aura\",\"env\"],\"default\":\"status\"},"
        "\"config\":{\"type\":\"object\",\"description\":\"Pin/enable configuration object for action=config.\"},"
        "\"pan_deg\":{\"type\":\"number\",\"minimum\":-60,\"maximum\":60},"
        "\"tilt_deg\":{\"type\":\"number\",\"minimum\":-30,\"maximum\":30},"
        "\"gesture\":{\"type\":\"string\",\"enum\":[\"center\",\"nod\",\"shake\",\"curious\",\"privacy_bow\"]},"
        "\"track_eyes\":{\"type\":\"boolean\"},"
        "\"mode\":{\"type\":\"string\",\"enum\":[\"off\",\"solid\",\"breathe\",\"pulse\",\"mood_sync\"]},"
        "\"color\":{\"type\":\"string\",\"description\":\"Hex color '#RRGGBB' for action=aura.\"},"
        "\"brightness\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":255},"
        "\"mood_sync\":{\"type\":\"boolean\"}"
        "}}"
    },
    {
        "face_ruview",
        "Inspect or control RuView Wi-Fi CSI human sensing (/api/ruview): live RF radar display, onboard ESP32-C6 CSI, UDP :5005 mesh nodes, presence, breathing/heart-rate estimates, and fall alerts.",
        "{\"type\":\"object\",\"properties\":{"
        "\"action\":{\"type\":\"string\",\"enum\":[\"status\",\"set\",\"recalibrate\"],\"default\":\"status\"},"
        "\"active\":{\"type\":\"boolean\",\"description\":\"Show/hide the 1024x600 RF Radar UI on screen.\"},"
        "\"sensing\":{\"type\":\"boolean\",\"description\":\"Enable/disable CSI acquisition and DSP.\"},"
        "\"c6_csi\":{\"type\":\"boolean\",\"description\":\"Use onboard ESP32-C6 CSI coprocessor.\"},"
        "\"udp\":{\"type\":\"boolean\",\"description\":\"Listen for external RuView UDP :5005 nodes.\"},"
        "\"hz\":{\"type\":\"integer\",\"minimum\":5,\"maximum\":25},"
        "\"promiscuous\":{\"type\":\"boolean\"},"
        "\"react_face\":{\"type\":\"boolean\"},"
        "\"view_3d\":{\"type\":\"boolean\",\"description\":\"Render 3D isometric holographic room & skeletons (true) or 2D radar (false).\"},"
        "\"recalibrate\":{\"type\":\"boolean\"}"
        "}}"
    },
    {
        "face_ruview_clear",
        "Dismiss the RuView Wi-Fi CSI radar overlay and optionally stop sensing to release PSRAM.",
        "{\"type\":\"object\",\"properties\":{"
        "\"stop_sensing\":{\"type\":\"boolean\",\"default\":true}"
        "}}"
    },
    {
        "face_launcher",
        "Open, close, inspect, page, or launch apps on the Kagamian OS launcher (/api/launcher).",
        "{\"type\":\"object\",\"properties\":{"
        "\"action\":{\"type\":\"string\",\"enum\":[\"status\",\"open\",\"close\",\"page\",\"status_msg\",\"launch\"],\"default\":\"status\"},"
        "\"page\":{\"type\":\"integer\",\"minimum\":0},"
        "\"status_msg\":{\"type\":\"string\"},"
        "\"id\":{\"type\":\"string\",\"description\":\"App id for action=launch.\"}"
        "}}"
    },
    {
        "face_launcher_app",
        "Register, update, remove, or heartbeat dynamic host apps on the Kagamian OS launcher (/api/launcher/apps).",
        "{\"type\":\"object\",\"properties\":{"
        "\"action\":{\"type\":\"string\",\"enum\":[\"register\",\"update\",\"remove\",\"heartbeat\"],\"default\":\"register\"},"
        "\"id\":{\"type\":\"string\"},"
        "\"label\":{\"type\":\"string\"},"
        "\"badge\":{\"type\":\"string\"},"
        "\"kind\":{\"type\":\"string\",\"enum\":[\"local\",\"host\",\"hybrid\"]},"
        "\"icon\":{\"type\":\"string\"},"
        "\"color\":{\"type\":\"string\",\"description\":\"Hex color '#RRGGBB'.\"},"
        "\"running\":{\"type\":\"boolean\"},"
        "\"host_name\":{\"type\":\"string\"}"
        "}}"
    },
};

static const size_t k_mcp_tool_count = sizeof(k_mcp_tools) / sizeof(k_mcp_tools[0]);

/* ---------- Global Server State ---------- */

static kag_client_t g_client;
static uint16_t     g_display_port = KAG_DEFAULT_DISPLAY_PORT;
static char         g_presets_dir[1024] = "presets";

/* ---------- Helpers ---------- */

static const char *env_first(const char *k1, const char *k2) {
    const char *v = getenv(k1);
    if (v && v[0]) return v;
    if (k2) {
        v = getenv(k2);
        if (v && v[0]) return v;
    }
    return NULL;
}

static bool dir_exists(const char *path) {
    struct stat st;
    return path && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static void find_presets_dir(char *out, size_t cap) {
    const char *env_dir = getenv("KAGAMIAN_PRESETS_DIR");
    if (env_dir && dir_exists(env_dir)) {
        size_t len = strlen(env_dir);
        if (len < cap) { memcpy(out, env_dir, len + 1); return; }
    }
    if (dir_exists("presets")) {
        snprintf(out, cap, "presets");
        return;
    }
    char exe[1024];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        exe[n] = '\0';
        char *slash = strrchr(exe, '/');
        if (slash) {
            *slash = '\0';
            static const char *rels[] = {
                "/../../presets",
                "/../../../presets",
                "/../presets",
                "/presets",
                NULL
            };
            for (int i = 0; rels[i]; i++) {
                char cand[1200];
                snprintf(cand, sizeof(cand), "%s%s", exe, rels[i]);
                if (dir_exists(cand)) {
                    size_t clen = strlen(cand);
                    if (clen < cap) {
                        memcpy(out, cand, clen + 1);
                        return;
                    }
                }
            }
        }
    }
    snprintf(out, cap, "presets");
}

static bool parse_int_strict(const char *s, int *out) {
    if (!s || !s[0] || !out) return false;
    errno = 0;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0' || v < INT_MIN || v > INT_MAX) return false;
    *out = (int)v;
    return true;
}

static bool parse_port_strict(const char *s, uint16_t *out) {
    int v = 0;
    if (!parse_int_strict(s, &v) || v < 1 || v > 65535) return false;
    *out = (uint16_t)v;
    return true;
}

static bool parse_double_strict(const char *s, double *out) {
    if (!s || !s[0] || !out) return false;
    errno = 0;
    char *end = NULL;
    double v = strtod(s, &end);
    if (errno != 0 || end == s || *end != '\0' || !isfinite(v)) return false;
    *out = v;
    return true;
}

/* P2-04: Bounded seconds-to-milliseconds conversion preventing float-to-int UB. */
static bool seconds_to_ms_bounded(double sec, double min_s, double max_s, int *out_ms) {
    if (!out_ms || !isfinite(sec) || sec < min_s || sec > max_s) return false;
    double ms_d = sec * 1000.0;
    if (!isfinite(ms_d) || ms_d < 0.0 || ms_d > (double)(INT_MAX / 2)) return false;
    *out_ms = (int)llround(ms_d);
    return true;
}

static int match_opt_val(const char *opt, int *idx, int argc, char **argv,
                         const char **val_out) {
    const char *arg = argv[*idx];
    size_t olen = strlen(opt);
    if (strcmp(arg, opt) == 0) {
        if (*idx + 1 >= argc) return -1;
        (*idx)++;
        *val_out = argv[*idx];
        return 1;
    }
    if (strncmp(arg, opt, olen) == 0 && arg[olen] == '=') {
        *val_out = arg + olen + 1;
        return 1;
    }
    return 0;
}

/* ---------- Strict MCP Argument Validators (M28-H1 / R2-M28-M1) ---------- */

static bool arg_strict_bool(const kag_json_t *args, const char *key,
                            bool default_val, bool *out, char *err, size_t err_cap) {
    kag_json_t *v = kag_json_get(args, key);
    if (!v) {
        *out = default_val;
        return true;
    }
    if (!kag_json_is_bool(v)) {
        snprintf(err, err_cap, "argument '%s' must be a boolean", key);
        return false;
    }
    *out = kag_json_as_bool(v, default_val);
    return true;
}

/* Returns -1 if absent, 0 if false, 1 if true. Fails if present and non-bool. */
static bool arg_strict_opt_bool(const kag_json_t *args, const char *key,
                                int *out_opt, char *err, size_t err_cap) {
    kag_json_t *v = kag_json_get(args, key);
    if (!v) {
        *out_opt = -1;
        return true;
    }
    if (!kag_json_is_bool(v)) {
        snprintf(err, err_cap, "argument '%s' must be a boolean", key);
        return false;
    }
    *out_opt = kag_json_as_bool(v, false) ? 1 : 0;
    return true;
}

static bool arg_req_str(const kag_json_t *args, const char *key,
                        const char **out, char *err, size_t err_cap) {
    kag_json_t *v = kag_json_get(args, key);
    if (!v || !kag_json_is_string(v)) {
        snprintf(err, err_cap, "argument '%s' must be a string", key);
        return false;
    }
    *out = kag_json_as_str(v, "");
    return true;
}

static bool arg_opt_str(const kag_json_t *args, const char *key,
                        const char *def, const char **out, char *err, size_t err_cap) {
    kag_json_t *v = kag_json_get(args, key);
    if (!v || kag_json_is_null(v)) {
        *out = def;
        return true;
    }
    if (!kag_json_is_string(v)) {
        snprintf(err, err_cap, "argument '%s' must be a string", key);
        return false;
    }
    *out = kag_json_as_str(v, def);
    return true;
}

static bool arg_req_num(const kag_json_t *args, const char *key,
                        double *out, char *err, size_t err_cap) {
    kag_json_t *v = kag_json_get(args, key);
    if (!v || !kag_json_is_number(v)) {
        snprintf(err, err_cap, "argument '%s' must be a number", key);
        return false;
    }
    double d = kag_json_as_num(v, 0.0);
    if (!isfinite(d)) {
        snprintf(err, err_cap, "argument '%s' must be finite", key);
        return false;
    }
    *out = d;
    return true;
}

static bool arg_opt_num(const kag_json_t *args, const char *key,
                        double def, double *out, bool *present_out,
                        char *err, size_t err_cap) {
    if (present_out) *present_out = false;
    kag_json_t *v = kag_json_get(args, key);
    if (!v || kag_json_is_null(v)) {
        *out = def;
        return true;
    }
    if (!kag_json_is_number(v)) {
        snprintf(err, err_cap, "argument '%s' must be a number", key);
        return false;
    }
    double d = kag_json_as_num(v, def);
    if (!isfinite(d)) {
        snprintf(err, err_cap, "argument '%s' must be finite", key);
        return false;
    }
    *out = d;
    if (present_out) *present_out = true;
    return true;
}

static bool arg_opt_int(const kag_json_t *args, const char *key,
                        int def, int *out, bool *present_out,
                        char *err, size_t err_cap) {
    if (present_out) *present_out = false;
    kag_json_t *v = kag_json_get(args, key);
    if (!v || kag_json_is_null(v)) {
        *out = def;
        return true;
    }
    if (!kag_json_is_int(v)) {
        snprintf(err, err_cap, "argument '%s' must be an integer", key);
        return false;
    }
    int64_t iv = kag_json_as_int(v, def);
    if (iv < INT_MIN || iv > INT_MAX) {
        snprintf(err, err_cap, "argument '%s' integer out of range", key);
        return false;
    }
    *out = (int)iv;
    if (present_out) *present_out = true;
    return true;
}

/* ---------- Confined 0700/0600 Output File Writer (R2-M28-M6 / M7) ---------- */

static int ensure_confined_subdirs(const char *confined_path, const char *cap_dir,
                                   bool *in_cap_root_out, char *err, size_t err_cap) {
    const char *slash = strrchr(confined_path, '/');
    if (!slash || slash == confined_path) {
        snprintf(err, err_cap, "invalid confined path");
        return -1;
    }
    size_t plen = (size_t)(slash - confined_path);
    char parent[PATH_MAX];
    if (plen >= sizeof(parent)) {
        snprintf(err, err_cap, "path too long");
        return -1;
    }
    memcpy(parent, confined_path, plen);
    parent[plen] = '\0';

    if (strcmp(parent, cap_dir) == 0) {
        *in_cap_root_out = true;
        return 0;
    }
    *in_cap_root_out = false;

    const char *td = getenv("TMPDIR");
    if (!td || td[0] != '/') td = "/tmp";
    size_t td_len = strlen(td);
    while (td_len > 1 && td[td_len - 1] == '/') td_len--;
    char tmp_root[PATH_MAX];
    if (td_len >= sizeof(tmp_root)) td_len = sizeof(tmp_root) - 1;
    memcpy(tmp_root, td, td_len);
    tmp_root[td_len] = '\0';

    const char *root = NULL;
    bool is_cap = false;
    size_t cap_len = strlen(cap_dir);
    if (strncmp(parent, cap_dir, cap_len) == 0 && parent[cap_len] == '/') {
        root = cap_dir;
        is_cap = true;
    } else if (strcmp(parent, tmp_root) == 0) {
        return 0;
    } else if (strncmp(parent, tmp_root, td_len) == 0 && parent[td_len] == '/') {
        root = tmp_root;
    } else {
        snprintf(err, err_cap, "save_path outside confined directories");
        return -1;
    }

    int flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
    if (is_cap) flags |= O_NOFOLLOW;
    int cur_fd = open(root, flags);
    if (cur_fd < 0) {
        snprintf(err, err_cap, "cannot open confined root %s: %s", root, strerror(errno));
        return -1;
    }

    uid_t uid = getuid();
    const char *rel = parent + strlen(root);
    while (*rel == '/') rel++;
    while (*rel) {
        const char *next = strchr(rel, '/');
        size_t slen = next ? (size_t)(next - rel) : strlen(rel);
        if (slen == 0 || slen >= NAME_MAX) {
            close(cur_fd);
            snprintf(err, err_cap, "invalid path segment");
            return -1;
        }
        char seg[NAME_MAX + 1];
        memcpy(seg, rel, slen);
        seg[slen] = '\0';
        if (mkdirat(cur_fd, seg, 0700) != 0 && errno != EEXIST) {
            int saved = errno;
            close(cur_fd);
            snprintf(err, err_cap, "mkdirat '%s' failed: %s", seg, strerror(saved));
            return -1;
        }
        int next_fd = openat(cur_fd, seg, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next_fd < 0) {
            int saved = errno;
            close(cur_fd);
            snprintf(err, err_cap, "refusing symlink/unsafe component '%s': %s", seg, strerror(saved));
            return -1;
        }
        close(cur_fd);
        cur_fd = next_fd;
        struct stat fst;
        if (fstat(cur_fd, &fst) != 0 || !S_ISDIR(fst.st_mode) || fst.st_uid != uid) {
            close(cur_fd);
            snprintf(err, err_cap, "unsafe parent directory component '%s'", seg);
            return -1;
        }
        if (!next) break;
        rel = next + 1;
        while (*rel == '/') rel++;
    }
    close(cur_fd);
    return 0;
}

static int mcp_write_confined_file(const char *confined_path, const uint8_t *data, size_t len,
                                   bool overwrite, char *err, size_t err_cap) {
    char cap_dir[PATH_MAX];
    if (kag_private_dir(NULL, "kagamian", cap_dir, sizeof(cap_dir)) != 0) {
        snprintf(err, err_cap, "failed to verify private capture directory: %s", strerror(errno));
        return -1;
    }
    bool in_cap_root = false;
    if (ensure_confined_subdirs(confined_path, cap_dir, &in_cap_root, err, err_cap) != 0) {
        return -1;
    }
    if (in_cap_root) {
        return kag_write_file_private(confined_path, data, len, overwrite, err, err_cap);
    }
    return kag_write_file_atomic(confined_path, data, len, overwrite, err, err_cap);
}

/* ---------- MCP Result Builders ---------- */

static kag_json_t *mcp_text_result(const kag_json_t *obj, bool is_error) {
    char *txt = kag_json_stringify_pretty(obj, 2);
    kag_json_t *res = kag_json_object();
    kag_json_t *content = kag_json_array();
    kag_json_t *blk = kag_json_object();
    kag_json_obj_set_str(blk, "type", "text");
    kag_json_obj_set_str(blk, "text", txt ? txt : "{}");
    free(txt);
    kag_json_arr_push(content, blk);
    kag_json_obj_set(res, "content", content);
    kag_json_obj_set_bool(res, "isError", is_error);
    return res;
}

static kag_json_t *mcp_err_result(const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    kag_json_t *obj = kag_json_object();
    kag_json_obj_set_bool(obj, "ok", false);
    kag_json_obj_set_str(obj, "error", msg);
    kag_json_t *res = mcp_text_result(obj, true);
    kag_json_free(obj);
    return res;
}

static kag_json_t *mcp_reply_result(kag_json_t *reply, const char *err) {
    if (!reply) {
        return mcp_err_result("%s", (err && err[0]) ? err : "request failed");
    }
    bool is_err = !kag_json_get_bool(reply, "ok", false);
    kag_json_t *out = mcp_text_result(reply, is_err);
    kag_json_free(reply);
    return out;
}

static kag_json_t *mcp_image_result(const kag_json_t *summary, bool pretty_summary,
                                    const uint8_t *jpeg, size_t jpeg_len) {
    char *txt = pretty_summary ? kag_json_stringify_pretty(summary, 2)
                               : kag_json_stringify(summary);
    char *b64 = kag_b64_encode(jpeg, jpeg_len, NULL);
    if (!b64) {
        free(txt);
        return mcp_err_result("out of memory encoding JPEG base64");
    }

    kag_json_t *res = kag_json_object();
    kag_json_t *content = kag_json_array();

    kag_json_t *t = kag_json_object();
    kag_json_obj_set_str(t, "type", "text");
    kag_json_obj_set_str(t, "text", txt ? txt : "{}");
    free(txt);
    kag_json_arr_push(content, t);

    kag_json_t *im = kag_json_object();
    kag_json_obj_set_str(im, "type", "image");
    kag_json_obj_set_str(im, "data", b64);
    kag_json_obj_set_str(im, "mimeType", "image/jpeg");
    free(b64);
    kag_json_arr_push(content, im);

    kag_json_obj_set(res, "content", content);
    kag_json_obj_set_bool(res, "isError", false);
    return res;
}

/* ---------- Live Display Streamer Helper for face_display_stream ---------- */

static uint16_t rd_u16_le(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd_u32_le(const uint8_t *p) {
    return ((uint32_t)p[0]) | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool poll_ws_dismissed(kag_ws_t *ws) {
    if (!ws || !ws->connected || ws->fd < 0) return true;
    while (true) {
        if (!kag_ws_has_buffered(ws)) {
            struct pollfd pf;
            pf.fd = ws->fd;
            pf.events = POLLIN;
            int pr = poll(&pf, 1, 0);
            if (pr <= 0) return false;
        }
        uint8_t op = 0;
        uint8_t *payload = NULL;
        size_t plen = 0;
        int rc = kag_ws_recv_frame(ws, &op, &payload, &plen, 100);
        if (rc == KAG_NET_TIMEOUT) return false;
        if (rc != KAG_NET_OK) return true;
        bool dismissed = false;
        if (op == KAG_WS_OP_TEXT && payload) {
            kag_json_t *obj = kag_json_parse((const char *)payload, plen, NULL);
            if (obj && strcmp(kag_json_get_str(obj, "type", ""), "dismissed") == 0) {
                dismissed = true;
            }
            kag_json_free(obj);
        }
        free(payload);
        if (dismissed) return true;
    }
}

static kag_json_t *mcp_stream_to_display(const char *mode, const char *source,
                                         bool pip, const char *caption,
                                         bool dismiss_on_touch, double fps,
                                         double seconds, int quality,
                                         char *err, size_t err_cap) {
    if (fps < 1.0) fps = 1.0;
    if (fps > 30.0) fps = 30.0;
    if (seconds < 0.5) seconds = 0.5;
    if (seconds > 30.0) seconds = 30.0;
    if (quality < 20) quality = 20;
    if (quality > 95) quality = 95;

    int tw = pip ? 656 : 1024;
    int th = pip ? 540 : 600;
    int dt_ms = (int)llround(1000.0 / fps);
    if (dt_ms < 10) dt_ms = 10;

    uint8_t *media_blob = NULL;
    size_t media_len = 0;
    size_t vcaf_frames = 0;
    bool is_vcaf = false;

    if (strcmp(mode, "image") == 0) {
        if (!source || !source[0]) {
            snprintf(err, err_cap, "source is required for action=image");
            return NULL;
        }
        if (kag_pack_media_to_vcaf(source, tw, th, 48, (int)llround(fps), quality,
                                   &media_blob, &media_len, err, err_cap) != 0) {
            return NULL;
        }
        if (media_len >= KAG_VCAF_HDR_SIZE && memcmp(media_blob, "VCAF", 4) == 0) {
            uint16_t nf = rd_u16_le(media_blob + 8);
            if (nf > 0 && media_len >= KAG_VCAF_HDR_SIZE + (size_t)nf * KAG_VCAF_ENTRY_SIZE) {
                is_vcaf = true;
                vcaf_frames = nf;
            }
        }
    }

    kag_ws_t ws;
    if (kag_ws_connect(&ws, g_client.host, g_display_port, "/ws/display",
                       g_client.token, g_client.timeout_ms, err, err_cap) != KAG_NET_OK) {
        free(media_blob);
        return NULL;
    }

    size_t max_jpeg_bytes = KAG_VCSD_MAX_JPEG_BYTES;
    kag_json_t *ready = NULL;
    char *greeting = NULL;
    size_t glen = 0;
    if (kag_ws_recv_text(&ws, &greeting, &glen, 2000) == KAG_NET_OK && greeting) {
        ready = kag_json_parse(greeting, glen, NULL);
        free(greeting);
        if (ready && kag_json_is_object(ready)) {
            int64_t mj = kag_json_get_int(ready, "max_jpeg_bytes", 0);
            if (mj > 0) max_jpeg_bytes = (size_t)mj;
        }
    }
    if (!ready) ready = kag_json_object();

    /* Send config frame with UTF-8 safe caption truncation (M-22). */
    char cap_trunc[128];
    kag_utf8_truncate(caption ? caption : "", 127, cap_trunc, sizeof(cap_trunc));
    kag_json_t *cfg = kag_json_object();
    kag_json_obj_set_str(cfg, "type", "config");
    kag_json_obj_set_bool(cfg, "pip", pip);
    kag_json_obj_set_str(cfg, "caption", cap_trunc);
    kag_json_obj_set_bool(cfg, "dismiss_on_touch", dismiss_on_touch);
    char *cfg_s = kag_json_stringify(cfg);
    kag_json_free(cfg);
    if (cfg_s) {
        (void)kag_ws_send_text(&ws, cfg_s, strlen(cfg_s));
        free(cfg_s);
    }

    int dur_ms = 0;
    if (!seconds_to_ms_bounded(seconds, 0.05, 3600.0, &dur_ms)) {
        kag_ws_close(&ws);
        return mcp_err_result("seconds out of range (0.05..3600)");
    }
    int64_t t_start = kag_monotonic_ms();
    int64_t end_ms = t_start + (int64_t)dur_ms;
    int64_t next_deadline = t_start;
    int frames_sent = 0;
    int skipped_oversize = 0;
    size_t total_jpeg_bytes = 0;
    bool dismissed = false;
    uint16_t seq = 0;

    int total_demo = (int)llround(seconds * fps);
    if (total_demo < 1) total_demo = 1;

    for (int iter = 0; ; iter++) {
        if (strcmp(mode, "demo") == 0 && iter >= total_demo) break;
        if (strcmp(mode, "image") == 0 && iter > 0 && kag_monotonic_ms() >= end_ms) break;
        if (poll_ws_dismissed(&ws)) { dismissed = true; break; }

        uint8_t *owned_jpeg = NULL;
        const uint8_t *jpeg = NULL;
        size_t jpeg_len = 0;
        int frame_dt = dt_ms;

        if (strcmp(mode, "demo") == 0) {
            if (kag_make_synthetic_jpeg(tw, th, iter, quality, &owned_jpeg, &jpeg_len) != 0) {
                break;
            }
            jpeg = owned_jpeg;
        } else if (is_vcaf) {
            size_t fidx = (size_t)iter % vcaf_frames;
            const uint8_t *ent = media_blob + KAG_VCAF_HDR_SIZE + fidx * KAG_VCAF_ENTRY_SIZE;
            uint32_t off = rd_u32_le(ent);
            uint32_t flen = rd_u32_le(ent + 4);
            uint16_t dms = rd_u16_le(ent + 8);
            if ((size_t)off + (size_t)flen <= media_len) {
                jpeg = media_blob + off;
                jpeg_len = flen;
                frame_dt = (dms >= 30 && dms <= 1000) ? (int)dms : dt_ms;
            }
        } else {
            jpeg = media_blob;
            jpeg_len = media_len;
        }

        if (!jpeg || jpeg_len == 0) {
            free(owned_jpeg);
            break;
        }
        if (jpeg_len > max_jpeg_bytes) {
            skipped_oversize++;
            free(owned_jpeg);
            continue;
        }

        uint8_t *pkt = NULL;
        size_t pkt_len = 0;
        if (kag_vcsd_pack(jpeg, jpeg_len, pip, dismiss_on_touch, seq++, &pkt, &pkt_len) != 0) {
            free(owned_jpeg);
            break;
        }
        free(owned_jpeg);

        int sr = kag_ws_send_binary(&ws, pkt, pkt_len);
        free(pkt);
        if (sr != KAG_NET_OK) {
            dismissed = true;
            break;
        }
        frames_sent++;
        total_jpeg_bytes += jpeg_len;

        next_deadline += frame_dt;
        int64_t now = kag_monotonic_ms();
        if (next_deadline > now) {
            while (now < next_deadline) {
                int64_t rem = next_deadline - now;
                int step = (rem > 50) ? 50 : (int)rem;
                struct timespec ts = { 0, (long)step * 1000000L };
                nanosleep(&ts, NULL);
                if (poll_ws_dismissed(&ws)) { dismissed = true; break; }
                now = kag_monotonic_ms();
            }
            if (dismissed) break;
        } else {
            next_deadline = now;
        }
    }

    if (!dismissed) {
        const char *stop_msg = "{\"type\":\"stop\"}";
        (void)kag_ws_send_text(&ws, stop_msg, strlen(stop_msg));
    }
    kag_ws_close(&ws);
    free(media_blob);

    double elapsed = (double)(kag_monotonic_ms() - t_start) / 1000.0;
    if (elapsed < 0.001) elapsed = 0.001;

    char ws_url[320];
    snprintf(ws_url, sizeof(ws_url), "ws://%s:%u/ws/display",
             g_client.host, (unsigned int)g_display_port);

    kag_json_t *out = kag_json_object();
    kag_json_obj_set_bool(out, "ok", frames_sent > 0);
    kag_json_obj_set_str(out, "mode", mode);
    if (source && source[0]) kag_json_obj_set_str(out, "source", source);
    else kag_json_obj_set_null(out, "source");
    kag_json_obj_set_str(out, "ws_url", ws_url);
    kag_json_t *tsize = kag_json_array();
    kag_json_arr_push(tsize, kag_json_int(tw));
    kag_json_arr_push(tsize, kag_json_int(th));
    kag_json_obj_set(out, "target_size", tsize);
    kag_json_obj_set_bool(out, "pip", pip);
    kag_json_obj_set_bool(out, "dismiss_on_touch", dismiss_on_touch);
    kag_json_obj_set_str(out, "caption", caption ? caption : "");
    kag_json_obj_set_int(out, "frames_sent", frames_sent);
    kag_json_obj_set_int(out, "skipped_oversize", skipped_oversize);
    kag_json_obj_set_int(out, "total_jpeg_bytes", (int64_t)total_jpeg_bytes);
    kag_json_obj_set_int(out, "avg_jpeg_bytes", frames_sent > 0 ? (int64_t)(total_jpeg_bytes / (size_t)frames_sent) : 0);
    kag_json_obj_set_num(out, "duration_s", floor(elapsed * 100.0 + 0.5) / 100.0);
    kag_json_obj_set_num(out, "achieved_fps", floor(((double)frames_sent / elapsed) * 100.0 + 0.5) / 100.0);
    kag_json_obj_set_bool(out, "dismissed", dismissed);
    kag_json_obj_set(out, "ready", ready);
    return out;
}

/* ---------- Tool Dispatcher (All 39 Tools) ---------- */

static kag_json_t *call_tool(const char *name, const kag_json_t *args) {
    char err[512] = {0};

    if (strcmp(name, "face_express") == 0) {
        const char *face = NULL;
        double intensity = 1.0;
        int hold_ms = 0;
        bool chime = false;
        if (!arg_req_str(args, "face", &face, err, sizeof(err)) ||
            !arg_opt_num(args, "intensity", 1.0, &intensity, NULL, err, sizeof(err)) ||
            !arg_opt_int(args, "hold_ms", 0, &hold_ms, NULL, err, sizeof(err)) ||
            !arg_strict_bool(args, "chime", false, &chime, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        return mcp_reply_result(
            kag_client_express(&g_client, face, intensity, hold_ms, chime,
                               KAG_TRANSPORT_TCP, err, sizeof(err)), err);
    }

    if (strcmp(name, "face_mood") == 0) {
        const char *face = NULL;
        if (!arg_req_str(args, "face", &face, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        return mcp_reply_result(
            kag_client_mood(&g_client, face, KAG_TRANSPORT_TCP, err, sizeof(err)), err);
    }

    if (strcmp(name, "face_look") == 0) {
        double x = 0.0, y = 0.0;
        if (!arg_req_num(args, "x", &x, err, sizeof(err)) ||
            !arg_req_num(args, "y", &y, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        return mcp_reply_result(
            kag_client_look(&g_client, x, y, KAG_TRANSPORT_TCP, err, sizeof(err)), err);
    }

    if (strcmp(name, "face_talk") == 0) {
        double level = 0.0;
        if (!arg_req_num(args, "level", &level, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        return mcp_reply_result(
            kag_client_talk(&g_client, level, KAG_TRANSPORT_TCP, err, sizeof(err)), err);
    }

    if (strcmp(name, "face_blink") == 0) {
        return mcp_reply_result(
            kag_client_simple_cmd(&g_client, "blink", KAG_TRANSPORT_TCP, err, sizeof(err)), err);
    }

    if (strcmp(name, "face_state") == 0) {
        return mcp_reply_result(
            kag_client_simple_cmd(&g_client, "stats", KAG_TRANSPORT_TCP, err, sizeof(err)), err);
    }

    if (strcmp(name, "face_snapshot") == 0 || strcmp(name, "face_screenshot") == 0) {
        bool is_screen = (strcmp(name, "face_screenshot") == 0);
        bool overwrite = false;
        const char *req_path = NULL;
        if (!arg_strict_bool(args, "overwrite", false, &overwrite, err, sizeof(err)) ||
            !arg_opt_str(args, "save_path", NULL, &req_path, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        char save_path[PATH_MAX];
        if (kag_safe_confined_path(req_path, "kagamian",
                                   is_screen ? "screenshot" : "snapshot", "jpg",
                                   overwrite, save_path, sizeof(save_path),
                                   err, sizeof(err)) != 0) {
            return mcp_err_result("%s", err);
        }
        uint8_t *jpeg = NULL;
        size_t jpeg_len = 0;
        int rc = is_screen
            ? kag_client_screenshot_jpeg(&g_client, &jpeg, &jpeg_len, err, sizeof(err))
            : kag_client_snapshot_jpeg(&g_client, &jpeg, &jpeg_len, err, sizeof(err));
        if (rc != 0) return mcp_err_result("%s", err[0] ? err : "capture failed");

        if (mcp_write_confined_file(save_path, jpeg, jpeg_len, overwrite, err, sizeof(err)) != 0) {
            free(jpeg);
            return mcp_err_result("%s", err);
        }

        kag_json_t *summary = kag_json_object();
        kag_json_obj_set_bool(summary, "ok", true);
        kag_json_obj_set_str(summary, "path", save_path);
        kag_json_obj_set_int(summary, "bytes", (int64_t)jpeg_len);
        kag_json_t *out = mcp_image_result(summary, false, jpeg, jpeg_len);
        kag_json_free(summary);
        free(jpeg);
        return out;
    }

    if (strcmp(name, "face_listen") == 0) {
        int ms = 500;
        bool overwrite = false;
        const char *req_path = NULL;
        if (!arg_opt_int(args, "duration_ms", 500, &ms, NULL, err, sizeof(err)) ||
            !arg_strict_bool(args, "overwrite", false, &overwrite, err, sizeof(err)) ||
            !arg_opt_str(args, "save_path", NULL, &req_path, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        char save_path[PATH_MAX];
        if (kag_safe_confined_path(req_path, "kagamian", "mic", "wav",
                                   overwrite, save_path, sizeof(save_path),
                                   err, sizeof(err)) != 0) {
            return mcp_err_result("%s", err);
        }
        kag_json_t *res = kag_client_mic_record(&g_client, ms, KAG_TRANSPORT_TCP, err, sizeof(err));
        if (!res) return mcp_err_result("%s", err[0] ? err : "mic record failed");
        if (!kag_json_get_bool(res, "ok", false)) {
            kag_json_t *out = mcp_text_result(res, true);
            kag_json_free(res);
            return out;
        }
        const char *b64 = kag_json_get_str(res, "data", NULL);
        if (!b64) {
            kag_json_free(res);
            return mcp_err_result("mic reply missing base64 data");
        }
        uint8_t *pcm = NULL;
        size_t pcm_len = 0;
        if (kag_b64_decode(b64, strlen(b64), &pcm, &pcm_len) != 0) {
            kag_json_free(res);
            return mcp_err_result("failed decoding mic PCM");
        }
        int64_t rate = kag_json_get_int(res, "rate", 44100);
        int64_t ch = kag_json_get_int(res, "channels", 1);
        if (rate <= 0) rate = 44100;
        if (ch <= 0 || ch > 2) ch = 1;

        size_t n_samples = pcm_len / 2u;
        int16_t *samples = (int16_t *)malloc((n_samples > 0 ? n_samples : 1u) * sizeof(int16_t));
        if (!samples) {
            free(pcm);
            kag_json_free(res);
            return mcp_err_result("out of memory");
        }
        for (size_t i = 0; i < n_samples; i++) {
            uint16_t u = (uint16_t)((uint16_t)pcm[i * 2u] | ((uint16_t)pcm[i * 2u + 1u] << 8));
            samples[i] = (int16_t)u;
        }
        free(pcm);

        uint8_t *wav = NULL;
        size_t wav_len = 0;
        if (kag_wav_build_pcm16(samples, n_samples, (uint32_t)rate, (uint16_t)ch,
                                &wav, &wav_len) != 0) {
            free(samples);
            kag_json_free(res);
            return mcp_err_result("WAV encode failed");
        }
        free(samples);

        if (mcp_write_confined_file(save_path, wav, wav_len, overwrite, err, sizeof(err)) != 0) {
            free(wav);
            kag_json_free(res);
            return mcp_err_result("%s", err);
        }
        free(wav);

        kag_json_obj_del(res, "data");
        kag_json_obj_set_str(res, "path", save_path);
        kag_json_obj_set_int(res, "wav_pcm_bytes", (int64_t)(n_samples * 2u));
        kag_json_t *out = mcp_text_result(res, false);
        kag_json_free(res);
        return out;
    }

    if (strcmp(name, "face_sound") == 0) {
        const char *action = NULL;
        if (!arg_req_str(args, "action", &action, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        kag_json_t *res = NULL;
        if (strcmp(action, "status") == 0) {
            res = kag_client_sound(&g_client, -1, KAG_TRANSPORT_TCP, err, sizeof(err));
        } else if (strcmp(action, "on") == 0) {
            res = kag_client_sound(&g_client, 1, KAG_TRANSPORT_TCP, err, sizeof(err));
        } else if (strcmp(action, "off") == 0) {
            res = kag_client_sound(&g_client, 0, KAG_TRANSPORT_TCP, err, sizeof(err));
        } else if (strcmp(action, "chime") == 0) {
            const char *face = "happy";
            if (!arg_opt_str(args, "face", "happy", &face, err, sizeof(err))) {
                return mcp_err_result("%s", err);
            }
            res = kag_client_chime(&g_client, face, KAG_TRANSPORT_TCP, err, sizeof(err));
        } else if (strcmp(action, "tone") == 0) {
            int hz = 440, ms = 300;
            if (!arg_opt_int(args, "hz", 440, &hz, NULL, err, sizeof(err)) ||
                !arg_opt_int(args, "ms", 300, &ms, NULL, err, sizeof(err))) {
                return mcp_err_result("%s", err);
            }
            res = kag_client_tone(&g_client, hz, ms, KAG_TRANSPORT_TCP, err, sizeof(err));
        } else if (strcmp(action, "volume") == 0) {
            int pct = 60;
            if (!arg_opt_int(args, "percent", 60, &pct, NULL, err, sizeof(err))) {
                return mcp_err_result("%s", err);
            }
            res = kag_client_volume(&g_client, pct, KAG_TRANSPORT_TCP, err, sizeof(err));
        } else if (strcmp(action, "play") == 0) {
            const char *path = "";
            if (!arg_opt_str(args, "path", "", &path, err, sizeof(err))) {
                return mcp_err_result("%s", err);
            }
            if (!path[0]) return mcp_err_result("audio file not found");
            uint8_t *wav = NULL;
            size_t wav_len = 0;
            if (kag_read_file(path, &wav, &wav_len, KAG_SPEAK_MAX_BYTES, err, sizeof(err)) != 0) {
                return mcp_err_result("%s", err);
            }
            res = kag_client_play_wav_bytes(&g_client, wav, wav_len, KAG_TRANSPORT_TCP,
                                            err, sizeof(err));
            free(wav);
        } else {
            return mcp_err_result("unknown sound action: %s", action);
        }
        return mcp_reply_result(res, err);
    }

    if (strcmp(name, "face_say") == 0) {
        const char *text = NULL;
        int ms = 5000;
        const char *style = "bubble";
        const char *face = NULL;
        bool talk = true;
        if (!arg_req_str(args, "text", &text, err, sizeof(err)) ||
            !arg_opt_int(args, "ms", 5000, &ms, NULL, err, sizeof(err)) ||
            !arg_opt_str(args, "style", "bubble", &style, err, sizeof(err)) ||
            !arg_opt_str(args, "face", NULL, &face, err, sizeof(err)) ||
            !arg_strict_bool(args, "talk", true, &talk, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        return mcp_reply_result(
            kag_client_say(&g_client, text, ms, style, face, talk,
                           KAG_TRANSPORT_TCP, err, sizeof(err)), err);
    }

    if (strcmp(name, "face_show_media") == 0) {
        const char *source = NULL;
        int ms = 5000;
        const char *caption = "";
        const char *after_face = "";
        const char *after_say = "";
        int after_ms = 3500;
        bool raw = false, pip = false;
        if (!arg_req_str(args, "source", &source, err, sizeof(err)) ||
            !arg_opt_int(args, "ms", 5000, &ms, NULL, err, sizeof(err)) ||
            !arg_opt_str(args, "caption", "", &caption, err, sizeof(err)) ||
            !arg_opt_str(args, "after_face", "", &after_face, err, sizeof(err)) ||
            !arg_opt_str(args, "after_say", "", &after_say, err, sizeof(err)) ||
            !arg_opt_int(args, "after_ms", 3500, &after_ms, NULL, err, sizeof(err)) ||
            !arg_strict_bool(args, "raw", false, &raw, err, sizeof(err)) ||
            !arg_strict_bool(args, "pip", false, &pip, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        return mcp_reply_result(
            kag_client_show_media(&g_client, source, ms, caption, after_face, after_ms,
                                  after_say, true, raw, 512, 300, 48, 12, 78, pip,
                                  err, sizeof(err)), err);
    }

    if (strcmp(name, "face_clear") == 0) {
        const char *target = "all";
        if (!arg_opt_str(args, "target", "all", &target, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        if (strcmp(target, "all") != 0 && strcmp(target, "media") != 0 &&
            strcmp(target, "text") != 0) {
            return mcp_err_result("invalid clear target: %s", target);
        }
        kag_json_t *out = kag_json_object();
        if (strcmp(target, "all") == 0 || strcmp(target, "media") == 0) {
            kag_json_t *m = kag_client_clear_media(&g_client, err, sizeof(err));
            if (!m) { kag_json_free(out); return mcp_err_result("%s", err); }
            kag_json_obj_set(out, "media", m);
        }
        if (strcmp(target, "all") == 0 || strcmp(target, "text") == 0) {
            kag_json_t *t = kag_client_clear_text(&g_client, KAG_TRANSPORT_TCP, err, sizeof(err));
            if (!t) { kag_json_free(out); return mcp_err_result("%s", err); }
            kag_json_obj_set(out, "text", t);
        }
        kag_json_t *res = mcp_text_result(out, false);
        kag_json_free(out);
        return res;
    }

    if (strcmp(name, "face_wait_touch") == 0) {
        double timeout_s = 15.0;
        const char *ev_mode = "any";
        if (!arg_opt_num(args, "timeout_s", 15.0, &timeout_s, NULL, err, sizeof(err)) ||
            !arg_opt_str(args, "event", "any", &ev_mode, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        int timeout_ms = 0;
        if (!seconds_to_ms_bounded(timeout_s, 0.1, 86400.0, &timeout_ms)) {
            return mcp_err_result("argument 'timeout_s' out of range (0.1..86400)");
        }
        const char *single[1] = { ev_mode };
        kag_json_t *ev = kag_client_wait_touch_event(
            &g_client,
            strcmp(ev_mode, "any") == 0 ? NULL : single,
            strcmp(ev_mode, "any") == 0 ? 0 : 1,
            timeout_ms, err, sizeof(err));
        if (!ev && err[0]) return mcp_err_result("%s", err);
        kag_json_t *out = kag_json_object();
        if (!ev) {
            kag_json_obj_set_bool(out, "ok", false);
            kag_json_obj_set_bool(out, "timeout", true);
        } else {
            kag_json_obj_set_bool(out, "ok", true);
            kag_json_obj_set(out, "touch", ev);
        }
        kag_json_t *res = mcp_text_result(out, false);
        kag_json_free(out);
        return res;
    }

    if (strcmp(name, "face_sd") == 0) {
        const char *action = "status";
        const char *path = "";
        if (!arg_opt_str(args, "action", "status", &action, err, sizeof(err)) ||
            !arg_opt_str(args, "path", "", &path, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        return mcp_reply_result(
            kag_client_sd(&g_client, action, path, KAG_TRANSPORT_TCP, err, sizeof(err)), err);
    }

    if (strcmp(name, "face_list_presets") == 0) {
        kag_json_t *presets = kag_client_list_presets(g_presets_dir, err, sizeof(err));
        if (!presets) return mcp_err_result("%s", err[0] ? err : "failed listing presets");
        kag_json_t *active = kag_client_get_pack(&g_client, err, sizeof(err));
        if (!active) {
            kag_json_free(presets);
            return mcp_err_result("%s", err[0] ? err : "failed fetching active pack");
        }
        kag_json_t *out = kag_json_object();
        kag_json_obj_set_bool(out, "ok", true);
        kag_json_obj_set(out, "presets", presets);
        kag_json_obj_set(out, "active", active);
        kag_json_t *res = mcp_text_result(out, false);
        kag_json_free(out);
        return res;
    }

    if (strcmp(name, "face_load_preset") == 0) {
        const char *pname = NULL;
        bool persist = true;
        if (!arg_req_str(args, "name", &pname, err, sizeof(err)) ||
            !arg_strict_bool(args, "persist", true, &persist, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        return mcp_reply_result(
            kag_client_load_preset(&g_client, g_presets_dir, pname, persist, err, sizeof(err)), err);
    }

    if (strcmp(name, "face_load_custom_pack") == 0) {
        bool persist = true;
        if (!arg_strict_bool(args, "persist", true, &persist, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        kag_json_t *pack_v = kag_json_get(args, "pack");
        if (!pack_v) return mcp_err_result("argument 'pack' is required");
        kag_json_t *res = NULL;
        if (kag_json_is_string(pack_v)) {
            const char *s = kag_json_as_str(pack_v, "");
            res = kag_client_load_pack_json(&g_client, s, strlen(s), persist, err, sizeof(err));
        } else if (kag_json_is_object(pack_v) || kag_json_is_array(pack_v)) {
            char *s = kag_json_stringify(pack_v);
            if (!s) return mcp_err_result("out of memory");
            res = kag_client_load_pack_json(&g_client, s, strlen(s), persist, err, sizeof(err));
            free(s);
        } else {
            return mcp_err_result("argument 'pack' must be a JSON object or string");
        }
        return mcp_reply_result(res, err);
    }

    if (strcmp(name, "face_animate") == 0) {
        const char *action = "play";
        const char *aname = "";
        int loops = -1;
        if (!arg_opt_str(args, "action", "play", &action, err, sizeof(err)) ||
            !arg_opt_str(args, "name", "", &aname, err, sizeof(err)) ||
            !arg_opt_int(args, "loops", -1, &loops, NULL, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        kag_json_t *res = NULL;
        if (strcmp(action, "list") == 0) {
            res = kag_client_animations(&g_client, KAG_TRANSPORT_TCP, err, sizeof(err));
        } else if (strcmp(action, "stop") == 0) {
            res = kag_client_stop_anim(&g_client, KAG_TRANSPORT_TCP, err, sizeof(err));
        } else if (strcmp(action, "play") == 0) {
            if (!aname[0]) return mcp_err_result("name is required for action=play");
            res = kag_client_animate(&g_client, aname, loops, KAG_TRANSPORT_TCP, err, sizeof(err));
        } else {
            return mcp_err_result("unknown animate action: %s", action);
        }
        return mcp_reply_result(res, err);
    }

    if (strcmp(name, "face_speak") == 0) {
        const char *text = "", *wav_path = "", *face = "", *style = "bubble";
        int ms = 5000;
        bool silent = false;
        if (!arg_opt_str(args, "text", "", &text, err, sizeof(err)) ||
            !arg_opt_str(args, "wav_path", "", &wav_path, err, sizeof(err)) ||
            !arg_opt_str(args, "face", "", &face, err, sizeof(err)) ||
            !arg_opt_str(args, "style", "bubble", &style, err, sizeof(err)) ||
            !arg_opt_int(args, "ms", 5000, &ms, NULL, err, sizeof(err)) ||
            !arg_strict_bool(args, "silent", false, &silent, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        kag_json_t *res = NULL;
        if (wav_path[0]) {
            uint8_t *wav = NULL;
            size_t wav_len = 0;
            if (kag_read_file(wav_path, &wav, &wav_len, KAG_SPEAK_MAX_BYTES, err, sizeof(err)) != 0) {
                return mcp_err_result("%s", err);
            }
            res = kag_client_speak_wav(&g_client, wav, wav_len, text, face, style, ms, false,
                                       err, sizeof(err));
            free(wav);
        } else {
            res = kag_client_speak_tts(&g_client, text, face, style, ms, silent, err, sizeof(err));
        }
        return mcp_reply_result(res, err);
    }

    if (strcmp(name, "face_clock") == 0) {
        const char *tz = NULL;
        int overlay_opt = -1, night_opt = -1;
        int night_start = -1, night_end = -1, night_bright = -1;
        bool has_ns = false, has_ne = false, has_nb = false;
        if (!arg_opt_str(args, "tz", NULL, &tz, err, sizeof(err)) ||
            !arg_strict_opt_bool(args, "overlay", &overlay_opt, err, sizeof(err)) ||
            !arg_strict_opt_bool(args, "night_enabled", &night_opt, err, sizeof(err)) ||
            !arg_opt_int(args, "night_start", -1, &night_start, &has_ns, err, sizeof(err)) ||
            !arg_opt_int(args, "night_end", -1, &night_end, &has_ne, err, sizeof(err)) ||
            !arg_opt_int(args, "night_brightness", -1, &night_bright, &has_nb, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        bool has_set = tz != NULL || overlay_opt >= 0 || night_opt >= 0 || has_ns || has_ne || has_nb;
        kag_json_t *res = has_set
            ? kag_client_clock_set(&g_client, tz, overlay_opt, night_opt,
                                   has_ns ? night_start : -1,
                                   has_ne ? night_end : -1,
                                   has_nb ? night_bright : -1, err, sizeof(err))
            : kag_client_clock_get(&g_client, err, sizeof(err));
        return mcp_reply_result(res, err);
    }

    if (strcmp(name, "face_power") == 0) {
        kag_settings_req_t req;
        memset(&req, 0, sizeof(req));
        int snd = -1, slp = -1, wk = -1, hd = -1;
        if (!arg_opt_int(args, "brightness", 0, &req.brightness, &req.has_brightness, err, sizeof(err)) ||
            !arg_opt_int(args, "volume", 0, &req.volume, &req.has_volume, err, sizeof(err)) ||
            !arg_strict_opt_bool(args, "sound", &snd, err, sizeof(err)) ||
            !arg_opt_int(args, "timeout_s", 0, &req.timeout_s, &req.has_timeout_s, err, sizeof(err)) ||
            !arg_strict_opt_bool(args, "sleep", &slp, err, sizeof(err)) ||
            !arg_strict_opt_bool(args, "wake", &wk, err, sizeof(err)) ||
            !arg_strict_opt_bool(args, "hud", &hd, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        if (snd >= 0) { req.has_sound = true; req.sound = (snd != 0); }
        if (slp >= 0) { req.has_sleep = true; req.sleep_now = (slp != 0); }
        if (wk >= 0)  { req.has_wake = true;  req.wake_now = (wk != 0); }
        if (hd >= 0)  { req.has_hud = true;   req.hud = (hd != 0); }
        bool has_set = req.has_brightness || req.has_volume || req.has_sound ||
                       req.has_timeout_s || req.has_sleep || req.has_wake || req.has_hud;
        kag_json_t *res = has_set
            ? kag_client_settings_set(&g_client, &req, err, sizeof(err))
            : kag_client_settings_get(&g_client, err, sizeof(err));
        return mcp_reply_result(res, err);
    }

    if (strcmp(name, "face_mirror") == 0) {
        int enabled_opt = -1;
        if (!arg_strict_opt_bool(args, "enabled", &enabled_opt, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        return mcp_reply_result(
            kag_client_mirror(&g_client, enabled_opt, KAG_TRANSPORT_HTTP, err, sizeof(err)), err);
    }

    if (strcmp(name, "face_vision") == 0) {
        int en = -1, ec = -1;
        if (!arg_strict_opt_bool(args, "enabled", &en, err, sizeof(err)) ||
            !arg_strict_opt_bool(args, "eye_contact", &ec, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        kag_json_t *res = (en >= 0 || ec >= 0)
            ? kag_client_vision(&g_client, en, ec, err, sizeof(err))
            : kag_client_vision_status(&g_client, err, sizeof(err));
        return mcp_reply_result(res, err);
    }

    if (strcmp(name, "face_voice_status") == 0) {
        return mcp_reply_result(kag_client_voice_status(&g_client, err, sizeof(err)), err);
    }

    if (strcmp(name, "face_activity") == 0) {
        const char *state = NULL, *source = "mcp", *detail = "";
        int priority = 60, ttl_ms = 30000;
        if (!arg_req_str(args, "state", &state, err, sizeof(err)) ||
            !arg_opt_str(args, "source", "mcp", &source, err, sizeof(err)) ||
            !arg_opt_int(args, "priority", 60, &priority, NULL, err, sizeof(err)) ||
            !arg_opt_int(args, "ttl_ms", 30000, &ttl_ms, NULL, err, sizeof(err)) ||
            !arg_opt_str(args, "detail", "", &detail, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        return mcp_reply_result(
            kag_client_activity(&g_client, state, source, priority, ttl_ms, detail,
                                err, sizeof(err)), err);
    }

    if (strcmp(name, "face_perform") == 0) {
        const char *source = "mcp", *face = NULL, *anim = NULL, *detail = "";
        int priority = 70, ttl_ms = 5000;
        if (!arg_opt_str(args, "source", "mcp", &source, err, sizeof(err)) ||
            !arg_opt_int(args, "priority", 70, &priority, NULL, err, sizeof(err)) ||
            !arg_opt_int(args, "ttl_ms", 5000, &ttl_ms, NULL, err, sizeof(err)) ||
            !arg_opt_str(args, "face", NULL, &face, err, sizeof(err)) ||
            !arg_opt_str(args, "anim", NULL, &anim, err, sizeof(err)) ||
            !arg_opt_str(args, "detail", "", &detail, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        bool has_look = false;
        double lx = 0.0, ly = 0.0;
        kag_json_t *lk = kag_json_get(args, "look");
        if (lk && !kag_json_is_null(lk)) {
            if (!kag_json_is_array(lk) || kag_json_len(lk) < 2 ||
                !kag_json_is_number(kag_json_arr_get(lk, 0)) ||
                !kag_json_is_number(kag_json_arr_get(lk, 1))) {
                return mcp_err_result("argument 'look' must be a 2-element numeric array");
            }
            lx = kag_json_as_num(kag_json_arr_get(lk, 0), 0.0);
            ly = kag_json_as_num(kag_json_arr_get(lk, 1), 0.0);
            has_look = true;
        }
        return mcp_reply_result(
            kag_client_perform(&g_client, source, priority, ttl_ms, face, anim,
                               has_look, lx, ly, detail, err, sizeof(err)), err);
    }

    if (strcmp(name, "face_personality") == 0) {
        const char *profile = NULL;
        if (!arg_opt_str(args, "profile", NULL, &profile, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        return mcp_reply_result(kag_client_personality(&g_client, profile, err, sizeof(err)), err);
    }

    if (strcmp(name, "face_prompt") == 0) {
        const char *action = "show";
        if (!arg_opt_str(args, "action", "show", &action, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        kag_json_t *res = NULL;
        if (strcmp(action, "status") == 0) {
            res = kag_client_prompt_status(&g_client, err, sizeof(err));
        } else if (strcmp(action, "clear") == 0) {
            res = kag_client_prompt_clear(&g_client, err, sizeof(err));
        } else if (strcmp(action, "show") == 0) {
            const char *title = "", *body = "", *prompt_id = "";
            int timeout_ms = 30000;
            bool wait = false;
            if (!arg_opt_str(args, "title", "", &title, err, sizeof(err)) ||
                !arg_opt_str(args, "body", "", &body, err, sizeof(err)) ||
                !arg_opt_str(args, "prompt_id", "", &prompt_id, err, sizeof(err)) ||
                !arg_opt_int(args, "timeout_ms", 30000, &timeout_ms, NULL, err, sizeof(err)) ||
                !arg_strict_bool(args, "wait", false, &wait, err, sizeof(err))) {
                return mcp_err_result("%s", err);
            }
            while (*title && isspace((unsigned char)*title)) title++;
            if (!title[0]) return mcp_err_result("title is required for action=show");

            kag_json_t *buttons = kag_json_get(args, "buttons");
            if (buttons && !kag_json_is_null(buttons) && !kag_json_is_array(buttons)) {
                return mcp_err_result("argument 'buttons' must be an array");
            }
            if (wait) {
                res = kag_client_prompt_wait(&g_client, title, body, buttons, prompt_id,
                                             timeout_ms, KAG_TRANSPORT_WS, err, sizeof(err));
                if (res && (kag_json_get_bool(res, "timed_out", false) ||
                            kag_json_get_bool(res, "timeout", false))) {
                    kag_json_obj_set_bool(res, "ok", false);
                    kag_json_obj_set_bool(res, "timed_out", true);
                    kag_json_obj_set_bool(res, "timeout", true);
                    kag_json_obj_set_str(res, "reason", "timeout");
                    kag_json_obj_set_str(res, "button", "");
                }
            } else {
                res = kag_client_prompt(&g_client, title, body, buttons, prompt_id,
                                        timeout_ms, KAG_TRANSPORT_HTTP, err, sizeof(err));
            }
        } else {
            return mcp_err_result("unknown prompt action: %s", action);
        }
        if (!res) return mcp_err_result("%s", err[0] ? err : "prompt failed");
        bool is_err = !kag_json_get_bool(res, "ok", false) ||
                      kag_json_get_bool(res, "timed_out", false) ||
                      kag_json_get_bool(res, "timeout", false);
        kag_json_t *out = mcp_text_result(res, is_err);
        kag_json_free(res);
        return out;
    }

    if (strcmp(name, "face_widget") == 0) {
        const char *action = "show";
        if (!arg_opt_str(args, "action", "show", &action, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        kag_json_t *res = NULL;
        if (strcmp(action, "status") == 0) {
            res = kag_client_widget_status(&g_client, err, sizeof(err));
        } else if (strcmp(action, "clear") == 0) {
            res = kag_client_widget_clear(&g_client, err, sizeof(err));
        } else if (strcmp(action, "show") == 0) {
            const char *kind = "progress", *title = "", *subtitle = "";
            int value = 0, ttl_ms = 30000;
            if (!arg_opt_str(args, "kind", "progress", &kind, err, sizeof(err)) ||
                !arg_opt_str(args, "title", "", &title, err, sizeof(err)) ||
                !arg_opt_str(args, "subtitle", "", &subtitle, err, sizeof(err)) ||
                !arg_opt_int(args, "value", 0, &value, NULL, err, sizeof(err)) ||
                !arg_opt_int(args, "ttl_ms", 30000, &ttl_ms, NULL, err, sizeof(err))) {
                return mcp_err_result("%s", err);
            }
            while (*title && isspace((unsigned char)*title)) title++;
            if (!title[0]) return mcp_err_result("title is required for action=show");
            kag_json_t *items = kag_json_get(args, "items");
            if (items && !kag_json_is_null(items) && !kag_json_is_array(items)) {
                return mcp_err_result("argument 'items' must be an array");
            }
            res = kag_client_widget(&g_client, kind, title, subtitle, value, items, ttl_ms,
                                    err, sizeof(err));
        } else {
            return mcp_err_result("unknown widget action: %s", action);
        }
        return mcp_reply_result(res, err);
    }

    if (strcmp(name, "face_display_stream") == 0) {
        const char *action = "status";
        if (!arg_opt_str(args, "action", "status", &action, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        if (strcmp(action, "status") == 0) {
            return mcp_reply_result(
                kag_client_display_stream_status(&g_client, err, sizeof(err)), err);
        }
        if (strcmp(action, "demo") == 0 || strcmp(action, "image") == 0) {
            const char *source = "", *caption = "";
            bool pip = false, dismiss = true;
            double fps = 10.0, seconds = 5.0;
            int quality = 72;
            if (!arg_opt_str(args, "source", "", &source, err, sizeof(err)) ||
                !arg_strict_bool(args, "pip", false, &pip, err, sizeof(err)) ||
                !arg_opt_str(args, "caption", "", &caption, err, sizeof(err)) ||
                !arg_strict_bool(args, "dismiss_on_touch", true, &dismiss, err, sizeof(err)) ||
                !arg_opt_num(args, "fps", 10.0, &fps, NULL, err, sizeof(err)) ||
                !arg_opt_num(args, "seconds", 5.0, &seconds, NULL, err, sizeof(err)) ||
                !arg_opt_int(args, "quality", 72, &quality, NULL, err, sizeof(err))) {
                return mcp_err_result("%s", err);
            }
            while (*source && isspace((unsigned char)*source)) source++;
            if (strcmp(action, "image") == 0 && !source[0]) {
                return mcp_err_result("source is required for action=image");
            }
            kag_json_t *res = mcp_stream_to_display(action, source, pip, caption, dismiss,
                                                    fps, seconds, quality, err, sizeof(err));
            return mcp_reply_result(res, err);
        }
        return mcp_err_result("unknown display_stream action: %s", action);
    }

    if (strcmp(name, "face_mind") == 0) {
        const char *action = "show";
        if (!arg_opt_str(args, "action", "show", &action, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        if (strcmp(action, "status") == 0) {
            return mcp_reply_result(kag_client_mind_status(&g_client, err, sizeof(err)), err);
        }
        if (strcmp(action, "clear") == 0) {
            return mcp_reply_result(kag_client_mind_clear(&g_client, err, sizeof(err)), err);
        }
        if (strcmp(action, "wait") == 0) {
            double timeout_s = 30.0;
            const char *node = NULL;
            if (!arg_opt_num(args, "timeout_s", 30.0, &timeout_s, NULL, err, sizeof(err)) ||
                !arg_opt_str(args, "node", NULL, &node, err, sizeof(err))) {
                return mcp_err_result("%s", err);
            }
            const char *acts[16];
            size_t n_acts = 0;
            kag_json_t *av = kag_json_get(args, "actions");
            if (av && !kag_json_is_null(av)) {
                if (!kag_json_is_array(av)) return mcp_err_result("argument 'actions' must be an array");
                for (size_t i = 0; i < kag_json_len(av) && n_acts < 16; i++) {
                    kag_json_t *it = kag_json_arr_get(av, i);
                    if (!kag_json_is_string(it)) return mcp_err_result("actions entries must be strings");
                    acts[n_acts++] = kag_json_as_str(it, "");
                }
            }
            int timeout_ms = 0;
            if (!seconds_to_ms_bounded(timeout_s, 0.1, 86400.0, &timeout_ms)) {
                return mcp_err_result("argument 'timeout_s' out of range (0.1..86400)");
            }
            kag_json_t *ev = kag_client_wait_mind_tap(&g_client, timeout_ms,
                                                      node, acts, n_acts, KAG_TRANSPORT_WS,
                                                      err, sizeof(err));
            if (!ev && err[0]) return mcp_err_result("%s", err);
            kag_json_t *out = kag_json_object();
            if (!ev) {
                kag_json_obj_set_bool(out, "ok", false);
                kag_json_obj_set_bool(out, "timeout", true);
            } else {
                kag_json_obj_set_bool(out, "ok", true);
                kag_json_obj_set(out, "event", ev);
            }
            kag_json_t *res = mcp_text_result(out, false);
            kag_json_free(out);
            return res;
        }
        if (strcmp(action, "show") == 0 || strcmp(action, "patch") == 0) {
            const char *mode = NULL, *title = NULL;
            if (!arg_opt_str(args, "mode", NULL, &mode, err, sizeof(err)) ||
                !arg_opt_str(args, "title", NULL, &title, err, sizeof(err))) {
                return mcp_err_result("%s", err);
            }
            kag_json_t *nodes = kag_json_get(args, "nodes");
            kag_json_t *edges = kag_json_get(args, "edges");
            kag_json_t *pkts = kag_json_get(args, "packets");
            if ((nodes && !kag_json_is_null(nodes) && !kag_json_is_array(nodes)) ||
                (edges && !kag_json_is_null(edges) && !kag_json_is_array(edges)) ||
                (pkts && !kag_json_is_null(pkts) && !kag_json_is_array(pkts))) {
                return mcp_err_result("nodes, edges, and packets must be arrays");
            }
            return mcp_reply_result(
                kag_client_mind(&g_client, mode, title, nodes, edges, pkts,
                                strcmp(action, "patch") == 0, err, sizeof(err)), err);
        }
        return mcp_err_result("unknown mind action: %s", action);
    }

    if (strcmp(name, "face_canvas") == 0) {
        const char *action = "show";
        if (!arg_opt_str(args, "action", "show", &action, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        if (strcmp(action, "status") == 0) {
            return mcp_reply_result(kag_client_canvas_status(&g_client, err, sizeof(err)), err);
        }
        if (strcmp(action, "clear") == 0) {
            return mcp_reply_result(kag_client_canvas_clear(&g_client, err, sizeof(err)), err);
        }
        if (strcmp(action, "export") == 0) {
            return mcp_reply_result(kag_client_canvas_export(&g_client, err, sizeof(err)), err);
        }
        if (strcmp(action, "wait") == 0) {
            double timeout_s = 60.0;
            if (!arg_opt_num(args, "timeout_s", 60.0, &timeout_s, NULL, err, sizeof(err))) {
                return mcp_err_result("%s", err);
            }
            int timeout_ms = 0;
            if (!seconds_to_ms_bounded(timeout_s, 0.1, 86400.0, &timeout_ms)) {
                return mcp_err_result("argument 'timeout_s' out of range (0.1..86400)");
            }
            kag_json_t *ev = kag_client_wait_canvas_send(&g_client, timeout_ms,
                                                         KAG_TRANSPORT_WS, err, sizeof(err));
            if (!ev && err[0]) return mcp_err_result("%s", err);
            kag_json_t *out = kag_json_object();
            if (!ev) {
                kag_json_obj_set_bool(out, "ok", false);
                kag_json_obj_set_bool(out, "timeout", true);
            } else {
                kag_json_obj_set_bool(out, "ok", true);
                kag_json_obj_set(out, "event", ev);
            }
            kag_json_t *res = mcp_text_result(out, false);
            kag_json_free(out);
            return res;
        }
        if (strcmp(action, "show") == 0) {
            const char *mode = NULL, *title = NULL;
            int cu = -1, ca = -1;
            if (!arg_opt_str(args, "mode", NULL, &mode, err, sizeof(err)) ||
                !arg_opt_str(args, "title", NULL, &title, err, sizeof(err)) ||
                !arg_strict_opt_bool(args, "clear_user", &cu, err, sizeof(err)) ||
                !arg_strict_opt_bool(args, "clear_ai", &ca, err, sizeof(err))) {
                return mcp_err_result("%s", err);
            }
            kag_json_t *strokes = kag_json_get(args, "ai_strokes");
            kag_json_t *callouts = kag_json_get(args, "callouts");
            if ((strokes && !kag_json_is_null(strokes) && !kag_json_is_array(strokes)) ||
                (callouts && !kag_json_is_null(callouts) && !kag_json_is_array(callouts))) {
                return mcp_err_result("ai_strokes and callouts must be arrays");
            }
            return mcp_reply_result(
                kag_client_canvas(&g_client, mode, title, cu, ca, strokes, callouts,
                                  err, sizeof(err)), err);
        }
        return mcp_err_result("unknown canvas action: %s", action);
    }

    if (strcmp(name, "face_desk_look") == 0) {
        const char *title = "Desk Look", *prompt = "", *req_path = NULL;
        bool wait = false, capture = false, overwrite = false;
        double timeout_s = 60.0;
        if (!arg_opt_str(args, "title", "Desk Look", &title, err, sizeof(err)) ||
            !arg_opt_str(args, "prompt", "", &prompt, err, sizeof(err)) ||
            !arg_strict_bool(args, "wait", false, &wait, err, sizeof(err)) ||
            !arg_strict_bool(args, "capture", false, &capture, err, sizeof(err)) ||
            !arg_strict_bool(args, "overwrite", false, &overwrite, err, sizeof(err)) ||
            !arg_opt_num(args, "timeout_s", 60.0, &timeout_s, NULL, err, sizeof(err)) ||
            !arg_opt_str(args, "save_path", NULL, &req_path, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        int wait_timeout_ms = 0;
        if (wait && !seconds_to_ms_bounded(timeout_s, 0.1, 86400.0, &wait_timeout_ms)) {
            return mcp_err_result("argument 'timeout_s' out of range (0.1..86400)");
        }
        bool do_capture = capture || wait;
        char save_path[PATH_MAX] = {0};
        if (do_capture) {
            if (kag_safe_confined_path(req_path, "kagamian", "desk-look", "jpg",
                                       overwrite, save_path, sizeof(save_path),
                                       err, sizeof(err)) != 0) {
                return mcp_err_result("%s", err);
            }
        }

        kag_json_t *posted = NULL;
        kag_json_t *ev = NULL;
        if (wait) {
            kag_event_stream_t es;
            if (kag_client_event_stream_open(&g_client, &es, KAG_TRANSPORT_WS, 5000, 500,
                                             err, sizeof(err)) != KAG_NET_OK) {
                return mcp_err_result("%s", err[0] ? err : "event stream open failed");
            }
            posted = kag_client_desk_look(&g_client, title, prompt, err, sizeof(err));
            if (!posted || !kag_json_get_bool(posted, "ok", false)) {
                kag_client_event_stream_close(&es);
                return mcp_reply_result(posted, err);
            }
            int64_t deadline = kag_monotonic_ms() + (int64_t)wait_timeout_ms;
            while (true) {
                int64_t rem = deadline - kag_monotonic_ms();
                if (rem <= 0) break;
                kag_json_t *item = NULL;
                int rc = kag_client_event_stream_recv(&es, (int)(rem > 500 ? 500 : rem), &item);
                if (rc == KAG_NET_TIMEOUT) continue;
                if (rc != KAG_NET_OK) break;
                if (strcmp(kag_json_get_str(item, "event", ""), "canvas_send") == 0) {
                    ev = item;
                    break;
                }
                kag_json_free(item);
            }
            kag_client_event_stream_close(&es);
            if (!ev) {
                kag_json_t *to = kag_json_object();
                kag_json_obj_set_bool(to, "ok", false);
                kag_json_obj_set_bool(to, "timeout", true);
                kag_json_obj_set(to, "desk_look", posted);
                kag_json_t *out = mcp_text_result(to, false);
                kag_json_free(to);
                return out;
            }
        } else {
            posted = kag_client_desk_look(&g_client, title, prompt, err, sizeof(err));
            if (!posted || !kag_json_get_bool(posted, "ok", false)) {
                return mcp_reply_result(posted, err);
            }
        }

        if (!do_capture) {
            kag_json_t *out = mcp_text_result(posted, false);
            kag_json_free(posted);
            return out;
        }

        uint8_t *jpeg = NULL;
        size_t jpeg_len = 0;
        if (kag_client_screenshot_jpeg(&g_client, &jpeg, &jpeg_len, err, sizeof(err)) != 0) {
            kag_json_free(posted);
            kag_json_free(ev);
            return mcp_err_result("%s", err[0] ? err : "screenshot failed");
        }
        if (mcp_write_confined_file(save_path, jpeg, jpeg_len, overwrite, err, sizeof(err)) != 0) {
            free(jpeg);
            kag_json_free(posted);
            kag_json_free(ev);
            return mcp_err_result("%s", err);
        }
        kag_json_t *exp = kag_client_canvas_export(&g_client, err, sizeof(err));
        if (!exp) {
            exp = kag_json_object();
            kag_json_obj_set_bool(exp, "ok", false);
        }
        kag_json_t *summary = kag_json_object();
        kag_json_obj_set_bool(summary, "ok", true);
        kag_json_obj_set(summary, "desk_look", posted);
        kag_json_obj_set_str(summary, "path", save_path);
        kag_json_obj_set_int(summary, "bytes", (int64_t)jpeg_len);
        kag_json_obj_set(summary, "export", exp);
        if (ev) kag_json_obj_set(summary, "event", ev);

        kag_json_t *out = mcp_image_result(summary, true, jpeg, jpeg_len);
        kag_json_free(summary);
        free(jpeg);
        return out;
    }

    if (strcmp(name, "face_synth") == 0) {
        const char *action = "play";
        if (!arg_opt_str(args, "action", "play", &action, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        if (strcmp(action, "status") == 0) {
            return mcp_reply_result(kag_client_synth_status(&g_client, err, sizeof(err)), err);
        }
        if (strcmp(action, "stop") == 0) {
            return mcp_reply_result(kag_client_synth_stop(&g_client, err, sizeof(err)), err);
        }
        if (strcmp(action, "play") == 0) {
            const char *motif = NULL, *ambient = NULL;
            int duration_ms = -1;
            bool has_dur = false;
            if (!arg_opt_str(args, "motif", NULL, &motif, err, sizeof(err)) ||
                !arg_opt_str(args, "ambient", NULL, &ambient, err, sizeof(err)) ||
                !arg_opt_int(args, "duration_ms", -1, &duration_ms, &has_dur, err, sizeof(err))) {
                return mcp_err_result("%s", err);
            }
            if (has_dur && duration_ms < 0) {
                return mcp_err_result("duration_ms must be >= 0");
            }
            kag_json_t *notes = kag_json_get(args, "notes");
            if (notes && kag_json_is_null(notes)) notes = NULL;
            if (!motif && !ambient && !notes) {
                return mcp_err_result("motif, ambient, or notes is required for action=play");
            }
            /* R2-M28-L2: kag_client_synth strictly rejects > 24 notes and invalid fields. */
            return mcp_reply_result(
                kag_client_synth(&g_client, motif, ambient, has_dur ? duration_ms : -1,
                                 notes, err, sizeof(err)), err);
        }
        return mcp_err_result("unknown synth action: %s", action);
    }

    if (strcmp(name, "face_sense") == 0) {
        int rs = -1, ac = -1, ge = -1, ap = -1;
        if (!arg_strict_opt_bool(args, "room_sync", &rs, err, sizeof(err)) ||
            !arg_strict_opt_bool(args, "acoustic", &ac, err, sizeof(err)) ||
            !arg_strict_opt_bool(args, "gestures", &ge, err, sizeof(err)) ||
            !arg_strict_opt_bool(args, "auto_pause_on_palm", &ap, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        kag_json_t *res = (rs >= 0 || ac >= 0 || ge >= 0 || ap >= 0)
            ? kag_client_sense(&g_client, rs, ac, ge, ap, err, sizeof(err))
            : kag_client_sense_status(&g_client, err, sizeof(err));
        return mcp_reply_result(res, err);
    }

    if (strcmp(name, "face_world") == 0) {
        int act = -1;
        const char *idle_mode = NULL, *scene = NULL;
        if (!arg_strict_opt_bool(args, "active", &act, err, sizeof(err)) ||
            !arg_opt_str(args, "idle_mode", NULL, &idle_mode, err, sizeof(err)) ||
            !arg_opt_str(args, "scene", NULL, &scene, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        kag_json_t *res = (act >= 0 || idle_mode != NULL || scene != NULL)
            ? kag_client_world(&g_client, act, idle_mode, scene, err, sizeof(err))
            : kag_client_world_status(&g_client, err, sizeof(err));
        return mcp_reply_result(res, err);
    }

    if (strcmp(name, "face_scrapbook") == 0) {
        const char *action = "list";
        if (!arg_opt_str(args, "action", "list", &action, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        if (strcmp(action, "list") == 0) {
            return mcp_reply_result(kag_client_scrapbook_list(&g_client, err, sizeof(err)), err);
        }
        if (strcmp(action, "pin") == 0) {
            const char *title = "", *note = "", *source = "screen", *mood = NULL;
            if (!arg_opt_str(args, "title", "", &title, err, sizeof(err)) ||
                !arg_opt_str(args, "note", "", &note, err, sizeof(err)) ||
                !arg_opt_str(args, "source", "screen", &source, err, sizeof(err)) ||
                !arg_opt_str(args, "mood", NULL, &mood, err, sizeof(err))) {
                return mcp_err_result("%s", err);
            }
            return mcp_reply_result(
                kag_client_scrapbook_pin(&g_client, title, note, source, mood, err, sizeof(err)), err);
        }
        if (strcmp(action, "show") == 0) {
            int idx = -1;
            bool has_idx = false;
            const char *cid = NULL;
            if (!arg_opt_int(args, "index", -1, &idx, &has_idx, err, sizeof(err)) ||
                !arg_opt_str(args, "id", NULL, &cid, err, sizeof(err))) {
                return mcp_err_result("%s", err);
            }
            return mcp_reply_result(
                kag_client_scrapbook_show(&g_client, has_idx ? idx : -1, cid, err, sizeof(err)), err);
        }
        if (strcmp(action, "clear") == 0) {
            return mcp_reply_result(kag_client_scrapbook_clear(&g_client, err, sizeof(err)), err);
        }
        if (strcmp(action, "delete") == 0) {
            /* M28-H1 & R2-M28-M1: strict boolean on 'all', strict string on 'id',
             * reject both 'id' key present (even "") and 'all': true, and M28-L2 ID check. */
            bool delete_all = false;
            if (!arg_strict_bool(args, "all", false, &delete_all, err, sizeof(err))) {
                return mcp_err_result("%s", err);
            }
            kag_json_t *id_v = kag_json_get(args, "id");
            const char *card_id = NULL;
            if (id_v && !kag_json_is_null(id_v)) {
                if (!kag_json_is_string(id_v)) {
                    return mcp_err_result("invalid 'id' argument: expected string");
                }
                card_id = kag_json_as_str(id_v, NULL);
            }
            if (delete_all && (card_id != NULL || kag_json_has(args, "id"))) {
                return mcp_err_result("cannot specify both 'id' and 'all': true");
            }
            if (!delete_all && (!card_id || !card_id[0])) {
                return mcp_err_result("scrapbook delete requires 'id' or 'all': true");
            }
            return mcp_reply_result(
                kag_client_scrapbook_delete(&g_client, delete_all ? NULL : card_id,
                                            delete_all, err, sizeof(err)), err);
        }
        if (strcmp(action, "download") == 0) {
            const char *cid = "";
            bool overwrite = false;
            const char *req_path = NULL;
            if (!arg_opt_str(args, "id", "", &cid, err, sizeof(err)) ||
                !arg_strict_bool(args, "overwrite", false, &overwrite, err, sizeof(err)) ||
                !arg_opt_str(args, "save_path", NULL, &req_path, err, sizeof(err))) {
                return mcp_err_result("%s", err);
            }
            if (!kag_validate_scrapbook_id(cid, 24)) {
                return mcp_err_result("invalid scrapbook card id: '%s'", cid);
            }
            char pfx[64];
            snprintf(pfx, sizeof(pfx), "scrapbook-%s", cid);
            char save_path[PATH_MAX];
            if (kag_safe_confined_path(req_path, "kagamian", pfx, "jpg",
                                       overwrite, save_path, sizeof(save_path),
                                       err, sizeof(err)) != 0) {
                return mcp_err_result("%s", err);
            }
            uint8_t *jpeg = NULL;
            size_t jpeg_len = 0;
            if (kag_client_scrapbook_download(&g_client, cid, &jpeg, &jpeg_len, err, sizeof(err)) != 0) {
                return mcp_err_result("%s", err[0] ? err : "scrapbook download failed");
            }
            if (mcp_write_confined_file(save_path, jpeg, jpeg_len, overwrite, err, sizeof(err)) != 0) {
                free(jpeg);
                return mcp_err_result("%s", err);
            }
            kag_json_t *summary = kag_json_object();
            kag_json_obj_set_bool(summary, "ok", true);
            kag_json_obj_set_str(summary, "id", cid);
            kag_json_obj_set_str(summary, "path", save_path);
            kag_json_obj_set_int(summary, "bytes", (int64_t)jpeg_len);
            kag_json_t *out = mcp_image_result(summary, false, jpeg, jpeg_len);
            kag_json_free(summary);
            free(jpeg);
            return out;
        }
        return mcp_err_result("unknown scrapbook action: %s", action);
    }

    if (strcmp(name, "face_hw") == 0) {
        const char *action = "status";
        if (!arg_opt_str(args, "action", "status", &action, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        if (strcmp(action, "status") == 0) {
            return mcp_reply_result(kag_client_hw_status(&g_client, err, sizeof(err)), err);
        }
        if (strcmp(action, "env") == 0) {
            return mcp_reply_result(kag_client_hw_env(&g_client, err, sizeof(err)), err);
        }
        if (strcmp(action, "config") == 0) {
            kag_json_t *cfg_in = kag_json_get(args, "config");
            if (cfg_in && !kag_json_is_null(cfg_in) && !kag_json_is_object(cfg_in)) {
                return mcp_err_result("argument 'config' must be an object");
            }
            kag_json_t *cfg = (cfg_in && kag_json_is_object(cfg_in))
                ? kag_json_clone(cfg_in) : kag_json_object();
            static const char *const bool_keys[] = {
                "servo_enabled", "aura_enabled", "env_enabled", NULL
            };
            for (int i = 0; bool_keys[i]; i++) {
                kag_json_t *inner_v = kag_json_get(cfg, bool_keys[i]);
                if (inner_v && !kag_json_is_bool(inner_v)) {
                    kag_json_free(cfg);
                    return mcp_err_result("config '%s' must be a boolean", bool_keys[i]);
                }
                int bv = -1;
                if (!arg_strict_opt_bool(args, bool_keys[i], &bv, err, sizeof(err))) {
                    kag_json_free(cfg);
                    return mcp_err_result("%s", err);
                }
                if (bv >= 0) kag_json_obj_set_bool(cfg, bool_keys[i], bv != 0);
            }
            static const char *const int_keys[] = {
                "pan_gpio", "tilt_gpio", "aura_gpio", "led_count", "i2c_sda", "i2c_scl", NULL
            };
            for (int i = 0; int_keys[i]; i++) {
                /* P2-11: Validate nested config integer types symmetrically with bool_keys. */
                kag_json_t *inner_v = kag_json_get(cfg, int_keys[i]);
                if (inner_v && !kag_json_is_int(inner_v)) {
                    kag_json_free(cfg);
                    return mcp_err_result("config '%s' must be an integer", int_keys[i]);
                }
                int iv = 0;
                bool pres = false;
                if (!arg_opt_int(args, int_keys[i], 0, &iv, &pres, err, sizeof(err))) {
                    kag_json_free(cfg);
                    return mcp_err_result("%s", err);
                }
                if (pres) kag_json_obj_set_int(cfg, int_keys[i], iv);
            }
            kag_json_t *res = kag_client_hw_config(&g_client, cfg, err, sizeof(err));
            kag_json_free(cfg);
            return mcp_reply_result(res, err);
        }
        if (strcmp(action, "servo") == 0) {
            double pan = 0.0, tilt = 0.0;
            bool has_pan = false, has_tilt = false;
            const char *gesture = NULL;
            int te = -1;
            if (!arg_opt_num(args, "pan_deg", 0.0, &pan, &has_pan, err, sizeof(err)) ||
                !arg_opt_num(args, "tilt_deg", 0.0, &tilt, &has_tilt, err, sizeof(err)) ||
                !arg_opt_str(args, "gesture", NULL, &gesture, err, sizeof(err)) ||
                !arg_strict_opt_bool(args, "track_eyes", &te, err, sizeof(err))) {
                return mcp_err_result("%s", err);
            }
            return mcp_reply_result(
                kag_client_hw_servo(&g_client, has_pan, pan, has_tilt, tilt,
                                    gesture, te, err, sizeof(err)), err);
        }
        if (strcmp(action, "aura") == 0) {
            const char *mode = NULL, *color = NULL;
            int bright = -1;
            bool has_b = false;
            int msync = -1;
            if (!arg_opt_str(args, "mode", NULL, &mode, err, sizeof(err)) ||
                !arg_opt_str(args, "color", NULL, &color, err, sizeof(err)) ||
                !arg_opt_int(args, "brightness", -1, &bright, &has_b, err, sizeof(err)) ||
                !arg_strict_opt_bool(args, "mood_sync", &msync, err, sizeof(err))) {
                return mcp_err_result("%s", err);
            }
            return mcp_reply_result(
                kag_client_hw_aura(&g_client, mode, color, has_b ? bright : -1, msync,
                                   err, sizeof(err)), err);
        }
        return mcp_err_result("unknown hw action: %s", action);
    }

    if (strcmp(name, "face_ruview") == 0) {
        const char *action = "status";
        if (!arg_opt_str(args, "action", "status", &action, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        if (strcmp(action, "status") == 0) {
            return mcp_reply_result(kag_client_ruview_status(&g_client, err, sizeof(err)), err);
        }
        kag_json_t *body = kag_json_object();
        if (strcmp(action, "recalibrate") == 0) {
            kag_json_obj_set_bool(body, "recalibrate", true);
        } else if (strcmp(action, "set") == 0) {
            static const char *const bkeys[] = {
                "active", "sensing", "c6_csi", "udp", "promiscuous", "react_face", "view_3d", "recalibrate"
            };
            for (size_t i = 0; i < sizeof(bkeys) / sizeof(bkeys[0]); i++) {
                int bv = -1;
                if (!arg_strict_opt_bool(args, bkeys[i], &bv, err, sizeof(err))) {
                    kag_json_free(body);
                    return mcp_err_result("%s", err);
                }
                if (bv >= 0) kag_json_obj_set_bool(body, bkeys[i], bv != 0);
            }
            int hz = 0;
            bool has_hz = false;
            if (!arg_opt_int(args, "hz", 20, &hz, &has_hz, err, sizeof(err))) {
                kag_json_free(body);
                return mcp_err_result("%s", err);
            }
            if (has_hz) kag_json_obj_set_int(body, "hz", hz);
        } else {
            kag_json_free(body);
            return mcp_err_result("unknown ruview action: %s", action);
        }
        kag_json_t *res = kag_client_ruview_set(&g_client, body, err, sizeof(err));
        kag_json_free(body);
        return mcp_reply_result(res, err);
    }

    if (strcmp(name, "face_ruview_clear") == 0) {
        int ss = 1;
        if (!arg_strict_opt_bool(args, "stop_sensing", &ss, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        return mcp_reply_result(kag_client_ruview_clear(&g_client, ss != 0, err, sizeof(err)), err);
    }

    if (strcmp(name, "face_launcher") == 0) {
        const char *action = "status";
        if (!arg_opt_str(args, "action", "status", &action, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        if (strcmp(action, "status") == 0) {
            return mcp_reply_result(kag_client_launcher_status(&g_client, err, sizeof(err)), err);
        }
        kag_json_t *body = kag_json_object();
        if (strcmp(action, "open") == 0) {
            kag_json_obj_set_bool(body, "open", true);
        } else if (strcmp(action, "close") == 0) {
            kag_json_obj_set_bool(body, "open", false);
        } else if (strcmp(action, "page") == 0) {
            int page = 0;
            bool has_page = false;
            if (!arg_opt_int(args, "page", 0, &page, &has_page, err, sizeof(err)) || !has_page) {
                kag_json_free(body);
                return mcp_err_result("%s", has_page ? err : "page is required for action=page");
            }
            kag_json_obj_set_int(body, "page", page);
        } else if (strcmp(action, "status_msg") == 0) {
            const char *msg = NULL;
            if (!arg_opt_str(args, "status_msg", NULL, &msg, err, sizeof(err)) || msg == NULL) {
                kag_json_free(body);
                return mcp_err_result("%s", msg == NULL ? "status_msg is required" : err);
            }
            kag_json_obj_set_str(body, "status", msg);
        } else if (strcmp(action, "launch") == 0) {
            const char *id = NULL;
            if (!arg_opt_str(args, "id", NULL, &id, err, sizeof(err)) || id == NULL || id[0] == '\0') {
                kag_json_free(body);
                return mcp_err_result("%s", (id == NULL || id[0] == '\0') ? "id is required for action=launch" : err);
            }
            kag_json_obj_set_str(body, "launch", id);
        } else {
            kag_json_free(body);
            return mcp_err_result("unknown launcher action: %s", action);
        }
        kag_json_t *res = kag_client_launcher_set(&g_client, body, err, sizeof(err));
        kag_json_free(body);
        return mcp_reply_result(res, err);
    }

    if (strcmp(name, "face_launcher_app") == 0) {
        const char *action = "register";
        if (!arg_opt_str(args, "action", "register", &action, err, sizeof(err))) {
            return mcp_err_result("%s", err);
        }
        kag_json_t *body = kag_json_object();
        if (strcmp(action, "heartbeat") == 0) {
            const char *host_name = NULL;
            if (!arg_opt_str(args, "host_name", NULL, &host_name, err, sizeof(err))) {
                kag_json_free(body);
                return mcp_err_result("%s", err);
            }
            kag_json_obj_set_bool(body, "heartbeat", true);
            if (host_name != NULL) kag_json_obj_set_str(body, "host_name", host_name);
        } else if (strcmp(action, "remove") == 0) {
            const char *id = NULL;
            if (!arg_opt_str(args, "id", NULL, &id, err, sizeof(err)) || id == NULL || id[0] == '\0') {
                kag_json_free(body);
                return mcp_err_result("%s", (id == NULL || id[0] == '\0') ? "id is required for action=remove" : err);
            }
            kag_json_obj_set_str(body, "id", id);
            kag_json_obj_set_bool(body, "remove", true);
        } else if (strcmp(action, "register") == 0 || strcmp(action, "update") == 0) {
            const char *id = NULL, *label = NULL, *badge = NULL, *kind = NULL, *icon = NULL, *color = NULL;
            if (!arg_opt_str(args, "id", NULL, &id, err, sizeof(err)) || id == NULL || id[0] == '\0') {
                kag_json_free(body);
                return mcp_err_result("%s", (id == NULL || id[0] == '\0') ? "id is required" : err);
            }
            if (!arg_opt_str(args, "label", NULL, &label, err, sizeof(err)) ||
                !arg_opt_str(args, "badge", NULL, &badge, err, sizeof(err)) ||
                !arg_opt_str(args, "kind", NULL, &kind, err, sizeof(err)) ||
                !arg_opt_str(args, "icon", NULL, &icon, err, sizeof(err)) ||
                !arg_opt_str(args, "color", NULL, &color, err, sizeof(err))) {
                kag_json_free(body);
                return mcp_err_result("%s", err);
            }
            int running = -1;
            if (!arg_strict_opt_bool(args, "running", &running, err, sizeof(err))) {
                kag_json_free(body);
                return mcp_err_result("%s", err);
            }
            kag_json_obj_set_str(body, "id", id);
            if (label != NULL) kag_json_obj_set_str(body, "label", label);
            if (badge != NULL) kag_json_obj_set_str(body, "badge", badge);
            if (kind != NULL) kag_json_obj_set_str(body, "kind", kind);
            if (icon != NULL) kag_json_obj_set_str(body, "icon", icon);
            if (color != NULL) kag_json_obj_set_str(body, "color", color);
            if (running >= 0) kag_json_obj_set_bool(body, "running", running != 0);
        } else {
            kag_json_free(body);
            return mcp_err_result("unknown launcher app action: %s", action);
        }
        kag_json_t *res = kag_client_launcher_app(&g_client, body, err, sizeof(err));
        kag_json_free(body);
        return mcp_reply_result(res, err);
    }

    return mcp_err_result("unknown tool: %s", name);
}

/* ---------- JSON-RPC 2.0 Framing & Dispatch (I-8) ---------- */

static kag_json_t *build_tools_list_array(void) {
    kag_json_t *arr = kag_json_array();
    if (!arr) return NULL;
    for (size_t i = 0; i < k_mcp_tool_count; i++) {
        kag_json_t *t = kag_json_object();
        kag_json_obj_set_str(t, "name", k_mcp_tools[i].name);
        kag_json_obj_set_str(t, "description", k_mcp_tools[i].description);
        char *jerr = NULL;
        kag_json_t *schema = kag_json_parse_str(k_mcp_tools[i].schema_json, &jerr);
        if (!schema) {
            fprintf(stderr, "face-mcp: internal schema parse error for %s: %s\n",
                    k_mcp_tools[i].name, jerr ? jerr : "unknown");
            free(jerr);
            schema = kag_json_object();
        }
        free(jerr);
        kag_json_obj_set(t, "inputSchema", schema);
        kag_json_arr_push(arr, t);
    }
    return arr;
}

static kag_json_t *make_rpc_error(const kag_json_t *id_v, int code, const char *msg) {
    kag_json_t *resp = kag_json_object();
    kag_json_obj_set_str(resp, "jsonrpc", "2.0");
    kag_json_obj_set(resp, "id", id_v ? kag_json_clone(id_v) : kag_json_null());
    kag_json_t *e = kag_json_object();
    kag_json_obj_set_int(e, "code", code);
    kag_json_obj_set_str(e, "message", msg ? msg : "error");
    kag_json_obj_set(resp, "error", e);
    return resp;
}

static kag_json_t *make_rpc_result(const kag_json_t *id_v, kag_json_t *result) {
    kag_json_t *resp = kag_json_object();
    kag_json_obj_set_str(resp, "jsonrpc", "2.0");
    kag_json_obj_set(resp, "id", id_v ? kag_json_clone(id_v) : kag_json_null());
    kag_json_obj_set(resp, "result", result ? result : kag_json_object());
    return resp;
}

static kag_json_t *handle_jsonrpc_line(const char *line, size_t len,
                                       const kag_json_t *cached_tools) {
    while (len > 0 && isspace((unsigned char)line[0])) { line++; len--; }
    while (len > 0 && isspace((unsigned char)line[len - 1])) { len--; }
    if (len == 0) return NULL;

    char *jerr = NULL;
    kag_json_t *req = kag_json_parse(line, len, &jerr);
    if (!req) {
        kag_json_t *resp = make_rpc_error(NULL, -32700, jerr ? jerr : "Parse error");
        free(jerr);
        return resp;
    }
    free(jerr);

    if (!kag_json_is_object(req)) {
        kag_json_free(req);
        return make_rpc_error(NULL, -32600, "Invalid Request: expected JSON object");
    }

    /* F-07: Strict JSON-RPC 2.0 envelope validation.
     * - Require jsonrpc == "2.0"
     * - Separate omitted "id" key (notification) from explicit "id": null (request)
     * - Validate "id" type (string, number, or null only)
     * - Return -32600 for invalid envelopes (even if "id" is omitted)
     * - Suppress output ONLY for valid JSON-RPC 2.0 notifications */
    bool has_id_key = kag_json_has(req, "id");
    kag_json_t *id_v = has_id_key ? kag_json_get(req, "id") : NULL;
    bool id_type_ok = !has_id_key ||
                      (id_v != NULL &&
                       (kag_json_is_string(id_v) || kag_json_is_number(id_v) ||
                        kag_json_is_null(id_v)));

    const kag_json_t *err_id = (has_id_key && id_type_ok) ? id_v : NULL;

    kag_json_t *jrpc_v = kag_json_get(req, "jsonrpc");
    if (!jrpc_v || !kag_json_is_string(jrpc_v) ||
        strcmp(kag_json_as_str(jrpc_v, ""), "2.0") != 0) {
        kag_json_t *resp = make_rpc_error(err_id, -32600,
                                          "Invalid Request: jsonrpc must be \"2.0\"");
        kag_json_free(req);
        return resp;
    }

    if (!id_type_ok) {
        kag_json_t *resp = make_rpc_error(NULL, -32600,
                                          "Invalid Request: id must be string, number, or null");
        kag_json_free(req);
        return resp;
    }

    kag_json_t *method_v = kag_json_get(req, "method");
    if (!method_v || !kag_json_is_string(method_v) || kag_json_as_str(method_v, "")[0] == '\0') {
        kag_json_t *resp = make_rpc_error(err_id, -32600,
                                          "Invalid Request: method must be a non-empty string");
        kag_json_free(req);
        return resp;
    }

    const char *method = kag_json_as_str(method_v, "");
    if (!has_id_key) {
        /* Valid JSON-RPC 2.0 notification (no id key): suppress response. */
        kag_json_free(req);
        return NULL;
    }

    kag_json_t *params = kag_json_get(req, "params");
    kag_json_t *empty_params = NULL;
    if (!params || kag_json_is_null(params)) {
        empty_params = kag_json_object();
        params = empty_params;
    } else if (!kag_json_is_object(params)) {
        kag_json_t *resp = make_rpc_error(id_v, -32602, "Invalid params: expected JSON object");
        kag_json_free(req);
        return resp;
    }

    kag_json_t *resp = NULL;
    if (strcmp(method, "initialize") == 0) {
        kag_json_t *result = kag_json_object();
        kag_json_obj_set_str(result, "protocolVersion", MCP_PROTOCOL_VERSION);
        kag_json_t *caps = kag_json_object();
        kag_json_obj_set(caps, "tools", kag_json_object());
        kag_json_obj_set(result, "capabilities", caps);
        kag_json_t *info = kag_json_object();
        kag_json_obj_set_str(info, "name", MCP_SERVER_NAME);
        kag_json_obj_set_str(info, "version", MCP_SERVER_VERSION);
        kag_json_obj_set(result, "serverInfo", info);
        resp = make_rpc_result(id_v, result);
    } else if (strcmp(method, "ping") == 0) {
        resp = make_rpc_result(id_v, kag_json_object());
    } else if (strcmp(method, "tools/list") == 0) {
        kag_json_t *result = kag_json_object();
        kag_json_obj_set(result, "tools", kag_json_clone(cached_tools));
        resp = make_rpc_result(id_v, result);
    } else if (strcmp(method, "tools/call") == 0) {
        /* F-08: Require present non-empty string params.name, else return -32602. */
        kag_json_t *name_v = kag_json_get(params, "name");
        const char *tool_name = "";
        bool bad_params = false;
        if (!name_v || !kag_json_is_string(name_v)) {
            bad_params = true;
        } else {
            tool_name = kag_json_as_str(name_v, "");
            if (tool_name[0] == '\0') bad_params = true;
        }
        kag_json_t *targs = kag_json_get(params, "arguments");
        kag_json_t *empty_args = NULL;
        if (!targs || kag_json_is_null(targs)) {
            empty_args = kag_json_object();
            targs = empty_args;
        } else if (!kag_json_is_object(targs)) {
            bad_params = true;
        }
        if (bad_params) {
            resp = make_rpc_error(
                id_v, -32602,
                "Invalid params: name must be a non-empty string and arguments must be object");
        } else {
            kag_json_t *res = call_tool(tool_name, targs);
            resp = make_rpc_result(id_v, res);
        }
        kag_json_free(empty_args);
    } else {
        char emsg[256];
        snprintf(emsg, sizeof(emsg), "Method not found: %s", method);
        resp = make_rpc_error(id_v, -32601, emsg);
    }

    kag_json_free(empty_params);
    kag_json_free(req);
    return resp;
}

static void send_rpc_response(const kag_json_t *resp) {
    char *s = kag_json_stringify(resp);
    if (!s) return;
    fputs(s, stdout);
    fputc('\n', stdout);
    fflush(stdout);
    free(s);
}

static void print_usage(void) {
    puts(
        "usage: face-mcp [OPTIONS]\n"
        "\n"
        "Pure-C11 MCP stdio JSON-RPC 2.0 server for Kagamian (v" MCP_SERVER_VERSION ").\n"
        "\n"
        "Options:\n"
        "  --host HOST                 Hostname or IP (env: FACE_HOST, KAGAMIAN_HOST; default: kagamian.local)\n"
        "  --port, --tcp-port PORT     TCP JSON-RPC port (default: 5555)\n"
        "  --http-port PORT            HTTP / WebSocket port (default: 80)\n"
        "  --display-port PORT         Display WS port (default: 83)\n"
        "  --token TOKEN               Bearer auth token (env: FACE_TOKEN, KAGAMIAN_TOKEN)\n"
        "  --timeout SECONDS           Request timeout in seconds (default: 20.0)\n"
        "  -h, --help                  Show this help and exit"
    );
}

int main(int argc, char **argv) {
    (void)signal(SIGPIPE, SIG_IGN);

    const char *host = env_first("FACE_HOST", "KAGAMIAN_HOST");
    if (!host) host = KAG_DEFAULT_HOST;

    uint16_t tcp_port = KAG_DEFAULT_TCP_PORT;
    const char *env_tcp = env_first("FACE_TCP_PORT", "KAGAMIAN_TCP_PORT");
    if (env_tcp) (void)parse_port_strict(env_tcp, &tcp_port);

    uint16_t http_port = KAG_DEFAULT_HTTP_PORT;
    const char *env_http = env_first("FACE_HTTP_PORT", "KAGAMIAN_HTTP_PORT");
    if (env_http) (void)parse_port_strict(env_http, &http_port);

    const char *env_disp = env_first("FACE_DISPLAY_PORT", "KAGAMIAN_DISPLAY_PORT");
    if (env_disp) (void)parse_port_strict(env_disp, &g_display_port);

    const char *token = env_first("FACE_TOKEN", "KAGAMIAN_TOKEN");
    if (!token) token = "";

    int timeout_ms = 20000;

    for (int i = 1; i < argc; i++) {
        const char *val = NULL;
        int m;
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage();
            return 0;
        }
        if ((m = match_opt_val("--host", &i, argc, argv, &val)) != 0) {
            if (m < 0) { fprintf(stderr, "face-mcp: --host requires a value\n"); return 1; }
            host = val;
        } else if ((m = match_opt_val("--port", &i, argc, argv, &val)) != 0 ||
                   (m = match_opt_val("--tcp-port", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_port_strict(val, &tcp_port)) {
                fprintf(stderr, "face-mcp: invalid --port/--tcp-port\n");
                return 1;
            }
        } else if ((m = match_opt_val("--http-port", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_port_strict(val, &http_port)) {
                fprintf(stderr, "face-mcp: invalid --http-port\n");
                return 1;
            }
        } else if ((m = match_opt_val("--display-port", &i, argc, argv, &val)) != 0) {
            if (m < 0 || !parse_port_strict(val, &g_display_port)) {
                fprintf(stderr, "face-mcp: invalid --display-port\n");
                return 1;
            }
        } else if ((m = match_opt_val("--token", &i, argc, argv, &val)) != 0) {
            if (m < 0) { fprintf(stderr, "face-mcp: --token requires a value\n"); return 1; }
            token = val;
        } else if ((m = match_opt_val("--timeout", &i, argc, argv, &val)) != 0) {
            double sec = 0.0;
            if (m < 0 || !parse_double_strict(val, &sec) ||
                !seconds_to_ms_bounded(sec, 0.1, 86400.0, &timeout_ms)) {
                fprintf(stderr, "face-mcp: invalid --timeout\n");
                return 1;
            }
            if (timeout_ms < 100) timeout_ms = 100;
        } else {
            fprintf(stderr, "face-mcp: unknown option: %s\n", argv[i]);
            return 1;
        }
    }

    kag_client_init(&g_client, host, tcp_port, http_port, token, timeout_ms);
    find_presets_dir(g_presets_dir, sizeof(g_presets_dir));

    kag_json_t *cached_tools = build_tools_list_array();
    if (!cached_tools) {
        fprintf(stderr, "face-mcp: out of memory building tool list\n");
        kag_client_close(&g_client);
        return 1;
    }

    char *line = NULL;
    size_t cap = 0;
    ssize_t nread;
    while ((nread = getline(&line, &cap, stdin)) >= 0) {
        if ((size_t)nread > MCP_MAX_LINE_BYTES) {
            kag_json_t *err_resp = make_rpc_error(NULL, -32700, "JSON-RPC line exceeds size limit");
            if (err_resp) {
                send_rpc_response(err_resp);
                kag_json_free(err_resp);
            }
            continue;
        }
        kag_json_t *resp = handle_jsonrpc_line(line, (size_t)nread, cached_tools);
        if (resp) {
            send_rpc_response(resp);
            kag_json_free(resp);
        }
    }

    free(line);
    kag_json_free(cached_tools);
    kag_client_close(&g_client);
    return 0;
}

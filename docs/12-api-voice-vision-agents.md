# 12. API, Voice, Vision, Mind/Canvas, Synth/Sense, World/Scrapbook, Expansion & Agent Reference

Complete reference for driving the **Kagamian** firmware (`firmware/face/`,
Milestones 1–29) over USB, Wi-Fi, or wired Ethernet (`kagamian.local`).

See [../README.md](../README.md) for the project overview,
[11-custom-faces.md](11-custom-faces.md) for custom face packs, dual-slot
persistence, UTF-8/icons, and animations, and
[../benchmarks/README.md](../benchmarks/README.md) for benchmark results.

---

## Network Ports & Authentication

LWIP socket capacity is configured at **`CONFIG_LWIP_MAX_SOCKETS=28`** to
accommodate concurrent `:80`, `:81`, `:82`, `:83`, and `:5555` listeners plus
active clients cleanly.

| Port | Protocol | Purpose |
| --- | --- | --- |
| `:80` | HTTP + WebSocket | Embedded zero-CDN dark-glass dashboard (`GET /`), REST API (`/api/*`), control/event WebSocket (`/ws`) |
| `:81` | HTTP MJPEG | Dedicated live camera stream (`/stream`), up to 2 concurrent clients on the shared camera hub |
| `:82` | Binary WebSocket | Full-duplex 16 kHz PCM16 voice stream (`/ws/voice`) with playback reference & barge-in (`VCVA`) |
| `:83` | Binary WebSocket | Live inbound display stream (`/ws/display`) with HW JPEG + PPA fullscreen/PiP compositor (`VCSD`) |
| `:5555` | TCP JSON-lines | Low-latency line-delimited JSON commands (and plain-word shorthand) + unsolicited events |
| `:5005` | UDP binary | Optional RuView Wi-Fi CSI mesh listener (ADR-018/039/069/063, disabled by default; **unauthenticated** — enable only on trusted LANs) |

**Authentication (opt-in, disabled by default for home LAN):**

- Token management is performed via `POST /api/auth` or USB console
  `auth [status|set TOKEN|clear]` (persisted in NVS namespace `face_auth`;
  NVS read/clear errors fail closed rather than silently disabling auth).
  TCP `{"cmd":"auth","token":"..."}` authenticates that TCP session only.
- Once enabled, all mutating, media, and full telemetry endpoints accept any of:
  - `Authorization: Bearer <token>` header
  - `X-Face-Token: <token>` header
  - `?token=<token>` query parameter (for browser `<img>`, `<audio>`, and WebSocket URLs)
- Unauthenticated `GET /api/info` returns minimal discovery JSON only
  (`{"ok":true,"version":"...","partition":"...","auth_enabled":true,"boot_healthy":...}`)
  without Wi-Fi SSID, prompt, widget, agent, display caption, or presence
  details; authenticated `GET /api/info` returns the full telemetry payload.
- Enabling, rotating, or clearing the token bumps a monotonic generation
  counter (`s_auth_gen`) and immediately invalidates pre-existing or stale
  TCP `:5555` and WebSocket `/ws` sessions (and aborts active `:82`/`:83`
  streams).
- Token comparison is constant-time (`net_auth_verify()`). Passing an empty
  token (`""`) to `POST /api/auth` (while authenticated) or running `auth clear`
  on USB disables auth again (after NVS erase+commit succeeds).

---

## HTTP REST & WebSocket Endpoints (`:80`)

### Core Control, Dashboard & Telemetry

| Method | Path | Description |
| --- | --- | --- |
| `GET` | `/` | Zero-CDN dark-glass Web Dashboard (`web/index.html`, `24,450 B`, embedded via `EMBED_TXTFILES`) |
| `GET` | `/ws` | Control & unsolicited event WebSocket (`ws_post_handshake_cb` listener registration) |
| `GET` | `/api/info` | Full JSON telemetry (`fps`, `draw_us`, `free_psram_kb`, `privacy`, `vision`, `voice`, `display`, `prompt`, `widget`, `agent`, `mind_active`, `canvas_active`, `world_active`, `synth_active`, `scrapbook`, `sense`, `hw`, `wifi`, `ethernet`, `clock`, `clients`, `partition`, `boot_healthy`, `stream_port`, `voice_port`, `display_port`); returns minimal discovery JSON only when auth is enabled and request is unauthenticated |
| `POST` | `/api/cmd` | Execute one `face_proto` JSON or plain-text command |
| `POST` | `/api/auth` | Set (`4..95` chars) or clear (`""`) optional Bearer token |
| `GET` | `/api/screenshot` | Current `1024 × 600` screen JPEG (works live during Camera Mirror Mode) |
| `POST` | `/api/ota` | 3-phase PSRAM-buffered animated firmware upload (`?rollback_test=1` arms one-shot rollback test) |

### Screen Settings, Clock & Power

| Method | Path | Description |
| --- | --- | --- |
| `GET` | `/api/settings` | Read `brightness`, `volume`, `sound`, `timeout_s`, `sleeping`, `hud_open`, `auth_enabled` |
| `POST` | `/api/settings` | Strict typed patch (`brightness` `5..100`, `volume` `0..100`, `timeout_s` `0..86400`, `sound`, `hud`, `sleep`, `wake`); persists to NVS `face_prefs` |
| `GET` | `/api/clock` | Read SNTP sync status, local time, POSIX `tz`, overlay flag, and night-dim schedule |
| `POST` | `/api/clock` | Strict typed patch (`tz`, `overlay`, `night_enabled`, `night_start`, `night_end`, `night_brightness`); persists to NVS `face_clock` |
| `GET` | `/api/battery` | Force a fresh `GPIO53` (`ADC2_CH4`) sample and return `present`, smoothed `voltage_mv`, `instant_mv`, monotonic `percent`, `charging`, `raw`, `adc_mv`, `cali`, `rtc_retained`, `boot_epoch`, and external `rtc` (`present`, `chip`, `addr`, `vlf`, `epoch`) |
| `GET` | `/api/i2c` | Scan shared onboard I²C bus (`GPIO7`/`GPIO8`, `0x03..0x77`) and report detected addresses plus external RTC status (`chip`, `addr`, `vlf`, `synced_boot`, `epoch`) |

### Camera Hub, Mirror Mode & Anonymous Vision (M17)

| Method | Path | Description |
| --- | --- | --- |
| `GET` | `/api/snapshot` | Still `1288 × 728` JPEG from the shared camera hub (coexists with Mirror, MJPEG & Vision) |
| `GET` | `/api/stream` | `302 Found` redirect to `http://<request-host>:81/stream` |
| `POST` | `/api/mirror` | Set or toggle on-device Camera Mirror Mode (`{"enabled":true\|false}`; omit body to toggle) |
| `GET` | `/api/vision` | Vision status (`enabled`, `eye_contact`, `present`, `x`, `y`, `confidence`, `attention_count`, `last_attention`, `consumers`) |
| `POST` | `/api/vision` | Strict typed patch (`enabled`, `eye_contact`) for anonymous presence, eye-contact & proactive attention; omitting `enabled` while patching `eye_contact` preserves current `enabled` state (only toggles when body has neither key) |

### Audio, PTT & Full-Duplex Voice (M16)

| Method | Path | Description |
| --- | --- | --- |
| `GET` | `/api/mic` | Blocking mono 16-bit 44.1 kHz WAV recording (`?ms=50..3000`, O(1) chunked capture) |
| `POST` | `/api/mic/start` | Start non-blocking push-to-talk recording session (`?max_ms=500..10000`) |
| `POST` | `/api/mic/stop` | Stop push-to-talk session and return recorded `audio/wav` |
| `POST` | `/api/speak` | Play WAV with live RMS lip-sync (`?async=1&text=&face=&style=&ms=`); `async=1` runs on Core-0 `audio_tx` worker and preempts prior audio |
| `POST` | `/api/speak/stop` | Immediately stop active WAV playback (barge-in) |
| `GET` | `/api/voice` | Full-duplex voice WS `:82` status (`active`, `port`, `ref`, `gen`, `rx_frames`, `tx_frames`, `stale_dropped`, `underruns`, `overruns`, `barge_ins`) |

### Inbound Display Stream, Interactive Prompts & Native Widgets (M19–M21)

| Method | Path | Description |
| --- | --- | --- |
| `GET` | `/api/display` | Live inbound display stream (`:83/ws/display`) status (`active`, `port`, `pip`, `dismiss_on_touch`, `frames`, `dropped`, `width`, `height`, `fps`, `caption`) |
| `GET` | `/api/prompt` | Active touch prompt card status (`active`, `presented`, `id`, `title`, `body`, `timeout_ms`, `remaining_ms`, `buttons`, `button_centers`) |
| `POST` | `/api/prompt` | Show centered interactive dark-glass prompt card (`title`, `body`, `buttons` `1..4` with `primary`\|`success`\|`danger`\|`neutral`, `prompt_id`/`id`, `timeout_ms`) |
| `POST` | `/api/prompt/clear` | Dismiss active prompt card immediately |
| `GET` | `/api/widget` | Active native widget status (`active`, `kind`, `title`, `subtitle`, `value`, `ttl_ms`, `remaining_ms`, `items`) |
| `POST` | `/api/widget` | Show docked dark-glass widget (`kind`: `progress`\|`checklist`\|`metrics`, `title`, `subtitle`, `value` `0..100`, `items` `0..6`, `ttl_ms`) without obscuring the face's eyes |
| `POST` | `/api/widget/clear` | Dismiss active native widget immediately |

### Ephemeral Media, Custom Face Packs & MicroSD

| Method | Path | Description |
| --- | --- | --- |
| `POST` | `/api/media` | Show temporary JPEG, raw GIF, or `VCAF` animation (`?ms=&pip=1\|0&caption=&after_face=&after_say=&after_ms=&dismiss_on_touch=`); `pip=1` renders media in the left `656×540` viewport beside the live docked `320×320` face |
| `POST` | `/api/media/clear` | Immediately dismiss active media and free PSRAM |
| `GET` | `/api/pack` | Active face pack summary + dual-slot A/B SPIFFS storage stats |
| `POST` | `/api/pack` | Hot-load custom face pack JSON (`<= 48 KB`, `?persist=1\|0`; validates JSON before activating A/B slot) |
| `POST` | `/api/pack/reset` | Clear saved pack slots and revert to `classic` |
| `GET` | `/api/sd` | MicroSD mount status & directory listing (`?dir=/`) |
| `GET`/`POST`/`DELETE` | `/api/sd/file` | Read, atomic write, or delete a file on `/sdcard` (`?path=...`) |
| `POST` | `/api/sd/play` | Play an image/GIF/VCAF stored on `/sdcard` (`?path=...&ms=...`) |
| `POST` | `/api/sd/load_pack` | Load a face pack JSON stored on `/sdcard` (`?path=...&persist=1\|0`) |

### Glass Mind & Swarm Terrarium (M23)

| Method | Path | Description |
| --- | --- | --- |
| `GET` | `/api/mind` | Active graph/terrarium status (`active`, `mode`, `title`, `nodes[]` with rendered pixel `x`/`y`, `edges[]`, `packets[]`; `32 KB` PSRAM JSON buffer) |
| `POST` | `/api/mind` | Display or patch (`"patch": true`) a Glass Mind thought-graph (`mode: "mind"`) or Swarm Terrarium (`mode: "swarm"`) with up to `24` nodes (`root`/`file`/`idea`/`hypothesis`/`finding`/`deadend`/`agent`; states `active`/`done`/`dim`/`pinned`/`alert`/`working`/`waiting`/`stalled`/`error`), `40` directed edges (`explore`/`link`/`conflict`/`packet`), and `12` live flying packets; `mode: "none"\|"off"` clears |
| `POST` | `/api/mind/clear` | Immediately close Glass Mind / Swarm Terrarium and restore the face |

### Shared Tactile Canvas & Desk Vision Annotation (M24)

| Method | Path | Description |
| --- | --- | --- |
| `GET` | `/api/canvas` | Active canvas status (`active`, `mode`, `title`, `has_photo`, `ink`, `user_strokes`, `ai_strokes`, `callouts`) |
| `POST` | `/api/canvas` | Open/update Shared Tactile Canvas (`mode: "draw"\|"annotate"\|"none"`, `title`, `ink`, `clear_user`, `clear_ai`, `clear_callouts`, up to `32` animated `ai_strokes`, and up to `16` spatial `callouts`: `arrow`/`box`/`circle`/`pin`) |
| `POST` | `/api/canvas/clear` | Dismiss canvas and release any frozen `s_canvas_bg` photo buffer in PSRAM |
| `GET` | `/api/canvas/export` | Export full JSON of user finger strokes, AI strokes, callouts, and viewport geometry (`24 KB` PSRAM buffer) |
| `POST` | `/api/desk/look` | Capture a live `1288 × 728` OV02C10 ISP frame into an RGB565 `annotate` backdrop (`title`, `prompt`), wait up to `200 ms` for Core-1 presentation (`M28-M11`), and return photo dimensions/bytes + canvas status |

### Procedural Expressive Audio Synth (M25)

| Method | Path | Description |
| --- | --- | --- |
| `GET` | `/api/synth` | Active synth status (`active`, `mode`, `name`, `remaining_ms`) |
| `POST` | `/api/synth` | Start one of 10 named motifs (`curious`, `eureka`, `success`, `fail`, `thinking`, `greeting`, `warning`, `celebrate`, `listening`, `sleepy`), one of 3 ambient soundscapes (`rain`, `lofi_hum`, `hearth` with `duration_ms`, or `none`/`off`), or `1..24` custom `notes[]` (`wave`: `sine`/`tri`/`fm`/`marimba`/`chord`/`noise`, `freq`, `freq_end`, `ms`, `amp`, `delay_ms`, `attack_ms`, `release_ms`, `fm_ratio`, `fm_index`, `chord_mode`: `maj9`/`maj`/`min7`/`sus2`; `> 24` notes rejected with HTTP `400`, `R2-M28-L2`); returns `409 Conflict` if duplex voice is active |
| `POST` | `/api/synth/stop` | Immediately stop active synth playback (`stopped: true`, unified playback/cancel generation guard) |

### Living Room Sense (M26)

| Method | Path | Description |
| --- | --- | --- |
| `GET` | `/api/sense` | Sense configuration & live telemetry (`room_sync`, `acoustic`, `gestures`, `auto_pause_on_palm`, `room_luma`, `room_mood`, `target_brightness`, `warmth`, `kelvin`, `ambient_db`, `noisy_env`, `last_cue`, `cue_count`) |
| `POST` | `/api/sense` | Patch any subset of `room_sync`, `acoustic`, `gestures`, `auto_pause_on_palm` booleans (`acoustic: true` drives the unhideable red `MIC` privacy badge; `room_sync`/`gestures` read camera luma/palm/nod cues via shared `cam_hub`) |

### Living Desk World & Physical Scrapbook (M27)

| Method | Path | Description |
| --- | --- | --- |
| `GET` | `/api/world` | Desk World diorama status (`active`, `idle_mode`: `sleep`\|`world`, `scene`: `bangkok`\|`garden`\|`cosmos`, `companion`, `hour`, `minute`) |
| `POST` | `/api/world` | Activate/deactivate Desk World (`active`), switch scene (`bangkok`, `garden`, `cosmos`), or configure runtime idle behavior (`idle_mode: "sleep"\|"world"`, runtime-only — defaults to `"sleep"` on boot, not NVS-persisted) |
| `GET` | `/api/scrapbook` | List pinned memory cards (`backend`: `"sdcard"` or `"spiffs"`, `max_cards`, `count`, `showing`, `current_idx`, `cards[]`; `32 KB` PSRAM JSON buffer) |
| `POST` | `/api/scrapbook/pin` | Capture & pin a card from `source: "screen"` (default) or `"camera"` with `title`, `note`, `mood`; writes atomically to MicroSD (up to 64 cards) or SPIFFS fallback (up to 4 cards) |
| `POST` | `/api/scrapbook/show` | Open full-screen Polaroid carousel viewer by `id` or `index` (left/right arrows, swipe/tap navigation, `EXIT` pill) |
| `POST` | `/api/scrapbook/clear` | Close Polaroid viewer and free decoded preview PSRAM |
| `POST` | `/api/scrapbook/delete` | Delete one card (`{"id": "..."}`) or all cards (`{"all": true}`); passing both `id` (even `""`) and `all: true` is rejected with HTTP `400` (`M28-H1` / `R2-M28-M1`) |
| `GET` | `/api/scrapbook/img` | Fetch raw `image/jpeg` for an indexed card (`?id=<card_id>`) |

### Opt-In Hardware Expansion (M28)

| Method | Path | Description |
| --- | --- | --- |
| `GET` | `/api/hw` | Hardware expansion status for `servo`, `aura`, and `env` subsystems (all default `enabled: false`; zero GPIO touch while disabled) |
| `POST` | `/api/hw/config` | Configure & optionally NVS-persist (`save_nvs`, default `true`) opt-in pins & enable flags for `servo` (`pan_gpio`, `tilt_gpio`, `track_eyes`), `aura` (`gpio`, `led_count`), and `env` (`sda_gpio`, `scl_gpio`); rejects invalid, duplicate, or board-reserved GPIOs with HTTP `400` (`M28-H2`) |
| `POST` | `/api/hw/servo` | Command pan-tilt servo neck (`pan_deg` `-60..60`, `tilt_deg` `-30..30`, `track_eyes`, or `gesture`: `center`/`nod`/`shake`/`curious`/`privacy_bow`); returns `409 Conflict` while disabled |
| `POST` | `/api/hw/aura` | Control WS2812 desk bias-light aura (`mode`: `off`/`solid`/`breathe`/`pulse`/`mood_sync`, `color: "#RRGGBB"`, `brightness` `0..255`, `mood_sync`); returns `409 Conflict` while disabled |
| `GET` | `/api/hw/env` | Read optional I2C environmental sensor (SCD41 CO₂/temp/RH or BME280 temp/RH/pressure); returns graceful `{"ok":true,"enabled":false,"detected":false}` when disabled or unplugged |

### Wi-Fi Vision / RuView CSI & ESP32-C6 OTA (M29)

Onboard ESP32-C6 CSI and UDP `:5005` ingestion are **disabled by default** at
boot (lazy ~`186 KB` PSRAM for `s_ruview` + `s_ruview_snap`, allocated only while `active || sensing`).
> **Security note:** UDP `:5005` is unauthenticated by design; only enable
> `udp: true` (especially external `VITALS`/`FUSED` frames) on a trusted LAN.

| Method | Path | Description |
| --- | --- | --- |
| `GET` | `/api/ruview` | Returns `{"ok":true,"ruview":{...},"bridge":{...}}` with `view_3d`, `pose_stream`, `frames_pose`, presence, occupancy, breathing/heart-rate estimates, fall alert, `frames_c6`/`frames_udp`, `pps`, `nodes[]`, and sibling `bridge` telemetry (`c6_fw_version`, `c6_csi_ready`, `c6_frames_tx`, `c6_drops`, `udp_running`) |
| `POST` | `/api/ruview` | Control RuView 3D/2D visualizer & sensing (`active`, `sensing`, `c6`, `udp`, `hz` `5..25`, `promiscuous`, `react_face`, `view_3d` or `view: "3d"\|"2d"`, `recalibrate`) |
| `POST` | `/api/ruview/clear` | Dismiss the RF radar overlay and optionally stop sensing (`stop_sensing`, default `true`) to release PSRAM |
| `GET` | `/api/ota/c6` | Read onboard ESP32-C6 firmware version, `c6_csi_ready`, CSI stats, and OTA state |
| `POST` | `/api/ota/c6` | Upload custom ESP32-C6 `network_adapter.bin` (`65,536..1,966,080 B`) over SDIO OTA to the ESP32-C6 coprocessor (`firmware/c6-csi-slave/`) |

#### `POSE3D` UDP `:5005` Wire Format (`0xC5110006`)

Optional host-fed 17-keypoint COCO 3D skeleton stream (`FACE_RUVIEW_MAGIC_POSE3D`,
little-endian, **5 s stale expiry** back to onboard CSI silhouettes):

- **Header (`16 B`):** `magic` (`u32 = 0xC5110006` @ `0`), `node_id` (`u8` @ `4`),
  `n_persons` (`u8`, `0..4` @ `5`), `flags` (`u8`: bit `0` = present, bit `1` =
  fall alert @ `6`), reserved (`u8` @ `7`), `seq` (`u32` @ `8`), `timestamp_ms`
  (`u32` @ `12`).
- **Per-person record (`106 B × n_persons`):** `person_id` (`u8` @ `0`),
  `confidence` (`u8`, `0..100` @ `1`), `posture` (`u8`, `0..3`, `2` = fallen @ `2`),
  pad (`u8` @ `3`), followed by `17` joints × `(x_mm, y_mm, z_mm)` as `int16_t`
  millimeters (`6 B` per joint, total frame length `16 + N * 106` bytes; see
  `face_ruview_ingest_packet()` in `face_ruview.c` and
  `tools/c/face_ruview.c --pose3d`). Ingestion normalizes `x, z / 2000.0`
  (clamped `[-1.0, 1.0]`) and `y / 1500.0` (clamped `[0.0, 1.45]`); rendering
  additionally clamps `x, z ∈ [-1.15, 1.15]` and `y ∈ [0.0, 1.45]`.

### Kagamian OS App Launcher (2-Way On-Device + Host)

The top-right `[ ⊞ ]` pill opens a paginated 4×3 dark-glass grid
(`face_launcher`, `12` built-in + up to `4` dynamically registered host apps).
Local/hybrid tiles launch on-device immediately; host tiles emit
`app_launch` events to `tools/bin/face-os` over TCP `:5555`. Apps launched from
the grid return automatically to the launcher on exit (emitting `app_close`),
`synth` and `vision` toggle in place with a status toast, empty `scrapbook`
stays in the launcher, opening `mind` standalone displays a live 7-node
system graph with streaming packets (handed off cleanly once an external agent
pushes nodes), and tapping `desk_look` opens a live unmirrored camera
viewfinder (`SNAP & ANNOTATE` freezes into `face_canvas` annotate mode; `EXIT`
returns to the launcher; `POST /api/desk/look` remains an immediate capture).
Tapping `controls` (or opening Controls from the top-right gear pill) renders
the dedicated full-screen opaque OS Controls page (`face_hud_page.c`) with
Brightness/Volume sliders, Screen Timeout + `IDLE: SLEEP / WORLD`, 2×2 Quick
Toggles (`AUTO SOUND`, `CLOCK BAR`, `NIGHT DIM`, `VISION AI`), live device &
network status, and a 5-button bottom dock — staying open until dismissed
(`< APPS` / `DONE`).

| Method | Path | Description |
| --- | --- | --- |
| `GET` | `/api/launcher` | Returns `{"ok":true,"launcher":{open,page,count,host_connected,host_name,status_msg,apps[]}}` |
| `POST` | `/api/launcher` | Control launcher (`open`, `page`, `status`, `launch` `<id>`) |
| `POST` | `/api/launcher/apps` | Host heartbeat (`heartbeat: true`, `host_name`), dynamic app upsert (`id`, `label`, `badge`, `kind`, `icon`, `color`, `running`), or custom app removal (`id`, `remove: true`) |

---

## Unified `face_proto` Commands & Events

All transports (USB serial, TCP `:5555`, WebSocket `/ws`, `POST /api/cmd`) share
the same pure-C99 parser in
[face_proto.c](../firmware/face/components/face_proto/face_proto.c).

### Commands

| Category | JSON `cmd` (aliases) | Plain-text shorthand |
| --- | --- | --- |
| Face | `express` (`face`), `mood`, `look`, `talk`, `blink`, `faces`, `state`, `poke` | `happy`, `face NAME [INT] [MS]`, `mood NAME`, `look X Y`, `talk LVL`, `blink` |
| Packs & Anim | `animate` (`anim`), `stop_anim`, `animations` (`anims`), `pack` | `animate NAME [LOOPS]`, `stopanim`, `anims`, `pack [reset]` |
| Speech & Media | `say` (`text`), `clear_text`, `clear_media`, `media_state` (`media`) | `say TEXT`, `cleartext`, `clearmedia` |
| Audio | `sound`, `chime`, `tone`, `volume`, `play` (`playwav`), `mic`, `stop_speak` (`shush`) | `sound [on\|off]`, `chime NAME`, `tone [HZ] [MS]`, `volume N`, `mic [MS]`, `stopspeak` |
| Display & Power | `brightness` (`bl`), `screen` (`power`, `display`), `hud`, `timeout`, `sleep`, `wake` | `bl N`, `hud [on\|off]`, `timeout [SEC\|off]`, `sleep`, `wake` |
| Camera & Vision | `snapshot` (`photo`), `screenshot` (`shot`), `mirror`, `vision` (`presence`) | `photo`, `shot`, `mirror [on\|off]`, `vision [on\|off\|status]` |
| Voice & Agents | `voice`, `activity`, `perform`, `personality` (`profile`), `agents` (`release`) | `voice`, `profile [NAME]`, `agents [clear]`, `activity STATE [SRC] [PRIO]` |
| Stream & Cards | `prompt`, `widget`, `display_stream` (`display`) | `prompt ...`, `widget ...`, `display` |
| Mind, Canvas & Desk (USB) | REST `/api/mind*`, `/api/canvas*`, `/api/desk/look`, `/api/synth*`, `/api/sense`, `/api/world`, `/api/scrapbook*`, `/api/hw*`, `/api/ruview*`, `/api/ota/c6`, `/api/launcher*` | `mind [clear]`, `canvas [draw\|clear]`, `synth [MOTIF\|ambient NAME [MS]\|stop]`, `sense [room_sync\|acoustic\|gestures\|palm on\|off]`, `world [on\|off\|scene NAME\|idle sleep\|world]`, `scrapbook [pin\|show\|clear\|delete ID\|all]`, `hw [env]`, `ruview [on\|off\|sense\|stop\|3d\|2d\|recal\|c6]`, `launcher [on\|off\|status\|launch ID]` |
| System & Net | `stats` (`fps`, `info`), `eth`, `clock` (`time`), `sd`, `ota`, `ping`, `restart`, `auth` | `stats`, `eth`, `clock`, `battery`, `sd [ACTION]`, `ota`, `auth [set TOK\|clear]` |

> **`/api/info` battery & RTC fields:** `battery` includes `present`, smoothed
> `voltage_mv`, `instant_mv`, monotonic `percent`, `charging`, `raw`, `adc_mv`,
> and `cali`. `clock` includes `rtc_retained`, `boot_epoch`, `rtc_present`,
> `rtc_chip`, `rtc_vlf`, and `rtc_epoch`.

### Unsolicited Events (TCP `:5555` & WebSocket `/ws`)

Every event carries a monotonic `seq` number and is dispatched on a dedicated
async broadcaster (`evt_bcast_task`) so blocking TCP commands never stall UI
events. Lifecycle events (`touch_up`, `touch_hold`, `media_done`, `presence`,
`prompt_reply`, `attention`, `mind_tap`, `canvas_send`, `sense`) use priority
eviction so they are never dropped silently under burst load:

```json
{"event":"touch","x":512,"y":300,"count":1,"zone":"face","seq":41}
{"event":"touch_hold","x":512,"y":300,"count":1,"zone":"face","ms":720,"seq":42}
{"event":"touch_up","x":512,"y":300,"count":1,"zone":"face","ms":1450,"seq":43}
{"event":"media_done","reason":"expired","seq":44}
{"event":"presence","present":true,"x":-0.18,"y":0.05,"confidence":0.81,"seq":45}
{"event":"prompt_reply","id":"qa-tap-1","button":"ship","label":"✅ Ship","timed_out":false,"seq":46}
{"event":"attention","kind":"wave","x":-0.12,"y":0.04,"motion":0.285,"confidence":0.76,"seq":47}
{"event":"mind_tap","node":"ppa","action":"tap","pinned":true,"seq":48}
{"event":"canvas_send","mode":"annotate","strokes":2,"points":64,"has_photo":true,"seq":49}
{"event":"sense","kind":"double_clap","source":"acoustic","confidence":0.92,"ambient_db":-48.6,"room_mood":"dim","seq":50}
{"event":"ruview","kind":"presence","present":true,"n_persons":1,"fall_alert":false,"breathing_bpm":15.8,"heartrate_bpm":71.2,"motion_energy":1.842,"seq":51}
{"event":"app_launch","id":"screen_stream","title":"Live Stream","kind":"host","running":false,"seq":52}
{"event":"app_close","id":"launcher","reason":"close","seq":53}
```

---

## Full-Duplex Conversational Voice (`:82/ws/voice`, M16)

Architecture:

- **Device (`firmware/face/main/net_voice.c` + `components/face_voice/`):**
  - Accepts one active WebSocket client at a time (`409 Conflict` for a second
    client) with `TCP_NODELAY = 1`.
  - Uses ESP-IDF v6.1 PSA Crypto SHA-1 (`psa/crypto.h`) for RFC 6455 handshake.
  - Sends JSON greeting on connect:
    `{"type":"ready","sample_rate":16000,"frame_ms":20,"ref":true,"gen":1}`.
  - Separate Core-0 TX/RX tasks drive the ES8311 codec simultaneously using
    independent TX (`s_audio_lock`) and RX (`s_mic_lock`) mutexes.
  - Continuous linear `16 kHz → 44.1 kHz` upsampler feeds playback; boxcar
    averaged `44.1 kHz → 16 kHz` downsampler produces exact 20 ms (`320`-sample)
    uplink frames.
  - A 32-slot jitter buffer (2-frame prebuffer, 6-frame / 120 ms echo tail,
    smooth fade-to-zero on underrun) drives speaker playback and pushes
    time-aligned 16 kHz reference frames into a 16-slot FIFO for host-side AEC.
  - Live RMS level drives real-time mouth lip-sync.
- **Wire Protocol (`VCVA` 12-byte little-endian binary header):**

| Offset | Size | Field | Description |
| --- | --- | --- | --- |
| `0` | 2 B | `magic` | `'V'`, `'A'` (`0x56 0x41`) |
| `2` | 1 B | `version` | `1` |
| `3` | 1 B | `flags` | `0x01` `HAS_REF`, `0x02` `PLAY_ACTIVE`, `0x04` `BARGE_IN`, `0x08` `UPLINK` |
| `4` | 2 B | `gen` | Generation ID (`uint16_t`); stale-generation downlink frames are dropped |
| `6` | 2 B | `seq` | Sequence number (`uint16_t`) |
| `8` | 4 B | `ts_ms` | Monotonic millisecond timestamp (`uint32_t`) |

  - **Uplink payload:** `320 × int16_t` mic PCM (640 B), optionally followed by
    `320 × int16_t` playback reference PCM (640 B) when `HAS_REF` is set.
  - **Downlink payload:** `N × 320 × int16_t` playback PCM (`N ∈ 1..4`).
  - **Text control frames:** `{"type":"barge_in","gen":N}` (flushes jitter &
    ref rings, rejects stale frames, replies `barge_in_ack`),
    `{"type":"config","ref":true|false}`, `{"type":"ping"}`, `{"type":"stop"}`.
- **Host DSP (`tools/c/kag_dsp.c`) & Client (`tools/bin/face-voice`, built via `make -C tools`):**
  - `kag_nlms_aec_t`: 128-tap adaptive Normalized LMS echo canceller (`201.6 dB`
    ERLE) with double-talk freeze & residual echo gate.
  - `kag_vad_t` / `kag_segmenter_t`: adaptive noise floor + pre-emphasized RMS +
    onset/hangover state machine for utterance segmentation and barge-in.
  - `kag_tts_stream_t`: streams 20 ms 16 kHz PCM16 chunks via `fork`/`execvp`
    `espeak-ng --stdout -- <text> | ffmpeg` (zero shell injection).
  - Run a continuous live duplex soak, a streaming TTS check, or the turnkey
    conversational voice loop (`VAD → STT → LLM → streaming TTS`, with optional
    `--wake-word` and `--tap-toggle`):
    ```bash
    ./tools/bin/face-voice --host kagamian.local --duplex --soak-seconds 60
    ./tools/bin/face-voice --host kagamian.local --duplex --tts-test "Hello from Kosmo"
    ./tools/bin/face-voice --host kagamian.local --duplex --chat --llm-url http://localhost:11434/v1/chat/completions --llm-model llama3.2
    ./tools/bin/face-voice --host kagamian.local --duplex --chat --wake-word "hey kosmo" --tap-toggle
    ```

---

## Live Inbound Display Streaming (`:83/ws/display`, M19)

Allows a host or AI agent to stream live JPEG frames (demos, dashboards, video
clips via `ffmpeg`, animated GIFs) onto the `1024 × 600` glass with zero
pre-buffering:

- **Device (`firmware/face/main/net_display.c` + `display_stream.c`):**
  - Accepts one active WebSocket client at a time (`409 Conflict` for a second
    client) with optional Bearer / `X-Face-Token` / `?token=` auth and PSA
    SHA-1 RFC 6455 handshake.
  - Sends JSON greeting on connect:
    `{"type":"ready","width":1024,"height":600,"pip_w":656,"pip_h":540,"max_jpeg_bytes":262144}`.
  - Decodes incoming baseline JPEGs (`<= 262,144 B`) on Core 0 using the
    ESP32-P4 hardware JPEG decoder and scales/letterboxes via the hardware PPA
    engine into 128-byte-aligned PSRAM double-buffers.
  - **Fullscreen mode:** `1024 × 600`. **PiP mode (`pip=true`):** left viewport
    `656 × 540` at `(20, 30)` beside a live docked `320 × 320` face at
    `(688, 140)` (glancing gently left toward the content; lazy-allocated on
    Core 1 and freed immediately when PiP exits — **0 KB idle PSRAM**).
  - Supports text control frames (`{"type":"config","pip":true,"dismiss_on_touch":true,"caption":"..."}`
    with UTF-8 `\uXXXX` + surrogate decode) and notifies clients with
    `{"type":"dismissed"}` when tapped on the glass.
- **Wire Protocol (`VCSD` 12-byte little-endian binary header):**

| Offset | Size | Field | Description |
| --- | --- | --- | --- |
| `0` | 4 B | `magic` | `'V','C','S','D'` (`0x56 0x43 0x53 0x44`) |
| `4` | 1 B | `version` | `1` |
| `5` | 1 B | `flags` | `0x01` `PIP`, `0x02` `DISMISS_ON_TOUCH` |
| `6` | 2 B | `seq` | Sequence number (`uint16_t` LE) |
| `8` | 4 B | `jpeg_len` | Exact JPEG payload length (`uint32_t` LE; must equal `frame_len - 12`, `<= 262144`) |

  - Raw SOI-prefixed (`0xFF 0xD8`) binary JPEG frames without a `VCSD` header
    are also accepted using the session's configured mode.
- **Host Streamer (`tools/bin/face-stream`, built via `make -C tools`):**
  ```bash
  ./tools/bin/face-stream --host kagamian.local --demo --seconds 5
  ./tools/bin/face-stream --host kagamian.local --demo --pip --caption "Live PiP — Kosmo" --seconds 6
  ./tools/bin/face-stream --host kagamian.local --video clip.mp4 --fps 12 --pip
  ./tools/bin/face-stream --host kagamian.local --image anim.gif --seconds 8
  ```

---

## Shared Camera Hub, Anonymous Vision & Privacy Badges (M17)

- **Shared multi-consumer hub (`firmware/face/main/camera.{h,c}`):**
  - Single ref-counted Core-0 `cam_hub` task owns `/dev/video0` (OV02C10
    `1288 × 728` RGB565).
  - Serves **all 4 consumers simultaneously** with zero `409 Conflict`:
    1. On-device Camera Mirror Mode (`1024 × 578` mirrored letterbox @ `y=11`)
    2. Live MJPEG stream (`:81/stream`, up to 2 concurrent clients)
    3. Still snapshots (`GET /api/snapshot`, waits for warm ISP frame)
    4. Anonymous vision tracking (`face_vision`, every 2nd frame)
  - All PSRAM buffers (mirror double-buffers, LUTs, JPEG work buffer, and
    published double-buffered JPEGs) are allocated on acquire and freed when
    the last consumer releases (**0 KB leak** when idle).
- **Anonymous presence & eye contact (`components/face_vision/`):**
  - Downsamples RGB565 frames to an `80 × 45` grid, runs integer BT.601 YCbCr
    skin-gamut + frame-difference motion detection with upper-central prior,
    deadband smoothing, onset streak (`2` frames), and `2500 ms` absence
    hysteresis. **Zero identity storage; no images leave the board.**
  - When `vision` is enabled and `eye_contact` is `true`, the face glides its
    gaze toward the detected viewer unless a finger is touching the glass or
    Mirror/media/OTA is active.
  - **Proactive attention triggers (M21):** detects `wave` (lateral motion
    oscillation) and `approach` (sustained skin-coverage growth) with a
    `4000 ms` cooldown, emitting unsolicited `attention` events over TCP/WS and
    tracking `attention_count` / `last_attention` in `GET /api/vision`.
- **Device-owned privacy & offline badges (`face_app.c`):**
  - Rendered unconditionally in the top-left corner (`x=14, y=14`) over the
    face, Mirror Mode, display streams (`:83`), test patterns, and full-screen
    media — **cannot be hidden by any agent command**, and `sleep` ensures
    active camera/mic capture never runs dark without visible badges:
    - Green dot `CAM` while `camera_is_active()`
    - Red dot `MIC` while `audio_mic_is_active()`
    - Amber dot `OFFLINE` when `face_agent` enters offline fallback mode
  - Tracked with dirty-rect caching (`s_priv_dirty[2]`, `s_priv_mask[2]`) for
    zero redraw overhead when unchanged and clean restore on exit.

---

## Semantic Agent Runtime & Arbitration (M18)

Implemented in portable C99
([face_agent.c](../firmware/face/components/face_agent/face_agent.c)):

- **10 semantic activity states** (with aliases): `idle` (`none`/`clear`),
  `listening`, `thinking`, `working` (`coding`/`busy`), `speaking` (`talking`),
  `waiting` (`needs_input`/`confirm`), `success` (`celebrating`/`done`),
  `warning`, `error` (`blocked`/`failed`), `sleeping` (`away`).
- **8-slot priority + TTL lease arbitration:**
  - Every `activity` or `perform` names a `source` (e.g. `opencode`, `mcp`,
    `voice`), a `priority` (`0..100`), and a `ttl_ms` (`500..3600000`, default
    `30000`).
  - Highest priority wins; ties break by newest `seq`. Lower-priority callers
    receive `{"ok":true,"applied":false,"preempted_by":"<winner>"}`.
  - When a lease expires or is released (`state: "idle"` or `ttl_ms: 0`),
    attention automatically falls back to the next highest live lease.
- **5 personality profiles** (persisted in NVS `face_prefs` under `profile`):
  `companion` (default), `playful`, `focused`, `zen`, `expressive`. Each maps
  semantic states into tuned moods, expressions, intensities, and optional
  keyframe animations.
- **Graceful offline fallback:** if both Wi-Fi and Ethernet remain offline for
  `5000 ms`, stale remote leases clear, the device enters local fallback mode
  (amber `OFFLINE` badge + brief `"Offline - local mode"` toast), and shows
  `"Back online!"` upon recovery.

---

## Glass Mind, Swarm Terrarium & Shared Tactile Canvas (M23–M24)

- **Glass Mind & Swarm Terrarium (`components/face_mind/`):**
  - Pure-C99 zero-malloc interactive RGB565 graph & multi-agent visualizer (`24`
    nodes, `40` edges, `12` live packets).
  - Supports **tap** (selects node & emits `mind_tap` `action: "tap"`), **long
    press (`>= 600 ms`)** (toggles golden `pinned` halo), **flick (`>= 90 px`)**
    (dismisses node), and the bottom-right `EXIT` pill.
  - **`KAGAMIAN_MIND=1` OpenCode plugin mirror:** setting `KAGAMIAN_MIND=1`
    in the OpenCode environment causes `tools/opencode-plugin/kagamian.mjs`
    to mirror live tool calls and subagent runs (up to `12` bounded nodes,
    `120 ms` debounced non-blocking `POST /api/mind` with automatic `mind` vs
    `swarm` mode selection and flying request/response packets).
- **Shared Tactile Canvas & Desk Vision (`components/face_canvas/`, `tools/bin/face-desk`):**
  - Supports dark-slate `draw` mode and frozen-camera `annotate` mode (`POST /api/desk/look`),
    with up to `48` user strokes (`1,024` pts), `32` animated AI pen strokes
    (`1,024` pts), `16` spatial callouts (`arrow`, `box`, `circle`, `pin`), and a
    5-button tactile toolbar (`COLOR`, `UNDO`, `CLEAR`, `SEND`, `EXIT`).
  - Pressing `SEND` broadcasts `{"event":"canvas_send",...}` so a host agent can
    fetch `/api/screenshot` + `/api/canvas/export` and project annotated callouts
    back onto the glass.
  - **`tools/bin/face-desk`** provides 3 ready-to-run pure-C11 workflows
    (OpenAI-compatible vision API via `libcurl`, custom `--handler CMD`, or
    built-in `libjpeg` RGB24 stroke-aware heuristic; private `0700` dir with
    `O_CREAT|O_EXCL|O_NOFOLLOW` `0600` captures):
    ```bash
    ./tools/bin/face-desk --host kagamian.local --look --no-wait
    ./tools/bin/face-desk --host kagamian.local --look --title "PCB Check" --prompt "Circle the faulty component"
    ./tools/bin/face-desk --host kagamian.local --sketch --title "Co-Sketch" --rounds 2
    ./tools/bin/face-desk --host kagamian.local --watch --interval 5 --goal "Alert if 3D print detaches"
    ```

---

## Procedural Synth, Living Room Sense, Desk World & Scrapbook (M25–M27)

- **Procedural Expressive Audio Synth (`components/face_synth/` + `audio.c`):**
  - Pure-C99 zero-flash procedural PCM16 synthesizer (44.1 kHz, click-free
    soft-clipped `[-28000, 28000]`) with 6 waveforms (`sine`, `tri`, `fm`,
    `marimba`, `chord`, `noise` via Paul Kellet pink filter), 10 named motifs,
    3 ambient soundscapes (`rain`, `lofi_hum`, `hearth`), and custom `1..24`-note
    sequences with per-note `delay_ms`, `attack_ms`, `release_ms`, `fm_ratio`,
    `fm_index`, and `chord_mode` (`maj9`, `maj`, `min7`, `sus2`).
  - Unified playback/cancel generation counters (`s_playback_gen`,
    `s_cancel_gen`, `s_synth_stop_gen`) arbitrate cleanly with `POST /api/speak`
    and yield `409 Conflict` while `:82/ws/voice` full-duplex is active.
- **Living Room Sense (`components/face_sense/` + `face_vision`):**
  - Pure-C99 acoustic cue analyzer (`double_clap`, `knock`, `alarm`, `noisy`)
    and room light-sync brightness/warmth estimator (`2700..6500 K`: `candle`,
    `warm`, `neutral`, `daylight`), plus palm-stop & nod gestures in
    `face_vision`.
  - Enabling `acoustic: true` acquires the ES8311 mic via an explicit
    `STOPPED/RUNNING/STOPPING` state machine (`M28-M6`) and automatically lights
    the unhideable red `MIC` privacy badge.
- **Living Desk World (`components/face_world/`):**
  - Procedural RGB565 idle diorama (`bangkok` skyline, `garden` zen fireflies,
    `cosmos` deep space) with time-of-day sky lighting, drifting clouds/stars,
    minimal clock + room-mood card, and a miniature animated Kosmo Bot companion
    cycling across 5 states (`chilling`, `reading`, `stargazing`, `stretching`,
    `waving`). Tap anywhere to wake back to the main face.
- **Physical Scrapbook (`firmware/face/main/scrapbook.{h,c}`):**
  - Pins `screen` or `camera` JPEGs + title/note/mood metadata to `/sdcard`
    (up to `64` cards) with automatic fallback to SPIFFS `/storage` (up to `4`
    cards when no SD card is inserted), synchronized against SD hot-swap via
    `sd_op_lock()` and monotonic `s_mount_gen` (`M28-H5`).
  - Atomic pin commit order (`M28-H3`: write new JPEG → commit index → unlink
    evicted JPEGs, rolling back on index failure) and fail-closed index load
    (`M28-H4`). Full-screen Polaroid viewer renders crisp cream frame, photo,
    caption, timestamp, and left/right navigation arrows (`0 KB` PSRAM leak on
    close).

---

## Opt-In Hardware Expansion & Reserved GPIO Table (M28)

Implemented in [hw_expand.c](../firmware/face/main/hw_expand.c) with NVS
namespace `face_hw`. **All three subsystems (`servo`, `aura`, `env`) default to
`enabled: false` and never touch any GPIO or spawn a worker task unless
explicitly enabled.**

- **Pan-Tilt Servo Neck:** LEDC `50 Hz`, 14-bit (`500..2500 us`), dedicated
  `LEDC_TIMER_2` / `LEDC_CHANNEL_1..2` (isolated from display backlight
  `LEDC_TIMER_1` / `LEDC_CHANNEL_0`), optional eye-gaze tracking via spinlock
  `s_track_mux` (`M28-M8`), and 5 gestures (`center`, `nod`, `shake`,
  `curious`, `privacy_bow`).
- **WS2812 Desk Aura:** RMT TX `10 MHz` composite byte+copy encoder, up to
  `30` LEDs (`off`, `solid`, `breathe`, `pulse`, `mood_sync`).
- **I2C Environmental Sensor:** Dedicated `HW_I2C_PORT` (`I2C_NUM_0`, isolated
  from on-board `BSP_I2C_NUM=1`), auto-probing Sensirion **SCD41** (`0x62`)
  and Bosch **BME280** (`0x76`/`0x77`) every `5 s`.

### ESP32-P4X-Function-EV-Board Reserved-GPIO Deny-List (`M28-H2`)

`POST /api/hw/config` rejects any pin outside `0..54`, any duplicate pin across
enabled subsystems, or any pin in the board-specific deny-list below with HTTP
`400 Bad Request`:

| Reserved GPIO(s) | On-Board Function |
| --- | --- |
| `0`, `1` | 32.768 kHz RTC crystal (`XTAL_32K_P/N` via default R61/R59) |
| `7`, `8` | On-board I2C bus (`BSP_I2C_NUM=1`: ES8311 codec, GT911 touch, OV02C10 SCCB) |
| `9`, `10`, `12`, `13`, `48` | Audio I2S (`DOUT=9`, `LCLK=10`, `SCLK=12`, `MCLK=13`, `DSIN=48`) |
| `11` | Audio NS4150B speaker amplifier enable (`PA`) |
| `14`–`19`, `54` | ESP32-C6 SDIO Slot 1 (`D0..D3=14..17`, `CLK=18`, `CMD=19`) & active-high reset (`54`) |
| `20`, `24`, `25` | USB (`BSP_USB_POS=20`, USB Serial/JTAG `D-=24`, `D+=25`) |
| `23`, `27` | JD9165 7-inch LCD backlight PWM (`23`) & reset (`27`) |
| `28`–`35`, `49`–`52` | Ethernet RMII & `IP101GR` PHY (`CRS_DV=28`, `RXD0/1=29/30`, `MDC=31`, `RMII=32/33`, `TXD0/1=34/35`, `TX_EN=49`, `RMII_CLK=50`, `PHY_RST=51`, `MDIO=52`) |
| `39`–`45` | MicroSD SDMMC Slot 0 (`D0..D3=39..42`, `CLK=43`, `CMD=44`) & power control (`SD_PWRn=45` via R231) |

**Permitted safe header-J1 GPIOs:** `2, 3, 4, 5, 6, 21, 22, 26, 36, 37, 38, 46, 47, 53`.

---

## Pure-C11 Host Tooling & MCP Server v1.5.0 (43 Tools)

Build all 10 native C11 binaries into `tools/bin/` with `make -C tools` (and run
all 1,097 host C tests with `make -C tools test asan`):

| Binary / File | Source | Purpose |
| --- | --- | --- |
| `tools/bin/serial-capture` | `tools/c/serial_capture.c` | Zero-dependency (`libc`-only) USB serial capture with DTR/RTS reset & UTF-8 sanitization |
| `tools/bin/face-cmd` | `tools/c/face_cmd.c` | Zero-dependency (`libc`-only) USB console command runner, `shot`/`photo`/`mic` capture & `playwav` |
| `tools/bin/face-ctl` | `tools/c/face_ctl.c` | Full M1–M30 CLI over TCP, WS, and HTTP: Camera Mirror, Vision, Voice status, Agent `activity`/`perform`/`profile`/`agents`, `prompt` (`--wait`), `widget`, `display-stream`, **`mind`, `canvas`, `desk-look`, `synth`, `sense`, `world`, `scrapbook`, `hw`, `ruview`, `c6-ota`, `launcher`**, presets, packs, animations, speech bubbles, ephemeral media/GIF/VCAF (`--pip`), MicroSD, and animated OTA |
| `tools/bin/face-desk` | `tools/c/face_desk.c` | Desk Vision Annotation (`--look`), Co-Sketch (`--sketch`), and passive Desk Watchdog (`--watch`) CLI (OpenAI-compatible vision API via `libcurl`, custom `--handler`, or built-in `libjpeg` heuristic; `0700` private dir + atomic `0600` writes) |
| `tools/bin/face-ruview` | `tools/c/face_ruview.c` | RuView Wi-Fi CSI UDP `:5005` simulator/monitor CLI (`--simulate`, `--pose3d`, `--watch`, `--poke`, `--dry-run`, `--fall`, `--br`, `--hr`, `--persons`, `--node-id`) |
| `tools/bin/face-os` | `tools/c/face_os.c` | 2-way Kagamian OS host companion daemon (8 s heartbeat, registers `next_pack` + up to 4 custom `--app` tiles, listens on TCP `:5555` for `app_launch`, manages `voice_chat`/`screen_stream`/`desk_look`/`next_pack`/`mind`/custom child processes; `--demo`, `--once`, `--timeout`, `--dry-run`) |
| `tools/bin/face-stream` | `tools/c/face_stream.c` | Live inbound display streamer for `:83/ws/display` (`VCSD` framing, native RGB24 `--demo`, `--video`, `--image`, `--pip`, `--caption`) |
| `tools/bin/face-bench` | `tools/c/face_bench.c` | Repeatable 7-suite hardware benchmark & regression CLI (`net`, `render`, `camera`, `voice`, `agent`, `media`, `display`; `--compare`, `--save`, `--strict-net`, `--dry-run`; see [../benchmarks/README.md](../benchmarks/README.md)) |
| `tools/bin/face-mcp` | `tools/c/face_mcp.c` | Pure-C11 MCP stdio server **v1.5.0** exposing **43 tools** to AI agents (`0700` private dir, atomic `O_NOFOLLOW` `0600` writes, strict JSON-RPC & argument validation) |
| `tools/bin/face-voice` | `tools/c/face_voice.c` | Voice companion daemon supporting PTT (`/api/mic/start\|stop`) and full-duplex (`--duplex`, `:82/ws/voice`, `--chat` VAD→STT→LLM→TTS, 128-tap NLMS AEC, `--wake-word`, `--tap-toggle`, `--tts-test`, `--soak-seconds N`) |
| `tools/c/kag_*.{h,c}` | `tools/c/` | Shared pure-C11 host foundation library (`kag_json`, `kag_fs`, `kag_net`, `kag_media`, `kag_dsp`, `kag_client`) |
| `tools/opencode-plugin/kagamian.mjs` | `tools/opencode-plugin/` | OpenCode v2/v1 plugin maintaining a single coalescing TCP client emitting semantic `activity` leases (`source: "opencode", priority: 50, ttl_ms: 45000`), plus optional **`KAGAMIAN_MIND=1`** Glass Mind / Swarm Terrarium mirroring over `POST /api/mind` |

### All 43 MCP Tools (`tools/bin/face-mcp` v1.5.0)

| Group | Tools |
| --- | --- |
| Expression & Motion | `face_express`, `face_mood`, `face_look`, `face_talk`, `face_blink`, `face_animate` |
| State & Observation | `face_state`, `face_snapshot`, `face_screenshot`, `face_wait_touch`, `face_mirror`, `face_vision` |
| Speech, Audio & Voice | `face_say`, `face_speak`, `face_listen`, `face_sound`, `face_voice_status` |
| Ephemeral Media & SD | `face_show_media`, `face_clear`, `face_sd` |
| Packs & Presets | `face_list_presets`, `face_load_preset`, `face_load_custom_pack` |
| Clock & Power | `face_clock`, `face_power` |
| Semantic Agents (M18) | `face_activity`, `face_perform`, `face_personality` |
| Display Stream, Prompts & Widgets (M19–M21) | `face_display_stream`, `face_prompt`, `face_widget` |
| Glass Mind, Canvas & Desk Vision (M23–M24) | `face_mind`, `face_canvas`, `face_desk_look` |
| Procedural Synth & Room Sense (M25–M26) | `face_synth`, `face_sense` |
| Desk World, Scrapbook & HW Expansion (M27–M28) | `face_world`, `face_scrapbook`, `face_hw` |
| RuView Wi-Fi CSI (M29) | `face_ruview` (incl. optional `view_3d`), `face_ruview_clear` |
| Kagamian OS App Launcher | `face_launcher`, `face_launcher_app` |

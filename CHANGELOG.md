# Changelog

All notable changes to **Kagamian** are documented in this file.

## [1.5.0] - 2026-12-24

Adds smoothed hardware-calibrated LiPo battery monitoring (`GPIO53`), on-screen
battery indicators, an auto-detecting external coin-cell I²C RTC driver
(`RX8025T`), and read-only I²C diagnostics.

### Added

- **Smoothed LiPo Battery Monitor (`firmware/face/main/battery.{h,c}`):**
  Hardware-calibrated `GPIO53` (`ADC_UNIT_2`, `ADC_CHANNEL_4`, 12-bit,
  `ADC_ATTEN_DB_12`) monitor using the Guition JC1060P470 schematic's
  **`68 kΩ / 100 kΩ` (`1.68×`)** divider and eFuse curve-fitting calibration
  (linear fallback), reserved in `hw_expand.c`. Uses a 32-sample trimmed mean
  (middle 20), time-gated Q8 fixed-point EMA with a plug/unplug step detector,
  conservative software charging inference, and monotonic hysteretic `%`
  filtering to suppress Wi-Fi/backlight load ripple (verified live unplugged on
  battery: `instant_mv` `3933–3955 mV` smoothed to `3948–3950 mV`,
  `76% -> 75%` with zero bouncing).
- **Battery UI Indicators (`face_hud.c`, `face_hud_page.c`, `face_launcher.c`):**
  Renders live battery status only when `battery_present` is true: a top-right
  closed-HUD pill on the face screen (tapping opens Controls), plus header
  icon + `%` + voltage readouts in the App Launcher and full-screen Controls
  page (`+0 KB` PSRAM overhead).
- **Auto-Detecting External Coin-Cell I²C RTC Driver (`firmware/face/main/ext_rtc.{h,c}`):**
  Probes the shared BSP I²C bus (`GPIO7`/`GPIO8`) for **Epson `RX8025T`**
  (`0x32`, **verified live on hardware**), `RX8130CE` (`0x32`, keeping
  `CHGEN=0` so primary CR1220 coin cells are never charged), `PCF8563`/`BM8563`
  (`0x51`), and `DS3231` (`0x68`). Restores system UTC time on boot before
  Wi-Fi/SNTP using pure-C99 civil-date math (no `TZ`/`mktime()` skew) and
  writes SNTP updates back to the RTC on Core 0. Internal `ESP_VBAT_INIT_AUTO`
  remains OFF for CR1220 safety.
- **Diagnostics & API:** Added `GET /api/battery`, read-only `GET /api/i2c`
  (bus scan + RTC status), `battery` (including `instant_mv`) and
  `clock.rtc_*` fields in `/api/info`, and the USB console `battery` command.

### Fixed

- **Closed-HUD Pill Poke Parity (`face_app.c`, `face_hud.c`):** Updated
  `face_app_poke()` to dispatch `face_hud_touch()` when Controls is closed
  (matching `poll_touch()`) and added comfortable touch padding around the
  closed battery pill so tapping it reliably opens Controls.

## [1.4.0] - 2026-12-24

Replaces the floating Controls face overlay with a dedicated, full-screen
**Kagamian OS Controls page (`face_hud_page.c`)** matching the dark-glass App
Launcher aesthetic with zero fox face underneath.

### Added

- **Dedicated Full-Screen Kagamian OS Controls Page (`firmware/face/components/face_hud/face_hud_page.c`):**
  Pure-C99, zero-heap opaque `1024×600` 2-column page (`face_hud_page_draw()`,
  `face_hud_page_touch()`) rendered as a top-level full-screen OS view in
  `face_app.c` (skipping fox face rendering and freeing cached overlay sprites
  via `release_all_overlay_sprites()` for `+0 KB` PSRAM overhead):
  - **Header:** sliders icon badge, `CONTROLS`, active persona pill, live
    clock, and context-aware **`< APPS`** (when launched from App Launcher) or
    **`DONE`** (when opened from the face).
  - **Display & Audio:** draggable Brightness (`5–100%`) and Volume
    (`0–100%` / amber `MUTE`) sliders with `-/+` step buttons.
  - **Screen Timeout:** `1m`, `5m`, `15m`, `30m`, `OFF` pills plus a tappable
    `IDLE: SLEEP / WORLD` mode toggle (NVS-persisted).
  - **Quick Toggles (2×2):** `AUTO SOUND`, `CLOCK BAR`, `NIGHT DIM`, and
    `VISION AI`.
  - **Device & Network:** live Wi-Fi/ETH, `kagamian.local` host status,
    PSRAM/SRAM, and dynamic firmware version + C6 CSI readiness rows.
  - **Bottom dock:** `APP LAUNCHER`, `MIRROR`, `AMBIENT: ON/OFF`, `SLEEP NOW`,
    and `DONE`.
- Removed the 15-second HUD auto-close timer so Controls stays open until
  dismissed (normal screen timeout still applies), unified physical touch and
  `face_app_poke()` through `apply_hud_action()`, and kept all legacy
  `face_hud.c` APIs and the closed top-right 3 pills intact.

### Changed

- `populate_live_system_mind_locked()` in `firmware/face/main/face_app.c` now
  reads the running firmware version dynamically from
  `esp_app_get_description()->version`.

### Verification

- **Host tests & build:** `3,672` firmware C99 checks (`test_launcher`:
  `260/260`, +32 new Controls page checks) and `1,097` pure-C11 host tests
  (`-O2` + ASan/UBSan/LSan), `0` warnings, `0` failed.
- **Live board (`kagamian.local`):** Verified via dual-slot Wi-Fi OTA across
  brightness `+/-`, `CLOCK BAR`, `VISION AI`, `IDLE: SLEEP / WORLD`,
  `< APPS` / `DONE` navigation, and screenshots (`-1 KB` PSRAM delta).

## [1.3.1] - 2026-12-23

Polish & UX fixes for the Kagamian OS App Launcher: return-to-launcher
navigation across all apps, a live unmirrored **Desk Look** camera viewfinder,
and fixing the **Desk World** instant-exit touch bug.

### Fixed

- **App Launcher return-to-grid navigation (`firmware/face/main/face_app.c`):**
  Apps launched from `face_launcher` (`ruview`, `world`, `canvas`, `desk_look`,
  `mirror`, `mind`, `scrapbook`, `controls`, `screen_stream`) now automatically
  reopen the App Launcher grid on exit via `s_return_to_launcher` and
  `maybe_return_to_launcher()` (emitting `app_close`, swallowing held touches,
  and enforcing a `180 ms` reopen bounce guard). `Ambient` (`synth`) and
  `Vision AI` toggle in place with launcher status feedback; empty `Scrapbook`
  keeps the launcher open with a hint toast; `CLOSE` / `FACE` still returns
  cleanly to the face.
- **Live unmirrored Desk Look camera viewfinder (`firmware/face/main/camera.{h,c}`):**
  Added `camera_preview_start(mode)`, `camera_preview_mode()`, and
  `camera_preview_hit_test(x, y)` sharing the existing `cam_hub` PPA SRM
  pipeline. Tapping `Desk Look` in the App Launcher opens a live unmirrored
  viewfinder (`CAMERA_PREVIEW_DESK_LOOK`) with a `DESK LOOK - LIVE` badge and
  bottom **`SNAP & ANNOTATE`** and **`EXIT`** buttons; tapping elsewhere keeps
  the feed live, and snapping reuses the warm `cam_hub` into `face_canvas`
  annotate mode with zero fox-face flash (`POST /api/desk/look` remains
  unchanged for `face-desk` / MCP callers).
- **Desk World instant-exit fix (`firmware/face/main/face_app.c`):**
  Moved `s_wake_swallow_touch || s_touch_consumed` ahead of
  `s_sleeping || world_is_showing_now()` in `poll_touch()`, set
  `s_wake_swallow_touch = true` on launcher taps, and added a `350 ms`
  `s_world_entered_us` bounce guard so a finger resting on the `Desk World`
  tile no longer dismisses it on the next poll. Extended `face_app_poke()` to
  route live camera preview, `RuView`, and `HUD DONE` taps consistently with
  touch input.
- **Glass Mind backdrop banding & standalone live system graph (`firmware/face/components/face_mind/face_mind.c`, `firmware/face/main/face_app.c`):**
  Replaced the undithered shallow RGB565 vertical gradient in `draw_backdrop()`
  with a uniform dark-glass background (`#09101E` / `#081622`) and crisp
  blueprint dot grid so there are zero horizontal bars. Opening `Glass Mind`
  standalone with `0` external AI nodes now populates a live interactive 7-node
  **Kagamian System Mind** (`ESP32-P4`, active persona, `Wi-Fi Link`,
  `ESP32-C6`, `Memory`, `OV02C10 Cam`, `ES8311 Audio`) with streaming animated
  packets and `1.1 s` live telemetry refresh (preserving dragged positions),
  and automatically hands off to a clean graph when an external AI agent or
  `face-os` pushes nodes.

### Verification

- **Host tests & build:** `3,640` firmware C99 checks and `1,097` pure-C11 host
  tests (`-O2` + ASan/UBSan/LSan), `0` warnings, `0` failed.
- **Live board (`kagamian.local`):** Verified via dual-slot Wi-Fi OTA across
  Desk World (stays open, returns to launcher), Desk Look live/neutral-tap/snap/exit
  with screenshot inspection, all app exits returning to the launcher, in-place
  `Vision AI` toggle, empty `Scrapbook` guard, and `CLOSE` returning to the
  face (`-8 KB` PSRAM delta).

## [1.3.0] - 2026-12-23

Adds the dynamic, 2-way **Kagamian OS App Launcher (`face_launcher`)**, the
pure-C11 **`tools/bin/face-os`** host companion daemon, **43-tool MCP
`v1.3.0`**, and an expanded **12-capture README showcase gallery**.

### Added

- **Kagamian OS App Launcher (`firmware/face/components/face_launcher/`) & `[ ⊞ ]` HUD pill:**
  Zero-heap portable C99 `4×3` dark-glass launcher (`sizeof(face_launcher_t) = 1,344 B`,
  `52 fps` / `16.2 ms` live) with 16 procedural vector icons, flat-sided rounded
  squircles with top specular sheen, 12 built-in apps (`ruview`, `world`,
  `canvas`, `desk_look`, `mirror`, `mind`, `scrapbook`, `synth`, `voice_chat`,
  `screen_stream`, `vision`, `controls`) + up to 4 dynamic host/agent apps,
  centered `<` / `>` paging buttons & dots, emerald `HOST LIVE` / `STANDALONE`
  badge, toast bar, and `FACE` / `SLEEP` dock. Added a subtle 3rd top-right
  `[ ⊞ ]` pill in `face_hud` with emerald host-online dot (`60–61 fps` idle,
  zero FPS cost).
- **2-Way OS Protocol & Firmware Wiring:**
  Priority `app_launch` and `app_close` events broadcast over TCP `:5555` & WS
  `/ws`, lock-free Core-1 snapshot rendering and touch dispatch outside
  `s_overlay_lock`, `face_app_poke()` launcher hit-test routing,
  `GET/POST /api/launcher` & `POST /api/launcher/apps`, `launcher_open` &
  `os_host_connected` in `/api/info`, USB `launcher [on|off|status|launch ID]`,
  and zero-CDN Web Dashboard controls (`24,450 B`).
- **Pure-C11 Host OS Companion (`tools/bin/face-os`) & 43-Tool MCP `v1.3.0`:**
  New native C11 daemon (`tools/c/face_os.c`) with 8 s heartbeat, transient
  HTTP retry & quiet shutdown, dynamic `next_pack` (*Next Face*) + up to 4
  custom `--app` registrations, persistent TCP `:5555` listener, and managed
  child handlers for `voice_chat`, `screen_stream`, `desk_look`, `next_pack`,
  `mind`, and custom commands. Extended `face-ctl launcher` and added MCP tools
  `face_launcher` & `face_launcher_app` (**43 tools**).
- **12-capture README showcase gallery:**
  Added `m30-app-launcher.jpg`, `m29-ruview-3d-pose.jpg`, and
  `m27-scrapbook-polaroid.jpg`, and refreshed `neon-fox-say.jpg` showing the
  3-pill top-right bar (`Apps`, `Wi-Fi`, `Controls`).

### Verification

- **Host tests:** `3,640` firmware C99 checks (`test_launcher`: `228/228`) and
  `1,097` pure-C11 host checks (`-O2` + ASan/UBSan/LSan, `0` warnings,
  `0` leaks, `0` Python files).
- **Live hardware:** Verified on `kagamian.local` (`ota_0`, both slots `valid`,
  `boot_healthy: true`): `60–61 fps` idle, `52 fps` open launcher, `poke 140 140`
  launching `RuView 3D`, and 2-way `face-os` receiving `screen_stream` launch
  over `:5555` and streaming `29` live PiP frames.

## [1.2.1] - 2026-12-23

Fixes the sporadic ESP32-P4 early-boot L1 D-cache arbiter livelock under
ESP-IDF v6.1.1 and refreshes project documentation.

### Fixed

- **ESP32-P4 early-boot `Store access fault` & spurious OTA rollbacks (`espressif/esp-idf#19369` / `IDFGH-18624`):**
  ESP-IDF v6.1.1's `cache_hal_init()` sets `l1_dcache_undef_op = 2` (random
  arbitration), which can livelock CPU0 during `prvInitialiseNewTask`'s ROM
  `memset(0xa5)` while CPU1 spins waiting for FreeRTOS, causing a DBUS timeout
  `Store access fault` (`MCAUSE=7`, `MEPC=0x4fc1a572`, `MTVAL=0x4ff4xxxx`) and
  rolling back valid `PENDING_VERIFY` OTA images. Added
  `esp32p4_fix_l1_dcache_arbiter()` (`__attribute__((constructor(101)))`) in
  `firmware/face/main/main.c` to reset only `l1_dcache_undef_op = 0`
  (round-robin) before CPU1 resumes, leaving `L1I=2` and `L2=2` untouched.
  Verified on hardware: **2/2** first-try dual-slot Wi-Fi OTAs (`ota_0 -> ota_1`
  and `ota_1 -> ota_0`), **10/10** consecutive USB reboots with `0` panics, and
  steady-state `60–61 fps` (`12.5–12.9 ms` `draw_us`).

### Documentation

- Removed obsolete original project plan (`docs/10-project-face.md`) and cleaned
  all internal references.
- Refreshed `README.md` (added RuView 3D Holographic Room & Desk Vision
  screenshots to the 10-capture showcase gallery and noted the `IDFGH-18624`
  early-boot workaround).
- Synced `docs/04-build-flash-watch.md`, `docs/06-troubleshooting.md`,
  `docs/08-record-2026-12-21.md`, `docs/11-custom-faces.md`,
  `docs/12-api-voice-vision-agents.md`, and `docs/README.md`, including exact
  embedded web dashboard size (`23,914 B`), RuView lazy PSRAM footprint
  (`~186 KB`), and host test counts (`3,412` fw C99 + `1,085` host C11).

## [1.2.0] - 2026-12-23

Adds the **RuView 3D Isometric Holographic Room**, optional host-fed **17-joint
COCO 3D Skeleton Streaming (`0xC5110006`)**, and **CFO-safe fall detection**.

### Added

- **RuView 3D Isometric Holographic Room (`face_ruview`):**
  Default `3D` view (`view_3d: true`) on the `1024×600` dark-glass RF radar UI
  featuring an orbiting 6×6 floor grid, wireframe room posts, ESP32-C6 beacon
  arcs, a back-wall 3D CSI spectral wave ribbon, concentric Fresnel floor
  ripples, glowing 3D wireframe human silhouettes (breathing/swaying/fallen), and
  a 5-button toolbar (`3D VIEW` / `2D RADAR` toggle) — captured in
  `docs/reference/m29-ruview-3d.jpg`.
- **Host-fed `POSE3D` 3D Skeleton Stream (`0xC5110006` over UDP `:5005`):**
  Little-endian `16 + N * 106` byte framing carrying up to 4 COCO-17 3D
  skeletons (`int16_t` millimeters, 5 s stale fallback to onboard CSI), input
  and render-time coordinate clamping, and `tools/bin/face-ruview --pose3d`.
- **API, CLI, console, dashboard & MCP `v1.2.0`:**
  Added `view_3d` / `view: "3d"|"2d"` on `POST /api/ruview`,
  `view_3d`/`pose_stream`/`frames_pose` in `GET /api/ruview`,
  `face-ctl ruview --view 3d|2d`, USB console `ruview 3d|2d`, dashboard
  `3D Holo` / `2D Radar` buttons, and MCP `face_ruview` `view_3d`.

### Fixed

- **CFO-induced false fall alerts:** Removed raw unwrapped phase from fall
  acceleration detection; fall alerts now require circular-mean STO/CFO-sanitized
  phase acceleration and an impact energy gate across 3 frames.
- **3D camera framing & pitch sign:** Corrected perspective pitch orientation
  so the back wall renders above the front beacon and framed the entire 3D room
  cleanly above the 64-channel subcarrier waterfall strip.

### Verification

- **Host unit tests:** `3,412` firmware C99 checks (`test_ruview`: `124/124`)
  and `1,085` pure-C11 host checks (`-O2` + ASan/UBSan/LSan, `0` warnings,
  `0` leaks).
- **Live hardware:** Verified on `kagamian.local` (`ota_0`, both slots `valid`,
  `boot_healthy: true`) with standalone onboard C6 CSI 3D (`1 PERSON`,
  `12.6 BPM`, `40 BPM`, `8 pps`, `c6_drops: 0`, `fall_alert: false`, `6 fps` /
  `157.8–168.9 ms` `draw_us` vs `173.2 ms` in 2D) and host-fed `--pose3d`
  2-person stream (`62` frames, `19.59 pps`).

## [1.1.0] - 2026-12-23

Adds **Milestone 29: RuView Wi-Fi CSI Human Sensing** and custom onboard
**ESP32-C6 ESP-Hosted `v2.11.0`** CSI coprocessor firmware over SDIO OTA, plus
the 8-screenshot README showcase gallery.

### Added

- **RuView Wi-Fi CSI human sensing engine (`firmware/face/components/face_ruview/`):**
  Zero-heap portable C99 DSP & `1024×600` RGB565 dark-glass RF radar UI
  (`sizeof(face_ruview_t) = 92,264 B`), decoding ADR-018 Raw CSI, ADR-039
  Vitals, ADR-069 Features, and ADR-063 Fused Vitals. Features un-normalized
  short-term sliding variance, empty-room baseline comparison, per-frame RMS
  AGC normalization, wrap-slip-free circular-mean STO/CFO phase sanitization,
  `~4.5 s` adaptive calibration with downward-only quiet-floor tracking,
  breathing & heart-rate bandpass estimation, multi-person clustering, fall
  alerts, and a 64-channel subcarrier waterfall + live threshold tick bar.
- **Custom onboard ESP32-C6 CSI coprocessor (`firmware/c6-csi-slave/`):**
  Built from ESP-Hosted `v2.11.0` (`CONFIG_ESP_WIFI_CSI_ENABLED=y`,
  `esp_hosted_send_custom_data()`, rollback protection) and flashed over SDIO
  OTA (`POST /api/ota/c6`, `2.3.2 → 2.11.0`), eliminating the prior Host/Co-proc
  mismatch. Includes ADR-423 D1 HE-LTF validity gating (`vld=0` drop with
  starvation safety valve), AP BSSID filtering, `rx_channel_estimate_len`
  clamping, single-geometry 256-bin HE-SU locking, and 2 s live status pushes
  (`c6_he_valid`, `c6_he_invalid`, `c6_bb_fmt`, `c6_est_len`,
  `c6_bssid_filtered`). CSI remains disabled by default at boot.
- **ESP32-P4 integration & API (`ruview_bridge.{h,c}`, `face_app.c`, `net_m23.c`, `net_stream.c`, `web/index.html`):**
  Added `GET/POST /api/ruview`, `POST /api/ruview/clear`, `GET/POST /api/ota/c6`,
  optional UDP `:5005` mesh ingestion, `ruview` events and USB console command,
  lock-free `s_ruview_snap` draw snapshot, wraparound-/skew-safe
  `rv_elapsed_ms()` timestamp handling, and zero-CDN dashboard controls.
- **Pure-C11 host tooling & 41-tool MCP `v1.1.0`:**
  Added `tools/bin/face-ruview` (`--simulate`, `--watch`, `--poke`, `--dry-run`),
  `face-ctl ruview|c6-ota`, and expanded `tools/bin/face-mcp` to **41 tools**
  (`face_ruview`, `face_ruview_clear`).
- **README showcase gallery:** Added 8 live `1024×600` hardware screenshots
  plus `docs/reference/m29-ruview-radar.jpg` capturing live `1 PERSON`
  detection (`13.7 BPM` breathing, `59 BPM` HR, `11 PPS`, `256` subcarriers).

### Verification

- **Host unit tests:** `3,400` firmware C99 checks (`test_ruview`: `112/112`,
  including AGC `±40%`, CFO/STO, 30 s sustained presence, and cross-core
  timestamp skew) and `1,085` pure-C11 host checks (`-O2` + ASan/UBSan/LSan,
  `0` warnings, `0` leaks).
- **Live hardware:** Custom C6 SDIO OTA (`38.46 s`), P4 Wi-Fi OTA (`65.49 s`,
  both slots `valid`, `boot_healthy: true`), live HE20 256-sc detection
  (`c6_he_valid: 412 / c6_he_invalid: 3,063` cleanly filtered, `c6_drops: 0`),
  and UDP `:5005` burst (`48/60`, `17.61 pps`).

## [1.0.3] - 2026-12-22

Public open-source release of **Kagamian**.

- **Privacy & asset audit:** Removed sample room/desk camera photos
  (`docs/reference/camera-first-picture.jpg`, `docs/reference/camera-tuned.jpg`),
  generalized workstation environment notes in `docs/02-this-computer.md`, and
  verified zero personal information, credentials, or local paths across tracked
  files and compiled release binaries.
- **Repository history:** Flattened to a single root commit for the public
  release and bumped firmware and MCP server version to **`1.0.3`**.
- **Release binaries:** Attached prebuilt ESP32-P4 OTA (`kagamian-v1.0.3-ota.bin`),
  merged USB flash (`kagamian-v1.0.3-merged.bin`), and `SHA256SUMS.txt` assets.

## [1.0.2] - 2026-12-22

End-to-end performance optimization pass across firmware rendering, camera hub,
lwIP/HTTP networking, and pure-C11 host tooling (8 optimizations hardened across
two Codex peer-review rounds: Round 1 `21/21` + Round 2 `6/6`), verified live on
the ESP32-P4X-Function-EV-Board via dual-slot Wi-Fi OTA and full 7-suite
`face-bench` comparison against [`benchmarks/baseline.json`](benchmarks/baseline.json).

### Added

- **On-screen Wi-Fi & Ethernet status indicator (`face_hud`, `face_app.{h,c}`, `net_conn.c`):**
  Added a compact translucent signal-bars pill immediately left of the top-right
  Quick Controls pill (3 ascending bars: emerald strong `> -63 dBm`, cyan fair
  `-75..-63 dBm`, amber weak `< -75 dBm`, dimmed bars with red slash when
  offline, or `"ETH"` in emerald when Ethernet is active), expandable by tapping
  either pill. The open HUD card header now displays a live colored status dot
  and network readout (`WIFI <SSID> <IP> <dBm>`, `ETH <IP>`, or `WIFI OFFLINE`).
  Network status is pushed from Core 0 on Wi-Fi/Ethernet events plus a lightweight
  10 s PSRAM-stack RSSI refresh task (zero ESP-Hosted calls on Core 1, zero
  rebuild on ±dBm jitter while closed). Verified live on hardware (`neon-fox`,
  `59 fps`, `+0 KB` PSRAM leak, zero ghosting) and covered by 25 new host tests.

### Performance Optimizations (Items #1–#8)

- **#1 lwIP PSRAM TCP Buffers & `TCP_NODELAY` (`sdkconfig.defaults`, `net_http.c`, `net_stream.c`):**
  Enabled `CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y` with
  `CONFIG_WIFI_RMT_CACHE_TX_BUFFER_NUM=0` (required because the ESP32-C6
  co-processor has no PSRAM), 32 KB `TCP_SND_BUF`/`TCP_WND`, expanded
  `RECVMBOX`/`TCPIP_RECVMBOX` + `SACK_OUT`, and `TCP_NODELAY` across servers.
- **#2 Cached Overlay Sprites + Core-1 HW PPA Blend (`face_hud`, `face_prompt`, `face_widget`, `face_app.c`):**
  Added state-keyed lazy PSRAM ARGB8888 overlay sprites with dynamic thin
  progress/TTL bar updates and Core-1 ESP32-P4 `PPA_OPERATION_BLEND` (128B-aligned,
  in-place RGB565 blend with 32-bit SWAR fallback), freeing sprites and PPA client
  immediately on close/dismiss/clear/sleep/media/OTA (`+0 KB` steady PSRAM).
- **#3 Persistent HTTP/1.1 Keep-Alive (`tools/c/kag_client.c`, `face-mcp`, `face-ctl`, `face-desk`):**
  Reuses persistent HTTP/1.1 keep-alive connections across tool calls with strict
  GET/HEAD-only stale-socket retry (`H1`) and `MSG_PEEK` unread-byte eviction (`M2`).
- **#4 Camera Hub PPA SRM `640×360` MJPEG, PPA Mirror & EventGroup Wakeups (`camera.c`):**
  Hardware PPA SRM downscales `:81/stream` MJPEG frames to `640×360` (~13 KB vs
  ~97 KB) and accelerates Mirror Mode while keeping `GET /api/snapshot` at full
  native `1288×728` resolution; replaced polling sleeps with per-consumer
  FreeRTOS EventGroup wakeups (2 MJPEG + 4 snapshot bits).
- **#5 `face_render` & `face_text` Hot-Loop Acceleration (`face_render.c`, `face_text.c`):**
  32-bit SWAR RGB565 blending, 32-bit opaque span fills, active-edge polygon
  rasterizer, `sqrtf`-free tilted `fill_ellipse_fast()`, cached heart/star/drop
  vertices, single-raster dual-eye symbol compositing, and dirty-box HUD pill
  overlap tracking.
- **#6 Async `:80` Heavy HTTP Workers (`net_http.c`):**
  Offloads slow `/api/snapshot`, `/api/screenshot`, and `/api/mic` handlers onto
  a bounded async worker queue (`HTTP_ASYNC_QUEUE_DEPTH=2`, clean `httpd_stop()`
  drain guard) so fast control endpoints (`/api/info`, `/api/cmd`) never suffer
  head-of-line blocking on `:80`.
- **#7 Host `face-stream` Fixed-Point Bilinear Upscaler (`tools/c/kag_media.c`, `face_stream.c`):**
  Replaced floating-point frame scaling with integer fixed-point bilinear scaling
  (`50` `1024×600` demo frames rendered in `67 ms`).
- **#8 Host `face-voice` 512-Tap Ring-Buffer NLMS AEC (`tools/c/kag_dsp.c`, `face_voice.c`):**
  Upgraded host acoustic echo cancellation to a 512-tap ring-buffer NLMS filter
  (offline self-test ERLE **`200.8 dB`**).

### Real-Board Verification & Before/After Benchmarks (`e81c042`)

- **Host & firmware unit tests:** `make -C firmware/face/tests/host test`
  **3,288 checks, 0 failed** (`face_test` `2,311` + `test_m23_m24` `535` +
  `test_m25_m27` `442`, `0` warnings); `make -C tools test asan`
  **1,079 checks, 0 failed** under both `-O2` and ASan/UBSan/LSan (`0` leaks).
- **Version bump (`1.0.2`):** Bumped `PROJECT_VER`/`project(kagamian VERSION 1.0.2)`
  in `firmware/face/CMakeLists.txt` and `MCP_SERVER_VERSION` to `"1.0.2"` in
  `tools/c/face_mcp.c`.
- **Dual-slot Wi-Fi OTA (`firmware/face/build/kagamian.bin`, `2,020,384 B`, 0 warnings):**
  Verified `ota_1 -> ota_0` (`143.66 s` / `13.7 KB/s` over v1.0.1 lwIP) and
  `ota_0 -> ota_1` (`58.9 s` / `33.5 KB/s` on new 32 KB lwIP under congested
  2.4 GHz channel-1 Wi-Fi; 1 transient mid-upload reboot on first attempt, clean
  serial-verified run on retry); both `ota_0` and `ota_1` `valid`, running
  `ota_1`, `boot_healthy: true`, `free_internal_kb: 160 KB` at boot (`108–118 KB`
  steady after lazy camera/audio init).
- **Targeted hardware verification of all 8 optimizations:**
  - **#2 Visual & memory checks:** HUD (`18 fps`), Prompt (`24 fps`), and Widget
    (`26–30.5 fps`) verified via `/api/screenshot` (`1024×600`, crisp translucency,
    zero ghosting, exact **`+0 KB` PSRAM delta** on close/dismiss/clear).
  - **#4 Camera Hub:** cold `GET /api/snapshot` confirmed full **`1288×728`**
    (`65.8 KB`); `:81/stream` confirmed **`640×360`** (`~13.0 KB`/frame,
    **`6.83 fps` warm**); **2 concurrent `:81/stream` clients** streamed
    simultaneously (`12` & `13` valid `640×360` frames, `0` stalls, `+0 KB`
    PSRAM); PPA Mirror verified via `/api/screenshot` (`1024×600`, `CAM` badge +
    exit pill, `+0 KB` PSRAM).
  - **#6 Zero head-of-line blocking on `:80`:** 5 consecutive `GET /api/info`
    requests returned HTTP `200` (min `93 ms`) *during* muted `GET /api/mic?ms=1500`
    (valid `132,344 B` 44.1 kHz RIFF WAVE); 3 consecutive `GET /api/info` requests
    returned HTTP `200` in `165 / 198 / 195 ms` (`558 ms` total) *before* a
    concurrent `967 ms` cold `GET /api/snapshot` finished.
  - **#3, #7, #8 Host tools:** `face-mcp` completed 10 live consecutive
    `face_state`/`face_express` calls over persistent keep-alive with `0` errors
    (warm calls down to `12.4 ms`, `53.5 ms` p50 vs `607 ms` cold connect);
    `face-stream --demo --pip --seconds 3` delivered `30/30` `656×540` frames
    (`0` dropped, `+0 KB` PSRAM; `--dry-run` `0.067 s` for 50 frames);
    `face-voice --dry-run` passed in `6 ms` (`200.8 dB` ERLE).
- **Full 7-suite `face-bench` (`kosmo-bot`, muted) vs `benchmarks/baseline.json`:**
  All 7 suites `ok: true`, `restore_ok: true`, **`+0 KB` global PSRAM delta**
  (`25,258 -> 25,258 KB`, `+0 KB` on every individual suite), `0` on-device
  compute or memory regressions (`17/17` render metrics improved):
  - `render.neutral`: `57.0 -> 59.5 fps` (`+4.4%`), `14,382 -> 11,409 us` (**`-20.7%`**)
  - `render.thinking`: `31.0 -> 60.5 fps` (**`+95.2%`**), `21,180 -> 12,725 us` (**`-39.9%`**)
  - `render.love`: `29.5 -> 37.5 fps` (**`+27.1%`**), `28,786 -> 15,709 us` (**`-45.4%`**)
  - `render.starstruck`: `30.0 -> 35.5 fps` (**`+18.3%`**), `26,452 -> 15,862 us` (**`-40.0%`**)
  - `render.say_bubble`: `30.5 -> 31.0 fps` (`+1.6%`), `23,082 -> 17,531 us` (**`-24.0%`**)
  - `render.hud_open`: `12.5 -> 18.0 fps` (**`+44.0%`**), `73,730 -> 48,959 us` (**`-33.6%`**)
  - `render.face_prompt`: `12.5 -> 24.0 fps` (**`+92.0%`**), `71,534 -> 34,334 us` (**`-52.0%`**)
  - `render.face_widget`: `20.5 -> 30.5 fps` (**`+48.8%`**), `40,162 -> 27,011 us` (**`-32.7%`**)
  - `camera.mjpeg.fps`: `2.33 -> 6.78 fps` (**`+191.0%`**); `camera.multi.warm_snapshot_ms`: `2,823.5 -> 1,457.5 ms` (**`-48.4%`**); peak 4-consumer free PSRAM `17,084 -> 18,153 KB` (**`+1,069 KB` headroom**)
  - `net.ws_ping.p50`: `113.10 -> 60.59 ms` (**`-46.4%`**); `media.vcaf.upload_ms`: `325.25 -> 131.57 ms` (**`-59.5%`**); `voice.ptt_stop_ms`: `3,267.14 -> 2,449.40 ms` (**`-25.0%`**); `voice.duplex.disconnects: 0`, `stale_dropped: 5`; `display` `20/20` fs & `20/20` PiP (`0` dropped).
  - *Wi-Fi RF note:* Active host `wlan0` 802.11 power-save on congested 2.4 GHz
    channel 1 produced `306.4 ms` avg (`528 ms` max) RTT even to the LAN router
    gateway, accounting for the 12 over-the-air Wi-Fi latency/throughput `FAIL`s
    against the quiet-RF M22 `benchmarks/baseline.json` (which remains pinned).

## [1.0.1] - 2026-12-22

Complete rewrite of all host tooling from Python to pure C11 (`0` tracked `.py`
files remaining in the repository), building 8 native binaries into `tools/bin/`
via `make -C tools` with zero warnings under `-Wall -Wextra -Werror -Wshadow`
and 991 passing native C host tests under both `-O2` and ASan/UBSan/LSan
(including three rounds of Codex peer-review audit hardening across all 8 binaries).

### Highlights

- **Shared Pure-C11 Host Foundation (`tools/c/kag_*.{h,c}`)**
  - `kag_json.{h,c}`: strict RFC 8259 dynamic JSON DOM, `\uXXXX` + UTF-16
    surrogate pair decoding, raw UTF-8 serializer, and `M-22` UTF-8 boundary-safe
    truncation.
  - `kag_fs.{h,c}`: `R2-M28-M7` `0700` private dir validation (`O_DIRECTORY|O_NOFOLLOW`),
    `R2-M28-M6` atomic `O_CREAT|O_EXCL|O_NOFOLLOW` `0600` temp + `fsync` + `renameat`
    writes, path confinement, and `M28-L2` scrapbook ID validation.
  - `kag_net.{h,c}`: POSIX TCP, HTTP/1.1 keep-alive + streaming `fd` upload,
    `libcurl` HTTPS helpers, `.local` mDNS resolution, and RFC 6455 WebSocket
    (`Sec-WebSocket-Accept` SHA-1 verification, `F41` piggyback preservation,
    `M-3` peek timeout safety, `R2-X1` recursive `send_lock` + auto-PONG).
  - `kag_media.{h,c}`: `M-6` `VCSD` codec, `libjpeg` RGB24 encode/decode, `VCAF`
    builder, GIF delay parser, `fork`/`execvp` `ffmpeg` transcoding (zero shell),
    and frame-diff scoring.
  - `kag_dsp.{h,c}`: `M-6` `VCVA` codec, 128-tap NLMS AEC (`201.6 dB` ERLE),
    adaptive VAD, utterance segmenter, wake gate, WAV helpers, and `M-28`
    `espeak-ng | ffmpeg` TTS pipeline.
  - `kag_client.{h,c}`: complete M1–M28 host client API matching every protocol
    endpoint, normalizer, and safety guard.
- **8 Native Pure-C11 Host Binaries (`make -C tools`, output in `tools/bin/`)**
  - `tools/bin/serial-capture` & `tools/bin/face-cmd` (zero external deps, `libc`
    only; raw `termios`, DTR/RTS reset, PTY-tested base64 capture & WAV output).
  - `tools/bin/face-ctl` (complete M1–M28 CLI over TCP/WS/HTTP with bare-`ota`
    safety guard, `<= 24` synth note limit, scrapbook `id+all` rejection, and
    atomic `0600` saves).
  - `tools/bin/face-mcp` (**v1.0.1**, 39 MCP stdio tools with 100% schema parity,
    `I-8` strict JSON-RPC 2.0 validation, `M28-H1`/`R2-M28-M1` strict booleans &
    `id+all` rejection, `R2-M28-M6`/`M7` atomic `0600` writes, zero shell).
  - `tools/bin/face-stream` (`:83/ws/display` `VCSD` live demo/image/video
    streamer with `CLOCK_MONOTONIC` pacing and tap-to-dismiss).
  - `tools/bin/face-voice` (PTT + full-duplex `:82/ws/voice` `--chat`/`--soak-seconds`/`--tts-test`,
    128-tap NLMS AEC, atomic barge-in `gen`, `M-26`/`M-27`/`M-28` hardening).
  - `tools/bin/face-desk` (`--look`, `--sketch`, `--watch` Desk Vision with
    built-in `libjpeg` RGB24 heuristic, Vision API via `libcurl`, and `0700`/`0600`
    private captures).
  - `tools/bin/face-bench` (7-suite hardware benchmark & regression engine with
    all 10 Round-2 Codex gates, silent voice safety gate, verified state
    capture/restore, secret/RFC-1918 scrubbing, and baseline schema parity).
- **Removed All Python Host Scripts & Updated Integration**
  - Removed all 9 `tools/*.py` scripts (`git ls-files '*.py'` is now `0` files).
  - Updated `opencode.json` to invoke `./tools/bin/face-mcp`.
  - Updated `firmware/face/main/main.c` `help` text to reference `tools/bin/face-cmd`.

### Verification & Version Changes

- **Host C11 test suites (`make -C tools clean all test asan`):** **991 checks,
  0 failed** under `-O2` AND **991 checks, 0 failed** under ASan/UBSan/LSan
  (`0` warnings, `0` leaks/errors): `test_kag_core` (`345`), `test_ctl_mcp`
  (`280`), `test_svd` (`88`), `test_bench` (`240`), `test_serial` (`38`).
- **Codex peer-review audit hardening (Round 1 31/31 + 2 triage; Round 2 14/14; Round 3 6/6):**
  hardened OTA HTTP status/partition/rollback/uptime/`boot_healthy` verification
  and OOM-safe result construction, strict `face-bench` state type/range checks
  & mood/profile restore readback & `--no-restore` skip reporting, RFC 6455 WS
  fragmentation/Close/UTF-8/101-status validation & HTTP/1.1 `1xx`/TE/trailer
  parser & pre-connect header-injection checks, atomic `0600` `O_NOFOLLOW`
  `face-cmd` writes (preserving `libc`-only linkage) & `SIGPIPE`-safe `termios`
  save/restore, `face-mcp` strict JSON-RPC 2.0 envelope & `tools/call` `-32602`
  validation, bounded subprocess reaping + `CLOEXEC` + TTS timeout/cancellation
  error reporting, strict bounded float/seconds-to-ms conversions across all
  CLIs, nested `hw.env` 6-alias GPIO validation, `VCVA`/WAV/Base64 canonical
  checks, and `kag_json` NUL-key rejection.
- **Firmware C99 build & host tests:** bumped `PROJECT_VER` /
  `project(kagamian VERSION 1.0.1)` in `firmware/face/CMakeLists.txt`
  (`kagamian.bin` `0x1e49f0` B, 68% free, 0 warnings);
  `make -C firmware/face/tests/host test` **2,968 checks, 0 failed**.
- Bumped MCP server `serverInfo.version` to `"1.0.1"` in `tools/c/face_mcp.c`.
- **Real-board live QA verified (`v1.0.1`, all 8 pure-C11 binaries):**
  - Dual-slot Wi-Fi OTA via native C `./tools/bin/face-ctl`: bare `ota`
    refused cleanly (exit `1`), **OTA #1** (`ota_1 -> ota_0`, `54.3 s`,
    `35.7 KB/s`) & **OTA #2** (`ota_0 -> ota_1`, `50.25 s`, `38.6 KB/s`)
    verified `version: "1.0.1"`, `boot_healthy: true`, both slots `valid`.
  - Live hardware verification on `kagamian.local` + `/dev/ttyACM0`:
    `face-ctl` (M1–M28, prompt/widget/mind/canvas/world/sense/scrapbook/hw
    reserved-GPIO HTTP 400/muted synth 25-note reject/photo & screenshot
    `0600` JPEG), `face-mcp` (`serverInfo.version: "1.0.1"`, 39 tools, live
    calls + `id:""+all:true` reject), `face-stream` (`:83/ws/display` PiP
    30 frames, `0` dropped, `+0 KB` PSRAM), `face-desk` (`--look --no-wait`
    `0700`/`0600` captures + heuristic callouts), `face-voice` (muted duplex
    `--tts-test`, 93 down / 50 up / 43 ref frames, `0` disconnects, offline
    AEC ERLE `200.8 dB`), `face-bench` (`--quick` all 7 suites `ok: true`,
    `restore_ok: true`, `+0 KB` PSRAM / `-1 KB` internal RAM, 0 on-device or
    memory regressions, scrubbed JSON verified clean), and `face-cmd` +
    `serial-capture` (`--no-reset`, termios preserved, `libc`-only).

## [1.0.0] - 2026-12-22

First stable release for the **ESP32-P4X-Function-EV-Board** (ESP32-P4 rev v3.2,
JD9165 1024×600 DSI panel, OV02C10 camera, ES8311 audio, GT911 touch, ESP32-C6
Wi-Fi, IP101GR Ethernet, MicroSD). All 28 milestones (M1–M28) implemented,
hardened across four Codex peer-review rounds, dual-slot OTA verified on real
hardware, and backed by 2,968 passing C99 host unit tests.

### Highlights

- **Expressive Face Core & Custom Packs (M1–M15)**
  - Portable C99 expression engine (`face_core`), integer fixed-point RGB565
    dirty-box renderer (`face_render`, 57–60 fps `neutral`), and unified
    JSON/plain-text protocol (`face_proto`).
  - Portable `face_pack` loader with 7 built-in presets in `presets/`
    (`classic`, `cyberbot`, `mochi-cat`, `retro-crt`, `kosmo-bot`,
    `slime-spirit`, `neon-fox`), 8 built-in + custom keyframe animations, and
    power-safe dual-slot A/B SPIFFS persistence.
  - Corrected board hardware bring-up (JD9165 vendor init & timing, GPIO23
    backlight, GPIO27 reset, PA GPIO11, DSIN GPIO48 on shared `LDO_VO4`,
    `CONFIG_ESP_HOSTED_SDIO_RESET_ACTIVE_HIGH=y`, GT911 unmirrored touch).
  - Wi-Fi (`WIFI_PS_NONE`), non-fatal IP101GR RMII Ethernet, SNTP clock with
    night dim, mDNS (`kagamian.local`), Quick Controls HUD & NVS
    `face_prefs` persistence, MicroSD storage driver, cached themed speech
    bubbles, PPA-accelerated ephemeral GIF/JPEG/VCAF/video playback, lip-synced
    `POST /api/speak?async=1` + barge-in, non-blocking PTT `/api/mic/start|stop`,
    opt-in constant-time Bearer auth, and 3-phase PSRAM-buffered animated OTA
    with 3-frame boot health gate & rollback.
- **Full-Duplex Voice, Shared Camera Hub & Agent Runtime (M16–M18)**
  - `:82/ws/voice` full-duplex binary `VCVA` WebSocket with jitter buffer,
    120 ms echo tail, continuous `16k↔44.1k` resampling, playback reference
    FIFO, NLMS AEC host pipeline (`tools/face_voice.py`,
    `tools/face_voice_dsp.py`), and barge-in stale-frame drop.
  - Ref-counted Core-0 `cam_hub` serving Mirror Mode, up to 2 `:81/stream`
    MJPEG clients, warm snapshots, and anonymous `face_vision` simultaneously
    with unhideable top-left `CAM` / `MIC` / `OFFLINE` privacy badges.
  - Semantic agent runtime (`face_agent`): 10 activity states, atomic `perform`,
    8-slot priority+TTL arbitration, 5 NVS-persisted profiles, 5 s offline
    fallback, and OpenCode v2/v1 plugin (`tools/opencode-plugin/kagamian.mjs`).
- **Live Display Stream, Prompts, Widgets & Benchmarks (M19–M22)**
  - `:83/ws/display` inbound `VCSD` binary WebSocket with Core-0 HW JPEG + PPA
    double-buffered fullscreen (`1024×600`) and PiP (`656×540`) beside a lazy
    Core-1 `320×320` docked face (`tools/face_stream.py`), plus
    `POST /api/media?pip=1`.
  - Interactive dark-glass touch prompt cards (`face_prompt`), docked
    `progress`/`checklist`/`metrics` widgets (`face_widget`), UTF-8 smart
    punctuation, 18 colored `16×16` inline icons, corner-rounded AA text
    scaling, and proactive `wave`/`approach` attention triggers.
  - Turnkey conversational voice pipeline (`--duplex --chat`, `--tts-test`) and
    7-suite hardware benchmark & regression tool (`tools/face_bench.py`,
    `benchmarks/baseline-m18.json`, strict M22 `benchmarks/baseline.json`).
- **Glass Mind, Tactile Canvas, Synth, Sense, World, Scrapbook & HW Expansion (M23–M28)**
  - **M23:** `face_mind` Glass Mind live thought-graph (24 nodes / 40 edges /
    12 packets, touch tap/pin/dismiss → `mind_tap`) & Swarm Terrarium (12
    animated agent orbs), plus opt-in `KAGAMIAN_MIND=1` OpenCode plugin mirror.
  - **M24:** `face_canvas` Shared Tactile Canvas (user finger strokes, animated
    AI pen cursor, `arrow`/`box`/`circle`/`pin` callouts, `canvas_send`) &
    `POST /api/desk/look` frozen ISP backdrop (`tools/face_desk.py`).
  - **M25:** `face_synth` zero-flash procedural 44.1 kHz audio synth (6
    waveforms, 10 motifs, 3 ambient soundscapes, up to 24 custom notes with
    `delay_ms`, `fm_ratio`, `fm_index`, and `chord_mode`).
  - **M26:** `face_sense` Living Room Sense (`room_luma`/`room_mood`, `palm` &
    `nod` vision gestures, opt-in acoustic cue detector for
    `double_clap`/`knock`/`alarm`/`noisy`).
  - **M27:** `face_world` procedural Desk World dioramas (`bangkok`, `garden`,
    `cosmos` with animated Kosmo Bot; runtime `idle_mode`) & `scrapbook.{h,c}`
    Polaroid Memory Wall (MicroSD with capped SPIFFS fallback & carousel viewer).
  - **M28:** `hw_expand.{h,c}` opt-in, default-disabled expansion drivers
    (LEDC pan-tilt servo neck, RMT WS2812 bias-light aura, I2C SCD41/BME280
    sensor) protected by a strict 41-pin reserved-GPIO deny-list.
- **API, Dashboard & MCP Server v1.0.0**
  - Modularized firmware networking (`net_internal.h`, `net_conn.c`,
    `net_stream.c`, `net_http.c`, `net_m23.c`, `net_voice.c`, `net_display.c`)
    with `CONFIG_LWIP_MAX_SOCKETS=28` and embedded zero-CDN dashboard
    (`firmware/face/main/web/index.html`, `23,046 B`).
  - `tools/face_mcp.py` **v1.0.0** exposing **39 MCP tools** with strict
    JSON-RPC/argument validation and atomic `O_NOFOLLOW` `0o600` file writes.

### Hardening & Verification

- **Codex peer reviews resolved:**
  - M22 Round 1 (`56/57`; only Rule-6-protected `board-backup/restore.sh`
    excluded) & Round 2 (`0 Critical`, `21/21`).
  - M28 Round 1 (`22/22`) & Round 2 (`0 Critical`, `16/16`).
- **Live bugs caught & fixed:** Core-0/Core-1 sleep-telemetry publish race
  (`6d8a564`) and `face_app_set_ota_progress()` → `face_app_wake()`
  `s_engine_lock` self-deadlock (`b460860`, followed by a 280-function
  transitive mutex audit with 0 re-entrancy issues).
- **Tests & Hardware Baseline:**
  - `make -C firmware/face/tests/host test`: **2,968 checks, 0 failed**
    (`-std=c99 -Wall -Wextra -Werror`).
  - Dual-slot live Wi-Fi OTA verified on `ota_0` and `ota_1`
    (`boot_healthy: true`, `60 fps`, NVS prefs & `kosmo-bot` persisted).
  - Benchmarks: strict quiet-RF M22 `benchmarks/baseline.json` (`66 PASS,
    1 WARN, 0 FAIL, 4 NEW` vs M18, `+0 KB` PSRAM) and clean-rev `b460860`
    `benchmarks/m28-verification.json` (`0` on-device/memory regressions,
    `+0 KB` PSRAM, `render` `18/18 PASS` `neutral 57.0 fps / 13,247 us`).

### Version Changes

- Bumped firmware `PROJECT_VER` / `project(kagamian VERSION 1.0.0)` in
  `firmware/face/CMakeLists.txt` (reported in `/api/info` and boot metadata).
- Bumped MCP server `SERVER_INFO["version"]` to `"1.0.0"` in
  `tools/face_mcp.py`.
- Note: Unplugged physical peripherals (RJ45 Ethernet link, physical MicroSD
  card R/W, CMOS cold power-off, and optional servo/WS2812/I2C add-ons) remain
  documented as not yet exercised on live hardware.

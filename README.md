<p align="center">
  <img src="docs/assets/kagamian-logo.png" alt="Kagamian logo" width="220">
</p>

<h1 align="center">Kagamian</h1>

<p align="center">
  <strong>An expressive AI desk companion for ESP32-P4.</strong>
</p>

<p align="center">
  <em>Kagami</em> (鏡 — Japanese for mirror: nods to the glass, vision, and reflection) + <em>Companion</em>.
  A real-time face, full-duplex voice, vision, thought-graph, tactile canvas, and ambient presence on a 7-inch touchscreen.
</p>

Kagamian turns an **ESP32-P4X-Function-EV-Board** (ESP32-P4 rev v3.2, 1024×600
JD9165 DSI touch panel, OV02C10 camera, ES8311 audio, ESP32-C6 Wi-Fi, IP101GR
Ethernet, MicroSD) into a physical desk companion that AI agents drive over
USB, Wi-Fi, or wired Ethernet (`kagamian.local`). It combines portable C99
firmware with pure-C11 native host tools (`tools/bin/*`), a 43-tool MCP v1.4.0 server, an
OpenCode plugin, and a 7-suite hardware benchmark runner — zero Python runtime
dependencies.

## Screenshots

All screenshots are real `1024×600` framebuffer captures directly from the ESP32-P4 board (`GET /api/screenshot`).

<table>
  <tr>
    <td align="center" width="50%">
      <img src="docs/reference/neon-fox-say.jpg" alt="Neon Fox face pack with speech bubble and Wi-Fi indicator" width="460"><br>
      <strong>Custom face packs &amp; speech bubbles</strong><br>
      <sub><code>Neon Fox</code> JSON preset, rich typography &amp; top-right Apps, Wi-Fi &amp; Controls pills</sub>
    </td>
    <td align="center" width="50%">
      <img src="docs/reference/m20-prompt-card.jpg" alt="Interactive dark-glass touch prompt card over Kosmo Bot" width="460"><br>
      <strong>Interactive touch prompts</strong><br>
      <sub>Dark-glass approval cards with inline icons, styled buttons &amp; timer</sub>
    </td>
  </tr>
  <tr>
    <td align="center" width="50%">
      <img src="docs/reference/m21-widget-checklist.jpg" alt="Docked native checklist widget beside Kosmo Bot" width="460"><br>
      <strong>Docked native widgets</strong><br>
      <sub>Live <code>progress</code>, <code>checklist</code> &amp; <code>metrics</code> cards beside the active face</sub>
    </td>
    <td align="center" width="50%">
      <img src="docs/reference/m19-display-stream-pip.jpg" alt="Live Picture-in-Picture display stream beside docked face" width="460"><br>
      <strong>Live PiP display stream (<code>:83/ws/display</code>)</strong><br>
      <sub><code>656×540</code> HW JPEG + PPA video stream beside a docked <code>320×320</code> face</sub>
    </td>
  </tr>
  <tr>
    <td align="center" width="50%">
      <img src="docs/reference/m23-glass-mind.jpg" alt="Glass Mind interactive vector thought-graph" width="460"><br>
      <strong>Glass Mind thought-graph</strong><br>
      <sub>Real-time spring-physics node graph with states &amp; arcing packets</sub>
    </td>
    <td align="center" width="50%">
      <img src="docs/reference/m23-swarm-terrarium.jpg" alt="Swarm Terrarium multi-agent visualizer" width="460"><br>
      <strong>Swarm Terrarium</strong><br>
      <sub>Multi-agent orb visualizer showing worker status &amp; message traffic</sub>
    </td>
  </tr>
  <tr>
    <td align="center" width="50%">
      <img src="docs/reference/m24-tactile-canvas.jpg" alt="Shared Tactile Canvas with vector shapes and callouts" width="460"><br>
      <strong>Shared Tactile Canvas</strong><br>
      <sub>Bidirectional drawing, spatial callouts &amp; optional Desk Vision backdrop</sub>
    </td>
    <td align="center" width="50%">
      <img src="docs/reference/m27-desk-world-bangkok.jpg" alt="Living Desk World procedural skyline diorama with Kosmo Bot" width="460"><br>
      <strong>Living Desk World</strong><br>
      <sub>24-hour procedural idle dioramas (<code>bangkok</code>, <code>garden</code>, <code>cosmos</code>) with clock</sub>
    </td>
  </tr>
  <tr>
    <td align="center" width="50%">
      <img src="docs/reference/m29-ruview-3d.jpg" alt="RuView 3D Isometric Holographic Room showing Wi-Fi CSI human sensing" width="460"><br>
      <strong>RuView 3D Holographic Room (Wi-Fi CSI)</strong><br>
      <sub>Onboard ESP32-C6 CSI wave ribbon, Fresnel rings &amp; 3D wireframe silhouettes</sub>
    </td>
    <td align="center" width="50%">
      <img src="docs/reference/m30-app-launcher.jpg" alt="Kagamian OS 2-way touchscreen App Launcher with 12 built-in apps and HOST LIVE indicator" width="460"><br>
      <strong>Kagamian OS App Launcher</strong><br>
      <sub>Tap-to-launch 4×3 grid with 16 vector icons, paging &amp; 2-way <code>face-os</code> sync</sub>
    </td>
  </tr>
  <tr>
    <td align="center" width="50%">
      <img src="docs/reference/m29-ruview-3d-pose.jpg" alt="RuView 17-keypoint 3D Pose Stream over UDP showing two glowing wireframe skeletons" width="460"><br>
      <strong>RuView 17-Keypoint 3D Pose Stream (<code>:5005</code>)</strong><br>
      <sub>Host-fed COCO-17 multi-person wireframe skeletons (<code>0xC5110006</code>) over UDP</sub>
    </td>
    <td align="center" width="50%">
      <img src="docs/reference/m27-scrapbook-polaroid.jpg" alt="Physical Scrapbook Polaroid viewer showing pinned Kosmo Bot capture" width="460"><br>
      <strong>Physical Scrapbook Polaroid Viewer</strong><br>
      <sub>Pinned screen &amp; camera memories in a MicroSD / SPIFFS Polaroid carousel</sub>
    </td>
  </tr>
</table>

## Why Kagamian?

- **Expressive face & custom packs**: portable C99 expression engine
  (`face_core`), integer fixed-point RGB565 dirty-box renderer (`face_render`,
  57–60 fps `neutral`), `face_pack` JSON loader with 7 built-in presets in
  `presets/` (including `kosmo-bot`), 8 built-in + custom keyframe animations,
  and power-safe dual-slot A/B SPIFFS persistence.
- **Glass Mind & Swarm Terrarium**: real-time vector thought-graph
  (`face_mind`, up to 24 nodes / 40 edges / 12 arcing packets) with spring
  physics, touch tap/pin/dismiss (`mind_tap`), mini-agent orb swarm mode, and
  optional `KAGAMIAN_MIND=1` OpenCode plugin mirroring.
- **Shared Tactile Canvas & Desk Vision**: bidirectional drawing overlay
  (`face_canvas`) with finger strokes, animated stroke-by-stroke AI pen cursor,
  spatial callouts (`arrow`, `box`, `circle`, `pin`), frozen ISP backdrop
  capture (`POST /api/desk/look`), and `tools/bin/face-desk` (`--look`,
  `--sketch`, `--watch`).
- **Full-duplex voice & procedural synth**: `:82/ws/voice` binary `VCVA`
  WebSocket with jitter buffer, 120 ms echo tail, continuous `16k↔44.1k`
  resampling, NLMS AEC host pipeline (`tools/bin/face-voice --duplex --chat`),
  barge-in, lip-synced `POST /api/speak?async=1`, plus a zero-flash 44.1 kHz
  procedural synth (`face_synth`: 6 waveforms, 10 motifs, 3 ambient soundscapes,
  and custom notes with `delay_ms`, `fm_ratio`, `fm_index`, `chord_mode`).
- **Live display streaming & Picture-in-Picture**: `:83/ws/display` binary
  `VCSD` WebSocket with Core-0 HW JPEG + PPA double-buffered fullscreen
  (`1024×600`) and PiP (`656×540`) beside a lazy Core-1 `320×320` docked face
  (`tools/bin/face-stream`), plus ephemeral GIF/JPEG/VCAF media (`?pip=1`).
- **Touch prompts, native widgets & rich typography**: dark-glass tappable
  prompt cards (`face_prompt`), docked `progress`/`checklist`/`metrics` widgets
  (`face_widget`), UTF-8 smart punctuation, 18 inline `16×16` color icons, and
  corner-rounded anti-aliased text scaling.
- **Living Room Sense, Desk World & Physical Scrapbook**: anonymous ambient
  light sync and `palm`/`nod` vision gestures, opt-in acoustic cue detection
  (`double_clap`, `knock`, `alarm`, `noisy`), procedural 24h dioramas
  (`bangkok`, `garden`, `cosmos` with animated Kosmo Bot), and a Polaroid
  carousel on MicroSD with automatic capped SPIFFS fallback.
- **Agent runtime, 43-tool MCP & opt-in hardware expansion**: priority+TTL
  arbitration with 10 activity states and 5 NVS-persisted profiles
  (`face_agent`), `tools/bin/face-mcp` **v1.4.0 (43 tools)**, and
  default-disabled `hw_expand` drivers (LEDC pan-tilt servo neck, RMT WS2812
  bias-light aura, I2C SCD41/BME280) guarded by a 41-pin reserved-GPIO deny-list.
- **Kagamian OS App Launcher & 2-way host companion**: tap the top-right
  `[ ⊞ ]` pill to open a paginated 4×3 dark-glass grid (`face_launcher`,
  16 procedural vector icons, 12 built-in + up to 4 dynamic host apps) that
  launches local modes on-device and broadcasts `app_launch`/`app_close` events
  to `tools/bin/face-os` over TCP `:5555` (`HOST LIVE` heartbeat badge, live
  `running`/badge sync for `voice_chat`, `screen_stream`, `desk_look`,
  `next_pack`, `mind`, and custom `--app` commands). Exiting any app launched
  from the grid returns straight to the launcher (`Ambient`/`Vision AI` toggle
  in place), and tapping **Desk Look** opens a live unmirrored camera
  viewfinder with **SNAP & ANNOTATE** and **EXIT** controls, and tapping
  **Controls** opens a dedicated full-screen 2-column dark-glass settings page
  (`face_hud_page.c`) with sliders, quick toggles, timeout/idle mode, and live
  device telemetry (no face overlay underneath).
- **Wi-Fi Vision (RuView CSI)**: portable C99 `face_ruview` DSP + `1024×600`
  RGB565 **3D Isometric Holographic Room** (default, with `2D / 3D` touchscreen
  toggle, 3D CSI wave ribbon, Fresnel floor rings & glowing 3D wireframe
  silhouettes, [screenshot](docs/reference/m29-ruview-3d.jpg)) + 2D Fresnel radar
  & 64-channel waterfall UI (ADR-018/039/069/063 + optional host-fed
  `0xC5110006` 17-joint COCO 3D skeleton stream), custom onboard ESP32-C6
  ESP-Hosted `v2.11.0` CSI coprocessor firmware (`firmware/c6-csi-slave/`,
  flashed over SDIO OTA), optional UDP `:5005` mesh ingestion, and
  `tools/bin/face-ruview --pose3d` (disabled by default at boot).

## Build and flash

Requires **ESP-IDF v6.1.1** (v5.4.4, v5.5.2, or v6.0+ for ESP32-P4 rev v3.0+)
for firmware builds, and a C11 compiler (`cc`) with `libcurl` and `libjpeg`
for the native host tools (`serial-capture` and `face-cmd` need only `libc`).
`tools/esp-env.sh` loads ESP-IDF and handles serial-port group permissions
automatically.

```bash
git clone https://github.com/visorcraft/Kagamian.git
cd Kagamian

# Build all 10 pure-C11 host tools (tools/bin/*) and run 1,097 host tests (-O2 + ASan/UBSan)
make -C tools all test
make -C tools asan

# Build and flash firmware over USB
tools/esp-env.sh idf.py -C firmware/face build
tools/esp-env.sh idf.py -C firmware/face -p /dev/ttyACM0 flash
tools/esp-env.sh ./tools/bin/serial-capture --seconds 15

# Or update over Wi-Fi (dual-slot animated OTA with boot health gate)
./tools/bin/face-ctl ota firmware/face/build/kagamian.bin

# Run all portable C99 firmware host unit tests (3,640 checks, -Wall -Wextra -Werror)
make -C firmware/face/tests/host test

# Self-test baseline (9/9 on board or in esp-emu) or factory restore
tools/esp-env.sh idf.py -C firmware/selftest -p /dev/ttyACM0 flash
board-backup/restore.sh
```

See [04-build-flash-watch.md](docs/04-build-flash-watch.md) for console
diagnostics, emulator runs, and flashing details.

## CLI quick start

Build the host binaries once with `make -C tools`. Once Wi-Fi credentials are
saved in NVS via the USB console (`wificonnect SSID PASS`), Kagamian advertises
**`kagamian.local`** via mDNS and serves TCP JSON `:5555`, HTTP/WS + zero-CDN
dashboard `:80`, MJPEG `:81/stream`, voice WS `:82/ws/voice`, and display WS
`:83/ws/display`:

```bash
# Expressions, speech bubbles & custom packs
./tools/bin/face-ctl stats
./tools/bin/face-ctl express happy --intensity 0.9 --ms 1500
./tools/bin/face-ctl say "Ready to ship! 🚀" --face excited
./tools/bin/face-ctl preset load kosmo-bot
./tools/bin/face-ctl animate celebrate

# Interactive prompts, widgets & Picture-in-Picture media
./tools/bin/face-ctl prompt "🚀 Deploy v1.0?" --body "Checks green ✅" \
  --button "ship:✅ Ship:success" --button "hold:❌ Hold:danger" --wait
./tools/bin/face-ctl widget progress "Building ⚡" --subtitle "Linking..." --value 75
./tools/bin/face-ctl show /tmp/clip.gif --ms 5000 --pip --caption "BOOM!"

# Glass Mind, Tactile Canvas & Desk Vision (M23–M24)
./tools/bin/face-ctl mind show --mode mind --title "Debug Graph" --node "root:Boot:root:pinned"
./tools/bin/face-ctl canvas show --mode draw --title "Co-Sketch"
./tools/bin/face-desk --look --no-wait

# Synth, Room Sense, Desk World, Scrapbook & HW expansion (M25–M28)
./tools/bin/face-ctl synth eureka
./tools/bin/face-ctl world on --scene bangkok
./tools/bin/face-ctl scrapbook list
./tools/bin/face-ctl hw status

# Kagamian OS App Launcher & 2-way host companion
./tools/bin/face-ctl launcher open
./tools/bin/face-os --host kagamian.local

# RuView Wi-Fi CSI human sensing (M29, 3D holo default or 2D radar, C6 v2.11.0 or UDP :5005)
./tools/bin/face-ctl ruview on --sensing on --c6 on --udp off --hz 20 --view 3d
./tools/bin/face-ruview --host kagamian.local --pose3d --persons 2 --seconds 5

# Live display stream, conversational voice & hardware benchmarks
./tools/bin/face-stream --demo --pip --seconds 5
./tools/bin/face-voice --duplex --chat \
  --llm-url http://localhost:11434/v1/chat/completions --llm-model llama3.2
./tools/bin/face-bench --host kagamian.local --compare benchmarks/baseline.json
```

See [12-api-voice-vision-agents.md](docs/12-api-voice-vision-agents.md) for
every HTTP, WebSocket, TCP, and MCP endpoint.

## Defaults and important limits

- Automatic expression sounds default to **off** (`sound: false`).
- Desk World `idle_mode` defaults to **`"sleep"`** and is runtime-only (resets
  to `"sleep"` on reboot).
- Living Room Sense (`room_sync`, `acoustic`, `gestures`, `auto_pause_on_palm`),
  RuView Wi-Fi CSI (onboard ESP32-C6 CSI & unauthenticated UDP `:5005` —
  enable UDP only on trusted LANs), and hardware expansion (`hw_expand`: servo,
  WS2812 aura, I2C sensor) all default to **disabled**; a strict 41-pin
  reserved-GPIO deny-list protects board buses and
  display/audio/C6/Ethernet/MicroSD/USB pins.
- Networking budgets sockets inside `CONFIG_LWIP_MAX_SOCKETS=28`.
- Dual-slot OTA buffers the image in PSRAM, validates a 3-frame boot health gate
  before canceling rollback, and preserves NVS settings & active face pack.
- `firmware/face/main/main.c` applies the Espressif-confirmed ESP32-P4 L1
  D-cache arbiter workaround (`L1D=0, L1I=2, L2=2`, `IDFGH-18624` /
  `espressif/esp-idf#19369`) at early boot for reliable dual-slot OTA and
  restarts on ESP-IDF v6.1.1 (see [06-troubleshooting.md](docs/06-troubleshooting.md)).
- Hardware not yet exercised while physically unplugged: wired RJ45 Ethernet
  link, physical MicroSD card R/W, CMOS battery cold power-off, and optional
  servo/WS2812/I2C add-ons.

## Data, privacy, and storage

| Data | Location | Notes |
| --- | --- | --- |
| Wi-Fi credentials, preferences, auth token, profile | On-device NVS | Persists across reboots & OTAs; never committed to git |
| Active custom face pack (<= 48 KB) | On-device SPIFFS (`pack_a`/`pack_b`) | Power-safe dual-slot A/B storage with fallback |
| Scrapbook Polaroid cards | `/sdcard/scrapbook/` or SPIFFS fallback | Up to 32 SD cards, or 4-card capped SPIFFS ring buffer |
| Host captures & Desk Vision saves | Private `0o700` temp dir | Atomic `O_NOFOLLOW` `0o600` writes, no-overwrite default |

- **Unhideable privacy badges**: hardware-layer top-left `CAM`, `MIC`, and
  `OFFLINE` indicators render unconditionally over face, mirror, media,
  display stream, Mind, Canvas, World, and Scrapbook modes.
- **Anonymous local vision**: `face_vision` processes low-res motion/luma/skin
  heuristics on-device with zero identity storage and zero cloud upload.
- **Opt-in Bearer auth**: constant-time token checks (`face_auth` NVS, off by
  default for home-LAN use) with monotonic `s_auth_gen` session invalidation
  and minimal unauthenticated `/api/info` discovery.
- **Zero telemetry, zero CDN**: the embedded web dashboard (`24,450 B`) loads
  no external scripts, fonts, or images.

## Documentation

Start at the [documentation index](docs/README.md).

| Need | Document |
| --- | --- |
| Custom face packs, A/B storage, UTF-8/icons & animations | [11-custom-faces.md](docs/11-custom-faces.md) |
| Full API, `:82` voice, `:83` display stream, M23–M29 & MCP v1.4.0 | [12-api-voice-vision-agents.md](docs/12-api-voice-vision-agents.md) |
| Hardware benchmark suite, M18/M22 baselines & M28 verification | [benchmarks/README.md](benchmarks/README.md) |
| Build, flash, OTA & USB console commands | [04-build-flash-watch.md](docs/04-build-flash-watch.md) |
| Board hardware, corrected pinout & verified parts | [01-the-board.md](docs/01-the-board.md) |
| Toolchain paths, serial permissions & setup | [02-this-computer.md](docs/02-this-computer.md) |
| ESP-IDF version limits, flash layout & `sdkconfig` choices | [03-esp-idf-for-this-chip.md](docs/03-esp-idf-for-this-chip.md) |
| Factory firmware backup & restore | [05-backup-and-restore.md](docs/05-backup-and-restore.md) |
| Running firmware without the board (`esp-emu`) | [09-emulators.md](docs/09-emulators.md) |
| Troubleshooting symptoms, causes & fixes | [06-troubleshooting.md](docs/06-troubleshooting.md) |
| Plain-language glossary | [07-glossary.md](docs/07-glossary.md) |
| Chronological engineering log (2026-12-21 – 2026-12-23) | [08-record-2026-12-21.md](docs/08-record-2026-12-21.md) |
| Release notes (`v1.4.0`) | [CHANGELOG.md](CHANGELOG.md) |

## Repository layout

```text
firmware/selftest/              known-good board self-test (9/9)
firmware/face/                  Kagamian ESP32-P4 firmware (kagamian.bin)
  components/face_core/         portable expression engine & gaze model
  components/face_render/       RGB565 renderer (integer bg, dirty rects)
  components/face_proto/        unified JSON & plain-text protocol + strict decoders
  components/face_text/         8x16 UTF-8/icons/AA typography & cached speech bubbles
  components/face_hud/          top-right pills + full-screen OS Controls page (face_hud_page.c)
  components/face_prompt/       interactive dark-glass touch prompt cards
  components/face_widget/       docked progress, checklist & metrics widgets
  components/face_gif/          pure-C99 GIF87a/89a LZW decoder
  components/face_pack/         custom face pack JSON loader & keyframe player
  components/face_voice/        VCVA framing, jitter buffer, 16k<->44.1k resamplers, ref FIFO
  components/face_vision/       anonymous YCbCr/motion presence, attention & palm/nod gestures
  components/face_agent/        semantic activity leases, priority arbitration & personalities
  components/face_mind/         Glass Mind thought-graph & Swarm Terrarium visualizer (M23)
  components/face_canvas/       Shared Tactile Canvas & Desk Vision annotation overlay (M24)
  components/face_synth/        procedural expressive PCM16 audio synth & ambients (M25)
  components/face_sense/        Living Room Sense acoustic cues & light-sync (M26)
  components/face_world/        Living Desk World procedural RGB565 idle diorama (M27)
  components/face_ruview/       RuView Wi-Fi CSI DSP, 3D holo room, RF radar & 17-KP pose visualizer
  components/face_launcher/     Kagamian OS 4x3 dark-glass app launcher & 16 vector icons
firmware/c6-csi-slave/          custom ESP32-C6 ESP-Hosted v2.11.0 CSI firmware (M29)
presets/                        7 built-in JSON face packs (classic..neon-fox, kosmo-bot)
benchmarks/                     hardware benchmark guide, M18/M22 baselines & M28 verification
tools/esp-env.sh                ESP-IDF environment & serial permission wrapper
tools/Makefile                  builds all 10 C11 host tools (tools/bin/*) & 5 test suites (1,097 checks)
tools/c/                        pure-C11 host foundation (kag_*) & native tool sources:
  serial_capture.c              -> tools/bin/serial-capture (libc-only USB capture)
  face_cmd.c                    -> tools/bin/face-cmd (libc-only USB command/shot/mic CLI)
  face_ctl.c                    -> tools/bin/face-ctl (Wi-Fi CLI: TCP/WS/HTTP/M1-M29/OTA/C6-OTA)
  face_mcp.c                    -> tools/bin/face-mcp (MCP stdio server v1.4.0, 43 tools)
  face_stream.c                 -> tools/bin/face-stream (live :83/ws/display VCSD streamer)
  face_voice.c                  -> tools/bin/face-voice (PTT & full-duplex :82/ws/voice + NLMS AEC)
  face_desk.c                   -> tools/bin/face-desk (Desk Vision --look, --sketch, --watch)
  face_ruview.c                 -> tools/bin/face-ruview (RuView UDP :5005 simulator, 3D pose streamer & monitor)
  face_os.c                     -> tools/bin/face-os (2-way Kagamian OS host companion daemon)
  face_bench.c                  -> tools/bin/face-bench (7-suite hardware benchmark & regression CLI)
tools/opencode-plugin/          OpenCode v2/v1 semantic activity plugin (+ KAGAMIAN_MIND=1)
opencode.json                   repo-level MCP & plugin configuration
docs/                           all project documentation, docs/assets/ logo & docs/reference/
board-backup/                   original factory firmware backup & restore script
```

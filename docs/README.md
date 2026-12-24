# Documentation index

Everything known about this board, this computer, and the **Kagamian**
software built on it. Follow the rule below when updating anything here:
every statement states clearly whether it was **verified on this board** or is
only **expected** (or physically unplugged).

## Quick navigation

- **Looking for a command?** [04-build-flash-watch.md](04-build-flash-watch.md)
- **Driving the face over Wi-Fi, Voice (`:82`), Display Stream (`:83`), Mind/Canvas, Synth/Sense, World/Scrapbook, Expansion, or MCP?** [12-api-voice-vision-agents.md](12-api-voice-vision-agents.md)
- **Creating a custom face pack or animation?** [11-custom-faces.md](11-custom-faces.md)
- **Running hardware benchmarks & regression checks?** [../benchmarks/README.md](../benchmarks/README.md)
- **Something does not work?** [06-troubleshooting.md](06-troubleshooting.md)
- **New to the project?** Start with 1 → 2 → 3 → 4, using the [glossary](07-glossary.md) for terms.

## Documents by category

### Hardware & Environment Setup

| No. | File | Covers |
| --- | --- | --- |
| 1 | [01-the-board.md](01-the-board.md) | Board, chip, USB sockets, corrected pinout (backlight, audio, Ethernet, MicroSD), what has been verified |
| 2 | [02-this-computer.md](02-this-computer.md) | Installed paths, loading ESP-IDF, serial-port permissions, helper script, setting up another machine |
| 3 | [03-esp-idf-for-this-chip.md](03-esp-idf-for-this-chip.md) | ESP-IDF version limits, bootloader at `0x2000`, flash layout, every `sdkconfig` choice and why |
| 5 | [05-backup-and-restore.md](05-backup-and-restore.md) | Original firmware backup, checksums, tested restore script, making new backups |
| 9 | [09-emulators.md](09-emulators.md) | Running firmware without the board (`esp-emu` 1.6.0, verified 9/9 self-test) |

### Product API & Customization

| No. | File | Covers |
| --- | --- | --- |
| 11 | [11-custom-faces.md](11-custom-faces.md) | **Custom face packs & animations:** dual-slot A/B SPIFFS persistence, UTF-8/icons/AA text, JSON schema, all 7 presets, CLI/HTTP/MCP examples |
| 12 | [12-api-voice-vision-agents.md](12-api-voice-vision-agents.md) | **API & runtime reference:** `:80`/`:81`/`:82`/`:83`/`:5555` + UDP `:5005`, auth, `face_proto`, full-duplex `VCVA` voice + turnkey chat, `:83` `VCSD` display stream + PiP, prompts & widgets, camera hub + vision attention, agent runtime, M23–M29 (Glass Mind, Tactile Canvas & Desk Look, Procedural Synth, Living Room Sense, Desk World, Scrapbook, opt-in HW expansion + reserved GPIO table, RuView Wi-Fi CSI & C6 OTA), pure-C11 host tools (`tools/bin/*`), and 43-tool MCP v1.4.0 |

### Daily Operations, Troubleshooting & Engineering Log

| No. | File | Covers |
| --- | --- | --- |
| 4 | [04-build-flash-watch.md](04-build-flash-watch.md) | Everyday build/flash/OTA/console commands, where code lives, what success looks like |
| 6 | [06-troubleshooting.md](06-troubleshooting.md) | Symptoms, root causes, and fixes (each marked seen or expected) |
| 7 | [07-glossary.md](07-glossary.md) | Plain-language meanings of every term used |
| 8 | [08-record-2026-12-21.md](08-record-2026-12-21.md) | Chronological engineering record (2026-12-21 through 2026-12-23) with timings and lessons learned |

## Reference captures (`docs/reference/`)

| File | Content |
| --- | --- |
| [reference/self-test-output.txt](reference/self-test-output.txt) | Complete start-up and 9/9 passing self-test on the real board |
| [reference/self-test-in-emulator-output.txt](reference/self-test-in-emulator-output.txt) | Same self-test passing 9/9 in `esp-emu` |
| [reference/original-firmware-boot-output.txt](reference/original-firmware-boot-output.txt) | Start-up log of the board's original factory firmware |
| [reference/esp-launchpad-factory-demo.txt](reference/esp-launchpad-factory-demo.txt) | Factory demo manifest notes |
| [reference/face-screen-happy.jpg](reference/face-screen-happy.jpg) | First live screen JPEG captured by the face firmware (Milestone 1) |
| [reference/neon-fox-say.jpg](reference/neon-fox-say.jpg) | Custom Neon Fox face pack with speech bubble and top-right Apps, Wi-Fi & Controls pills |
| [reference/m17-mirror-cam-badge.jpg](reference/m17-mirror-cam-badge.jpg) | Live Camera Mirror Mode with top-left green `CAM` privacy badge & exit pill (Milestone 17) |
| [reference/m16-duplex-mic-badge.jpg](reference/m16-duplex-mic-badge.jpg) | Live screen with top-left red `MIC` privacy badge during active `:82/ws/voice` session (Milestone 16) |
| [reference/m19-display-stream-pip.jpg](reference/m19-display-stream-pip.jpg) | Live `:83/ws/display` PiP stream (`656×540`) beside docked `320×320` Kosmo Bot face (Milestone 19) |
| [reference/m20-prompt-card.jpg](reference/m20-prompt-card.jpg) | Interactive dark-glass touch prompt card with UTF-8 punctuation, inline icons & styled pills (Milestone 20) |
| [reference/m21-widget-checklist.jpg](reference/m21-widget-checklist.jpg) | Docked dark-glass checklist widget card rendered cleanly beside Kosmo Bot (Milestone 21) |
| [reference/m23-glass-mind.jpg](reference/m23-glass-mind.jpg) | Live Glass Mind interactive 7-node thought-graph with pinned/finding/deadend nodes & flying packets (Milestone 23) |
| [reference/m23-swarm-terrarium.jpg](reference/m23-swarm-terrarium.jpg) | Live Swarm Terrarium 5-agent orb visualizer with working/waiting/done/stalled states & arcing packets (Milestone 23) |
| [reference/m24-tactile-canvas.jpg](reference/m24-tactile-canvas.jpg) | Shared Tactile Canvas dark-slate sketchpad with animated AI strokes, callouts & 5-button toolbar (Milestone 24) |
| [reference/m24-desk-look.jpg](reference/m24-desk-look.jpg) | Desk Vision Annotation (`POST /api/desk/look`) frozen camera backdrop with arrow/box/circle/pin callouts (Milestone 24) |
| [reference/m27-desk-world-bangkok.jpg](reference/m27-desk-world-bangkok.jpg) | Living Desk World procedural Bangkok skyline diorama with miniature Kosmo Bot & clock card (Milestone 27) |
| [reference/m27-scrapbook-polaroid.jpg](reference/m27-scrapbook-polaroid.jpg) | Physical Scrapbook Polaroid carousel viewer showing SPIFFS-pinned screen capture (Milestone 27) |
| [reference/m29-ruview-radar.jpg](reference/m29-ruview-radar.jpg) | Live RuView Wi-Fi CSI 2D RF radar, 64-channel subcarrier waterfall & vital waveforms from onboard ESP32-C6 `v2.11.0` (Milestone 29) |
| [reference/m29-ruview-3d.jpg](reference/m29-ruview-3d.jpg) | Live RuView **3D Isometric Holographic Room** with back-wall 3D CSI wave ribbon, Fresnel floor rings & glowing 3D wireframe human silhouette from onboard ESP32-C6 `v2.11.0` (Milestone 29) |
| [reference/m29-ruview-3d-pose.jpg](reference/m29-ruview-3d-pose.jpg) | Live RuView host-fed **17-Keypoint COCO 3D Pose Stream** (`0xC5110006` over UDP `:5005`) rendering two animated wireframe skeletons & floor rings (Milestone 29) |
| [reference/m30-app-launcher.jpg](reference/m30-app-launcher.jpg) | Live **Kagamian OS App Launcher** 4×3 dark-glass grid with 16 vector icons, emerald `HOST LIVE` indicator & paging dots connected to `tools/bin/face-os` |

Outside this folder: [../README.md](../README.md) (project overview),
[../CHANGELOG.md](../CHANGELOG.md) (release notes),
[../benchmarks/README.md](../benchmarks/README.md) (hardware benchmark & regression suite), and
`board-backup/` (local/gitignored factory backup).

## Facts that answer most questions

| Question | Answer | Details |
| --- | --- | --- |
| Which board? | ESP32-P4X-Function-EV-Board, chip revision v3.2 | [01](01-the-board.md) |
| Which USB socket? | USB Serial/JTAG; appears as `/dev/ttyACM0` | [01](01-the-board.md) |
| Which ESP-IDF? | v6.1.1 installed; v5.4.4, v5.5.2, or v6.0+ required | [03](03-esp-idf-for-this-chip.md) |
| Where is the bootloader / table / app? | `0x2000` / `0x10000` / `0x20000` (`ota_0` & `ota_1`) | [03](03-esp-idf-for-this-chip.md) |
| How do I flash over USB? | `tools/esp-env.sh idf.py -C firmware/face -p /dev/ttyACM0 flash` | [04](04-build-flash-watch.md) |
| How do I update over Wi-Fi? | `./tools/bin/face-ctl ota firmware/face/build/kagamian.bin` (build once with `make -C tools`) | [04](04-build-flash-watch.md), [12](12-api-voice-vision-agents.md) |
| Which network ports does the face serve? | `:80` HTTP/WS + dashboard, `:81` MJPEG, `:82` full-duplex voice WS, `:83` inbound display WS, `:5555` TCP JSON, UDP `:5005` optional RuView CSI | [12](12-api-voice-vision-agents.md) |
| How do AI agents connect? | `./tools/bin/face-mcp` v1.4.0 (43 MCP tools) or `tools/opencode-plugin/kagamian.mjs` (optional `KAGAMIAN_MIND=1`) | [12](12-api-voice-vision-agents.md) |
| Why "Permission denied" on `/dev/ttyACM0`? | Serial port group; restart computer or use `tools/esp-env.sh` | [02](02-this-computer.md), [06](06-troubleshooting.md) |
| Why does the board restart when connecting? | Normal: USB Serial/JTAG control line toggles reset | [04](04-build-flash-watch.md), [06](06-troubleshooting.md) |
| Is there an LED to blink? | No | [01](01-the-board.md) |
| How do I restore factory firmware? | `board-backup/restore.sh` (tested) | [05](05-backup-and-restore.md) |

## Sources used

- Official board user guides and BSP linked in [01-the-board.md](01-the-board.md).
- ESP-IDF v6.1.1 source code and docs in `~/esp/esp-idf`.
- Real board outputs (`esptool`, `espefuse`, serial logs, OTA tests, screenshots) stored in `board-backup/` and `docs/reference/`.

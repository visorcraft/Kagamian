# 1. The board: ESP32-P4X-Function-EV-Board

Last verified on this exact board: 2026-12-21.

## In short

The board on this desk is an **ESP32-P4X-Function-EV-Board** made by Espressif.
It is a multimedia development board built around an **ESP32-P4** chip of
**revision v3.2**. The "X" in the name matters: Espressif uses it for the same
board when the chip is revision v3.1 or later, and it has its own user guide.
Older ESP-IDF versions and most tutorials describe the earlier chips, so their
flash layouts and version advice can be wrong for this board (see
[3-esp-idf-for-this-chip.md](03-esp-idf-for-this-chip.md)).

The board has **no LED that software can switch and no buttons other than
RESET and BOOT**. Programs report through the USB cable.

## Identity of this particular board

| Property | Value | How it was established |
| --- | --- | --- |
| Board | ESP32-P4X-Function-EV-Board | Chip revision v3.x, which is what the "X" denotes (official user guide) |
| Chip | ESP32-P4, silicon revision **v3.2** | Printed by esptool, by the eFuse summary and by the bootloader at start-up |
| Built-in start-up code (ROM) | `ESP-ROM:esp32p4-eco7-20260109` | First line printed when the chip starts |
| Network address (MAC) | **<board-mac>** | `esptool read-mac`, the eFuse summary, and the USB device's serial number |
| USB identity | `303a:1001` "Espressif USB JTAG/serial debug unit" | `lsusb` |
| Serial port on this computer | `/dev/ttyACM0` | Created when the USB cable is plugged in |
| Flash memory (holds programs) | 16 MB, Boya chip (JEDEC ID `68 40 18`) | `esptool flash-id` |
| Extra RAM (PSRAM) | 32 MB, 16-bit ("hex") interface, 200 MHz, AP vendor | Reported by the bootloader at start-up |
| Security settings | Flash encryption off, secure boot off, debugging allowed | `espefuse summary` (factory defaults) |

The MAC address doubles as the USB serial number, so this board can be told
apart from another ESP32 with:

```bash
lsusb -v -d 303a:1001 | grep iSerial     # shows <board-mac>
```

## What is on the board

Taken from the official user guide (link at the bottom). Only the parts in the
first table were tested on this board; see "What has and has not been tested".

| Part | Details |
| --- | --- |
| Main chip | ESP32-P4: two RISC-V cores at up to 400 MHz plus a low-power core. No Wi-Fi or Bluetooth of its own. |
| Flash memory | 16 MB, connected by SPI. Runs at 80 MHz. Espressif notes it does not support the "auto suspend" feature. |
| Extra RAM | 32 MB PSRAM in the chip package. |
| Wi-Fi and Bluetooth | A separate **ESP32-C6-MINI-1** module next to the main chip, used through ESP-Hosted. It has its own flash and its own programming connector. |
| Screen | Connector for a MIPI-DSI display. Kit option: 7-inch touch screen, 1024 x 600, attached through an adapter board. The panel fitted to this board has a **JD9165** controller, not the EK79007 that Espressif's public board support package drives (see "The screen" below). |
| Camera | Connector for a MIPI-CSI camera. The camera fitted to this board is an **OV02C10** (the board's original firmware names it), which Espressif's published sensor package has no driver for; the driver is carried in `firmware/face/components/esp_cam_sensor_ov02c10`. It gives 1288 x 728 pictures. |
| Audio | ES8311 codec, an on-board microphone, a speaker connector for a 4 ohm, 3 W speaker, an NS4150B amplifier. |
| Storage | MicroSD card slot (4-bit mode). |
| Network | RJ45 Ethernet socket with an IP101GR chip (10/100 Mbit/s). |
| USB | Three USB-C sockets and one USB-A socket (see below). |
| Buttons | RESET restarts the board. BOOT selects the start-up mode while RESET is pressed. |
| Lights | One red "5 V power-on" LED. Nothing else. |
| Other | Power switch, crystals for 40 MHz and 32.768 kHz, a row of pins (header J1) with the free GPIOs. |

## The USB sockets: which one to use

| Socket | What it is for |
| --- | --- |
| **USB Serial/JTAG port** (USB-C) | **Use this one.** It can power the board, flash programs, carry the program's text output, and support debugger access. It appears on the computer as `/dev/ttyACM0`. |
| USB Full-speed port (USB-C) | Power and communication over the chip's other USB controller. |
| USB 2.0 Type-C port | The chip's fast USB controller acting as a device. Cannot be used at the same time as the Type-A port. |
| USB 2.0 Type-A port | The chip's fast USB controller acting as a host for other devices, up to 500 mA. Cannot be used at the same time as the Type-C high-speed port. |

The board can be powered from any of the USB-C sockets.

## Pin assignments for the on-board parts

From Espressif's board support package for this board (`esp32_p4_function_ev_board`,
link at the bottom). Useful when writing drivers for these parts.

| Function | Pins |
| --- | --- |
| I2C bus (codec, touch, RTC) | SCL GPIO8, SDA GPIO7 (live scan: `0x14`, `0x18` ES8311, `0x32` Epson RX8025T RTC, `0x36`, `0x5d` GT911) |
| Audio (I2S) | clock GPIO12, master clock GPIO13, left/right clock GPIO10, data to codec GPIO9, **data from codec GPIO48** on this board (the public board support package names GPIO11). GPIO39 to GPIO48 sit on the `VDD_IO_5` power rail fed by internal **`LDO_VO4` (channel 4, 3300 mV)**, which must be enabled in software. Verified against the board's original factory firmware (`p470v3`) and tested on this board on 2026-12-21. |
| Speaker amplifier on/off | **GPIO11** on this board (the public board support package names GPIO53). Verified against the factory firmware and confirmed audible on this board on 2026-12-21. |
| Wireless module (ESP32-C6 over SDIO) | Slot 1, 4-bit, 40 MHz: CLK GPIO18, CMD GPIO19, D0 GPIO14, D1 GPIO15, D2 GPIO16, D3 GPIO17, reset GPIO54 (**`CONFIG_ESP_HOSTED_SDIO_RESET_ACTIVE_HIGH=y`**, pulsing `1 -> 0 -> 1` so GPIO54 stays high to let the C6 run). |
| Screen backlight and reset (7-inch 1024 x 600) | **backlight GPIO23, reset GPIO27** on this board. The board support package and the kit's guide name GPIO26, which does nothing here (see "The screen" below). |
| MicroSD card | data GPIO39 to GPIO42, command GPIO44, clock GPIO43 |
| Fast USB connector | D+ GPIO20, D- GPIO19 |
| Battery ADC & power | `GPIO53` (`ADC2_CH4`, `12-bit`, `ADC_ATTEN_DB_12`) via `68 kΩ / 100 kΩ` (`1.68×`) divider; onboard IP5306 boosts 1S LiPo to `VOUT-BAT` (5 V). Verified live unplugged on battery (`2026-12-24`). |
| Screen and camera | Through their own MIPI connectors, not through ordinary pins |

## The screen: a JD9165 panel that needs more than the public software gives it

Everything here was verified on this board on 2026-12-21. The screen works.

- The panel fitted to this board has a **JD9165** controller. The board's
  original firmware says so in its start-up log
  (`I (1774) jd9165: version: 2.0.2`, see
  [reference/original-firmware-boot-output.txt](reference/original-firmware-boot-output.txt)),
  although the same log still prints `Install EK79007 LCD control panel`.
  That message is hard-coded in Espressif's board support package and is
  misleading.
- Espressif's public board support package
  (`espressif/esp32_p4_function_ev_board`, version 5.2.4) offers three panel
  types and none of them is a JD9165: EK79007 (1024 x 600), ILI9881C
  (1280 x 800) and LT8912B (HDMI). It cannot start this panel.
- The public JD9165 driver (`espressif/esp_lcd_jd9165`, version 2.0.2) starts
  the panel's command link, but its own start-up sequence is only "sleep out"
  and "display on". **The panel stays dark without its vendor sequence**, a
  list of about fifty commands with page selects and colour tables. That list
  is not in the public driver. It was read out of the board's original
  firmware, and it is the same list ESPHome ships for the Guition
  JC1060P470-V2 panel, which is this panel behind the same driver chip.
- The panel also needs **its own video timing**: a 52 MHz pixel clock, with
  horizontal pulse 24, back porch 136 and front porch 160, and vertical pulse
  2, back porch 21 and front porch 12. The public driver's numbers (50 MHz and
  other porches) do not sync with this panel.
- It needs 120 ms after its reset before it accepts the vendor sequence, and
  120 ms after "sleep out" before "display on".
- **The backlight is on GPIO23, not GPIO26.** The kit's guide names GPIO26 and
  the public board support package uses GPIO26 for its 1024 x 600 panel, but
  on this board driving GPIO26 leaves the screen unlit, while driving GPIO23
  lights it. The board's original firmware used GPIO23 as well. Which of the
  two short wires are fitted has not been checked; only the effect of the pins
  has.
- The screen's adapter board is powered by **its own USB cable**, as the guide
  recommends. If the screen ever goes dark again, that cable is the first thing
  to check, because the panel can still answer commands and show a very faint
  picture without the backlight's power.
- The reset line is GPIO27, as the guide says.
- The touch controller on the screen is a GT911; it answers on the I2C bus
  (pins GPIO8 and GPIO7).

## What has and has not been tested

Tested and working on 2026-12-21 (see [4-build-flash-watch.md](04-build-flash-watch.md)):

- Starting, flashing and reading text output over the USB Serial/JTAG port,
  including the automatic switch into programming mode (no buttons needed).
- Both CPU cores running programs.
- The 16 MB flash memory: reading its size, and starting a program from it.
- The 32 MB extra RAM: a megabyte of data written and read back correctly.
- The internal RAM: 128 kB written and read back correctly; about 580 KB free
  while the self-test ran.
- The chip's factory network address.

The screen, tested on 2026-12-21 in the afternoon with the face firmware
(`firmware/face/`):

- the panel starts without errors and the board reports two frame buffers of
  1024 x 600;
- the board photographs its own screen and sends the picture over the USB
  cable ([reference/face-screen-happy.jpg](reference/face-screen-happy.jpg));
- the touch controller answers on the I2C bus;
- **the picture is on the glass, lit, with the right colours and the right way
  up** (confirmed by the user on 2026-12-21). What it took is in
  [6-troubleshooting.md](06-troubleshooting.md).

- The board's **audio** (speaker and microphone) works on 2026-12-21 (user confirmed the 440 Hz tone from the speaker, and the microphone records non-zero samples on slot 0). Two pins differ from the public board support package: amplifier enable is **GPIO11** (not GPIO53), and data from codec is **GPIO48** (not GPIO11), requiring `LDO_VO4` (channel 4) at 3300 mV.
- The **camera** (OV02C10) captures 1288 x 728 JPEG pictures through the hardware encoder; with `CONFIG_ESP_VIDEO_ENABLE_ISP_PIPELINE_CONTROLLER=y` and `.tline_ns` set in `ov02c10.c`, auto-exposure and auto-white-balance run without errors. **Verified on 2026-12-22 (Milestone 17):** a single ref-counted **shared multi-consumer camera hub** (`cam_hub` in `camera.c`) now serves **on-device Camera Mirror Mode**, **live MJPEG (`:81/stream`, up to 2 concurrent clients)**, **still snapshots (`GET /api/snapshot`)**, and **anonymous presence/eye-contact tracking (`face_vision`)** simultaneously without `409 Conflict`, allocating PSRAM on demand and freeing back to baseline when idle. Device-owned top-left `CAM` (green) and `MIC` (red) privacy badges overlay the face, Mirror Mode, and media unconditionally.
- The **ES8311 audio codec** supports **simultaneous full-duplex 16 kHz PCM16 streaming** over dedicated binary WebSocket `:82/ws/voice` (**Milestone 16**, verified on 2026-12-22 with independent TX/RX locks, continuous 16k↔44.1k resampling, jitter buffer, playback reference FIFO for host-side NLMS AEC, and generation-tagged barge-in) alongside non-blocking push-to-talk (`/api/mic/start|stop`) and interruptible lip-synced `/api/speak?async=1`.
- The **wireless link** to the ESP32-C6 over SDIO works once `CONFIG_ESP_HOSTED_SDIO_RESET_ACTIVE_HIGH=y` is set: on 2026-12-21 it scanned 9 networks, associated over WPA3 (channel 1), obtained a DHCP address, saved credentials in NVS for auto-connect across reboots, advertised **`kagamian.local`** via mDNS (`espressif/mdns` 1.16.1), served TCP JSON (`:5555`), HTTP/WebSocket (`:80`, including the zero-CDN dark-glass dashboard `GET /`, `/api/settings`, `/api/mirror`, `/api/media`, `/api/mic`, `/api/speak`, `/api/clock`, `/api/sd*`, `/api/stream`, and 3-phase PSRAM-buffered animated `/api/ota`), and MJPEG video (`:81/stream`). With `esp_wifi_set_ps(WIFI_PS_NONE)`, 5-packet ping avg RTT dropped from `552.904 ms` to **`46.776 ms`** (`<board-ip>`, 0% loss; `kagamian.local` `81.425 ms` avg). **Updated 2026-12-23 (Milestone 29):** the onboard ESP32-C6 now runs custom **ESP-Hosted `2.11.0`** (`firmware/c6-csi-slave/build/network_adapter.bin`, `1,288,512 B`, flashed over SDIO OTA via `POST /api/ota/c6` in `39.69 s`), eliminating the old `Host [2.11.0] > Co-proc [2.3.0]` mismatch and adding a disabled-by-default Wi-Fi CSI bridge (`CONFIG_ESP_WIFI_CSI_ENABLED=y`, HE20 256 subcarriers over `esp_hosted_send_custom_data()`, `c6_csi_ready: true`).
- **On-screen Quick Controls HUD & NVS `face_prefs`** (`face_hud`): Brightness, Volume, screen auto-timeout (`1m/5m/15m/30m/OFF`, default `300 s`), Sound toggle, Mirror, Sleep Now, and Done buttons are verified live with zero ghosting on close, and all 4 preferences (`brightness`, `volume`, `timeout_s`, `sound_auto`) persist in NVS across reboots, dual-slot OTAs, and lazy `audio_init()`.
- **Wired Ethernet** (`IP101GR` RMII, ESP-IDF default P4 pins: MDC GPIO31, MDIO GPIO52, CLK GPIO50 EXT_IN, TX_EN GPIO49, TXD0 GPIO34, TXD1 GPIO35, CRS_DV GPIO28, RXD0 GPIO29, RXD1 GPIO30, PHY reset GPIO51) initializes cleanly alongside Wi-Fi (`ethernet: { started: true, link_up: false }` with no RJ45 cable connected). Cable-plugged link/DHCP transfer awaits plugging in an RJ45 cable.
- **SNTP / RTC clock** auto-syncs via `pool.ntp.org` once Wi-Fi or Ethernet obtains an IP (`clock.synced: true`), supports NVS-persisted timezone/overlay/night-dim settings, and powers the subtle clock toast and scheduled night dimming.
- **PPA hardware acceleration** (`ppa_do_fill` and `ppa_do_scale_rotate_mirror`) handles `#10141E` letterboxing and 1×/2× RGB565 scaling in `media_player.c`, verified with zero PSRAM leak alongside cached PSRAM speech-bubble sprites (`face_text_sprite_t`).
- **MicroSD storage** (SDMMC slot 0, 4-bit, `GPIO39–44`) shares internal `LDO_VO4` (channel 4, 3300 mV) with the ES8311 microphone (`GPIO48`) through `board_ensure_ldo4_3v3()` in `firmware/face/main/sd_storage.c` (`format_if_mount_failed = false`). Without a card inserted, boot and `sd status` cleanly report `mounted: false` with zero errors while HTTP `/api/mic` continues working. (Card-inserted read/write testing awaits a physical MicroSD card.)
- **Touch screen (GT911)** uses the non-deprecated `esp_lcd_touch_get_data()` API and emits `touch`, `touch_hold` (`>= 700 ms`), and `touch_up` events to TCP/WebSocket listeners. Note that `bsp_touch_new()` in `espressif/esp32_p4_function_ev_board` 5.2.4 hardcodes `.mirror_x = 1, .mirror_y = 1` for the upside-down EK79007 panel; this board's JD9165 panel is mounted right-way-up, so firmware disables mirroring (`mirror_x=0, mirror_y=0, swap_xy=0`) and auto-scales raw coordinates using the GT911 output-range registers (`0x8048..0x804B`). Real-finger touches were verified on 2026-12-21 (`touches: 8` during press-and-hold testing); confirm directionality by eye after the un-mirror + gaze-tracking update.

Remaining physically unplugged / deferred hardware items: RJ45 Ethernet cable link test, physical MicroSD card read/write test, full cold power-off (both USB and LiPo disconnected) to verify CR1220 coin-cell holdover on boot, and intentionally deferred Bluetooth (through the ESP32-C6) and deep-sleep modes.

- **LiPo Battery, IP5306 Power & Coin-Cell RTC (`RX8025T`):** Verified live on `2026-12-24` with USB-C disconnected (`/dev/ttyACM0` absent): the board runs purely on battery at `59–60 fps` (`25,257 KB` free PSRAM) via the onboard IP5306. `GPIO53` (`ADC2_CH4`, `68 kΩ / 100 kΩ` divider, curve-fitting calibration) reads `4.20–4.22 V` (`100%`, `charging: true`) on USB and `3.95–4.03 V` (`75–85%`, `charging: false`) on battery with smoothed monotonic `%` filtering (`battery.c`). On the shared `GPIO7`/`GPIO8` I²C bus, `ext_rtc.c` auto-detected an **Epson `RX8025T` at `0x32`**, cleared `VLF` on SNTP sync, and ticked UTC seconds continuously (`vlf: false`). `CONFIG_ESP_VBAT_INIT_AUTO` stays OFF so primary CR1220 coin cells are never charged.

## Notes from the official guide that affect software

- Chips of revision v3.1 "do not support Secure Download. Please do not enable
  Secure Download Mode" (errata item ROM-770).
- Two internal voltage regulators named LDO_VO3 and LDO_VO4 supply parts of the
  board and "must be configured with the correct output voltage and enable state
  in software". Power consumption in light or deep sleep is higher than the
  chip's datasheet suggests because of the board's power design.
- Use a proper USB data cable. Charge-only cables will not work.

## Sources

- User guide for this board (chip v3.x): <https://docs.espressif.com/projects/esp-dev-kits/en/latest/esp32p4/esp32-p4x-function-ev-board/user_guide.html>
- User guide for the same board with older chips: <https://docs.espressif.com/projects/esp-dev-kits/en/latest/esp32p4/esp32-p4-function-ev-board/user_guide.html>
- Board support package pin definitions: <https://github.com/espressif/esp-bsp/blob/master/bsp/esp32_p4_function_ev_board/include/bsp/esp32_p4_function_ev_board.h>
- Chip errata (including how to identify the chip revision): <https://docs.espressif.com/projects/esp-chip-errata/en/latest/esp32p4/index.html>

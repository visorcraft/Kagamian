# 6. Troubleshooting: symptoms, causes, fixes

Each entry says where it comes from:

- **[seen]** happened on this board on 2026-12-21 and the fix was confirmed.
- **[expected]** did not happen here. It follows from how this board and
  ESP-IDF are built, from ESP-IDF's own documentation, or from a setting that
  was inspected, and the fix is the one ESP-IDF describes. Treat these as the
  best available answer, not as a tested one.

## The serial port

### "Permission denied" when opening /dev/ttyACM0 [seen]

**Cause.** The user is not in the `uucp` group, or the program was already
running when the membership was granted.

**Fix.** Run `sudo usermod -aG uucp $USER` once (done on 2026-12-21), then
restart the computer. Until then, use `tools/esp-env.sh`, or run `newgrp uucp`
in the terminal first. Details: [2-this-computer.md](02-this-computer.md).

**Check.** `test -w /dev/ttyACM0 && echo yes`

### A program cannot open the port although the permissions are right [expected]

**Cause.** Another program is holding it. Only one program can use it at a time.

**Fix.** Find it with `fuser -v /dev/ttyACM0` and close it (a running
`idf.py monitor` is the usual suspect). On 2026-12-21 the port was free.

### /dev/ttyACM0 does not exist [expected]

**Causes and fixes, in order of likelihood.**

1. Charge-only USB cable. Use a data cable.
2. Cable in the wrong socket. Use the **USB Serial/JTAG** socket.
3. The board is switched off. Check the power switch and the red power LED.
4. Check what the computer sees: `lsusb | grep 303a` must show
   "Espressif USB JTAG/serial debug unit" (it did). If it does but no port
   appears, look at `dmesg | tail -20`.

### The board restarts whenever a serial program connects [seen]

**Cause.** Normal for this board. The operating system switches two control
lines on when a program opens a serial port, and one of them is wired to the
chip's reset input.

**Consequence.** Any capture that should show the start-up must expect a
restart; `tools/bin/serial-capture` (built via `make -C tools`) waits for it
and then restarts the board once more on purpose, so its output contains
exactly one complete start-up.

## Flashing

### esptool prints "Failed to connect" or a timeout [expected]

**Causes and fixes.**

1. Another program is using the port (see above).
2. The automatic switch into programming mode failed. Do it by hand: hold
   **BOOT**, press and release **RESET**, release **BOOT**. Then run the flash
   command again. (The automatic switch worked every time here, about a dozen
   times.)

### The board does not start after flashing, and nothing is printed [expected]

**Causes and fixes.**

1. The bootloader was written to address 0x0 by a command copied from elsewhere.
   On this chip it belongs at **0x2000**. Fix: flash again with
   `tools/esp-env.sh idf.py -C firmware/selftest -p /dev/ttyACM0 flash`, or restore the backup.
2. Firmware built with an ESP-IDF version that does not know chip revision 3
   (next entry).
3. Flash memory completely empty. Flash something.

### The board prints "Image requires chip rev <= v1.99, but chip is v3.0" and restarts [expected]

The message is quoted from ESP-IDF's chip revision guide.

**Cause.** The firmware was built with an ESP-IDF version below v5.4.4, or with
the option "Select ESP32-P4 revisions <3.0" switched on.

**Fix.** Use ESP-IDF v5.4.4, v5.5.2 or v6.0 and newer (v6.1.1 is installed), and
leave that option off.

### The build stops because the bootloader is too large [expected]

**Cause.** The partition table is at its default position 0x8000, which leaves
only 24,576 bytes for the bootloader. This project's default bootloader is
23,232 bytes, so it fits, but only just.

**Fix.** Set the partition table position to 0x10000 and move the partitions in
the CSV file up by 0x8000, exactly as `sdkconfig.defaults` and `partitions.csv`
in this project already do.

## Start-up messages

### The captured text starts in the middle of the start-up [seen]

**Cause.** The USB connection only carries text while a program on the computer
is listening; whatever the board printed before that is lost, and opening the
port restarts the board.

**Fix.** Start listening first and then restart the board. The capture tool does
this for you.

### No program output at all, or "GPIO 38 and 37 are used as console UART I/O pins" [seen]

**Cause.** The console goes to UART0 on pins GPIO37 and GPIO38, which on this
board lead to the pin header, not to a USB socket. That is ESP-IDF's default.

**Fix.** `CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y`, as set in `sdkconfig.defaults`.
After the change the start-up log was complete from the first millisecond.

### "Detected boya flash chip but using generic driver" [seen]

**Meaning.** The flash chip is recognised, but a generic driver is used.

**Fix.** `CONFIG_SPI_FLASH_SUPPORT_BOYA_CHIP=y`. Only a warning; the board
worked without it. After the change the log reads `detected chip: boya`.

### The program reports 2 MB of flash [expected]

**Cause.** 2 MB is ESP-IDF's default flash size (read from its settings files).

**Fix.** `CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y`.

### The bootloader stops with a PSRAM error [expected]

**Cause.** The extra RAM is configured wrongly for this board.

**Fix.** `CONFIG_SPIRAM=y`, `CONFIG_SPIRAM_MODE_HEX=y`,
`CONFIG_SPIRAM_SPEED_200M=y`. With these, the log showed
`Found 32MB PSRAM device` and `SPI SRAM memory test OK`.

### "NOTE: ... Deprecation notice: hex literal ..." during the build [seen]

**Meaning.** Notes about Espressif's own configuration files. Harmless.

## The screen

### The screen stays black although the firmware reports no error [seen, fixed]

**Cause.** Three separate things, all found on 2026-12-21:

1. The panel is a JD9165, and Espressif's public board support package starts
   an EK79007, so it never wakes the panel up.
2. The public JD9165 driver starts the panel's command link but sends only
   "sleep out" and "display on". The panel needs its own vendor sequence and
   its own video timing as well; without them it answers commands, reports
   "display on", and still shows nothing.
3. The backlight is on GPIO23. The guide and the board support package name
   GPIO26, which does nothing on this board.

**Checks, in the order that finds it.** The face firmware has them as commands:

- `panel` prints the panel's own registers, and `paneltest` switches its
  display off and on. If the power-mode register reads `0x14` and changes to
  `0x10`, the panel is alive and the fault is further along.
- `pattern` shows bright colour bars. If they are on the glass but unlit, the
  picture is right and the backlight is not.
- `bltest` drives the backlight on GPIO26 and on GPIO23 in turn, one solid
  colour per step, so a person watching the screen can say which pin lights it.
- `screentest` restarts the screen with each set of settings in turn, also one
  colour per step.

**Fix.** `firmware/face/main/display.c` starts the panel with the JD9165
driver, sends it the vendor sequence read from the board's original firmware,
sets the panel's own timing, and lights the backlight on GPIO23.

**Tried on this board without bringing the screen up**, so none of them alone
explains it: the wire speed of the display interface (750 and 1000 Mbit/s),
sending 24 bits per pixel instead of 16, the other panel's timing, a single
frame buffer, and the backlight on GPIO26 in every mode.

### The picture is on the glass but very faint [seen]

**Cause.** The backlight is not lit; the picture itself is correct. A phone
torch held at a shallow angle across the screen shows the picture faintly.

**Fix.** Drive GPIO23 (see above). `bl PERCENT` and `blmode MODE` try other
ways of driving it; `bltest` tries both candidate pins.

### The log says "EK79007" although the panel is a JD9165 [seen]

**Cause.** That message is hard-coded in Espressif's board support package and
is printed by every firmware built on it, including the board's original
firmware. Read the driver line that follows it (`jd9165: version: 2.0.2`)
instead.

### The picture flickers rapidly on the face [seen, fixed]

**Cause.** On ESP32-P4 revision v3.2, `esp_lcd_panel_dpi.c` exposes two distinct
callbacks: `.on_vsync` (the MIPI-DSI bridge VSYNC interrupt) and
`.on_frame_buf_complete` (the GDMA frame-buffer handover interrupt).
`firmware/face/main/display.c` registered `.on_vsync` instead of
`.on_frame_buf_complete`, and `face_app.c` waited *before* drawing rather than
*after* `esp_lcd_panel_draw_bitmap()`. As a result, `render_task` ran
`face_render.c`'s `restore()` pass (wiping features back to the blank plate)
into the frame buffer that GDMA was still scanning out, producing rapid
flashing on the screen.

**Fix.** Switched `display.c` to the official `esp_lvgl_port_disp.c`
synchronisation pattern: register an `IRAM_ATTR` `.on_frame_buf_complete`
callback that gives a binary semaphore, and inside `display_show()` call
`esp_lcd_panel_draw_bitmap()` followed by draining and waiting on that
semaphore before updating `s_shown` (guarded by `s_jpeg_lock` when initialised).
In `face_app.c`, skip the top-of-loop `display_wait_vsync()` when the previous
iteration already waited in `display_show()`, and reset the task watchdog in
the `s_pattern` branch as well.

**Verified on this board (2026-12-21).** After flashing, `fps` reports 60–61
frames drawn and shown per second (about 14.0–14.3 ms draw + 1.7–1.9 ms wait)
both before and during active Wi-Fi + TCP/HTTP/WS/mDNS load, with zero
`timed out waiting for frame buffer swap` warnings and zero underruns.
Confirmed clean by eye by the user.

### Screen flickers wildly during a Wi-Fi OTA upload [seen, fixed]

**Cause.** Erasing and writing SPI flash sectors during `esp_ota_write()`
briefly stalls the memory bus while the MIPI-DSI DMA is scanning out frame
buffers, causing rapid visual flicker until the board reboots.

**Fix.** `ota_upload_handler` in `firmware/face/main/net_server.c` now calls
`display_brightness(0)` right before `esp_ota_begin()` (and restores
`display_brightness(95)` on any error path; on success the board reboots in
400 ms and lights the backlight back up).

### Passive WebSocket clients receive no broadcast events [seen, fixed]

**Cause.** In ESP-IDF v6.1 `esp_http_server/src/httpd_uri.c`, a WebSocket
`HTTP_GET` upgrade handshake does **not** call `uri->handler(req)`. Only
subsequent frames invoke `uri->handler`, so registering `sockfd` inside an
`if (req->method == HTTP_GET)` branch never ran for listen-only clients.

**Fix.** Enable `CONFIG_HTTPD_WS_POST_HANDSHAKE_CB_SUPPORT=y` and register the
socket inside `.ws_post_handshake_cb = ws_post_handshake_cb` (also calling
`ws_register_fd()` defensively in `ws_handler`). Verified on the board on
2026-12-21: simultaneous TCP (`:5555`) and WebSocket (`/ws`) listeners both
received `{"event":"touch","x":512,"y":300,"count":1}` when `poke` ran.

### The wireless module does not answer [seen, fixed]

**Cause.** `CONFIG_ESP_HOSTED_SDIO_RESET_ACTIVE_LOW=y` in `sdkconfig.defaults`.
In ESP-Hosted 2.11.0, `ACTIVE_LOW` drives GPIO54 as `0 -> 1 -> 0` (leaving it
low, holding the ESP32-C6 in permanent reset), whereas the board's original
firmware drives `1 -> 0 -> 1` (leaving it high so the C6 boots and runs).
Disassembling `ensure_slave_bus_ready` in both binaries proved the inversion.

**Fix.** Set `CONFIG_ESP_HOSTED_SDIO_RESET_ACTIVE_HIGH=y` (and unset
`CONFIG_ESP_HOSTED_SDIO_RESET_ACTIVE_LOW` and
`CONFIG_ESP_HOSTED_RESET_GPIO_ACTIVE_LOW`). After flashing, `wifi` started the
SDIO link with no `0x107` timeout and returned 9 nearby networks.

**Note.** `LDO_VO4` at 3300 mV alone did *not* fix the `0x107` timeout; it was
strictly the reset polarity. An earlier `wificonnect` failure with disconnect
reason `205` (`WIFI_REASON_CONNECTION_FAIL`) turned out to be a typo in the
password. With the right password, `wificonnect` associated over WPA3 (ch 1),
obtained a DHCP lease, and `ping -c 3` from the laptop succeeded with 0%
packet loss (both before and after the display double-buffer fix). The log
still notes a harmless co-processor version mismatch (`Host [2.11.0] > Co-proc
[2.3.0]`), and back-to-back scans right after boot can return `ESP_ERR_WIFI_STATE`
before init finishes.

**Check.** `wifi` starts the link and lists visible networks with authmode and
BSSID; `wificonnect SSID [PASS]` connects and prints the IP; `wifistatus`
reports connection state and RSSI; `wifireset` pulses the module's reset line.

### No sound, and the microphone records nothing [seen, fixed]

**Cause.** Three mismatches compared to Espressif's public
`esp32_p4_function_ev_board` BSP, all found by disassembling the board's
original factory firmware (`p470v3` / JC1060P470 V3):

1. **Speaker amplifier enable (`PA`) is `GPIO11`, not `GPIO53`.** Our code
   drove GPIO53 high while GPIO11 stayed pulled low by its external pull-down,
   keeping the NS4150B amplifier off.
2. **I2S data-in from the ES8311 (`DSIN`, microphone) is `GPIO48`, not
   `GPIO11`.** GPIO39–48 belong to the `VDD_IO_5` power rail, which is fed by
   internal **`LDO_VO4` (channel 4, 3300 mV)**. We never enabled channel 4.
3. **Default speaker DAC volume was never set**, leaving ES8311 register `0x32`
   at `0x06` (about −92.5 dB, effectively silent). The factory firmware sets
   volume `60` (`reg 0x32 = 0x9e`).

*(Earlier note: the "GPIO9 never changes" observation was a measurement
artifact of sampling too few reads; over a 3 ms window both GPIO9 and GPIO48
toggle normally.)*

**Fix.** In `firmware/face/main/audio.h` and `audio.c`: set
`AUDIO_I2S_DSIN_GPIO` to `GPIO_NUM_48`, `AUDIO_PA_GPIO` to `GPIO_NUM_11`
(passing `-1` to the microphone codec handle so GPIO11 is owned once without a
conflict warning), acquire `LDO_VO4` (channel 4) at 3300 mV in `start_bus()`,
and apply `AUDIO_DEFAULT_VOLUME` (`60`) after opening the speaker and
microphone.

**Verified on this board (2026-12-21).** `soundprobe` shows both `GPIO9` (1770
changes / 3 ms) and `GPIO48` (1492–1599 changes / 3 ms) active and 768 of 2048
bytes read back non-zero; `codecget 0x32` reads `0x9e`; `gpio` shows `GPIO11`
high; `mic 300` returns 13,230 samples (slot 0, peak 1572, avg 404.9); and the
user confirmed hearing the 440 Hz tone from the speaker. Automatic expression
sounds default to off (`s_sound_enabled = false`) so the board stays quiet
unless `sound on` or `chime NAME` is run.

**Check.** `soundprobe`, `codecget 0x32`, `gpio`, `mic [MS]`, `chime NAME`,
`sound [on|off]`, `tone [HZ] [MS]`, and `playwav BYTES`.

## Settings

### A change to sdkconfig.defaults has no effect [expected]

**Cause.** That file is read only when `sdkconfig` is created, and `sdkconfig`
already exists.

**Fix.** Change the setting with `idf.py menuconfig`, or regenerate everything
with `idf.py set-target esp32p4`. Its own help text says this "will remove the
existing sdkconfig file".

## For coding agents and script authors [all seen]

### A command chain passed through a variable runs only its first step

**Cause.** `bash -c "$VAR"` does not treat the variable's text as a command
line. Separators and quotes inside it lose their meaning, so later steps become
harmless extra arguments and nothing reports an error.

**Fix.** Use `eval`, or pass arguments separately. `tools/esp-env.sh` shows the
working pattern.

### A command behaves differently when started through `newgrp`

**Cause.** `newgrp` starts the *login shell*, which is **fish** on this
computer, not bash. Fish parses quotes and variables by its own rules.

**Fix.** Hand over a complete command text in an environment variable and let
bash evaluate it, as `tools/esp-env.sh` does.

### A freshly written script answers "Permission denied"

**Cause.** Files created by a tool are usually not marked executable.

**Fix.** `chmod +x script.sh`, or run it with `bash script.sh`.

### A forced delete is refused

Some agent setups block `rm -rf`. For build output, ESP-IDF's own command
works instead: `idf.py fullclean`.

### Commands named `esptool.py`, `espefuse.py`

Both the plain names (`esptool`, `espefuse`) and the `.py` names exist in
v6.1.1. The plain ones are the current ones.

### Output that looks empty

Redirecting only the standard output of `export.sh` still leaves its progress
lines on the error stream, and a filter that waits for one specific word can
hide a tool's entire output. Check the saved file itself before concluding that
a tool printed nothing.

### ESP-IDF v6.1 removed `mbedtls/sha1.h` [seen: 2026-12-22]

**Symptom.** Compiling a custom RFC 6455 WebSocket handshake with
`#include "mbedtls/sha1.h"` fails in ESP-IDF v6.1 (which ships TF-PSA-Crypto).

**Fix.** Use `#include "psa/crypto.h"` with
`psa_hash_compute(PSA_ALG_SHA_1, ...)`, as `firmware/face/main/net_voice.c`
does.

### Sporadic early-boot `Store access fault` & OTA rollback on ESP32-P4 (`IDFGH-18624`) [seen & fixed: 2026-12-23]

**Symptom.** On ESP-IDF v6.1.1, Core 0 sporadically panics immediately after
`sleep_gpio` init and before `main_task` starts with
`Guru Meditation Error: Core 0 panic'ed (Store access fault)` (`MCAUSE=7`,
`MEPC=0x4fc1a572` ROM `memset`, `A1=0xa5a5a5a5`, `MTVAL=0x4ff4xxxx` inside
`prvInitialiseNewTask` at `FreeRTOS-Kernel/tasks.c:1054`). Because a newly
flashed OTA slot in `PENDING_VERIFY` rolls back on a single reset, a valid
image can spuriously roll back to the previous slot. Seen on both `ota_0` and
`ota_1` builds prior to the fix.

**Cause.** Known ESP32-P4 hardware erratum tracked in
`espressif/esp-idf#19369` (`IDFGH-18624`): ESP-IDF v6.1.1's `cache_hal_init()`
sets `l1_dcache_undef_op = 2` (random arbitration). While CPU1 tightly spins in
`esp_startup_start_app_other_cores()` waiting for FreeRTOS, a CPU0 L1 D-cache
miss during task-stack `memset()` can livelock until DBUS timeout raises a
`Store access fault`.

**Fix.** Keep `L1I=2` and `L2=2`, and reset **only `l1_dcache_undef_op = 0`**
(round-robin) in a `__attribute__((constructor(101)))` inside
`firmware/face/main/main.c` (`esp32p4_fix_l1_dcache_arbiter()`), which runs in
`__libc_init_array()` **after** `cache_hal_init()` and **before** CPU1 resumes.
`app_main()` logs `cache arbiter modes: L1D=0 L1I=2 L2=2 (IDFGH-18624 workaround)`
to confirm the register state at every boot. Verified on this board: **2/2**
first-try dual-slot Wi-Fi OTAs (`ota_0 -> ota_1` and `ota_1 -> ota_0`),
**10/10** consecutive USB reboots with `0` panics, and steady-state `60–61 fps`
(`12.7–12.9 ms` `draw_us`, zero regression).

### Simultaneous camera mirror / MJPEG / snapshot returned `409 Conflict` [seen & fixed: 2026-12-22]

**Cause.** Early camera code gave exclusive ownership of `/dev/video0` to one
consumer at a time under `s_cam_lock`.

**Fix.** Milestone 17 replaced exclusive locking with the ref-counted
multi-consumer `cam_hub` task in `firmware/face/main/camera.c`, which reads each
V4L2 frame once and publishes to Mirror, up to 2 MJPEG clients, warm snapshots,
and `face_vision` simultaneously.

### Simultaneous ES8311 I2S speaker TX + mic RX contention [fixed: 2026-12-22]

**Cause.** Sharing a single `s_audio_lock` between blocking playback and
microphone reads serializes full-duplex audio.

**Fix.** `firmware/face/main/audio.c` uses independent TX (`s_audio_lock`) and
RX (`s_mic_lock`) mutexes for `audio_duplex_write_44k()` and
`audio_duplex_read_44k()`, enabling concurrent duplex streaming on `:82/ws/voice`.

## Last resort [seen: the restore was tested]

If the board is in an unknown state and nothing above helps:

```bash
cd <repo-root>
board-backup/restore.sh --yes
```

This returns the board to the state it was in at the beginning of 2026-12-21.

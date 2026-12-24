# 4. Building, flashing and watching the board

Last verified: 2026-12-21.

## In short

Three steps, all run from the project folder `<repo-root>`:

| Step | Command |
| --- | --- |
| Build host C11 tools (once) | `make -C tools` |
| Build the program | `tools/esp-env.sh idf.py -C firmware/selftest build` |
| Put it on the board | `tools/esp-env.sh idf.py -C firmware/selftest -p /dev/ttyACM0 flash` |
| Read what the board says | `tools/esp-env.sh ./tools/bin/serial-capture --seconds 15` |

For a person at a keyboard, the usual way is one interactive command that
does all three and keeps showing the output (see "Watching the output").

## Before starting

- The board is connected with a **data** USB cable to its **USB Serial/JTAG**
  socket.
- The serial port exists: `ls /dev/ttyACM0` prints the name and no error.
- No other program has the port open: `fuser /dev/ttyACM0` prints nothing.
- The environment can be loaded: `tools/esp-env.sh idf.py --version` prints
  `ESP-IDF v6.1.1`.

If any of these fails, go to [06-troubleshooting.md](06-troubleshooting.md).

## The two ways to run commands

**Through the helper** (`tools/esp-env.sh ...`): works from scripts, from
coding agents, and in any terminal without preparation. It loads the ESP-IDF
environment and handles the serial port permission each time. Its downside is
that nothing interactive can run through it.

**In a prepared terminal**: load the environment once, then use the plain
`idf.py` commands. This is needed for `monitor` and `menuconfig`:

```bash
newgrp uucp                       # only until the first logout or restart after 2026-12-21
. ~/esp/esp-idf/export.sh
cd <repo-root>/firmware/selftest
```

The plain `idf.py ...` commands further below are meant for such a terminal,
inside `firmware/selftest/`. The `tools/esp-env.sh ...` commands work from the
repository root, `<repo-root>`, and name the project folder
with `-C`.

## Step 1: build

```bash
tools/esp-env.sh idf.py -C firmware/selftest build
```

This compiles `main/main.c` and everything it needs and writes the results into
the `build/` folder inside `firmware/selftest/`. The first build takes about
two to three minutes on this computer; a rebuild after a small change takes
well under a minute.

The end of a successful build looks like this:

```
esp32_p4.bin binary size 0x33940 bytes. Smallest app partition is 0x700000 bytes. 0x6cc6c0 bytes (97%) free.
Project build complete. To flash, run: idf.py flash
```

The size of the program varies with the code; what matters is that the number
after "Smallest app partition" is larger than the binary.

Useful variations:

| Want | Command |
| --- | --- |
| Change settings in a menu | `idf.py menuconfig` (terminal only, inside `firmware/selftest/`) |
| Throw away everything that was built | `tools/esp-env.sh idf.py -C firmware/selftest fullclean` |
| Rebuild the settings file from `sdkconfig.defaults` | `tools/esp-env.sh idf.py -C firmware/selftest set-target esp32p4` |

`set-target` deletes the existing `sdkconfig` file without asking, so any
changes made with `menuconfig` are lost. Both `build/` and `sdkconfig`, inside
`firmware/selftest/`, are generated files and can be recreated at any time.

## Step 2: flash

```bash
tools/esp-env.sh idf.py -C firmware/selftest -p /dev/ttyACM0 flash
```

This switches the board into programming mode by itself (no buttons needed),
writes three pieces and checks each one. It takes about three seconds. A
successful run contains three times `Hash of data verified` and ends with
`Hard resetting via RTS pin...`, after which the new program starts at once.

What is written, and where:

| Address | File from `build/` | Size in the last build |
| --- | --- | --- |
| 0x2000 | `bootloader/bootloader.bin` | 23,232 bytes |
| 0x10000 | `partition_table/partition-table.bin` | 3,072 bytes |
| 0x20000 | `esp32_p4.bin` | 205,600 bytes |

Flashing replaces only these three areas. It does not touch the `nvs` settings
area or the `storage` area.

## Step 3: watch the output

The board has no usable LED, so text over the USB cable is how programs report.

### Option A: a window that keeps updating (people at a keyboard)

```bash
idf.py -p /dev/ttyACM0 monitor
```

This restarts the board and then shows everything it prints, and lets you type
to it. Leave with **Ctrl+]** (control and the closing square bracket).
`idf.py -p /dev/ttyACM0 flash monitor` flashes first and then watches.

### Option B: one fixed-length capture (scripts and agents)

```bash
make -C tools   # once, compiles pure-C11 tools/bin/serial-capture (libc only)
tools/esp-env.sh ./tools/bin/serial-capture --seconds 15
```

This restarts the board, prints everything it sends for 15 seconds, and ends.
`--no-reset` listens without restarting; `--port` selects another port.

### What a healthy board prints

The complete text is kept in
[reference/self-test-output.txt](reference/self-test-output.txt). Its shape:

1. `ESP-ROM:esp32p4-eco7-20260109` and `rst:0x17 (CHIP_USB_UART_RESET)`: the
   chip's built-in code starts the board.
2. Lines beginning `I (8) boot:` from ESP-IDF's bootloader, including
   `chip revision: v3.2` and the list of partitions.
3. `Found 32MB PSRAM device` and `SPI SRAM memory test OK`.
4. Lines from the program itself, ending in the result box.
5. A countdown, then `Restarting now.`, after which everything repeats.

The final lines to look for:

```
========================================
 BOARD SELF-TEST: PASSED  (9 of 9 checks)
========================================
```

Any line with `[FAIL]` in it means that check did not pass; the text after it
names the part.

### Reading log lines

| Start of line | Meaning |
| --- | --- |
| `I (1234) name:` | Information from ESP-IDF; the number is milliseconds after the board started |
| `W (...)` | Warning: something unusual, the program continues |
| `E (...)` | Error: something failed; the program may or may not continue |
| `rst:0x17 (CHIP_USB_UART_RESET)` | The board was restarted through the USB cable (normal when a serial program connects) |
| `rst:0xc (SW_CPU_RESET)` | The program restarted the board itself (the self-test does this after its countdown) |

### What the self-test checks

| Check | What it proves |
| --- | --- |
| both CPU cores are enabled | The processor reports two cores |
| a task runs on the second CPU core | A small job pinned to the other core really runs there |
| flash memory size could be read | The program can talk to the flash chip |
| flash memory is the expected 16 MB | The whole memory is present |
| extra RAM (PSRAM) is working | The extra RAM was found and brought up by the bootloader |
| extra RAM is the expected 32 MB | Its full size is usable |
| extra RAM can store and return data | One megabyte written and read back without a difference |
| internal RAM can store and return data | 128 kB of the chip's own RAM written and read back |
| the chip has its factory network address (MAC) | The address is programmed and readable |

Not covered by the self-test: screen, camera, audio, card slot, Ethernet, the
fast USB sockets, wireless through the ESP32-C6, sleep modes, debugging.

## Running without the board

The same firmware can be run in the emulator instead of on the board:

```bash
tools/esp-env.sh idf.py -C firmware/selftest build merge-bin
esp-emu --chip esp32p4 --firmware firmware/selftest/build/merged-binary.bin --psram-size 32M
```

`--psram-size 32M` is needed because the emulator's default is 16 MB. Details
and the differences from the real board: [09-emulators.md](09-emulators.md).

## Erasing the board

```bash
tools/esp-env.sh esptool --port /dev/ttyACM0 erase-flash
```

This empties the whole flash memory. Afterwards the board starts nothing until
a program is flashed again. It can always be flashed again, and the original
firmware can be brought back from the backup
([5-backup-and-restore.md](05-backup-and-restore.md)).

## Where the program's code lives

| File | Purpose |
| --- | --- |
| `main/main.c` | The self-test. `app_main` is where a program starts. |
| `main/CMakeLists.txt` | Lists the source files of the `main` component. Add new `.c` files here. |
| `CMakeLists.txt` | Names the project (`esp32_p4`, which is also the name of the built `.bin` file). |
| `sdkconfig.defaults` | Starting settings, explained in [3-esp-idf-for-this-chip.md](03-esp-idf-for-this-chip.md). |
| `partitions.csv` | The flash layout. The program may grow to 7 MB; files can be stored in the 8.875 MB `storage` area. |
| `../tools/` | The helper script and the capture tool (at the repository root). |
| `../docs/` | This documentation. |
| `../board-backup/` | The backup of the board's original contents and the restore script. |
| `../face/` | The Kagamian ESP32-P4 firmware; API & features in [12-api-voice-vision-agents.md](12-api-voice-vision-agents.md). |

The table lists paths relative to `firmware/selftest/`. The self-test is kept
as it is: a small, proven baseline to fall back on when something in the face
firmware misbehaves. New work goes into `firmware/face/`.

Larger programs are split into "components" (folders of reusable code), which
is the standard ESP-IDF structure and is described in the ESP-IDF build system
guide: <https://docs.espressif.com/projects/esp-idf/en/v6.1.1/esp32p4/api-guides/build-system.html>.

## Network control and Wi-Fi OTA (face firmware)

Once Wi-Fi credentials are saved via `wificonnect SSID PASS` on the USB
console (stored in NVS, never in git), the board auto-connects on every boot
and advertises `kagamian.local` via mDNS.

For the **complete API, port (`:80` / `:81` / `:82` / `:83` / `:5555` / UDP `:5005`),
full-duplex voice, inbound display stream, touch prompts, native widgets,
shared camera hub, vision attention, semantic agent, M23–M29 (Glass Mind,
Tactile Canvas & Desk Look, Procedural Synth, Living Room Sense, Desk World,
Scrapbook, opt-in HW expansion, RuView Wi-Fi CSI & C6 OTA), pure-C11 host tools,
and 43-tool MCP v1.5.0
reference**, see **[12-api-voice-vision-agents.md](12-api-voice-vision-agents.md)**.

USB console commands added for Milestones 16–29:
`vision [on|off|status]`, `profile [companion|playful|focused|zen|expressive]`,
`agents [clear]`, `voice`, `prompt`, `widget`, `display`, `mind [clear]`,
`canvas [draw|clear]`, `synth [MOTIF|ambient NAME [MS]|stop]`,
`sense [room_sync|acoustic|gestures|palm on|off]`,
`world [on|off|scene NAME|idle sleep|world]`,
`scrapbook [pin|show|clear|delete ID|all]`, `hw [env]`, and
`ruview [on|off|sense|stop|3d|2d|recal|c6]`, and
`launcher [on|off|status|launch ID]`.

Common pure-C11 host tool commands (build once with `make -C tools` → `tools/bin/*`):

```bash
./tools/bin/face-ctl stats
./tools/bin/face-ctl eth
./tools/bin/face-ctl clock --tz ICT-7 --overlay on
./tools/bin/face-ctl stream-url
./tools/bin/face-ctl preset list
./tools/bin/face-ctl preset load mochi-cat
./tools/bin/face-ctl pack info
./tools/bin/face-ctl pack reset
./tools/bin/face-ctl animate zoomies --loops 1
./tools/bin/face-ctl say "Oh man, this feature is the BOMB!" --face excited
./tools/bin/face-ctl speak /tmp/reply.wav
./tools/bin/face-ctl ptt --out /tmp/question.wav
./tools/bin/face-ctl show /tmp/clip.gif --ms 5000 --pip --caption "BOOM!" --after-face happy
./tools/bin/face-ctl prompt "🚀 Deploy v2.0?" --body "Ready to ship ✅" --button "ship:✅ Ship:success" --button "hold:❌ Hold:danger" --wait
./tools/bin/face-ctl widget progress "Building ⚡" --subtitle "Linking..." --value 75
./tools/bin/face-ctl display-stream
./tools/bin/face-ctl snapshot --out /tmp/face-wifi-photo.jpg
./tools/bin/face-ctl screenshot --out /tmp/face-wifi-screen.jpg
./tools/bin/face-ctl mic --ms 300 --out /tmp/face-wifi-mic.wav
./tools/bin/face-ctl settings
./tools/bin/face-ctl timeout 300
./tools/bin/face-ctl sleep
./tools/bin/face-ctl wake
./tools/bin/face-ctl hud on
./tools/bin/face-ctl mirror on
./tools/bin/face-ctl vision on
./tools/bin/face-ctl voice
./tools/bin/face-ctl activity thinking --source opencode --priority 50
./tools/bin/face-ctl perform --source mcp --priority 70 --face starstruck
./tools/bin/face-ctl profile companion
./tools/bin/face-ctl agents
./tools/bin/face-ctl mind show --mode mind --title "Debug Graph" --node "root:Boot:root:pinned"
./tools/bin/face-ctl canvas show --mode draw --title "Co-Sketch"
./tools/bin/face-ctl desk-look --title "Desk Vision"
./tools/bin/face-ctl synth eureka
./tools/bin/face-ctl sense status
./tools/bin/face-ctl world on --scene bangkok
./tools/bin/face-ctl scrapbook list
./tools/bin/face-ctl hw status
./tools/bin/face-ctl ruview on --sensing on --c6 on --udp off --hz 20 --view 3d
./tools/bin/face-ruview --host kagamian.local --pose3d --persons 2 --seconds 5
./tools/bin/face-ctl launcher open
./tools/bin/face-os --host kagamian.local
./tools/bin/face-ctl ota firmware/face/build/kagamian.bin
./tools/bin/face-desk --look --no-wait
./tools/bin/face-stream --demo --pip --seconds 5 --caption "Live PiP"
./tools/bin/face-voice --dry-run
./tools/bin/face-voice --duplex --soak-seconds 60
./tools/bin/face-voice --duplex --chat --llm-url http://localhost:11434/v1/chat/completions --llm-model llama3.2
./tools/bin/face-bench --host <board-ip> --compare benchmarks/baseline.json
```

Host unit tests (`3,640` firmware C99 checks + `1,097` host tool C11 checks under `-O2` & ASan/UBSan):

```bash
make -C firmware/face/tests/host test
make -C tools test asan
```

## Not set up yet

- **Debugger.** The tools for it (`openocd`, `gdb`) are installed, and the USB
  Serial/JTAG cable carries debugging too, but a debugging session was never
  run here. The ESP-IDF instructions are at
  <https://docs.espressif.com/projects/esp-idf/en/v6.1.1/esp32p4/api-guides/jtag-debugging/index.html>.
- **ESP-IDF's agent interface.** v6.1 has an `idf.py mcp-server` command, but
  it needs the `mcp` Python package, which the classic installer used here does
  not install.
- **Compiler caching** (`ccache`), which would make rebuilds faster.

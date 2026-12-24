# 5. Backup and restore

Last tested: 2026-12-21, 11:31.

## In short

A complete copy of the board's 16 MB flash memory was taken **before anything
was written to the board**, and it was **restored to the board and verified** at
the end of the session. The board therefore holds exactly what it held at the
beginning, and the copy can be put back at any time with one command:

```bash
cd <repo-root>
board-backup/restore.sh                    # asks for confirmation before touching the board
```

## What is in `board-backup/`

| File | What it is |
| --- | --- |
| `esp32-p4-function-ev-board_full-flash_16MB_2026-12-21.bin` | The backup itself: all 16,777,216 bytes of the flash memory, address 0x0 first. |
| `SHA256SUMS` | Checksums of every file in the folder, to prove none has changed. |
| `restore.sh` | Puts the backup back onto the board. |
| `esptool_flash-id.txt`, `esptool_read-mac.txt` | Chip type, revision, MAC and flash chip as reported by esptool before the backup. |
| `esptool_read-flash.log`, `esptool_read-flash_verify.log` | The logs of the two reads that were compared. |
| `espefuse_summary.txt` | All of the chip's one-time programmable settings (eFuses). |
| `original-firmware_partition-table.csv` | The flash layout used by the firmware that was on the board. |
| `extracted/bootloader.bin`, `extracted/partition-table.bin`, `extracted/esp_brookesia_demo-1.0.1_app.bin` | The original firmware split into its three pieces, with their descriptions in `extracted/*_image-info.txt`. |

The backup file's SHA-256 checksum is
`424c8bedbcfe53adc8785c7714ba81c8489097952723b43a44dcf1431319a0cf`.

## How the backup was made and checked

1. The chip was identified with `esptool flash-id` and `esptool read-mac`.
2. The whole flash was read with
   `esptool --port /dev/ttyACM0 read-flash 0 0x1000000 <file>`: 16 MB in 79 seconds.
3. It was read a second time to a temporary file. Reading does not change
   anything on the board.
4. The two files were compared byte for byte with `cmp` and their SHA-256
   checksums were identical. So the copy is not affected by a transfer error.
5. The copy was analysed to understand what was on the board (next section).

## What was on the board

| Property | Value |
| --- | --- |
| Program | `esp_brookesia_demo`, version 1.0.1: Espressif's "ESP_Brookesia Phone" demo (an Android-like interface with several apps for this board) |
| Built | 16 Oct 2026, 16:46:01, with a locally modified ESP-IDF v6.1 (version string "v6.1-dirty") |
| ESP-IDF settings it used | 16 MB flash, 80 MHz, DIO; bootloader built for chips of revision v3.1 to v3.99 |
| Used flash space | 14.2 MB of the 16 MB |
| Where its program runs from | The extra RAM (PSRAM), not internal memory: the image's largest segment is 4.35 MB at 0x481e0020 and it has no code segment in internal memory. **Expected:** it was built with `CONFIG_SPIRAM_XIP_FROM_PSRAM=y`, which the published example's settings file sets. This matters when reading the program file with a disassembler. |

Its flash layout:

| Address | Size | Content | How full |
| --- | --- | --- | --- |
| 0x00002000 | 56 kB available | Bootloader (33,088 bytes) | |
| 0x00010000 | 4 kB | Partition table | |
| 0x00011000 | 24 kB | `nvs`: settings | |
| 0x00017000 | 4 kB | `phy_init` | |
| 0x00020000 | 7 MB | `factory`: the demo program (6,590,176 bytes) | up to 0x649000 |
| 0x00720000 | 8 MB | `storage`: files for the demo | |
| 0x00F20000 | 896 kB | unused | |

When it starts, the demo sets up the 7-inch screen, the audio chip, the
camera pipeline and the Wi-Fi link through the ESP32-C6. Its log says "Install
EK79007 LCD control panel", but the panel driver that actually starts is a
**JD9165** (`jd9165: version: 2.0.2`): the message is left over from
Espressif's board support package and is misleading. Details in
[1-the-board.md](01-the-board.md). The text it printed after the restore is
kept in
[reference/original-firmware-boot-output.txt](reference/original-firmware-boot-output.txt).

The panel's vendor start-up sequence is not published anywhere. It was read
out of the program file in `extracted/` on 2026-12-21, checked against
ESPHome's definition for the same panel, and now lives in
`firmware/face/main/display.c`. That is the main reason the backup is worth
keeping: it is the only copy of that sequence on this machine besides the
firmware.

## Where the original firmware comes from

Checked on 2026-12-21 against Espressif's public repositories.

- **It is Espressif's official "ESP_Brookesia Phone" example for this board**,
  in the repository `esp-dev-kits` at
  `examples/esp32-p4-function-ev-board/examples/esp_brookesia_phone`. That
  example's project definition reads `project(esp_brookesia_demo VERSION 1.0.1)`,
  which is what the board reports, and names from the board's start-up log
  (`EUI_Setting`, `app_camera_pipeline`) appear in its source.
- **Version 1.0.1 is also the example's current version** on that repository's
  master branch; its last change was on 1 September 2026. The example requires
  ESP-IDF 5.5.3 or newer and any ESP-Brookesia library of the 0.4 series.
- **The ready-made factory image on ESP Launchpad is older**, although its
  number is higher. `p4x_function_board_factory_demo_v16_120.bin` is the same
  demo calling itself version 1.2.0, but it was built on 11 February 2026 with
  a development snapshot of ESP-IDF v5.5.2, and it uses a different flash
  layout (partition table at 0x9000, a 6 MB program area). Its description is
  kept in
  [reference/esp-launchpad-factory-demo.txt](reference/esp-launchpad-factory-demo.txt).
- **The library inside the board's firmware reports 0.4.1.** The newest public
  release of the library is 0.4.2 (December 2024). Its development branch has
  been restructured since then, no longer contains this demo, and has no
  release yet.

Who built the copy on the board, on 16 October 2026 with a modified
pre-release ESP-IDF v6.1, is not recorded anywhere in the image.

## What the backup does not contain

- **The chip's one-time settings (eFuses).** They are stored in the chip, not in
  the flash memory, and they can be changed but never undone, so a "restore" of
  them is impossible by design. They were recorded in `espefuse_summary.txt`.
  Nothing done in this project changes them. The record shows no security
  feature switched on (flash encryption, secure boot and debugger locks are all
  off) and an empty user-data block.
- **The ESP32-C6 module's firmware.** The Wi-Fi/Bluetooth module next to the
  main chip has its own flash memory, which is not reached through the USB
  cable. Flashing the main chip never touches it. The module has a separate
  programming connector on the board for the rare case it needs updating.

## Restoring

```bash
cd <repo-root>
board-backup/restore.sh
```

The script asks you to type `restore`, then:

1. checks that the backup file still matches its checksum;
2. erases the whole flash and writes the backup back (about 30 seconds plus
   90 seconds);
3. reads all 16 MB back and compares it with the backup file (about 80 seconds).

It ends with `Verification successful (digest matched)` and
`Restore finished`. Add `--yes` to skip the question, or give another port:
`board-backup/restore.sh /dev/ttyACM1 --yes`.

The script finds `esptool` through `tools/esp-env.sh`, or through the normal
search path if the project helper is missing (for example when the backup
folder was copied elsewhere). Without either, load the ESP-IDF environment
first: `. ~/esp/esp-idf/export.sh`.

The equivalent commands, run by hand:

```bash
tools/esp-env.sh esptool --port /dev/ttyACM0 write-flash --erase-all 0x0 board-backup/esp32-p4-function-ev-board_full-flash_16MB_2026-12-21.bin
tools/esp-env.sh esptool --port /dev/ttyACM0 verify-flash 0x0 board-backup/esp32-p4-function-ev-board_full-flash_16MB_2026-12-21.bin
```

### The test that proved this works

On 2026-12-21 at 11:31, with the self-test program on the board,
`board-backup/restore.sh /dev/ttyACM0 --yes` was run for real. Result:

| Step | Result |
| --- | --- |
| Checksum check of the backup file | passed |
| Erase | `Flash memory erased successfully in 30.6 seconds.` |
| Write | `Wrote 16777216 bytes (8959824 compressed) at 0x00000000 in 91.2 seconds.` |
| Read back and compare | `Verification successful (digest matched).` |

The original demo then started normally.

## Checking the backup at any time

```bash
cd <repo-root>/board-backup
sha256sum -c SHA256SUMS
```

Every file should print `OK`. If the big `.bin` file ever prints `FAILED`, use
a copy from elsewhere (see below).

## Keep a second copy somewhere else

The backup sits on the laptop's `/work` disk only. A copy on another disk or a
cloud drive protects against a disk failure. Copy the whole `board-backup`
folder (about 25 MB); the scripts keep working from the new location, except
that `restore.sh` then needs `esptool` in the normal way.

## Making a new backup later

Worth doing whenever the board is in a state you would hate to lose. Give the
file a new date; do not overwrite the original.

```bash
cd <repo-root>
tools/esp-env.sh esptool --port /dev/ttyACM0 read-flash 0 0x1000000 board-backup/esp32-p4x-full-flash_16MB_YYYY-MM-DD.bin
sha256sum board-backup/esp32-p4x-full-flash_16MB_YYYY-MM-DD.bin
```

Read it twice and compare, as was done for the original, if the contents are
important. Reading takes about 80 seconds each time.

## Other ways to get a demo back

- A fresh copy of Espressif's demo built from source: the `esp-brookesia`
  repository on GitHub, or the "ESP_Brookesia Phone" example listed in the
  board's user guide.
- Writing only the demo program
  (`board-backup/extracted/esp_brookesia_demo-1.0.1_app.bin` at address
  0x20000) on top of this project's bootloader and partition table would
  probably work, because both firmwares use the same layout. This was **not
  tested**; the full restore above is the tested route.

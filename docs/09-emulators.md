# 9. Emulators: running ESP32-P4 firmware without the board

**Installed and tested on 2026-12-21: `esp-emu` 1.6.0**, Espressif's own
emulator, licence Apache-2.0. It runs this project's firmware unmodified, and
the self-test passes 9 of 9 checks inside it.

Everything about `esp-emu` in the first part of this document was verified on
this computer. The other projects at the end are described from their own
documentation and were not tried.

## In short

An emulator is a program that pretends to be the chip, so firmware can run on
the computer without the board. It is useful for everyday work and for tests
that would be awkward on hardware. It does not replace the board for anything
that depends on exact timing, analogue signals, or radio.

## Running this project in the emulator

```bash
cd <repo-root>
tools/esp-env.sh idf.py -C firmware/selftest build merge-bin       # writes firmware/selftest/build/merged-binary.bin
esp-emu --chip esp32p4 --firmware firmware/selftest/build/merged-binary.bin --psram-size 32M
```

`idf.py merge-bin` packs the bootloader, the partition table and the program
into one file at their flash addresses, which is what the emulator takes
(329 kB here). Stop the emulator with **Ctrl-C**.

Options used and useful:

| Option | Effect |
| --- | --- |
| `--psram-size 32M` | **Required for this board.** The emulator models 16 MB of extra RAM by default; this board has 32 MB. Forgotten, the self-test reports 1 of 9 failed ("extra RAM is the expected 32 MB"). |
| `--timeout 25s` | Stop by itself after that time. |
| `--exit-on "BOARD SELF-TEST: PASSED"` | Stop with exit code 0 when the program prints that text. Good for automatic checks. |
| `--inject "text\n"` | Send text to the program, as if typed. |
| `--efuse <file>` | State another chip revision (see below). Needs a helper script from the project's repository. |

No option is needed for the flash size: the emulator reads it from the image
header, and reported the correct 16 MB.

The emulator's own messages start with `[INFO` or `[WARN` and surround the
firmware's output; everything else is what the board would print.

The complete output of one run is kept in
[reference/self-test-in-emulator-output.txt](reference/self-test-in-emulator-output.txt).

## Differences from the real board, observed

| Aspect | Real board | In the emulator |
| --- | --- | --- |
| Built-in start-up code | `ESP-ROM:esp32p4-eco7-20260109` | `ESP-ROM:esp32p4-eco5-20250430` (an older one, built into the emulator) |
| Chip revision reported | v3.2 | v3.1, the emulator's default |
| Network address (MAC) | <board-mac> | 24:0a:c4:00:00:01 |
| Flash chip reported | boya | gd |
| Network | Through the ESP32-C6 module | A user-mode network 192.168.4.0/24. The emulator first tried the faster `tap0` method and fell back because that needs administrator rights. |
| Time from reset to the program's first line | about 1.2 seconds | about 0.4 seconds (emulated clock) |

None of these affect the self-test, because it checks that the extra RAM and
flash have the expected sizes and that a network address exists, not which one.

## What the emulator offers, according to its documentation (not tested here)

- It starts the chip's real built-in code and bootloader, then the application,
  unmodified. Firmware from ESP-IDF is "tested the most".
- Wi-Fi: the ESP32-P4 has no radio; the emulator can run a second emulated
  ESP32-C5 or C6 as the co-processor (ESP-Hosted), as on this board.
- On the P4 the support table marks as working: I2S, ADC, MCPWM, pulse counter,
  CAN, the LCD and camera controllers, the JPEG encoder and pixel processor,
  **MIPI DSI, MIPI CSI, the image signal processor and the H.264 encoder**, the
  encryption accelerators, flash encryption, and light and deep sleep. The
  low-power core is marked as work in progress.
- A MIPI display can be watched through a helper program that writes frames
  into PNG files.
- `esptool`, `espefuse` and the debugger can work against it, so flashing and
  debugging commands apply, and dangerous settings such as flash encryption can
  be tried without risk.
- Other chip revisions need an eFuse file made with the `make-efuse.py` script
  from the project's `tools/` folder. Firmware for chips below revision v3.0 is
  refused unless an older built-in code is loaded with `--rom`.
- A browser version exists (WebAssembly) at
  <https://espressif.github.io/esp-emulator/>.

## What an emulator would and would not help with in this project

| Task | Emulator suitable? |
| --- | --- |
| Running the self-test program | Yes, verified. With `--psram-size 32M`. |
| Writing and testing logic that does not touch hardware | Yes, and no flashing needed. |
| Trying dangerous settings (flash encryption, secure boot, eFuses) | Yes, per the documentation. Mistakes cost nothing. |
| Screen, camera and audio work | Claimed by the documentation for MIPI and I2S; not tried. |
| Anything needing this board's exact identity | No. The MAC, chip revision and ROM differ from the real board. |
| Timing-critical code, power consumption, radio behaviour, faults of the real hardware | No. Use the board. |

## Where it is and how to update

- One file, 20.8 MB: `$HOME/.local/bin/esp-emu`. That folder is already
  on the search path, so `esp-emu` works in any terminal.
- Installed with the project's installer, after reading it: it downloads the
  release from GitHub, checks its SHA-256 against the published checksums and
  copies the file. No administrator rights; nothing else on the computer is
  changed.
- The version was pinned (`--version 1.6.0`, released 2026-12-16) so that this
  document records exactly what is installed.
- To update: `esp-emu update`, or only look with `esp-emu update --check`.
  Background self-updates are off by default (`esp-emu config autoupdate on`
  switches them on). After an update, repeat the run above and update this file.

## Other emulators

From their documentation only; none was installed here.

| Project | Licence | ESP32-P4 support | Notes |
| --- | --- | --- | --- |
| [espressif/qemu](https://github.com/espressif/qemu) | GPL-2.0 (a fork of QEMU) | Official | The earlier solution, built into ESP-IDF as `idf.py qemu`. Covers the processor, flash, eFuses and a handful of peripherals. Not installed: an optional tool, `python $IDF_PATH/tools/idf_tools.py install qemu-riscv32`. |
| [mikroverk/esp32sim](https://github.com/mikroverk/esp32sim) | MIT | Marked "draft" | Written in Rust. Models whole boards and both P4 chip-revision families; so far for a Waveshare board, not this one. |
| [Velxio](https://velxio.dev/) | Open source | Yes, including chip-revision differences | Browser-based simulator built on a QEMU fork. Hosted version has paid plans; can be self-hosted. |
| [Wokwi](https://wokwi.com/) | Proprietary, free tier | Beta | Browser and VS Code. Free to use but **not open source**. No I2S on the P4. |
| [Renode](https://github.com/renode/renode) | Open source | None | Supports Xtensa-based ESP32 chips since November 2026, not the P4. |

## Sources

- esp-emulator: <https://github.com/espressif/esp-emulator>; guides in its `docs/guides/` folder (`GETTING-STARTED.md`, `CLI.md`, `FEATURES.md`); releases at <https://github.com/espressif/esp-emulator/releases>
- QEMU fork and its documentation: <https://github.com/espressif/qemu> and <https://github.com/espressif/esp-toolchain-docs/blob/main/qemu/README.md>
- esp32sim: <https://github.com/mikroverk/esp32sim>
- Wokwi's supported chips: <https://docs.wokwi.com/guides/esp32>

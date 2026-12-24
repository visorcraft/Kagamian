# 7. Glossary: the words used in these documents

Written for someone meeting these terms for the first time. Each entry gives
the plain meaning first and, where useful, how it applies to this board.

## The parts

**ESP32-P4**
The main chip on the board: the "processor" made by Espressif. It has two
fast cores, a slow low-power core, and circuitry for screens, cameras and
audio. It has no Wi-Fi or Bluetooth of its own.

**Chip revision (silicon revision, e.g. v3.2)**
The version of the chip's physical design. Later revisions fix faults and can
differ a lot. Revisions below v3.0 and from v3.0 upwards are so different that
one piece of firmware cannot serve both. The number comes from settings burnt
into the chip; esptool and the bootloader print it.

**ESP32-P4X-Function-EV-Board**
The name Espressif uses for this board when its chip is revision v3.1 or later.
Same board as the ESP32-P4-Function-EV-Board otherwise.

**ESP32-C6**
A second, smaller chip on the board next to the main one. It provides Wi-Fi and
Bluetooth, which the main chip lacks. It runs its own firmware and is reached
over the board's internal connections.

**ROM, built-in start-up code**
A small permanent program inside the chip that runs first when the board starts.
It looks for the bootloader and hands over to it. It cannot be changed. On this
board it prints `ESP-ROM:esp32p4-eco7-20260109` first.

**Bootloader**
The first replaceable program. It is started by the built-in code, brings up
the memory chips, reads the partition table and starts the application. On the
ESP32-P4 it must sit at address 0x2000 of the flash memory.

**Application, app, program, firmware**
The software you write. On this board it lives in the partition named
`factory`.

**Firmware**
Strictly, any software stored inside a device. In these documents it usually
means the complete contents of the board (bootloader plus partition table plus
application), as in "the board's original firmware".

## Memory

**Flash memory**
The 16 MB chip that keeps everything when the power is off: bootloader,
partition table, application, settings, files. Writing to it is called
"flashing".

**Partition table**
A 4 kB list at a fixed place in the flash memory that says which area of the
flash is used for what. Shown when the board starts.

**Partition**
One area listed in the partition table, for example `factory` for the program
or `nvs` for settings.

**Address, offset (e.g. 0x2000)**
The position of a byte within the flash memory, counted from the beginning.
Numbers written with `0x` are in hexadecimal (base 16). 0x2000 is 8192.

**PSRAM (extra RAM)**
An additional 32 MB of memory in the chip package, slower than the chip's own
memory but much larger. Used for big data such as images.

**Internal RAM, SRAM**
The memory inside the processor itself. Small (about 600 kB usable) and fast.

**eFuse**
A setting stored inside the chip by physically burning out a tiny link. It can
be set once and never undone. eFuses hold the network address, calibration
data and security switches such as flash encryption. They are **not** part of
the flash memory and are not covered by a backup.

**MAC address (network address)**
A unique number assigned to the chip at the factory: `<board-mac>` here.
On this board it is also the USB serial number.

**Secure boot, flash encryption**
Security features that make a board only run signed software and store it
encrypted. Both are **off** on this board, which is what makes backing up and
restoring the flash possible.

## Connections

**UART**
A simple two-wire serial connection, the traditional way for a chip to print
text. On this board UART0 leads to pins GPIO37 and GPIO38, not to a socket.

**USB Serial/JTAG**
The USB socket to use. Inside the chip is a USB device that appears on the
computer as a serial port (`/dev/ttyACM0`), can switch the chip into
programming mode, and can act as a debug connection, all through one cable.

**Serial port (`/dev/ttyACM0`)**
Where the board's text output appears on the computer. Only one program can
have it open at a time.

**Download mode, programming mode**
A state in which the chip waits for software to be sent over the cable instead
of running its program. esptool switches it on automatically through the USB
cable. By hand: hold **BOOT**, press **RESET**, release both.

**Flashing**
Writing a program into the board's flash memory.

**JTAG**
A standard debug connection. On this board it is available through the same
USB cable.

## Tools

**ESP-IDF**
Espressif's official development kit: the libraries, build system, compiler
settings and tools used to write programs for their chips. Version v6.1.1 is
installed.

**`idf.py`**
The main command of ESP-IDF: `build`, `flash`, `monitor`, `menuconfig` and
others.

**esptool**
The tool that talks to the chip's built-in code over the cable: identifies the
chip, flashes, reads the flash, erases it. It made the backup.

**espefuse**
The companion tool for the chip's one-time settings. Reading them is harmless
(`espefuse summary`); writing them is permanent.

**`sdkconfig`**
The file with all settings for a build (hundreds of them). Generated, then
edited with `idf.py menuconfig`.

**`sdkconfig.defaults`**
The short list of starting values from which `sdkconfig` is generated the
first time. Read only when `sdkconfig` does not exist yet.

**menuconfig**
A menu inside the terminal for changing settings: `idf.py menuconfig`.

**Component**
A unit of reusable code in an ESP-IDF project. The folder `main` is the
component holding the program's own code.

**CMake, Ninja**
The build tools ESP-IDF uses behind the scenes. Not normally called directly.

**`build/` folder**
Where the results of a build are written. Generated; safe to delete.

## Ideas

**Backup (of the board)**
A copy of the whole flash memory, all 16 MB, saved as one file. It does not
include eFuses or the ESP32-C6's software.

**Restore**
Writing that copy back to the board.

**Checksum (SHA-256)**
A short "fingerprint" computed from a file. If even one byte changes, the
fingerprint changes. Used to prove a file is unchanged and that two reads match.

**Group, permission (`uucp`)**
Linux gives every file an owner and a group. The serial port belongs to the
group `uucp`; only members may open it.

**`newgrp`**
A command that starts a new shell belonging to an extra group without logging
out.

**Self-test**
The program in this project. It checks the board's main parts and prints
`PASS` or `FAIL` for each.

**ESP-Brookesia**
An Espressif library for building phone-like touch interfaces. The board's
original firmware is its demonstration app.

**Emulator**
A program that pretends to be the chip, so firmware can run on the computer
without the board. See [9-emulators.md](09-emulators.md).

**Log line prefixes**
Lines such as `I (123) boot:` come from ESP-IDF: a letter for the level
(`I` information, `W` warning, `E` error), a number of milliseconds since the
board started, and the name of the part that printed it.

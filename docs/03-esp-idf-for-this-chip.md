# 3. ESP-IDF and this chip: version, flash layout and settings

Last verified: 2026-12-22 with ESP-IDF v6.1.1.

## In short

Three things about this board are easy to get wrong, because most tutorials
and older tools assume older chips:

1. **The ESP-IDF version matters.** A chip of revision v3.0 or later needs
   ESP-IDF **v5.4.4, v5.5.2, or v6.0 or newer**. Older versions build firmware
   that the chip refuses to start.
2. **The bootloader is not at address 0.** On every ESP32-P4 it sits at
   **0x2000**. A flashing command copied from elsewhere that writes it to 0x0
   leaves the board unable to start.
3. **The partition table needs to be moved.** The bootloader is so large that
   the usual position of the partition table (0x8000) leaves it almost no room.
   This project puts the table at **0x10000**.

All three are already taken care of in `sdkconfig.defaults` and `partitions.csv`.
This document explains each one.

## Which ESP-IDF versions work with this chip

ESP32-P4 chips below revision v3.0 and from v3.0 upwards are, in Espressif's
words in the ESP-IDF settings, of "huge hardware difference" and not
compatible with each other. A build supports one group or the other. Firmware
records in its header which chip revisions it accepts, and the chip's built-in
start-up code refuses all others.

Checked by reading `components/esp_hw_support/port/esp32p4/Kconfig.hw_support`
in each released version on GitHub:

| ESP-IDF version | Supports chips of revision v3.0 and later | Notes |
| --- | --- | --- |
| v5.3.1 to v5.4.3 | No | Supports revisions up to v1.99 only. |
| **v5.4.4, v5.4.5, v5.5.2** | Yes, but switched off | The option "Select ESP32-P4 revisions <3.0" must be turned off by hand. Minimum revision then v3.0. |
| v5.5.0, v5.5.1 | No | |
| **v5.5.3 and later v5.5.x** | Yes, on by default | Minimum revision v3.1. |
| **v6.0 to v6.1.1** | Yes, on by default | Minimum revision v3.1, maximum v3.99. **v6.1.1 is installed here.** |

Only v6.1.1 has actually been used on this board. What happens with an older
version is documented by Espressif: the chip restarts and prints
`Image requires chip rev <= v1.99, but chip is v3.0`.

In v6.1.1 the relevant settings and their defaults are:

| Setting | Default | Meaning |
| --- | --- | --- |
| Minimum supported ESP32-P4 revision | v3.1 | Firmware refuses to start on older chips. This board (v3.2) is fine. |
| Maximum supported ESP32-P4 revision | v3.99 | Fixed by Espressif, not meant to be changed. |
| "Select ESP32-P4 revisions <3.0" | off | Leave it off. Turning it on produces firmware for the incompatible older chips. |

Espressif calls boards with a v3.1-or-later chip **ESP32-P4X-Function-EV-Board**
and documents them in their own user guide (see
[1-the-board.md](01-the-board.md)).

## The flash layout

### The ESP32-P4 in general

The chip's built-in start-up code looks for the bootloader at **0x2000**, not
at 0x0. The first two 4 kB sectors are reserved for the chip's encryption key
manager. This is true for every ESP32-P4 revision in every version checked
(v5.3.6, v5.4.4, v5.5.7, v6.1.1). The ESP-IDF setting is called
`BOOTLOADER_OFFSET_IN_FLASH`; its help text says it "is determined by the ROM
bootloader" and "is not configurable".

With the partition table at ESP-IDF's default position of 0x8000, the space
for the bootloader is 0x8000 minus 0x2000, which is **24,576 bytes**.

### How large the bootloader is

| Build | Bootloader size | Fits in 24,576 bytes? |
| --- | --- | --- |
| This project, default bootloader settings | 23,104 to 23,232 bytes | Yes, but with under 1,500 bytes to spare |
| The board's original demo firmware | 33,088 bytes | No |

Switching on almost any extra bootloader feature (app rollback, secure boot,
flash encryption, more logging) makes it too large. Moving the partition table
to **0x10000** gives the bootloader 56 kB and removes the problem. The board's
original firmware uses the same position.

### This project's layout (16 MB flash)

| Address | Size | Content |
| --- | --- | --- |
| 0x00000000 | 8 kB | Kept empty (reserved for the key manager) |
| 0x00002000 | up to 56 kB | Bootloader |
| 0x00010000 | 4 kB | Partition table |
| 0x00011000 | 24 kB | `nvs`: storage for settings |
| 0x00017000 | 4 kB | `phy_init` |
| 0x00020000 | 7 MB | `factory`: the program (the self-test is 205,600 bytes) |
| 0x00720000 | 8.875 MB | `storage`: free space for files, in SPIFFS format |
| 0x01000000 | | End of the flash memory |

This is defined in `partitions.csv`, and it is used only when
`CONFIG_PARTITION_TABLE_OFFSET=0x10000` is set, as it is in `sdkconfig.defaults`.
If the table is moved, both settings must change together.

When flashing, ESP-IDF writes three pieces, at exactly these addresses:

```
0x2000   firmware/selftest/build/bootloader/bootloader.bin
0x10000  firmware/selftest/build/partition_table/partition-table.bin
0x20000  firmware/selftest/build/esp32_p4.bin
```

### The original firmware's layout

The same, except that `storage` was 8 MB (0x720000 to 0xF20000) and the last
896 kB of the flash were unused. Details are in
[5-backup-and-restore.md](05-backup-and-restore.md).

## The settings this project sets, and why

All of them are in `sdkconfig.defaults`. They are applied once, when the
`sdkconfig` file is created. To change settings later, edit `sdkconfig` or use
`idf.py menuconfig`; changing `sdkconfig.defaults` alone has no effect once
`sdkconfig` exists.

| Setting | Value | Why |
| --- | --- | --- |
| `CONFIG_ESPTOOLPY_FLASHSIZE_16MB` | on | ESP-IDF assumes 2 MB otherwise, and the program could not use the rest. |
| `CONFIG_SPI_FLASH_SUPPORT_BOYA_CHIP` | on | The board's flash chip is made by Boya. Without this, ESP-IDF prints a warning on every start and uses a generic driver. |
| `CONFIG_SPIRAM` | on | Use the 32 MB of extra RAM. |
| `CONFIG_SPIRAM_MODE_HEX` | on | The extra RAM is connected in the 16-bit ("hex") way on this board. |
| `CONFIG_SPIRAM_SPEED_200M` | on | It runs at 200 MHz. |
| `CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP` | on (`firmware/face`) | Prefer 32 MB PSRAM for dynamic lwIP/Wi-Fi buffers so expanded 32 KB TCP buffers (`CONFIG_LWIP_TCP_SND_BUF_DEFAULT=32768`, `CONFIG_LWIP_TCP_WND_DEFAULT=32768`, `CONFIG_LWIP_TCP_RECVMBOX_SIZE=32`, `CONFIG_LWIP_TCPIP_RECVMBOX_SIZE=64`, `CONFIG_LWIP_TCP_SACK_OUT=y`) preserve internal SRAM (`160 KB` free at boot, `108–118 KB` steady after lazy camera/audio init; verified on this board 2026-12-22). |
| `CONFIG_WIFI_RMT_CACHE_TX_BUFFER_NUM` | `0` (`firmware/face`) | **Critical ESP32-C6 co-processor constraint (verified 2026-12-22):** the onboard ESP32-C6 wireless slave has **no PSRAM**. When `CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y` is enabled on the ESP32-P4 host, ESP-Hosted's remote Wi-Fi cache TX buffer setting must stay explicitly at `0` so the host does not configure PSRAM-backed remote cache TX buffers on the PSRAM-less C6 slave. |
| `CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG` | on | Send the program's text output through the USB cable. ESP-IDF's default is a serial port on pins GPIO37 and GPIO38, which this board does not connect to a socket; the USB cable then only gets a copy of the output and no keyboard input at all. |
| `CONFIG_ESP_CONSOLE_SECONDARY_NONE` | on | No second console, which leaves GPIO37 and GPIO38 free. |
| `CONFIG_PARTITION_TABLE_CUSTOM` + filename | `partitions.csv` | Use this project's partition layout. |
| `CONFIG_PARTITION_TABLE_OFFSET` | 0x10000 | Give the bootloader room, as explained above. |

## Defaults worth knowing that were left as ESP-IDF chose them

Observed in the generated `sdkconfig` and in the start-up log:

| Aspect | ESP-IDF's default |
| --- | --- |
| Processor clock | 400 MHz |
| Flash access | DIO mode, 80 MHz (the board guide states 80 MHz is the maximum for this flash chip) |
| Second CPU core | In use (2 cores) |
| Compiler caching (ccache) | Off, because `ccache` is not installed; builds are slower by a few seconds to a minute |

## Messages that look like errors but are not

- During configuration, ESP-IDF prints lines beginning with `NOTE:` about
  "Deprecation notice: hex literal" and "defined with a warning". They come
  from Espressif's own configuration files and can be ignored.
- At start-up, the line `storage  Unknown data  01 82` in the partition list is
  normal: ESP-IDF has no name for the SPIFFS subtype in that table.

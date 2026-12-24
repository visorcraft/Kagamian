# 2. This computer: what is installed where, and how to use it

Last verified: 2026-12-21.

## In short

Everything needed to work with the board is installed and working. ESP-IDF
(the official development kit) is version **v6.1.1** and lives in
`$HOME/esp/esp-idf`. Its tools are in `$HOME/.espressif`.
The project is in `<repo-root>`.

There is **one recurring trap**: the serial port is only open to members of the
`uucp` group, and programs that were already running when that membership was
granted do not see it. The helper script `tools/esp-env.sh` deals with this
automatically, which is why every command in this documentation goes through it.

## The computer

| Property | Value |
| --- | --- |
| Model | Linux x86_64 workstation |
| Operating system | Arch-based Linux, 64-bit (`x86_64`) |
| Processors / memory | Multi-core `x86_64` workstation |
| User | `$USER` (non-root user) |
| Login shell | **fish**. Relevant for scripts: commands that start "the user's shell" start fish, whose quoting rules differ from bash. |
| Python | 3.14.10 (`python3`, with `venv` and `pip3`) |

Tools that were already present: `git` 2.56.1, `curl`, `wget`, `cmake`, `ninja`,
`make`, `flex`, `bison`, `uv`, `pixi`. Tools that were absent and were not
needed: `gperf`, `ccache`, `dfu-util`. (Espressif's install guide lists them;
the build worked without them, with compiler caching switched off.)

## Where things are

| What | Path | Size |
| --- | --- | --- |
| ESP-IDF v6.1.1 source code | `$HOME/esp/esp-idf` | 751 MB |
| Compiler and other tools | `$HOME/.espressif/tools` | 3.5 GB in total with the line below |
| Python packages for ESP-IDF | `$HOME/.espressif/python_env/idf6.1_py3.14_env` | |
| Emulator `esp-emu` 1.6.0 | `$HOME/.local/bin/esp-emu` (one file) | 20.8 MB |
| This project | `<repo-root>` | about 25 MB, mostly the backup |
| The board's serial port | `/dev/ttyACM0` | |

Tools inside `$HOME/.espressif/tools`:

| Tool | Version | Purpose |
| --- | --- | --- |
| `riscv32-esp-elf` | GCC 15.2.0 (`esp-15.2.0_20251204`) | The compiler |
| `riscv32-esp-elf-gdb` | | Debugger |
| `openocd-esp32` | | Debugger connection to the chip |
| `esp-rom-elfs` | | Symbols for the chip's built-in code, used by the debugger |
| `esp-clangd` | | Code analysis for editors |

ESP-IDF also brings its own `cmake` and `ninja` if the computer lacks them.

## How the ESP-IDF environment is switched on

ESP-IDF's commands (`idf.py`, `esptool`, `espefuse`, ...) are not on the normal
search path. They become available after "sourcing" a script:

```bash
. ~/esp/esp-idf/export.sh
```

This only lasts for that one terminal. It takes about two seconds and prints a
few lines of checks, ending in "Done! You can now compile ESP-IDF projects."

**For a person in a terminal**, the full sequence is:

```bash
newgrp uucp                          # only until the first logout or restart after 2026-12-21, see below
. ~/esp/esp-idf/export.sh
cd <repo-root>/firmware/selftest
idf.py -p /dev/ttyACM0 flash monitor
```

**For scripts and coding agents**, use the helper instead, which does both of
the first two steps on every run. It is called from the repository root and
takes the project folder as `-C`:

```bash
cd <repo-root>
tools/esp-env.sh idf.py -C firmware/selftest -p /dev/ttyACM0 flash
```

## The serial port permission problem, in full

**The situation.** Linux lets only members of the group `uucp` open serial
ports. On this computer `/dev/ttyACM0` is created as `root:uucp` with mode
`660`, and there is no special rule for Espressif devices.

**What was done.** On 2026-12-21 at 10:48 the user was added to the group:

```bash
sudo usermod -aG uucp $USER
```

**Why that alone was not enough.** A program receives its group memberships
once, when it starts, so already-running desktop sessions, terminals, and
background agents keep their old group list until you log out and back in or
reboot (especially if user-session lingering is enabled).

**The way around it, without logging out.** The standard command `newgrp`
starts a new shell that does have the group:

```bash
newgrp uucp          # in a terminal: gives this shell the group; leave it with `exit`
```

`newgrp` needs no password here because the membership is already recorded in
`/etc/group`. It always starts the *login shell*, which is fish on this
computer. The related command `sg` (run one command under a group) is **not
installed** here.

**Checking whether a shell has the group:**

```bash
id -nG | tr ' ' '\n' | grep -c uucp     # prints 1 if yes, 0 if no
test -w /dev/ttyACM0 && echo "port can be opened"
```

**Symptom if it is missing:** `Permission denied` when opening `/dev/ttyACM0`,
from esptool, `idf.py`, or any serial program.

## The helper script `tools/esp-env.sh`

`tools/esp-env.sh <command> [arguments...]` runs one command with the ESP-IDF
environment switched on and, if needed, with the `uucp` group.

Examples:

```bash
tools/esp-env.sh idf.py -C firmware/selftest build
tools/esp-env.sh idf.py -C firmware/selftest -p /dev/ttyACM0 flash
tools/esp-env.sh esptool --port /dev/ttyACM0 flash-id
tools/esp-env.sh espefuse --port /dev/ttyACM0 summary
tools/esp-env.sh ./tools/bin/serial-capture --seconds 15   # build once via `make -C tools`
```

How it works, so that it can be fixed if it breaks:

1. It builds a command text: source `export.sh` quietly (or stop with an error
   message), then run the requested command with its arguments.
2. If the current shell already has the `uucp` group, it runs that text with
   `bash -c` and is done. This is the normal case after the first restart.
3. Otherwise it runs `newgrp uucp` and hands the command text over in an
   environment variable (`RUN_CMD`), because a command text must not travel
   through fish unquoted. The new shell then runs `eval "$RUN_CMD"`.

Limitations: the command's standard input is closed, so anything interactive
(`idf.py monitor`, `idf.py menuconfig`) must be run in a real terminal as
shown above. The location of ESP-IDF can be overridden with the variable
`ESP_IDF_DIR`.

Two lessons from building it, recorded so they are not repeated:

- `bash -c "$VAR"` does **not** interpret the text in the variable as a command
  line. The text is split into words but `;`, `&&`, `>` and quotes inside it
  lose their meaning, so a chain of steps silently collapses into one command
  with odd arguments. Use `eval` or pass the arguments separately.
- A script that is written by a tool is usually **not executable**. Run it with
  `bash script.sh` or `chmod +x script.sh` first, or the system answers
  "Permission denied".

## How the installation was done, for setting up another computer

These are the two commands that installed everything on 2026-12-21 (they take
several minutes and download about 4 GB in total):

```bash
git clone -b v6.1.1 --depth 1 --recursive --shallow-submodules https://github.com/espressif/esp-idf.git ~/esp/esp-idf
cd ~/esp/esp-idf && ./install.sh esp32p4
```

`--depth 1` downloads only the newest state of version v6.1.1, without history.
`./install.sh esp32p4` downloads only the tools for this chip, not for every
chip Espressif makes.

The official step-by-step guide, including the list of system packages for
each Linux distribution, is at
<https://docs.espressif.com/projects/esp-idf/en/v6.1.1/esp32p4/get-started/>.

Switching to another ESP-IDF version later means fetching that version's tag
into the same folder and running the installer again. That was not needed or
tested here; the ESP-IDF guide "How to update ESP-IDF" in the link above
describes it. Keep in mind the version limits in
[3-esp-idf-for-this-chip.md](03-esp-idf-for-this-chip.md).

## Temporary files

Work files created during the session are in `/tmp/opencode/esp/` (build and
flash logs, a small temporary copy of esptool). They are not needed for
anything and disappear with the next restart.

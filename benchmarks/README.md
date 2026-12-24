# Kagamian Hardware Benchmark & Regression Suite

Repeatable pure-C11 hardware benchmark and regression suite
(`tools/bin/face-bench`, built from `tools/c/face_bench.c` via `make -C tools`)
for the **Kagamian** board, plus saved live baselines for before/after firmware
comparisons.

The same `tools/bin/face-bench` binary works seamlessly across **Milestone 18** and
**Milestones 19–28**: M19–28 endpoints (`/api/prompt`, `/api/widget`, `/api/display`,
`:83/ws/display`, `?pip=1`) are auto-detected at runtime and cleanly reported as
`"skipped": true` (`"endpoint not present on running firmware"`) on M18.

---

## Quick Start

```bash
# 0. Build the native C11 host tools (once)
make -C tools

# 1. Offline validation (synthetic JPEG/VCAF/WAV/VCSD/VCVA self-tests, thresholds, matrix)
./tools/bin/face-bench --dry-run

# 2. Full benchmark run (~75–95 s) saved to JSON + Markdown
./tools/bin/face-bench --host <board-ip> \
  --save benchmarks/run-latest.json \
  --markdown benchmarks/run-latest.md

# 3. Fast regression check (~35–50 s) compared against the saved M18 baseline
./tools/bin/face-bench --host <board-ip> \
  --compare benchmarks/baseline-m18.json --quick

# 4. Run a subset of suites (e.g. render + memory only)
./tools/bin/face-bench --host kagamian.local \
  --suites render,media --compare benchmarks/baseline-m18.json

# 5. Strict network gate (for wired Ethernet or clean RF lab)
./tools/bin/face-bench --host <board-ip> \
  --compare benchmarks/baseline-m18.json --strict-net
```

### CLI Options

| Flag | Default | Description |
| --- | --- | --- |
| `--host` | `kagamian.local` (`FACE_HOST`) | Target board hostname or IPv4 address |
| `--token` | `""` (`FACE_TOKEN`) | Optional Bearer access token when opt-in auth is enabled |
| `--suites` | `all` | Comma-separated subset of `net,render,camera,voice,agent,media,display` |
| `--quick` | off | Shorter iteration counts (`--voice-seconds 4`, 1 render sample/scene) |
| `--voice-seconds N` | `10` (full) / `4` (`--quick`) | Duration of `:82/ws/voice` bidirectional soak |
| `--save PATH` | — | Write sanitized JSON results (strips Wi-Fi SSID/passwords/tokens) |
| `--compare PATH` | — | Diff current run against saved baseline JSON; exits `1` on regression |
| `--strict-net` | off | Promote Wi-Fi latency regressions (`> 35%`, `+15 ms`) from `WARN` to `FAIL` |
| `--markdown PATH` | — | Write a Markdown summary (including the regression diff table if `--compare` is set) |
| `--dry-run` | off | Validate imports, codecs, thresholds & planned matrix without touching the board |

---

## Safety Guarantees

1. **Always silent during audio/voice benchmarks:** Before running any `voice`
   check, `face-bench` sets `volume=0, sound=false` via `POST /api/settings`,
   re-reads `GET /api/settings` to verify, and sends strictly zero-amplitude PCM
   frames for `POST /api/speak?async=1` and `:82/ws/voice`.
2. **Verified state restoration:** The board's original `volume`, `sound`,
   `brightness`, `timeout_s`, `pack`, `mood`, `profile`, `vision`, `mirror`,
   `hud_open`, and `sleeping` states are snapshotted at startup (requiring HTTP
   200 + `ok: true` with no silent default substitution) and restored inside a
   `finally:` block scoped to the selected suites (including on exceptions,
   `Ctrl-C`, or `SIGTERM`), draining any active PTT recording and stopping
   playback/media/overlays **before** restoring speaker volume. Critical
   restored settings are verified via final readback; any restoration failure
   sets `restore.ok = false` and exits non-zero.
3. **Zero credential leakage:** A recursive scrubber strips `ssid`, `password`,
   `token`, `api_key`, `secret`, and `authorization` keys from all saved reports.

---

## Benchmark Suites & Metrics

### 1. `net` — Transport Latency (`:5555`, `:80/ws`, `:80/api/*`)
- Persistent `TCP_NODELAY` TCP `:5555` connection: `ping` RTT (`30` full / `12` quick),
  `express` RTT (`15` / `6`), and `state` RTT (`15` / `6`) — reports `min`, `p50`, `p95`, `p99`, `mean`, `max` (ms).
- Persistent WebSocket `:80/ws`: `ping` RTT (`20` / `8`) + handshake latency.
- HTTP/1.1 keep-alive (`TCP_NODELAY`): `GET /api/info` (`20` / `8`) and `POST /api/cmd` (`20` / `8`).

### 2. `render` — On-Device Core-1 Rendering & Power States
- Measures steady-state `fps`, `shown`, `draw_us`, `max_draw_us`, `show_us`,
  `free_internal_kb`, and `free_psram_kb` across:
  - `neutral`, `thinking`, `love`, `starstruck`
  - `say_bubble` (active speech bubble with UTF-8 punctuation & emoji)
  - `hud_open` (Quick Controls overlay open)
  - `face_prompt` (auto-detected `POST /api/prompt` on M19–22; skipped on M18)
  - `face_widget` (auto-detected `POST /api/widget` on M19–22; skipped on M18)
  - `sleep` + wake latency (`sleeping == true`, asserts exact `fps == 0`, `draw_us == 0`, `show_us == 0`, measures `wake_ms`).
- **Transition-window filter:** Changing mood can trigger ~190 ms `build_background()`
  glow steps during the first ~1.5 s; the sampler waits out any 1 s stats window
  where `max_draw_us > 85,000 us` before collecting steady-state metrics.

### 3. `camera` — Shared Camera Hub (`:80`, `:81/stream`, Mirror, Vision)
- Cold `GET /api/snapshot` latency & JPEG bytes.
- `GET /api/screenshot` latency & JPEG bytes.
- `:81/stream` MJPEG (`5` full / `3` quick frames) sustained FPS + concurrent `:80` `GET /api/info` latency (`5` / `3` requests).
- Simultaneous **4-consumer hub test**: Mirror Mode + Vision + `:81/stream` MJPEG +
  warm `GET /api/snapshot` (verifies HTTP 200 / zero `409 Conflict`, top-left `CAM`
  privacy badge, and exact `psram_delta_kb` after `HUB_STOPPING` teardown completes).

### 4. `voice` — Audio, PTT & Full-Duplex `:82/ws/voice` (Muted `volume=0`)
- `GET /api/mic?ms=300` latency & WAV bytes.
- PTT `POST /api/mic/start` → 300 ms → `POST /api/mic/stop` latencies & WAV bytes.
- Muted `POST /api/speak?async=1` + `POST /api/speak/stop` barge-in latency.
- Bidirectional `:82/ws/voice` `VCVA` binary soak (`10 s` full / `4 s` quick):
  `down_frames`, `up_frames`, `up_fps`, `ref_frames`, deterministic `barge_in`
  (`barge_in_ack_ms`, `barge_in_flushed`, plus 5 stale-generation frames verifying
  `stale_dropped >= 5`), `underruns`, `overruns`, `disconnects`, and `psram_delta_kb`.

### 5. `agent` — Semantic Agent Runtime & Lease Arbitration
- Keep-alive `POST /api/agent` `activity` (`10` / `5`), priority preemption check
  (`priority=80` blocks `priority=40` with `applied: false, preempted_by: "bench-hi"`),
  atomic `perform` (`5` / `3`), `GET /api/agent` (`10` / `5`), and clean `agents clear`
  verifying `lease_count == 0` + `psram_delta_kb`.

### 6. `media` — Ephemeral Media, VCAF, PiP & Pack Hot-Swap
- In-memory synthetic baseline JPEG (`512×288`) upload + clear latency & `psram_delta_kb`.
- In-memory multi-frame `VCAF` (`8` / `4` frames, `320×192`) upload + clear latency & `psram_delta_kb`.
- PiP `POST /api/media?pip=1` (auto-detected on M19–22; skipped on M18).
- Non-persisted (`persist=0`) pack hot-swap (`cyberbot` → original pack) latencies & `psram_delta_kb`.

### 7. `display` — Inbound Display Stream (`:83/ws/display`, M22+)
- Auto-detected via `GET /api/display` (skipped cleanly on M18).
- Pushes `20` (`10` quick) `VCSD`-framed synthetic JPEGs in **fullscreen** mode and
  `20` (`10` quick) in **PiP** mode, verifying `config_ack`, `pong`, cumulative
  counter deltas (`delta_frames > 0`, `delta_dropped == 0`), device-processed
  FPS (`processed_fps = delta_frames / elapsed_s`), clean close, and `psram_delta_kb`.

### Global Memory Accounting
- Normalizes the persistent single-slot `face_text_sprite_t` PSRAM cache to a tiny
  fixed toast before `start_mem` and `end_mem` so `total_psram_delta_kb` isolates
  **true memory leaks** rather than cached bubble text length.

---

## Default Regression Thresholds (`--compare`)

| Category | Metric(s) | `WARN` | `FAIL` (Exit 1) |
| --- | --- | --- | --- |
| Suite Health | Any non-skipped suite `ok == false` | — | Always `FAIL` |
| PSRAM Leaks | Every `psram_delta_kb` (incl. `NEW` suites) & `total_psram_delta_kb` | leak `> 16 KB` (`delta < -16`) | leak `> 32 KB` (`delta < -32`) |
| Internal RAM Leaks | `memory.total_internal_delta_kb` | leak `> 48 KB` (`delta < -48`) | leak `> 96 KB` (`delta < -96`) |
| Render Compute | `render.<scene>.draw_us` | `> +20%` & `+1000 us` | `> +35%` & `+2000 us` |
| Render FPS | `render.<scene>.fps` | drop `> 10%` (`> 0.5 fps`), or `15–28%` vsync-cliff jitter when `draw_us` is flat | drop `> 15%` (`> 1.0 fps`) with `draw_us` regression, or drop `> 28%` |
| Sleep Power Gate | `render.sleep` | — | `fps != 0` or `draw_us != 0` or `show_us != 0` |
| Voice Integrity | `duplex.disconnects`, `duplex.stale_dropped` | — | `disconnects > 0` or `stale_dropped < 5` |
| Agent Arbitration | `agent.preemption_verified` | — | `false` |
| Wi-Fi Stream FPS | `camera.mjpeg.fps`, `voice.duplex.up_fps`, `display.*.fps` | drop `> 15%` (`> 1.0 fps`) | drop `> 45%` or below floor (`1.0`/`15.0`/`2.0` fps); `--strict-net`: `> 15%` |
| Network Latency (Default Wi-Fi) | `net.*.p50`, `agent.*.p50`, camera/voice/media latencies | `> +35%` & `+15 ms` floor | Severe `> +100%` & `+250 ms` (RPC) / `+1500 ms` (bulk) |
| Network Latency (`--strict-net`) | All over-the-air latencies | `> +20%` & `+10 ms` | `> +35%` & `+15 ms` floor |
| New M19–22 Endpoints | Skipped in baseline, active in current | — | Reported as `NEW` (`PASS`) |

> **Why default Wi-Fi vs `--strict-net`?**
> Over a shared 2.4 GHz Wi-Fi LAN (especially when host `wlan0` 802.11 power-save is
> active), normal RF air-time jitter produces ±100–300 ms spikes even to the router
> gateway. Default mode keeps **on-device** compute (`draw_us`, steady FPS),
> **PSRAM leaks**, and **protocol correctness** as strict hard failures while
> surfacing modest Wi-Fi latency bumps as `WARN` and catching severe firmware stalls
> as `FAIL`. Pass `--strict-net` over wired Ethernet or a quiet RF bench to turn
> every `+35% / +15 ms` latency delta into a hard failure.

---

## Interpreting `baseline-m18.json` vs Future Runs (M19–22+)

[`baseline-m18.json`](baseline-m18.json) was captured live on the ESP32-P4 board
running Milestone 18 (`git_rev: 8c500da`, `v0.1.0`, `ota_1`, pack `kosmo-bot`,
`boot_healthy: true`, `duration_s: 97.87 s`, Wi-Fi LAN `<board-ip>`):

| Area | Key M18 Baseline Metrics |
| --- | --- |
| **Global Memory** | PSRAM `25,290 → 25,290 KB` (**`+0 KB`**), Internal `170 → 171 KB` (`+1 KB`) |
| **`net`** | TCP `:5555` `ping` p50 **`11.04 ms`** (min `3.62 ms`), `express` p50 **`11.01 ms`**, `state` p50 **`10.35 ms`**, WS `:80/ws` `ping` p50 **`122.68 ms`**, HTTP `/api/info` p50 **`57.54 ms`**, `/api/cmd` p50 **`108.32 ms`** |
| **`render`** | `neutral` **`40.0 fps`** (`15,074 us`), `thinking` **`31.0 fps`** (`22,414 us`), `love` **`29.5 fps`** (`28,998 us`), `starstruck` **`30.0 fps`** (`27,140 us`), `say_bubble` **`30.5 fps`** (`23,556 us`), `hud_open` **`12.5 fps`** (`71,386 us`), `sleep` **`0 fps / 0 us`** + wake **`37.97 ms`** |
| **`camera`** | Cold snapshot `1,670.82 ms` (`84,313 B`), screenshot `1,283.68 ms` (`62,037 B`), MJPEG `:81/stream` **`2.26 fps`** (concurrent `/api/info` p50 `162.84 ms`, 0 errors), 4-consumer hub (Mirror + Vision + MJPEG + warm Snapshot `2,300.39 ms`, `CAM` badge `true`, **`+0 KB`** PSRAM delta) |
| **`voice` (muted)** | `GET /api/mic?ms=300` `26,504 B`, PTT start/stop `67,116 B`, muted `speak?async=1` + `stop`, `:82/ws/voice` 10 s duplex (`505` down / `370` up @ **`36.68 fps`**, `366` ref, `barge_in_ack` **`149.83 ms`**, **`stale_dropped: 5`**, **`0` disconnects**, **`+0 KB`** PSRAM delta) |
| **`agent`** | `activity` p50 `304.24 ms`, preemption verified (`bench-hi` preempts `bench-lo`), `perform` p50 `168.54 ms`, `GET /api/agent` p50 `121.34 ms`, clean `agents clear` (`+0 KB` PSRAM delta) |
| **`media`** | Ephemeral JPEG `5,517 B` (`392.02 ms`, `+0 KB`), 8-frame VCAF `41,509 B` (`376.88 ms`, `+0 KB`), non-persisted pack swap `cyberbot` ↔ `kosmo-bot` (`260.29 / 323.16 ms`, **`+0 KB`** PSRAM delta) |
| **M19–22 Auto-Skipped** | `render.face_prompt`, `render.face_widget`, `media.pip`, `display` (`"skipped": true`, `"endpoint not present on running firmware"`) |

When comparing an **M19–22** firmware run against `benchmarks/baseline-m18.json`:
- All existing M18 suites (`net`, `render` base scenes, `camera`, `voice`, `agent`, `media` JPEG/VCAF/pack swap, global PSRAM) are regression-checked directly against M18.
- Newly activated M19–22 metrics (`render.face_prompt`, `render.face_widget`, `media.pip`, `display`) appear cleanly as **`NEW`** (`PASS`) without breaking comparison.
- [`baseline.json`](baseline.json) holds the strict quiet-RF **M22 + Round-2 Codex-hardened** baseline (`git_rev: 705e146`, `ota_1`, `kosmo-bot`, `95.12 s`, **66 PASS / 1 WARN / 0 FAIL / 4 NEW** vs M18, **`+0 KB` PSRAM / `-1 KB` internal RAM**, `restore_ok: true`). Compare future builds against `benchmarks/baseline.json` (or `benchmarks/baseline-m18.json` for historical M18 deltas).
- [`m28-verification.json`](m28-verification.json) records the clean-rev full 7-suite **M23–M28 + Codex Round-1 & Round-2 hardened** (`git_rev: b460860`, `ota_1`, `kosmo-bot`, `88.35 s`, all 7 suites `ok: true`, `restore.ok: true`) hardware verification run against `baseline.json`:
  - **Zero on-device or memory regressions:** Global PSRAM **`25,262 → 25,262 KB (+0 KB)`** (`+0 KB` on every individual suite) and Internal RAM **`123 → 124 KB (+1 KB)`**; **6 of 7 suites 0 FAIL** (`PASS=62, WARN=9, FAIL=3` vs M22; `PASS=62, WARN=3, FAIL=2, NEW=4` vs M18):
    - **`net` 12/12 PASS:** `tcp_ping p50 8.62 ms` (`-37.8%`), `ws_ping p50 71.60 ms` (`-36.7%`), `http_info p50 29.58 ms` (`-54.9%`), `http_cmd p50 72.92 ms` (`-41.3%`).
    - **`render` 18/18 PASS (0 WARN, 0 FAIL):** faster compute on every scene — `neutral 57.0 fps / 13,247 us` (`-7.9%`), `thinking 30.5 fps / 19,379 us` (`-8.5%`), `love 30.5 fps / 26,830 us` (`-6.8%`), `starstruck 31.0 fps / 24,362 us` (`-7.9%`), `say_bubble 31.0 fps / 21,466 us` (`-7.0%`), `hud_open 12.5 fps / 71,887 us` (`-2.5%`), `face_prompt 12.5 fps / 69,526 us` (`-2.8%`), `face_widget 19.5 fps / 39,604 us` (`-1.4%`), `sleep 0 fps / wake 18.59 ms`.
    - **`camera` / `voice` / `media` / `display` all 0 FAIL:** `camera.mjpeg 2.36 fps` (`+1.3%`), `warm_snapshot 840.51 ms` (`-70.2%`), `voice.barge_in_ack 25.73 ms` (`stale_dropped: 5`, `disconnects: 0`), `media.pack_swap 353.88 ms` (`pip.ok: True`), `display.fullscreen 9.59 fps` (`+6.3%`) & `display.pip 8.67 fps` (`20/20` frames, `0` dropped).
  - **Why `baseline.json` remains pinned at strict M22:** During `m28-verification.json`, only `agent` (`387–467 ms`, `preempt: True`, `+0 KB` PSRAM) saw a brief 2.4 GHz channel-1 Wi-Fi burst (3 RPC latency fails). Companion clean-rev runs on the exact same `b460860` binary passed `agent` with `0` FAIL (`activity 112.13 ms`, `perform 77.26 ms`), while reaching `render.neutral 59.0 fps / 13,016 us` (`-9.5%`), `camera.mjpeg 7.94 fps`, `voice.duplex 47.93 fps`, and `display.pip 10.43 fps` (`+5.5%`), confirming zero firmware regression across all 74 metrics. Keeping `baseline.json` at the quiet-RF M22 run avoids weakening regression thresholds.
- **Post-v1.0.1 8-optimization pass verification (`e81c042`, `ota_1`, `kosmo-bot`, full 7-suite run, `2026-12-22`):** All 7 suites `ok: true`, `restore_ok: true`, **`+0 KB` global PSRAM delta** (`25,258 → 25,258 KB`, `+0 KB` on every individual suite), `118 → 109 KB` internal RAM on first run after lazy init (`108 → 108 KB`, `+0 KB` steady on follow-up), and **0 on-device compute or memory regressions**:
  - **Every single Core-1 render scene improved (`17/17` PASS):** `neutral` **`59.5 fps` / `11,409 us`** (`-20.7%`), `thinking` **`60.5 fps` / `12,725 us`** (`+95.2%` fps / `-39.9%` us), `love` **`37.5 fps` / `15,709 us`** (`+27.1%` / `-45.4%`), `starstruck` **`35.5 fps` / `15,862 us`** (`+18.3%` / `-40.0%`), `say_bubble` **`31.0 fps` / `17,531 us`** (`-24.0%` us), `hud_open` **`18.0 fps` / `48,959 us`** (`+44.0%` / `-33.6%`), `face_prompt` **`24.0 fps` / `34,334 us`** (`+92.0%` / `-52.0%`), `face_widget` **`30.5 fps` / `27,011 us`** (`+48.8%` / `-32.7%`).
  - **Camera Hub PPA SRM (`640×360` MJPEG, full `1288×728` Snapshot) & EventGroups:** `camera.mjpeg.fps` **`6.78 fps`** (`+191.0%`, `13,551 B` avg vs `97,389 B`), `warm_snapshot_ms` **`1,457.5 ms`** (`-48.4%`), 4-consumer peak free PSRAM **`18,153 KB`** (`+1,069 KB` headroom vs `17,084 KB`).
  - **Transport & media highlights:** `net.ws_ping.p50` **`60.59 ms`** (`-46.4%`), `media.vcaf.upload_ms` **`131.57 ms`** (`-59.5%`), `voice.ptt_stop_ms` **`2,449.4 ms`** (`-25.0%`), `voice.duplex.disconnects: 0`, `stale_dropped: 5`, `display` `20/20` fs & `20/20` PiP (`0` dropped). Active host `wlan0` 802.11 power-save on congested 2.4 GHz channel 1 (`306.4 ms` avg / `528 ms` max RTT to the LAN gateway itself) accounted for the 12 over-the-air Wi-Fi latency/throughput `FAIL`s; `baseline.json` remains pinned at the strict quiet-RF M22 run.

> **Historical naming note:** Pre-rebrand JSON captures in this folder (`baseline-m18.json`, `baseline.json`, and `m28-verification.json`) retain their originally recorded `"pack": "astro-bot"` value from before the project was rebranded to **Kagamian** and the preset was renamed to **Kosmo Bot** (`kosmo-bot`).

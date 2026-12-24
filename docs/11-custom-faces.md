# Custom Face Packs, Themes & Animations Guide

The Kagamian firmware supports **generalized multi-style face packs**
defined in a single JSON file (up to **48 KB**). You can switch between the
seven built-in presets in [`presets/`](../presets/)
or let an AI agent invent a brand-new face — complete with its own silhouette,
eye/mouth/brow style, color palette, background effect, custom expressions,
and multi-step keyframe animations — and hot-load it onto the board live.

## How Persistence Works (Power-Safe Dual-Slot A/B SPIFFS)

To survive power loss or interrupted writes without ever corrupting the stored
face, the board keeps **two alternating pack slots** in its internal SPIFFS
`storage` partition (`/storage/pack_a.json` and `/storage/pack_b.json`) plus a
redundant active-slot pointer (`/storage/pack_active` with `.bak` backup):

- Uploading a pack with `persist=1` (the default) **validates** the JSON with
  `face_pack_parse_json()` first, writes to the inactive slot (`a` or `b`),
  atomically flips `/storage/pack_active` under a dedicated mutex, and persists
  across reboots (booting straight into your custom face with zero flash of the
  default smiley).
- On boot, if the active slot fails to parse, `pack_storage` automatically
  falls back to the alternate slot; legacy `/storage/active_pack.json` files
  are read seamlessly for backward-compatible upgrades.
- Uploading with `persist=0` (`--no-persist`) hot-swaps in RAM only and reverts
  on the next reboot.
- Resetting (`POST /api/pack/reset`, `./tools/bin/face-ctl pack reset`, or
  console `pack reset`) erases the stored pack slots and active pointer and
  immediately reverts to the built-in **Classic Smiley**.
- Built-in classic defaults and 8 universal animations (`celebrate`, `gasp`,
  `nod`, `shake`, `wink`, `jam`, `scan`, `sleepy_nod`) are always available as
  the base layer — a pack only needs to specify the fields it wants to override.

## UTF-8, Inline Icons & Anti-Aliased Typography

Both the pack loader (`face_pack`) and on-screen text engine (`face_text`, used
by speech bubbles, prompt cards, widgets, and display-stream captions) support
rich UTF-8 text:

- **Full `\uXXXX` + UTF-16 surrogate pair decoding:** JSON string fields in
  packs, `face_proto` commands, and `:83/ws/display` captions decode `\uXXXX`
  escapes (including surrogate pairs such as `\uD83D\uDE80` → `🚀`) into UTF-8,
  and all truncation is UTF-8 codepoint-boundary-safe (never splits a
  multi-byte character).
- **23 UTF-8 smart punctuation glyphs (`8×16`):** `°`, `·`, `×`, `–`, `—`,
  `‘`, `’`, `“`, `”`, `•`, `…`, `←`, `↑`, `→`, `↓`, `★`, `☆`, `♥`, `✓`, `✔`,
  `✗`, `✘`, and non-breaking space.
- **18 inline `16×16` multi-color bitmap icons:** `😀`, `😊`, `🔥`, `🚀`, `✅`,
  `❌`, `⚠️`, `💡`, `🎉`, `❤️`, `⭐`, `👍`, `🤔`, `👀`, `🎤`, `📷`, `⚡`, `🤖`.
- **Corner-rounded AA at `scale >= 2`:** scaled text in bubbles, prompt cards,
  and widget titles applies diagonal corner rounding for smooth, legible edges
  on the `1024 × 600` panel.

## Built-In Presets

| Preset ID | File | Head | Eyes | Mouth | Brows | Background | Highlights |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `classic` | `presets/classic.json` | `circle` | `round` | `classic` | `classic` | `gradient` | Original warm golden smiley |
| `cyberbot` | `presets/cyberbot.json` | `robot` | `led` | `wave` | `none` | `grid` | Glowing cyan visor robot, antenna, `overclock`/`standby`/`alert`, `boot`/`glitch` |
| `mochi-cat` | `presets/mochi-cat.json` | `cat` | `cat` | `cat` | `none` | `gradient` | Pink inner ears, whiskers, nose, `:3` smile, `purr`/`pounce`/`boop`, `purr_loop`/`zoomies` |
| `retro-crt` | `presets/retro-crt.json` | `none` | `pixel` | `pixel` | `none` | `scanlines` | Phosphor-green floating CRT face, `compile`/`hacker`/`panic`, `boot_seq`/`build_fail` |
| `kosmo-bot` | `presets/kosmo-bot.json` | `robot` | `anime` | `minimal` | `thick` | `stars` | Ceramic-white space bot, starfield, anime sparkles, `orbit`/`launch`, `liftoff` |
| `slime-spirit` | `presets/slime-spirit.json` | `blob` | `anime` | `minimal` | `none` | `stars` | Glossy mint jelly spirit, `boing`/`melt`, `bounce`/`shimmy` |
| `neon-fox` | `presets/neon-fox.json` | `cat` | `cat` | `cat` | `none` | `grid` | Synthwave orange fox, cyan eyes, pink inner ears, `smirk`/`prowl`, `pounce` |

## Complete JSON Schema

### Top-Level Fields

| Field | Type | Default | Description |
| --- | --- | --- | --- |
| `version` | integer | `1` | Schema version (use `1`). |
| `id` | string (≤31 chars) | `"classic"` | Short slug identifier. |
| `name` | string (≤47 chars) | `"Classic Smiley"` | Display name. |
| `author` | string (≤31 chars) | `"kagamian"` | Author or agent name. |
| `description` | string (≤95 chars) | — | Short one-line description. |
| `default_mood` | string | `"neutral"` | Baseline mood (built-in, alias, or custom expression name). |
| `theme` | object | classic defaults | Visual style, colors, geometry, and accents. |
| `expressions` | object | `{}` | Up to **24** custom or overridden expressions keyed by name. |
| `animations` | object | 8 built-ins | Up to **16** animations keyed by name (overrides matching names). |

### `theme` Object

#### Style Enums

| Key | Allowed Values |
| --- | --- |
| `head_shape` | `"circle"`, `"squircle"`, `"cat"`, `"robot"`, `"blob"`, `"none"` |
| `eye_style` | `"round"`, `"led"`, `"anime"`, `"pixel"`, `"cat"` |
| `mouth_style` | `"classic"`, `"cat"`, `"wave"`, `"pixel"`, `"minimal"` |
| `brow_style` | `"classic"`, `"thick"`, `"none"` |
| `bg_fx` | `"gradient"`, `"scanlines"`, `"grid"`, `"stars"` |

#### Colors (`"#RRGGBB"`, `"0xRRGGBB"`, or 24-bit integer)

- Background: `bg_top`, `bg_bottom`, `glow_color`
- Head & features: `face_color`, `rim_color`, `feature_color`, `highlight_color`, `accent_color`
- Details: `blush_color`, `mouth_fill_color`, `tongue_color`
- Marks & eye symbols: `mark_blue_color`, `mark_red_color`, `heart_color`, `heart_edge_color`, `star_color`, `star_edge_color`
- Speech bubbles / banners / toasts: `bubble_bg`, `bubble_border`, `bubble_fg`

#### Geometry (face-radius units, clamped automatically)

| Key | Default | Range | Notes |
| --- | --- | --- | --- |
| `head_scale` | `1.0` | `0.65 .. 1.15` | Use `0.88–0.94` for `cat`/`robot` so ears/antenna never clip on 1024×600. |
| `eye_spacing` | `0.36` | `0.22 .. 0.52` | Horizontal distance from center to each eye. |
| `eye_y` | `-0.20` | `-0.45 .. 0.05` | Negative is up. |
| `eye_radius` | `0.135` | `0.07 .. 0.22` | Base eye size. |
| `brow_y` | `-0.445` | `-0.68 .. -0.20` | Base eyebrow height. |
| `mouth_y` | `0.40` | `0.10 .. 0.60` | Vertical mouth center. |
| `mouth_width` | `0.25` | `0.12 .. 0.40` | Base half-width of the mouth. |
| `blush_x` | `0.56` | `0.25 .. 0.78` | Horizontal cheek blush distance. |
| `blush_y` | `0.16` | `-0.10 .. 0.42` | Vertical cheek blush position. |

#### Boolean Feature Flags (`true` / `false`)

- `show_antenna`: glowing beacon antenna on `head_shape: "robot"`
- `show_whiskers`: subtle cheek whiskers on `head_shape: "cat"`
- `show_ear_inner`: filled inner-ear triangles on `head_shape: "cat"`
- `show_nose`: tiny rounded triangular nose on `head_shape: "cat"`
- `feature_glow`: soft glowing halo behind `led`/`pixel` eyes and `wave`/`pixel`/`minimal` mouths

### `expressions` Object (up to 24 entries)

Each entry can inherit from any built-in expression (or an earlier custom
expression in the same pack) via `base` (alias `inherit`), tune timing with
`settle_ms` (`20..3000`) and `spring` (`0..1`), and override any subset of the
20 face parameters inside `params` (alias `set`).

#### All 20 Face Parameters

| Parameter | Range | Description |
| --- | --- | --- |
| `eye_open_l`, `eye_open_r` | `0 .. 1` | Eye openness (`0` closed, `1` wide open). |
| `eye_squint` | `0 .. 1` | Happy crescent squint (`0` open, `1` closed smile arc). |
| `look_x`, `look_y` | `-1 .. 1` | Gaze direction. |
| `eye_scale` | `0.5 .. 1.5` | Relative eye size multiplier. |
| `brow_lift_l`, `brow_lift_r` | `-1 .. 1` | Brow height (`-1` low, `1` raised). |
| `brow_tilt_l`, `brow_tilt_r` | `-1 .. 1` | Brow angle (`-1` angry, `1` worried). |
| `mouth_smile` | `-1 .. 1` | `-1` strong frown, `1` broad smile. |
| `mouth_open` | `0 .. 1` | Mouth openness. |
| `mouth_wide` | `-1 .. 1` | Narrow (`-1`) to wide (`1`). |
| `blush` | `0 .. 1` | Cheek blush opacity. |
| `offset_x`, `offset_y` | `-0.25 .. 0.25` | Whole-head shift in face-radius units. |
| `tilt` | `-1 .. 1` | Whole-head rotation (`FACE_TILT`, live in renderer since Milestone 11). |
| `mark` | string or `0..7` | `"none"`, `"sweat"`, `"anger"`, `"question"`, `"zzz"`, `"tear"`, `"hearts"`, `"stars"`. |
| `mark_alpha` | `0 .. 1` | Mark opacity (`> 0.5` activates heart/star eyes). |
| `glow` | `0 .. 1` | Background radial glow strength. |

Aliases accepted everywhere: `squint` → `eye_squint`, `smile` → `mouth_smile`.

Built-in expression names (always available):
`neutral`, `happy`, `joy`, `surprised`, `thinking`, `curious`, `confused`,
`sad`, `crying`, `angry`, `sleepy`, `love`, `mischievous`, `unamused`,
`starstruck` (plus aliases `excited`, `annoyed`, `shy`, `proud`, `worried`,
`wink`, `shocked`, `bored`).

### `animations` Object (up to 16 entries, up to 12 steps each)

An animation can be either an array of step objects (`default_loops = 1`) or an
object `{ "loops": N, "steps": [...] }` (`0` = loop forever).

Each step supports:

| Key | Type | Default | Description |
| --- | --- | --- | --- |
| `expr` (or `face`) | string | `"neutral"` | Expression name (built-in, alias, or custom). |
| `hold_ms` (or `ms`) | integer | `350` | Duration of the step (`40 .. 15000`). |
| `settle_ms` | number | `240` | Transition time when inline `params` are used. |
| `spring` | number | `0.0` | Spring overshoot when inline `params` are used. |
| `intensity` | number | `1.0` | Blend against baseline mood (`0..1`). |
| `look` | `[x, y]` | — | Eye gaze target (`-1..1`). |
| `talk` | number | — | Mouth talk animation level (`0..1`). |
| `blink` | bool | `false` | Trigger a blink when entering the step. |
| `params` (or `set`) | object | — | Optional per-step pose overrides on top of `expr`. |

> **Tip:** Reference valid expression names in `expr` (not animation names).

## Copy-Paste Starter Template

```json
{
  "version": 1,
  "id": "neon-fox",
  "name": "Neon Fox",
  "author": "ai-agent",
  "description": "Sleek synthwave fox spirit glowing over a retro grid.",
  "default_mood": "curious",
  "theme": {
    "bg_top": "#120424",
    "bg_bottom": "#2B0B3F",
    "glow_color": "#FF5E7E",
    "bg_fx": "grid",
    "head_shape": "cat",
    "face_color": "#FF7A2F",
    "rim_color": "#B83B14",
    "feature_color": "#1E0A2E",
    "highlight_color": "#FFF7ED",
    "blush_color": "#FF66C4",
    "mouth_fill_color": "#4C102B",
    "tongue_color": "#FB7185",
    "accent_color": "#22D3EE",
    "bubble_bg": "#1A0830",
    "bubble_border": "#FF5E7E",
    "bubble_fg": "#FFF1F2",
    "eye_style": "cat",
    "mouth_style": "cat",
    "brow_style": "none",
    "head_scale": 0.90,
    "eye_y": -0.08,
    "mouth_y": 0.30,
    "show_ear_inner": true,
    "show_whiskers": true,
    "show_nose": true
  },
  "expressions": {
    "smirk": {
      "base": "mischievous",
      "settle_ms": 240,
      "params": { "eye_open_l": 0.65, "eye_open_r": 0.9, "mouth_smile": 0.85, "glow": 0.7 }
    }
  },
  "animations": {
    "pounce": [
      { "expr": "curious", "hold_ms": 260, "look": [-0.5, 0.2] },
      { "expr": "smirk", "hold_ms": 380, "params": { "offset_y": -0.06 } },
      { "expr": "joy", "hold_ms": 480, "blink": true }
    ]
  }
}
```

## Design Tips

- **Keep strong contrast** between `face_color` and `feature_color` (and use
  `feature_glow: true` on dark `face_color` or `head_shape: "none"` themes).
- **Avoid clipping on 1024×600:** the screen half-height is `1.11` face-radius
  units, so keep `head_scale` around `0.88–0.94` for `cat` and `robot` heads.
- **Test offline on your laptop first** if editing the renderer, or upload
  with `--no-persist` while iterating.

## Commands & APIs

### CLI (`tools/bin/face-ctl`, built via `make -C tools`)

```bash
./tools/bin/face-ctl preset list
./tools/bin/face-ctl preset load cyberbot
./tools/bin/face-ctl preset load mochi-cat --no-persist
./tools/bin/face-ctl pack info
./tools/bin/face-ctl pack load my-face.json
./tools/bin/face-ctl pack reset
./tools/bin/face-ctl anims
./tools/bin/face-ctl animate boot --loops 1
./tools/bin/face-ctl stop-anim
```

### HTTP Endpoints (`http://kagamian.local`)

- `GET /api/pack` — active pack summary + dual-slot A/B SPIFFS storage status
- `POST /api/pack?persist=1` (or `?persist=0`) — upload & validate raw pack JSON (≤48 KB)
- `POST /api/pack/reset` — erase stored pack slots and revert to `classic`

### TCP (`:5555`) / WebSocket (`/ws`) JSON Commands

- `{"cmd":"animate","face":"celebrate","loops":1}` (`loops: 0` = forever)
- `{"cmd":"stop_anim"}`
- `{"cmd":"animations"}`
- `{"cmd":"pack"}` / `{"cmd":"pack","action":"reset"}`
- `{"cmd":"faces"}` — returns built-ins plus any custom expressions in the active pack

### USB Serial Console

- `pack` / `pack reset`
- `anims` / `animate NAME [LOOPS]` / `stopanim`
- One-word custom expression shortcuts (e.g., `purr`, `overclock`, `boing`)

### MCP Tools (`tools/bin/face-mcp` v1.4.0, 43 tools total)

- `face_list_presets` — list all presets and active pack status
- `face_load_preset` — switch preset (`persist` default `true`)
- `face_load_custom_pack` — upload an AI-authored pack JSON object directly
- `face_animate` — `play`, `stop`, or `list` animations
- `face_express` / `face_mood` / `face_say` / `face_show_media` — now accept any
  custom expression name defined by the active pack

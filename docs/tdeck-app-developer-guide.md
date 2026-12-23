# T-Deck App Developer Guide

This guide explains how to build local LimitlezzOS apps. There are two kinds:

- **API 0.2: programs in Lua**, with drawing, touch, keys and storage. Start
  here: [Lua Apps (API 0.2)](#lua-apps-api-02).
- **SDK 0.1: a page of text with up to two actions**, no code. The rest of this
  guide describes it. These packages keep working.

To offer an app in the App Store, see
[`tdeck-network-app-catalog.md`](tdeck-network-app-catalog.md). Background tasks and mesh send/receive APIs are still roadmap work.

For the lower-level manifest reference, see
[`docs/tdeck-local-app-manifest.md`](tdeck-local-app-manifest.md).

## Lua Apps (API 0.2)

A package is a folder with `manifest.json` and one Lua 5.4 source file. No
compiler or other tools are needed.

```json
{"id":"hello.dot","name":"Hello Dot","version":"1.0.0","entry":"main.lua",
 "api_version":"0.2","permissions":["display","input"],"icon":"game","color":"cyan"}
```

```lua
local x, y = 160, 100

function on_touch(kind, tx, ty) x, y = tx, ty end

function on_key(k)
  if k == "left" then x = x - 8 elseif k == "right" then x = x + 8 end
end

function on_frame(dt)
  gfx.clear(0x101418)
  gfx.text(8, 6, "Move the dot", 0xFFFFFF, 16)
  gfx.circle(x, y, 10, 0x4C8DF0)
end
```

### Callbacks

All are optional global functions. An app without `on_frame` still gets input.

| Function | Called |
| --- | --- |
| `on_start()` | once, after the file has run |
| `on_frame(dt)` | every frame; `dt` = milliseconds since the last one |
| `on_key(k)` | `"up" "down" "left" "right" "ok" "back"` or one typed character. Return `true` for `"back"` to keep the app open. Needs `input` |
| `on_touch(kind, x, y)` | `"down"`, `"move"`, `"up"`. Needs `input` |

### Functions

| Function | Needs | |
| --- | --- | --- |
| `gfx.W`, `gfx.H` | | 320, 216: the area below the OS bar |
| `gfx.clear([color])` | | colors are numbers: `0xRRGGBB` |
| `gfx.rect(x, y, w, h, color)`, `gfx.frame(...)` | | filled, outline |
| `gfx.round(x, y, w, h, radius, color)` | | filled, round corners |
| `gfx.circle(x, y, r, color)`, `gfx.line(x0, y0, x1, y1, color)` | | |
| `gfx.text(x, y, text, color [, size])` | | sizes 10, 12, 14, 16, 20, 40; returns the width |
| `gfx.text_width(text [, size])` | | returns width, height |
| `gfx.clip([x, y, w, h])` | | draw only inside; without arguments: everywhere |
| `gfx.rgb(r, g, b)` | | a color from 0-255 values |
| `gfx.sprite(rows, palette)` | | from text rows, one character per pixel |
| `gfx.image("file.bmp")` | | 24 or 32 bit, uncompressed; pure magenta is see-through |
| `gfx.draw(sprite, x, y [, scale])`, `sprite:size()` | | scale 1-16 |
| `app.exit()`, `app.fps(n)`, `app.api` | | 1-60 frames per second, 30 at the start |
| `app.read("file")` | | a file from the package, as text |
| `storage.get(key [, default])`, `storage.set(key, value)` | `storage` | text, numbers, booleans; `nil` deletes |
| `sys.ms()` | | milliseconds, for measuring |
| `sys.time()`, `sys.date()` | `system_time` | seconds since 1970; a table with `year month day hour min sec wday` (Sunday = 1). `nil` until the clock is set |
| `sys.battery()` | `battery` | percent or `nil`, and whether it charges |
| `print(...)` | | to the debug log |

From standard Lua: `string`, `table`, `math`, `utf8`, `coroutine` and the basic
functions. Not available: `load`, `require`, `dofile`, `io`, `os`, `debug`,
`collectgarbage`, `string.dump`, `__gc`.

A function whose permission is missing raises an error that names the permission.
`mesh_read`, `mesh_send`, `notifications` and `network_wifi` have no functions yet.

### When the SD card fails

`storage.get` gives you the default only when nothing was saved under that key. If the
card cannot be read, it raises an error, because a saved value is not known then.
`storage.set` raises one when the value was not saved. It also does so when the old
value cannot be read: what is there is never replaced unseen. `app.read` and
`gfx.image` say whether a file is missing or cannot be read.

An error ends the app. Catch it if the app can go on without the value:

```lua
local ok, best = pcall(storage.get, "best", 0)
if not ok then best = nil end             -- not known: show "?"

local saved = pcall(storage.set, "best", score)
if not saved then print("not saved") end  -- tell the player
```

Do not go on as if nothing had been saved. The card may work again a second later, and
a lower score would then replace the best one. Read the value again before you save;
`keep_best()` in `brick-out` shows how.

### Limits

1 MB of memory, 96 KB program file, 5 seconds to start, 2 seconds per frame, 64 KB
of storage with 64 keys and four writes per second. An app that breaks a limit or
has an error is closed with a message; the device goes on. An app does not start
while another app is being installed or when internal memory is low.

### Tips

- Draw only what changed. The canvas keeps its contents between frames, and small
  changes are shown much faster than a full screen.
- Text longer than 200 characters is never read as a number.
- Use `//` for whole-number division; `/` always gives a decimal number.
- Move things by `dt`, not by a fixed step per frame.
- Save when something is finished, not every frame.

### Testing

Look at the samples `pocket-calc` and `brick-out` in `examples/local-apps/`. Then:

```sh
python3 scripts/validate_local_app_samples.py
pio run -e native
.pio/build/native/program --apptest     # the runtime and both samples, no window
```

To try your own app in the simulator, put its folder into `<sim-data-dir>/apps/`.
Error messages show file and line. How it works inside:
[`tdeck-app-runtime.md`](tdeck-app-runtime.md).

## Current App Model (SDK 0.1)

SDK 0.1 apps are packages on the SD card or appfs, copied by hand or installed by
the App Store. Accepted packages
appear in Home and App Store, then launch into a safe foreground shell.

Current guarantees:

- apps are foreground-only
- manifests and entry files are bounded before launch
- permissions are parsed fail-closed
- storage is scoped to the app package
- app data has an early 64 KB quota
- entry text can display bounded status/body content
- up to two foreground actions can update the session
- the only write effect is a scoped `counter:<key>` file
- `{time}` and `{battery}` are read-only tokens gated by permissions

Not part of SDK 0.1:

- script execution (use API 0.2)
- background tasks
- mesh send/receive APIs
- notifications API behavior
- raw hardware, radio, filesystem, or kernel access

## Package Locations

On T-Deck hardware, place packages in one of:

```text
/sd/limitlezz/apps/<app-id>/
/sd/apps/<app-id>/
/appfs/apps/<app-id>/
```

In the native simulator, packages are discovered from:

```text
<sim-data-dir>/apps/<app-id>/
<sim-data-dir>/appfs/apps/<app-id>/
```

Each package must contain:

```text
manifest.json
<entry file named by manifest.json>
data/              optional; prepared automatically for storage apps
assets/            optional; reserved for later richer runtimes
```

## Minimal App

Create a package directory:

```text
weather.mesh/
  manifest.json
  main.lua
```

`manifest.json`:

```json
{
  "id": "weather.mesh",
  "name": "Weather Mesh",
  "version": "0.1.0",
  "author": "Limitless",
  "summary": "Local weather dashboard",
  "entry": "main.lua",
  "api_version": "0.1",
  "permissions": ["display", "input", "storage", "system_time", "battery"],
  "icon": "weather",
  "hue": 48
}
```

`main.lua`:

```lua
-- title: Weather Mesh
-- status: Updated at {time}
-- body: Battery {battery}. Forecast refreshed {count} times.
-- action: Refresh | Refreshed #{count} | Local forecast refreshed {count} times at {time}. | counter:refreshes
```

The entry file is read as metadata today. The Lua-looking comment style is only
a convenient format; the firmware does not execute Lua code in SDK 0.1.

## Manifest Fields

Required fields:

- `id`: safe package id of `a-z`, `0-9`, `_`, `-` and `.`; no capital letters,
  no `.tmp` at the end
- `name`: display name
- `entry`: relative path to the package entry file

Optional fields:

- `version`: shown in app detail, defaults to `0.0.0`
- `author`: shown in app detail, defaults to `local`
- `summary` or `description`: short display text
- `api_version`: compatibility gate, defaults to `0.1`; `0.2` means the entry is a Lua program
- `permissions`: supported permission names, defaults to `display` and `input`
- `icon`: token such as `calculate`, `note`, `weather`, `map`, `game`,
  `terminal`, `folder`, or `description`
- `hue`: tile color hint; unsupported values fall back to neutral styling
- `color`: tile color from the palette below; overrides `hue`
- `glyph`: alias of `icon`

Unsupported SDK versions and unknown permissions reject the package before it
appears on Home.

## Tile Palette

Tiles are generated from `color` + `glyph`: the color name selects the tile
gradient, and the glyph token selects the icon drawn on it.

| Color    | Use                        |
| -------- | -------------------------- |
| `teal`   | Meshtastic features only   |
| `amber`  | MeshCore features only     |
| `cyan`   | general apps               |
| `blue`   | general apps               |
| `purple` | general apps               |
| `violet` | general apps               |
| `pink`   | general apps               |
| `red`    | general apps               |
| `orange` | general apps               |
| `green`  | general apps               |
| `slate`  | neutral/system tools       |
| `glass`  | neutral/system tools       |

Glyph tokens supported by `lz_app_icon_glyph()`: `description`, `calculate`,
`calculator`, `note`, `notes`, `satellite`, `aprs`, `thermostat`, `weather`,
`dns`, `bbs`, `graphic_eq`, `scope`, `gamepad`, `game`, `map`, `maps`,
`terminal`, `folder`, `store`, `storefront`, `chat`, `message`, `wifi`,
`location`, `gps`, `sensors`, `route`, `monitoring`, `chart`, `star`, `key`,
`schedule`, `clock`, `public`, `globe`, `bolt`, `power`, `campaign`.

Minimal example manifest:

```json
{"id":"weather.mesh","name":"Weather Mesh","entry":"main.lua","color":"orange","glyph":"weather"}
```

## Permissions

Supported permission names:

- `display`: required to show foreground content
- `input`: required for app-provided actions
- `storage`: prepares scoped `data/` and enables counter actions
- `mesh_read`: reserved for future mesh read APIs
- `mesh_send`: reserved for future mesh send APIs
- `system_time`: enables `{time}` token expansion
- `battery`: enables `{battery}` token expansion
- `notifications`: reserved for future notification APIs
- `network_wifi`: reserved for future Wi-Fi/network APIs

Permission rules:

- An app that declares actions without `input` is launch-blocked.
- A counter action without `storage` is launch-blocked.
- `{time}` without `system_time` is launch-blocked.
- `{battery}` without `battery` is launch-blocked.
- Unknown permissions are rejected at scan time.

Declare only the namespaces the app needs. In API 0.2, calling a function without
its permission is an error that names the permission.

## Entry Metadata

The SDK 0.1 foreground shell reads these entry lines:

```text
title: <short title>
status: <short status>
body: <main body text>
text: <fallback body text>
action: <label> | <status after press> | <body after press> | <optional effect>
```

Lua-comment style is accepted:

```lua
-- body: Local dashboard
```

Rules:

- The entry metadata budget is 1 KB.
- Larger entry files are launch-blocked.
- At most two actions are exposed.
- Missing body text falls back to a generic safe-shell message.
- Action fields are separated with `|`.
- Action text can include `{time}`, `{battery}`, and `{count}` when the
  relevant permissions/effect are present.

## Foreground Actions

Action format:

```text
action: Label | New status | New body | counter:safe_key
```

The first field is the button label. The second replaces the foreground status
after activation. The third replaces the body text. The fourth is optional.

Supported effect:

- `counter:<safe-key>` increments `<package>/data/<safe-key>.count`

Counter key rules:

- up to 19 characters
- letters, numbers, `_`, and `-` only
- no path separators
- no `..`

Unknown effects such as `radio:raw` and malformed counter keys are
launch-blocked instead of ignored.

## Storage

Apps that declare `storage` get a scoped `data/` directory inside their package.
Current storage behavior is intentionally narrow:

- `data/` is created inside the app package
- the foreground shell reports usage
- the quota is 64 KB
- over-quota apps are launch-blocked
- App Store detail can clear only that app's `data/` directory
- counter actions write only safe `<key>.count` files under `data/`

Do not depend on file layouts outside `data/`. Future SDKs may add richer
storage APIs while preserving the isolation rule.

## Rejection Reasons

Developer Mode App Store diagnostics can show rejected packages. Common reasons
include:

- `missing manifest`
- `empty manifest`
- `manifest too large`
- `missing id`
- `missing name`
- `missing entry`
- `unsafe id`
- `unsafe entry`
- `unsupported SDK`
- `bad permissions`
- `missing entry file`
- `the SD card cannot be read`: the card has a problem, not the package. Nothing was
  changed; open App Store again
- launch errors such as `bad action effect`, `unsupported action effect`,
  `missing input permission`, `missing storage permission`, or `app data over quota`

Rejected packages do not appear on Home and cannot be opened.

## Testing Workflow

For quick local checks:

```sh
pio run -e native
.pio/build/native/program --selftest
.pio/build/native/program --simtest
```

The native selftest creates sample local app packages and checks:

- valid manifest scanning
- unsafe id rejection
- bad permission rejection
- storage sandbox preparation
- quota reporting and clearing
- foreground launch metadata
- foreground actions
- counter persistence
- over-quota blocking
- token permission gating
- appfs-only discovery

For release or PR validation, use the project workflow:

1. Run the native checks locally.
2. Push the branch.
3. Wait for `Firmware CI`.
4. Download the exact Actions artifact.
5. Flash and smoke-test the T-Deck on COM8.

## Design Guidelines

- Keep app names short enough for a 320x240 screen.
- Treat body text as glanceable status, not a scrolling document.
- Keep actions obvious and reversible.
- Prefer one or two meaningful actions over a menu.
- Do not claim mesh, notification, catalog, or background behavior until those
  APIs exist in firmware.
- Keep user data under the app's scoped `data/` directory.
- Make failures explicit through status/body text.

## Compatibility Notes

SDK `0.1` is intentionally small so package metadata and permissions can settle
before a richer runtime lands. Build apps so they fail closed:

- include `api_version`
- include explicit permissions
- avoid relying on unspecified parser behavior
- keep entry files small
- keep package IDs stable
- treat reserved permissions as declarations for future APIs, not current
  capabilities

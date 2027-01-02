# Local App Manifest

Local apps are scanned from local storage. `api_version` decides what the entry
file is:

- `0.1` (default): bounded text and actions, described on this page
- `0.2`: a Lua program of up to 96 KB, see
  [`tdeck-app-developer-guide.md`](tdeck-app-developer-guide.md#lua-apps-api-02)

Manifest fields, package layout, permissions and safety rules are the same for both.
The 1 KB entry limit and the 704-byte budget below apply to `0.1` only.
Every app is a folder with a manifest on local storage, whether it was copied by
hand or installed by the App Store
([`tdeck-network-app-catalog.md`](tdeck-network-app-catalog.md)). Folders whose name
starts with a dot belong to the installer and are not apps.

## Search Paths

On T-Deck hardware, packages are discovered from:

- `/sd/limitlezz/apps/<app-id>/`
- `/sd/apps/<app-id>/`
- `/appfs/apps/<app-id>/`

In the native simulator, packages are discovered from:

- `<sim-data-dir>/apps/<app-id>/`
- `<sim-data-dir>/appfs/apps/<app-id>/` when the simulator appfs root exists

On hardware, `appfs` is the FAT flash partition from `partitions.csv`. The
firmware mounts it at `/appfs` without formatting; if the partition is absent or
unformatted, SD-backed app discovery still works and appfs apps simply do not
appear.

## Launcher Behavior

Accepted local apps appear after the built-in Home apps. The Home launcher keeps
the 4x2 tile grid and adds pages with page dots when more apps are available
than fit on the first screen. The App Store also lists accepted local apps as
installed local packages and opens the same manifest detail shell, which has an
`OPEN` action. A `0.2` app runs as a Lua program below the OS bar; a `0.1` app opens
in the foreground shell.
Closing the app, or navigating back with Esc, clears the active session while
preserving the manifest selection for the detail view.

When Developer Mode is enabled, the App Store also shows rejected local package
folders with a short reason such as `missing manifest`, `unsafe id`, `bad
permissions`, or `missing entry file`. Rejected packages are not exposed on Home
and cannot be opened.

## Package Layout

Each package directory must contain:

- `manifest.json`
- the manifest `entry` file, relative to the package directory
- optional assets or per-app data files
- optional `data/` directory; for apps that declare `storage`, the firmware
  prepares this directory inside the app package. Lua apps use it through
  `storage.get` and `storage.set`

## SDK 0.1 Entry Files

This section is about `api_version` `0.1` only. For Lua programs see
[`tdeck-app-developer-guide.md`](tdeck-app-developer-guide.md#lua-apps-api-02).

The SDK 0.1 foreground shell reads bounded display metadata and up to
two bounded foreground actions from the entry file. The entry source budget is
1 KB; larger entry files are shown as launch-blocked instead of being
truncated. The loaded entry source plus parsed foreground metadata are also
charged against a 704-byte runtime budget covering the resident title, status,
body, action labels, action text, effects, and storage path. Apps that exceed
either budget are launch-blocked. The shell accepts
optional `title:`, `status:`, `body:`, `text:`, and `action:` lines, including
Lua-comment style lines such as `-- body: Local dashboard`.

Action lines use pipe-separated fields:

```lua
-- action: Refresh | Forecast refreshed #{count} | Fresh local forecast rendered {count} times | counter:refreshes
```

The first field is the button label, the second replaces the foreground status
after activation, and the third replaces the body text. The optional fourth
field is a tiny SDK effect. Supported effects are:

- `counter:<safe-key>` increments `<app>/data/<safe-key>.count` and expands
  `{count}` in the status/body. Counter keys may contain up to 19 letters,
  numbers, `_`, and `-` characters only.
- `notify:<message>` requests a user-visible app notification through the
  firmware feedback service. This is a lightweight service boundary only; full
  LED/buzzer/DND/emergency policy remains later Feedback Manager work.

Unknown effects and malformed effect payloads are launch-blocked instead of
being ignored.

Actions require the `input` permission; display-only apps that declare actions
are launch-blocked. Counter actions also require `storage` permission and stay
inside the scoped app `data/` directory and the 64 KB quota. Notification
actions require `notifications`. Actions do not run code and do
not grant raw filesystem, radio, or hardware access.

The SDK 0.1 foreground shell also supports tiny read-only value tokens in
`status:`, `body:`, `text:`, and action status/body fields:

- `{time}` expands to the current local clock string and requires
  `system_time`
- `{battery}` expands to the current device battery value and requires
  `battery`

Packages that use one of these tokens without the matching permission are
launch-blocked before the app shell opens.

## Example Manifests

A Lua program (API 0.2):

```json
{
  "id": "hello.dot",
  "name": "Hello Dot",
  "version": "1.0.0",
  "entry": "main.lua",
  "api_version": "0.2",
  "permissions": ["display", "input"],
  "icon": "game",
  "color": "cyan"
}
```

Text and actions (SDK 0.1):

```json
{
  "id": "weather.mesh",
  "name": "Weather Mesh",
  "version": "0.1.0",
  "author": "Limitless",
  "summary": "Local weather dashboard",
  "entry": "main.lua",
  "api_version": "0.1",
  "permissions": ["display", "input", "storage", "mesh_read", "system_time"],
  "icon": "weather",
  "hue": 48
}
```

## Accepted Fields

Required:

- `id`: `a-z`, `0-9`, `_`, `-` or `.`, no dot at either end, no `..`, no `.tmp` at the end. Lower
  case only: the id is a folder, and on the SD card `Chess` and `chess` are the same one
- `name`: display name
- `entry`: relative entry file path

Optional:

- `version`: shown in App Store and app detail, defaults to `0.0.0`
- `author`: shown in App Store and app detail, defaults to `local`
- `api_version`: `0.1` or `0.2`, defaults to `0.1`; unsupported values
  are rejected
- `permissions`: array of API namespace names, defaults to `["display",
  "input"]` for simple legacy manifests
- `summary` or `description`: short display text
- `icon`: token such as `calculate`, `note`, `weather`, `map`, `game`,
  `terminal`, `folder`, or `description`
- `hue`: tile hue hint; unsupported values fall back to the neutral tile color
- `color`: tile color by name, for example `cyan`; overrides `hue`. The names are in the
  [developer guide](tdeck-app-developer-guide.md#tile-palette)

Supported permission names (`mesh_read`, `mesh_send` and `network_wifi` are reserved:
nothing uses them yet, and Lua apps have no function for `notifications` either):

- `display`: show content on screen
- `input`: use buttons, trackball, or keyboard while open
- `storage`: read and write this app's own `data/` folder
- `mesh_read`: read mesh messages routed to app APIs
- `mesh_send`: send mesh messages through OS services
- `system_time`: read the device clock
- `battery`: read battery level
- `notifications`: ask the OS to show notifications
- `network_wifi`: use Wi-Fi through OS network services

The App Store detail screen shows both the manifest permission IDs and a
plain-language `Access` summary before opening the app. For example, an app
that declares `display`, `input`, and `storage` is summarized as able to show
content, use controls while open, and read/write only its own app data.

## Safety Rules

The scanner rejects packages when:

- `manifest.json` is missing, empty, or larger than the bounded parser accepts
- required fields are missing
- `id` contains capital letters, path separators or unsafe characters
- `entry` is absolute, contains `..`, contains a Windows drive separator, or is
  missing on disk
- `api_version` names an unsupported SDK version
- `permissions` is not an array of supported namespace strings
- a `0.1` entry exceeds the source budget or parsed runtime memory budget

A package that breaks a rule is rejected or launch-blocked, never opened in part.
A `0.2` program larger than 96 KB is refused when it starts.
In a Lua app, calling a function without its permission is an error that names the
permission. The limits of a running Lua app (memory, time, storage) are in the
[developer guide](tdeck-app-developer-guide.md#limits).

Local apps with `storage` have a 64 KB `data/` quota. The
App Store detail and the `0.1` foreground shell show current usage, and over-quota apps
are launch-blocked. The App Store detail
screen also provides `Clear local data` for storage-enabled apps; it removes
only files and folders inside that app's scoped `data/` directory and then
recreates the directory for later use.

## Sample App Pack

The repository includes copyable packages in `examples/local-apps/`.

Lua programs (API 0.2):

- `pocket-calc`: a calculator with touch, keyboard and trackball
- `brick-out`: a small game with sprites, a saved best score and levels

SDK 0.1:

- Calculator
- Field Notes
- Offline Maps
- Weather Mesh
- Mesh BBS
- Signal Scope
- LoRa Chess
- APRS Bridge

Validate the pack before copying it to a simulator or card-style root:

```sh
python scripts/validate_local_app_samples.py
```

For local simulator/data-root testing, install the samples under an app root:

```sh
python scripts/validate_local_app_samples.py --install-root .pio/local-app-samples --clean
```

Then copy `.pio/local-app-samples/apps/<sample>` folders to `/sd/limitlezz/apps/`,
`/sd/apps/`, or `/appfs/apps/` on hardware. The validator mirrors the firmware's
SDK 0.1 limits for manifest size, string fields, safe entry paths, supported
permissions, `{time}` / `{battery}` token permissions, foreground action count,
and storage-scoped counter effects.

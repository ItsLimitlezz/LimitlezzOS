# App Store file formats

What `scripts/appstore.py` writes and the firmware reads. How to use it:
[`tdeck-network-app-catalog.md`](tdeck-network-app-catalog.md).

## The site

```text
catalog.lzcat                       the signed list; the only file devices ask for by name
index.json                          the same list, readable, not signed, for a web page
packages/<id>-<version>-<hash>.lzapp
icons/<id>.png                      optional
screenshots/<id>-<n>.png            optional
```

## catalog.lzcat

```text
LZCAT1\n
<Ed25519 signature of everything after this line, 128 hex digits>\n
<JSON, UTF-8>
```

At most 96 KB. The signature covers the exact bytes of the JSON.

| Field | Meaning |
| --- | --- |
| `schema` | `limitlezz.app.catalog.v2` |
| `serial` | Whole number above 0 that grows with every list. The tool uses the time in seconds. |
| `generated_at` | For people |
| `apps` | Up to 64 entries; more are ignored |

Each app:

| Field | Rule |
| --- | --- |
| `id` | Up to 23 of `a-z 0-9 . _ -`, no capitals or spaces, does not start or end with a dot, no `..`, no `.tmp` at the end. Never change it: Home stores it. |
| `version` | Up to 15 characters, numbers like `1.2.0` |
| `name`, `author`, `summary` | Up to 31, 27 and 71 bytes |
| `entry` | The file that runs, as in the manifest |
| `description` | Up to 240 bytes |
| `icon` (or `glyph`), `hue` (or `color`) | As in the manifest |
| `api_version`, `permissions` | As in the manifest. With one this firmware doesn't know, the app is shown as needing newer firmware. |
| `url` | Up to 159 characters, relative to `catalog.lzcat` or absolute |
| `sha256`, `bytes` | Of the package |
| `unpacked`, `files` | Total size and number of its files |
| `icon_url`, `screenshots` | Optional; not shown on the device |

Everything that is also in the package's manifest must say the same there, or the app is
not installed: `id`, `version`, `name`, `author`, `summary`, `entry`, `icon`, `hue`,
`api_version` and `permissions`.

Unknown fields are ignored. An entry that breaks a rule is left out. A list that
is not valid JSON is refused.

## .lzapp

An uncompressed `ustar` archive; `tar tvf` shows what is in it.

- Regular files only. No folder entries, links, or long-name extensions.
- Names up to 80 characters: letters, digits, space, `.`, `_`, `-`, and `/` between
  up to 3 folders. No part starts with a dot or a space, or ends with one.
- `manifest.json` at the top; see [`tdeck-local-app-manifest.md`](tdeck-local-app-manifest.md).
- No `data/`.
- Up to 64 files, 16 folders, 2 MB. Ends with two empty blocks.
- `id`, `version`, `name`, `author`, `entry`, `api_version` and `permissions` in the
  manifest equal those in the list.
- The tool writes this manifest new, without nesting and with only the fields it
  knows. The device reads the fields of the outermost object only.

The same input always gives the same bytes.

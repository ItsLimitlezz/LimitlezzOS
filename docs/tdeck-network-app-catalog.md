# App Store: how it works and how to publish

The T-Deck gets a signed list of apps over Wi-Fi, shows it, downloads the app
you pick to the SD card, checks it, and puts it in `/sd/limitlezz/apps/<id>/`,
where Home finds it. The server only hosts plain files. It is never trusted:
what counts is the publisher's signature.

The exact file formats are in [`tdeck-app-catalog-schema.md`](tdeck-app-catalog-schema.md).

## Publish an app

You need Python 3.9 or newer, nothing else.

**Once: make your key.**

```sh
python scripts/appstore.py keygen
```

This writes the private key to `~/.config/limitlezz/appstore.key` (never inside
a git repository) and prints the public key. Back the private key up somewhere
safe. If you lose it, you can't publish to devices that know only that key. If
somebody else gets it, they can publish apps to those devices.

**Once: tell the firmware.** Pick where the files will live, then:

```sh
python scripts/appstore.py configure --url https://apps.example.org
pio run -e tdeck
```

That puts the address and the *public* key into `src/services/appstore_key.h`.
Commit that file and ship the firmware. Until then the store says it has no
source, and installs nothing.

**For every release:**

1. Put each app in its own folder inside one folder of apps, like
   `examples/local-apps`. An app may have a `store/` folder with
   `listing.json` (`{"description": "..."}`, at most 240 bytes), `icon.png` and
   `screenshot*.png`. It is not packed into the app. The app's `id` is lower case.
   Links are refused everywhere: they would publish the file they point to.
2. Raise `version` in the `manifest.json` of every app you changed. The build
   stops if you forget: devices compare versions, so they would never update.
3. Build and check the site:

   ```sh
   python scripts/appstore.py build my-apps site
   python scripts/appstore.py check site
   ```

   Build into the same `site` folder every time. The tool reads the previous
   list there to catch a forgotten version and to keep the list number rising.
4. Upload everything in `site/`, with `catalog.lzcat` last. Then the list never
   names a file that isn't there yet.

An app leaves the store when its folder leaves `my-apps`. Devices that have it
keep it.

### Hosting

Any host that serves static files over HTTPS with a normal certificate works.
There is no server code. Leave old packages up for a while: a device with
yesterday's list still asks for them. Packages can be cached forever because
their name changes with their content. `catalog.lzcat` should be cached for
minutes at most.

## Try it without publishing

On the computer, with the simulator:

```sh
python scripts/appstore.py build examples/local-apps site
python scripts/appstore.py serve site
LZ_APPSTORE_URL=http://127.0.0.1:8080/catalog.lzcat \
LZ_APPSTORE_KEY=<public key> .pio/build/native/program
```

On a T-Deck in your own network, without building firmware:

1. `python scripts/appstore.py serve site --lan`
2. Put a file `/sd/limitlezz/appstore.txt` on the card with two lines: the
   address (`http://<your computer>:8080/catalog.lzcat`) and the public key.
3. In Settings, set **App source** to **Community**.

Community accepts plain `http`, because the signature protects the content
anyway. Official accepts only `https`. **Local only** never uses the network.

Before it installs a Community app, the store asks, and shows everything the app
can do. To change the key of your own source, put both keys in the second line,
with a space between them, until every app is updated.

Automatic tests: `pio run -e native && python tests/test_appstore.py`.

## What protects the user

| Threat | What stops it |
| --- | --- |
| Hacked host, or somebody in the network changes files | The list is signed (Ed25519). It holds the size and SHA-256 of every package. A changed list or package is refused. |
| An old list with a known-bad app is served again | Every list has a number that only grows. A lower one is refused, as long as the card holds the newer list. |
| Fake server | HTTPS with the root certificates of the Arduino core. A redirect never goes from https to http. |
| The card was changed in a computer | The saved list is checked again every time it is loaded. A package is checked by reading it back from the card. |
| A package that writes elsewhere | Only plain files with simple names. No `..`, absolute paths, links, hidden files or `data/`. At most 64 files, 16 folders, 3 levels, 2 MB. |
| An app that is not what the store showed | Name, author, version, permissions, SDK version, entry file, summary, icon and colour in its manifest must equal those in the list. Only the long description is not in the package; the device shows it from the signed list and keeps no copy. An update that wants more says so on its page. |
| An app that takes another one's name, and its data | The device notes the source and key of every app, outside the package. An app from anybody else under the same id is refused, also when only kept data is left. |
| A list that shows up under the wrong heading | Every list carries the source it was loaded for. Choosing another source drops it, and nothing is installed from it. |
| A server that never finishes its answer | The headers may take 20 seconds in total. |

Limits you should know:

- Certificate expiry dates are not checked, because the clock may not be set.
- A stolen private key can't be revoked from afar. To change keys, ship firmware
  with both keys (`"new old"` in `LZ_APPSTORE_KEYS`), sign with the new one, and
  drop the old one in a later version.
- The signature says who published an app, not that the app is harmless.

## Installing, step by step

1. **Room.** Package, unpacked files and 256 KB to spare must fit. If the card
   doesn't say how much is free, the store doesn't count it, because that would
   lock the card for seconds. A full card then shows while writing, and the
   install is undone.
2. **Download** to `apps/.dl-<id>-<hash>.part`, 512 bytes at a time. After a lost
   connection it tries again by itself, and gives up after five tries without progress. If that fails, the part
   stays, and the next try goes on from there, also after a power cut.
3. **Check** size and SHA-256 of what is on the card.
4. **Unpack** into `apps/.install-<id>/` and check the manifest.
5. **Swap.** The old version becomes `.previous-<id>`, the new one takes its
   place, the app's `data/` moves over, and the old version is deleted. Just before
   that, `apps/.from-<id>` is written, first under the name `.note-<id>`.
   What was copied by hand is not deleted: it becomes `.old0-<id>` (`.old1-`, ...).
   That goes for a folder without the note, without a usable manifest, with another
   app's manifest, with another name, or in `/apps` of the card. The empty file
   `.by-hand` marks it before anything moves.

Until step 5 nothing about the installed app changes. If the power goes during
step 5, the next look at the apps folder finishes the update or puts the old
version back. `data/` is moved, never copied or deleted.

### If the SD card fails

"Cannot be read" is never taken for "is not there". If the old version, its `data/`, the
note on whose app it is or a manifest cannot be read, the install stops with **SD card
problem** and leaves everything as it is; the next look at the apps folder tidies up once
the card can be read. The same goes for removing an app and for kept data.

After read errors the main loop starts the card again, which makes all open files
worthless. The installer therefore holds `lz_card_use()` from start to end, and the
restart waits for it: a minute, then the install is stopped cleanly and says **SD card
problem**. **Try again** in Settings, SD card trouble, does not stop an install; it says
that one is running.

The main loop waits when the installer is using a slow card. The watchdog
(`src/loop_watchdog.cpp`) lets that pass as long as the card gets on, for a minute at
most. If neither of the two gets on for 15 seconds, the T-Deck restarts.

### Whose app is it?

`apps/.from-<id>` holds the source (0 Official, 1 Community) and the first 16 bytes
of the SHA-256 of the key that signed the list. It stays as long as the app or its
kept data does.

| On the device | From the list | Result |
| --- | --- | --- |
| nothing under this id | any | installed |
| Official | Official | updated, also after a change of keys |
| Community, a key your source trusts | Community | updated |
| Community, another key | Community | refused |
| Official | Community, or the other way round | refused |
| copied by hand (no note) | Official | updated in place, your copy is kept as `apps/.old0-<id>` |
| copied by hand | Community | refused |

A refusal says why. **Remove app and data** frees the name. Kept data of removed apps is
at the end of the App Store list, under **Data of removed apps**, with every App
source. Opening a row asks before it deletes, and names the app. The app's name is
kept in `apps/.retained-<id>/name`; without that file the ID is shown.

If you delete an app's folder on a computer, delete `apps/.from-<id>` as well. The note
is hidden and stays behind otherwise. That matters if you later copy an app of your own
to the same folder: it counts as the first publisher's, so an update from there replaces
your app and gets its data.

Everything in `apps/` that belongs to an ID is called a fixed beginning and then the ID,
with nothing behind it. The exception is the download, `.dl-<id>-<hash>.part`: its end
always has the same length, and what is in it is checked against the signed list. An ID
can't end in `.tmp`.

The package format is tar without compression, not ZIP. ZIP keeps its table of
contents at the end, so it can't be unpacked while reading front to back, and
its compression needs 32 KB of memory. A tar block is 512 bytes, exactly one SD
sector, so the unpacker needs one sector of memory, and a package can't grow
when unpacked. Apps are small, so compression would save little.

There is no fallback to the internal `appfs` flash. It is usually not
formatted, writing to flash stops the screen, and without an SD card messages
aren't kept either. The store asks for a card instead.

## On the device

The work runs in its own task on core 0, one job at a time. It touches the card
one sector at a time and then sleeps a tick, because card, display and LoRa radio
share one SPI bus. Large TLS buffers are kept in PSRAM. BLE is not touched.

Installs and running apps exclude each other: internal RAM is too small for both.
Code that starts an app must ask `lz_as_app_opened()` first.

Serial console:

```text
app store                 state, last errors, number of apps
app store refresh         fetch the list
app store get <id>        install or update
app store cancel
```

After each job the log has the task's unused stack and the lowest internal heap.

| Part | File |
| --- | --- |
| Job, download, checks | `src/services/appstore.c` |
| Signed list | `src/services/appstore_list.c`, `ed25519.c` |
| HTTP | `src/services/lz_http.c` |
| Unpacking | `src/services/lzpkg.c` |
| Swap, recovery | `src/services/store.c` (`lz_store_promote_app_install`) |
| Task, TLS, SD on the T-Deck | `src/appstore_port_tdeck.cpp` |
| Screens | `src/ui/screens/scr_store.c` |
| Publisher's tool | `scripts/appstore.py` |

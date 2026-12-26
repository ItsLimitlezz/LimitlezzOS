# Software update over Wi-Fi

Settings > **Software update** finds, downloads, checks and installs a new
LimitlezzOS. Nothing happens by itself: the owner of the device presses **Check
now**, then **Download and install**, then **Restart now**.

- **It is not switched on yet.** The firmware key in `src/services/ota_key.h` is all
  zeros, so the page says "Not set up yet" and nothing is asked or installed. See
  [Set it up](#set-it-up-once).
- **The first version with this feature must still be installed over USB**, and so must
  the first one that knows your key. Older versions cannot update themselves.
- **Installing and going back have only been tested in the simulator so far.** Do the
  [device test](tdeck-ota-device-test.md) before you publish an update.

## How it works

1. **Check.** The device loads one small file, the *signed manifest*, from a fixed
   address. It is used only if it is signed by a firmware key built into the running
   version, is for this board, and names a higher version. HTTPS is used too, but
   nothing depends on it.
2. **Download** into the program slot that is not running, 4 KB at a time. After a lost
   connection it goes on where it was. The first 4 KB must be the start of an ESP32-S3
   program, or nothing is written at all.
3. **Verify.** The slot is read back from flash. Size and SHA-256 must be the ones in
   the manifest. ESP-IDF then checks the image once more.
4. **Switch** to that slot: the last step, and the only one that changes what starts.
   Until then **Cancel** works, and a power cut at any point just starts the old version.
5. **Restart, on trial.** The new version stays only after everything has started, the
   screen was drawn, and the main loop has then run for 20 seconds. If it crashes, hangs,
   or is switched off before that, the bootloader starts the old version again, which
   says "Update taken back". After 10 minutes without success it goes back by itself.

Messages, settings, keys, apps and saved Wi-Fi are not touched. There is no way back to
an older version over Wi-Fi; that takes USB.

An update does not start without Wi-Fi, while an app or an App Store download runs, or
below 30% battery without USB power. The middle one of up to five readings counts, and
a battery that cannot be read is no reason to refuse. Apps do not open during an update
or during the trial.

The requests say nothing about the device: no name, node ID, key or version. The
User-Agent is `LimitlezzOS`. The server sees the IP address, as with any download.

### Where updates come from

```text
https://raw.githubusercontent.com/ItsLimitlezz/LimitlezzOS/main/ota/tdeck.lzfw     the signed manifest
https://github.com/ItsLimitlezz/LimitlezzOS/releases/download/<tag>/firmware.bin   what it points to
```

The manifest is a file on the main branch because `releases/latest/download/` skips
pre-releases, and every release so far is one. A file in the repository needs no tag that
moves and no change of a published release, has a history, and goes live when it is merged.
Everybody may see and copy it: only the signature matters. GitHub may serve the old file
for about five minutes after a change.

GitHub sends the download on to another host with an address of about 1000 characters. The
device follows at most three such redirects, and never from https to http.

## Set it up (once)

```sh
python scripts/ota.py keygen
python scripts/ota.py configure
```

`keygen` writes the private key to `~/.config/limitlezz/firmware.key` and refuses any place
inside a git repository. It is not the App Store's key. **Make two copies of the file right
away**, for example on two USB sticks in different places. Never send it to anybody and
never put it on GitHub, also not as a secret of a workflow.

`configure` writes the public half into `src/services/ota_key.h`. That one is no secret:
commit it. `tests/test_ota.py` has a test that no real key is in the repository; change it
in the same commit. Then build, and install this version over USB.

| If | then |
| --- | --- |
| the key is lost | no device can be updated over Wi-Fi any more. Make a new key, `configure`, and everybody has to install once over USB |
| somebody else has the key | they can sign firmware for every device, if they can also change the file on main or the Wi-Fi of a user. Change the key at once (below), and tell people to update |
| you want to change it | `keygen --key NEW`, then `configure --key NEW`: the firmware now accepts both. Publish that version signed with the **old** key. Later ones can be signed with the new one, and the old one can be taken out of the header when nobody needs it any more. Whoever skips that version needs USB |

## Publish an update

1. Set the new version in `src/ui/data.h` (`LZ_OS_VERSION`, for example
   `"LimitlezzOS Beta 0.8"`). It must be higher than the last one: numbers count part by
   part, so 0.10 is higher than 0.9. The word before it does not count.
2. Merge, wait for `Firmware CI`, and download its firmware as described in
   [release artifacts](tdeck-release-artifacts.md). Take the one of `tdeck-meshcore`, as in
   every release: the plain `tdeck` build has no MeshCore.
3. Flash exactly this `firmware.bin` on your own T-Deck over USB and use it for a while.
4. Make the GitHub release as always. Attach `firmware.bin` **as a file of its own**, not
   only inside the zip. A pre-release is fine; a draft is not, nobody can load its files.
5. Sign it:

   ```sh
   python scripts/ota.py sign firmware.bin --tag v0.8 --notes "Emoji in messages. The battery level no longer jumps."
   python scripts/ota.py verify --online
   ```

   `sign` reads the version out of the file and refuses one that is damaged, too large, not the
   MeshCore build, or does not know your key (its users would never get another update). `verify --online`
   loads the file from the release and compares it.
6. Commit `ota/tdeck.lzfw` and merge it to main. **This is the moment it goes out.** Wait
   five minutes, then check it on one T-Deck that still has the version before.

To stop an update, put the manifest before it back on main, or delete the file. Devices
that have installed it keep it; repair them with a higher version.

Never replace a `firmware.bin` that was signed: the devices would refuse it as damaged.

`--min-version 0.8` makes older devices say that they need USB. Use it if a version cannot
be installed from every older one, for example after a change of the partition table, which
an update over Wi-Fi never changes.

## The file

Three parts: the signature (Ed25519, 128 hex digits) and a newline, `LZFW1` and a newline,
the manifest as JSON, at most 2 KB. The signature covers everything after the first newline.
The App Store's files start differently, so none of them can pass as an update.

| Field | |
| --- | --- |
| `schema` | `limitlezz.ota_manifest.v1` |
| `version` | one to three numbers with dots |
| `channel` | the word before the number: `beta` |
| `board` | `tdeck`, for the T-Deck and the T-Deck Plus |
| `firmware_url` | https, at most 127 characters |
| `sha256`, `size` | of `firmware.bin`; at most 5,242,880 bytes |
| `min_version` | optional: the oldest version that can take it |
| `notes` | optional: what is new, at most 320 characters |
| `notes_url` | optional, not used on the device |

## Serial console

| Command | |
| --- | --- |
| `ota state` | version, key, trial, what it is doing, last error |
| `ota check`, `ota install`, `ota cancel`, `ota restart` | the same as the buttons, with the same checks |
| `ota status` | an unsigned `ota/manifest.json` on the card, only for looking at; it is never installed from |
| `ota test`, `ota boot-policy`, `ota boot-test` | self-tests |

## For developers

| File | |
| --- | --- |
| `src/services/ota.c` | everything above, without a word about the hardware |
| `src/ota_port_tdeck.cpp` | the other slot, the trial and its guard, the note that survives the restart |
| `src/ota_boot.c` | when the trial is passed |
| `src/ui/screens/scr_update.c` | the page |
| `sim/ota_port_sim.c` | two slots in memory and a model of ESP-IDF's bootloader, with power cuts |
| `sim/ota_test.c`, `tests/test_ota.py` | `program --updatetest`, and end to end against a local server |

**Flash writes.** While flash is erased or written, neither core can run code from flash
or use PSRAM. An erased sector (4 KB) takes about 45 ms by the chip's data sheet, a page
(256 bytes) under 1 ms, and the slot is erased and written in just those pieces with pauses
in between. ESP-IDF holds back interrupts whose handlers are not in internal RAM; the
Arduino core registers the ones for GPIO, USB and I2C that way, so they come late and not at
a bad time. The radio chip keeps a received packet until it is fetched. What can be noticed
is a dropped frame, and a touch or key read that times out and is repeated.

**The trial.** The Arduino core would accept every new version before `setup()`;
`verifyRollbackLater()` stops that. From then on a restart for any reason ends the trial. A
hang is turned into a restart by the loop watchdog (15 s), and before that one runs by a
timer of our own (60 s). Only a hang before the Arduino core starts needs the user to switch
the device off and on. A missing SD card or radio does not count against the new version.
A flash over USB resets the boot data, so it is never on trial.

# Device test: software update over Wi-Fi

About 60 minutes. **None of this has been tried on a real T-Deck yet**: the install, the
restart and the way back were only tested in the simulator. Do all of it before the first
real update.

You need a T-Deck, a USB cable, and a computer on the same Wi-Fi with this repository.
Nothing goes on the internet: the computer plays the server, with a test key. If something
goes wrong, flash the current release over USB; see
[flashing and recovery](tdeck-flashing-recovery.md). Messages and settings are on the SD card
and are not touched. If you want to be sure, copy the folder `limitlezz` first.

## 1. Prepare the computer

Find its address (on a Mac: System Settings, Wi-Fi, Details). The example uses
`192.168.1.20`. All commands run in the repository folder, on macOS or Linux:

```sh
mkdir -p ~/otatest/site
python3 scripts/ota.py keygen --key ~/otatest/key
python3 scripts/ota.py configure --key ~/otatest/key
export PLATFORMIO_BUILD_FLAGS='-D LZ_OTA_URL=\"http://192.168.1.20:8080/tdeck.lzfw\"'
FW=.pio/build/tdeck-meshcore/firmware.bin
```

Build four versions. Before each, set the number in `src/ui/data.h` (`LZ_OS_VERSION`).

```sh
# A: LimitlezzOS Beta 0.7 (as it is). This one goes on the T-Deck over USB
pio run -e tdeck-meshcore -t upload

# B: LimitlezzOS Beta 0.8, good
pio run -e tdeck-meshcore && cp $FW ~/otatest/site/good.bin

# C: LimitlezzOS Beta 0.9, crashes 10 seconds after the start
PLATFORMIO_BUILD_FLAGS="$PLATFORMIO_BUILD_FLAGS -D LZ_OTA_TEST_BAD=1" pio run -e tdeck-meshcore && cp $FW ~/otatest/site/crash.bin

# D: LimitlezzOS Beta 0.9, hangs before it draws anything
PLATFORMIO_BUILD_FLAGS="$PLATFORMIO_BUILD_FLAGS -D LZ_OTA_TEST_BAD=2" pio run -e tdeck-meshcore && cp $FW ~/otatest/site/hang.bin
```

C and D are only bad while they are on trial. Start the server in a second terminal and
leave it running: `python3 scripts/appstore.py serve ~/otatest/site --lan`

This offers one of them, here B. Run it again with `crash.bin` or `hang.bin` when a step says so:

```sh
offer() { python3 scripts/ota.py sign ~/otatest/site/$1 --key ~/otatest/key --allow-http --url http://192.168.1.20:8080/$1 --notes "Test of $1" -o ~/otatest/site/tdeck.lzfw; }
offer good.bin
```

If you can, keep the serial log of each step (`dbg on sys mem perf`).

## 2. Test

"The old version" is the one that ran before the step.

| # | Do this | This should happen |
| --- | --- | --- |
| 1 | After the USB flash of A: wait a minute, restart, open Settings > Software update | No note about an update. "Installed: Beta 0.7". `ota state` says `boot=normal` |
| 2 | Wi-Fi off, open the page | It asks for Wi-Fi, the button opens Wi-Fi |
| 3 | Wi-Fi on, **Check now** | "New version Beta 0.8", the size, "Test of good.bin" |
| 4 | **Download and install**, then **Cancel** at about 50% | It stops within a few seconds. Restart: still Beta 0.7 |
| 5 | Start again. Meanwhile scroll in Messages, type, and let somebody send you a message | It keeps counting. Short stutters are all right; no freeze, no restart, the message arrives. Write down how long the download takes |
| 6 | At about 50%, stop the server for 5 seconds, then start it again | It waits, then goes on from there and not from 0% |
| 7 | At about 50%, start again if needed and **pull the power** (Plus: switch off, USB out) | It starts Beta 0.7, without a note. Do this three times: early, late, and while it says "Checking" |
| 8 | Let it finish. Do not restart yet: pull the power on the "Ready to restart" page | It starts Beta 0.8. Leave it on: after about 30 seconds "Software updated" |
| 9 | Restart twice. Look at messages, settings, name, contacts, Wi-Fi, apps | Still Beta 0.8, everything is there |
| 10 | `offer crash.bin`, check, install, **Restart now** | Beta 0.9 starts, crashes after about 10 seconds, and Beta 0.8 comes back **by itself** with "Update taken back" |
| 11 | `offer hang.bin`, check, install, restart | The screen stays dark for about a minute, then Beta 0.8 comes back by itself with the same note |
| 12 | Set `LZ_OS_VERSION` to Beta 0.9, build a good one as `next.bin`, `offer next.bin`, install, restart, and **pull the power 5 seconds after the screen is on** | Beta 0.8 is back, with the note. Install it again and leave it on: Beta 0.9 stays |
| 13 | Take the SD card out, set Beta 0.10, build, offer, install and restart without a card | "Software updated". A missing card does not send it back |
| 14 | `offer good.bin` (0.8, now older) | "This is the newest version" |
| 15 | Offer something new, then change a byte in the middle of its `.bin` on the computer | At the end "Download is damaged". Restart: the old version |
| 16 | Open `tdeck.lzfw` in an editor, change the version, save, check | "Update is not genuine" |
| 17 | Start a download and open an app; then open an app first and check | "Wait until the install is done"; "Something is still running" |
| 18 | Below 30% battery, without USB: install. Then connect USB and try again | "Battery is low", then it works |
| 19 | On a T-Deck Plus and a plain T-Deck, if you have both | The same |

**Stop and do not publish** if the device does not start after any step, if step 10 or 11
does not come back by itself, or if step 9 has lost anything.

After step 5, look at `ota state` and the log: "task stack left" should be over 2000 and
"internal heap low" over 20000.

## 3. The real address

Only once a real key is set up and an update is published
([how](tdeck-ota-manifest.md#publish-an-update)): check and install it from GitHub on one
device, before you tell anybody. This is the first time that the redirect and the
certificates of GitHub are used on a T-Deck.

## 4. Clean up

```sh
unset PLATFORMIO_BUILD_FLAGS
git checkout src/ui/data.h src/services/ota_key.h
```

Stop the server and flash the normal version over USB: a device with the test key gets no
real updates.

# Device test: App Store and Lua apps

About 30 minutes. You need the T-Deck with an SD card, a computer on the same
Wi-Fi, and this repository. Nothing goes on the internet: the computer plays the
store. Note for each step: works, or what you saw instead.

## 1. Prepare the computer (once)

In a terminal, in the repository folder:

```sh
mkdir -p ~/lztest/apps
cp -r examples/local-apps/brick-out examples/local-apps/pocket-calc ~/lztest/apps/
python3 scripts/appstore.py keygen --key ~/lztest/key
python3 scripts/appstore.py build ~/lztest/apps ~/lztest/site --key ~/lztest/key
python3 scripts/appstore.py serve ~/lztest/site --lan
```

`keygen` prints a line `public key: ...`. Copy it. This key is only for the test.
Leave the last command running. Everybody on your Wi-Fi can load these test files
while it runs, so stop it afterwards with Ctrl+C.

Find the computer's address: on a Mac, System Settings, Wi-Fi, Details, IP address.

## 2. Prepare the T-Deck (once)

1. On the SD card, in the folder `limitlezz`, make a text file `appstore.txt` with
   two lines: the address and the public key.

   ```text
   http://192.168.1.20:8080/catalog.lzcat
   <public key>
   ```

2. Flash the firmware, put the card in, start.
3. Settings: set **App source** to **Community**. Connect to your Wi-Fi.
4. If you can, keep the serial log: turn it on with `dbg on mem perf`.

## 3. Test

| # | Do this | This should happen |
| --- | --- | --- |
| 1 | Open App Store | Brick Out and Pocket Calc are listed |
| 2 | Open Brick Out, press **Get** | It counts up, then the button says **Open**. The screen never freezes |
| 3 | Press **Get** on Pocket Calc, then quickly go Home and open Brick Out | "Wait until the install is done", or it opens if the install was faster |
| 4 | Open Brick Out from Home **with Wi-Fi still on** | It starts, or it says there is not enough memory and to turn Wi-Fi off. Write down which |
| 5 | If it was refused: turn Wi-Fi off in Settings, open it again | It starts |
| 6 | Play for two minutes: finger, then trackball, then keys | Even movement, no tearing, no wrong direction |
| 7 | While you play, let somebody send you a message | The game goes on. The message is in Messages afterwards |
| 8 | Lose all lives, note the best score, tap **Close** | You are on Home at once |
| 9 | Open Pocket Calc, type `(1.5+2)*4`, press Enter | 14 |
| 10 | Close it with the Backspace key when the display is empty | You are on Home |
| 11 | Open and close Brick Out 20 times | Always starts, never slower, no restart |
| 12 | Open Brick Out, then lock the T-Deck, unlock | The game is closed, everything else works |

**Update.** On the computer: in `~/lztest/apps/brick-out/manifest.json` change
`1.0.0` to `1.0.1`, and run the `build` command again (`serve` can keep running).

| # | Do this | This should happen |
| --- | --- | --- |
| 13 | Wi-Fi on, App Store, **Check for new apps** | Brick Out offers an **Update** |
| 14 | Update, open it | Your best score is still there |
| 15 | Pocket Calc page, **Data and removal**, **Remove app, keep data** | It is gone from Home |
| 16 | Get it again, open it | It still shows "Last result: 14" |
| 17 | Remove Brick Out with **Remove app and data** | It is gone from Home |

**When things go wrong.**

| # | Do this | This should happen |
| --- | --- | --- |
| 18 | Stop `serve` with Ctrl+C, press **Check for new apps** | A clear message, no freeze. The list stays |
| 19 | Start `serve`, press **Get**, switch the T-Deck off in the middle, start it, look at the store | Brick Out is whole or not there. **Get** works |
| 20 | In `~/lztest/apps/brick-out/main.lua` add a last line `while true do end`, raise the version, build, install, open | After 5 seconds: "It ran for more than 5 seconds". Close works, the T-Deck does not restart |

## 4. Numbers to send back

From the serial log, after steps 6 and 9:

- `APP  internal RAM: ... free, largest block ...`, once with Wi-Fi on, once off
- `APP  ... frames, script ... us on average, ... at most`
- `APP  peak ... KB, stack left ...`
- `appstore: ...` lines after an install

What they tell: above 33,000 us on average, Brick Out cannot reach 30 frames per
second. `stack left` should stay above 8,000; if it does with every app, the stack
can shrink from 16 to 12 KB.

## 5. Clean up

Stop `serve`. Set **App source** back to what it was, delete `appstore.txt` from the
card and the folder `~/lztest` from the computer.

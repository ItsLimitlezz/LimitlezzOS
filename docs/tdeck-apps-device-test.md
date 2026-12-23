# Device test: App Store and Lua apps

About 70 minutes. You need the T-Deck with an SD card, a computer on the same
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
| 2 | Open Brick Out, press **Get**, then **Install** | It counts up, then the button says **Open**. The screen never freezes |
| 3 | Press **Get** and **Install** on Pocket Calc, then quickly go Home and open Brick Out | "Wait until the install is done", or it opens if the install was faster |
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

## 4. Programs that misbehave on purpose

Each one is safe: it only tries to hang the T-Deck or to use up its memory. For each,
replace all of `~/lztest/apps/brick-out/main.lua`, raise the version, `build`,
**Check for new apps**, **Update**, open. The right result is always the same: after
at most 7 seconds the app shows a message, **Close** works, messages still arrive, the
T-Deck does not restart. Then open Pocket Calc: it must still run.

| # | `main.lua` | Message |
| --- | --- | --- |
| 21 | `local function f() while true do end end xpcall(f, f)` | It ran for more than 5 seconds |
| 22 | `local m={__close=function() while true do end end} coroutine.wrap(function() local x <close> = setmetatable({},m) error("x") end)()` | It ran for more than 5 seconds |
| 23 | `local s=string.rep("a",20000) local t={} for i=1,20 do t[i]=s..(i%7) end while true do table.sort(t) end` | It ran for more than 5 seconds |
| 24 | `local t={} for i=1,5000 do t[i]={i} end while true do pcall(function() local s="x" while true do s=s..s end end) end` | It ran for more than 5 seconds |
| 25 | `local t=setmetatable({},{__index=function(t,k) return t[k] end}) print(t.x)` | C stack overflow |
| 26 | `local t={} for i=1,190 do t[i]=coroutine.create(function() coroutine.yield() if t[i+1] then assert(coroutine.resume(t[i+1])) end end) coroutine.resume(t[i]) end local ok,e=coroutine.resume(t[1]) error(e:match("C stack overflow"),0)` | C stack overflow |
| 27 | `local s="x" while true do s=s..s end` | It used all of its 1024 KB of memory |
| 28 | `while true do local t={} for i=1,8193 do t[i*16383]=1 end end` | It ran for more than 5 seconds |
| 29 | `local t={} for i=1,1998 do t=setmetatable({},{__index=t}) end while true do local x=t.a end` | It ran for more than 5 seconds |

Note the `APP  peak ...` line of the serial log after each. `longest without a pause`
should stay near 100 ms and always below 1000. That is expected from the tests on a
computer, but has never been measured on a T-Deck, so a higher number is a finding.
`had to be halted` must never appear; if it does, write down which program it was.

**Whose app is it.** Make a second publisher on the computer:

```sh
python3 scripts/appstore.py keygen --key ~/lztest/key2
python3 scripts/appstore.py build ~/lztest/apps ~/lztest/site2 --key ~/lztest/key2
python3 scripts/appstore.py serve ~/lztest/site2 --lan --port 8081
```

| # | Do this | This should happen |
| --- | --- | --- |
| 30 | Press **Get** on any app | "Install this app?" with what it can do. **Cancel** has the focus |
| 31 | With Pocket Calc installed: in `appstore.txt` on the card, change the port to 8081 and the key to that of `key2`. Restart, open the store | Pocket Calc says **Name in use**. Its page says why and has no **Get** |
| 32 | Remove Pocket Calc with **Remove app and data**, then **Get** | It installs |
| 33 | Pocket Calc, **Data and removal** | **Source** says Community and the first digits of the key |
| 34 | Open the store and at once change **App source** in Settings to **Official** | The store says it has no app source. No app from your list is shown |

Put the first address and key back afterwards.

**Kept data.**

| # | Do this | This should happen |
| --- | --- | --- |
| 35 | Install Pocket Calc, calculate something, then **Remove app, keep data**. Open the store, go to the end of the list | **Data of removed apps** has a row Pocket Calc |
| 36 | Open that row, press Enter once more | "Delete this data?" names Pocket Calc. Enter cancels, the row is still there |
| 37 | Open it again, choose **Delete** | The row is gone. Installed again, Pocket Calc has no last result |

**SD card trouble.** Copy the card to a computer first. Pull it straight out, and always
put the same one back.

| # | Do this | This should happen |
| --- | --- | --- |
| 38 | Press **Get** on Brick Out and pull the card out while it counts up | **SD card problem** within half a minute. No restart |
| 39 | Put the card back, wait ten seconds, press **Get** again | It installs |
| 40 | Get a best score. Raise the version, build, **Update**, and pull the card out near the end. Put it back, open the store | The old or the new version is there and opens. The best score is the same |
| 41 | Play Brick Out, pull the card out, get more points than the best score, lose all lives | "SD card problem: this score is not saved". You can play on |
| 42 | Put the card back, wait ten seconds, open Brick Out again | The old best score is there |
| 43 | Start an install and at once open a chat, scroll it, send a message | Short waits at most, no restart. Note the longest one |

After read errors the T-Deck starts the card again by itself. The console command
`sd again` does the same with a good card. It is one step slower afterwards, until the
T-Deck restarts.

| # | Do this | This should happen |
| --- | --- | --- |
| 44 | Start an install, then type `sd again` | The install ends normally. Only then the log says `sd: started again at 10 MHz: ok` |
| 45 | Play Brick Out, type `sd again`, play on for two minutes | After about a minute one short stop and the same line in the log. The game goes on, and a new best score is saved |
| 46 | With no app open, type `sd again`, then open Pocket Calc | The line in the log comes at once. The app opens |

## 5. Numbers to send back

From the serial log, after steps 6 and 9:

- `APP  internal RAM: ... free, largest block ...`, once with Wi-Fi on, once off
- `APP  ... frames, script ... us on average, ... at most`
- `APP  peak ... KB, stack left ..., longest without a pause ...`
- `appstore: ...` lines after an install
- `watchdog restart, loop() was in: ...`, if it ever appears after a restart

What they tell: above 33,000 us on average, Brick Out cannot reach 30 frames per
second. `stack left` should be above 12,000 with the sample apps. After programs 25
and 26 it is much lower; below 1,000 is a finding.

## 6. Clean up

Stop both `serve` commands. Set **App source** back to what it was, delete `appstore.txt` from the
card and the folder `~/lztest` from the computer.
